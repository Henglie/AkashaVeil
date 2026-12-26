// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "platform/windows/taskbar_reflow.h"
#include <string>
#include <vector>

namespace av {
struct TaskbarButton {
    HWND bar;
    RECT bounds;       // Full button in physical screen coordinates.
    std::wstring label; // Application name without the shell running-window suffix.
    std::wstring id;   // Shell AutomationId without its "Appid: " prefix.
    TaskbarLayout layout;
};

// Read-only snapshot. The caller owns COM initialization on its MTA worker.
std::vector<TaskbarButton> taskbar_buttons();
} // namespace av
