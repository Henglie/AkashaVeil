// SPDX-License-Identifier: Apache-2.0
#include "platform/windows/capture_shield.h"
#include "platform/windows/payload.h"
#include "platform/windows/windows.h"
#include "helper/capture_protocol.h"
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <set>

namespace av {
namespace {
bool recognized(const std::wstring& name) {
    for (const auto* item : {L"ffmpeg.exe",L"ffmpeg64.exe",L"obs64.exe",L"obs32.exe",L"ShareX.exe",
        L"Snipaste.exe",L"Greenshot.exe",L"Lightshot.exe",L"PicPick.exe",L"ScreenToGif.exe",
        L"SnippingTool.exe",L"ScreenClippingHost.exe",L"Weixin.exe",L"WeChat.exe",L"QQ.exe",L"QQNT.exe"}) if (!_wcsicmp(name.c_str(),item)) return true;
    return false;
}
std::wstring quoted(const std::wstring& value) { return L"\""+value+L"\""; }
bool system_component(const wchar_t* name) {
    for (const auto* item : {L"System",L"Registry",L"smss.exe",L"csrss.exe",L"wininit.exe",L"winlogon.exe",L"services.exe",
        L"lsass.exe",L"svchost.exe",L"dwm.exe",L"fontdrvhost.exe",L"explorer.exe",L"sihost.exe",L"ctfmon.exe",
        L"TextInputHost.exe",L"StartMenuExperienceHost.exe",L"ShellExperienceHost.exe",L"SearchHost.exe",L"SearchApp.exe",
        L"RuntimeBroker.exe",L"ApplicationFrameHost.exe",L"taskhostw.exe",L"conhost.exe",L"OpenConsole.exe",L"WerFault.exe",L"WerFaultSecure.exe"})
        if (!_wcsicmp(name,item)) return true;
    return !_wcsnicmp(name,L"AkashaVeil",10);
}
std::vector<BYTE> user_sid(HANDLE process) {
    HANDLE token=nullptr;
    if (!OpenProcessToken(process,TOKEN_QUERY,&token)) return {};
    alignas(TOKEN_USER) BYTE buffer[256]{}; DWORD bytes=0;
    const bool ok=GetTokenInformation(token,TokenUser,buffer,sizeof(buffer),&bytes)!=FALSE;
    CloseHandle(token);
    if (!ok) return {};
    const auto sid=reinterpret_cast<const TOKEN_USER*>(buffer)->User.Sid;
    std::vector<BYTE> copy(GetLengthSid(sid));
    if (!CopySid(static_cast<DWORD>(copy.size()),copy.data(),sid)) return {};
    return copy;
}
}
static std::vector<CaptureApp> scan_applications(const std::vector<CaptureApp>* chosen,bool automatic,DWORD test_pid,bool all) {
    std::vector<CaptureApp> result;
    DWORD own_session=0;
    ProcessIdToSessionId(GetCurrentProcessId(),&own_session);
    const auto snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if (snapshot==INVALID_HANDLE_VALUE) return result;
    PROCESSENTRY32W item{sizeof(item)};
    if (Process32FirstW(snapshot,&item)) do {
        if (!all) {
            if (test_pid && item.th32ProcessID!=test_pid) continue;
            if (!test_pid && !(automatic && recognized(item.szExeFile))
                && (!chosen || std::none_of(chosen->begin(),chosen->end(),[&](const auto& target) { return target.pid==item.th32ProcessID; }))) continue;
        }
        DWORD session=0;
        if (!item.th32ProcessID || item.th32ProcessID==GetCurrentProcessId()
            || !ProcessIdToSessionId(item.th32ProcessID,&session) || session!=own_session) continue;
        const auto process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,item.th32ProcessID);
        if (!process) continue;
        wchar_t path[32768]{}; DWORD length=32768;
        const auto created=capture_hook::creation_time(process);
        const bool ok=QueryFullProcessImageNameW(process,0,path,&length)!=FALSE;
        CloseHandle(process);
        if (!ok || !created) continue;
        result.push_back({item.th32ProcessID,created,item.szExeFile,path,architecture_of(item.th32ProcessID),recognized(item.szExeFile)});
    } while (Process32NextW(snapshot,&item));
    CloseHandle(snapshot);
    std::sort(result.begin(),result.end(),[](const auto& a,const auto& b) {
        if (a.recognized!=b.recognized) return a.recognized>b.recognized;
        return _wcsicmp(a.name.c_str(),b.name.c_str())<0;
    });
    return result;
}
std::vector<CaptureApp> capture_applications() { return scan_applications(nullptr,true,0,true); }
struct CaptureShield::Impl {
    struct Target {
        HANDLE mapping=nullptr,process=nullptr,injector=nullptr;
        std::wstring architecture;
        ULONGLONG deadline=0;
        capture_hook::State* state=nullptr;
        std::wstring name,path;
        ULONGLONG attempted=0;
        DWORD error=0;
        ULONGLONG retry_at=0;
        bool attached=false,wanted=true;
        ~Target() {
            if (injector) {
                if (WaitForSingleObject(injector,0)!=WAIT_OBJECT_0) {
                    TerminateProcess(injector,ERROR_CANCELLED); WaitForSingleObject(injector,1000);
                }
                CloseHandle(injector);
            }
            if (state) { InterlockedExchange(&state->active,0); UnmapViewOfFile(state); }
            if (mapping) CloseHandle(mapping);
            if (process) CloseHandle(process);
        }
    };
    mutable std::mutex lock;
    std::atomic_bool running{false};
    std::atomic<DWORD> fatal_error{0};
    std::thread worker;
    std::map<std::pair<DWORD,std::uint64_t>,std::unique_ptr<Target>> targets;
    std::map<std::wstring,std::unique_ptr<Payload>> payloads;
    std::map<std::wstring,capture_hook::GpuSlots> gpu_slots;
    std::vector<CaptureApp> applications;
    std::vector<std::pair<DWORD,std::uint64_t>> excluded;
    DWORD test_pid=0;
    bool automatic=true;
    bool session_wide=false;
    unsigned discovered=0;
    std::vector<BYTE> owner_sid;
    struct Observation {
        HANDLE process=nullptr;
        CaptureApp app;
        bool eligible=false;
        ULONGLONG retry_at=0;
        ~Observation() { if (process) CloseHandle(process); }
    };
    std::map<DWORD,std::unique_ptr<Observation>> observations;

    std::vector<CaptureApp> discover_session() {
        std::vector<CaptureApp> result;
        DWORD own_session=0; ProcessIdToSessionId(GetCurrentProcessId(),&own_session);
        const auto snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
        if (snapshot==INVALID_HANDLE_VALUE) return result;
        std::set<DWORD> live;
        PROCESSENTRY32W item{sizeof(item)};
        if (Process32FirstW(snapshot,&item)) do {
            const DWORD pid=item.th32ProcessID;
            if (test_pid && pid!=test_pid) continue;
            if (!pid || pid==GetCurrentProcessId()) continue;
            if (!test_pid && (system_component(item.szExeFile) || item.th32ParentProcessID==GetCurrentProcessId())) continue;
            DWORD session=0;
            if (!ProcessIdToSessionId(pid,&session) || session!=own_session) continue;
            live.insert(pid);
            auto& entry=observations[pid];
            if (entry && entry->process && WaitForSingleObject(entry->process,0)==WAIT_TIMEOUT) {
                if (entry->eligible) result.push_back(entry->app);
                continue;
            }
            if (entry && !entry->process && GetTickCount64()<entry->retry_at) continue;
            entry=std::make_unique<Observation>();
            entry->process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,pid);
            if (!entry->process) { entry->retry_at=GetTickCount64()+15000; continue; }
            auto sid=user_sid(entry->process);
            if (sid.empty() || !EqualSid(sid.data(),owner_sid.data())) continue;
            const auto created=capture_hook::creation_time(entry->process);
            std::wstring path(32768,L'\0'); DWORD length=static_cast<DWORD>(path.size());
            if (!created || !QueryFullProcessImageNameW(entry->process,0,path.data(),&length)) continue;
            path.resize(length);
            entry->app={pid,created,item.szExeFile,std::move(path),architecture_of(pid),recognized(item.szExeFile)};
            entry->eligible=true; result.push_back(entry->app);
        } while (Process32NextW(snapshot,&item));
        CloseHandle(snapshot);
        for (auto it=observations.begin();it!=observations.end();) {
            if (!live.count(it->first)) it=observations.erase(it); else ++it;
        }
        std::sort(result.begin(),result.end(),[](const auto& a,const auto& b) {
            if (a.recognized!=b.recognized) return a.recognized>b.recognized;
            return a.created>b.created;
        });
        return result;
    }

    bool wanted(const CaptureApp& app) const {
        if (test_pid) return app.pid==test_pid;
        if (session_wide) return true;
        for (const auto& identity : excluded) if (identity.first==app.pid && identity.second==app.created) return false;
        if (automatic && app.recognized) return true;
        return std::any_of(applications.begin(),applications.end(),[&](const auto& target) { return target.pid==app.pid && target.created==app.created; });
    }
    DWORD attach(const CaptureApp& app,Target& target) {
        auto& payload=payloads[app.architecture];
        DWORD error=0;
        if (!payload) {
            payload=std::make_unique<Payload>();
            if (!prepare_capture_payload(app.architecture,*payload,error)) { payload.reset(); return error; }
        }
        if (!target.mapping) {
            target.name=L"Local\\AkashaVeil.Capture."+std::to_wstring(capture_hook::protocol)+L"."+std::to_wstring(app.pid)+L"."+std::to_wstring(app.created);
            const auto mutex=CreateMutexW(nullptr,FALSE,(target.name+L".Lock").c_str());
            if (!mutex) return GetLastError();
            const auto wait=WaitForSingleObject(mutex,0);
            if (wait!=WAIT_OBJECT_0 && wait!=WAIT_ABANDONED) { CloseHandle(mutex); return ERROR_BUSY; }
            target.mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(capture_hook::State),target.name.c_str());
            const bool existed=GetLastError()==ERROR_ALREADY_EXISTS;
            if (target.mapping) target.state=static_cast<capture_hook::State*>(MapViewOfFile(target.mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(capture_hook::State)));
            if (!target.state) error=GetLastError();
            if (!error && existed && target.state->owner_pid!=GetCurrentProcessId()) {
                const auto owner=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,target.state->owner_pid);
                if (owner) {
                    if (WaitForSingleObject(owner,0)==WAIT_TIMEOUT && capture_hook::creation_time(owner)==target.state->owner_created) error=ERROR_BUSY;
                    CloseHandle(owner);
                }
            }
            if (!error) {
                InterlockedExchange(&target.state->active,0);
                target.state->version=capture_hook::protocol;
                target.state->owner_pid=GetCurrentProcessId();
                target.state->owner_created=capture_hook::creation_time(GetCurrentProcess());
                target.state->target_pid=app.pid; target.state->target_created=app.created;
                if (const auto slots=gpu_slots.find(app.architecture);slots!=gpu_slots.end()) {
                    target.state->slots=slots->second; target.state->reserved|=1;
                }
            }
            ReleaseMutex(mutex); CloseHandle(mutex);
            if (error) {
                if (target.state) { UnmapViewOfFile(target.state); target.state=nullptr; }
                if (target.mapping) { CloseHandle(target.mapping); target.mapping=nullptr; }
                return error;
            }
        }
        std::wstring command=quoted(payload->worker_path)+L" "+std::to_wstring(app.pid)+L" "+std::to_wstring(app.created)
            +L" "+quoted(payload->hook_path)+L" "+quoted(target.name);
        STARTUPINFOW startup{sizeof(startup)}; PROCESS_INFORMATION process{};
        if (!CreateProcessW(payload->worker_path.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,payload->directory.c_str(),&startup,&process)) return GetLastError();
        CloseHandle(process.hThread);
        target.injector=process.hProcess;
        target.architecture=app.architecture;
        target.deadline=GetTickCount64()+15000;
        return ERROR_SUCCESS;
    }
    bool finish_attach(Target& target) {
        if (!target.injector) return false;
        const auto wait=WaitForSingleObject(target.injector,0);
        if (wait==WAIT_TIMEOUT && running && GetTickCount64()<target.deadline) return false;
        DWORD result=ERROR_TIMEOUT;
        if (wait==WAIT_OBJECT_0) GetExitCodeProcess(target.injector,&result);
        else {
            TerminateProcess(target.injector,ERROR_CANCELLED);
            WaitForSingleObject(target.injector,1000);
            if (!running) result=ERROR_CANCELLED;
        }
        CloseHandle(target.injector); target.injector=nullptr;
        if (target.state && (target.state->reserved&1)) gpu_slots[target.architecture]=target.state->slots;
        if (!result && (!target.state || !target.state->ready)) result=ERROR_NOT_SUPPORTED;
        {
            std::lock_guard<std::mutex> guard(lock);
            target.error=result; target.attached=result==ERROR_SUCCESS;
            target.retry_at=result?GetTickCount64()+60000:0;
            if (target.state) InterlockedExchange(&target.state->active,running && target.attached?1:0);
        }
        return true;
    }
    void loop() {
        std::vector<CaptureApp> apps;
        ULONGLONG next_scan=0;
        while (running) {
            const auto now=GetTickCount64();
            if (now>=next_scan) {
                apps=session_wide?discover_session():scan_applications(&applications,automatic,test_pid,false);
                next_scan=now+500;
                std::lock_guard<std::mutex> guard(lock);
                discovered=static_cast<unsigned>(apps.size());
                for (auto& [key,target]:targets) target->wanted=false;
                for (const auto& app:apps) if (auto found=targets.find({app.pid,app.created});found!=targets.end()) found->second->wanted=true;
            }
            unsigned connecting=0;
            for (auto& [key,target]:targets) {
                finish_attach(*target);
                if (target->injector) ++connecting;
            }
            // A slow loader consumes one slot, never the discovery/connection loop.
            // Keep process creation bounded on the user's desktop.
            for (const auto& app:apps) {
                if (!running) break;
                if (!wanted(app)) continue;
                Target* target=nullptr;
                {
                    std::lock_guard<std::mutex> guard(lock);
                    auto& entry=targets[{app.pid,app.created}];
                    if (!entry) {
                        entry=std::make_unique<Target>(); entry->path=app.name;
                        entry->process=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,app.pid);
                        if (!entry->process) { entry->error=GetLastError(); entry->retry_at=now+60000; }
                    }
                    target=entry.get(); target->wanted=true;
                    if (target->process && WaitForSingleObject(target->process,0)==WAIT_OBJECT_0) continue;
                    if (target->attached) { if (target->state) InterlockedExchange(&target->state->active,1); continue; }
                    if (target->injector || now<target->retry_at || connecting>=(app.recognized?4u:3u)) continue;
                    if (!target->process) {
                        target->process=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,app.pid);
                        if (!target->process) { target->error=GetLastError(); target->retry_at=now+60000; continue; }
                    }
                    target->attempted=GetTickCount64(); target->error=0;
                }
                const auto error=attach(app,*target);
                if (!error) ++connecting;
                else {
                    std::lock_guard<std::mutex> guard(lock);
                    target->error=error; target->retry_at=GetTickCount64()+(error==ERROR_BUSY?1000:60000);
                }
            }
            // Erase exited targets outside the report lock: terminating an owned
            // broker must not hold up status reads on the UI thread.
            std::vector<std::unique_ptr<Target>> retired;
            {
                std::lock_guard<std::mutex> guard(lock);
                for (auto it=targets.begin();it!=targets.end();) {
                    if (!it->second->wanted || (it->second->process && WaitForSingleObject(it->second->process,0)==WAIT_OBJECT_0)) {
                        retired.push_back(std::move(it->second)); it=targets.erase(it);
                    } else ++it;
                }
            }
            retired.clear();
            Sleep(connecting?20:50);
        }
        for (auto& [key,target]:targets) finish_attach(*target);
        std::lock_guard<std::mutex> guard(lock);
        for (const auto& [key,target]:targets) if (target->state) InterlockedExchange(&target->state->active,0);
    }

};
CaptureShield::CaptureShield():impl_(std::make_unique<Impl>()) {}
CaptureShield::~CaptureShield() { stop(); }
bool CaptureShield::start(const std::vector<CaptureApp>& applications,DWORD& error,DWORD test_pid,bool automatic) {
    return begin(applications,error,test_pid,automatic,false);
}
bool CaptureShield::start_auto(DWORD& error,DWORD test_pid) { return begin({},error,test_pid,false,true); }
bool CaptureShield::begin(const std::vector<CaptureApp>& applications,DWORD& error,DWORD test_pid,bool automatic,bool session_wide) {
    if (active()) return true;
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->applications=applications; impl_->test_pid=test_pid; impl_->automatic=automatic; impl_->session_wide=session_wide;
    impl_->owner_sid=user_sid(GetCurrentProcess());
    if (impl_->owner_sid.empty()) { error=ERROR_ACCESS_DENIED; return false; }
    {
        std::lock_guard<std::mutex> guard(impl_->lock);
        impl_->targets.clear(); impl_->discovered=0;
    }
    impl_->observations.clear();
    impl_->excluded.clear();
    for (const auto& app : scan_applications(&applications,automatic,test_pid,false)) if (app.recognized
        && std::none_of(applications.begin(),applications.end(),[&](const auto& target) { return target.pid==app.pid && target.created==app.created; }))
        impl_->excluded.emplace_back(app.pid,app.created);
    impl_->running=true;
    impl_->fatal_error=0;
    try { impl_->worker=std::thread([this] {
        try { impl_->loop(); }
        catch (...) {
            impl_->fatal_error=ERROR_NOT_ENOUGH_MEMORY;
            impl_->running=false;
            std::lock_guard<std::mutex> guard(impl_->lock);
            for (const auto& [key,target] : impl_->targets) if (target->state) InterlockedExchange(&target->state->active,0);
        }
    }); }
    catch (...) { impl_->running=false; error=ERROR_NOT_ENOUGH_MEMORY; return false; }
    error=ERROR_SUCCESS; return true;
}
void CaptureShield::stop() {
    impl_->running=false;
    if (impl_->worker.joinable()) impl_->worker.join();
    {
        std::lock_guard<std::mutex> guard(impl_->lock);
        for (const auto& [key,target] : impl_->targets) if (target->state) InterlockedExchange(&target->state->active,0);
    }
    // Also handle the exceptional path out of loop(), which may still own brokers.
    for (const auto& [key,target]:impl_->targets) if (target->injector && WaitForSingleObject(target->injector,0)!=WAIT_OBJECT_0)
        TerminateProcess(target->injector,ERROR_CANCELLED);
    for (const auto& [key,target]:impl_->targets) if (target->injector) {
        WaitForSingleObject(target->injector,1000); CloseHandle(target->injector); target->injector=nullptr;
    }
}
bool CaptureShield::active() const { return impl_->running; }
CaptureShieldReport CaptureShield::report() const {
    CaptureShieldReport result;
    result.error=impl_->fatal_error;
    std::lock_guard<std::mutex> guard(impl_->lock);
    result.discovered=impl_->discovered;
    for (const auto& [key,target] : impl_->targets) {
        if (!target->wanted) continue;
        if (!target->process || WaitForSingleObject(target->process,0)!=WAIT_TIMEOUT) continue;
        if (target->attached && target->state && target->state->active) {
            ++result.attached;
            result.gdi_frames+=target->state->gdi_frames;
            result.dxgi_frames+=target->state->dxgi_frames;
            result.wgc_frames+=target->state->wgc_frames;
            if (target->state->error) { result.error=target->state->error; result.application=target->path; }
        } else if (target->error) {
            ++result.failed; result.error=target->error; result.application=target->path;
        }
    }
    result.pending=result.discovered>result.attached+result.failed?result.discovered-result.attached-result.failed:0;
    return result;
}
}
