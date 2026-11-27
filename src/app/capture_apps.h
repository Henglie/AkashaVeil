// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include "platform/windows/capture_shield.h"
namespace av::ui {
bool choose_capture_apps(HWND owner,const std::wstring& language,int theme,COLORREF accent,std::vector<CaptureApp>& applications,bool& automatic);
}
