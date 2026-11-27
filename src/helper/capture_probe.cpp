// SPDX-License-Identifier: Apache-2.0
// Runs only in the short-lived broker, once per architecture/controller.
#include "helper/capture_protocol.h"
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dispatcherqueue.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>
#include <cwchar>

namespace av::capture_hook {
namespace {
using Microsoft::WRL::ComPtr;
bool slot(void* object,unsigned index,const wchar_t* expected,std::uint64_t& rva,wchar_t (&name)[64]) {
    auto** address=*reinterpret_cast<void***>(object)+index;
    MEMORY_BASIC_INFORMATION information{}; wchar_t path[32768]{};
    if (!VirtualQuery(address,&information,sizeof(information))
        || !GetModuleFileNameW(static_cast<HMODULE>(information.AllocationBase),path,32768)) return false;
    const auto* filename=wcsrchr(path,L'\\');
    if (!filename) return false;
    const bool wgc_alias=!_wcsicmp(expected,L"Windows.Graphics.Capture.dll") && !_wcsicmp(filename+1,L"GraphicsCapture.dll");
    if (_wcsicmp(filename+1,expected) && !wgc_alias) return false;
    rva=reinterpret_cast<std::uintptr_t>(address)-reinterpret_cast<std::uintptr_t>(information.AllocationBase);
    wcscpy_s(name,filename+1); return true;
}
}
void probe_gpu_slots(GpuSlots& slots) {
    const auto initialized=RoInitialize(RO_INIT_MULTITHREADED);
    try {
        ComPtr<ID3D11Device> device;
        if (SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,0,D3D11_SDK_VERSION,&device,nullptr,nullptr))) {
            ComPtr<IDXGIDevice> dxgi_device; ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIOutput> output;
            if (SUCCEEDED(device.As(&dxgi_device)) && SUCCEEDED(dxgi_device->GetAdapter(&adapter))
                && SUCCEEDED(adapter->EnumOutputs(0,&output))) {
                ComPtr<IDXGIOutput1> output1;
                if (SUCCEEDED(output.As(&output1))) {
                    ComPtr<IDXGIOutputDuplication> duplicate;
                    if (SUCCEEDED(output1->DuplicateOutput(device.Get(),&duplicate)))
                        slot(duplicate.Get(),8,L"dxgi.dll",slots.dxgi_acquire,slots.dxgi_module);
                }
                ComPtr<IDXGIOutput5> output5;
                if (SUCCEEDED(output.As(&output5))) {
                    ComPtr<IDXGIOutputDuplication> duplicate;
                    const DXGI_FORMAT format=DXGI_FORMAT_B8G8R8A8_UNORM;
                    if (SUCCEEDED(output5->DuplicateOutput1(device.Get(),0,1,&format,&duplicate)))
                        slot(duplicate.Get(),8,L"dxgi.dll",slots.dxgi_acquire1,slots.dxgi_module);
                }
            }
            if (dxgi_device) {
                namespace capture=winrt::Windows::Graphics::Capture;
                namespace direct=winrt::Windows::Graphics::DirectX::Direct3D11;
                namespace dx=winrt::Windows::Graphics::DirectX;
                winrt::com_ptr<IInspectable> inspectable;
                winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(),inspectable.put()));
                const auto direct_device=inspectable.as<direct::IDirect3DDevice>();
                const auto format=dx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
                auto pool=capture::Direct3D11CaptureFramePool::CreateFreeThreaded(direct_device,format,1,{16,16});
                slot(winrt::get_abi(pool),7,L"Windows.Graphics.Capture.dll",slots.wgc_next,slots.wgc_module);
                pool.Close();
                // Also probe dispatcher-backed pools without starting capture.
                const auto messaging=LoadLibraryW(L"CoreMessaging.dll");
                using CreateQueue=HRESULT(WINAPI*)(DispatcherQueueOptions,ABI::Windows::System::IDispatcherQueueController**);
                const auto create=messaging?reinterpret_cast<CreateQueue>(GetProcAddress(messaging,"CreateDispatcherQueueController")):nullptr;
                ComPtr<ABI::Windows::System::IDispatcherQueueController> queue;
                if (create) create({sizeof(DispatcherQueueOptions),DQTYPE_THREAD_CURRENT,DQTAT_COM_NONE},&queue);
                try {
                    auto regular=capture::Direct3D11CaptureFramePool::Create(direct_device,format,1,{16,16});
                    slot(winrt::get_abi(regular),7,L"Windows.Graphics.Capture.dll",slots.wgc_dispatcher_next,slots.wgc_module);
                    regular.Close();
                } catch (...) {}
                queue.Reset();
                if (messaging) FreeLibrary(messaging);
            }
        }
    } catch (...) {}
    if (SUCCEEDED(initialized)) RoUninitialize();
}
}
