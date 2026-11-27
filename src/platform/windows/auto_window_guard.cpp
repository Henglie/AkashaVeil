// SPDX-License-Identifier: Apache-2.0
#include "platform/windows/auto_window_guard.h"
#include "platform/windows/payload.h"
#include "platform/windows/windows.h"
#include "helper/protocol.h"
#include <atomic>
#include <thread>
#include <vector>

namespace av {
struct AutoWindowGuard::Impl {
    struct Broker {
        Payload payload;
        HANDLE mapping=nullptr,stop=nullptr,ready=nullptr,change=nullptr,process=nullptr;
        AvAutoWindowControl* control=nullptr;
        ~Broker() {
            if (stop) SetEvent(stop);
            if (process) {
                if (WaitForSingleObject(process,2000)!=WAIT_OBJECT_0) {
                    TerminateProcess(process,ERROR_CANCELLED);
                    WaitForSingleObject(process,1000);
                }
                CloseHandle(process);
            }
            if (control) UnmapViewOfFile(control);
            for (const auto handle : {mapping,stop,ready,change}) if (handle) CloseHandle(handle);
        }
    };
    std::thread worker;
    std::atomic_bool running{false},prepared{false};
    std::atomic<DWORD> failure{0},mode{0};
    HANDLE stop=nullptr,change=nullptr;
    std::vector<std::unique_ptr<Broker>> brokers;
    ~Impl() { if (stop) CloseHandle(stop); if (change) CloseHandle(change); }
    void close_brokers() {
        // Signal all architectures before waiting for any of them.
        for (auto& broker:brokers) {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&broker->control->config.mode),0);
            SetEvent(broker->change); SetEvent(broker->stop);
        }
        brokers.clear();
    }
    DWORD run(HWND notify,UINT message,DWORD thread_id,DWORD test_pid,const std::vector<std::wstring>& architectures) {
        static std::atomic<DWORD> next_generation{1};
        for (const auto& architecture:architectures) {
            if (WaitForSingleObject(stop,0)==WAIT_OBJECT_0) return ERROR_CANCELLED;
            auto broker=std::make_unique<Broker>();
            DWORD error=0;
            if (!prepare_auto_payload(architecture,broker->payload,error)) return error;
            const auto generation=next_generation.fetch_add(1);
            const auto name=L"Local\\AkashaVeil.NewWindow."+std::to_wstring(GetCurrentProcessId())+L"."+
                std::to_wstring(process_created(GetCurrentProcessId()))+L"."+std::to_wstring(generation)+L"."+architecture;
            const auto stop_name=name+L".Stop",ready_name=name+L".Ready",change_name=name+L".Change";
            broker->mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(AvAutoWindowControl),name.c_str());
            if (!broker->mapping || GetLastError()==ERROR_ALREADY_EXISTS) return broker->mapping?ERROR_ALREADY_EXISTS:GetLastError();
            broker->stop=CreateEventW(nullptr,TRUE,FALSE,stop_name.c_str());
            broker->ready=CreateEventW(nullptr,TRUE,FALSE,ready_name.c_str());
            broker->change=CreateEventW(nullptr,FALSE,FALSE,change_name.c_str());
            broker->control=static_cast<AvAutoWindowControl*>(MapViewOfFile(broker->mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(AvAutoWindowControl)));
            if (!broker->control || !broker->stop || !broker->ready || !broker->change) return GetLastError();
            broker->control->config={sizeof(AvAutoWindowConfig),GetCurrentProcessId(),mode.load(),message,
                process_created(GetCurrentProcessId()),reinterpret_cast<ULONG_PTR>(notify),generation,test_pid};
            broker->control->thread_id=thread_id;
            broker->control->error=ERROR_IO_PENDING;
            const auto quote=[](const std::wstring& s) { return L"\""+s+L"\""; };
            auto command=quote(broker->payload.worker_path)+L" --watch "+quote(name)+L" "+quote(broker->payload.hook_path)
                +L" "+quote(stop_name)+L" "+quote(ready_name)+L" "+quote(change_name);
            STARTUPINFOW startup{sizeof(startup)}; PROCESS_INFORMATION process{};
            if (!CreateProcessW(broker->payload.worker_path.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
                nullptr,nullptr,&startup,&process)) return GetLastError();
            broker->process=process.hProcess; CloseHandle(process.hThread);
            const HANDLE waits[]={stop,broker->ready,broker->process};
            const auto wait=WaitForMultipleObjects(3,waits,FALSE,5000);
            if (wait==WAIT_OBJECT_0) return ERROR_CANCELLED;
            if (wait!=WAIT_OBJECT_0+1) return wait==WAIT_FAILED?GetLastError():ERROR_TIMEOUT;
            error=static_cast<DWORD>(InterlockedCompareExchange(&broker->control->error,0,0));
            if (error) return error;
            brokers.push_back(std::move(broker));
        }
        prepared=true;
        PostMessageW(notify,message,0,0);
        while (running) {
            std::vector<HANDLE> waits{stop,change};
            for (const auto& broker:brokers) waits.push_back(broker->process);
            const auto wait=WaitForMultipleObjects(static_cast<DWORD>(waits.size()),waits.data(),FALSE,INFINITE);
            if (wait==WAIT_OBJECT_0) return ERROR_CANCELLED;
            if (wait!=WAIT_OBJECT_0+1) return wait==WAIT_FAILED?GetLastError():ERROR_PROCESS_ABORTED;
            for (auto& broker:brokers) {
                InterlockedExchange(reinterpret_cast<volatile LONG*>(&broker->control->config.mode),static_cast<LONG>(mode.load()));
                SetEvent(broker->change);
            }
        }
        return ERROR_CANCELLED;
    }
};
AutoWindowGuard::AutoWindowGuard():impl_(std::make_unique<Impl>()) {}
AutoWindowGuard::~AutoWindowGuard() { stop(); }
bool AutoWindowGuard::active() const { return impl_->running; }
bool AutoWindowGuard::ready() const { return impl_->running && impl_->prepared; }
DWORD AutoWindowGuard::error() const { return impl_->failure; }
void AutoWindowGuard::stop() {
    impl_->running=false;
    if (impl_->stop) SetEvent(impl_->stop);
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->prepared=false;
}
void AutoWindowGuard::set_mode(Mode mode) {
    if (mode!=Mode::exclude && mode!=Mode::blank) return;
    impl_->mode=static_cast<DWORD>(mode);
    if (impl_->change) SetEvent(impl_->change);
}
bool AutoWindowGuard::start(HWND notify,UINT message,Mode mode,DWORD& error,DWORD test_thread) {
    if (!notify || !message || (mode!=Mode::exclude && mode!=Mode::blank)) { error=ERROR_INVALID_PARAMETER; return false; }
    if (active()) { set_mode(mode); error=0; return true; }
    stop();
    DWORD test_pid=0;
    std::vector<std::wstring> architectures;
    if (test_thread) {
        const auto thread=OpenThread(THREAD_QUERY_LIMITED_INFORMATION,FALSE,test_thread);
        if (!thread) { error=GetLastError(); return false; }
        test_pid=GetProcessIdOfThread(thread); CloseHandle(thread);
        if (!test_pid || test_pid==GetCurrentProcessId()) { error=ERROR_INVALID_PARAMETER; return false; }
        architectures.push_back(architecture_of(test_pid));
    } else {
        SYSTEM_INFO system{}; GetNativeSystemInfo(&system);
        architectures.push_back(L"x86");
        if (system.wProcessorArchitecture==PROCESSOR_ARCHITECTURE_AMD64) architectures.push_back(L"x64");
        else if (system.wProcessorArchitecture==PROCESSOR_ARCHITECTURE_ARM64) {
            architectures.push_back(L"arm64");
            using Supported=HRESULT(WINAPI*)(USHORT,BOOL*);
            const auto supported=reinterpret_cast<Supported>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"IsWow64GuestMachineSupported"));
            BOOL available=FALSE;
            if (supported && SUCCEEDED(supported(IMAGE_FILE_MACHINE_AMD64,&available)) && available) architectures.push_back(L"x64");
        }
    }
    if (!impl_->stop) impl_->stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if (!impl_->change) impl_->change=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if (!impl_->stop || !impl_->change) { error=GetLastError(); return false; }
    ResetEvent(impl_->stop); ResetEvent(impl_->change);
    impl_->mode=static_cast<DWORD>(mode); impl_->failure=0; impl_->prepared=false; impl_->running=true;
    try {
        impl_->worker=std::thread([this,notify,message,test_thread,test_pid,architectures] {
            DWORD result=ERROR_GEN_FAILURE;
            try { result=impl_->run(notify,message,test_thread,test_pid,architectures); }
            catch (...) { result=ERROR_NOT_ENOUGH_MEMORY; }
            impl_->close_brokers();
            impl_->prepared=false;
            if (result!=ERROR_CANCELLED) {
                impl_->failure=result; impl_->running=false;
                PostMessageW(notify,message,0,static_cast<LPARAM>(result));
            }
        });
    } catch (...) { impl_->running=false; error=ERROR_NOT_ENOUGH_MEMORY; return false; }
    error=ERROR_SUCCESS; return true;
}
}
