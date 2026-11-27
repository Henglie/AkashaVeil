// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "core/model.h"
#include <windows.h>
#include <memory>

namespace av {
// Matching-architecture message hooks protect top-level windows at creation.
// Tests install only on an explicitly owned thread, never the whole desktop.
class AutoWindowGuard {
public:
    AutoWindowGuard();
    ~AutoWindowGuard();
    AutoWindowGuard(const AutoWindowGuard&)=delete;
    AutoWindowGuard& operator=(const AutoWindowGuard&)=delete;
    bool start(HWND notify,UINT message,Mode mode,DWORD& error,DWORD test_thread=0);
    void set_mode(Mode mode);
    void stop();
    bool active() const;
    bool ready() const;
    DWORD error() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
