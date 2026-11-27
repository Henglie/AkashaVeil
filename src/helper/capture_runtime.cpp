// SPDX-License-Identifier: Apache-2.0
#include "helper/capture_runtime.h"
#include "app/screen_shield.h"
#include <objidl.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <map>
#include <mutex>
#include <cstring>

namespace av::capture_hook {
State* state=nullptr;
HMODULE module=nullptr;
namespace {
HANDLE owner=nullptr;
// The module is pinned for the consumer's lifetime. Other DLLs can still call
// capture APIs from their exit destructors: do not destroy callback state or
// call GDI+/COM cleanup under the loader lock. Windows reclaims it at exit.
auto& slots_lock=*new std::mutex;
auto& images_lock=*new std::mutex;
auto& start_lock=*new std::mutex;
auto& owner_lock=*new std::mutex;
auto& slots=*new std::map<void**,void*>;
auto& images=*new std::map<std::pair<unsigned,unsigned>,std::shared_ptr<const Pixels>>;
ULONG_PTR graphics_token=0;
Gdiplus::Bitmap* atlas=nullptr;
IStream* atlas_stream=nullptr;
HANDLE mapping=nullptr;
bool installed=false;
bool graphics_failed=false;
bool prepare_artwork() {
    if (atlas) return atlas->GetLastStatus()==Gdiplus::Ok;
    if (graphics_failed) return false;
    graphics_failed=true;
    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&graphics_token,&input,nullptr)!=Gdiplus::Ok) return false;
    const auto resource=FindResourceW(module,MAKEINTRESOURCEW(551),RT_RCDATA);
    if (!resource) return false;
    const auto* data=static_cast<const BYTE*>(LockResource(LoadResource(module,resource)));
    atlas_stream=SHCreateMemStream(data,SizeofResource(module,resource));
    if (!atlas_stream) return false;
    atlas=Gdiplus::Bitmap::FromStream(atlas_stream);
    return atlas && atlas->GetLastStatus()==Gdiplus::Ok;
}
}
bool enabled() {
    std::lock_guard<std::mutex> guard(owner_lock);
    return state && InterlockedCompareExchange(&state->active,0,0)
        && owner && WaitForSingleObject(owner,0)==WAIT_TIMEOUT;
}
void* patch_slot(void** slot,void* replacement) {
    std::lock_guard<std::mutex> guard(slots_lock);
    const auto found=slots.find(slot);
    if (found!=slots.end()) return found->second;
    DWORD previous=0;
    if (!VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&previous)) return nullptr;
    void* old=*slot;
    try { slots.emplace(slot,old); } // publish before a callback can enter
    catch (...) { DWORD ignored=0; VirtualProtect(slot,sizeof(void*),previous,&ignored); return nullptr; }
    InterlockedExchangePointer(slot,replacement);
    DWORD ignored=0;
    VirtualProtect(slot,sizeof(void*),previous,&ignored);
    return old;
}
void* saved_slot(void** slot) {
    std::lock_guard<std::mutex> guard(slots_lock);
    const auto found=slots.find(slot);
    return found==slots.end()?*slot:found->second;
}
std::shared_ptr<const Pixels> image(unsigned width,unsigned height) {
    if (width<2 || !height || width>16384 || height>16384
        || static_cast<std::uint64_t>(width)*height>32*1024*1024) return {};
    std::lock_guard<std::mutex> guard(images_lock);
    const auto key=std::make_pair(width,height);
    if (const auto found=images.find(key);found!=images.end()) return found->second;
    // Most monitored applications never capture anything. Allocate GDI+ and
    // decode the artwork only when a capture API actually requests pixels.
    if (!prepare_artwork()) return {};
    auto rendered=av::ui::render_screen_shield(*atlas,static_cast<int>(width),static_cast<int>(height));
    if (!rendered) return {};
    auto pixels=std::make_shared<Pixels>();
    pixels->width=width; pixels->height=height;
    pixels->bgra.resize(static_cast<std::size_t>(width)*height*4);
    Gdiplus::Rect bounds(0,0,width,height);
    Gdiplus::BitmapData data{};
    if (rendered->LockBits(&bounds,Gdiplus::ImageLockModeRead,PixelFormat32bppARGB,&data)!=Gdiplus::Ok) return {};
    for (unsigned y=0;y<height;++y)
        std::memcpy(pixels->bgra.data()+static_cast<std::size_t>(y)*width*4,
            static_cast<const unsigned char*>(data.Scan0)+static_cast<std::ptrdiff_t>(y)*data.Stride,width*4);
    rendered->UnlockBits(&data);
    // One shared raster per size, bounded across changing monitor layouts.
    std::uint64_t cached=static_cast<std::uint64_t>(width)*height;
    for (const auto& item : images) cached+=static_cast<std::uint64_t>(item.first.first)*item.first.second;
    if (images.size()>=3 || cached>32*1024*1024) images.clear();
    images.emplace(key,pixels);
    return pixels;
}
DWORD start(const wchar_t* name) {
    std::lock_guard<std::mutex> guard(start_lock);
    if (!name || wcsnlen(name,256)>=256) return ERROR_INVALID_PARAMETER;
    if (!mapping) {
        mapping=OpenFileMappingW(FILE_MAP_READ|FILE_MAP_WRITE,FALSE,name);
        if (!mapping) return GetLastError();
        state=static_cast<State*>(MapViewOfFile(mapping,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(State)));
        if (!state) { const auto error=GetLastError(); CloseHandle(mapping); mapping=nullptr; return error; }
    }
    if (state->version!=protocol || state->target_pid!=GetCurrentProcessId()
        || state->target_created!=creation_time(GetCurrentProcess())) return ERROR_INVALID_DATA;
    {
        std::lock_guard<std::mutex> owner_guard(owner_lock);
        if (owner) CloseHandle(owner);
        owner=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,state->owner_pid);
        if (!owner || creation_time(owner)!=state->owner_created) return ERROR_INVALID_OWNER;
    }
    if (installed) { install_gpu(); return ERROR_SUCCESS; }
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&start),&module);
    LONG ready=install_gdi()?gdi:0;
    ready|=install_gpu();
    InterlockedExchange(&state->ready,ready);
    installed=ready!=0;
    return installed?ERROR_SUCCESS:ERROR_NOT_SUPPORTED;
}
}
#if defined(_M_IX86)
#pragma comment(linker,"/EXPORT:AvCaptureStart=_AvCaptureStart@4")
#endif
extern "C" __declspec(dllexport) DWORD WINAPI AvCaptureStart(void* mapping_name) {
    try { return av::capture_hook::start(static_cast<const wchar_t*>(mapping_name)); }
    catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}
