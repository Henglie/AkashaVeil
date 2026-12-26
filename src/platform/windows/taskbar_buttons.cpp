// SPDX-License-Identifier: Apache-2.0
#include "platform/windows/taskbar_buttons.h"

#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <memory>
#include <string_view>

#pragma comment(lib, "oleaut32.lib")

namespace av {
namespace {
using Microsoft::WRL::ComPtr;
using String = std::unique_ptr<OLECHAR, decltype(&SysFreeString)>;

// On Windows 11, pinned shortcuts and running buttons have the same peer
// class and patterns. The shell includes a window count only for the latter.
// Accept only single-window zh-CN/en suffixes; grouped windows and unknown
// languages are ambiguous. Never return the accessible name as an app ID.
std::wstring single_window_name(std::wstring_view name) {
    constexpr std::wstring_view separators = L" ,，";
    const auto trim = [&] { name = name.substr(0, name.find_last_not_of(separators) + 1); };
    const auto ends_with = [&](std::wstring_view suffix) {
        if (name.size() < suffix.size()) return false;
        const auto pos = name.size() - suffix.size();
        return (!pos || separators.find(name[pos - 1]) != separators.npos) &&
               CompareStringOrdinal(name.data() + pos, static_cast<int>(suffix.size()),
                                    suffix.data(), static_cast<int>(suffix.size()), TRUE) == CSTR_EQUAL;
    };
    trim();
    for (std::wstring_view pinned : {L"已固定", L"Pinned"}) {
        if (!ends_with(pinned)) continue;
        name.remove_suffix(pinned.size());
        trim();
        break;
    }
    for (std::wstring_view suffix : {L"1 个运行窗口", L"1 个正在运行的窗口", L"1 running window", L"1 running task"}) {
        if (!ends_with(suffix)) continue;
        name.remove_suffix(suffix.size());
        trim();
        if (!name.empty() && (name.back() == L'-' || name.back() == L'–')) {
            name.remove_suffix(1);
            trim();
        }
        return std::wstring(name);
    }
    return {};
}

std::wstring cached_text(BSTR value) {
    String holder(value, SysFreeString);
    return value ? std::wstring(value, SysStringLen(value)) : std::wstring{};
}

std::wstring button_id(std::wstring_view id) {
    constexpr std::wstring_view prefix = L"Appid:";
    if (id.substr(0, prefix.size()) != prefix || id.find(L'\0') != id.npos) return {};
    id.remove_prefix(prefix.size());
    const auto start = id.find_first_not_of(L" \t");
    return start == id.npos ? std::wstring{} : std::wstring(id.substr(start));
}

void read_bar(IUIAutomation* client, IUIAutomationCondition* filter, IUIAutomationCacheRequest* cache,
              HWND bar, std::vector<TaskbarButton>& result) {
    RECT area{};
    if (!IsWindowVisible(bar) || !GetWindowRect(bar, &area) || IsRectEmpty(&area)) return;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(bar, MONITOR_DEFAULTTONULL), &monitor) ||
        area.right - area.left <= area.bottom - area.top ||
        area.top < monitor.rcMonitor.top || area.bottom > monitor.rcMonitor.bottom) return;
    ComPtr<IUIAutomationElement> root;
    ComPtr<IUIAutomationElementArray> buttons;
    int count = 0;
    if (FAILED(client->ElementFromHandle(bar, &root)) || !root ||
        FAILED(root->FindAllBuildCache(TreeScope_Descendants, filter, cache, &buttons)) || !buttons ||
        FAILED(buttons->get_Length(&count)) || count < 1) return;

    // Sample Start, pinned shortcuts, grouped apps and fixed controls in the
    // same UIA call. Only unambiguous running apps are eligible for removal.
    RECT start{};
    LONG last = area.left;
    std::vector<RECT> controls;
    std::vector<TaskbarButton> entries;
    for (int index = 0; index < count; ++index) {
        ComPtr<IUIAutomationElement> item;
        if (FAILED(buttons->GetElement(index, &item)) || !item) return;
        BSTR raw = nullptr;
        if (FAILED(item->get_CachedClassName(&raw))) continue;
        const bool app = cached_text(raw) == L"Taskbar.TaskListButtonAutomationPeer";
        raw = nullptr;
        if (FAILED(item->get_CachedAutomationId(&raw))) continue;
        auto id = cached_text(raw);
        BOOL offscreen = TRUE;
        RECT bounds{}, clipped{};
        const bool visible = SUCCEEDED(item->get_CachedIsOffscreen(&offscreen)) && !offscreen &&
            SUCCEEDED(item->get_CachedBoundingRectangle(&bounds)) &&
            IntersectRect(&clipped, &area, &bounds) && EqualRect(&clipped, &bounds);
        if (!app) {
            if (visible) {
                if (id == L"StartButton") start = bounds;
                else controls.push_back(bounds);
            }
            continue;
        }
        // Retain even unusable IDs to disqualify duplicates.
        entries.push_back({bar, {}, {}, button_id(id), {}});
        if (!visible) continue;
        last = std::max(last, bounds.right);
        if (entries.back().id.empty() || bounds.top != area.top || bounds.bottom != area.bottom) continue;
        BSTR name = nullptr;
        if (FAILED(item->get_CachedName(&name)) || !name) continue;
        String holder(name, SysFreeString);
        const std::wstring_view label(name, SysStringLen(name));
        if (label.find_first_of(L"\t\r\n") != label.npos || label.find(L'\0') != label.npos) continue;
        entries.back().label = single_window_name(label);
        if (!entries.back().label.empty()) entries.back().bounds = bounds;
    }
    if (IsRectEmpty(&start) || start.right >= last) return;
    const LONG imbalance = (start.left - area.left) - (area.right - last);
    const bool centered = imbalance >= -2 && imbalance <= 2;
    if (!centered && start.left - area.left > (start.right - start.left) / 2) return;
    TaskbarLayout layout{{start.left, area.top, last, area.bottom}, area.left, area.right, centered};
    for (const auto& control : controls) {
        if (control.right <= start.left) layout.left_limit = std::max(layout.left_limit, control.right);
        if (control.left >= last) layout.right_limit = std::min(layout.right_limit, control.left);
    }
    for (auto& entry : entries) {
        entry.layout = layout;
        if (IsRectEmpty(&entry.bounds)) continue;
        const auto same = [&entry](const TaskbarButton& other) {
            return CompareStringOrdinal(entry.id.c_str(), -1, other.id.c_str(), -1, TRUE) == CSTR_EQUAL;
        };
        if (std::count_if(entries.begin(), entries.end(), same) == 1) result.push_back(entry);
    }
}
} // namespace

std::vector<TaskbarButton> taskbar_buttons() {
    ComPtr<IUIAutomation> client;
    ComPtr<IUIAutomationCondition> filter;
    ComPtr<IUIAutomationCacheRequest> cache;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&client))) ||
        FAILED(client->CreateTrueCondition(&filter)) ||
        FAILED(client->CreateCacheRequest(&cache)) ||
        FAILED(cache->put_AutomationElementMode(AutomationElementMode_None))) return {};
    for (auto property : {UIA_AutomationIdPropertyId, UIA_BoundingRectanglePropertyId,
                          UIA_IsOffscreenPropertyId, UIA_NamePropertyId, UIA_ClassNamePropertyId}) {
        if (FAILED(cache->AddProperty(property))) return {};
    }
    std::vector<TaskbarButton> result;
    for (auto cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND bar = nullptr;
        while ((bar = FindWindowExW(nullptr, bar, cls, nullptr)) != nullptr)
            read_bar(client.Get(), filter.Get(), cache.Get(), bar, result);
    }
    return result;
}
} // namespace av
