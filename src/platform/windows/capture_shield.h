// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <memory>
#include <cstdint>

namespace av {
struct CaptureApp {
    DWORD pid=0;
    std::uint64_t created=0;
    std::wstring name,path,architecture;
    bool recognized=false;
};
std::vector<CaptureApp> capture_applications();
struct CaptureShieldReport {
    unsigned attached=0,failed=0,discovered=0,pending=0;
    unsigned gdi_frames=0,dxgi_frames=0,wgc_frames=0;
    DWORD error=0;
    std::wstring application;
};
class CaptureShield {
public:
    CaptureShield();
    ~CaptureShield();
    CaptureShield(const CaptureShield&)=delete;
    CaptureShield& operator=(const CaptureShield&)=delete;
    // Watch recognized capture apps plus explicitly selected PID/birth pairs.
    // Nothing is persisted; every new session requires consent.
    bool start(const std::vector<CaptureApp>& applications,DWORD& error,DWORD test_pid=0,bool automatic=true);
    // Automatic current-session coverage. test_pid restricts native probes to
    // their own child; the GUI always uses the normal zero/default scope.
    bool start_auto(DWORD& error,DWORD test_pid=0);
    void stop();
    bool active() const;
    CaptureShieldReport report() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool begin(const std::vector<CaptureApp>& applications,DWORD& error,DWORD test_pid,bool automatic,bool session_wide);
};
}
