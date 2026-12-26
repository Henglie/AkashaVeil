// SPDX-License-Identifier: Apache-2.0
#include "core/i18n.h"
#include "core/automation.h"
#include "core/command_line.h"
#include "app/cli.h"
#include "app/layout.h"
#include "app/rtl_layout.h"
#include "app/preferences.h"
#include "app/protection_controls.h"
#include "platform/windows/capture_shield.h"
#include "platform/windows/auto_window_guard.h"
#include "app/effects_dialog.h"
#include "app/themed_controls.h"
#include "app/watermark_files_dialog.h"
#include "app/rules_dialog.h"
#include "app/about.h"
#include "app/i18n_ui_strings.h"
#include "platform/windows/effects.h"
#include "platform/windows/profile.h"
#include "platform/windows/profile_v4.h"
#include "platform/windows/capture.h"
#include "platform/windows/frame_render.h"
#include "platform/windows/payload.h"
#include "platform/windows/proxy_source.h"
#include "platform/windows/taskbar_masks.h"
#include "platform/windows/self_privacy.h"
#include "platform/windows/tray.h"
#include "platform/windows/watermark_session.h"
#include "version.h"
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

namespace {
using av::Text;
av::Profile legacy_profile(const av::ProfileV4& source) {
    av::Profile profile;
    profile.language = source.language;
    profile.theme = source.theme;
    profile.accent = source.accent;
    profile.preferences = source.preferences;
    profile.effect_mode = static_cast<av::Mode>(static_cast<unsigned>(source.defaults.affinity));
    profile.effects = av::effects_from_request(source.defaults);
    for (const auto& item : source.rules) {
        if (!item.enabled) continue;
        av::Rule rule;
        rule.path = item.path;
        rule.class_name = item.class_name;
        rule.title = item.title;
        rule.mode = static_cast<av::Mode>(static_cast<unsigned>(item.request.affinity));
        rule.x = item.x;
        rule.y = item.y;
        rule.width = item.width;
        rule.height = item.height;
        rule.show = item.show;
        rule.effects = av::effects_from_request(item.request);
        profile.rules.push_back(std::move(rule));
    }
    return profile;
}
av::ProfileV4 modern_profile(const av::Profile& source) {
    return av::migrate_profile_v3(source, 3);
}
constexpr UINT completed = WM_APP + 1;
constexpr UINT tray_event = WM_APP + 2;
constexpr UINT layer_problem = WM_APP + 3;
constexpr UINT window_discovered = WM_APP + 4;
constexpr auto auto_new_windows = av::ui::auto_new_windows_id;
constexpr auto screen_shield_check = av::ui::screen_shield_id;
constexpr auto taskbar_icon_check = av::ui::taskbar_icon_id;
constexpr UINT_PTR taskbar_timer = 11;
enum Id {
    filter = 100, refresh, exclude, blank, restore, remember, save, load, geometry, export_list, apply_rules,
    exit_app = 200, about, theme_system, theme_light, theme_dark, accent, lang_auto, lang_zh, lang_en,
    lang_es, lang_fr, lang_ru, lang_ar, lang_tr, lang_ja, lang_ko,
    self_exclude, self_restore, select_all = av::ui::select_all_id, clear_selection = av::ui::clear_selection_id, view_windows, view_processes,
    settings = 300, tabs, action_group, profile_group, exclude_all, restore_all, preferences, show_window,
    effects, selection_summary, batch_group, clear_filter, watermark_files,
    rules_dialog, pick_window = 316,
    mode_group, mode_transparent, mode_black, help = 400
};
constexpr int protection_checks[] = {mode_transparent, mode_black, auto_new_windows, screen_shield_check, taskbar_icon_check};
struct Result {
    bool enumeration = false, mask_selected = false;
    bool automatic = false, publish_windows = true;
    av::AutoTracker tracker;
    std::vector<av::Window> windows;
    unsigned ok = 0, failed = 0;
    DWORD error = 0;
    std::wstring target;
    std::vector<std::pair<av::Window,av::Effects>> applied;
};
LRESULT CALLBACK header_procedure(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
LRESULT CALLBACK tab_procedure(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
struct App;
LRESULT CALLBACK aim_control_procedure(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK pick_overlay_procedure(HWND, UINT, WPARAM, LPARAM);
struct App {
    HWND hwnd = nullptr, list = nullptr, edit = nullptr, status = nullptr, tab = nullptr, tips = nullptr;
    HWND pick_overlay = nullptr, pick_target = nullptr, pending_pick = nullptr, aim_control = nullptr;
    HINSTANCE instance = nullptr;
    bool picking = false, aim_hover = false, aim_pressed = false;
    HFONT font = nullptr;
    HBRUSH background = nullptr, surface = nullptr;
    COLORREF bg = 0, fg = 0, panel = 0;
    RECT action_rect{}, profile_rect{}, mode_rect{};
    UINT dpi = 96;
    bool rtl = false;
    int side_scroll = 0;
    av::Profile profile;
    std::wstring language, config_path;
    std::vector<av::Window> windows;
    std::vector<std::size_t> rows;
    std::vector<HWND> buttons;
    std::thread worker;
    std::unique_ptr<Result> pending;
    std::atomic_bool cancel{false};
    bool working = false, quiet_work = false, process_view = false, dark = false;
    bool protect_existing_pending = false;
    DWORD auto_test_thread = 0;
    unsigned auto_protected_count = 0;
    DWORD auto_last_error = 0;
    std::vector<int> deferred_commands;
    bool force_exit = false, preferences_open = false, shown = false, auto_initialized = false;
    bool mode_theme_ready = false, syncing_mode = false, in_size_move = false;
    int layout_width = 0, layout_height = 0;
    av::ui::MainLayoutSpec layout_metrics;
    bool column_cache_valid = false;
    int last_column_widths[5]{};
    int last_column_order[5]{};
    bool taskbar_style_dirty = false, initial_dpi_pending = true;
    av::AutoTracker auto_tracker;
    av::AutoWindowGuard auto_guard;
    av::Tray tray;
    av::TaskbarMasks taskbar_masks;
    std::set<std::pair<DWORD,std::uint64_t>> mask_on_protect;
    av::SelfPrivacy privacy;
    av::CaptureShield capture_shield;
    std::wstring shield_status;
    UINT taskbar_created = 0;
    ULONGLONG last_refresh = 0, last_auto = 0;
    std::wstring randomized_title, randomized_tip;
    struct MenuLabel { const wchar_t* text; bool submenu; bool checked; };
    std::array<MenuLabel, 32> menu_labels{};
    unsigned menu_label_count = 0;
    int sort_column = 0;
    bool descending = false;
    bool rendering = false;
    HIMAGELIST images = nullptr;
    std::map<std::wstring,int> icon_cache;
    av::EffectLayers layers;
    av::ui::ControlTheme main_theme;
    struct CaptureSession {
        std::unique_ptr<av::CaptureOnlyRenderSession> session;
        av::Window window;
        av::Effects effects;
        bool ready_reported=false;
    };
    struct ProxySession {
        std::unique_ptr<av::ProxySourceSession> session;
        av::Window window;
        av::Effects effects;
        bool ready_reported=false;
    };
    std::map<av::WindowKey, CaptureSession> capture_sessions;
    std::map<av::WindowKey, ProxySession> proxy_sessions;
    std::map<av::WindowKey, std::wstring> session_keys;
    std::wstring filters[2];
    std::wstring rendered_query;
    const wchar_t* tr(Text key) const { return av::text(key, language); }
    int px(int value) const { return MulDiv(value, static_cast<int>(dpi), 96); }
    av::AboutLabels about_labels() const {
        return {tr(Text::about_title), tr(Text::about_version_label), tr(Text::about_author_line),
            tr(Text::about_copyright_line), tr(Text::about_privacy_line), tr(Text::about_tab),
            tr(Text::license_tab), tr(Text::third_party_tab), tr(Text::help_tab), tr(Text::contribute),
            tr(Text::copy_info), tr(Text::close), tr(Text::copied), tr(Text::contribution_title),
            tr(Text::contribution_hint), tr(Text::contribution_alt), tr(Text::contribution_missing),
            tr(Text::license_missing), tr(Text::third_party_missing), tr(Text::help_missing),
            tr(Text::about_missing)};
    }
    void show_about_dialog(int initial_tab) const {
        av::AboutOptions options;
        options.instance = instance;
        options.version = AV_VERSION;
        options.architecture = AV_ARCH;
        options.language = language.c_str();
        options.dark = dark;
        options.rtl = rtl;
        options.background = bg;
        options.panel = panel;
        options.foreground = fg;
        options.dpi = dpi;
        av::show_about(hwnd, options, about_labels(), initial_tab);
    }
    ~App() {
        auto_guard.stop();
        capture_shield.stop();
        stop_all_sessions();
        if (pick_overlay) DestroyWindow(pick_overlay);
        if (worker.joinable()) worker.join();
        if (images) ImageList_Destroy(images);
        if (font) DeleteObject(font);
        if (background) DeleteObject(background);
        if (surface) DeleteObject(surface);
    }
    void message(const std::wstring& s) { SetWindowTextW(status, s.c_str()); }
    av::Mode preferred_mode() const {
        return profile.preferences.auto_mode == av::Mode::blank ? av::Mode::blank : av::Mode::exclude;
    }
    void sync_mode_checks() {
        const bool black=profile.preferences.auto_mode==av::Mode::blank;
        syncing_mode=true;
        SendMessageW(GetDlgItem(hwnd,mode_transparent),BM_SETCHECK,black?BST_UNCHECKED:BST_CHECKED,0);
        SendMessageW(GetDlgItem(hwnd,mode_black),BM_SETCHECK,black?BST_CHECKED:BST_UNCHECKED,0);
        syncing_mode=false;
    }
    void sync_auto_check() {
        SendDlgItemMessageW(hwnd,auto_new_windows,BM_SETCHECK,profile.preferences.auto_hide?BST_CHECKED:BST_UNCHECKED,0);
    }
    void sync_capture_check() {
        SendDlgItemMessageW(hwnd,screen_shield_check,BM_SETCHECK,capture_shield.active()?BST_CHECKED:BST_UNCHECKED,0);
    }
    void poll_capture_shield() {
        if (!capture_shield.active()) {
            if (!shield_status.empty()) {
                const auto error=capture_shield.report().error;
                sync_capture_check(); shield_status.clear(); update_runtime();
                if (error) fail(error);
            }
            return;
        }
        const auto r=capture_shield.report();
        const auto label=std::wstring(av::text_key(r.attached?L"shield.attached":L"shield.waiting",language));
        const auto detail=label+L" · "+std::to_wstring(r.attached)+L"/"+std::to_wstring(r.discovered)
            +(r.pending?L" · "+std::wstring(av::text_key(L"shield.connecting",language))+L": "+std::to_wstring(r.pending):L"")
            +(r.failed?L" · "+std::wstring(tr(Text::error))+L": "+std::to_wstring(r.failed):L"")
            +L" · GDI "+std::to_wstring(r.gdi_frames)
            +L" / DXGI "+std::to_wstring(r.dxgi_frames)+L" / WGC "+std::to_wstring(r.wgc_frames)
            +(r.error?L" · "+r.application+L": "+av::error_text(r.error):L"");
        if (detail!=shield_status) { shield_status=detail; if (!working || quiet_work) message(detail); }
    }
    void update_pick_overlay() {
        if (!pick_target || !IsWindow(pick_target)) {
            if (pick_overlay) ShowWindow(pick_overlay, SW_HIDE);
            return;
        }
        RECT target{};
        if (!GetWindowRect(pick_target, &target)) return;
        const int width = static_cast<int>(target.right - target.left);
        const int height = static_cast<int>(target.bottom - target.top);
        if (width < 2 || height < 2) return;
        if (!pick_overlay) {
            WNDCLASSEXW cls{sizeof(cls)};
            cls.lpfnWndProc = pick_overlay_procedure;
            cls.hInstance = instance;
            cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            cls.lpszClassName = L"Henglie.AkashaVeil.PickOverlay";
            RegisterClassExW(&cls);
            pick_overlay = CreateWindowExW(
                WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                cls.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, hwnd, nullptr, instance, nullptr);
            if (!pick_overlay) return;
            SetLayeredWindowAttributes(pick_overlay, 0, 190, LWA_ALPHA);
        }
        const int pad = std::max(1, px(2));
        const int band = std::max(2, px(3));
        SetWindowPos(pick_overlay, HWND_TOPMOST, target.left - pad, target.top - pad,
            width + 2 * pad, height + 2 * pad, SWP_NOACTIVATE);
        HRGN outer = CreateRectRgn(0, 0, width + 2 * pad, height + 2 * pad);
        HRGN inner = CreateRectRgn(band, band, width + 2 * pad - band, height + 2 * pad - band);
        CombineRgn(outer, outer, inner, RGN_DIFF);
        DeleteObject(inner);
        SetWindowRgn(pick_overlay, outer, TRUE);
        ShowWindow(pick_overlay, SW_SHOWNOACTIVATE);
        InvalidateRect(pick_overlay, nullptr, TRUE);
    }
    void begin_pick() {
        if (working) { message(tr(Text::busy)); return; }
        picking = true;
        pick_target = nullptr;
        if (pick_overlay) ShowWindow(pick_overlay, SW_HIDE);
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        message(av::text_key(L"pick.hint", language));
    }
    void update_pick() {
        if (!picking) return;
        POINT point{};
        if (!GetCursorPos(&point)) return;
        HWND hit = WindowFromPoint(point);
        if (hit) hit = GetAncestor(hit, GA_ROOT);
        if (hit) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hit, &pid);
            RECT area{};
            if (pid == GetCurrentProcessId() || !IsWindowVisible(hit) || IsIconic(hit)
                || !GetWindowRect(hit, &area) || area.right <= area.left || area.bottom <= area.top)
                hit = nullptr;
        }
        if (hit == pick_target) return;
        pick_target = hit;
        update_pick_overlay();
    }
    bool select_window(HWND target) {
        for (std::size_t row = 0; row < rows.size(); ++row) {
            if (windows[rows[row]].handle != reinterpret_cast<std::uintptr_t>(target)) continue;
            ListView_SetItemState(list, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(list, static_cast<int>(row), LVIS_SELECTED | LVIS_FOCUSED,
                LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(list, static_cast<int>(row), FALSE);
            SetFocus(list);
            selection_changed();
            return true;
        }
        return false;
    }
    void announce_picked(HWND target) {
        wchar_t title[512]{};
        GetWindowTextW(target, title, 512);
        message(std::wstring(av::text_key(L"pick.selected", language))
            + (title[0] ? L": " + std::wstring(title) : L""));
    }
    void finish_pick() {
        picking = false;
        if (pick_overlay) ShowWindow(pick_overlay, SW_HIDE);
        HWND target = pick_target;
        pick_target = nullptr;
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        if (!target) { message(av::text_key(L"pick.cancelled", language)); return; }
        if (process_view) command(view_windows);
        if (GetWindowTextLengthW(edit) > 0) SetWindowTextW(edit, L"");
        else render();
        if (select_window(target)) { announce_picked(target); return; }
        pending_pick = target;
        refresh_list();
    }
    void cancel_pick() {
        picking = false;
        pick_target = nullptr;
        if (pick_overlay) ShowWindow(pick_overlay, SW_HIDE);
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        message(av::text_key(L"pick.cancelled", language));
    }
    void selection_changed() {
        if (rendering) return;
        const auto targets=selected();
        std::wstring text = tr(Text::list_selection_summary);
        auto put = [&](std::size_t index, std::size_t value) {
            const std::wstring marker = L"{" + std::to_wstring(index) + L"}";
            const auto position = text.find(marker);
            if (position != std::wstring::npos) text.replace(position, marker.size(), std::to_wstring(value));
        };
        put(0, rows.size()); put(1, static_cast<std::size_t>(ListView_GetSelectedCount(list))); put(2, targets.size());
        wchar_t old[512]{}; GetDlgItemTextW(hwnd,selection_summary,old,512);
        if (text!=old) SetWindowTextW(GetDlgItem(hwnd,selection_summary),text.c_str());
        if (working && !quiet_work) return;
        auto enable=[&](int id,bool value) {
            const auto control=GetDlgItem(hwnd,id);
            if ((IsWindowEnabled(control)!=FALSE)!=value) EnableWindow(control,value);
        };
        for (const int id : {exclude,restore,remember,effects}) enable(id,!targets.empty());
        for (const int id : {exclude_all,restore_all,select_all,export_list}) enable(id,!rows.empty());
        enable(clear_selection,!targets.empty());
        enable(taskbar_icon_check,!targets.empty());
        const bool checked = !targets.empty() && std::all_of(targets.begin(), targets.end(), [&](const av::Window& w) {
            return mask_on_protect.count({w.pid,w.process_created}) || taskbar_masks.includes(w);
        });
        SendDlgItemMessageW(hwnd,taskbar_icon_check,BM_SETCHECK,checked ? BST_CHECKED : BST_UNCHECKED,0);
        for (const int id : {apply_rules,geometry}) enable(id,!profile.rules.empty());
    }
    int icon_for(const av::Window& window) {
        const auto key=window.path.empty() ? window.class_name : window.path;
        const auto found=icon_cache.find(key); if (found!=icon_cache.end()) return found->second;
        if (icon_cache.size()>=256) return 0;
        HICON icon=nullptr; bool owned=false;
        const HWND target=reinterpret_cast<HWND>(window.handle);
        DWORD_PTR result=0;
        if (SendMessageTimeoutW(target,WM_GETICON,ICON_SMALL2,0,SMTO_ABORTIFHUNG|SMTO_BLOCK,30,&result)) icon=reinterpret_cast<HICON>(result);
        if (!icon) icon=reinterpret_cast<HICON>(GetClassLongPtrW(target,GCLP_HICONSM));
        if (!icon && !window.path.empty() && window.path.rfind(L"\\\\",0)!=0) {
            SHFILEINFOW info{};
            if (SHGetFileInfoW(window.path.c_str(),0,&info,sizeof(info),SHGFI_ICON|SHGFI_SMALLICON)) { icon=info.hIcon; owned=true; }
        }
        if (!icon) icon=LoadIconW(nullptr,IDI_APPLICATION);
        HDC screen=GetDC(hwnd),dc=CreateCompatibleDC(screen); HBITMAP bitmap=CreateCompatibleBitmap(screen,px(20),px(30));
        const auto old=SelectObject(dc,bitmap); RECT rect{0,0,px(20),px(30)};
        HBRUSH mask=CreateSolidBrush(RGB(255,0,255)); FillRect(dc,&rect,mask); DeleteObject(mask);
        DrawIconEx(dc,px(2),px(7),icon,px(16),px(16),0,nullptr,DI_NORMAL);
        SelectObject(dc,old);
        const int index=ImageList_AddMasked(images,bitmap,RGB(255,0,255));
        DeleteObject(bitmap); DeleteDC(dc); ReleaseDC(hwnd,screen); if (owned) DestroyIcon(icon);
        icon_cache[key]=std::max(0,index); return std::max(0,index);
    }
    static bool needs_capture_session(const av::Effects& effects) {
        return effects.cover == av::Cover::none && (effects.hidden_algorithm != 0
            || (effects.capture_only && effects.mark != av::Mark::none));
    }
    static av::TargetMetadata target_metadata(const av::Window& window) {
        av::TargetMetadata metadata;
        metadata.handle = window.handle;
        metadata.pid = window.pid;
        metadata.process_created = window.process_created;
        metadata.title = window.title;
        metadata.path = window.path;
        metadata.class_name = window.class_name;
        return metadata;
    }
    static unsigned window_dpi(HWND window) {
        using GetDpi = UINT(WINAPI*)(HWND);
        if (const auto get = reinterpret_cast<GetDpi>(GetProcAddress(
                GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"))) {
            const UINT value = get(window);
            if (value >= 48 && value <= 960) return value;
        }
        HDC dc = GetDC(window);
        const int value = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
        if (dc) ReleaseDC(window, dc);
        return value >= 48 && value <= 960 ? static_cast<unsigned>(value) : 96;
    }
    static std::vector<std::uint8_t> utf8_text(const std::wstring& value) {
        std::vector<std::uint8_t> out;
        if (value.empty()) return out;
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
        if (size <= 0) return out;
        out.resize(static_cast<std::size_t>(size));
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                static_cast<int>(value.size()), reinterpret_cast<char*>(out.data()),
                size, nullptr, nullptr) != size)
            out.clear();
        return out;
    }
    static av::WatermarkPlan watermark_plan(const av::Effects& effects,
        const std::wstring& key, unsigned dpi) {
        av::WatermarkPlan plan;
        const bool hidden = effects.hidden_algorithm != 0;
        if (effects.mark != av::Mark::none)
            plan.visibility = hidden
                ? av::WatermarkVisibility::capture_only_explicit_hidden
                : av::WatermarkVisibility::capture_only_explicit;
        else
            plan.visibility = av::WatermarkVisibility::capture_only_hidden;
        plan.capture_only_route = effects.capture_route == 2
            ? av::CaptureOnlyRoute::proxy_source_b
            : av::CaptureOnlyRoute::display_capture_a;
        if (!effects.capture_only) {
            plan.visibility=av::WatermarkVisibility::screen_and_capture;
            plan.capture_only_route=av::CaptureOnlyRoute::none;
        }
        plan.explicit_layer = av::explicit_watermark_for_capture(effects, dpi);
        if (hidden) {
            const auto payload = effects.hidden_payload_bytes.empty()
                ? utf8_text(effects.hidden_payload) : effects.hidden_payload_bytes;
            plan.hidden_layer = av::make_hidden_watermark(
                static_cast<std::uint16_t>(effects.hidden_algorithm), payload,
                utf8_text(key));
        }
        return plan;
    }
    bool has_session(const av::WindowKey& key) const {
        return capture_sessions.count(key) || proxy_sessions.count(key);
    }
    void update_session_timer() {
        if (!hwnd || !IsWindow(hwnd)) return;
        if (capture_sessions.empty() && proxy_sessions.empty())
            KillTimer(hwnd, 8);
        else if (!SetTimer(hwnd, 8, 100, nullptr))
            fail(ERROR_NO_SYSTEM_RESOURCES);
    }
    void stop_capture_session(const av::WindowKey& key) {
        if (const auto found = capture_sessions.find(key); found != capture_sessions.end()) {
            if (found->second.session) found->second.session->stop();
            capture_sessions.erase(found);
        }
        if (const auto found = proxy_sessions.find(key); found != proxy_sessions.end()) {
            if (found->second.session) found->second.session->stop();
            proxy_sessions.erase(found);
        }
        session_keys.erase(key);
        update_session_timer();
    }
    void stop_capture_sessions(const std::vector<av::Window>& targets) {
        for (const auto& window : targets) stop_capture_session(av::window_key(window));
    }
    void stop_all_sessions() {
        std::vector<av::WindowKey> keys;
        for (const auto& item : capture_sessions) keys.push_back(item.first);
        for (const auto& item : proxy_sessions) keys.push_back(item.first);
        for (const auto& key : keys) stop_capture_session(key);
        update_session_timer();
    }
    bool start_capture_session(const av::Window& window, const av::Effects& effects,
        const std::wstring& key, std::wstring& detail) {
        detail.clear();
        if (!av::same_window(window)) {
            detail = tr(Text::capture_target_unavailable);
            return false;
        }
        const auto key_id = av::window_key(window);
        stop_capture_session(key_id);
        if (capture_sessions.size() + proxy_sessions.size() >= 8) {
            detail = tr(Text::capture_limit);
            return false;
        }
        DWORD affinity_error = 0;
        if (!av::apply_affinity(window, av::Mode::none, affinity_error)) {
            detail = av::error_text(affinity_error);
            return false;
        }
        layers.remove(window);
        const unsigned target_dpi = window_dpi(reinterpret_cast<HWND>(window.handle));
        const auto plan = watermark_plan(effects, key, target_dpi);
        av::HiddenEmbedderSet embedders{
            av::make_dct_embedder(), av::make_dwt_embedder(), av::make_robust_embedder()};
        av::CompositionError composition_error;
        if (!av::WatermarkFrameComposer::validate_plan(plan, embedders,
                composition_error)) {
            detail = composition_error.detail.empty()
                ? tr(Text::watermark_plan_failed) : composition_error.detail;
            return false;
        }
        if (effects.capture_only && effects.capture_route == 2) {
            auto session = std::make_unique<av::ProxySourceSession>();
            av::ProxySourceConfig config;
            config.target = target_metadata(window);
            config.plan = plan;
            config.title = tr(Text::capture_proxy_title);
            config.cloak = true;
            config.fps = 30;
            if (!session->start(config, composition_error)) {
                detail = composition_error.detail.empty()
                    ? tr(Text::capture_proxy_failed) : composition_error.detail;
                return false;
            }
            proxy_sessions[key_id] = ProxySession{std::move(session), window, effects};
        } else {
            auto session = std::make_unique<av::CaptureOnlyRenderSession>();
            av::CaptureOnlyRenderConfig config;
            config.capture_only=effects.capture_only;
            config.pipeline.source.kind = av::CaptureSourceKind::window;
            config.pipeline.source.window = reinterpret_cast<HWND>(window.handle);
            config.pipeline.target = target_metadata(window);
            config.pipeline.preferred_backend = av::CaptureBackendKind::automatic;
            config.pipeline.watermark = plan.explicit_layer;
            config.pipeline.hidden.enabled = effects.hidden_algorithm != 0;
            config.pipeline.hidden.packet = plan.hidden_layer.packet;
            config.pipeline.hidden.key = plan.hidden_layer.key;
            config.pipeline.hidden_embedder = effects.hidden_algorithm == 2
                ? embedders.dwt : effects.hidden_algorithm == 3 ? embedders.robust : embedders.dct;
            config.sync_interval_ms = 100;
            av::PipelineError pipeline_error;
            if (!session->start(config, pipeline_error)) {
                detail = pipeline_error.detail.empty()
                    ? tr(Text::display_capture_failed)
                    : pipeline_error.detail;
                return false;
            }
            capture_sessions[key_id] = CaptureSession{std::move(session), window, effects};
        }
        session_keys[key_id] = key;
        update_session_timer();
        return true;
    }
    void poll_sessions() {
        for (auto it = capture_sessions.begin(); it != capture_sessions.end();) {
            std::map<av::WindowKey, CaptureSession>::iterator current = it++;
            auto& entry = current->second;
            entry.session->sync();
            const auto snapshot = entry.session->status();
            if (snapshot.state == av::RenderSessionState::target_lost
                || snapshot.state == av::RenderSessionState::failed
                || snapshot.state == av::RenderSessionState::stopped) {
                const auto detail = snapshot.detail;
                entry.session->stop();
                session_keys.erase(current->first);
                capture_sessions.erase(current);
                message(std::wstring(tr(Text::capture_session_end)) + L" " + detail);
            } else if (!entry.ready_reported && snapshot.published_frames>0 && snapshot.capture_layer_visible) {
                entry.ready_reported=true;message(tr(Text::effect_active));InvalidateRect(list,nullptr,FALSE);
            }
        }
        for (auto it = proxy_sessions.begin(); it != proxy_sessions.end();) {
            std::map<av::WindowKey, ProxySession>::iterator current = it++;
            auto& entry = current->second;
            const auto snapshot = entry.session->status();
            if (snapshot.state == av::ProxySourceState::target_gone
                || snapshot.state == av::ProxySourceState::failed
                || snapshot.state == av::ProxySourceState::stopped) {
                const auto detail = snapshot.detail;
                entry.session->stop();
                session_keys.erase(current->first);
                proxy_sessions.erase(current);
                message(std::wstring(tr(Text::capture_session_failed)) + L" " + detail);
            } else if (!entry.ready_reported && snapshot.published_frames>0) {
                entry.ready_reported=true;message(tr(Text::effect_active));InvalidateRect(list,nullptr,FALSE);
            }
        }
        update_session_timer();
    }
    std::wstring state_for(const av::Window& w) const {
        auto result=std::wstring(!w.affinity_known ? tr(Text::unknown) : w.mode==av::Mode::exclude
            ? av::text_key(L"state.transparent",language) : w.mode==av::Mode::blank
            ? av::text_key(L"state.black",language) : tr(Text::normal));
        if (const auto* e=layers.get(w)) {
            if (layers.problem(w)) return result+L" + "+tr(Text::error);
            if (e->cover!=av::Cover::none) result=tr(e->cover==av::Cover::solid ? Text::solid_cover : Text::label_cover);
            if (e->mark!=av::Mark::none) result+=L" + "+std::wstring(tr(Text::effect_active));
        }
        const auto key=av::window_key(w);
        if (const auto found=capture_sessions.find(key);found!=capture_sessions.end())
            result+=L" + "+std::wstring(tr(found->second.ready_reported?Text::effect_active:Text::busy));
        else if (const auto proxy=proxy_sessions.find(key);proxy!=proxy_sessions.end())
            result+=L" + "+std::wstring(tr(proxy->second.ready_reported?Text::effect_active:Text::busy));
        return result;
    }
    void draw_row(NMLVCUSTOMDRAW& draw) {
        const int index=static_cast<int>(draw.nmcd.dwItemSpec);
        if (index<0 || static_cast<std::size_t>(index)>=rows.size()) return;
        const auto& window=windows[rows[index]];
        const UINT state=ListView_GetItemState(list,index,LVIS_SELECTED|LVIS_FOCUSED);
        const bool selected=(state&LVIS_SELECTED)!=0;
        COLORREF fill=panel,ink=fg;
        if (index%2) {
            const int shift=dark ? 9 : -10;
            fill=RGB(std::clamp<int>(GetRValue(panel)+shift,0,255),std::clamp<int>(GetGValue(panel)+shift,0,255),std::clamp<int>(GetBValue(panel)+shift,0,255));
        }
        if ((window.affinity_known && window.mode!=av::Mode::none) || layers.get(window) || has_session(av::window_key(window))) {
            const auto color=profile.accent;
            fill=RGB((3*GetRValue(fill)+GetRValue(color))/4,(3*GetGValue(fill)+GetGValue(color))/4,(3*GetBValue(fill)+GetBValue(color))/4);
        }
        if (selected) { fill=dark ? RGB(57,83,112) : GetSysColor(COLOR_HIGHLIGHT); ink=dark ? RGB(255,255,255) : GetSysColor(COLOR_HIGHLIGHTTEXT); }
        RECT row{}; ListView_GetItemRect(list,index,&row,LVIR_BOUNDS);
        const HDC dc=draw.nmcd.hdc; const int saved=SaveDC(dc); IntersectClipRect(dc,row.left,row.top,row.right,row.bottom);
        const HBRUSH brush=CreateSolidBrush(fill); FillRect(dc,&row,brush); DeleteObject(brush);
        SetTextColor(dc,ink); SetBkMode(dc,TRANSPARENT); SelectObject(dc,font);
        const auto direction = rtl ? av::ui::TextDirection::rtl : av::ui::TextDirection::ltr;
        for (int column=0;column<5;++column) {
            RECT cell{}; ListView_GetSubItemRect(list,index,column,LVIR_BOUNDS,&cell);
            if (!column) {
                // Subitem zero returns the whole row; its column can be at either edge.
                RECT heading{}; const HWND header=ListView_GetHeader(list);
                Header_GetItemRect(header,0,&heading);
                MapWindowPoints(header,list,reinterpret_cast<POINT*>(&heading),2);
                cell.left=heading.left; cell.right=heading.right;
                const int icon_x = rtl ? cell.right-px(22) : cell.left+px(3);
                ImageList_Draw(images,icon_for(window),dc,icon_x,cell.top+(cell.bottom-cell.top-px(30))/2,ILD_TRANSPARENT);
                if (rtl) cell.right-=px(26); else cell.left+=px(26);
            } else cell.left+=px(6);
            cell.right-=px(6);
            wchar_t value[4096]{}; ListView_GetItemText(list,index,column,value,4096);
            const auto kind = static_cast<av::ui::ColumnKind>(column);
            const UINT flags = av::ui::field_text_flags(kind, direction,
                DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX);
            DrawTextW(dc,av::ui::field_text(kind,direction,value).c_str(),-1,&cell,flags);
        }
        if ((state&LVIS_FOCUSED) && GetFocus()==list) { auto focus=row; InflateRect(&focus,-1,-1); DrawFocusRect(dc,&focus); }
        RestoreDC(dc,saved);
    }
    void scroll_to(const av::WindowKey& key) {
        RECT row_rect{};
        if (!ListView_GetItemRect(list,0,&row_rect,LVIR_BOUNDS)) return;
        for (std::size_t row=0;row<rows.size();++row) if (av::window_key(windows[rows[row]])==key) {
            ListView_Scroll(list,0,(static_cast<int>(row)-ListView_GetTopIndex(list))*(row_rect.bottom-row_rect.top)); break;
        }
    }
    void fail(DWORD error) { message(std::wstring(tr(Text::error)) + L" " + av::error_text(error)); }
    void restore_main() {
        ShowWindow(hwnd,SW_RESTORE); SetForegroundWindow(hwnd);
        const HWND popup=GetLastActivePopup(hwnd);
        if (popup!=hwnd && IsWindowVisible(popup)) SetForegroundWindow(popup);
    }
    void update_runtime() {
        const auto& options=profile.preferences;
        if (randomized_tip.empty()) randomized_tip=av::random_label();
        if (randomized_title.empty()) randomized_title=av::random_label();
        const LPCWSTR icons[]={IDI_APPLICATION,IDI_INFORMATION,IDI_WARNING,IDI_QUESTION,IDI_ERROR};
        const std::size_t selected_icon=options.random_tray_icon ? static_cast<std::size_t>(randomized_tip.back())%5 : 0;
        static HICON brand_icon=nullptr;
        if (!brand_icon) brand_icon=av::load_app_icon(instance,GetSystemMetrics(SM_CXSMICON));
        const HICON icon=options.random_tray_icon ? LoadIconW(nullptr,icons[selected_icon]) : (brand_icon ? brand_icon : LoadIconW(nullptr,icons[0]));
        if (!tray.update(options.tray,icon,options.random_tooltip ? randomized_tip : tr(Text::title))) fail(ERROR_NOT_READY);
        const auto old_style=GetWindowLongPtrW(hwnd,GWL_EXSTYLE);
        const auto style=(old_style & ~static_cast<LONG_PTR>(WS_EX_APPWINDOW|WS_EX_TOOLWINDOW))
            | (options.hide_taskbar && tray.active() ? WS_EX_TOOLWINDOW : WS_EX_APPWINDOW);
        if (style!=old_style || (taskbar_style_dirty && !preferences_open)) {
            const bool visible=IsWindowVisible(hwnd)!=FALSE;
            const bool cycle_visibility=visible && !preferences_open;
            if (cycle_visibility) ShowWindow(hwnd,SW_HIDE);
            SetWindowLongPtrW(hwnd,GWL_EXSTYLE,style);
            SetWindowPos(hwnd,nullptr,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED|(cycle_visibility ? SWP_SHOWWINDOW : 0));
            taskbar_style_dirty=preferences_open;
        }
        if (shown && !tray.active() && !IsWindowVisible(hwnd)) restore_main();
        DWORD actual=0;
        const bool known=GetWindowDisplayAffinity(hwnd,&actual)!=FALSE;
        const DWORD desired=options.self_protect ? 0x11 : 0;
        if ((options.self_protect || (known && actual)) && actual!=desired)
            if (!SetWindowDisplayAffinity(hwnd,desired)) fail(GetLastError());
        privacy.set_enabled(options.self_protect);
        if (options.auto_hide && !auto_guard.active() && !auto_guard.error()) {
            DWORD error=0;
            protect_existing_pending=options.protect_on_start;
            auto_protected_count=0; auto_last_error=0;
            if (!auto_guard.start(hwnd,window_discovered,preferred_mode(),error,auto_test_thread)) {
                profile.preferences.auto_hide=false; persist(); sync_auto_check(); fail(error);
            } else message(std::wstring(tr(Text::auto_protection))+L" · "+tr(Text::busy));
        } else if (!options.auto_hide) {
            auto_guard.stop(); protect_existing_pending=false;
        }
        if (options.auto_refresh || capture_shield.active()) {
            if (!SetTimer(hwnd,7,250,nullptr)) fail(ERROR_NO_SYSTEM_RESOURCES);
        } else KillTimer(hwnd,7);
    }
    DWORD commit_profile(const av::Profile& candidate,bool refresh_appearance=true) {
        DWORD error=0;
        if (config_path.empty()) return ERROR_PATH_NOT_FOUND;
        if (!av::save_profile_v4(config_path,modern_profile(candidate),error)) return error;
        const bool enable=!profile.preferences.auto_hide && candidate.preferences.auto_hide;
        profile=candidate;
        if (enable) { auto_tracker.clear(); auto_guard.stop(); }
        if (refresh_appearance) appearance(); else sync_auto_check();
        if (enable && auto_guard.error()) {
            DWORD start_error=0;
            protect_existing_pending=profile.preferences.protect_on_start;
            if (!auto_guard.start(hwnd,window_discovered,preferred_mode(),start_error,auto_test_thread)) {
                profile.preferences.auto_hide=false; persist(); sync_auto_check(); return start_error;
            }
        }
        auto_guard.set_mode(preferred_mode());
        update_runtime();
        return ERROR_SUCCESS;
    }
    void open_preferences() {
        if (preferences_open) { restore_main(); return; }
        preferences_open=true;
        av::show_preferences(hwnd,profile,this,[](void* context,const av::Profile& candidate) -> DWORD { return static_cast<App*>(context)->commit_profile(candidate); });
        preferences_open=false;
        if (IsWindow(hwnd)) update_runtime();
    }
    void tray_menu() {
        HMENU menu=CreatePopupMenu();
        AppendMenuW(menu,MF_STRING,show_window,tr(Text::show_window));
        AppendMenuW(menu,MF_STRING|(working ? MF_GRAYED : 0),preferences,tr(Text::preferences));
        AppendMenuW(menu,MF_STRING,help,tr(Text::help_menu));
        AppendMenuW(menu,MF_SEPARATOR,0,nullptr); AppendMenuW(menu,MF_STRING,exit_app,tr(Text::exit));
        POINT point{}; GetCursorPos(&point); SetForegroundWindow(hwnd);
        const UINT id=TrackPopupMenuEx(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON|(rtl?TPM_LAYOUTRTL:0),point.x,point.y,hwnd,nullptr);
        DestroyMenu(menu); PostMessageW(hwnd,WM_NULL,0,0); if (id) command(static_cast<int>(id));
    }
    void clear_taskbar_icons(const std::vector<av::Window>& targets) {
        for (const auto& w : targets) mask_on_protect.erase({w.pid,w.process_created});
        taskbar_masks.clear(targets);
        if (taskbar_masks.idle()) KillTimer(hwnd, taskbar_timer);
    }
    void mask_taskbar_icons(const std::vector<av::Window>& targets) {
        if (targets.empty()) return;
        if (!SetTimer(hwnd, taskbar_timer, 100, nullptr) || !taskbar_masks.request(targets)) {
            message(av::text_key(L"taskbar.mask.failed", language));
            if (taskbar_masks.idle()) KillTimer(hwnd, taskbar_timer);
        }
        for (const auto& w : targets) mask_on_protect.erase({w.pid,w.process_created});
    }
    void toggle_taskbar_icons() {
        const auto targets = selected();
        if (SendDlgItemMessageW(hwnd,taskbar_icon_check,BM_GETCHECK,0,0) != BST_CHECKED) {
            clear_taskbar_icons(targets);
            message(tr(Text::ready));
        } else {
            std::vector<av::Window> protected_now;
            for (const auto& w : targets) {
                DWORD affinity = 0;
                if (av::same_window(w) && GetWindowDisplayAffinity(reinterpret_cast<HWND>(w.handle), &affinity)
                    && affinity && av::valid_mode(affinity)) protected_now.push_back(w);
                else mask_on_protect.emplace(w.pid,w.process_created);
            }
            if (protected_now.empty()) message(av::text_key(L"taskbar.mask.tooltip",language));
            else mask_taskbar_icons(protected_now);
        }
        selection_changed();
    }
    void poll_taskbar_masks() {
        using Notice = av::TaskbarMasks::Notice;
        const auto notice = taskbar_masks.tick();
        switch (notice) {
        case Notice::active: message(av::text_key(L"taskbar.mask.active", language)); break;
        case Notice::unavailable: message(av::text_key(L"taskbar.mask.failed", language)); break;
        case Notice::lost: message(av::text_key(L"taskbar.mask.lost", language)); break;
        case Notice::none: break;
        }
        if (notice != Notice::none) selection_changed();
        if (taskbar_masks.idle()) KillTimer(hwnd, taskbar_timer);
    }
    void show_settings() {
        const HMENU menu = CreatePopupMenu(), themes = CreatePopupMenu(), languages = CreatePopupMenu();
        menu_label_count = 0;
        auto item = [&](HMENU parent, UINT_PTR id, Text key, bool checked = false, bool submenu = false) {
            const UINT flags = (dark ? MF_OWNERDRAW : MF_STRING) | (checked ? MF_CHECKED : 0) | (submenu ? MF_POPUP : 0);
            auto& label = menu_labels[menu_label_count++]; label = {tr(key), submenu, checked};
            AppendMenuW(parent, flags, id, dark ? reinterpret_cast<LPCWSTR>(&label) : label.text);
        };
        auto named = [&](HMENU parent, UINT_PTR id, const wchar_t* text, bool checked = false) {
            const UINT flags = (dark ? MF_OWNERDRAW : MF_STRING) | (checked ? MF_CHECKED : 0);
            auto& label = menu_labels[menu_label_count++]; label = {text, false, checked};
            AppendMenuW(parent, flags, id, dark ? reinterpret_cast<LPCWSTR>(&label) : label.text);
        };
        item(menu,preferences,Text::preferences); item(menu,help,Text::help_menu);
        named(menu,watermark_files,av::text_key(L"watermark.files.entry",language));
        item(menu,rules_dialog,Text::rules);
        AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
        item(themes,theme_system,Text::system,profile.theme == av::Theme::system);
        item(themes,theme_light,Text::light,profile.theme == av::Theme::light);
        item(themes,theme_dark,Text::dark,profile.theme == av::Theme::dark);
        AppendMenuW(themes,MF_SEPARATOR,0,nullptr); item(themes,accent,Text::accent);
        item(languages,lang_auto,Text::automatic,profile.language == L"auto");
        item(languages,lang_zh,Text::chinese,profile.language == L"zh"); item(languages,lang_en,Text::english,profile.language == L"en");
        named(languages,lang_es,L"Español",profile.language == L"es");
        named(languages,lang_fr,L"Français",profile.language == L"fr");
        named(languages,lang_ru,L"Русский",profile.language == L"ru");
        named(languages,lang_ar,L"العربية",profile.language == L"ar");
        named(languages,lang_tr,L"Türkçe",profile.language == L"tr");
        named(languages,lang_ja,L"日本語",profile.language == L"ja");
        named(languages,lang_ko,L"한국어",profile.language == L"ko");
        item(menu,reinterpret_cast<UINT_PTR>(themes),Text::theme,false,true);
        item(menu,reinterpret_cast<UINT_PTR>(languages),Text::language,false,true);
        AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
        item(menu,self_exclude,Text::self_exclude); item(menu,self_restore,Text::self_restore);
        AppendMenuW(menu,MF_SEPARATOR,0,nullptr); item(menu,exit_app,Text::exit);
        if (dark) {
            MENUINFO info{sizeof(info)}; info.fMask = MIM_BACKGROUND | MIM_APPLYTOSUBMENUS; info.hbrBack = surface;
            SetMenuInfo(menu,&info);
        }
        RECT button{}; GetWindowRect(GetDlgItem(hwnd,settings),&button);
        UINT menu_flags = TPM_RETURNCMD|TPM_BOTTOMALIGN;
        int menu_x = button.right;
        if (rtl) { menu_flags |= TPM_LEFTALIGN|TPM_LAYOUTRTL; menu_x = button.left; }
        else menu_flags |= TPM_RIGHTALIGN;
        const UINT selected_id = TrackPopupMenuEx(menu,menu_flags,menu_x,button.top,hwnd,nullptr);
        DestroyMenu(menu);
        if (selected_id) command(static_cast<int>(selected_id));
    }
    void measure_layout() {
        av::ui::MainLayoutSpec spec;
        spec.dpi = dpi;
        HDC dc = GetDC(hwnd);
        const auto old = dc ? SelectObject(dc, font) : nullptr;
        for (const auto button : buttons) {
            const int id = GetDlgCtrlID(button);
            wchar_t label[256]{};
            if (id != refresh) GetWindowTextW(button, label, 256);
            const auto* caption = id == refresh ? tr(Text::refresh) : label;
            SIZE size{}; if (dc) GetTextExtentPoint32W(dc, caption, lstrlenW(caption), &size);
            spec.buttons.push_back({id, size.cx});
        }
        for (const int id : protection_checks) {
            wchar_t caption[256]{}; GetDlgItemTextW(hwnd,id,caption,256);
            SIZE size{}; if (dc) GetTextExtentPoint32W(dc,caption,lstrlenW(caption),&size);
            spec.buttons.push_back({id, size.cx + px(id==taskbar_icon_check ? 18 : 10)});
        }
        auto measure = [&](Text key) {
            SIZE size{};
            if (dc) GetTextExtentPoint32W(dc, tr(key), lstrlenW(tr(key)), &size);
            return size.cx + px(12);
        };
        auto measure_key = [&](const wchar_t* text) {
            SIZE size{};
            if (dc) GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
            return size.cx + px(12);
        };
        spec.action_label_width = measure(Text::actions);
        spec.profile_label_width = measure(Text::profiles);
        spec.batch_label_width = measure(Text::filtered_actions);
        spec.mode_label_width = measure_key(av::text_key(L"pref.scheme",language));
        if (dc) { if (old) SelectObject(dc, old); ReleaseDC(hwnd, dc); }
        layout_metrics = std::move(spec);
    }
    av::ui::MainLayout current_layout(int client_width, int client_height) {
        layout_metrics.client_width = client_width;
        layout_metrics.client_height = client_height;
        return av::ui::resolve_main_layout(layout_metrics,
            rtl ? av::ui::TextDirection::rtl : av::ui::TextDirection::ltr);
    }
    POINT minimum_window_size() {
        RECT frame{0, 0, av::ui::minimum_client_width(layout_metrics),
            av::ui::minimum_main_client_height(layout_metrics)};
        constexpr DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        using AdjustForDpi = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
        static const auto adjust = reinterpret_cast<AdjustForDpi>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"),"AdjustWindowRectExForDpi"));
        if (!adjust || !adjust(&frame,style,FALSE,WS_EX_CONTROLPARENT,dpi))
            AdjustWindowRectEx(&frame,style,FALSE,WS_EX_CONTROLPARENT);
        LONG height = frame.bottom - frame.top;
        MONITORINFO monitor{sizeof(monitor)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor))
            height = std::min(height, monitor.rcWork.bottom - monitor.rcWork.top);
        return {std::max<LONG>(px(760), frame.right - frame.left), height};
    }
    void layout() {
        RECT r{}; GetClientRect(hwnd, &r);
        if (!list) return;
        const auto layout = current_layout(r.right, r.bottom);
        side_scroll = std::clamp(side_scroll, 0, std::max(0, layout.max_side_scroll));
        if (!layout.side_scroll_needed) side_scroll = 0;
        const int shift = side_scroll;
        struct Placement { HWND control; av::ui::RectI rect; UINT flags; };
        std::array<Placement, 64> placements{};
        unsigned count = 0;
        auto move = [&](HWND control, av::ui::RectI rect, bool scrolled = false) {
            if (!control) return;
            if (scrolled) { rect.top -= shift; rect.bottom -= shift; }
            RECT previous{}; GetWindowRect(control, &previous);
            MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&previous), 2);
            const bool same_position = previous.left == rect.left && previous.top == rect.top;
            const bool same_size = previous.right - previous.left == rect.width()
                && previous.bottom - previous.top == rect.height();
            if (same_position && same_size) return;
            const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER
                | (same_position ? SWP_NOMOVE : 0) | (same_size ? SWP_NOSIZE : 0);
            placements[count++] = {control, rect, flags};
        };
        move(tab, layout.tab);
        move(GetDlgItem(hwnd,clear_filter), layout.clear_filter);
        move(edit, layout.filter);
        move(list, layout.list);
        move(GetDlgItem(hwnd,selection_summary), layout.summary);
        move(status, layout.status);
        move(aim_control, layout.aim, true);
        auto place = [&](int id, const av::ui::RectI& rect, bool scrolled) {
            move(GetDlgItem(hwnd,id), rect, scrolled);
        };
        for (int i = 0; i < layout.button_count; ++i) place(layout.ids[i], layout.buttons[i], true);
        place(mode_group, layout.mode_label, true);
        place(mode_transparent, layout.mode_transparent, true);
        place(mode_black, layout.mode_black, true);
        place(profile_group, layout.group_labels[1], true);
        place(batch_group, layout.group_labels[2], true);
        auto update_frame = [&](RECT& previous, const av::ui::RectI& rect) {
            const RECT next{rect.left, rect.top - shift, rect.right, rect.bottom - shift};
            if (EqualRect(&previous, &next)) return;
            InvalidateRect(hwnd, &previous, FALSE);
            InvalidateRect(hwnd, &next, FALSE);
            previous = next;
        };
        update_frame(mode_rect, layout.mode_group);
        update_frame(profile_rect, layout.profile_bounds);
        action_rect = {layout.action_bounds.left, layout.action_bounds.top - shift,
            layout.action_bounds.right, layout.action_bounds.bottom - shift};
        if (layout_width != r.right || layout_height != r.bottom) {
            const RECT previous{px(8), layout_height - px(25), layout_width - px(8), layout_height - px(25) + 1};
            const RECT next{px(8), r.bottom - px(25), r.right - px(8), r.bottom - px(25) + 1};
            InvalidateRect(hwnd, &previous, FALSE);
            InvalidateRect(hwnd, &next, FALSE);
            layout_width = r.right; layout_height = r.bottom;
        }
        if (count) {
            HDWP batch = BeginDeferWindowPos(static_cast<int>(count));
            for (unsigned i = 0; batch && i < count; ++i) {
                const auto& p = placements[i];
                batch = DeferWindowPos(batch, p.control, nullptr, p.rect.left, p.rect.top,
                    p.rect.width(), p.rect.height(), p.flags);
            }
            // A failed DeferWindowPos discards the batch. Apply the same diff as fallback.
            if (!batch || !EndDeferWindowPos(batch)) for (unsigned i = 0; i < count; ++i) {
                const auto& p = placements[i];
                SetWindowPos(p.control, nullptr, p.rect.left, p.rect.top, p.rect.width(), p.rect.height(), p.flags);
            }
        }
        // Keep column geometry stable throughout interactive resizing. Updating
        // it per pixel repeatedly lays out and repaints every visible list row.
        if (in_size_move) return;
        const int left_width = std::max<int>(1, layout.list.width());
        const int title_width = std::max(px(155), left_width*36/100);
        const int widths[] = {title_width, px(56), px(84), px(152), std::max(px(155), left_width-title_width-px(304))};
        int order[5]{};
        const auto visual = av::ui::visual_column_order(rtl ? av::ui::TextDirection::rtl : av::ui::TextDirection::ltr, 5);
        bool order_changed=!column_cache_valid;
        for (int i=0;i<5;++i) {
            order[i]=visual[static_cast<std::size_t>(i)];
            if (last_column_order[i]!=order[i]) order_changed=true;
        }
        bool widths_changed = false;
        for (int i=0;i<5;++i) if (last_column_widths[i]!=widths[i]) widths_changed=true;
        if (!widths_changed && !order_changed) return;
        // Suppress intermediate list/header paints while committing column changes.
        const bool visible = (GetWindowLongPtrW(list,GWL_STYLE) & WS_VISIBLE) != 0;
        if (visible) SendMessageW(list,WM_SETREDRAW,FALSE,0);
        for (int i=0;i<5;++i) {
            if (last_column_widths[i]==widths[i]) continue;
            ListView_SetColumnWidth(list,i,widths[i]);
            last_column_widths[i]=widths[i];
        }
        if (order_changed) {
            for (int i=0;i<5;++i) last_column_order[i]=order[i];
            column_cache_valid=true;
            SendMessageW(list, LVM_SETCOLUMNORDERARRAY, 5, reinterpret_cast<LPARAM>(order));
        }
        if (visible) SendMessageW(list,WM_SETREDRAW,TRUE,0);
        RedrawWindow(list,nullptr,nullptr,RDW_INVALIDATE|RDW_FRAME|RDW_ALLCHILDREN);
    }
    bool scroll_side_buttons(int delta) {
        RECT r{}; GetClientRect(hwnd, &r);
        const auto main_layout = current_layout(r.right, r.bottom);
        if (main_layout.max_side_scroll <= 0) return false;
        const int next = av::ui::scroll_side(side_scroll, delta, main_layout);
        if (next == side_scroll) return false;
        side_scroll = next; layout(); return true;
    }
    void appearance() {
        language = av::choose_language(profile.language, av::system_language());
        dark = profile.theme == av::Theme::dark || (profile.theme == av::Theme::system && av::system_dark());
        rtl = av::ui::is_rtl_language(language);
        const auto palette = av::ui::resolve_palette(static_cast<int>(profile.theme), av::system_dark(), profile.accent);
        bg = palette.window_bg;
        panel = palette.panel_bg;
        fg = palette.text;
        if (background) DeleteObject(background);
        if (surface) DeleteObject(surface);
        background = CreateSolidBrush(bg); surface = CreateSolidBrush(panel);
        ListView_SetBkColor(list, panel); ListView_SetTextBkColor(list, panel); ListView_SetTextColor(list, fg);
        SetWindowTheme(list, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        const BOOL dark_title = dark; DwmSetWindowAttribute(hwnd, 20, &dark_title, sizeof(dark_title));
        if (randomized_title.empty()) randomized_title=av::random_label();
        const std::wstring title = profile.preferences.random_title ? randomized_title : std::wstring(tr(Text::title)) + L"  " AV_VERSION + (av::is_administrator() ? L" [" + std::wstring(tr(Text::administrator)) + L"]" : L"");
        SetWindowTextW(hwnd, title.c_str()); SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(tr(Text::filter)));
        const std::pair<Id, Text> labels[] = {{refresh,Text::refresh},{exclude,Text::exclude},{restore,Text::restore},
            {remember,Text::remember},{save,Text::save},{load,Text::load},{geometry,Text::geometry},{apply_rules,Text::apply_rules},
            {export_list,Text::export_list},{select_all,Text::select_all},{clear_selection,Text::clear_selection},
            {exclude_all,Text::exclude_all},{restore_all,Text::restore_all},{settings,Text::settings},{about,Text::about},
            {profile_group,Text::profiles},{effects,Text::effects},{batch_group,Text::filtered_actions}};
        for (auto [id, key] : labels) SetWindowTextW(GetDlgItem(hwnd, id), tr(key));
        SetWindowTextW(GetDlgItem(hwnd,clear_filter),L"×");
        SetWindowTextW(GetDlgItem(hwnd,mode_group),av::text_key(L"pref.scheme",language));
        SetWindowTextW(GetDlgItem(hwnd,mode_transparent),av::text_key(L"mode.transparent",language));
        SetWindowTextW(GetDlgItem(hwnd,mode_black),av::text_key(L"mode.black",language));
        SetWindowTextW(GetDlgItem(hwnd,auto_new_windows),av::text_key(L"auto.new_windows",language));
        SetWindowTextW(GetDlgItem(hwnd,screen_shield_check),av::text_key(L"shield.label",language));
        SetWindowTextW(GetDlgItem(hwnd,taskbar_icon_check),av::text_key(L"taskbar.mask.checkbox",language));
        sync_mode_checks();
        sync_auto_check();
        sync_capture_check();
        auto set_reading = [&](HWND control, bool value) {
            if (!control) return;
            auto ex = GetWindowLongPtrW(control, GWL_EXSTYLE);
            ex = value ? (ex | WS_EX_RTLREADING) : (ex & ~static_cast<LONG_PTR>(WS_EX_RTLREADING));
            SetWindowLongPtrW(control, GWL_EXSTYLE, ex);
        };
        main_theme.palette=palette; main_theme.rtl=rtl;
        for (const int id : protection_checks) {
            const HWND control=GetDlgItem(hwnd,id);
            if (!control) continue;
            if (mode_theme_ready) SetWindowTheme(control,dark?L"":L"Explorer",nullptr);
            else main_theme.apply(control);
            set_reading(control,rtl);
            auto ex=GetWindowLongPtrW(control,GWL_EXSTYLE);
            ex=rtl && !dark ? (ex|WS_EX_LAYOUTRTL) : (ex&~static_cast<LONG_PTR>(WS_EX_LAYOUTRTL));
            SetWindowLongPtrW(control,GWL_EXSTYLE,ex);
            InvalidateRect(control,nullptr,TRUE);
        }
        mode_theme_ready=true;
        if (aim_control) InvalidateRect(aim_control,nullptr,TRUE);
        if (tips) {
            for (auto [id,key] : {std::pair<int,Text>{exclude,Text::protection_tip},{effects,Text::effects},{restore,Text::restore_tip},{exclude_all,Text::all_tip},{restore_all,Text::all_tip},{clear_filter,Text::clear_filter},{auto_new_windows,Text::pref_auto}}) {
                TOOLINFOW tool{sizeof(tool)}; tool.hwnd=hwnd; tool.uId=reinterpret_cast<UINT_PTR>(GetDlgItem(hwnd,id)); tool.lpszText=const_cast<wchar_t*>(tr(key));
                SendMessageW(tips,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&tool));
            }
            {
                TOOLINFOW tool{sizeof(tool)}; tool.hwnd=hwnd; tool.uId=reinterpret_cast<UINT_PTR>(GetDlgItem(hwnd,taskbar_icon_check));
                tool.lpszText=const_cast<wchar_t*>(av::text_key(L"taskbar.mask.tooltip",language));
                SendMessageW(tips,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&tool));
            }
            if (aim_control) {
                TOOLINFOW tool{sizeof(tool)}; tool.hwnd=hwnd; tool.uId=reinterpret_cast<UINT_PTR>(aim_control);
                tool.lpszText=const_cast<wchar_t*>(av::text_key(L"pick.hint",language));
                SendMessageW(tips,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&tool));
            }
            {
                TOOLINFOW tool{sizeof(tool)}; tool.hwnd=hwnd; tool.uId=reinterpret_cast<UINT_PTR>(GetDlgItem(hwnd,exclude));
                tool.lpszText=const_cast<wchar_t*>(av::text_key(L"protect.tip",language));
                SendMessageW(tips,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&tool));
            }
        }
        for (const auto button : buttons) {
            auto style = GetWindowLongPtrW(button,GWL_STYLE);
            style = (style & ~static_cast<LONG_PTR>(BS_TYPEMASK)) | (dark ? BS_OWNERDRAW : BS_PUSHBUTTON);
            SetWindowLongPtrW(button,GWL_STYLE,style); SetWindowTheme(button,dark ? L"" : L"Explorer",nullptr);
            InvalidateRect(button,nullptr,TRUE);
        }
        set_reading(edit, rtl);
        set_reading(status, rtl);
        set_reading(GetDlgItem(hwnd, selection_summary), rtl);
        for (const auto button : buttons) set_reading(button, rtl);
        for (const HWND control : {status, GetDlgItem(hwnd, selection_summary)}) {
            auto style = GetWindowLongPtrW(control, GWL_STYLE);
            style = (style & ~static_cast<LONG_PTR>(SS_TYPEMASK)) | (rtl ? SS_RIGHT : SS_LEFTNOWORDWRAP);
            SetWindowLongPtrW(control, GWL_STYLE, style);
        }
        for (int i=0;i<2;++i) { TCITEMW item{}; item.mask=TCIF_TEXT; item.pszText=const_cast<wchar_t*>(tr(i ? Text::processes : Text::windows)); TabCtrl_SetItem(tab,i,&item); }
        TabCtrl_SetCurSel(tab,process_view ? 1 : 0); InvalidateRect(tab,nullptr,TRUE);
        const Text columns[] = {process_view ? Text::process_name : Text::window_title, Text::process, Text::architecture, Text::capture, Text::path};
        for (int i = 0; i < 5; ++i) { LVCOLUMNW c{}; c.mask = LVCF_TEXT; c.pszText = const_cast<wchar_t*>(tr(columns[i])); ListView_SetColumn(list, i, &c); }
        measure_layout();
        render(); layout(); InvalidateRect(hwnd,nullptr,FALSE);
        if (!working) message(std::wstring(tr(Text::ready))+L" · "+std::to_wstring(windows.size())+L" · "+tr(Text::rules)+L": "+std::to_wstring(profile.rules.size()));
    }
    std::vector<av::Window> selected() const {
        std::vector<av::Window> out;
        for (int index = ListView_GetNextItem(list, -1, LVNI_SELECTED); index >= 0; index = ListView_GetNextItem(list, index, LVNI_SELECTED)) {
            if (static_cast<std::size_t>(index) >= rows.size()) continue;
            const auto& w = windows[rows[index]];
            if (process_view) { for (const auto& other : windows) if (other.pid == w.pid && other.process_created == w.process_created) out.push_back(other); }
            else out.push_back(w);
        }
        return out;
    }
    void render() {
        rendering=true;
        const int top=ListView_GetTopIndex(list);
        av::WindowKey top_key{};
        if (top>=0 && static_cast<std::size_t>(top)<rows.size()) top_key=av::window_key(windows[rows[top]]);
        const int focused=ListView_GetNextItem(list,-1,LVNI_FOCUSED); av::WindowKey focus_key{};
        if (focused>=0 && static_cast<std::size_t>(focused)<rows.size()) focus_key=av::window_key(windows[rows[focused]]);
        const auto previous = selected();
        std::set<std::tuple<std::uintptr_t, DWORD, std::uint64_t>> identities;
        for (const auto& w : previous) identities.emplace(w.handle, w.pid, w.process_created);
        wchar_t query[1024]{}; GetWindowTextW(edit, query, 1024);
        auto lower = [](std::wstring s) { std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); }); return s; };
        const auto needle = lower(query);
        const bool same_query=needle==rendered_query; rendered_query=needle;
        rows.clear(); std::set<DWORD> seen;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            const auto& w = windows[i];
            if (!needle.empty() && lower(w.title + L" " + w.path + L" " + std::to_wstring(w.pid)).find(needle) == std::wstring::npos) continue;
            if (process_view && !seen.insert(w.pid).second) continue;
            rows.push_back(i);
        }
        std::stable_sort(rows.begin(), rows.end(), [&](std::size_t a, std::size_t b) {
            const auto& left = windows[a]; const auto& right = windows[b];
            int order = 0;
            if (sort_column == 1) order = left.pid < right.pid ? -1 : left.pid > right.pid;
            else if (sort_column == 3) order = static_cast<int>(left.mode) - static_cast<int>(right.mode);
            else if (sort_column==0 && process_view) {
                const auto l=left.path.substr(left.path.find_last_of(L"\\/")+1),r=right.path.substr(right.path.find_last_of(L"\\/")+1); order=l.compare(r);
            } else { const auto& l = sort_column == 4 ? left.path : sort_column == 2 ? left.architecture : left.title;
                const auto& r = sort_column == 4 ? right.path : sort_column == 2 ? right.architecture : right.title; order = l.compare(r); }
            return descending ? order > 0 : order < 0;
        });
        SendMessageW(list, WM_SETREDRAW, FALSE, 0); ListView_DeleteAllItems(list);
        for (std::size_t row = 0; row < rows.size(); ++row) {
            const auto& w = windows[rows[row]];
            std::wstring name = process_view ? w.path.substr(w.path.find_last_of(L"\\/") + 1) : w.title;
            if (name.empty()) name = w.title;
            LVITEMW item{}; item.mask = LVIF_TEXT|LVIF_IMAGE; item.iImage=icon_for(w); item.iItem = static_cast<int>(row); item.pszText = name.data();
            const int index = ListView_InsertItem(list, &item);
            auto set = [&](int column, const std::wstring& s) { ListView_SetItemText(list, index, column, const_cast<wchar_t*>(s.c_str())); };
            set(1, std::to_wstring(w.pid)); set(2, w.architecture.empty() ? tr(Text::unknown) : w.architecture);
            auto state=state_for(w);
            if (process_view) for (const auto& other : windows) if (other.pid==w.pid && other.process_created==w.process_created && state_for(other)!=state) { state=tr(Text::mixed); break; }
            set(3,state);
            set(4, w.path);
            if (identities.count({w.handle,w.pid,w.process_created})) ListView_SetItemState(list, index, LVIS_SELECTED, LVIS_SELECTED);
            if (av::window_key(w)==focus_key) ListView_SetItemState(list,index,LVIS_FOCUSED,LVIS_FOCUSED);
        }
        SendMessageW(list, WM_SETREDRAW, TRUE, 0); InvalidateRect(list, nullptr, TRUE);
        if (same_query) scroll_to(top_key);
        rendering=false; selection_changed();
    }
    template<class Work> void start(Work work,bool background_job=false) {
        if (working) return;
        if (worker.joinable()) worker.join();
        working = true; quiet_work=background_job; cancel = false;
        if (!background_job) {
            message(tr(Text::busy));
            for (const auto button : buttons) EnableWindow(button,FALSE);
            if (aim_control) EnableWindow(aim_control,FALSE);
            for (const int id : protection_checks) EnableWindow(GetDlgItem(hwnd,id),FALSE);
            EnableWindow(GetDlgItem(hwnd,refresh),TRUE); SetWindowTextW(GetDlgItem(hwnd,refresh),tr(Text::cancel));
            EnableWindow(tab,FALSE);
        }
        worker = std::thread([this, work] {
            auto result = std::make_unique<Result>();
            try { work(*result); } catch (...) { result->error = ERROR_NOT_ENOUGH_MEMORY; ++result->failed; }
            pending = std::move(result); PostMessageW(hwnd, completed, 0, 0);
        });
    }
    void refresh_list(bool automatic=false,bool publish=true,bool background_job=false) {
        const auto settings_snapshot=profile;
        const auto tracker=auto_tracker;
        const bool initial=!auto_initialized;
        start([this,settings_snapshot,tracker,automatic,publish,initial](Result& r) {
            r.enumeration=true; r.automatic=automatic; r.publish_windows=publish;
            r.windows=av::enumerate_windows(automatic || initial); r.tracker=tracker;
            if (!automatic) return;
            r.tracker.prune(r.windows);
            for (auto& window : r.windows) {
                if (cancel) break;
                if (window.pid==GetCurrentProcessId()) continue;
                // This opt-in pass only applies existing-window policies.
                // Newly created windows are handled directly by AutoWindowGuard.
                av::Mode requested=settings_snapshot.preferences.auto_mode; av::Effects effects; bool matched=false;
                for (const auto& rule:settings_snapshot.rules) if (av::matches(rule,window)) { matched=true; requested=rule.mode; effects=rule.effects; break; }
                if (!matched) for (const auto& program:settings_snapshot.preferences.programs) if (av::program_matches(program,window)) { matched=true; break; }
                if (!matched || (requested==av::Mode::none && !av::has_effects(effects)) || !r.tracker.needs_attempt(window,GetTickCount64(),settings_snapshot.preferences.window_wait_ms)) continue;
                const bool session=needs_capture_session(effects);
                DWORD error=0;
                const bool ok=session ? av::same_window(window)
                    : av::apply_affinity(window,av::effective_mode(requested,effects),error);
                if (session && !ok) error=ERROR_INVALID_WINDOW_HANDLE;
                r.tracker.complete(window,ok);
                if (ok) {
                    ++r.ok; r.applied.emplace_back(window,effects); DWORD actual=0;
                    window.affinity_known=GetWindowDisplayAffinity(reinterpret_cast<HWND>(window.handle),&actual) && av::valid_mode(actual);
                    if (window.affinity_known) window.mode=static_cast<av::Mode>(actual);
                } else { ++r.failed; if (!r.error) { r.error=error; r.target=window.title; } }
            }
        },background_job);
    }
    void protect_existing_if_requested() {
        if (protect_existing_pending && auto_guard.ready() && !working && profile.preferences.auto_hide) {
            protect_existing_pending=false; auto_tracker.clear();
            refresh_list(true,false,true);
        }
    }
    void auto_event(WPARAM wp,LPARAM lp) {
        if (!profile.preferences.auto_hide) return;
        if (!wp) {
            if (lp) {
                profile.preferences.auto_hide=false; persist(); sync_auto_check();
                protect_existing_pending=false; auto_guard.stop();
                message(std::wstring(tr(Text::auto_protection))+L" · "+av::error_text(static_cast<DWORD>(lp)));
            } else if (auto_guard.ready()) {
                message(std::wstring(tr(Text::auto_protection))+L" · "+tr(Text::ready));
                protect_existing_if_requested();
            }
            return;
        }
        const auto target=reinterpret_cast<HWND>(wp);
        DWORD actual=0;
        const bool known=GetWindowDisplayAffinity(target,&actual) && av::valid_mode(actual);
        if (lp || !known) {
            const auto error=lp?static_cast<DWORD>(lp):GetLastError();
            if (error && error!=auto_last_error) {
                auto_last_error=error;
                message(std::wstring(tr(Text::auto_protection))+L" · "+av::error_text(error));
            }
            return;
        }
        if (!actual) return;
        std::set<av::WindowKey> changed;
        for (auto& window:windows) if (window.handle==reinterpret_cast<std::uintptr_t>(target) && av::same_window(window)) {
            window.affinity_known=true; window.mode=static_cast<av::Mode>(actual);
            changed.insert(av::window_key(window));
        }
        refresh_changed_states(changed);
        ++auto_protected_count;
        SetTimer(hwnd,10,300,nullptr);
    }
    void auto_notice() {
        KillTimer(hwnd,10);
        if (!profile.preferences.auto_hide || !auto_protected_count) return;
        const auto notification=std::wstring(tr(Text::auto_protected))+L": "+std::to_wstring(auto_protected_count);
        message(notification);
        if (profile.preferences.notify_auto_hide) tray.notify(tr(Text::auto_protection),notification);
        auto_protected_count=0;
    }
    void timer() {
        poll_capture_shield();
        if (working || preferences_open) return;
        const auto now=GetTickCount64();
        const auto& options=profile.preferences;
        if (options.auto_refresh && now-last_refresh>=options.refresh_ms) {
            last_refresh=now; refresh_list(false,true,true);
        }
    }
    bool snapshot_changed(const std::vector<av::Window>& incoming) const {
        if (incoming.size()!=windows.size()) return true;
        std::map<av::WindowKey,const av::Window*> by_key;
        for (const auto& item : incoming) by_key.emplace(av::window_key(item),&item);
        for (const auto& previous : windows) {
            const auto found=by_key.find(av::window_key(previous));
            if (found==by_key.end()) return true;
            const auto& next=*found->second;
            if (previous.tid!=next.tid || previous.title!=next.title || previous.class_name!=next.class_name
                || previous.path!=next.path || previous.architecture!=next.architecture
                || previous.mode!=next.mode || previous.affinity_known!=next.affinity_known) return true;
        }
        return false;
    }
    void refresh_changed_states(const std::set<av::WindowKey>& changed) {
        if (changed.empty()) return;
        if (sort_column==3) { render(); return; }
        for (std::size_t row=0;row<rows.size();++row) {
            const auto& window=windows[rows[row]];
            bool affected=changed.count(av::window_key(window))!=0;
            if (process_view) for (const auto& key : changed)
                if (std::get<1>(key)==window.pid && std::get<2>(key)==window.process_created) affected=true;
            if (!affected) continue;
            auto state=state_for(window);
            if (process_view) for (const auto& other : windows)
                if (other.pid==window.pid && other.process_created==window.process_created && state_for(other)!=state) { state=tr(Text::mixed); break; }
            wchar_t old[512]{};
            ListView_GetItemText(list,static_cast<int>(row),3,old,512);
            if (state!=old) ListView_SetItemText(list,static_cast<int>(row),3,const_cast<wchar_t*>(state.c_str()));
            ListView_RedrawItems(list,static_cast<int>(row),static_cast<int>(row));
        }
    }
    void finish() {
        if (worker.joinable()) worker.join();
        const bool was_quiet=quiet_work;
        working = false; quiet_work=false; auto result = std::move(pending);
        if (!was_quiet) {
            shield_status.clear();
            for (const auto button : buttons) EnableWindow(button,TRUE);
            if (aim_control) EnableWindow(aim_control,TRUE);
            for (const int id : protection_checks) EnableWindow(GetDlgItem(hwnd,id),TRUE);
            EnableWindow(tab,TRUE);
            SetWindowTextW(GetDlgItem(hwnd,refresh),tr(Text::refresh));
        }
        if (!result) return;
        for (const auto& [target,effects] : result->applied) {
            const auto key=av::window_key(target);
            if (needs_capture_session(effects)) {
                bool same=false;
                if (const auto found=capture_sessions.find(key); found!=capture_sessions.end())
                    same=found->second.effects==effects;
                else if (const auto proxy_entry=proxy_sessions.find(key); proxy_entry!=proxy_sessions.end())
                    same=proxy_entry->second.effects==effects;
                if (same) continue;
                std::wstring secret;
                if (const auto secret_entry=session_keys.find(key); secret_entry!=session_keys.end()) secret=secret_entry->second;
                std::wstring detail;
                if (!start_capture_session(target,effects,secret,detail)) {
                    if (result->automatic) result->tracker.complete(target,false);
                    if (result->ok) --result->ok; ++result->failed;
                    if (!result->error) { result->error=ERROR_GEN_FAILURE; result->target=target.title+L" · "+detail; }
                }
                continue;
            }
            stop_capture_session(key);
            DWORD error=0;
            if (!layers.set(target,effects,error)) { if (result->automatic) result->tracker.complete(target,false); if (result->ok) --result->ok; ++result->failed; if (!result->error) { result->error=error; result->target=target.title; } }
        }
        if (result->enumeration) {
            if (!auto_initialized) {
                if (!profile.preferences.protect_on_start) auto_tracker.seed(result->windows);
                auto_initialized=true;
            }
            if (result->automatic) {
                auto_tracker=std::move(result->tracker);
            }
            if (result->publish_windows) {
                result->windows.erase(std::remove_if(result->windows.begin(),result->windows.end(),[](const av::Window& window) { return window.title.empty(); }),result->windows.end());
            }
            const bool publish=result->publish_windows && (!was_quiet || snapshot_changed(result->windows) || !result->applied.empty());
            if (publish) {
                av::WindowKey top_key{},focus_key{};
                const int top=ListView_GetTopIndex(list),focus=ListView_GetNextItem(list,-1,LVNI_FOCUSED);
                if (top>=0 && static_cast<std::size_t>(top)<rows.size()) top_key=av::window_key(windows[rows[top]]);
                if (focus>=0 && static_cast<std::size_t>(focus)<rows.size()) focus_key=av::window_key(windows[rows[focus]]);
                const auto previous=selected(); std::set<av::WindowKey> selected_keys;
                for (const auto& window : previous) selected_keys.insert(av::window_key(window));
                windows=std::move(result->windows); rows.clear();
                render();
                for (std::size_t row=0;row<rows.size();++row) if (selected_keys.count(av::window_key(windows[rows[row]]))) ListView_SetItemState(list,static_cast<int>(row),LVIS_SELECTED,LVIS_SELECTED);
                for (std::size_t row=0;row<rows.size();++row) if (focus_key==av::window_key(windows[rows[row]])) ListView_SetItemState(list,static_cast<int>(row),LVIS_FOCUSED,LVIS_FOCUSED);
                scroll_to(top_key);
            } else {
                std::map<av::WindowKey,const av::Window*> states;
                std::set<av::WindowKey> changed;
                for (const auto& item : result->applied) changed.insert(av::window_key(item.first));
                for (const auto& window : result->windows) states[av::window_key(window)]=&window;
                for (auto& window : windows) {
                    const auto found=states.find(av::window_key(window));
                    if (found==states.end()) continue;
                    const auto& next=*found->second;
                    if (window.mode!=next.mode || window.affinity_known!=next.affinity_known) {
                        changed.insert(av::window_key(window)); window.mode=next.mode; window.affinity_known=next.affinity_known;
                    }
                    if (result->publish_windows) {
                        window.x=next.x; window.y=next.y; window.width=next.width; window.height=next.height; window.show=next.show;
                    }
                }
                refresh_changed_states(changed);
            }
            if (result->automatic && result->ok) {
                const auto notification=std::wstring(tr(Text::auto_protected))+L": "+std::to_wstring(result->ok);
                message(notification);
                if (profile.preferences.notify_auto_hide) tray.notify(tr(Text::auto_protection),notification);
            } else if (!result->automatic && !was_quiet) message(std::wstring(tr(Text::ready)) + L" · " + std::to_wstring(windows.size()) + L" · " + tr(Text::rules) + L": " + std::to_wstring(profile.rules.size()));
        } else {
            message(std::wstring(tr(Text::result)) + L": " + std::to_wstring(result->ok) + L" / " + std::to_wstring(result->failed)
                + (result->error ? L" · " + result->target + L" · " + av::error_text(result->error) : L""));
            // Read back independently without overwriting operation feedback.
            for (auto& w : windows) {
                DWORD mode = 0;
                w.affinity_known = av::same_window(w) && GetWindowDisplayAffinity(reinterpret_cast<HWND>(w.handle), &mode) && av::valid_mode(mode);
                if (w.affinity_known) w.mode = static_cast<av::Mode>(mode);
            }
            render();
        }
        if (pending_pick) {
            const HWND target = pending_pick;
            pending_pick = nullptr;
            if (select_window(target)) announce_picked(target);
            else message(av::text_key(L"pick.not_found", language));
        }
        if (result->enumeration && result->error) fail(result->error);
        if (result->mask_selected) {
            std::vector<av::Window> targets;
            for (const auto& item : result->applied) {
                const auto& w = item.first;
                if (mask_on_protect.count({w.pid,w.process_created}) || taskbar_masks.includes(w))
                    targets.push_back(w);
            }
            mask_taskbar_icons(targets);
        }
        if (!was_quiet || !result->applied.empty()) selection_changed();
        if (!deferred_commands.empty()) {
            const int next=deferred_commands.front(); deferred_commands.erase(deferred_commands.begin());
            command(next);
        }
    }
    void protect(av::Mode mode, bool all = false, av::Effects effects = {}, bool restoring = false) {
        auto targets = selected();
        if (all) {
            targets.clear();
            for (const auto index : rows) {
                const auto& selected_window = windows[index];
                if (process_view) {
                    for (const auto& w : windows) if (w.pid == selected_window.pid && w.process_created == selected_window.process_created) targets.push_back(w);
                } else targets.push_back(selected_window);
            }
        }
        if (targets.empty()) { message(tr(Text::no_selection)); return; }
        if (restoring) clear_taskbar_icons(targets);
        if (all) stop_all_sessions(); else stop_capture_sessions(targets);
        start([this, targets, mode, effects, all, restoring](Result& r) {
            r.mask_selected = !all && !restoring && mode != av::Mode::none;
            for (const auto& w : targets) {
                if (cancel) break;
                DWORD error = 0;
                if (av::apply_affinity(w, av::effective_mode(mode,effects), error)) { ++r.ok; r.applied.emplace_back(w,effects); }
                else { ++r.failed; if (!r.error) { r.error = error; r.target = w.title; } }
            }
        });
    }
    std::wstring choose_file(bool opening, bool csv = false) {
        wchar_t path[32768]{};
        OPENFILENAMEW dialog{sizeof(dialog)};
        dialog.hwndOwner = hwnd; dialog.lpstrFile = path; dialog.nMaxFile = 32768;
        dialog.lpstrFilter = csv ? tr(Text::csv_filter) : tr(Text::profile_filter);
        dialog.lpstrDefExt = csv ? L"csv" : L"ini";
        dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | (opening ? OFN_FILEMUSTEXIST : OFN_OVERWRITEPROMPT);
        const bool ok = opening ? GetOpenFileNameW(&dialog) : GetSaveFileNameW(&dialog);
        if (!ok) { const DWORD error = CommDlgExtendedError(); if (error) fail(error); }
        return ok ? path : L"";
    }
    bool persist() {
        DWORD error = 0;
        if (config_path.empty() || !av::save_profile_v4(config_path, modern_profile(profile), error)) { fail(error ? error : ERROR_PATH_NOT_FOUND); return false; }
        return true;
    }
    void apply_saved(bool layout_only) {
        const auto rules = profile.rules; const auto snapshot = windows;
        start([this, rules, snapshot, layout_only](Result& r) {
            for (const auto& rule : rules) {
                if (cancel) break;
                std::vector<av::Window> found;
                for (const auto& w : snapshot) if (av::matches(rule, w)) found.push_back(w);
                DWORD error = found.empty() ? ERROR_NOT_FOUND : found.size() > 1 ? ERROR_DUP_NAME : ERROR_SUCCESS;
                if (!error) {
                    if (layout_only) av::restore_geometry(found.front(), rule, error);
                    else if (needs_capture_session(rule.effects)) {
                        if (av::same_window(found.front())) r.applied.emplace_back(found.front(),rule.effects);
                        else error = ERROR_INVALID_WINDOW_HANDLE;
                    } else if (av::apply_affinity(found.front(), av::effective_mode(rule.mode,rule.effects), error)) r.applied.emplace_back(found.front(),rule.effects);
                }
                if (error) { ++r.failed; if (!r.error) { r.error = error; r.target = rule.title; } }
                else ++r.ok;
            }
        });
    }
    void command(int id) {
        if (id == exit_app) { force_exit=true; SendMessageW(hwnd, WM_CLOSE, 0, 0); return; }
        if (id == show_window) { restore_main(); return; }
        if (id==screen_shield_check && capture_shield.active()) {
            capture_shield.stop(); sync_capture_check(); shield_status.clear();
            update_runtime();
            message(av::text_key(L"shield.stopped",language)); return;
        }
        if (working) {
            if (quiet_work) { cancel=true; deferred_commands.push_back(id); }
            else if (id==refresh) { cancel=true; message(tr(Text::cancelling)); }
            return;
        }
        switch (id) {
        case screen_shield_check: {
            sync_capture_check();
            preferences_open=true;
            const UINT direction=rtl?MB_RTLREADING|MB_RIGHT:0;
            const bool consent=MessageBoxW(hwnd,av::text_key(L"shield.confirm",language),av::text_key(L"shield.label",language),
                MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON2|direction)==IDYES;
            preferences_open=false;
            if (consent) {
                DWORD error=0;
                if (!capture_shield.start_auto(error)) fail(error);
                else { shield_status.clear(); update_runtime(); poll_capture_shield(); }
            }
            sync_capture_check(); break;
        }
        case auto_new_windows: {
            auto candidate=profile;
            candidate.preferences.auto_hide=SendDlgItemMessageW(hwnd,auto_new_windows,BM_GETCHECK,0,0)==BST_CHECKED;
            const DWORD error=commit_profile(candidate,false);
            if (error) { sync_auto_check(); fail(error); }
            break;
        }
        case refresh: refresh_list(); break;
        case exclude: protect(preferred_mode()); break;
        case blank: protect(av::Mode::blank); break;
        case restore: protect(av::Mode::none, false, {}, true); break;
        case exclude_all: protect(preferred_mode(),true); break;
        case restore_all: protect(av::Mode::none, true, {}, true); break;
        case effects: {
            const auto targets=selected(); if (targets.empty()) { message(tr(Text::no_selection)); break; }
            auto effect=profile.effects; auto mode=av::has_effects(effect) ? profile.effect_mode : targets.front().mode;
            std::wstring secret;
            if (const auto found=session_keys.find(av::window_key(targets.front())); found!=session_keys.end()) secret=found->second;
            if (const auto* active=layers.get(targets.front())) { effect=*active; mode=targets.front().mode; }
            else if (const auto capture_entry=capture_sessions.find(av::window_key(targets.front())); capture_entry!=capture_sessions.end()) effect=capture_entry->second.effects;
            else if (const auto proxy_entry=proxy_sessions.find(av::window_key(targets.front())); proxy_entry!=proxy_sessions.end()) effect=proxy_entry->second.effects;
            preferences_open=true;
            const bool accepted=av::show_effects_dialog(hwnd,profile,targets.front(),targets.size(),mode,effect,&secret);
            preferences_open=false;
            if (accepted) {
                profile.effects=effect; profile.effect_mode=mode; const bool saved=persist();
                if (needs_capture_session(effect)) {
                    unsigned ok=0, failed=0; std::wstring detail;
                    for (const auto& target : targets) {
                        std::wstring current;
                        if (!start_capture_session(target,effect,secret,current)) {
                            ++failed; if (detail.empty()) detail=current;
                        } else ++ok;
                    }
                    if (failed) message(std::wstring(tr(Text::capture_session_failed))+L" "+detail+L" ("+std::to_wstring(ok)+L"/"+std::to_wstring(failed)+L")");
                    else if (!saved) message(tr(Text::error));
                    else message(tr(Text::busy));
                } else if (saved) protect(mode,false,effect);
            }
            break;
        }
        case clear_filter: SetWindowTextW(edit,L""); SetFocus(edit); break;
        case watermark_files:
            preferences_open=true;
            av::show_watermark_files(hwnd,language,static_cast<int>(profile.theme),profile.accent);
            preferences_open=false;
            if (IsWindow(hwnd)) update_runtime();
            break;
        case rules_dialog: {
            const auto input = modern_profile(profile);
            auto result = input;
            preferences_open = true;
            const bool accepted = av::show_rules_dialog(hwnd,
                av::rules_dialog_strings(language), input, result);
            preferences_open = false;
            if (accepted) {
                const DWORD error = commit_profile(legacy_profile(result));
                if (error) fail(error);
                else { message(tr(Text::saved)); refresh_list(); }
            }
            break;
        }
        case taskbar_icon_check: toggle_taskbar_icons(); break;
        case mode_transparent: case mode_black: {
            if (syncing_mode) break;
            profile.preferences.auto_mode = id == mode_black ? av::Mode::blank : av::Mode::exclude;
            persist();
            sync_mode_checks();
            auto_guard.set_mode(preferred_mode());
            break;
        }
        case settings: show_settings(); break;
        case preferences: open_preferences(); break;
        case select_all: ListView_SetItemState(list, -1, LVIS_SELECTED, LVIS_SELECTED); break;
        case clear_selection: ListView_SetItemState(list, -1, 0, LVIS_SELECTED); break;
        case view_windows: case view_processes: {
            wchar_t value[1024]{}; GetWindowTextW(edit,value,1024); filters[process_view ? 1 : 0]=value;
            process_view=id==view_processes; ListView_DeleteAllItems(list); rows.clear(); SetWindowTextW(edit,filters[process_view ? 1 : 0].c_str()); appearance(); break;
        }
        case remember: {
            const auto targets = selected(); if (targets.empty()) { message(tr(Text::no_selection)); break; }
            for (const auto& w : targets) {
                if (w.path.empty() || w.width < 1 || w.height < 1) { fail(ERROR_ACCESS_DENIED); return; }
                auto rule = av::remember(w, w.mode == av::Mode::none ? preferred_mode() : w.mode);
                if (const auto* effect=layers.get(w)) { rule.effects=*effect; rule.mode=w.mode; }
                auto existing = std::find_if(profile.rules.begin(), profile.rules.end(), [&](const av::Rule& item) { return item.path == rule.path && item.class_name == rule.class_name && item.title == rule.title; });
                if (existing == profile.rules.end()) profile.rules.push_back(rule); else *existing = rule;
            }
            if (persist()) message(tr(Text::remembered)); selection_changed(); break;
        }
        case save: case load: case export_list: {
            const auto file = choose_file(id == load, id == export_list); if (file.empty()) break;
            DWORD error = 0; bool ok = false;
            if (id == load) { av::ProfileV4 candidate; const auto loaded=av::load_profile_v4(file,candidate); ok=loaded.ok(); error=loaded.error; if (ok) { error=commit_profile(legacy_profile(candidate)); ok=error==ERROR_SUCCESS; } }
            else if (id == save) ok = av::save_profile_v4(file, modern_profile(profile), error);
            else { std::vector<av::Window> visible; for (const auto index : rows) visible.push_back(windows[index]); ok = av::export_windows(file, visible, error); }
            if (!ok) fail(error); else message(tr(id == load ? Text::loaded : Text::saved)); break;
        }
        case geometry: apply_saved(true); break;
        case apply_rules: apply_saved(false); break;
        case theme_system: case theme_light: case theme_dark:
            profile.theme = static_cast<av::Theme>(id - theme_system); appearance(); update_runtime(); persist(); break;
        case lang_auto: case lang_zh: case lang_en: case lang_es: case lang_fr: case lang_ru:
        case lang_ar: case lang_tr: case lang_ja: case lang_ko: {
            static const wchar_t* codes[] = {L"auto", L"zh", L"en", L"es", L"fr", L"ru", L"ar", L"tr", L"ja", L"ko"};
            profile.language = codes[id - lang_auto]; appearance(); update_runtime(); persist(); break;
        }
        case accent: {
            static COLORREF custom[16]{}; CHOOSECOLORW color{sizeof(color)};
            color.hwndOwner = hwnd; color.rgbResult = profile.accent; color.lpCustColors = custom; color.Flags = CC_FULLOPEN | CC_RGBINIT;
            if (ChooseColorW(&color)) { profile.accent = color.rgbResult; appearance(); persist(); } break;
        }
        case self_exclude: case self_restore: {
            profile.preferences.self_protect=id==self_exclude; update_runtime(); persist();
            refresh_list(); break;
        }
        case about:
            preferences_open = true; show_about_dialog(0); preferences_open = false;
            if (IsWindow(hwnd)) { privacy.sync(); update_runtime(); }
            break;
        case help:
            preferences_open = true; show_about_dialog(3); preferences_open = false;
            if (IsWindow(hwnd)) { privacy.sync(); update_runtime(); }
            break;
        }
    }
    void update_fonts() {
        const HFONT old_font = font;
        NONCLIENTMETRICSW metrics{sizeof(metrics)};
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS,sizeof(metrics),&metrics,0)) {
            metrics.lfMessageFont.lfHeight = -px(12); metrics.lfMessageFont.lfQuality = CLEARTYPE_QUALITY;
            font = CreateFontIndirectW(&metrics.lfMessageFont);
        } else font = CreateFontW(-px(12),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Segoe UI");
        for (const auto control : {edit,list,status,tab,GetDlgItem(hwnd,action_group),GetDlgItem(hwnd,profile_group),GetDlgItem(hwnd,batch_group),GetDlgItem(hwnd,selection_summary),GetDlgItem(hwnd,mode_group),GetDlgItem(hwnd,mode_transparent),GetDlgItem(hwnd,mode_black)}) if (control) SendMessageW(control,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);
        for (const auto button : buttons) SendMessageW(button,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);
        for (const int id : {auto_new_windows,screen_shield_check,taskbar_icon_check})
            SendDlgItemMessageW(hwnd,id,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);
        if (old_font) DeleteObject(old_font);
        measure_layout();
        const auto old_images=images; images=ImageList_Create(px(20),px(30),ILC_COLOR24|ILC_MASK,16,16); icon_cache.clear();
        ListView_SetImageList(list,images,LVSIL_SMALL); if (old_images) ImageList_Destroy(old_images);
        av::Window generic; icon_for(generic);
    }
    void create() {
        HDC dc = GetDC(hwnd); dpi = static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSX)); ReleaseDC(hwnd, dc);
        using GetWindowDpi = UINT(WINAPI*)(HWND);
        if (const auto get_dpi = reinterpret_cast<GetWindowDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"),"GetDpiForWindow"))) dpi = get_dpi(hwnd);
        tab = CreateWindowExW(0,WC_TABCONTROLW,L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP,0,0,0,0,hwnd,reinterpret_cast<HMENU>(tabs),instance,nullptr);
        SetWindowSubclass(tab,tab_procedure,1,reinterpret_cast<DWORD_PTR>(this));
        for (int i=0;i<2;++i) { TCITEMW item{}; item.mask=TCIF_TEXT; item.pszText=const_cast<wchar_t*>(L""); TabCtrl_InsertItem(tab,i,&item); }
        edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0,0,0,0,hwnd,reinterpret_cast<HMENU>(filter),instance,nullptr);
        SendMessageW(edit, EM_SETLIMITTEXT, 1023, 0);
        list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS, 0,0,0,0,hwnd,nullptr,instance,nullptr);
        SetWindowSubclass(ListView_GetHeader(list), header_procedure, 1, reinterpret_cast<DWORD_PTR>(this));
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        const int widths[] = {290,80,90,110,480};
        for (int i = 0; i < 5; ++i) { LVCOLUMNW col{}; col.mask = LVCF_WIDTH; col.cx = px(widths[i]); ListView_InsertColumn(list, i, &col); }
        status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 0,0,0,0,hwnd,nullptr,instance,nullptr);
        for (const int id : {profile_group,batch_group}) CreateWindowExW(0,L"STATIC",L"",WS_CHILD|WS_VISIBLE|SS_OWNERDRAW,0,0,0,0,hwnd,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),instance,nullptr);
        CreateWindowExW(0,L"STATIC",L"",WS_CHILD|WS_VISIBLE|SS_LEFTNOWORDWRAP,0,0,0,0,hwnd,reinterpret_cast<HMENU>(selection_summary),instance,nullptr);
        const int ids[] = {exclude,taskbar_icon_check,effects,restore,exclude_all,restore_all,select_all,clear_selection,refresh,
            screen_shield_check,auto_new_windows,remember,apply_rules,geometry,save,load,export_list,settings,about,clear_filter};
        for (const int id : ids) {
            const bool check=id==screen_shield_check || id==auto_new_windows || id==taskbar_icon_check;
            const DWORD access=WS_TABSTOP;
            const HWND control=CreateWindowExW(0,L"BUTTON",L"",WS_CHILD|WS_VISIBLE|access|(check?BS_AUTOCHECKBOX:BS_PUSHBUTTON),
                0,0,0,0,hwnd,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),instance,nullptr);
            if (!check) buttons.push_back(control);
        }
        WNDCLASSEXW aim{sizeof(aim)};
        aim.lpfnWndProc=aim_control_procedure; aim.hInstance=instance;
        aim.hCursor=LoadCursorW(nullptr,IDC_HAND);
        aim.lpszClassName=L"Henglie.AkashaVeil.AimControl";
        RegisterClassExW(&aim);
        aim_control=CreateWindowExW(0,aim.lpszClassName,L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP,
            0,0,0,0,hwnd,reinterpret_cast<HMENU>(static_cast<INT_PTR>(pick_window)),instance,this);
        CreateWindowExW(0,L"STATIC",L"",WS_CHILD|WS_VISIBLE|SS_OWNERDRAW,
            0,0,0,0,hwnd,reinterpret_cast<HMENU>(static_cast<INT_PTR>(mode_group)),instance,nullptr);
        CreateWindowExW(0,L"BUTTON",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_AUTORADIOBUTTON|WS_GROUP,
            0,0,0,0,hwnd,reinterpret_cast<HMENU>(static_cast<INT_PTR>(mode_transparent)),instance,nullptr);
        CreateWindowExW(0,L"BUTTON",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_AUTORADIOBUTTON,
            0,0,0,0,hwnd,reinterpret_cast<HMENU>(static_cast<INT_PTR>(mode_black)),instance,nullptr);
        tips=CreateWindowExW(WS_EX_TOPMOST,TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_ALWAYSTIP|TTS_NOPREFIX,CW_USEDEFAULT,CW_USEDEFAULT,CW_USEDEFAULT,CW_USEDEFAULT,hwnd,nullptr,instance,nullptr);
        SendMessageW(tips,TTM_SETMAXTIPWIDTH,0,px(360));
        const int tip_controls[] = {exclude,effects,restore,exclude_all,restore_all,clear_filter,auto_new_windows,taskbar_icon_check};
        for (const int id : tip_controls) {
            TOOLINFOW tool{sizeof(tool)}; tool.uFlags=TTF_IDISHWND|TTF_SUBCLASS; tool.hwnd=hwnd; tool.uId=reinterpret_cast<UINT_PTR>(GetDlgItem(hwnd,id)); tool.lpszText=const_cast<wchar_t*>(L"");
            SendMessageW(tips,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&tool));
        }
        if (aim_control) {
            TOOLINFOW tool{sizeof(tool)}; tool.uFlags=TTF_IDISHWND|TTF_SUBCLASS; tool.hwnd=hwnd; tool.uId=reinterpret_cast<UINT_PTR>(aim_control); tool.lpszText=const_cast<wchar_t*>(L"");
            SendMessageW(tips,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&tool));
        }
        update_fonts();
        tray.initialize(hwnd,tray_event); taskbar_created=RegisterWindowMessageW(L"TaskbarCreated");
        layers.notify_errors(hwnd,layer_problem);
        appearance(); update_runtime(); refresh_list();
    }
    void paint_aim(HDC dc) {
        RECT area{};
        GetClientRect(aim_control, &area);
        const HBRUSH back = CreateSolidBrush(bg);
        FillRect(dc, &area, back);
        DeleteObject(back);
        const bool active = picking || aim_hover;
        const COLORREF ink = active ? profile.accent : fg;
        const int size = std::min<int>(area.right, area.bottom);
        const int cx = area.right / 2;
        const int cy = area.bottom / 2;
        const int radius = std::max<int>(px(7), size * 25 / 100);
        const int reach = radius + px(5);
        const HPEN pen = CreatePen(PS_SOLID, std::max<int>(1, px(active ? 2 : 1)), ink);
        const auto old_pen = SelectObject(dc, pen);
        const auto old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Ellipse(dc, cx - radius, cy - radius, cx + radius, cy + radius);
        for (const auto [dx, dy] : {std::pair{0, -1}, std::pair{0, 1}, std::pair{-1, 0}, std::pair{1, 0}}) {
            MoveToEx(dc, cx + dx * radius, cy + dy * radius, nullptr);
            LineTo(dc, cx + dx * reach, cy + dy * reach);
        }
        const int cross = std::max<int>(px(3), radius - px(6));
        MoveToEx(dc, cx - cross, cy, nullptr); LineTo(dc, cx + cross, cy);
        MoveToEx(dc, cx, cy - cross, nullptr); LineTo(dc, cx, cy + cross);
        const HBRUSH dot = CreateSolidBrush(ink);
        const auto old_dot = SelectObject(dc, dot);
        Ellipse(dc, cx - px(2), cy - px(2), cx + px(3), cy + px(3));
        SelectObject(dc, old_dot);
        DeleteObject(dot);
        SelectObject(dc, old_brush);
        SelectObject(dc, old_pen);
        DeleteObject(pen);
    }
    void paint_header(HWND header) {
        PAINTSTRUCT p{}; const HDC dc = BeginPaint(header,&p); RECT client{}; GetClientRect(header,&client);
        FillRect(dc,&client,surface); SetBkMode(dc,TRANSPARENT); SetTextColor(dc,fg);
        const auto old = SelectObject(dc,font);
        const Text labels[] = {process_view ? Text::process_name : Text::window_title,Text::process,Text::architecture,Text::capture,Text::path};
        const auto direction = rtl ? av::ui::TextDirection::rtl : av::ui::TextDirection::ltr;
        for (int i = 0; i < 5; ++i) {
            RECT rect{}; Header_GetItemRect(header,i,&rect); rect.left += px(6); rect.right -= px(6);
            const auto kind = static_cast<av::ui::ColumnKind>(i);
            const UINT flags = av::ui::field_text_flags(kind, direction,
                DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS|DT_NOPREFIX);
            DrawTextW(dc,tr(labels[i]),-1,&rect,flags);
            if (i==sort_column) {
                if (rtl) { rect.right=rect.left+px(10); DrawTextW(dc,descending ? L"▾" : L"▴",1,&rect,DT_SINGLELINE|DT_VCENTER|DT_LEFT); }
                else { rect.left=rect.right-px(10); DrawTextW(dc,descending ? L"▾" : L"▴",1,&rect,DT_SINGLELINE|DT_VCENTER|DT_RIGHT); }
            }
        }
        SelectObject(dc,old); EndPaint(header,&p);
    }
    void paint() {
        PAINTSTRUCT p{}; const HDC dc = BeginPaint(hwnd, &p); RECT r{}; GetClientRect(hwnd, &r); FillRect(dc, &r, background);
        const HPEN pen = CreatePen(PS_SOLID,1,dark ? RGB(65,65,65) : GetSysColor(COLOR_3DSHADOW));
        const auto old = SelectObject(dc,pen), old_brush = SelectObject(dc,GetStockObject(HOLLOW_BRUSH));
        MoveToEx(dc,px(8),r.bottom-px(25),nullptr); LineTo(dc,r.right-px(8),r.bottom-px(25));
        for (const auto& group : {profile_rect,mode_rect}) Rectangle(dc,group.left,group.top+px(8),group.right,group.bottom);
        SelectObject(dc,old_brush); SelectObject(dc,old); DeleteObject(pen); EndPaint(hwnd, &p);
    }
    void paint_tabs(HWND control, HDC supplied) {
        PAINTSTRUCT paint{}; HDC dc = supplied ? supplied : BeginPaint(control,&paint);
        RECT client{}; GetClientRect(control,&client); FillRect(dc,&client,background);
        const HPEN border=CreatePen(PS_SOLID,1,dark ? RGB(95,95,95) : GetSysColor(COLOR_3DSHADOW));
        const auto old_pen=SelectObject(dc,border), old_font=SelectObject(dc,font), old_brush=SelectObject(dc,GetStockObject(HOLLOW_BRUSH));
        const int selected_index=TabCtrl_GetCurSel(control);
        SetTextColor(dc,fg); SetBkMode(dc,TRANSPARENT);
        for (int i=0;i<2;++i) {
            RECT item{}; TabCtrl_GetItemRect(control,i,&item);
            FillRect(dc,&item,i == selected_index ? surface : background);
            Rectangle(dc,item.left,item.top,item.right,item.bottom);
            DrawTextW(dc,tr(i ? Text::processes : Text::windows),-1,&item,
                DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX|(rtl?DT_RTLREADING:0));
        }
        SelectObject(dc,old_brush); SelectObject(dc,old_font); SelectObject(dc,old_pen); DeleteObject(border);
        if (!supplied) EndPaint(control,&paint);
    }
};
LRESULT CALLBACK aim_control_procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (!app) return DefWindowProcW(hwnd, message, wp, lp);
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        app->paint_aim(dc);
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!app->aim_hover) {
            app->aim_hover = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
        }
        if (app->picking) app->update_pick();
        return 0;
    case WM_MOUSELEAVE:
        if (app->aim_hover) {
            app->aim_hover = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN:
        SetFocus(hwnd);
        app->begin_pick();
        if (app->picking) {
            app->aim_pressed = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            SetCapture(hwnd);
        }
        return 0;
    case WM_LBUTTONUP:
        if (app->picking) {
            app->update_pick();
            app->finish_pick();
            app->aim_pressed = false;
            if (GetCapture() == hwnd) ReleaseCapture();
        } else {
            app->aim_pressed = false;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_CAPTURECHANGED:
        if (app->picking && app->aim_pressed) app->cancel_pick();
        app->aim_pressed = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, app->picking ? IDC_CROSS : IDC_HAND));
        return TRUE;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
LRESULT CALLBACK pick_overlay_procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        RECT area{};
        GetClientRect(hwnd, &area);
        const HBRUSH brush = CreateSolidBrush(RGB(230, 96, 58));
        FillRect(dc, &area, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
LRESULT CALLBACK tab_procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    auto* app=reinterpret_cast<App*>(data);
    if (message == WM_PAINT || message == WM_PRINTCLIENT) { app->paint_tabs(hwnd,message == WM_PRINTCLIENT ? reinterpret_cast<HDC>(wp) : nullptr); return 0; }
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd,tab_procedure,id);
    return DefSubclassProc(hwnd,message,wp,lp);
}
LRESULT CALLBACK header_procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    auto* app = reinterpret_cast<App*>(data);
    if (message == WM_PAINT) { app->paint_header(hwnd); return 0; }
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd,header_procedure,id);
    return DefSubclassProc(hwnd,message,wp,lp);
}
LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) { app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams); app->hwnd = hwnd; SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(app)); }
    if (!app) return DefWindowProcW(hwnd,msg,wp,lp);
    if (app->taskbar_created && msg==app->taskbar_created) { app->tray.removed_by_shell(); app->update_runtime(); return 0; }
    switch (msg) {
    case WM_CREATE: app->create(); return 0;
    case window_discovered: app->auto_event(wp,lp); return 0;
    case WM_TIMER:
        if (wp==7) app->timer();
        else if (wp==8) app->poll_sessions();
        else if (wp==10) app->auto_notice();
        else if (wp==taskbar_timer) app->poll_taskbar_masks();
        return 0;
    case layer_problem: if (wp) app->fail(static_cast<DWORD>(wp)); app->render(); return 0;
    case tray_event:
        if (LOWORD(lp)==NIN_SELECT || LOWORD(lp)==NIN_KEYSELECT || LOWORD(lp)==WM_LBUTTONDBLCLK || LOWORD(lp)==NIN_BALLOONUSERCLICK) app->restore_main();
        else if (LOWORD(lp)==WM_CONTEXTMENU || LOWORD(lp)==WM_RBUTTONUP) app->tray_menu();
        return 0;
    case WM_SIZE:
        if (wp==SIZE_MINIMIZED) return 0;
        app->layout();
        return 0;
    case WM_ENTERSIZEMOVE:
        app->in_size_move=true;
        return 0;
    case WM_EXITSIZEMOVE:
        app->in_size_move=false;
        app->layout();
        return 0;
    case WM_GETMINMAXINFO:
        if (!app->list) break;
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = app->minimum_window_size(); return 0;
    case WM_MOUSEWHEEL: {
        POINT cursor{static_cast<short>(LOWORD(lp)),static_cast<short>(HIWORD(lp))};
        ScreenToClient(hwnd,&cursor);
        const bool over_side = cursor.x >= app->action_rect.left && cursor.x < app->action_rect.right;
        if (!over_side) break;
        const int delta = -GET_WHEEL_DELTA_WPARAM(wp) * app->px(36) / WHEEL_DELTA;
        if (app->scroll_side_buttons(delta)) return 0;
        break;
    }
    case WM_SETTINGCHANGE: case WM_THEMECHANGED:
        if (app->list) { app->update_fonts(); app->appearance(); } return 0;
    case WM_DPICHANGED: {
        if (!app->list) break;
        const UINT old_dpi = app->dpi; app->dpi = HIWORD(wp); app->update_fonts();
        for (int i = 0; i < 5; ++i) ListView_SetColumnWidth(app->list,i,MulDiv(ListView_GetColumnWidth(app->list,i),app->dpi,old_dpi));
        const auto* r = reinterpret_cast<RECT*>(lp);
        int width = r->right - r->left, height = r->bottom - r->top;
        if (app->initial_dpi_pending) {
            app->initial_dpi_pending = false;
            width = app->px(980); height = app->px(720);
        } else if (old_dpi == 96 && app->dpi != 96) {
            RECT current{}; GetWindowRect(hwnd, &current);
            width = MulDiv(static_cast<int>(current.right - current.left), static_cast<int>(app->dpi), 96);
            height = MulDiv(static_cast<int>(current.bottom - current.top), static_cast<int>(app->dpi), 96);
        }
        SetWindowPos(hwnd,nullptr,r->left,r->top,width,height,SWP_NOZORDER|SWP_NOACTIVATE); app->layout(); return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == filter && HIWORD(wp) == EN_CHANGE) app->render();
        else app->command(LOWORD(wp)); return 0;
    case WM_NOTIFY: {
        const auto* n = reinterpret_cast<NMHDR*>(lp);
        if (n->hwndFrom == app->tab && n->code == TCN_SELCHANGE) {
            app->command(TabCtrl_GetCurSel(app->tab) == 1 ? view_processes : view_windows); return 0;
        }
        if (n->hwndFrom == app->list && n->code == NM_CUSTOMDRAW) {
            auto* draw = reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
            if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (draw->nmcd.dwDrawStage==CDDS_ITEMPREPAINT) { app->draw_row(*draw); return CDRF_SKIPDEFAULT; }
            return CDRF_DODEFAULT;
        }
        if (n->hwndFrom==app->list && n->code==LVN_ITEMCHANGED) { app->selection_changed(); return 0; }
        if (n->hwndFrom==app->list && n->code==LVN_GETEMPTYMARKUP) {
            auto* markup=reinterpret_cast<NMLVEMPTYMARKUP*>(lp); markup->dwFlags=EMF_CENTERED; lstrcpynW(markup->szMarkup,app->tr(Text::empty_list),static_cast<int>(std::size(markup->szMarkup))); return TRUE;
        }
        if (n->hwndFrom == app->list && n->code == LVN_COLUMNCLICK) {
            const auto column = reinterpret_cast<NMLISTVIEW*>(lp)->iSubItem;
            app->descending = app->sort_column == column ? !app->descending : false; app->sort_column = column; app->render(); return 0;
        }
        break;
    }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT: case WM_CTLCOLORBTN:
        SetTextColor(reinterpret_cast<HDC>(wp), app->fg); SetBkColor(reinterpret_cast<HDC>(wp), msg == WM_CTLCOLOREDIT ? app->panel : app->bg);
        return reinterpret_cast<LRESULT>(msg == WM_CTLCOLOREDIT ? app->surface : app->background);
    case WM_MEASUREITEM: {
        auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
        if (measure->CtlType != ODT_MENU) break;
        if (!measure->itemData) { measure->itemWidth = app->px(100); measure->itemHeight = app->px(7); return TRUE; }
        const auto* label = reinterpret_cast<App::MenuLabel*>(measure->itemData);
        HDC dc = GetDC(hwnd); const auto old = SelectObject(dc,app->font); SIZE size{};
        GetTextExtentPoint32W(dc,label->text,lstrlenW(label->text),&size);
        SelectObject(dc,old); ReleaseDC(hwnd,dc);
        measure->itemWidth = size.cx + app->px(48); measure->itemHeight = std::max<int>(size.cy+app->px(8),app->px(24)); return TRUE;
    }
    case WM_DRAWITEM: {
        auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
        if (draw->CtlType == ODT_MENU) {
            const auto* label = reinterpret_cast<App::MenuLabel*>(draw->itemData);
            const HBRUSH fill = CreateSolidBrush(draw->itemState & ODS_SELECTED ? RGB(65,75,88) : app->panel);
            FillRect(draw->hDC,&draw->rcItem,fill); DeleteObject(fill);
            if (!label) return TRUE;
            SetBkMode(draw->hDC,TRANSPARENT); SetTextColor(draw->hDC,app->fg);
            const auto old = SelectObject(draw->hDC,app->font); RECT text = draw->rcItem;
            if (app->rtl) { text.left += app->px(20); text.right -= app->px(25); }
            else { text.left += app->px(25); text.right -= app->px(20); }
            DrawTextW(draw->hDC,label->text,-1,&text,
                av::ui::draw_text_flags(app->rtl?av::ui::TextDirection::rtl:av::ui::TextDirection::ltr,
                    DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX));
            SelectObject(draw->hDC,old);
            const int middle = (draw->rcItem.top+draw->rcItem.bottom)/2;
            if (label->checked) {
                const int mark = app->rtl ? draw->rcItem.right-app->px(16) : draw->rcItem.left+app->px(7);
                const HPEN pen = CreatePen(PS_SOLID,app->px(2),app->fg); const auto previous=SelectObject(draw->hDC,pen);
                MoveToEx(draw->hDC,mark,middle,nullptr); LineTo(draw->hDC,mark+app->px(3),middle+app->px(3));
                LineTo(draw->hDC,mark+app->px(9),middle-app->px(4)); SelectObject(draw->hDC,previous); DeleteObject(pen);
            }
            if (label->submenu) {
                const int x=app->rtl ? draw->rcItem.left+app->px(10) : draw->rcItem.right-app->px(10);
                const int dir=app->rtl ? 1 : -1;
                POINT points[]={{x+dir*app->px(3),middle-app->px(4)},{x-dir*app->px(1),middle},{x+dir*app->px(3),middle+app->px(4)}};
                const HBRUSH arrow=CreateSolidBrush(app->fg); const auto old_brush=SelectObject(draw->hDC,arrow), old_pen=SelectObject(draw->hDC,GetStockObject(NULL_PEN));
                Polygon(draw->hDC,points,3); SelectObject(draw->hDC,old_brush); SelectObject(draw->hDC,old_pen); DeleteObject(arrow);
            }
            return TRUE;
        }
        if (draw->CtlType == ODT_STATIC) {
            FillRect(draw->hDC,&draw->rcItem,app->background);
            auto edge=draw->rcItem;
            SetBkMode(draw->hDC,TRANSPARENT); SetTextColor(draw->hDC,app->fg); const auto old=SelectObject(draw->hDC,app->font);
            wchar_t caption[128]{}; GetWindowTextW(draw->hwndItem,caption,128);
            if (app->rtl) edge.right -= app->px(3); else edge.left += app->px(3);
            DrawTextW(draw->hDC,caption,-1,&edge,
                av::ui::draw_text_flags(app->rtl?av::ui::TextDirection::rtl:av::ui::TextDirection::ltr,
                    DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX));
            SelectObject(draw->hDC,old); return TRUE;
        }
        if (draw->CtlType != ODT_BUTTON) break;
        const HBRUSH fill = CreateSolidBrush(draw->itemState & ODS_SELECTED ? RGB(65,65,65) : RGB(48,48,48));
        FillRect(draw->hDC,&draw->rcItem,fill); DeleteObject(fill);
        const HBRUSH border = CreateSolidBrush(RGB(100,100,100)); FrameRect(draw->hDC,&draw->rcItem,border); DeleteObject(border);
        SetBkMode(draw->hDC, TRANSPARENT); SetTextColor(draw->hDC,draw->itemState & ODS_DISABLED ? RGB(135,135,135) : app->fg);
        auto r = draw->rcItem; if (draw->itemState & ODS_SELECTED) OffsetRect(&r, 1, 1);
        wchar_t text[256]{}; GetWindowTextW(draw->hwndItem, text, 256); const auto old = SelectObject(draw->hDC, app->font);
        DrawTextW(draw->hDC,text,-1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX|(app->rtl?DT_RTLREADING:0));
        SelectObject(draw->hDC, old); if ((draw->itemState & ODS_FOCUS) && !(draw->itemState & ODS_NOFOCUSRECT)) { InflateRect(&r,-3,-3); DrawFocusRect(draw->hDC,&r); } return TRUE;
    }
    case WM_PAINT: app->paint(); return 0;
    case WM_ERASEBKGND: return 1;
    case completed: app->finish(); app->protect_existing_if_requested(); return 0;
    case WM_APP + 50: app->privacy.sync(); return 0;
    case WM_CLOSE:
        if (!app->force_exit && app->profile.preferences.close_to_tray) {
            if (app->tray.active()) ShowWindow(hwnd,SW_HIDE); else app->fail(ERROR_NOT_READY);
            return 0;
        }
        KillTimer(hwnd,taskbar_timer); app->taskbar_masks.reset();
        KillTimer(hwnd,7); KillTimer(hwnd,8); KillTimer(hwnd,10); app->auto_guard.stop(); app->capture_shield.stop(); app->stop_all_sessions();
        if (app->pick_overlay) { DestroyWindow(app->pick_overlay); app->pick_overlay=nullptr; }
        app->privacy.detach(); app->tray.remove(); app->layers.clear();
        app->cancel = true; if (app->worker.joinable()) app->worker.join(); app->pending.reset(); av::cleanup_session_payloads(); DestroyWindow(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}
}
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    std::vector<std::wstring> arguments;
    int argc = 0; wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) arguments.emplace_back(argv[i]);
        LocalFree(argv);
    }
    const av::CommandLineResult command = av::parse_command_line(arguments);
    if (!command) return av::report_command_line_error(command);
    if (command.command.action != av::CommandLineAction::gui) return av::run_command_line(command.command);
    Gdiplus::GdiplusStartupInput graphics_input; ULONG_PTR graphics_token=0;
    if (Gdiplus::GdiplusStartup(&graphics_token,&graphics_input,nullptr)!=Gdiplus::Ok) return 1;
    int result = 1;
    {
        App app; app.instance = instance;
        HDC screen = GetDC(nullptr); app.dpi = static_cast<UINT>(GetDeviceCaps(screen,LOGPIXELSX)); ReleaseDC(nullptr,screen);
        using GetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (const auto monitor_dpi = reinterpret_cast<GetDpiForMonitor>(GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor"))) {
            UINT x = 0, y = 0;
            POINT origin{0, 0};
            if (SUCCEEDED(monitor_dpi(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), 0, &x, &y)) && x) app.dpi = x;
        }
        app.config_path = command.command.profile_path.empty() ? av::default_profile_path() : command.command.profile_path;
        DWORD error = 0;
        const bool has_config = !app.config_path.empty() && GetFileAttributesW(app.config_path.c_str()) != INVALID_FILE_ATTRIBUTES;
        bool loaded = !has_config;
        if (has_config) {
            av::ProfileV4 modern;
            const auto load_result = av::load_profile_v4(app.config_path, modern);
            loaded = load_result.ok();
            error = load_result.error;
            if (loaded) app.profile = legacy_profile(modern);
        }
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES|ICC_TAB_CLASSES}; InitCommonControlsEx(&controls);
        WNDCLASSEXW cls{sizeof(cls)}; cls.lpfnWndProc = procedure; cls.hInstance = instance; cls.hCursor = LoadCursorW(nullptr,IDC_ARROW); cls.lpszClassName = L"Henglie.AkashaVeil.Main";
        cls.hIcon = av::load_app_icon(instance, GetSystemMetrics(SM_CXICON)); cls.hIconSm = av::load_app_icon(instance, GetSystemMetrics(SM_CXSMICON));
        if (RegisterClassExW(&cls)) {
            const HWND hwnd = CreateWindowExW(WS_EX_CONTROLPARENT,cls.lpszClassName,L"AkashaVeil",WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,CW_USEDEFAULT,CW_USEDEFAULT,app.px(980),app.px(720),nullptr,nullptr,instance,&app);
            if (hwnd) {
                app.privacy.attach(hwnd, WM_APP + 50, nullptr, nullptr);
                ShowWindow(hwnd,show); app.shown=true;
                UINT actual_dpi = app.dpi;
                using GetWindowDpi = UINT(WINAPI*)(HWND);
                if (const auto window_dpi = reinterpret_cast<GetWindowDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"))) {
                    const UINT value = window_dpi(hwnd);
                    if (value) actual_dpi = value;
                }
                if (actual_dpi != app.dpi) { app.dpi = actual_dpi; app.update_fonts(); app.appearance(); }
                SetWindowPos(hwnd,nullptr,0,0,MulDiv(980, static_cast<int>(actual_dpi), 96),
                    MulDiv(720, static_cast<int>(actual_dpi), 96), SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE);
                UpdateWindow(hwnd); if (!loaded) app.fail(error);
                MSG msg{};
                while (GetMessageW(&msg,nullptr,0,0) > 0) {
                    if (msg.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000)) {
                        if (msg.wParam == 'F') { SetFocus(app.edit); SendMessageW(app.edit,EM_SETSEL,0,-1); continue; }
                        if (GetFocus()!=app.edit && msg.wParam == 'H') { app.command(exclude); continue; }
                        if (GetFocus()!=app.edit && msg.wParam == 'U') { app.command(restore); continue; }
                        if (msg.wParam == 'A' && GetFocus() == app.list) { app.command(select_all); continue; }
                        if (msg.wParam == 'S') { app.command(save); continue; }
                        if (msg.wParam == 'O') { app.command(load); continue; }
                        if (msg.wParam == 'E') { app.command(export_list); continue; }
                        if (msg.wParam == 'R') { app.command(refresh); continue; }
                        if (msg.wParam == 'P' || msg.wParam == VK_OEM_COMMA) { app.command(preferences); continue; }
                        if (msg.wParam == 'W') { app.command(effects); continue; }
                    }
                    if (msg.message==WM_KEYDOWN && msg.wParam==VK_F1) { app.command(help); continue; }
                    if (msg.message==WM_KEYDOWN && msg.wParam==VK_F5) { app.command(refresh); continue; }
                    if (msg.message==WM_KEYDOWN && msg.wParam==VK_ESCAPE && app.picking) {
                        app.cancel_pick();
                        if (GetCapture()) ReleaseCapture();
                        continue;
                    }
                    if (msg.message==WM_KEYDOWN && msg.wParam==VK_ESCAPE && GetFocus()==app.edit) { app.command(clear_filter); continue; }
                    if (!IsDialogMessageW(hwnd,&msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
                }
                result = static_cast<int>(msg.wParam);
            }
        }
    }
    Gdiplus::GdiplusShutdown(graphics_token);
    return result;
}

