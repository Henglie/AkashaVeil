// SPDX-License-Identifier: Apache-2.0
#include "helper/capture_runtime.h"
#include <tlhelp32.h>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <roapi.h>

namespace av::capture_hook {
namespace {
// These imports in this DLL remain untouched, providing stable pass-throughs.
bool capture_dc(HDC destination,HDC source) {
    return destination && source && destination!=source
        && GetObjectType(destination)==OBJ_MEMDC && GetObjectType(source)==OBJ_DC
        && GetDeviceCaps(source,TECHNOLOGY)==DT_RASDISPLAY;
}
BOOL draw(HDC destination,int x,int y,int width,int height) {
    if (width<=0 || height<=0) return FALSE;
    try {
        const auto pixels=image(width,height);
        if (pixels) {
            BITMAPINFO info{};
            info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth=width; info.bmiHeader.biHeight=-height;
            info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32;
            if (StretchDIBits(destination,x,y,width,height,0,0,width,height,pixels->bgra.data(),&info,DIB_RGB_COLORS,SRCCOPY)!=GDI_ERROR) {
                InterlockedIncrement(&state->gdi_frames);
                return TRUE;
            }
        }
    } catch (...) {}
    InterlockedExchange(&state->error,ERROR_NOT_ENOUGH_MEMORY);
    // Never return the source pixels when an armed replacement cannot render.
    return PatBlt(destination,x,y,width,height,BLACKNESS);
}
BOOL WINAPI copy(HDC dst,int x,int y,int w,int h,HDC src,int sx,int sy,DWORD rop) {
    if (enabled() && capture_dc(dst,src)) return draw(dst,x,y,w,h);
    return BitBlt(dst,x,y,w,h,src,sx,sy,rop);
}
BOOL WINAPI stretch(HDC dst,int x,int y,int w,int h,HDC src,int sx,int sy,int sw,int sh,DWORD rop) {
    if (enabled() && capture_dc(dst,src)) return draw(dst,x,y,w,h);
    return StretchBlt(dst,x,y,w,h,src,sx,sy,sw,sh,rop);
}
BOOL WINAPI print(HWND window,HDC dst,UINT flags) {
    if (enabled() && window && GetObjectType(dst)==OBJ_MEMDC) {
        RECT area{};
        if (!(flags&PW_CLIENTONLY)) GetWindowRect(window,&area); else GetClientRect(window,&area);
        return draw(dst,0,0,area.right-area.left,area.bottom-area.top);
    }
    return PrintWindow(window,dst,flags);
}
void scan();
FARPROC WINAPI resolve(HMODULE library,LPCSTR name);
HRESULT WINAPI activate_factory(HSTRING name,REFIID iid,void** result) {
    const auto status=RoGetActivationFactory(name,iid,result);
    install_gpu(); return status;
}
HRESULT WINAPI activate_instance(HSTRING name,IInspectable** result) {
    const auto status=RoActivateInstance(name,result);
    install_gpu(); return status;
}
HMODULE WINAPI load_w(LPCWSTR path) { const auto result=LoadLibraryW(path); if (result) scan(); return result; }
HMODULE WINAPI load_a(LPCSTR path) { const auto result=LoadLibraryA(path); if (result) scan(); return result; }
HMODULE WINAPI load_ex_w(LPCWSTR path,HANDLE file,DWORD flags) {
    const auto result=LoadLibraryExW(path,file,flags);
    if (result && !(flags&(LOAD_LIBRARY_AS_DATAFILE|LOAD_LIBRARY_AS_IMAGE_RESOURCE|DONT_RESOLVE_DLL_REFERENCES))) scan();
    return result;
}
HMODULE WINAPI load_ex_a(LPCSTR path,HANDLE file,DWORD flags) {
    const auto result=LoadLibraryExA(path,file,flags);
    if (result && !(flags&(LOAD_LIBRARY_AS_DATAFILE|LOAD_LIBRARY_AS_IMAGE_RESOURCE|DONT_RESOLVE_DLL_REFERENCES))) scan();
    return result;
}
void* replacement(const char* name) {
    if (!std::strcmp(name,"BitBlt")) return reinterpret_cast<void*>(&copy);
    if (!std::strcmp(name,"StretchBlt")) return reinterpret_cast<void*>(&stretch);
    if (!std::strcmp(name,"PrintWindow")) return reinterpret_cast<void*>(&print);
    if (!std::strcmp(name,"GetProcAddress")) return reinterpret_cast<void*>(&resolve);
    if (!std::strcmp(name,"LoadLibraryW")) return reinterpret_cast<void*>(&load_w);
    if (!std::strcmp(name,"LoadLibraryA")) return reinterpret_cast<void*>(&load_a);
    if (!std::strcmp(name,"LoadLibraryExW")) return reinterpret_cast<void*>(&load_ex_w);
    if (!std::strcmp(name,"LoadLibraryExA")) return reinterpret_cast<void*>(&load_ex_a);
    if (!std::strcmp(name,"RoGetActivationFactory")) return reinterpret_cast<void*>(&activate_factory);
    if (!std::strcmp(name,"RoActivateInstance")) return reinterpret_cast<void*>(&activate_instance);
    return nullptr;
}
FARPROC WINAPI resolve(HMODULE library,LPCSTR name) {
    const auto real=GetProcAddress(library,name);
    install_gpu();
    if (!real || reinterpret_cast<ULONG_PTR>(name)<=0xffff) return real;
    const auto hook=replacement(name);
    if (!hook) return real;
    // Do not replace a same-named export supplied by an unrelated plug-in.
    const auto g=GetModuleHandleW(L"gdi32.dll"),u=GetModuleHandleW(L"user32.dll"),k=GetModuleHandleW(L"kernel32.dll"),r=GetModuleHandleW(L"combase.dll");
    if (real==GetProcAddress(g,name) || real==GetProcAddress(u,name) || real==GetProcAddress(k,name) || real==GetProcAddress(r,name))
        return reinterpret_cast<FARPROC>(hook);
    return real;
}
bool patch_imports(HMODULE library) {
    auto* base=reinterpret_cast<BYTE*>(library);
    const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<64 || dos->e_lfanew>1048576) return false;
    const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS*>(base+dos->e_lfanew);
    if (nt->Signature!=IMAGE_NT_SIGNATURE) return false;
    const auto size=nt->OptionalHeader.SizeOfImage;
    const auto valid=[&](std::uint64_t offset,std::size_t bytes) { return offset<size && bytes<=size-offset; };
    const auto name_at=[&](DWORD offset) -> const char* {
        if (!valid(offset,1)) return nullptr;
        const auto* value=reinterpret_cast<const char*>(base+offset);
        return std::memchr(value,0,size-offset)?value:nullptr;
    };
    const auto system_library=[](const char* name) {
        return name && (!_stricmp(name,"gdi32.dll") || !_stricmp(name,"user32.dll")
            || !_stricmp(name,"kernel32.dll") || !_stricmp(name,"kernelbase.dll") || !_stricmp(name,"combase.dll")
            || !_strnicmp(name,"api-ms-win-",11) || !_strnicmp(name,"ext-ms-win-",11));
    };
    bool patched=false;
    const auto table=[&](DWORD names_rva,DWORD addresses_rva) {
        if (!names_rva || !addresses_rva) return;
        for (std::size_t index=0;;++index) {
            const auto n=static_cast<std::uint64_t>(names_rva)+index*sizeof(IMAGE_THUNK_DATA);
            const auto a=static_cast<std::uint64_t>(addresses_rva)+index*sizeof(IMAGE_THUNK_DATA);
            if (!valid(n,sizeof(IMAGE_THUNK_DATA)) || !valid(a,sizeof(IMAGE_THUNK_DATA))) break;
            const auto name=reinterpret_cast<const IMAGE_THUNK_DATA*>(base+n)->u1.AddressOfData;
            if (!name) break;
            if (IMAGE_SNAP_BY_ORDINAL(name) || name>MAXDWORD || !valid(name,3)) continue;
            const auto* imported=name_at(static_cast<DWORD>(name)+2);
            const auto hook=imported?replacement(imported):nullptr;
            if (!hook) continue;
            auto** slot=reinterpret_cast<void**>(base+a);
            if (*slot==hook) { patched=true; continue; }
            DWORD previous=0;
            if (VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&previous)) {
                InterlockedExchangePointer(slot,hook);
                DWORD ignored=0; VirtualProtect(slot,sizeof(void*),previous,&ignored);
                patched=true;
            }
        }
    };
    const auto ordinary=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (std::size_t offset=0;ordinary.VirtualAddress && offset+sizeof(IMAGE_IMPORT_DESCRIPTOR)<=ordinary.Size;offset+=sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        const auto rva=static_cast<std::uint64_t>(ordinary.VirtualAddress)+offset;
        if (!valid(rva,sizeof(IMAGE_IMPORT_DESCRIPTOR))) break;
        const auto* entry=reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base+rva);
        if (!entry->Name) break;
        if (system_library(name_at(entry->Name))) table(entry->OriginalFirstThunk,entry->FirstThunk);
    }
    // Already-resolved delay imports no longer pass through GetProcAddress.
    // Patch their live address table as well as ordinary imports.
    const auto delayed=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    for (std::size_t offset=0;delayed.VirtualAddress && offset+sizeof(IMAGE_DELAYLOAD_DESCRIPTOR)<=delayed.Size;offset+=sizeof(IMAGE_DELAYLOAD_DESCRIPTOR)) {
        const auto rva=static_cast<std::uint64_t>(delayed.VirtualAddress)+offset;
        if (!valid(rva,sizeof(IMAGE_DELAYLOAD_DESCRIPTOR))) break;
        const auto* entry=reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base+rva);
        if (!entry->DllNameRVA) break;
        if (entry->Attributes.AllAttributes!=1) continue;
        if (system_library(name_at(entry->DllNameRVA))) table(entry->ImportNameTableRVA,entry->ImportAddressTableRVA);
    }
    return patched;
}
void scan() {
    install_gpu();
    // Loader calls may nest. Never block another thread holding the loader lock.
    static auto& scan_lock=*new std::mutex;
    std::unique_lock<std::mutex> guard(scan_lock,std::try_to_lock);
    if (!guard.owns_lock()) return;
    const auto snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE,GetCurrentProcessId());
    if (snapshot==INVALID_HANDLE_VALUE) return;
    wchar_t system[32768]{};
    GetWindowsDirectoryW(system,32768);
    const auto length=wcslen(system);
    MODULEENTRY32W entry{sizeof(entry)};
    if (Module32FirstW(snapshot,&entry)) do {
        if (entry.hModule==module) continue;
        if (entry.hModule!=GetModuleHandleW(nullptr)
            && !_wcsnicmp(entry.szExePath,system,length) && entry.szExePath[length]==L'\\') continue;
        // Hold a reference against concurrent plug-in unload while reading PE.
        HMODULE held=nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,reinterpret_cast<LPCWSTR>(entry.modBaseAddr),&held)) {
            patch_imports(held);
            FreeLibrary(held);
        }
    } while (Module32NextW(snapshot,&entry));
    CloseHandle(snapshot);
}
}
bool install_gdi() { scan(); return true; }
}
