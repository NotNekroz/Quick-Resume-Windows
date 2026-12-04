#pragma once
// d2d_widgets.hpp — Direct2D / DirectWrite Tactile Industrial Dark Mode Primitives (DESIGN.md)

#include "qrw/theme_tokens.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <algorithm>
#include <cstring>
#include <string>

namespace ui::widgets {

inline bool HitTest(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

inline void SetEllipsisTrimming(IDWriteFactory* dw, IDWriteTextFormat* tf) {
    if (!dw || !tf) return;
    IDWriteInlineObject* sign = nullptr;
    if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(tf, &sign)) && sign) {
        DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        tf->SetTrimming(&tr, sign);
        sign->Release();
    }
}

struct TextFormats {
    IDWriteFactory*    factory      = nullptr;
    IDWriteTextFormat* tfWinTitle   = nullptr;
    IDWriteTextFormat* tfHeader     = nullptr;
    IDWriteTextFormat* tfCardTitle  = nullptr;
    IDWriteTextFormat* tfSection    = nullptr;
    IDWriteTextFormat* tfBody       = nullptr;
    IDWriteTextFormat* tfBtn        = nullptr;
    IDWriteTextFormat* tfPrimaryCta = nullptr;
    IDWriteTextFormat* tfSecondaryCta = nullptr;
    IDWriteTextFormat* tfMono       = nullptr;
    IDWriteTextFormat* tfMonoCenter = nullptr;
    IDWriteTextFormat* tfPill       = nullptr;
    IDWriteTextFormat* tfStatus     = nullptr;

    bool Init(IDWriteFactory* dw) {
        if (!dw) return false;
        factory = dw;

        auto mk = [&](const wchar_t* font, DWRITE_FONT_WEIGHT w, float sz, IDWriteTextFormat** out,
                      bool centerH = false, bool centerV = true, bool noWrap = true, bool ellipsis = false) {
            if (FAILED(dw->CreateTextFormat(font, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, sz, L"en-us", out)) || !*out) {
                return;
            }
            if (noWrap) (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (centerH) (*out)->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            if (centerV) (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (ellipsis) SetEllipsisTrimming(dw, *out);
        };

        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_REGULAR,   12.0f, &tfWinTitle,     false, true, true, true);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,      15.0f, &tfHeader,       false, true, true, true);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,      14.0f, &tfCardTitle,    false, true, true, true);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0f, &tfSection,      false, true, true, true);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_REGULAR,   12.0f, &tfBody,         false, true, true, true);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_MEDIUM,    12.0f, &tfBtn,          true,  true, true, false);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,      12.0f, &tfPrimaryCta,   true,  true, true, false);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, &tfSecondaryCta, true,  true, true, false);
        mk(L"Consolas", DWRITE_FONT_WEIGHT_REGULAR,   11.0f, &tfMono,         false, true, true, true);
        mk(L"Consolas", DWRITE_FONT_WEIGHT_REGULAR,   11.0f, &tfMonoCenter,   true,  true, true, false);
        mk(L"Consolas", DWRITE_FONT_WEIGHT_REGULAR,   10.0f, &tfPill,         true,  true, true, false);
        mk(L"Segoe UI", DWRITE_FONT_WEIGHT_REGULAR,   11.0f, &tfStatus,       false, true, true, true);
        return true;
    }

    void Release() {
        auto rel = [](IDWriteTextFormat*& p) { if (p) { p->Release(); p = nullptr; } };
        rel(tfWinTitle);
        rel(tfHeader);
        rel(tfCardTitle);
        rel(tfSection);
        rel(tfBody);
        rel(tfBtn);
        rel(tfPrimaryCta);
        rel(tfSecondaryCta);
        rel(tfMono);
        rel(tfMonoCenter);
        rel(tfPill);
        rel(tfStatus);
        factory = nullptr;
    }
};

// Crisp 16x16 geometric Quick-Resume vector mark (#3288E6 + #F2F4F8)
inline void DrawAppVectorIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, float x, float y, float sz) {
    if (!rt || !br) return;
    const float r = 3.5f;
    br->SetColor(theme::ToD2D(theme::kSlotBg));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + sz, y + sz), r, r), br);
    br->SetColor(theme::ToD2D(theme::kBorderControl));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 0.5f, y + 0.5f, x + sz - 0.5f, y + sz - 0.5f), r, r), br, 1.0f);

    // Dual pause bars on left
    br->SetColor(theme::ToD2D(theme::kPrimaryBlue));
    float bw = sz * 0.14f;
    float bh = sz * 0.46f;
    float by = y + (sz - bh) * 0.5f;
    rt->FillRectangle(D2D1::RectF(x + sz * 0.24f, by, x + sz * 0.24f + bw, by + bh), br);
    rt->FillRectangle(D2D1::RectF(x + sz * 0.44f, by, x + sz * 0.44f + bw, by + bh), br);

    // Resume accent chevron on right
    br->SetColor(theme::ToD2D(theme::kTextPrimary));
    float cx = x + sz * 0.66f;
    float cy = y + sz * 0.5f;
    float cs = sz * 0.18f;
    rt->DrawLine(D2D1::Point2F(cx, cy - cs), D2D1::Point2F(cx + cs, cy), br, 1.5f);
    rt->DrawLine(D2D1::Point2F(cx + cs, cy), D2D1::Point2F(cx, cy + cs), br, 1.5f);
}

// Custom 32px Win32 title bar with 38px caption buttons (hoverCapIdx: 0=min, 1=max, 2=close, -1=none)
inline void DrawTitleBar(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const TextFormats& fmts,
    float width,
    const wchar_t* title,
    bool showMinMax,
    bool isMaximized,
    int hoverCapIdx,
    D2D1_RECT_F& outMinRect,
    D2D1_RECT_F& outMaxRect,
    D2D1_RECT_F& outCloseRect)
{
    constexpr float kTitleH = 32.0f;
    constexpr float kCapW   = 38.0f;

    br->SetColor(theme::ToD2D(theme::kTitleStatusBar));
    rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, width, kTitleH), br);

    br->SetColor(theme::ToD2D(theme::kBorderChrome));
    rt->DrawLine(D2D1::Point2F(0.0f, kTitleH - 0.5f), D2D1::Point2F(width, kTitleH - 0.5f), br, 1.0f);

    DrawAppVectorIcon(rt, br, 12.0f, 8.0f, 16.0f);

    outCloseRect = D2D1::RectF(width - kCapW, 0.0f, width, kTitleH - 1.0f);
    if (showMinMax) {
        outMaxRect = D2D1::RectF(width - kCapW * 2.0f, 0.0f, width - kCapW, kTitleH - 1.0f);
        outMinRect = D2D1::RectF(width - kCapW * 3.0f, 0.0f, width - kCapW * 2.0f, kTitleH - 1.0f);
    } else {
        outMaxRect = {};
        outMinRect = {};
    }

    float titleRight = showMinMax ? (outMinRect.left - 8.0f) : (outCloseRect.left - 8.0f);
    if (fmts.tfWinTitle && title) {
        br->SetColor(theme::ToD2D(theme::kTextTitleBar));
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fmts.tfWinTitle,
                      D2D1::RectF(36.0f, 0.0f, titleRight, kTitleH - 1.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // Minimize button
    if (showMinMax) {
        if (hoverCapIdx == 0) {
            br->SetColor(theme::ToD2D(theme::kControlHover));
            rt->FillRectangle(outMinRect, br);
        }
        br->SetColor(theme::ToD2D(hoverCapIdx == 0 ? theme::kTextPrimary : theme::kTextSecondary));
        float mx = (outMinRect.left + outMinRect.right) * 0.5f;
        float my = (outMinRect.top + outMinRect.bottom) * 0.5f + 0.5f;
        rt->DrawLine(D2D1::Point2F(mx - 5.0f, my), D2D1::Point2F(mx + 5.0f, my), br, 1.0f);

        // Maximize / Restore button
        if (hoverCapIdx == 1) {
            br->SetColor(theme::ToD2D(theme::kControlHover));
            rt->FillRectangle(outMaxRect, br);
        }
        br->SetColor(theme::ToD2D(hoverCapIdx == 1 ? theme::kTextPrimary : theme::kTextSecondary));
        float xcx = (outMaxRect.left + outMaxRect.right) * 0.5f;
        float xcy = (outMaxRect.top + outMaxRect.bottom) * 0.5f;
        if (isMaximized) {
            rt->DrawRectangle(D2D1::RectF(xcx - 3.0f, xcy - 5.0f, xcx + 5.0f, xcy + 3.0f), br, 1.0f);
            br->SetColor(theme::ToD2D(hoverCapIdx == 1 ? theme::kControlHover : theme::kTitleStatusBar));
            rt->FillRectangle(D2D1::RectF(xcx - 5.0f, xcy - 3.0f, xcx + 3.0f, xcy + 5.0f), br);
            br->SetColor(theme::ToD2D(hoverCapIdx == 1 ? theme::kTextPrimary : theme::kTextSecondary));
            rt->DrawRectangle(D2D1::RectF(xcx - 5.0f, xcy - 3.0f, xcx + 3.0f, xcy + 5.0f), br, 1.0f);
        } else {
            rt->DrawRectangle(D2D1::RectF(xcx - 4.5f, xcy - 4.5f, xcx + 4.5f, xcy + 4.5f), br, 1.0f);
        }
    }

    // Close button (#C42B1C hover)
    if (hoverCapIdx == 2) {
        br->SetColor(theme::ToD2D(theme::kCloseHover));
        rt->FillRectangle(outCloseRect, br);
    }
    br->SetColor(theme::ToD2D(hoverCapIdx == 2 ? theme::kTextPrimary : theme::kTextSecondary));
    float cx = (outCloseRect.left + outCloseRect.right) * 0.5f;
    float cy = (outCloseRect.top + outCloseRect.bottom) * 0.5f;
    rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), br, 1.1f);
    rt->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), br, 1.1f);
}

inline void DrawUtilityButton(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const TextFormats& fmts,
    const D2D1_RECT_F& rect,
    const wchar_t* label,
    bool hovered,
    bool pressed = false,
    bool disabled = false)
{
    COLORREF fill = disabled ? theme::kPanelBg : (pressed ? theme::kSlotBg : (hovered ? theme::kControlHover : theme::kControlBg));
    COLORREF bdr  = (hovered && !disabled) ? theme::kBorderControl : theme::kBorderControl;
    COLORREF txt  = disabled ? theme::kTextMuted : theme::kTextButton;

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 4.0f, 4.0f);
    br->SetColor(theme::ToD2D(fill));
    rt->FillRoundedRectangle(rr, br);
    br->SetColor(theme::ToD2D(bdr));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(rect.left + 0.5f, rect.top + 0.5f, rect.right - 0.5f, rect.bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);

    if (fmts.tfBtn && label) {
        br->SetColor(theme::ToD2D(txt));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmts.tfBtn, rect, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

inline void DrawPrimaryCta(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const TextFormats& fmts,
    const D2D1_RECT_F& rect,
    const wchar_t* label,
    bool hovered,
    bool pressed = false,
    bool disabled = false)
{
    COLORREF fill = disabled ? theme::kSlotBg : (pressed ? theme::kPrimaryBlueActive : (hovered ? theme::kPrimaryBlueHover : theme::kPrimaryBlue));
    COLORREF txt  = disabled ? theme::kTextMuted : theme::kPrimaryBlueText;

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 4.0f, 4.0f);
    br->SetColor(theme::ToD2D(fill));
    rt->FillRoundedRectangle(rr, br);
    if (disabled) {
        br->SetColor(theme::ToD2D(theme::kBorderControl));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(rect.left + 0.5f, rect.top + 0.5f, rect.right - 0.5f, rect.bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);
    }

    if (fmts.tfPrimaryCta && label) {
        br->SetColor(theme::ToD2D(txt));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmts.tfPrimaryCta, rect, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

inline void DrawSecondaryCta(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const TextFormats& fmts,
    const D2D1_RECT_F& rect,
    const wchar_t* label,
    bool hovered,
    bool pressed = false,
    bool disabled = false)
{
    COLORREF fill = disabled ? theme::kPanelBg : ((hovered || pressed) ? theme::kSecondaryHoverBg : theme::kControlBg);
    COLORREF bdr  = disabled ? theme::kBorderPanel : ((hovered || pressed) ? theme::kSecondaryHoverBorder : theme::kBorderControl);
    COLORREF txt  = disabled ? theme::kTextMuted : theme::kSecondaryCoral;

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, 4.0f, 4.0f);
    br->SetColor(theme::ToD2D(fill));
    rt->FillRoundedRectangle(rr, br);
    br->SetColor(theme::ToD2D(bdr));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(rect.left + 0.5f, rect.top + 0.5f, rect.right - 0.5f, rect.bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);

    if (fmts.tfSecondaryCta && label) {
        br->SetColor(theme::ToD2D(txt));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmts.tfSecondaryCta, rect, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

inline float MeasureTextWidth(IDWriteFactory* dw, IDWriteTextFormat* tf, const std::wstring& text) {
    if (!dw || !tf || text.empty()) return 0.0f;
    IDWriteTextLayout* layout = nullptr;
    float w = 0.0f;
    if (SUCCEEDED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf, 1000.0f, 100.0f, &layout)) && layout) {
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(layout->GetMetrics(&m))) w = m.widthIncludingTrailingWhitespace;
        layout->Release();
    }
    return w;
}

inline float DrawPill(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const TextFormats& fmts,
    float x,
    float y,
    float h,
    const std::wstring& text,
    COLORREF textColor = theme::kTextSecondary,
    COLORREF fillColor = theme::kSlotBg,
    COLORREF borderColor = theme::kBorderSlot,
    bool use11px = false)
{
    IDWriteTextFormat* tf = use11px ? fmts.tfMonoCenter : fmts.tfPill;
    float tw = MeasureTextWidth(fmts.factory, tf, text);
    float pw = (std::max)(24.0f, tw + 12.0f);
    D2D1_RECT_F rc = D2D1::RectF(x, y, x + pw, y + h);

    br->SetColor(theme::ToD2D(fillColor));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 3.0f, 3.0f), br);
    br->SetColor(theme::ToD2D(borderColor));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(rc.left + 0.5f, rc.top + 0.5f, rc.right - 0.5f, rc.bottom - 0.5f), 3.0f, 3.0f), br, 1.0f);

    if (tf && !text.empty()) {
        br->SetColor(theme::ToD2D(textColor));
        rt->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), tf, rc, br);
    }
    return pw;
}

inline void DrawCheckbox(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const TextFormats& fmts,
    const D2D1_RECT_F& rect,
    const wchar_t* label,
    bool checked,
    bool hovered)
{
    const float boxSz = 14.0f;
    const float bx = rect.left;
    const float by = (rect.top + rect.bottom - boxSz) * 0.5f;
    D2D1_RECT_F box = D2D1::RectF(bx, by, bx + boxSz, by + boxSz);

    if (checked) {
        br->SetColor(theme::ToD2D(hovered ? theme::kPrimaryBlueHover : theme::kPrimaryBlue));
        rt->FillRoundedRectangle(D2D1::RoundedRect(box, 3.0f, 3.0f), br);
        br->SetColor(theme::ToD2D(theme::kPrimaryBlueText));
        rt->DrawLine(D2D1::Point2F(bx + 3.2f, by + 7.2f), D2D1::Point2F(bx + 6.0f, by + 10.2f), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(bx + 6.0f, by + 10.2f), D2D1::Point2F(bx + 11.0f, by + 4.2f), br, 1.8f);
    } else {
        br->SetColor(theme::ToD2D(hovered ? theme::kControlHover : theme::kSlotBg));
        rt->FillRoundedRectangle(D2D1::RoundedRect(box, 3.0f, 3.0f), br);
        br->SetColor(theme::ToD2D(hovered ? theme::kPrimaryBlue : theme::kBorderControl));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(box.left + 0.5f, box.top + 0.5f, box.right - 0.5f, box.bottom - 0.5f), 3.0f, 3.0f), br, 1.0f);
    }

    if (fmts.tfBody && label) {
        br->SetColor(theme::ToD2D(hovered ? theme::kTextPrimary : theme::kTextSecondary));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmts.tfBody,
                      D2D1::RectF(bx + boxSz + 8.0f, rect.top, rect.right, rect.bottom),
                      br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

} // namespace ui::widgets
