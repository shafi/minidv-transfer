#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <string>

namespace dv::ui {

struct ThemeColors {
    static constexpr D2D1_COLOR_F BgCanvas       = { 0.059f, 0.067f, 0.090f, 1.0f }; // #0F1117
    static constexpr D2D1_COLOR_F BgHeader       = { 0.078f, 0.090f, 0.125f, 1.0f }; // #141720
    static constexpr D2D1_COLOR_F BgCard         = { 0.086f, 0.102f, 0.137f, 1.0f }; // #161A23
    static constexpr D2D1_COLOR_F BgControl      = { 0.118f, 0.141f, 0.196f, 1.0f }; // #1E2432
    static constexpr D2D1_COLOR_F BgControlHover = { 0.157f, 0.188f, 0.259f, 1.0f }; // #283042
    static constexpr D2D1_COLOR_F BgControlDown  = { 0.192f, 0.231f, 0.322f, 1.0f }; // #313B52
    static constexpr D2D1_COLOR_F Border         = { 0.149f, 0.173f, 0.231f, 1.0f }; // #262C3B
    static constexpr D2D1_COLOR_F BorderLight    = { 0.220f, 0.263f, 0.353f, 1.0f }; // #38435A

    static constexpr D2D1_COLOR_F Accent         = { 0.220f, 0.741f, 0.973f, 1.0f }; // #38BDF8
    static constexpr D2D1_COLOR_F AccentStrong   = { 0.145f, 0.388f, 0.922f, 1.0f }; // #2563EB
    static constexpr D2D1_COLOR_F AccentHover    = { 0.231f, 0.510f, 0.965f, 1.0f }; // #3B82F6
    static constexpr D2D1_COLOR_F AccentSoft     = { 0.145f, 0.388f, 0.922f, 0.22f };

    static constexpr D2D1_COLOR_F Emerald        = { 0.063f, 0.725f, 0.506f, 1.0f }; // #10B981
    static constexpr D2D1_COLOR_F EmeraldSoft    = { 0.063f, 0.725f, 0.506f, 0.20f };
    static constexpr D2D1_COLOR_F Amber          = { 0.961f, 0.620f, 0.043f, 1.0f }; // #F59E0B
    static constexpr D2D1_COLOR_F AmberSoft      = { 0.961f, 0.620f, 0.043f, 0.20f };
    static constexpr D2D1_COLOR_F Crimson        = { 0.937f, 0.267f, 0.267f, 1.0f }; // #EF4444
    static constexpr D2D1_COLOR_F CrimsonHover   = { 0.863f, 0.149f, 0.149f, 1.0f }; // #DC2626
    static constexpr D2D1_COLOR_F CrimsonSoft    = { 0.937f, 0.267f, 0.267f, 0.22f };

    static constexpr D2D1_COLOR_F TextPrimary    = { 0.945f, 0.961f, 0.976f, 1.0f }; // #F1F5F9
    static constexpr D2D1_COLOR_F TextSecondary  = { 0.580f, 0.639f, 0.722f, 1.0f }; // #94A3B8
    static constexpr D2D1_COLOR_F TextMuted      = { 0.392f, 0.455f, 0.545f, 1.0f }; // #64748B
    static constexpr D2D1_COLOR_F VideoWell      = { 0.031f, 0.035f, 0.047f, 1.0f }; // #08090C
    static constexpr D2D1_COLOR_F OsdBg          = { 0.039f, 0.047f, 0.067f, 0.78f };
};

class D2DResources {
public:
    ~D2DResources();

    bool InitFactories();
    bool CreateDeviceResources(HWND hwnd, UINT width, UINT height);
    void DiscardDeviceResources();
    void Resize(UINT width, UINT height);

    ID2D1HwndRenderTarget* RT() const { return rt_; }
    ID2D1SolidColorBrush* Brush(const D2D1_COLOR_F& col);

    IDWriteTextFormat* FontTitle() const { return fontTitle_; }
    IDWriteTextFormat* FontHeading() const { return fontHeading_; }
    IDWriteTextFormat* FontBody() const { return fontBody_; }
    IDWriteTextFormat* FontSmall() const { return fontSmall_; }
    IDWriteTextFormat* FontMono() const { return fontMono_; }
    IDWriteTextFormat* FontMonoLarge() const { return fontMonoLarge_; }
    IDWriteTextFormat* FontMonoSmall() const { return fontMonoSmall_; }

    // Convenient rounded-rect & text helpers
    void FillRounded(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& col);
    void StrokeRounded(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& col, float strokeWidth = 1.0f);
    void DrawTextStr(
        const std::wstring& text,
        const D2D1_RECT_F& rect,
        IDWriteTextFormat* fmt,
        const D2D1_COLOR_F& col,
        DWRITE_TEXT_ALIGNMENT hAlign = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT vAlign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

private:
    ID2D1Factory* d2dFactory_ = nullptr;
    IDWriteFactory* dwriteFactory_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush* sharedBrush_ = nullptr;

    IDWriteTextFormat* fontTitle_ = nullptr;
    IDWriteTextFormat* fontHeading_ = nullptr;
    IDWriteTextFormat* fontBody_ = nullptr;
    IDWriteTextFormat* fontSmall_ = nullptr;
    IDWriteTextFormat* fontMono_ = nullptr;
    IDWriteTextFormat* fontMonoLarge_ = nullptr;
    IDWriteTextFormat* fontMonoSmall_ = nullptr;
};

} // namespace dv::ui
