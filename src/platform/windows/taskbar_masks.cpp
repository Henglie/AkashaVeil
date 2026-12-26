// SPDX-License-Identifier: Apache-2.0
#include "platform/windows/taskbar_masks.h"
#include "platform/windows/taskbar_buttons.h"
#include "platform/windows/windows.h"
#include <dwmapi.h>
#include <commctrl.h>
#include <objbase.h>
#include <algorithm>
#include <atomic>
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

// An acrylic shell thumbnail includes the controls and translucent material,
// but not the wallpaper behind it. Sample just the native top padding, outside
// the cropped region. Keep only the smoothed colour for each small strip.
BITMAPINFO row_info(LONG width) {
    BITMAPINFO row{};
    row.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    row.bmiHeader.biWidth = width;
    row.bmiHeader.biHeight = 1;
    row.bmiHeader.biPlanes = 1;
    row.bmiHeader.biBitCount = 32;
    row.bmiHeader.biCompression = BI_RGB;
    return row;
}

constexpr BYTE tint_alpha = 16;
struct Backdrop {
    DWORD neutral = 0xf1f1f1;
    std::vector<DWORD> tint;
};

Backdrop backdrop(const RECT& group) {
    const LONG width = group.right - group.left;
    std::vector<DWORD> colors(width);
    auto info = row_info(width);
    HDC screen = GetDC(nullptr);
    if (!screen) return {};
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP pixel_row = CreateCompatibleBitmap(screen, width, 1);
    bool read = false;
    if (dc && pixel_row) {
        auto previous = SelectObject(dc, pixel_row);
        const BOOL copied = BitBlt(dc, 0, 0, width, 1, screen, group.left, group.top - 1, SRCCOPY);
        SelectObject(dc, previous);
        read = copied && GetDIBits(dc, pixel_row, 0, 1, colors.data(), &info, DIB_RGB_COLORS);
    }
    if (pixel_row) DeleteObject(pixel_row);
    if (dc) DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    if (!read) return {};

    // DWM may either flatten the acrylic to grey or omit it altogether
    // when foreground windows change. Use a neutral backing in both cases
    // and apply the wallpaper tint at bounded opacity above the composition.
    std::uint64_t intensity = 0;
    for (DWORD pixel : colors) intensity += GetRValue(pixel) + GetGValue(pixel) + GetBValue(pixel);
    const int base = intensity >= std::uint64_t(width) * 3 * 128 ? 241 : 32;
    constexpr LONG step = 12;
    for (LONG x = 0; x < width; x += step) {
        const LONG count = std::min(width - x, step);
        int channels[3]{};
        for (LONG i = 0; i < count; ++i)
            for (int c = 0; c < 3; ++c) channels[c] += (colors[x + i] >> (8 * c)) & 255;
        DWORD color = 0;
        for (int c = 0; c < 3; ++c) {
            const int level = (channels[c] + count / 2) / count;
            color |= static_cast<DWORD>(std::clamp(base + (level - base) * 255 / tint_alpha, 0, 255)) << (8 * c);
        }
        std::fill_n(colors.begin() + x, count, color);
    }
    return {RGB(base, base, base), std::move(colors)};
}

// Each destination has its own live, unscaled thumbnail from Explorer.
// No screenshot of the desktop is fed back into the taskbar.
enum class Layer { local, capture, tint };
class Crop {
    HWND window_ = nullptr;
    HTHUMBNAIL thumbnail_ = nullptr;
    std::vector<DWORD> backing_;
    static LRESULT CALLBACK paint(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
        if (message == WM_ERASEBKGND) return 1;
        if (message != WM_PAINT) return DefSubclassProc(hwnd, message, wp, lp);
        const auto& colors = reinterpret_cast<Crop*>(ref)->backing_;
        auto info = row_info(static_cast<LONG>(colors.size()));
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r{};
        GetClientRect(hwnd, &r);
        StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, info.bmiHeader.biWidth, 1,
                      colors.data(), &info, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(hwnd, &ps);
        return 0;
    }
public:
    Crop() = default;
    Crop(const Crop&) = delete;
    Crop& operator=(const Crop&) = delete;
    ~Crop() {
        if (window_) DestroyWindow(window_);
        if (thumbnail_) DwmUnregisterThumbnail(thumbnail_);
    }
    HWND window() const { return window_; }
    bool prepare(HWND bar, const RECT& area, const RECT& group, const TaskbarSlice& slice,
                 const Backdrop& colors, Layer layer) {
        constexpr DWORD ex = WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
        const LONG height = group.bottom - group.top;
        window_ = CreateWindowExW(ex, L"STATIC", nullptr, WS_POPUP, slice.destination, group.top,
            slice.width, height, bar, nullptr, GetModuleHandleW(nullptr), nullptr);
        // SelfPrivacy must leave both layers' display affinities alone.
        if (!window_ || GetWindow(window_, GW_OWNER) != bar ||
            !SetPropW(window_, L"AkashaVeil.CaptureProxy", reinterpret_cast<HANDLE>(1)) ||
            !SetLayeredWindowAttributes(window_, 0, layer == Layer::tint ? tint_alpha : 255, LWA_ALPHA)) return false;
        DWORD actual = 0;
        if (layer == Layer::local && (!SetWindowDisplayAffinity(window_, exclude_from_capture) ||
            !GetWindowDisplayAffinity(window_, &actual) || actual != exclude_from_capture)) return false;

        if (layer == Layer::tint) backing_ = colors.tint;
        else backing_.assign(slice.width, colors.neutral);
        if (!SetWindowSubclass(window_, paint, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
        if (layer == Layer::tint) return true;

        SIZE size{};
        if (FAILED(DwmRegisterThumbnail(window_, bar, &thumbnail_)) ||
            FAILED(DwmQueryThumbnailSourceSize(thumbnail_, &size)) ||
            size.cx != area.right - area.left || size.cy != area.bottom - area.top) return false;
        DWM_THUMBNAIL_PROPERTIES properties{};
        properties.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE
            | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        properties.opacity = 255;
        properties.fSourceClientAreaOnly = FALSE;
        properties.rcDestination = {0, 0, slice.width, height};
        properties.rcSource = {slice.source - area.left, group.top - area.top,
            slice.source + slice.width - area.left, group.bottom - area.top};
        properties.fVisible = TRUE;
        return SUCCEEDED(DwmUpdateThumbnailProperties(thumbnail_, &properties));
    }
};

// One composition per taskbar, even if several apps were selected. The top
// crop reproduces the real group for the local user. Capture sees the runs
// beneath it. All input (including hover) goes through to the original shell.
class Surface {
    Crop local_, tint_;
    std::vector<std::unique_ptr<Crop>> runs_;
public:
    bool alive(HWND bar) const {
        return IsWindow(local_.window()) && GetWindow(local_.window(), GW_OWNER) == bar;
    }
    bool prepare(HWND bar, const RECT& area, const RECT& crop, const std::vector<TaskbarSlice>& plan,
                 const Backdrop& colors) {
        const TaskbarSlice original{crop.left, crop.left, crop.right - crop.left};
        if (!local_.prepare(bar, area, crop, original, colors, Layer::local)) return false;
        if (!colors.tint.empty() && !tint_.prepare(bar, area, crop, original, colors, Layer::tint))
            return false;
        for (const auto& slice : plan) {
            auto run = std::make_unique<Crop>();
            if (!run->prepare(bar, area, crop, slice, colors, Layer::capture)) return false;
            runs_.push_back(std::move(run));
        }
        return true;
    }
    bool show() const {
        constexpr UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER | SWP_NOSIZE | SWP_NOMOVE;
        HDWP positions = BeginDeferWindowPos(static_cast<int>(runs_.size()) + 2);
        HWND top = HWND_TOPMOST;
        if (positions && tint_.window()) {
            positions = DeferWindowPos(positions, tint_.window(), top, 0, 0, 0, 0, flags);
            top = tint_.window();
        }
        if (positions) positions = DeferWindowPos(positions, local_.window(), top, 0, 0, 0, 0, flags);
        HWND previous = local_.window();
        for (const auto& run : runs_) {
            if (!positions) return false;
            positions = DeferWindowPos(positions, run->window(), previous, 0, 0, 0, 0, flags);
            previous = run->window();
        }
        return positions && EndDeferWindowPos(positions);
    }
};

// Explorer brings the taskbar forward on mouse-down. Its owned popups move
// with it in the same z-order operation, before the next compositor frame.
// Cross-thread ownership can join input queues. Isolate these input-transparent
// windows on a dedicated message pump which never waits for the GUI or UIA.
class Presentation {
    RECT area_{};
    ULONGLONG partly_covered_ = 0;
    std::vector<TaskbarSlice> plan_;
    struct Signals {
        HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<bool> visible{false};
        ~Signals() {
            if (done) CloseHandle(done);
            if (ready) CloseHandle(ready);
            if (stop) CloseHandle(stop);
        }
    };
    std::shared_ptr<Signals> signals_;

    static void render(std::shared_ptr<Signals> state, HWND bar, RECT area, RECT group,
                       std::vector<TaskbarSlice> plan, Backdrop colors) {
        try {
            Surface surface;
            if (surface.prepare(bar, area, group, plan, colors) &&
                WaitForSingleObject(state->stop, 0) == WAIT_TIMEOUT && surface.show()) {
                state->visible = true;
                SetEvent(state->ready);
                while (surface.alive(bar) && MsgWaitForMultipleObjectsEx(1, &state->stop, INFINITE,
                           QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
                    MSG msg{};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        if (msg.message == WM_QUIT) { SetEvent(state->stop); break; }
                        DispatchMessageW(&msg);
                    }
                }
            }
        } catch (const std::bad_alloc&) {}
        state->visible = false;
        SetEvent(state->ready);
        SetEvent(state->done);
    }
    bool start(HWND bar, RECT group) {
        auto state = std::make_shared<Signals>();
        if (!state->stop || !state->ready || !state->done) return false;
        // Preserve the real border and sample only its clear native padding.
        group.top += std::max<LONG>(1, (group.bottom - group.top) / 18);
        try {
            std::thread(render, state, bar, area_, group, plan_, backdrop(group)).detach();
        } catch (const std::system_error&) { return false; }
        signals_ = state;
        return WaitForSingleObject(state->ready, 500) == WAIT_OBJECT_0 && state->visible;
    }
public:
    ~Presentation() {
        if (!signals_) return;
        SetEvent(signals_->stop);
        // A delayed shell cannot block the controller indefinitely. The
        // pump owns all its resources until it has destroyed its windows.
        WaitForSingleObject(signals_->done, 150);
    }

    static bool update(std::unique_ptr<Presentation>& current, HWND bar,
                       const TaskbarLayout& layout, const std::vector<RECT>& cuts) {
        RECT area{};
        const RECT& group = layout.group;
        if (!IsWindowVisible(bar) || !GetWindowRect(bar, &area) ||
            area.top != group.top || area.bottom != group.bottom ||
            layout.left_limit < area.left || layout.right_limit > area.right) return false;
        const LONG y = group.top + (group.bottom - group.top) / 2;
        const bool left = over_bar(bar, {group.left + 1, y});
        const bool right = over_bar(bar, {group.right - 1, y});
        bool any_visible = left || right, fully_visible = left && right;
        for (const auto& cut : cuts) {
            const bool hit = over_bar(bar, {cut.left + (cut.right - cut.left) / 2, y});
            any_visible |= hit;
            fully_visible &= hit;
        }
        if (!any_visible) return false;

        auto plan = taskbar_slices(layout, cuts);
        if (plan.empty()) return false;
        const auto same = [](const TaskbarSlice& a, const TaskbarSlice& b) {
            return a.source == b.source && a.destination == b.destination && a.width == b.width;
        };
        if (current && EqualRect(&current->area_, &area) &&
            std::equal(plan.begin(), plan.end(), current->plan_.begin(), current->plan_.end(), same)) {
            // A transient flyout can cover just one hit-test point. Keep an
            // existing, unchanged surface for that transition, never raise it.
            const auto now = GetTickCount64();
            if (fully_visible) current->partly_covered_ = 0;
            else if (!current->partly_covered_) current->partly_covered_ = now;
            else if (now - current->partly_covered_ > 250) return false;
            return current->signals_->visible;
        }
        if (!fully_visible) return false;

        // Prepare everything hidden before swapping; a failed crop must
        // never leave a blank panel on the user's screen or in a recording.
        auto next = std::make_unique<Presentation>();
        next->area_ = area;
        next->plan_ = std::move(plan);
        if (!next->start(bar, group)) return false;
        current = std::move(next);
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

bool equals(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && !b.empty() &&
        CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

struct Request {
    ULONGLONG since = 0;
    std::wstring path, executable, app_id;
    std::vector<std::wstring> titles;
};

std::wstring application_id(DWORD pid) {
    using Query = LONG (WINAPI*)(HANDLE, UINT32*, PWSTR);
    const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                              "GetApplicationUserModelId"));
    if (!query) return {};
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    wchar_t id[512]{};
    UINT32 size = ARRAYSIZE(id);
    const LONG status = query(process, &size, id);
    CloseHandle(process);
    return status == ERROR_SUCCESS ? id : L"";
}

// Prefer explicit identity. Some desktop apps use a private shell ID that
// differs from their executable name. Only accept a unique exact label then.
// Never choose the first, nearest or partially matching taskbar button.
const TaskbarButton* match(const Request& request, const std::vector<TaskbarButton>& buttons) {
    const TaskbarButton* found = nullptr;
    int best = 0;
    for (const auto& button : buttons) {
        int rank = 0;
        if (equals(button.id, request.path) || equals(button.id, request.app_id)) rank = 3;
        else if (button.id.find(L":\\") != 1 && button.id.rfind(L"\\\\", 0) != 0) {
            if (equals(button.label, request.executable)) rank = 2;
            else if (std::any_of(request.titles.begin(), request.titles.end(),
                         [&](const auto& title){ return equals(button.label, title); })) rank = 1;
        }
        if (rank > best) { best = rank; found = &button; }
        else if (rank == best) found = nullptr;
    }
    return found;
}
} // namespace

struct TaskbarMasks::State {
    std::shared_ptr<Snapshot> feed = std::make_shared<Snapshot>();
    struct Binding {
        TaskbarButton key;
        ULONGLONG missing_since = 0;
        bool attempted = false, shown = false;
    };
    std::map<Process, Binding> masks;
    std::map<HWND, std::unique_ptr<Presentation>> presentations;
    std::map<Process, Request> pending;

    Notice select(const std::vector<TaskbarButton>& buttons, ULONGLONG now, ULONGLONG sample) {
        Notice notice = Notice::none;
        for (auto it = pending.begin(); it != pending.end();) {
            const auto& process = it->first;
            const auto& request = it->second;
            if (now > request.since + 2000 || process_created(process.first) != process.second) {
                it = pending.erase(it);
                notice = Notice::unavailable;
                continue;
            }
            const auto* button = sample >= request.since ? match(request, buttons) : nullptr;
            if (!button) { ++it; continue; }
            // Refuse an ambiguous or oversized addition without dropping a
            // working composition for the apps already selected on this bar.
            std::vector<RECT> cuts{button->bounds};
            for (const auto& other : buttons) {
                if (other.bar != button->bar) continue;
                const bool claimed = std::any_of(masks.begin(), masks.end(), [&](const auto& entry) {
                    return same_button(entry.second.key, other);
                });
                if (claimed) cuts.push_back(other.bounds);
            }
            if (taskbar_slices(button->layout, std::move(cuts)).empty()) notice = Notice::unavailable;
            else masks[process] = Binding{*button};
            it = pending.erase(it);
        }
        return notice;
    }
};

TaskbarMasks::TaskbarMasks() = default;
TaskbarMasks::~TaskbarMasks() = default;
bool TaskbarMasks::idle() const { return !state_ || (state_->pending.empty() && state_->masks.empty()); }
void TaskbarMasks::reset() { state_.reset(); }

bool TaskbarMasks::includes(const Window& w) const {
    const Process key{w.pid,w.process_created};
    return state_ && (state_->pending.count(key) || state_->masks.count(key));
}

bool TaskbarMasks::request(const std::vector<Window>& targets) {
    if (!state_) {
        auto state = std::make_unique<State>();
        try { std::thread(watch_buttons, std::weak_ptr<Snapshot>(state->feed)).detach(); }
        catch (const std::system_error&) { return false; }
        state_ = std::move(state);
    }
    bool accepted = false;
    for (const auto& w : targets) {
        if (!w.pid || !w.process_created || !same_window(w)) continue;
        const Process key{w.pid,w.process_created};
        accepted = true;
        if (state_->masks.count(key)) continue;
        auto& item = state_->pending[key];
        if (!item.since) {
            item.since = GetTickCount64();
            item.path = w.path;
            item.executable = w.path.substr(w.path.find_last_of(L"/\\") + 1);
            const auto dot = item.executable.rfind(L'.');
            if (dot != std::wstring::npos) item.executable.resize(dot);
            item.app_id = application_id(w.pid);
        }
        if (!w.title.empty()) item.titles.push_back(w.title);
    }
    if (idle()) reset();
    return accepted;
}

void TaskbarMasks::clear(const std::vector<Window>& targets) {
    if (!state_) return;
    for (const auto& w : targets) {
        const Process process{w.pid, w.process_created};
        state_->masks.erase(process);
        state_->pending.erase(process);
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
    auto& masks = state_->masks;
    auto& presentations = state_->presentations;
    Notice notice = state_->select(buttons, now, sample);
    struct Group {
        TaskbarLayout layout;
        std::vector<RECT> cuts;
    };
    std::map<HWND, Group> groups;
    for (auto it = masks.begin(); it != masks.end();) {
        auto& mask = it->second;
        if (process_created(it->first.first) != it->first.second || !IsWindow(mask.key.bar)) {
            it = masks.erase(it);
            notice = Notice::lost;
            continue;
        }
        const auto found = std::find_if(buttons.begin(), buttons.end(),
            [&](const TaskbarButton& b) { return same_button(mask.key, b); });
        if (found != buttons.end()) {
            auto& group = groups[found->bar];
            group.layout = found->layout;
            group.cuts.push_back(found->bounds);
            mask.key.bounds = found->bounds;
            mask.key.layout = found->layout;
            mask.missing_since = 0;
        } else {
            if (!mask.missing_since) mask.missing_since = now;
            // Never transfer a vanished button to a later instance.
            if (now - mask.missing_since > 800) {
                it = masks.erase(it);
                notice = Notice::lost;
                continue;
            }
            // A single incomplete UIA read during minimize/restore is not
            // a change of layout. Reuse the last confirmed cut only when
            // no other button has taken it and the group is still stable.
            const auto conflict = [&](const TaskbarButton& b) {
                if (b.bar != mask.key.bar) return false;
                RECT overlap{};
                return !EqualRect(&b.layout.group, &mask.key.layout.group) ||
                       IntersectRect(&overlap, &b.bounds, &mask.key.bounds);
            };
            if (mask.shown && now - mask.missing_since < 300 &&
                std::none_of(buttons.begin(), buttons.end(), conflict)) {
                auto& group = groups[mask.key.bar];
                if (group.cuts.empty()) group.layout = mask.key.layout;
                group.cuts.push_back(mask.key.bounds);
            } else {
                if (mask.shown) notice = Notice::lost;
                mask.shown = false;
            }
        }
        ++it;
    }
    for (auto it = presentations.begin(); it != presentations.end();) {
        if (groups.count(it->first)) ++it;
        else it = presentations.erase(it);
    }
    for (const auto& [bar, group] : groups) {
        const bool shown = Presentation::update(presentations[bar], bar, group.layout, group.cuts);
        if (!shown) presentations.erase(bar);
        for (auto& entry : masks) {
            auto& mask = entry.second;
            if (mask.key.bar != bar || (mask.missing_since && !mask.shown)) continue;
            if (shown && !mask.shown && notice == Notice::none) notice = Notice::active;
            if (!shown && mask.shown) notice = Notice::lost;
            if (!shown && !mask.attempted) notice = Notice::unavailable;
            mask.shown = shown;
            mask.attempted = true;
        }
    }
    if (idle()) reset();
    return notice;
}
} // namespace av
