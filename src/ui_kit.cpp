// Link
#include "ui_kit.h"

#include <algorithm>
#include <cmath>

namespace link::ui {

namespace {

Color Faded(Color c, float alpha) { return {c.r, c.g, c.b, c.a * alpha}; }

Rect Inset(const Rect &r, float dx, float dy) { return {r.left + dx, r.top + dy, r.right - dx, r.bottom - dy}; }

} // namespace

const Theme &DefaultTheme()
{
    static const Theme theme;
    return theme;
}

// ---- Canvas ----

bool Canvas::Attach(HWND window, const Theme &theme)
{
    window_ = window;
    theme_ = &theme;
    dpi_ = GetDpiForWindow(window);
    return SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.put())) &&
           SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<::IUnknown **>(dwrite_.put())));
}

void Canvas::Resize()
{
    if (!target_)
        return;
    RECT client;
    GetClientRect(window_, &client);
    target_->Resize(D2D1::SizeU(UINT(client.right), UINT(client.bottom)));
}

void Canvas::SetDpi(UINT dpi)
{
    dpi_ = dpi;
    if (target_)
        target_->SetDpi(float(dpi), float(dpi));
}

bool Canvas::Begin()
{
    if (!target_) {
        RECT client;
        GetClientRect(window_, &client);
        // Software rendering: the window is small and repaints only on change, so it needs no GPU device
        // (a hardware target would keep a second Direct3D device and its driver threads alive).
        const auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            float(dpi_), float(dpi_));
        const auto hwndProps =
            D2D1::HwndRenderTargetProperties(window_, D2D1::SizeU(UINT(client.right), UINT(client.bottom)));
        if (testFailCreate > 0) {
            --testFailCreate;
            lastError_ = E_FAIL;
            return false;
        }
        if (const HRESULT hr = factory_->CreateHwndRenderTarget(props, hwndProps, target_.put()); FAILED(hr)) {
            lastError_ = hr;
            target_ = nullptr;
            return false;
        }
        target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE); // opaque target
        brush_ = nullptr;
    }
    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    return true;
}

void Canvas::Release()
{
    brush_ = nullptr;
    target_ = nullptr;
}

bool Canvas::End()
{
    if (!target_)
        return false;
    HRESULT hr;
    if (testFailPresent > 0) { // a lost target shows nothing of the frame: modelled as a white client
        --testFailPresent;
        target_->Clear(D2D1_COLOR_F{1, 1, 1, 1});
        target_->EndDraw();
        hr = D2DERR_RECREATE_TARGET;
    } else {
        hr = target_->EndDraw();
    }
    if (SUCCEEDED(hr))
        return true;
    // Any failed EndDraw (a lost target above all) means this frame may not be on screen: start from a new target.
    lastError_ = hr;
    target_ = nullptr;
    brush_ = nullptr;
    return false;
}

ID2D1SolidColorBrush *Canvas::Brush(Color color)
{
    const D2D1_COLOR_F value{color.r, color.g, color.b, color.a};
    if (!brush_)
        target_->CreateSolidColorBrush(value, brush_.put());
    else
        brush_->SetColor(value);
    return brush_.get();
}

void Canvas::Clear(Color color) { target_->Clear(D2D1_COLOR_F{color.r, color.g, color.b, color.a}); }

void Canvas::Fill(const Rect &rect, Color color, float radius)
{
    if (radius > 0)
        target_->FillRoundedRectangle(D2D1_ROUNDED_RECT{rect, radius, radius}, Brush(color));
    else
        target_->FillRectangle(rect, Brush(color));
}

void Canvas::Stroke(const Rect &rect, Color color, float radius, float width)
{
    const Rect r = Inset(rect, width / 2, width / 2);
    if (radius > 0)
        target_->DrawRoundedRectangle(D2D1_ROUNDED_RECT{r, radius, radius}, Brush(color), width);
    else
        target_->DrawRectangle(r, Brush(color), width);
}

void Canvas::Circle(Point center, float radius, Color color)
{
    target_->FillEllipse(D2D1::Ellipse(center, radius, radius), Brush(color));
}

void Canvas::Line(Point a, Point b, Color color, float width) { target_->DrawLine(a, b, Brush(color), width); }

IDWriteTextFormat *Canvas::Format(TextStyle style, bool wrap)
{
    const int key = int(style) * 2 + (wrap ? 1 : 0);
    auto &slot = formats_[key];
    if (slot)
        return slot.get();
    float size = 14;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    const wchar_t *family = theme_->fontFamily;
    switch (style) {
    case TextStyle::Title: size = 19; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; family = L"Segoe UI Variable Display"; break;
    case TextStyle::Heading: size = 15; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; break;
    case TextStyle::Body: size = 14; break;
    case TextStyle::BodyStrong: size = 14; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; break;
    case TextStyle::Caption: size = 12; break;
    case TextStyle::Section: size = 11.5f; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; break;
    case TextStyle::Button: size = 14; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; break;
    case TextStyle::Placeholder: size = 16; family = L"Segoe UI Variable Display"; break;
    }
    dwrite_->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                              L"en-us", slot.put());
    if (!wrap) {
        slot->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        slot->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        winrt::com_ptr<IDWriteInlineObject> ellipsis;
        dwrite_->CreateEllipsisTrimmingSign(slot.get(), ellipsis.put());
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        slot->SetTrimming(&trimming, ellipsis.get());
    } else {
        slot->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    return slot.get();
}

void Canvas::Text(const std::wstring &text, const Rect &rect, TextStyle style, Color color, DWRITE_TEXT_ALIGNMENT align,
                  bool wrap)
{
    if (text.empty())
        return;
    IDWriteTextFormat *format = Format(style, wrap);
    format->SetTextAlignment(align);
    target_->DrawTextW(text.c_str(), UINT32(text.size()), format, rect, Brush(color), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float Canvas::TextWidth(const std::wstring &text, TextStyle style)
{
    winrt::com_ptr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(text.c_str(), UINT32(text.size()), Format(style, false), 10000.0f, 100.0f,
                                         layout.put())))
        return 0;
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    return metrics.widthIncludingTrailingWhitespace;
}

void Canvas::PushClip(const Rect &rect) { target_->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED); }
void Canvas::PopClip() { target_->PopAxisAlignedClip(); }

// ---- Controls ----

void Button::Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed)
{
    // Variants: off-white primary, dark secondary, quiet danger/warning that only fill
    // under the pointer, and a borderless subtle action.
    Color fill = theme.raised, border = theme.buttonBorder, label = theme.text;
    switch (kind) {
    case Kind::Primary:
        fill = border = pressed ? theme.primaryPressed : hover ? theme.primaryHover : theme.primary;
        label = theme.onPrimary;
        break;
    case Kind::Danger:
        if (pressed || hover) {
            fill = border = pressed ? theme.dangerPressed : theme.dangerFill;
            label = Rgb(255, 255, 255);
        } else {
            border = theme.dangerBorder;
            label = theme.dangerText;
        }
        break;
    case Kind::Warning:
        fill = pressed ? theme.raisedPressed : hover ? theme.raisedHover : theme.raised;
        border = hover || pressed ? theme.warning : theme.warningBorder;
        label = theme.warning;
        break;
    case Kind::Secondary:
        fill = pressed ? theme.raisedPressed : hover ? theme.raisedHover : theme.raised;
        border = hover || pressed ? theme.buttonBorderHover : theme.buttonBorder;
        break;
    case Kind::Subtle:
        fill = hover || pressed ? theme.hoverFill : Rgb(0, 0, 0, 0);
        border = Rgb(0, 0, 0, 0);
        label = hover || pressed ? theme.text : theme.textSecondary;
        break;
    }
    if (!enabled) {
        fill = kind == Kind::Subtle ? Rgb(0, 0, 0, 0) : theme.disabledFill;
        border = kind == Kind::Subtle ? Rgb(0, 0, 0, 0) : theme.buttonBorder;
        label = theme.textDisabled;
    }
    if (fill.a > 0)
        canvas.Fill(rect, fill, theme.radius);
    if (border.a > 0)
        canvas.Stroke(rect, border, theme.radius);
    canvas.Text(text, rect, TextStyle::Button, label, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void Tab::Paint(Canvas &canvas, const Theme &theme, bool hover, bool)
{
    const Color label = selected ? theme.text : hover ? theme.textSecondaryHover : theme.textSecondary;
    canvas.Text(text, rect, TextStyle::BodyStrong, label, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (selected) {
        const float width = std::min(Width(rect) - 8, canvas.TextWidth(text, TextStyle::BodyStrong) + 8);
        const float cx = (rect.left + rect.right) / 2;
        canvas.Fill(Rect{cx - width / 2, rect.bottom - 3, cx + width / 2, rect.bottom - 1}, theme.text, 1);
    }
}

void Link::Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed)
{
    const Color label = hover || pressed ? theme.text : theme.textSecondary;
    canvas.Text(text, rect, TextStyle::Caption, label);
    const float width = std::min(Width(rect), canvas.TextWidth(text, TextStyle::Caption));
    const float underline = (rect.top + rect.bottom) / 2 + 8; // just below the centred 12 px caption
    canvas.Line(Point{rect.left, underline}, Point{rect.left + width, underline}, label);
}

void Toggle::Paint(Canvas &canvas, const Theme &theme, bool hover, bool)
{
    // Off: outlined dark track, grey thumb. On: off-white track, dark thumb.
    const float h = 20, w = 40;
    const float top = (rect.top + rect.bottom - h) / 2;
    const Rect track{rect.right - w, top, rect.right, top + h};
    const float alpha = enabled ? 1.0f : 0.4f;
    const bool hot = hover && enabled;
    if (on) {
        canvas.Fill(track, Faded(hot ? theme.primaryHover : theme.primary, alpha), h / 2);
        canvas.Circle(Point{track.right - 10, top + h / 2}, 6, Faded(theme.onPrimary, alpha));
    } else {
        canvas.Fill(track, Faded(hot ? theme.fieldHover : theme.field, alpha), h / 2);
        canvas.Stroke(track, Faded(hot ? theme.controlBorderHover : theme.controlBorder, alpha), h / 2);
        canvas.Circle(Point{track.left + 10, top + h / 2}, 6, Faded(hot ? theme.text : theme.textSecondary, alpha));
    }
}

void Segmented::Paint(Canvas &canvas, const Theme &theme, bool hover, bool)
{
    const float alpha = enabled ? 1.0f : 0.45f;
    canvas.Fill(rect, Faded(theme.field, alpha), theme.radius);
    canvas.Stroke(rect, Faded(hover && enabled ? theme.buttonBorderHover : theme.buttonBorder, alpha), theme.radius);
    if (options.empty())
        return;
    const float segment = Width(rect) / float(options.size());
    for (size_t i = 0; i < options.size(); ++i) {
        const Rect cell{rect.left + segment * i, rect.top, rect.left + segment * (i + 1), rect.bottom};
        const bool isSelected = int(i) == selected;
        if (isSelected) {
            canvas.Fill(Inset(cell, 3, 3), Faded(theme.raisedHover, alpha), theme.radius - 1);
            canvas.Stroke(Inset(cell, 3, 3), Faded(theme.buttonBorderHover, alpha), theme.radius - 1);
        }
        const Color label = isSelected ? theme.text : theme.textSecondary;
        canvas.Text(options[i], Inset(cell, 6, 0), isSelected ? TextStyle::BodyStrong : TextStyle::Body,
                    Faded(label, alpha), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void Segmented::Click(Point p)
{
    if (options.empty())
        return;
    const int index = std::clamp(int((p.x - rect.left) / (Width(rect) / float(options.size()))), 0,
                                 int(options.size()) - 1);
    if (index == selected)
        return;
    selected = index;
    if (onChange)
        onChange(index);
}

void Chip::Paint(Canvas &canvas, const Theme &theme, bool hover, bool)
{
    canvas.Fill(rect, hover ? theme.raisedHover : theme.raised, Height(rect) / 2);
    canvas.Stroke(rect, hover ? theme.buttonBorderHover : theme.buttonBorder, Height(rect) / 2);
    canvas.Text(text, Rect{rect.left + 12, rect.top, rect.right - 26, rect.bottom}, TextStyle::Body, theme.text);
    canvas.Text(L"\x00D7", Rect{rect.right - 26, rect.top, rect.right - 8, rect.bottom}, TextStyle::Body,
                hover ? theme.text : theme.textDim, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void ListRow::Paint(Canvas &canvas, const Theme &theme, bool hover, bool)
{
    if (hover)
        canvas.Fill(rect, theme.hoverFill, theme.radius);
    canvas.Text(text, Rect{rect.left + 12, rect.top, rect.right - 90, rect.bottom}, TextStyle::Body, theme.text);
    if (!tag.empty())
        canvas.Text(tag, Rect{rect.right - 90, rect.top, rect.right - 12, rect.bottom}, TextStyle::Caption,
                    theme.success, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

// ---- TextField ----

bool TextField::Create(HWND parent, int id, int maxLength)
{
    id_ = id;
    edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 0, 0, parent,
                            reinterpret_cast<HMENU>(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    if (!edit_)
        return false;
    SendMessageW(edit_, EM_LIMITTEXT, WPARAM(maxLength), 0);
    SetWindowLongPtrW(edit_, GWLP_USERDATA, LONG_PTR(this));
    original_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit_, GWLP_WNDPROC, LONG_PTR(EditProc)));
    return true;
}

void TextField::Destroy()
{
    if (edit_) {
        SetWindowLongPtrW(edit_, GWLP_WNDPROC, LONG_PTR(original_));
        DestroyWindow(edit_);
        edit_ = nullptr;
    }
}

void TextField::Place(const Rect &frame, UINT dpi, bool visible)
{
    rect = frame;
    if (!edit_)
        return;
    const float scale = dpi / 96.0f;
    const int lineHeight = int(std::ceil(20 * scale));
    const int x = int(std::lround((frame.left + 10) * scale));
    const int width = std::max(1, int(std::lround((Width(frame) - 20) * scale)));
    const int y = int(std::lround(((frame.top + frame.bottom) / 2) * scale)) - lineHeight / 2;
    SetWindowPos(edit_, nullptr, x, y, width, lineHeight, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(edit_, visible ? SW_SHOWNA : SW_HIDE);
}

void TextField::SetFont(HFONT font)
{
    if (edit_)
        SendMessageW(edit_, WM_SETFONT, WPARAM(font), TRUE);
}

void TextField::SetText(const std::wstring &text)
{
    committed_ = text;
    if (edit_ && Text() != text)
        SetWindowTextW(edit_, text.c_str());
}

std::wstring TextField::Text() const
{
    if (!edit_)
        return committed_;
    std::wstring text(size_t(GetWindowTextLengthW(edit_)) + 1, L'\0');
    text.resize(size_t(GetWindowTextW(edit_, text.data(), int(text.size()))));
    return text;
}

void TextField::Commit()
{
    const std::wstring text = Text();
    if (text == committed_)
        return;
    committed_ = text;
    if (onCommit)
        onCommit(text); // the owner may normalize and call SetText
}

LRESULT CALLBACK TextField::EditProc(HWND edit, UINT message, WPARAM wParam, LPARAM lParam)
{
    auto *self = reinterpret_cast<TextField *>(GetWindowLongPtrW(edit, GWLP_USERDATA));
    if (message == WM_KEYDOWN && (wParam == VK_RETURN || wParam == VK_ESCAPE)) {
        if (wParam == VK_RETURN)
            self->Commit();
        else
            SetWindowTextW(edit, self->committed_.c_str()); // revert
        SetFocus(GetParent(edit));
        return 0;
    }
    if (message == WM_CHAR && (wParam == L'\r' || wParam == 27))
        return 0; // no beep
    return CallWindowProcW(self->original_, edit, message, wParam, lParam);
}

} // namespace link::ui
