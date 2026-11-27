// SPDX-License-Identifier: Apache-2.0
#include "app/screen_shield.h"
#include <objidl.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace av::ui {
namespace {
constexpr int artwork_id = 551;
constexpr int plate_width = 800, plate_height = 900;
using namespace Gdiplus;

Rect layout_plate(int x, int w, int h) {
    const int sw=std::max(1,std::min(w,MulDiv(h,plate_width,plate_height)));
    const int sh=std::max(1,std::min(h,MulDiv(w,plate_height,plate_width)));
    return {x+(w-sw)/2,(h-sh)/2,sw,sh};
}

Status draw_plate(Bitmap& target, Bitmap& atlas, const Rect& area, int index) {
    Graphics g(&target);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    return g.DrawImage(&atlas,area,index*plate_width,0,plate_width,plate_height,UnitPixel);
}

int blend(int background, int foreground, unsigned alpha) {
    return static_cast<int>((background*(255-alpha)+foreground*alpha+127)/255);
}

}

std::unique_ptr<Gdiplus::Bitmap> render_screen_shield(Gdiplus::Bitmap& atlas, int width, int height) {
    if (width<2 || height<1 || atlas.GetWidth()!=2*plate_width || atlas.GetHeight()!=plate_height) return {};
    const int half=width/2;
    const auto left=layout_plate(0,half,height);
    Bitmap coverage(left.Width,left.Height,PixelFormat32bppARGB);
    if (coverage.GetLastStatus()!=Ok || draw_plate(coverage,atlas,{0,0,left.Width,left.Height},0)!=Ok) return {};

    auto frame=std::make_unique<Bitmap>(width,height,PixelFormat32bppARGB);
    if (frame->GetLastStatus()!=Ok) return {};
    BitmapData mask{}, output{};
    Rect mask_rect(0,0,left.Width,left.Height), output_rect(0,0,width,height);
    if (coverage.LockBits(&mask_rect,ImageLockModeRead,PixelFormat32bppARGB,&mask)!=Ok) return {};
    if (frame->LockBits(&output_rect,ImageLockModeWrite,PixelFormat32bppARGB,&output)!=Ok) {
        coverage.UnlockBits(&mask);
        return {};
    }
    const int step_x=(57<<16)/(2*std::max(1,width-1));
    const int step_y=(57<<16)/(2*std::max(1,height-1));
    std::uint32_t random=0x4abc8321u;
    for (int y=0; y<height; ++y) {
        auto* pixel=reinterpret_cast<BYTE*>(output.Scan0)+y*output.Stride;
        const auto* row=y>=left.Y && y<left.GetBottom()
            ? static_cast<const BYTE*>(mask.Scan0)+(y-left.Y)*mask.Stride : nullptr;
        int ramp=y*step_y+32768;
        for (int x=0; x<width; ++x, ramp+=step_x, pixel+=4) {
            int bg=65-(ramp>>16);
            random^=random<<13; random^=random>>17; random^=random<<5;
            if ((random&0xfff)==7) bg=blend(bg,255,33);
            else if ((random&0xfff)==3) bg=blend(bg,0,59);
            int shade=bg;
            if (row && x>=left.X && x<left.GetRight()) {
                const auto* opacity=row+4*(x-left.X);
                shade=blend(blend(bg,9,opacity[2]),255-bg,opacity[1]);
            }
            pixel[0]=pixel[1]=pixel[2]=static_cast<BYTE>(shade); pixel[3]=255;
        }
    }
    const auto written=frame->UnlockBits(&output);
    coverage.UnlockBits(&mask);
    if (written!=Ok || draw_plate(*frame,atlas,layout_plate(half,width-half,height),1)!=Ok) return {};
    return frame;
}

namespace {
BOOL CALLBACK monitor_rect(HMONITOR monitor, HDC, LPRECT, LPARAM context) {
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitor,&info)) return FALSE;
    reinterpret_cast<std::vector<RECT>*>(context)->push_back(info.rcMonitor);
    return TRUE;
}
}

ScreenShield::ScreenShield() = default;
ScreenShield::~ScreenShield() { stop(); }

bool ScreenShield::owns(HWND window) const {
    return std::any_of(windows_.begin(),windows_.end(),[window](const Surface& s) { return s.window==window; });
}

bool ScreenShield::start(HINSTANCE instance, HWND owner, UINT dismiss, const wchar_t* title, DWORD& error) {
    stop();
    error=ERROR_SUCCESS;
    auto fail = [&](DWORD value) {
        error=value ? value : ERROR_GEN_FAILURE;
        stop();
        return false;
    };

    const auto resource=FindResourceW(instance,MAKEINTRESOURCEW(artwork_id),RT_RCDATA);
    const auto data=resource ? LoadResource(instance,resource) : nullptr;
    const auto bytes=data ? static_cast<const BYTE*>(LockResource(data)) : nullptr;
    const auto size=resource ? SizeofResource(instance,resource) : 0;
    if (!bytes || !size) return fail(ERROR_RESOURCE_DATA_NOT_FOUND);
    const auto release=[](IStream* stream) { if (stream) stream->Release(); };
    const std::unique_ptr<IStream,decltype(release)> stream(SHCreateMemStream(bytes,size),release);
    if (!stream) return fail(ERROR_NOT_ENOUGH_MEMORY);
    const std::unique_ptr<Bitmap> atlas(Bitmap::FromStream(stream.get()));
    if (!atlas || atlas->GetLastStatus()!=Ok || atlas->GetWidth()!=2*plate_width || atlas->GetHeight()!=plate_height)
        return fail(ERROR_INVALID_DATA);

    WNDCLASSEXW cls{sizeof(cls)};
    cls.hInstance=instance; cls.lpfnWndProc=procedure;
    cls.lpszClassName=screen_shield_class; cls.hCursor=LoadCursorW(nullptr,IDC_ARROW);
    if (!RegisterClassExW(&cls) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) return fail(GetLastError());
    owner_=owner; dismiss_=dismiss;
    std::vector<RECT> monitors;
    if (!EnumDisplayMonitors(nullptr,nullptr,monitor_rect,reinterpret_cast<LPARAM>(&monitors)) || monitors.empty())
        return fail(ERROR_NOT_READY);
    windows_.reserve(monitors.size());
    // Bound cached raster memory across displays. Keep the screen's aspect
    // on higher resolutions; only the cached pixel density is reduced.
    constexpr double pixel_budget=32.0*1024*1024;
    const int max_edge=static_cast<int>(std::min(4096.0,std::sqrt(pixel_budget/static_cast<double>(monitors.size()))));
    for (const RECT& r : monitors) {
        const int w=r.right-r.left, h=r.bottom-r.top, longest=std::max(w,h);
        if (w<=0 || h<=0 || max_edge<=0) return fail(ERROR_INVALID_DATA);
        const auto window=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST,screen_shield_class,title,WS_POPUP,
            r.left,r.top,w,h,owner,nullptr,instance,this);
        if (!window) return fail(GetLastError());
        windows_.push_back({window,{}});
        const int render_w=longest<=max_edge?w:std::max(1,MulDiv(w,max_edge,longest));
        const int render_h=longest<=max_edge?h:std::max(1,MulDiv(h,max_edge,longest));
        windows_.back().image=render_screen_shield(*atlas,render_w,render_h);
        if (!windows_.back().image) return fail(ERROR_NOT_ENOUGH_MEMORY);
    }
    for (const auto& s : windows_) {
        const auto window=s.window;
        if (!SetWindowPos(window,HWND_TOPMOST,0,0,0,0,SWP_SHOWWINDOW|SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE))
            return fail(GetLastError());
        UpdateWindow(window);
    }
    const HMONITOR monitor=MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST);
    const auto focus=std::find_if(windows_.begin(),windows_.end(),[&](const Surface& s) {
        return MonitorFromWindow(s.window,MONITOR_DEFAULTTONEAREST)==monitor;
    });
    SetForegroundWindow(focus==windows_.end()?windows_.front().window:focus->window);
    return true;
}

void ScreenShield::stop() {
    for (const auto& s : windows_) DestroyWindow(s.window);
    windows_.clear();
    owner_=nullptr; dismiss_=0;
}

void ScreenShield::paint(HWND window, HDC dc) const {
    RECT area{}; GetClientRect(window,&area);
    if (IsRectEmpty(&area)) return;
    const auto item=std::find_if(windows_.begin(),windows_.end(),[window](const Surface& s) { return s.window==window; });
    if (item!=windows_.end() && item->image) {
        Graphics graphics(dc);
        graphics.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        if (graphics.DrawImage(item->image.get(),0,0,area.right,area.bottom)==Ok) return;
    }
    FillRect(dc,&area,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
}

LRESULT CALLBACK ScreenShield::procedure(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    auto* shield=reinterpret_cast<ScreenShield*>(GetWindowLongPtrW(window,GWLP_USERDATA));
    if (message==WM_NCCREATE) {
        shield=static_cast<ScreenShield*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(shield));
    }
    if (!shield) return DefWindowProcW(window,message,wp,lp);
    switch (message) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        shield->paint(window,BeginPaint(window,&ps));
        EndPaint(window,&ps);
        return 0;
    }
    case WM_PRINTCLIENT: shield->paint(window,reinterpret_cast<HDC>(wp)); return 0;
    case WM_KEYDOWN: if (wp!=VK_ESCAPE) break; [[fallthrough]];
    case WM_CLOSE: case WM_LBUTTONUP:
        PostMessageW(shield->owner_,shield->dismiss_,GetForegroundWindow()==window,0);
        return 0;
    }
    return DefWindowProcW(window,message,wp,lp);
}
}
