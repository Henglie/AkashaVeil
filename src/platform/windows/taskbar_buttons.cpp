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
bool single_window(std::wstring_view name) {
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
    return ends_with(L"1 个运行窗口") || ends_with(L"1 个正在运行的窗口") ||
           ends_with(L"1 running window") || ends_with(L"1 running task");
}

std::wstring button_id(IUIAutomationElement* item) {
    BSTR value = nullptr;
    if (FAILED(item->get_CachedAutomationId(&value)) || !value) return {};
    String holder(value, SysFreeString);
    std::wstring_view id(value, SysStringLen(value));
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
        !IntersectRect(&area, &area, &monitor.rcMonitor)) return;
    ComPtr<IUIAutomationElement> root;
    ComPtr<IUIAutomationElementArray> buttons;
    int count = 0;
    if (FAILED(client->ElementFromHandle(bar, &root)) || !root ||
        FAILED(root->FindAllBuildCache(TreeScope_Descendants, filter, cache, &buttons)) || !buttons ||
        FAILED(buttons->get_Length(&count)) || count < 1) return;

    std::vector<TaskbarButton> entries;
    for (int index = 0; index < count; ++index) {
        ComPtr<IUIAutomationElement> item;
        if (FAILED(buttons->GetElement(index, &item)) || !item) return;
        auto id = button_id(item.Get());
        if (id.empty()) continue;
        // Keep the ID even for an unusable peer so duplicates cannot be paired.
        entries.push_back({bar, {}, {}, std::move(id)});
        BOOL offscreen = TRUE;
        RECT bounds{}, clipped{};
        if (FAILED(item->get_CachedIsOffscreen(&offscreen)) || offscreen ||
            FAILED(item->get_CachedBoundingRectangle(&bounds)) ||
            !IntersectRect(&clipped, &area, &bounds) || !EqualRect(&clipped, &bounds)) continue;
        BSTR name = nullptr;
        if (FAILED(item->get_CachedName(&name)) || !name) continue;
        String holder(name, SysFreeString);
        const std::wstring_view label(name, SysStringLen(name));
        if (single_window(label) && label.find_first_of(L"\t\r\n") == label.npos) {
            entries.back().bounds = bounds;
            entries.back().label = label;
        }
    }
    for (const auto& entry : entries) {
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
    String peer(SysAllocString(L"Taskbar.TaskListButtonAutomationPeer"), SysFreeString);
    VARIANT value{};
    value.vt = VT_BSTR;
    value.bstrVal = peer.get();
    if (!peer || FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&client))) ||
        FAILED(client->CreatePropertyCondition(UIA_ClassNamePropertyId, value, &filter)) ||
        FAILED(client->CreateCacheRequest(&cache)) ||
        FAILED(cache->put_AutomationElementMode(AutomationElementMode_None))) return {};
    for (auto property : {UIA_AutomationIdPropertyId, UIA_BoundingRectanglePropertyId,
                          UIA_IsOffscreenPropertyId, UIA_NamePropertyId}) {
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
