// SPDX-License-Identifier: Apache-2.0
#include "platform/windows/taskbar_masks.h"
#include "platform/windows/taskbar_buttons.h"
#include "platform/windows/windows.h"
#include <dwmapi.h>
#include <objbase.h>
#include <algorithm>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace av {
namespace {
constexpr DWORD exclude_from_capture = 0x11;
using Process = std::pair<DWORD, std::uint64_t>;

bool same_button(const TaskbarButton& a, const TaskbarButton& b) {
    return a.bar == b.bar && a.id == b.id;
}

bool over_bar(HWND bar, POINT point) {
    return GetAncestor(WindowFromPoint(point), GA_ROOT) == bar;
}

// Both popups belong to the controller and pass input through to the shell.
// The lower popup is visible in the capture. A live crop of the taskbar on
// the upper popup preserves the local appearance, including hover feedback.
// Never change the taskbar's display affinity, style or button layout.
class ButtonMask {
    HWND cover_ = nullptr, local_ = nullptr;
    HTHUMBNAIL thumbnail_ = nullptr;
    RECT source_{}, screen_{};

    static HWND popup(const RECT& r) {
        constexpr DWORD ex = WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
        const HWND window = CreateWindowExW(ex, L"STATIC", nullptr, WS_POPUP | SS_BLACKRECT,
            r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        // SelfPrivacy must leave both halves of the pair alone.
        if (window && !SetPropW(window, L"AkashaVeil.CaptureProxy", reinterpret_cast<HANDLE>(1))) {
            DestroyWindow(window);
            return nullptr;
        }
        return window;
    }

    bool above_bar() const {
        if (GetWindow(local_, GW_HWNDNEXT) != cover_) return false;
        HWND above = key.bar;
        for (int i = 0; i < 128 && above; ++i) {
            above = GetWindow(above, GW_HWNDPREV);
            if (above == cover_) return true;
        }
        return false;
    }
public:
    explicit ButtonMask(TaskbarButton button) : key(std::move(button)) {}
    ButtonMask(const ButtonMask&) = delete;
    ButtonMask& operator=(const ButtonMask&) = delete;
    ~ButtonMask() { close(); }
    const TaskbarButton key;
    ULONGLONG missing_since = 0;
    bool visible() const { return local_ != nullptr; }
    void close() {
        if (cover_) DestroyWindow(cover_);
        if (thumbnail_) DwmUnregisterThumbnail(thumbnail_);
        if (local_) DestroyWindow(local_);
        cover_ = local_ = nullptr;
        thumbnail_ = nullptr;
    }
    bool update(const RECT& bounds) {
        RECT bar{}, clipped{};
        const int width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        const POINT center{bounds.left + width / 2, bounds.top + height / 2};
        if (!IsWindowVisible(key.bar) || !GetWindowRect(key.bar, &bar) ||
            !IntersectRect(&clipped, &bar, &bounds) || !EqualRect(&clipped, &bounds) ||
            !over_bar(key.bar, center)) return false;
        RECT source = bounds;
        OffsetRect(&source, -bar.left, -bar.top);
        if (!local_) {
            local_ = popup(bounds);
            cover_ = popup(bounds);
            DWORD actual = 0;
            if (!local_ || !cover_ ||
                !SetLayeredWindowAttributes(local_, 0, 255, LWA_ALPHA) ||
                !SetLayeredWindowAttributes(cover_, 0, 255, LWA_ALPHA) ||
                !SetWindowDisplayAffinity(local_, exclude_from_capture) ||
                !GetWindowDisplayAffinity(local_, &actual) || actual != exclude_from_capture ||
                FAILED(DwmRegisterThumbnail(local_, key.bar, &thumbnail_))) return false;
        } else if (EqualRect(&source, &source_) && EqualRect(&bounds, &screen_) &&
                   above_bar()) return true;

        SIZE size{};
        if (FAILED(DwmQueryThumbnailSourceSize(thumbnail_, &size)) ||
            size.cx != bar.right - bar.left || size.cy != bar.bottom - bar.top) return false;
        DWM_THUMBNAIL_PROPERTIES properties{};
        properties.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE;
        properties.rcDestination = {0, 0, width, height};
        properties.rcSource = source;
        properties.fVisible = TRUE;
        if (FAILED(DwmUpdateThumbnailProperties(thumbnail_, &properties))) return false;
        constexpr UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER;
        HDWP positions = BeginDeferWindowPos(2);
        if (positions) positions = DeferWindowPos(positions, local_, HWND_TOPMOST,
            bounds.left, bounds.top, width, height, flags);
        if (positions) positions = DeferWindowPos(positions, cover_, local_,
            bounds.left, bounds.top, width, height, flags);
        if (!positions || !EndDeferWindowPos(positions)) return false;
        screen_ = bounds;
        source_ = source;
        return true;
    }
};

struct Snapshot {
    std::mutex mutex;
    ULONGLONG sampled = 0;
    std::vector<TaskbarButton> buttons;
};

// A delayed shell provider must not freeze the controller or leave a stale
// rectangle in place. The worker has no HWND callbacks or references to App.
void watch_buttons(std::weak_ptr<Snapshot> receiver) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
    while (!receiver.expired()) {
        const auto start = GetTickCount64();
        auto buttons = taskbar_buttons();
        if (auto pending = receiver.lock()) {
            std::lock_guard<std::mutex> lock(pending->mutex);
            pending->buttons = std::move(buttons);
            pending->sampled = start;
        } else break;
        Sleep(175);
    }
    CoUninitialize();
}

bool matches_path(const TaskbarButton& button, const std::wstring& path) {
    return !path.empty() && CompareStringOrdinal(button.id.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool custom_id(const TaskbarButton& button) {
    return button.id.find(L":\\") != 1 && button.id.rfind(L"\\\\", 0) != 0;
}
} // namespace

struct TaskbarMasks::State {
    std::shared_ptr<Snapshot> feed = std::make_shared<Snapshot>();
    std::map<Process, std::unique_ptr<ButtonMask>> masks;
    Process pending{};
    std::wstring path;
    std::vector<TaskbarButton> candidates;
    TaskbarButton chosen{};
    ULONGLONG requested = 0;
    bool in_menu = false;

    void cancel() {
        requested = 0;
        candidates.clear();
        chosen = {};
        in_menu = false;
    }
    Notice select(const std::vector<TaskbarButton>& buttons, ULONGLONG now, ULONGLONG sample) {
        if (now > requested + 2000 || process_created(pending.first) != pending.second) {
            cancel();
            return Notice::unavailable;
        }
        if (sample < requested || buttons.empty()) return Notice::none;
        // Automatic pairing is allowed only for an exact, unique executable
        // path. Never guess the owner of a custom AppUserModelID from a title.
        if (!chosen.bar) {
            for (const auto& button : buttons)
                if (matches_path(button, path)) candidates.push_back(button);
            if (candidates.size() == 1) chosen = candidates.front();
            else {
                if (candidates.empty()) {
                    for (const auto& button : buttons)
                        if (custom_id(button)) candidates.push_back(button);
                }
                if (candidates.empty()) { cancel(); return Notice::unavailable; }
                in_menu = true;
                return Notice::choose;
            }
        }
        const auto found = std::find_if(buttons.begin(), buttons.end(),
            [&](const TaskbarButton& button) { return same_button(button, chosen); });
        cancel();
        if (found == buttons.end()) return Notice::unavailable;
        for (const auto& pair : masks)
            if (pair.first != pending && same_button(pair.second->key, *found)) return Notice::unavailable;
        auto mask = std::make_unique<ButtonMask>(*found);
        if (!mask->update(found->bounds)) return Notice::unavailable;
        masks[pending] = std::move(mask);
        return Notice::active;
    }
};

TaskbarMasks::TaskbarMasks() = default;
TaskbarMasks::~TaskbarMasks() = default;
bool TaskbarMasks::idle() const { return !state_ || (!state_->requested && state_->masks.empty()); }
void TaskbarMasks::reset() { state_.reset(); }

bool TaskbarMasks::pick(const Window& target) {
    if (!target.pid || !target.process_created || process_created(target.pid) != target.process_created)
        return false;
    if (!state_) {
        auto state = std::make_unique<State>();
        try { std::thread(watch_buttons, std::weak_ptr<Snapshot>(state->feed)).detach(); }
        catch (const std::system_error&) { return false; }
        state_ = std::move(state);
    }
    state_->cancel();
    state_->pending = {target.pid, target.process_created};
    state_->path = target.path;
    state_->requested = GetTickCount64();
    return true;
}

std::vector<std::wstring> TaskbarMasks::choices() const {
    std::vector<std::wstring> labels;
    if (!state_ || !state_->in_menu) return labels;
    for (const auto& item : state_->candidates) {
        std::wstring label;
        for (const auto ch : item.label) {
            if (ch == L'&') label += L'&';
            label += ch;
        }
        const auto& r = item.bounds;
        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONULL), &monitor)) {
            const std::wstring device = monitor.szDevice;
            label += L"\t" + device.substr(device.find_last_of(L"\\") + 1);
        } else {
            label += L"\t(" + std::to_wstring(r.left) + L", " + std::to_wstring(r.top) + L")";
        }
        labels.push_back(std::move(label));
    }
    return labels;
}

void TaskbarMasks::choose(std::size_t index) {
    if (!state_ || !state_->in_menu || index >= state_->candidates.size()) {
        cancel_pick();
        return;
    }
    state_->chosen = state_->candidates[index];
    state_->in_menu = false;
    state_->requested = GetTickCount64();
}

void TaskbarMasks::cancel_pick() {
    if (state_) state_->cancel();
    if (idle()) reset();
}

void TaskbarMasks::clear(const std::vector<Window>& targets) {
    if (!state_) return;
    for (const auto& w : targets) {
        const Process process{w.pid, w.process_created};
        state_->masks.erase(process);
        if (process == state_->pending) state_->cancel();
    }
    if (idle()) reset();
}

TaskbarMasks::Notice TaskbarMasks::tick() {
    if (!state_) return Notice::none;
    const auto now = GetTickCount64();
    std::vector<TaskbarButton> buttons;
    ULONGLONG sample = 0;
    {
        std::lock_guard<std::mutex> lock(state_->feed->mutex);
        sample = state_->feed->sampled;
        if (sample && sample + 650 > now) buttons = state_->feed->buttons;
    }
    Notice notice = Notice::none;
    auto& masks = state_->masks;
    for (auto it = masks.begin(); it != masks.end();) {
        if (process_created(it->first.first) != it->first.second || !IsWindow(it->second->key.bar)) {
            it = masks.erase(it);
            notice = Notice::lost;
            continue;
        }
        auto& mask = *it->second;
        const auto found = std::find_if(buttons.begin(), buttons.end(),
            [&](const TaskbarButton& b) { return same_button(mask.key, b); });
        const bool shown = mask.visible();
        if (found != buttons.end()) mask.missing_since = 0;
        else if (!mask.missing_since) mask.missing_since = now;
        // Do not silently transfer a vanished button to a later instance.
        if (mask.missing_since && now - mask.missing_since > 800) {
            it = masks.erase(it);
            continue;
        }
        if (found == buttons.end() || !mask.update(found->bounds)) {
            mask.close();
            if (shown) notice = Notice::lost;
        } else if (!shown && notice == Notice::none) notice = Notice::active;
        ++it;
    }
    if (state_->requested && !state_->in_menu) {
        const auto picked = state_->select(buttons, now, sample);
        if (picked != Notice::none) notice = picked;
    }
    if (idle()) reset();
    return notice;
}
} // namespace av
