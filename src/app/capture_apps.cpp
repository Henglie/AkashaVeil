// SPDX-License-Identifier: Apache-2.0
#include "app/capture_apps.h"
#include "core/i18n.h"
#include "app/themed_controls.h"
#include "platform/windows/capture_shield.h"
#include "platform/windows/windows.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>

namespace av::ui {
namespace {
struct Dialog {
    HWND window=nullptr,list=nullptr,hint=nullptr,ok=nullptr,cancel=nullptr,automatic=nullptr;
    HFONT font=nullptr;
    HBRUSH background=nullptr;
    ControlTheme theme;
    int dpi=96;
    bool accepted=false,done=false;
    std::wstring language;
    std::vector<CaptureApp> apps;
    int px(int n) const { return MulDiv(n,dpi,96); }
    void fonts() {
        NONCLIENTMETRICSW metrics{sizeof(metrics)};
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS,sizeof(metrics),&metrics,0);
        metrics.lfMessageFont.lfHeight=-px(12);
        const auto next=CreateFontIndirectW(&metrics.lfMessageFont);
        for (const auto control : {hint,list,ok,cancel,automatic}) if (control) SendMessageW(control,WM_SETFONT,reinterpret_cast<WPARAM>(next),TRUE);
        if (font) DeleteObject(font);
        font=next;
    }
    void layout() {
        RECT r{}; GetClientRect(window,&r);
        MoveWindow(hint,px(16),px(12),r.right-px(32),px(64),TRUE);
        MoveWindow(automatic,px(16),px(80),r.right-px(32),px(24),TRUE);
        MoveWindow(list,px(16),px(112),r.right-px(32),r.bottom-px(172),TRUE);
        MoveWindow(ok,r.right-px(196),r.bottom-px(44),px(84),px(28),TRUE);
        MoveWindow(cancel,r.right-px(100),r.bottom-px(44),px(84),px(28),TRUE);
        ListView_SetColumnWidth(list,0,px(205));
        ListView_SetColumnWidth(list,1,px(70));
        ListView_SetColumnWidth(list,2,std::max<int>(px(80),r.right-px(317)));
    }
};
LRESULT CALLBACK procedure(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
    auto* d=reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
    if (msg==WM_NCCREATE) {
        d=static_cast<Dialog*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        d->window=hwnd; SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(d));
    }
    if (!d) return DefWindowProcW(hwnd,msg,wp,lp);
    switch (msg) {
    case WM_CREATE: {
        d->hint=CreateWindowExW(0,L"STATIC",text_key(L"shield.apps_hint",d->language),WS_CHILD|WS_VISIBLE,0,0,0,0,hwnd,nullptr,nullptr,nullptr);
        d->automatic=CreateWindowExW(0,L"BUTTON",text_key(L"shield.auto_apps",d->language),WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_AUTOCHECKBOX,
            0,0,0,0,hwnd,reinterpret_cast<HMENU>(103),nullptr,nullptr);
        SendMessageW(d->automatic,BM_SETCHECK,BST_CHECKED,0);
        d->list=CreateWindowExW(WS_EX_CLIENTEDGE,WC_LISTVIEWW,L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|LVS_REPORT|LVS_SHOWSELALWAYS,0,0,0,0,hwnd,reinterpret_cast<HMENU>(100),nullptr,nullptr);
        ListView_SetExtendedListViewStyle(d->list,LVS_EX_FULLROWSELECT|LVS_EX_CHECKBOXES|LVS_EX_DOUBLEBUFFER|LVS_EX_LABELTIP);
        int column=0;
        for (const auto key : {Text::process_name,Text::process,Text::path}) {
            LVCOLUMNW info{}; info.mask=LVCF_TEXT|LVCF_WIDTH; info.cx=d->px(120);
            info.pszText=const_cast<wchar_t*>(text(key,d->language)); ListView_InsertColumn(d->list,column++,&info);
        }
        for (std::size_t i=0;i<d->apps.size();++i) {
            auto& app=d->apps[i];
            LVITEMW info{}; info.mask=LVIF_TEXT; info.iItem=static_cast<int>(i); info.pszText=app.name.data();
            const int row=ListView_InsertItem(d->list,&info);
            auto pid=std::to_wstring(app.pid);
            ListView_SetItemText(d->list,row,1,pid.data()); ListView_SetItemText(d->list,row,2,app.path.data());
            ListView_SetCheckState(d->list,row,app.recognized);
        }
        d->ok=CreateWindowExW(0,L"BUTTON",text(Text::apply,d->language),WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_DEFPUSHBUTTON,0,0,0,0,hwnd,reinterpret_cast<HMENU>(IDOK),nullptr,nullptr);
        d->cancel=CreateWindowExW(0,L"BUTTON",text(Text::cancel,d->language),WS_CHILD|WS_VISIBLE|WS_TABSTOP,0,0,0,0,hwnd,reinterpret_cast<HMENU>(IDCANCEL),nullptr,nullptr);
        ListView_SetBkColor(d->list,d->theme.palette.panel_bg);
        ListView_SetTextBkColor(d->list,d->theme.palette.panel_bg);
        ListView_SetTextColor(d->list,d->theme.palette.text);
        SetWindowTheme(d->list,d->theme.palette.dark?L"DarkMode_Explorer":L"Explorer",nullptr);
        d->theme.apply(d->ok); d->theme.apply(d->cancel); d->theme.apply(d->automatic);
        d->fonts();
        d->layout(); SetFocus(d->list); return 0;
    }
    case WM_SIZE: d->layout(); return 0;
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize={d->px(500),d->px(300)}; return 0;
    case WM_DPICHANGED: {
        d->dpi=HIWORD(wp); d->fonts();
        const auto* area=reinterpret_cast<const RECT*>(lp);
        SetWindowPos(hwnd,nullptr,area->left,area->top,area->right-area->left,area->bottom-area->top,SWP_NOZORDER|SWP_NOACTIVATE);
        d->layout(); return 0;
    }
    case WM_ERASEBKGND: {
        RECT area{}; GetClientRect(hwnd,&area); FillRect(reinterpret_cast<HDC>(wp),&area,d->background); return 1;
    }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN:
        SetTextColor(reinterpret_cast<HDC>(wp),d->theme.palette.text);
        SetBkColor(reinterpret_cast<HDC>(wp),d->theme.palette.window_bg);
        return reinterpret_cast<LRESULT>(d->background);
    case WM_COMMAND:
        if (LOWORD(wp)==IDOK) {
            bool any=SendMessageW(d->automatic,BM_GETCHECK,0,0)==BST_CHECKED;
            for (int i=0;i<ListView_GetItemCount(d->list);++i) if (ListView_GetCheckState(d->list,i)) any=true;
            if (!any) { MessageBoxW(hwnd,text(Text::no_selection,d->language),text_key(L"shield.apps",d->language),MB_OK|MB_ICONINFORMATION); return 0; }
            d->accepted=true; d->done=true;
        }
        else if (LOWORD(wp)==IDCANCEL) d->done=true;
        return 0;
    case WM_CLOSE: d->done=true; return 0;
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}
}
bool choose_capture_apps(HWND owner,const std::wstring& language,int theme,COLORREF accent,std::vector<CaptureApp>& applications,bool& automatic) {
    Dialog d;
    d.language=language; d.apps=capture_applications();
    HDC dc=GetDC(owner); d.dpi=GetDeviceCaps(dc,LOGPIXELSX); ReleaseDC(owner,dc);
    using GetDpi=UINT(WINAPI*)(HWND);
    if (const auto get=reinterpret_cast<GetDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"),"GetDpiForWindow"))) d.dpi=get(owner);
    d.theme.palette=resolve_palette(theme,system_dark(),accent); d.theme.rtl=language==L"ar";
    d.background=CreateSolidBrush(d.theme.palette.window_bg);
    WNDCLASSEXW cls{sizeof(cls)};
    cls.hInstance=GetModuleHandleW(nullptr); cls.lpfnWndProc=procedure;
    cls.lpszClassName=L"Henglie.AkashaVeil.CaptureApps";
    cls.hCursor=LoadCursorW(nullptr,IDC_ARROW); cls.hbrBackground=reinterpret_cast<HBRUSH>(COLOR_WINDOW+1);
    RegisterClassExW(&cls);
    const bool rtl=language==L"ar";
    RECT bounds{}; GetWindowRect(owner,&bounds);
    const auto window=CreateWindowExW(WS_EX_CONTROLPARENT|(rtl?WS_EX_LAYOUTRTL|WS_EX_RTLREADING:0),cls.lpszClassName,
        text_key(L"shield.apps",language),WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME,
        bounds.left+d.px(24),bounds.top+d.px(24),d.px(660),d.px(450),owner,nullptr,cls.hInstance,&d);
    if (!window) { if (d.font) DeleteObject(d.font); if (d.background) DeleteObject(d.background); return false; }
    const BOOL dark=d.theme.palette.dark; DwmSetWindowAttribute(window,20,&dark,sizeof(dark));
    EnableWindow(owner,FALSE); ShowWindow(window,SW_SHOW);
    MSG message{};
    while (!d.done) {
        const int result=GetMessageW(&message,nullptr,0,0);
        if (result<=0) { if (!result) PostQuitMessage(static_cast<int>(message.wParam)); break; }
        if (!IsDialogMessageW(window,&message)) { TranslateMessage(&message); DispatchMessageW(&message); }
    }
    if (d.accepted) {
        automatic=SendMessageW(d.automatic,BM_GETCHECK,0,0)==BST_CHECKED;
        applications.clear();
        for (std::size_t i=0;i<d.apps.size();++i)
            if (ListView_GetCheckState(d.list,static_cast<int>(i))) applications.push_back(d.apps[i]);
    }
    EnableWindow(owner,TRUE); DestroyWindow(window); SetActiveWindow(owner);
    if (d.font) DeleteObject(d.font);
    if (d.background) DeleteObject(d.background);
    return d.accepted;
}
}
