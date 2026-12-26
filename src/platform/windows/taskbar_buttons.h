// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace av {
struct TaskbarButton {
    HWND bar;
    RECT bounds;       // Full button in physical screen coordinates.
    std::wstring label; // Displayed only in the local picker, never used as identity.
    std::wstring id;   // Shell AutomationId without its "Appid: " prefix.
};

// Read-only snapshot. The caller owns COM initialization on its MTA worker.
std::vector<TaskbarButton> taskbar_buttons();
} // namespace av
