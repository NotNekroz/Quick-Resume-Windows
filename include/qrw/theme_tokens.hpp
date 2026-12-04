#pragma once
// theme_tokens.hpp — Tactile Industrial Dark Mode tokens (DESIGN.md)

#include <windows.h>
#include <d2d1.h>

namespace ui::theme {

// Surfaces
constexpr COLORREF kTitleStatusBar   = RGB(20, 21, 23);    // #141517
constexpr COLORREF kWindowBg         = RGB(24, 25, 27);    // #18191B
constexpr COLORREF kSidebarOverlay   = RGB(27, 29, 32);    // #1B1D20
constexpr COLORREF kPanelBg          = RGB(30, 32, 35);    // #1E2023
constexpr COLORREF kSlotBg           = RGB(35, 38, 42);    // #23262A
constexpr COLORREF kControlBg        = RGB(37, 40, 44);    // #25282C
constexpr COLORREF kControlHover     = RGB(45, 49, 54);    // #2D3136
constexpr COLORREF kCardSelectedBg   = RGB(35, 54, 72);    // #233648
constexpr COLORREF kCardHoverBg      = RGB(34, 37, 41);    // #222529

// Borders
constexpr COLORREF kBorderChrome     = RGB(42, 45, 50);    // #2A2D32
constexpr COLORREF kBorderPanel      = RGB(46, 50, 56);    // #2E3238
constexpr COLORREF kBorderSlot       = RGB(52, 56, 63);    // #34383F
constexpr COLORREF kBorderControl    = RGB(56, 60, 66);    // #383C42

// Accents & Text
constexpr COLORREF kSelectionFill        = RGB(41, 83, 122);   // #29537A
constexpr COLORREF kPrimaryBlue          = RGB(50, 136, 230);  // #3288E6
constexpr COLORREF kPrimaryBlueHover     = RGB(69, 151, 240);  // #4597F0
constexpr COLORREF kPrimaryBlueActive    = RGB(39, 118, 206);  // #2776CE
constexpr COLORREF kPrimaryBlueText      = RGB(11, 21, 32);    // #0B1520
constexpr COLORREF kSecondaryCoral       = RGB(224, 108, 117); // #E06C75
constexpr COLORREF kSecondaryHoverBg     = RGB(46, 35, 38);    // #2E2326
constexpr COLORREF kSecondaryHoverBorder = RGB(106, 57, 64);   // #6A3940
constexpr COLORREF kCloseHover           = RGB(196, 43, 28);   // #C42B1C

constexpr COLORREF kTextPrimary          = RGB(242, 244, 248); // #F2F4F8
constexpr COLORREF kTextTitleBar         = RGB(212, 216, 223); // #D4D8DF
constexpr COLORREF kTextButton           = RGB(226, 230, 236); // #E2E6EC
constexpr COLORREF kTextSecondary        = RGB(198, 204, 214); // #C6CCD6
constexpr COLORREF kTextStatus           = RGB(155, 161, 171); // #9BA1AB
constexpr COLORREF kTextMuted            = RGB(138, 144, 153); // #8A9099
constexpr COLORREF kStatusRunning        = RGB(74, 222, 128);  // #4ADE80
constexpr COLORREF kStatusPaused         = RGB(250, 204, 21);  // #FACC15

inline D2D1_COLOR_F ToD2D(COLORREF c, float a = 1.0f) {
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a);
}

// Taskbar / HUD Overlay (Per-Pixel Alpha: 78% Panel Fill, 100% Text & Buttons)
inline D2D1_COLOR_F OverlayPanelBg() {
    return D2D1::ColorF(27.0f / 255.0f, 29.0f / 255.0f, 32.0f / 255.0f, 200.0f / 255.0f);
}

inline D2D1_COLOR_F OverlayBorder() {
    return D2D1::ColorF(1.0f, 1.0f, 1.0f, 31.0f / 255.0f);
}

} // namespace ui::theme
