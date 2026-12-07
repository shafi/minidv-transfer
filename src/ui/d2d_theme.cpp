#include "d2d_theme.h"

namespace dv::ui {

namespace {
template <typename T>
void SafeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}
} // namespace

D2DResources::~D2DResources() {
    DiscardDeviceResources();
    SafeRelease(fontTitle_);
    SafeRelease(fontHeading_);
    SafeRelease(fontBody_);
    SafeRelease(fontSmall_);
    SafeRelease(fontMono_);
    SafeRelease(fontMonoLarge_);
    SafeRelease(fontMonoSmall_);
    SafeRelease(dwriteFactory_);
    SafeRelease(d2dFactory_);
}

bool D2DResources::InitFactories() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2dFactory_))) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(&dwriteFactory_)))) {
        return false;
    }

    auto makeFont = [&](const wchar_t* family, DWRITE_FONT_WEIGHT weight, float size, IDWriteTextFormat** out) {
        if (SUCCEEDED(dwriteFactory_->CreateTextFormat(family, nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", out)) && *out)
        {
            (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            IDWriteInlineObject* ellipsis = nullptr;
            if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(*out, &ellipsis)) && ellipsis) {
                (*out)->SetTrimming(&trim, ellipsis);
                ellipsis->Release();
            }
        }
    };

    makeFont(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,     16.5f, &fontTitle_);
    makeFont(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD,13.5f, &fontHeading_);
    makeFont(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL,   12.5f, &fontBody_);
    makeFont(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL,   11.0f, &fontSmall_);
    makeFont(L"Consolas", DWRITE_FONT_WEIGHT_SEMI_BOLD,12.5f, &fontMono_);
    makeFont(L"Consolas", DWRITE_FONT_WEIGHT_BOLD,     16.0f, &fontMonoLarge_);
    makeFont(L"Consolas", DWRITE_FONT_WEIGHT_NORMAL,   10.8f, &fontMonoSmall_);
    return true;
}

bool D2DResources::CreateDeviceResources(HWND hwnd, UINT width, UINT height) {
    if (rt_) return true;
    if (!d2dFactory_) return false;

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps =
        D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(width, height), D2D1_PRESENT_OPTIONS_NONE);

    if (FAILED(d2dFactory_->CreateHwndRenderTarget(props, hwndProps, &rt_))) {
        return false;
    }
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->CreateSolidColorBrush(ThemeColors::TextPrimary, &sharedBrush_);
    return true;
}

void D2DResources::DiscardDeviceResources() {
    SafeRelease(sharedBrush_);
    SafeRelease(rt_);
}

void D2DResources::Resize(UINT width, UINT height) {
    if (rt_ && width > 0 && height > 0) {
        rt_->Resize(D2D1::SizeU(width, height));
    }
}

ID2D1SolidColorBrush* D2DResources::Brush(const D2D1_COLOR_F& col) {
    if (!sharedBrush_) return nullptr;
    sharedBrush_->SetColor(col);
    return sharedBrush_;
}

void D2DResources::FillRounded(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& col) {
    if (!rt_) return;
    rt_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), Brush(col));
}

void D2DResources::StrokeRounded(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& col, float strokeWidth) {
    if (!rt_) return;
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), Brush(col), strokeWidth);
}

void D2DResources::DrawTextStr(
    const std::wstring& text,
    const D2D1_RECT_F& rect,
    IDWriteTextFormat* fmt,
    const D2D1_COLOR_F& col,
    DWRITE_TEXT_ALIGNMENT hAlign,
    DWRITE_PARAGRAPH_ALIGNMENT vAlign)
{
    if (!rt_ || !fmt || text.empty()) return;
    fmt->SetTextAlignment(hAlign);
    fmt->SetParagraphAlignment(vAlign);
    rt_->DrawText(text.c_str(), static_cast<UINT32>(text.size()), fmt, rect, Brush(col), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

} // namespace dv::ui
