// Link
//
// Lightweight native UI kit: one theme, a Direct2D/DirectWrite canvas and a few retained controls.
// Coordinates are DIPs (96 DPI units); the canvas renders at the window's DPI. Designed as the base
// for the final Link design: colours, radii and type live in Theme only.
#pragma once

#include <unknwn.h>
#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

#include <winrt/base.h>

namespace link::ui {

using Rect = D2D1_RECT_F;
using Point = D2D1_POINT_2F;

struct Color {
    float r, g, b, a;
};
constexpr Color Rgb(int r, int g, int b, float a = 1.0f) { return {r / 255.0f, g / 255.0f, b / 255.0f, a}; }

inline bool Contains(const Rect &r, Point p) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; }
inline float Width(const Rect &r) { return r.right - r.left; }
inline float Height(const Rect &r) { return r.bottom - r.top; }

// The graphite palette: monochrome surfaces, restrained borders, an off-white
// main action, and colour only for status.
struct Theme {
    Color shell = Rgb(0x09, 0x09, 0x0B);       // header band and title bar
    Color background = Rgb(0x0D, 0x0D, 0x10);  // content
    Color field = Rgb(0x0F, 0x0F, 0x12);       // text fields, toggle and segmented tracks
    Color fieldHover = Rgb(0x17, 0x17, 0x1B);
    Color surface = Rgb(0x13, 0x13, 0x16);     // cards
    Color raised = Rgb(0x1A, 0x1A, 0x1E);      // secondary buttons, chips, selected segment
    Color raisedHover = Rgb(0x22, 0x22, 0x26);
    Color raisedPressed = Rgb(0x16, 0x16, 0x19);
    Color disabledFill = Rgb(0x15, 0x15, 0x18);
    Color hoverFill = Rgb(255, 255, 255, 0.06f); // subtle buttons, list rows
    Color divider = Rgb(0x1C, 0x1C, 0x20);
    Color hairline = Rgb(0x23, 0x23, 0x27);    // card edges
    Color controlBorder = Rgb(0x6A, 0x6A, 0x72); // text fields, toggles
    Color controlBorderHover = Rgb(0x8E, 0x8E, 0x96);
    Color buttonBorder = Rgb(0x2E, 0x2E, 0x33);
    Color buttonBorderHover = Rgb(0x45, 0x45, 0x4C);
    Color text = Rgb(0xEC, 0xEC, 0xEF);
    Color textSecondary = Rgb(0xA1, 0xA1, 0xA9);
    Color textSecondaryHover = Rgb(0xD2, 0xD2, 0xD8);
    Color textDim = Rgb(0x85, 0x85, 0x8D);     // muted
    Color textDisabled = Rgb(0x5E, 0x5E, 0x66);
    Color primary = Rgb(0xEC, 0xEC, 0xEF);     // the one main action of a view
    Color primaryHover = Rgb(0xFF, 0xFF, 0xFF);
    Color primaryPressed = Rgb(0xCD, 0xCD, 0xD2);
    Color onPrimary = Rgb(0x0D, 0x0D, 0x10);
    Color success = Rgb(0x5B, 0xC8, 0x8E);
    Color warning = Rgb(0xD9, 0xA9, 0x54);
    Color warningBorder = Rgb(0x5E, 0x4B, 0x29);
    Color error = Rgb(0xE5, 0x53, 0x4B);       // also the live indicator
    Color dangerFill = Rgb(0xC9, 0x3C, 0x34);  // destructive action, only under the pointer
    Color dangerPressed = Rgb(0xA8, 0x32, 0x2B);
    Color dangerBorder = Rgb(0x5C, 0x2A, 0x26);
    Color dangerText = Rgb(0xF0, 0x85, 0x7E);
    Color scrollThumb = Rgb(0x38, 0x38, 0x3E);
    Color previewBackground = Rgb(0x09, 0x09, 0x0B);
    float radius = 4.0f;
    const wchar_t *fontFamily = L"Segoe UI Variable Text";
    static COLORREF Ref(Color c) { return RGB(int(c.r * 255 + 0.5f), int(c.g * 255 + 0.5f), int(c.b * 255 + 0.5f)); }
    COLORREF FieldColorRef() const { return Ref(field); }
    COLORREF TextColorRef() const { return Ref(text); }
};
const Theme &DefaultTheme();

enum class TextStyle { Title, Heading, Body, BodyStrong, Caption, Section, Button, Placeholder };

class Canvas {
public:
    bool Attach(HWND window, const Theme &theme);
    void Resize();
    void SetDpi(UINT dpi);
    bool Begin(); // false when there is nothing to draw on (the render target could not be created)
    bool End();   // false when the frame was not shown; the target is then recreated on the next Begin
    HRESULT LastError() const { return lastError_; } // why the last Begin or End failed
    void Release(); // frees the render target (window hidden); recreated on the next Begin

    void Clear(Color color);
    void Fill(const Rect &rect, Color color, float radius = 0);
    void Stroke(const Rect &rect, Color color, float radius = 0, float width = 1);
    void Circle(Point center, float radius, Color color);
    void Line(Point a, Point b, Color color, float width = 1);
    void Text(const std::wstring &text, const Rect &rect, TextStyle style, Color color,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING, bool wrap = false);
    float TextWidth(const std::wstring &text, TextStyle style);
    void PushClip(const Rect &rect);
    void PopClip();

    // CLI self-test only (never set by the app): the next N render-target creations fail, and the next N
    // presentations end as a lost target (D2DERR_RECREATE_TARGET) with nothing of the frame shown.
    static inline int testFailCreate = 0;
    static inline int testFailPresent = 0;

private:
    IDWriteTextFormat *Format(TextStyle style, bool wrap);
    ID2D1SolidColorBrush *Brush(Color color);

    HWND window_ = nullptr;
    const Theme *theme_ = nullptr;
    UINT dpi_ = 96;
    HRESULT lastError_ = S_OK;
    winrt::com_ptr<ID2D1Factory> factory_;
    winrt::com_ptr<IDWriteFactory> dwrite_;
    winrt::com_ptr<ID2D1HwndRenderTarget> target_;
    winrt::com_ptr<ID2D1SolidColorBrush> brush_;
    std::map<int, winrt::com_ptr<IDWriteTextFormat>> formats_;
};

// Retained controls: the owning view sets `rect` (DIPs) in its layout pass and paints them.
struct Widget {
    Rect rect{};
    bool visible = true;
    bool enabled = true;
    virtual ~Widget() = default;
    virtual void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) = 0;
    virtual void Click(Point) {}
};

struct Button : Widget {
    enum class Kind { Primary, Danger, Warning, Secondary, Subtle } kind = Kind::Secondary;
    std::wstring text;
    std::function<void()> onClick;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point) override
    {
        if (onClick)
            onClick();
    }
};

struct Tab : Widget {
    std::wstring text;
    bool selected = false;
    std::function<void()> onClick;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point) override
    {
        if (onClick)
            onClick();
    }
};

struct Link : Widget { // underlined caption text, e.g. a web address; the owner sizes rect with TextWidth
    std::wstring text;
    std::function<void()> onClick;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point) override
    {
        if (onClick)
            onClick();
    }
};

struct Toggle : Widget { // switch only; the view draws its label
    bool on = false;
    std::function<void(bool)> onChange;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point) override
    {
        on = !on;
        if (onChange)
            onChange(on);
    }
};

struct Segmented : Widget {
    std::vector<std::wstring> options;
    int selected = -1; // -1: current value is not one of the options
    std::function<void(int)> onChange;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point p) override;
};

struct Chip : Widget { // "chrome.exe  ×": clicking removes it
    std::wstring text;
    std::function<void()> onRemove;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point) override
    {
        if (onRemove)
            onRemove();
    }
};

struct ListRow : Widget { // picker entry
    std::wstring text, tag;
    std::function<void()> onClick;
    void Paint(Canvas &canvas, const Theme &theme, bool hover, bool pressed) override;
    void Click(Point) override
    {
        if (onClick)
            onClick();
    }
};

// Single-line text field on a native EDIT control (keeps IME, clipboard, selection and caret),
// borderless and dark; the view draws the frame at `rect`. Enter or focus loss commits; Esc reverts.
class TextField {
public:
    ~TextField() { Destroy(); }
    bool Create(HWND parent, int id, int maxLength);
    void Destroy();
    void Place(const Rect &rect, UINT dpi, bool visible); // rect = frame in DIPs (window coordinates)
    void SetFont(HFONT font);
    void SetText(const std::wstring &text);
    std::wstring Text() const;
    bool HasFocus() const { return edit_ && GetFocus() == edit_; }
    void Commit();
    int Id() const { return id_; }
    HWND Hwnd() const { return edit_; }

    Rect rect{};
    std::wstring placeholder;
    std::function<void(const std::wstring &)> onCommit;

private:
    static LRESULT CALLBACK EditProc(HWND edit, UINT message, WPARAM wParam, LPARAM lParam);
    HWND edit_ = nullptr;
    WNDPROC original_ = nullptr;
    int id_ = 0;
    std::wstring committed_;
};

} // namespace link::ui
