// SPDX-License-Identifier: Apache-2.0
// A matching-architecture, short-lived broker. No system-wide hook or service.
#include "helper/capture_protocol.h"
#include <tlhelp32.h>
#include <shellapi.h>
#include <string>
#include <cwchar>

namespace {
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
};
std::uintptr_t remote_module(DWORD pid,const wchar_t* name) {
    for (int attempt=0;attempt<8;++attempt) {
        Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPMODULE|TH32CS_SNAPMODULE32,pid)};
        if (snapshot.value==INVALID_HANDLE_VALUE) { Sleep(15); continue; }
        MODULEENTRY32W item{sizeof(item)};
        if (Module32FirstW(snapshot.value,&item)) do {
            if (!_wcsicmp(item.szModule,name)) return reinterpret_cast<std::uintptr_t>(item.modBaseAddr);
        } while (Module32NextW(snapshot.value,&item));
        break;
    }
    return 0;
}
DWORD call(HANDLE process,std::uintptr_t function,const std::wstring& argument) {
    const auto bytes=(argument.size()+1)*sizeof(wchar_t);
    void* memory=VirtualAllocEx(process,nullptr,bytes,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    if (!memory) return GetLastError();
    SIZE_T written=0;
    if (!WriteProcessMemory(process,memory,argument.c_str(),bytes,&written) || written!=bytes) {
        const DWORD error=GetLastError(); VirtualFreeEx(process,memory,0,MEM_RELEASE); return error?error:ERROR_WRITE_FAULT;
    }
    Handle thread{CreateRemoteThread(process,nullptr,0,reinterpret_cast<LPTHREAD_START_ROUTINE>(function),memory,0,nullptr)};
    if (!thread.value) { const auto error=GetLastError(); VirtualFreeEx(process,memory,0,MEM_RELEASE); return error; }
    // Do not free another thread's argument if its loader is still using it.
    if (WaitForSingleObject(thread.value,6000)!=WAIT_OBJECT_0) return ERROR_TIMEOUT;
    DWORD result=0;
    const bool ok=GetExitCodeThread(thread.value,&result)!=FALSE;
    VirtualFreeEx(process,memory,0,MEM_RELEASE);
    return ok?result:ERROR_GEN_FAILURE;
}
DWORD inject(DWORD pid,std::uint64_t created,const wchar_t* dll,const wchar_t* mapping) {
    Handle process{OpenProcess(PROCESS_CREATE_THREAD|PROCESS_QUERY_INFORMATION|PROCESS_VM_OPERATION|PROCESS_VM_WRITE|PROCESS_VM_READ|SYNCHRONIZE,FALSE,pid)};
    if (!process.value) return GetLastError();
    if (!created || av::capture_hook::creation_time(process.value)!=created) return ERROR_INVALID_PARAMETER;
    {
        Handle shared{OpenFileMappingW(FILE_MAP_ALL_ACCESS,FALSE,mapping)};
        if (!shared.value) return GetLastError();
        auto* state=static_cast<av::capture_hook::State*>(MapViewOfFile(shared.value,FILE_MAP_ALL_ACCESS,0,0,sizeof(av::capture_hook::State)));
        if (!state) return GetLastError();
        if (state->version!=av::capture_hook::protocol || state->target_pid!=pid || state->target_created!=created) {
            UnmapViewOfFile(state); return ERROR_INVALID_DATA;
        }
        if (!(state->reserved&1)) {
            av::capture_hook::probe_gpu_slots(state->slots);
            state->reserved|=1;
        }
        UnmapViewOfFile(state);
    }
    // Resolve forwarded LoadLibraryW against the actual containing module.
    const auto load=GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"LoadLibraryW");
    MEMORY_BASIC_INFORMATION region{};
    wchar_t local_path[32768]{};
    if (!load || !VirtualQuery(reinterpret_cast<void*>(load),&region,sizeof(region))
        || !GetModuleFileNameW(static_cast<HMODULE>(region.AllocationBase),local_path,32768)) return ERROR_PROC_NOT_FOUND;
    const auto* base=wcsrchr(local_path,L'\\');
    const auto remote=remote_module(pid,base?base+1:local_path);
    if (!remote) return ERROR_MOD_NOT_FOUND;
    wchar_t full[32768]{}, self[32768]{};
    if (!GetFullPathNameW(dll,32768,full,nullptr) || !GetModuleFileNameW(nullptr,self,32768)) return ERROR_BAD_PATHNAME;
    const auto* slash=wcsrchr(full,L'\\');
    auto* own_slash=wcsrchr(self,L'\\');
    if (!slash || !own_slash) return ERROR_BAD_PATHNAME;
    *own_slash=0;
    if (_wcsicmp(std::wstring(full,static_cast<std::size_t>(slash-full)).c_str(),self)) return ERROR_ACCESS_DENIED;
    Handle lock{CreateFileW(full,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
    if (lock.value==INVALID_HANDLE_VALUE) return GetLastError();
    const auto attributes=GetFileAttributesW(full);
    if (attributes==INVALID_FILE_ATTRIBUTES || attributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_BAD_PATHNAME;
    // Map without running the capture DLL in the broker.
    const auto local=LoadLibraryExW(full,nullptr,DONT_RESOLVE_DLL_REFERENCES);
    if (!local) return GetLastError();
    const auto start=GetProcAddress(local,"AvCaptureStart");
    const auto offset=reinterpret_cast<std::uintptr_t>(start)-reinterpret_cast<std::uintptr_t>(local);
    FreeLibrary(local);
    if (!start) return ERROR_PROC_NOT_FOUND;
    auto loaded=remote_module(pid,slash+1);
    if (!loaded) {
        call(process.value,remote+reinterpret_cast<std::uintptr_t>(load)-reinterpret_cast<std::uintptr_t>(region.AllocationBase),full);
        loaded=remote_module(pid,slash+1);
        if (!loaded) return ERROR_DLL_INIT_FAILED;
    }
    return call(process.value,loaded+offset,mapping);
}
}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int) {
    int argc=0;
    auto** argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    DWORD result=ERROR_INVALID_PARAMETER;
    if (argv && argc==5) {
        wchar_t *a=nullptr,*b=nullptr;
        const auto pid=wcstoul(argv[1],&a,10);
        const auto created=_wcstoui64(argv[2],&b,10);
        if (pid && a && !*a && b && !*b && argv[4][0]) result=inject(pid,created,argv[3],argv[4]);
    }
    if (argv) LocalFree(argv);
    return static_cast<int>(result);
}
