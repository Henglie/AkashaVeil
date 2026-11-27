// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>
#include <memory>
#include <vector>

namespace Gdiplus { class Bitmap; }

namespace av::ui {
inline constexpr wchar_t screen_shield_class[] = L"Henglie.AkashaVeil.ScreenShield";

// Compose the two artwork plates onto one opaque frame of the requested size.
std::unique_ptr<Gdiplus::Bitmap> render_screen_shield(Gdiplus::Bitmap& atlas, int width, int height);

// A visible desktop curtain. These windows must stay in the captured composition.
class ScreenShield {
public:
    ScreenShield();
    ~ScreenShield();
    ScreenShield(const ScreenShield&) = delete;
    ScreenShield& operator=(const ScreenShield&) = delete;

    bool start(HINSTANCE instance, HWND owner, UINT dismiss, const wchar_t* title, DWORD& error);
    void stop();
    bool owns(HWND window) const;
    bool active() const { return !windows_.empty(); }

private:
    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wp, LPARAM lp);
    void paint(HWND window, HDC dc) const;
    struct Surface {
        HWND window;
        std::unique_ptr<Gdiplus::Bitmap> image;
    };
    std::vector<Surface> windows_;
    HWND owner_ = nullptr;
    UINT dismiss_ = 0;
};
}
