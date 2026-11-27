// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <cstdint>

namespace av::capture_hook {
inline constexpr DWORD protocol = 0x41564302;
inline constexpr LONG gdi = 1, dxgi = 2, wgc = 4;
struct GpuSlots {
    std::uint64_t dxgi_acquire=0,dxgi_acquire1=0,wgc_next=0,wgc_dispatcher_next=0;
    wchar_t dxgi_module[64]{},wgc_module[64]{};
};
void probe_gpu_slots(GpuSlots& slots);
// Fixed-width shared ABI: native x86/x64/ARM64 controllers and helpers agree.
struct alignas(8) State {
    DWORD version = protocol, owner_pid = 0, target_pid = 0, reserved = 0;
    std::uint64_t owner_created = 0, target_created = 0;
    volatile LONG active = 0, ready = 0, error = 0;
    volatile LONG gdi_frames = 0, dxgi_frames = 0, wgc_frames = 0;
    // Same-architecture broker probes system COM slots once. Target processes
    // only patch loaded interfaces; no per-process device or frame-pool setup.
    GpuSlots slots;
};
static_assert(sizeof(State) == 344);
inline std::uint64_t creation_time(HANDLE process) {
    FILETIME a{}, b{}, c{}, d{};
    return GetProcessTimes(process,&a,&b,&c,&d)
        ? (static_cast<std::uint64_t>(a.dwHighDateTime)<<32)|a.dwLowDateTime : 0;
}
}
