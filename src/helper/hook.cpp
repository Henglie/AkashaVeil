// SPDX-License-Identifier: Apache-2.0
#include <windows.h>
#include "helper/protocol.h"

#if defined(_M_IX86)
#pragma comment(linker, "/EXPORT:AkashaVeilHook=_AkashaVeilHook@12")
#pragma comment(linker, "/EXPORT:AvAutoConfigure=_AvAutoConfigure@4")
#pragma comment(linker, "/EXPORT:AvAutoBefore=_AvAutoBefore@12")
#pragma comment(linker, "/EXPORT:AvAutoAfter=_AvAutoAfter@12")
#endif

// Each controller materializes a uniquely named DLL. Windows shares only this
// configuration section across its copies, never pointers to private memory.
#pragma section(".avauto", read, write, shared)
__declspec(allocate(".avauto")) AvAutoWindowConfig auto_config = {};
#pragma comment(linker,"/SECTION:.avauto,RWS")
namespace {
bool eligible_process() {
    static volatile LONG cached=0;
    const auto known=InterlockedCompareExchange(&cached,0,0);
    if (known) return known>0;
    wchar_t path[MAX_PATH];
    const auto length=GetModuleFileNameW(nullptr,path,MAX_PATH);
    if (!length || length>=MAX_PATH) return false;
    const wchar_t* name=path;
    for (const auto* p=path;*p;++p) if (*p==L'\\' || *p==L'/') name=p+1;
    const wchar_t* excluded[]={L"explorer.exe",L"dwm.exe",L"csrss.exe",L"winlogon.exe",L"lsass.exe",
        L"services.exe",L"svchost.exe",L"sihost.exe",L"ctfmon.exe",L"TextInputHost.exe",
        L"StartMenuExperienceHost.exe",L"ShellExperienceHost.exe",L"SearchHost.exe",L"SearchApp.exe",
        L"RuntimeBroker.exe",L"ApplicationFrameHost.exe",L"taskhostw.exe",L"conhost.exe",L"OpenConsole.exe"};
    for (const auto* item:excluded) if (!lstrcmpiW(name,item)) { InterlockedExchange(&cached,-1); return false; }
    const auto owner=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,auto_config.owner_pid);
    HANDLE own_token=nullptr,owner_token=nullptr;
    alignas(TOKEN_USER) BYTE own[256],other[256]; DWORD count=0;
    bool allowed=owner && OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&own_token)
        && OpenProcessToken(owner,TOKEN_QUERY,&owner_token)
        && GetTokenInformation(own_token,TokenUser,own,sizeof(own),&count)
        && GetTokenInformation(owner_token,TokenUser,other,sizeof(other),&count)
        && EqualSid(reinterpret_cast<TOKEN_USER*>(own)->User.Sid,reinterpret_cast<TOKEN_USER*>(other)->User.Sid);
    if (own_token) CloseHandle(own_token);
    if (owner_token) CloseHandle(owner_token);
    if (owner) CloseHandle(owner);
    InterlockedExchange(&cached,allowed?1:-1);
    return allowed;
}
bool live_owner() {
    const auto mode=InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&auto_config.mode),0,0);
    if (!auto_config.owner_pid || (mode!=1 && mode!=0x11)) return false;
    const auto owner=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,auto_config.owner_pid);
    if (!owner) return false;
    FILETIME created,exited,kernel,user;
    const bool live=WaitForSingleObject(owner,0)==WAIT_TIMEOUT && GetProcessTimes(owner,&created,&exited,&kernel,&user)
        && ((static_cast<ULONGLONG>(created.dwHighDateTime)<<32)|created.dwLowDateTime)==auto_config.owner_created;
    CloseHandle(owner); return live;
}
void auto_message(HWND hwnd,UINT message,LPARAM data,bool after) {
    if (message!=WM_NCCREATE && message!=WM_CREATE && message!=WM_SHOWWINDOW
        && message!=WM_WINDOWPOSCHANGING && message!=WM_NCDESTROY) return;
    DWORD pid=0;
    // Cross-bitness global callbacks can run in the installer instead. Never
    // claim protection from there: only the owning thread may set affinity.
    if (GetWindowThreadProcessId(hwnd,&pid)!=GetCurrentThreadId() || pid!=GetCurrentProcessId()
        || pid==auto_config.owner_pid || (auto_config.test_pid && pid!=auto_config.test_pid)) return;
    wchar_t pending_property[96];
    wsprintfW(pending_property,L"Henglie.AkashaVeil.NewWindow.%lu.%08lx%08lx.%lu",auto_config.owner_pid,
        static_cast<DWORD>(auto_config.owner_created>>32),static_cast<DWORD>(auto_config.owner_created),auto_config.generation);
    if (message==WM_NCDESTROY) { RemovePropW(hwnd,pending_property); return; }
    if (GetWindowLongPtrW(hwnd,GWL_STYLE)&WS_CHILD) return;
    if (GetAncestor(hwnd,GA_ROOT)!=hwnd || !eligible_process()) return;
    if (!after && message==WM_NCCREATE && live_owner())
        SetPropW(hwnd,pending_property,reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(auto_config.generation)));
    if (reinterpret_cast<ULONG_PTR>(GetPropW(hwnd,pending_property))!=auto_config.generation || !auto_config.generation) return;
    if (!((after && message==WM_CREATE) || (!after && message==WM_SHOWWINDOW)
        || (!after && message==WM_WINDOWPOSCHANGING && data
            && (reinterpret_cast<WINDOWPOS*>(data)->flags&SWP_SHOWWINDOW)))) return;
    if (!live_owner()) { RemovePropW(hwnd,pending_property); return; }
    const auto mode=static_cast<DWORD>(InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&auto_config.mode),0,0));
    if (mode!=1 && mode!=0x11) { RemovePropW(hwnd,pending_property); return; }
    // Remove before applying so nested messages cannot recurse into protection.
    RemovePropW(hwnd,pending_property);
    bool ok=SetWindowDisplayAffinity(hwnd,mode)!=FALSE;
    DWORD error=ok?ERROR_SUCCESS:GetLastError(),actual=0;
    if (ok && (!GetWindowDisplayAffinity(hwnd,&actual) || (actual!=mode && !(mode==0x11 && actual==1)))) {
        ok=false; error=ERROR_INVALID_STATE;
    }
    if (!ok) SetPropW(hwnd,pending_property,reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(auto_config.generation)));
    PostMessageW(reinterpret_cast<HWND>(static_cast<ULONG_PTR>(auto_config.notify_window)),auto_config.message,
        reinterpret_cast<WPARAM>(hwnd),error);
}
}
extern "C" __declspec(dllexport) DWORD WINAPI AvAutoConfigure(const AvAutoWindowConfig* config) {
    if (!config || config->size!=sizeof(AvAutoWindowConfig)) return ERROR_INVALID_PARAMETER;
    if (config->mode && config->mode!=1 && config->mode!=0x11) return ERROR_INVALID_PARAMETER;
    if (!config->owner_pid || !config->owner_created || !config->generation) return ERROR_INVALID_PARAMETER;
    if (auto_config.owner_pid) {
        if (auto_config.owner_pid!=config->owner_pid || auto_config.owner_created!=config->owner_created
            || auto_config.generation!=config->generation || auto_config.notify_window!=config->notify_window
            || auto_config.test_pid!=config->test_pid) return ERROR_BUSY;
    } else {
        // Published once, before installing hooks. Only mode changes afterwards.
        auto_config=*config;
    }
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&auto_config.mode),static_cast<LONG>(config->mode));
    return ERROR_SUCCESS;
}
extern "C" __declspec(dllexport) LRESULT CALLBACK AvAutoBefore(int code,WPARAM wp,LPARAM lp) {
    if (code>=0 && lp) {
        const auto* message=reinterpret_cast<const CWPSTRUCT*>(lp);
        auto_message(message->hwnd,message->message,message->lParam,false);
    }
    return CallNextHookEx(nullptr,code,wp,lp);
}
extern "C" __declspec(dllexport) LRESULT CALLBACK AvAutoAfter(int code,WPARAM wp,LPARAM lp) {
    if (code>=0 && lp) {
        const auto* message=reinterpret_cast<const CWPRETSTRUCT*>(lp);
        if (message->message!=WM_CREATE || message->lResult!=-1)
            auto_message(message->hwnd,message->message,message->lParam,true);
    }
    return CallNextHookEx(nullptr,code,wp,lp);
}
extern "C" __declspec(dllexport) LRESULT CALLBACK AkashaVeilHook(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0 && lparam) {
        const auto* message = reinterpret_cast<const CWPSTRUCT*>(lparam);
        const UINT id = RegisterWindowMessageW(AV_CAPTURE_MESSAGE);
        if (id && message->message == id && message->wParam == GetCurrentProcessId()
            && (message->lParam == 0 || message->lParam == 1 || message->lParam == 0x11)
            && GetAncestor(message->hwnd, GA_ROOT) == message->hwnd) {
            DWORD pid = 0;
            GetWindowThreadProcessId(message->hwnd, &pid);
            if (pid == GetCurrentProcessId()) SetWindowDisplayAffinity(message->hwnd, static_cast<DWORD>(message->lParam));
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
