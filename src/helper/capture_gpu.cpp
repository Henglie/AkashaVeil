// SPDX-License-Identifier: Apache-2.0
// Intercept capture-owned COM output, never the desktop presentation texture.
#include "helper/capture_runtime.h"
#include <d3d11.h>
#include <dxgi1_6.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>
#include <mutex>
#include <tuple>
#include <map>
#include <cstring>

namespace av::capture_hook {
namespace {
using Microsoft::WRL::ComPtr;
namespace capture=winrt::Windows::Graphics::Capture;
namespace direct=winrt::Windows::Graphics::DirectX::Direct3D11;
namespace dx=winrt::Windows::Graphics::DirectX;
using Access=Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

// GPU surfaces are constant while armed: cache per device/format/size.
HRESULT replacement_texture(ID3D11Texture2D* source,ComPtr<ID3D11Texture2D>& output) {
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    ComPtr<ID3D11Device> device;
    source->GetDevice(&device);
    if (!device || !desc.Width || !desc.Height) return E_INVALIDARG;
    using Key=std::tuple<ID3D11Device*,UINT,UINT,DXGI_FORMAT>;
    // Releasing D3D objects from DLL_PROCESS_DETACH can deadlock the loader.
    static auto& lock=*new std::mutex;
    static auto& textures=*new std::map<Key,ComPtr<ID3D11Texture2D>>;
    std::lock_guard<std::mutex> guard(lock);
    const Key key{device.Get(),desc.Width,desc.Height,desc.Format};
    if (const auto found=textures.find(key);found!=textures.end()) { output=found->second; return S_OK; }
    const auto pixels=image(desc.Width,desc.Height);
    if (!pixels) return E_OUTOFMEMORY;
    std::vector<unsigned char> converted;
    const void* data=pixels->bgra.data();
    UINT pitch=desc.Width*4;
    if (desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        converted=pixels->bgra;
        for (std::size_t i=0;i<converted.size();i+=4) std::swap(converted[i],converted[i+2]);
        data=converted.data();
    } else if (desc.Format!=DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format!=DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
        && desc.Format!=DXGI_FORMAT_B8G8R8X8_UNORM) return DXGI_ERROR_UNSUPPORTED;
    desc.MipLevels=desc.ArraySize=1;
    desc.SampleDesc.Count=1; desc.SampleDesc.Quality=0;
    desc.Usage=D3D11_USAGE_DEFAULT; desc.CPUAccessFlags=0;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags=0;
    const D3D11_SUBRESOURCE_DATA initial{data,pitch,0};
    const auto result=device->CreateTexture2D(&desc,&initial,&output);
    if (SUCCEEDED(result)) {
        std::uint64_t cached=static_cast<std::uint64_t>(desc.Width)*desc.Height;
        for (const auto& item : textures) cached+=static_cast<std::uint64_t>(std::get<1>(item.first))*std::get<2>(item.first);
        if (textures.size()>=4 || cached>32*1024*1024) textures.clear();
        textures.emplace(key,output);
    }
    return result;
}
using Acquire=HRESULT(STDMETHODCALLTYPE*)(IDXGIOutputDuplication*,UINT,DXGI_OUTDUPL_FRAME_INFO*,IDXGIResource**);
HRESULT STDMETHODCALLTYPE acquire(IDXGIOutputDuplication* self,UINT timeout,DXGI_OUTDUPL_FRAME_INFO* info,IDXGIResource** resource) {
    const auto real=original<Acquire>(self,8);
    const auto result=real(self,timeout,info,resource);
    if (FAILED(result) || !resource || !*resource || !enabled()) return result;
    HRESULT status=E_FAIL;
    try {
        ComPtr<ID3D11Texture2D> source,replacement;
        status=(*resource)->QueryInterface(IID_PPV_ARGS(&source));
        if (SUCCEEDED(status)) status=replacement_texture(source.Get(),replacement);
        ComPtr<IDXGIResource> output;
        if (SUCCEEDED(status)) status=replacement.As(&output);
        if (SUCCEEDED(status)) {
            (*resource)->Release(); *resource=output.Detach();
            InterlockedIncrement(&state->dxgi_frames);
            return result;
        }
    } catch (...) { status=E_OUTOFMEMORY; }
    (*resource)->Release(); *resource=nullptr;
    self->ReleaseFrame();
    InterlockedExchange(&state->error,static_cast<LONG>(status));
    return status;
}
using Duplicate=HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput1*,IUnknown*,IDXGIOutputDuplication**);
HRESULT STDMETHODCALLTYPE duplicate(IDXGIOutput1* self,IUnknown* device,IDXGIOutputDuplication** output) {
    const auto result=original<Duplicate>(self,22)(self,device,output);
    if (SUCCEEDED(result) && output && *output && !patch_method(*output,8,&acquire) && enabled()) {
        (*output)->Release(); *output=nullptr; InterlockedExchange(&state->error,E_ACCESSDENIED); return E_ACCESSDENIED;
    }
    return result;
}
using Duplicate1=HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput5*,IUnknown*,UINT,UINT,const DXGI_FORMAT*,IDXGIOutputDuplication**);
HRESULT STDMETHODCALLTYPE duplicate1(IDXGIOutput5* self,IUnknown* device,UINT flags,UINT count,const DXGI_FORMAT* formats,IDXGIOutputDuplication** output) {
    const auto result=original<Duplicate1>(self,26)(self,device,flags,count,formats,output);
    if (SUCCEEDED(result) && output && *output && !patch_method(*output,8,&acquire) && enabled()) {
        (*output)->Release(); *output=nullptr; InterlockedExchange(&state->error,E_ACCESSDENIED); return E_ACCESSDENIED;
    }
    return result;
}
using Surface=HRESULT(STDMETHODCALLTYPE*)(void*,void**);
HRESULT STDMETHODCALLTYPE surface(void* self,void** value) {
    const auto result=original<Surface>(self,6)(self,value);
    if (FAILED(result) || !value || !*value || !enabled()) return result;
    HRESULT status=E_FAIL;
    try {
        ComPtr<Access> access;
        auto* input=static_cast<IUnknown*>(*value);
        status=input->QueryInterface(IID_PPV_ARGS(&access));
        ComPtr<ID3D11Texture2D> source,replacement;
        if (SUCCEEDED(status)) status=access->GetInterface(IID_PPV_ARGS(&source));
        if (SUCCEEDED(status)) status=replacement_texture(source.Get(),replacement);
        ComPtr<IDXGISurface> output;
        if (SUCCEEDED(status)) status=replacement.As(&output);
        ComPtr<IInspectable> inspectable;
        if (SUCCEEDED(status)) status=CreateDirect3D11SurfaceFromDXGISurface(output.Get(),&inspectable);
        if (SUCCEEDED(status)) {
            void* direct_surface=nullptr;
            status=inspectable->QueryInterface(winrt::guid_of<direct::IDirect3DSurface>(),&direct_surface);
            if (SUCCEEDED(status)) {
                input->Release(); *value=direct_surface;
                InterlockedIncrement(&state->wgc_frames);
                return result;
            }
        }
    } catch (...) { status=E_OUTOFMEMORY; }
    static_cast<IUnknown*>(*value)->Release(); *value=nullptr;
    InterlockedExchange(&state->error,static_cast<LONG>(status));
    return status;
}
using Next=HRESULT(STDMETHODCALLTYPE*)(void*,void**);
HRESULT STDMETHODCALLTYPE next(void* self,void** frame) {
    const auto result=original<Next>(self,7)(self,frame);
    if (SUCCEEDED(result) && frame && *frame && !patch_method(*frame,6,&surface) && enabled()) {
        static_cast<IUnknown*>(*frame)->Release(); *frame=nullptr;
        InterlockedExchange(&state->error,E_ACCESSDENIED); return E_ACCESSDENIED;
    }
    return result;
}
}
LONG install_gpu() {
    LONG ready=0;
    if (!state) return ready;
    auto hook=[&](const wchar_t* name,const wchar_t* expected,std::uint64_t rva,void* callback) {
        const bool wgc_alias=!_wcsicmp(expected,L"Windows.Graphics.Capture.dll") && !_wcsicmp(name,L"GraphicsCapture.dll");
        if (!rva || (_wcsicmp(name,expected) && !wgc_alias)) return false;
        const auto library=GetModuleHandleW(name);
        if (!library) return false;
        auto* base=reinterpret_cast<BYTE*>(library);
        const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic!=IMAGE_DOS_SIGNATURE) return false;
        const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS*>(base+dos->e_lfanew);
        if (nt->Signature!=IMAGE_NT_SIGNATURE || rva>=nt->OptionalHeader.SizeOfImage-sizeof(void*)) return false;
        return patch_slot(reinterpret_cast<void**>(base+rva),callback)!=nullptr;
    };
    const auto& slots=state->slots;
    for (const auto rva : {slots.dxgi_acquire,slots.dxgi_acquire1})
        if (hook(slots.dxgi_module,L"dxgi.dll",rva,reinterpret_cast<void*>(&acquire))) ready|=dxgi;
    for (const auto rva : {slots.wgc_next,slots.wgc_dispatcher_next})
        if (hook(slots.wgc_module,L"Windows.Graphics.Capture.dll",rva,reinterpret_cast<void*>(&next))) ready|=wgc;
    InterlockedOr(&state->ready,ready);
    return ready;
}
}
