#pragma once
// theme_tokens.hpp — Obsidian Slate (#12171A), Deep Crimson (#8B322C) & Dusty Periwinkle (#8381A6) Dark Mode

#include <windows.h>
#include <d2d1.h>

namespace ui::theme {

// Surfaces (anchored on #12171A)
constexpr COLORREF kTitleStatusBar   = RGB(13, 17, 19);    // #0D1113
constexpr COLORREF kWindowBg         = RGB(18, 23, 26);    // #12171A
constexpr COLORREF kSidebarOverlay   = RGB(21, 27, 31);    // #151B1F
constexpr COLORREF kPanelBg          = RGB(24, 30, 34);    // #181E22
constexpr COLORREF kSlotBg           = RGB(30, 37, 42);    // #1E252A
constexpr COLORREF kControlBg        = RGB(34, 42, 48);    // #222A30
constexpr COLORREF kControlHover     = RGB(43, 53, 60);    // #2B353C
constexpr COLORREF kCardSelectedBg   = RGB(34, 32, 44);    // #22202C
constexpr COLORREF kCardHoverBg      = RGB(29, 36, 41);    // #1D2429

// Borders
constexpr COLORREF kBorderChrome     = RGB(34, 42, 48);    // #222A30
constexpr COLORREF kBorderPanel      = RGB(40, 50, 57);    // #283239
constexpr COLORREF kBorderSlot       = RGB(48, 60, 68);    // #303C44
constexpr COLORREF kBorderControl    = RGB(56, 69, 78);    // #38454E

// Accents & Text (#8B322C primary crimson, #8381A6 periwinkle)
constexpr COLORREF kSelectionFill        = RGB(66, 65, 96);    // #424160
constexpr COLORREF kPrimaryBlue          = RGB(139, 50, 44);   // #8B322C
constexpr COLORREF kPrimaryBlueHover     = RGB(162, 62, 55);   // #A23E37
constexpr COLORREF kPrimaryBlueActive    = RGB(116, 40, 35);   // #742823
constexpr COLORREF kPrimaryBlueText      = RGB(246, 242, 240); // #F6F2F0
constexpr COLORREF kSecondaryCoral       = RGB(209, 114, 108); // #D1726C
constexpr COLORREF kSecondaryHoverBg     = RGB(56, 28, 28);    // #381C1C
constexpr COLORREF kSecondaryHoverBorder = RGB(139, 50, 44);   // #8B322C
constexpr COLORREF kCloseHover           = RGB(139, 50, 44);   // #8B322C

constexpr COLORREF kTextPrimary          = RGB(240, 243, 246); // #F0F3F6
constexpr COLORREF kTextTitleBar         = RGB(210, 216, 222); // #D2D8DE
constexpr COLORREF kTextButton           = RGB(228, 233, 238); // #E4E9EE
constexpr COLORREF kTextSecondary        = RGB(194, 201, 210); // #C2C9D2
constexpr COLORREF kTextStatus           = RGB(152, 161, 172); // #98A1AC
constexpr COLORREF kTextMuted            = RGB(131, 129, 166); // #8381A6
constexpr COLORREF kStatusRunning        = RGB(74, 222, 128);  // #4ADE80
constexpr COLORREF kStatusPaused         = RGB(196, 86, 78);   // #C4564E

inline D2D1_COLOR_F ToD2D(COLORREF c, float a = 1.0f) {
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a);
}

// Taskbar / HUD Overlay (Per-Pixel Alpha: 84% Obsidian Panel Fill, 100% Text & Buttons)
inline D2D1_COLOR_F OverlayPanelBg() {
    return D2D1::ColorF(18.0f / 255.0f, 23.0f / 255.0f, 26.0f / 255.0f, 215.0f / 255.0f);
}

inline D2D1_COLOR_F OverlayBorder() {
    return D2D1::ColorF(139.0f / 255.0f, 50.0f / 255.0f, 44.0f / 255.0f, 90.0f / 255.0f);
}

} // namespace ui::theme
