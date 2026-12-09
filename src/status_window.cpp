// Link
#include "status_window.h"

#include "common.h"
#include "settings.h"
#include "ui_common.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>

namespace link {

namespace {

constexpr wchar_t kWindowClass[] = L"Link.Window";
constexpr wchar_t kPreviewClass[] = L"Link.Preview";
constexpr UINT WM_PUBLISH_PREVIEW = WM_APP + 20;
constexpr UINT WM_RELAYOUT = WM_APP + 21;
constexpr UINT_PTR kRepaintTimer = 1; // a failed paint is tried again

constexpr float kHeaderHeight = 52;
constexpr float kPanelHeight = 136; // state, connection, audio sources, source details
constexpr float kMargin = 16;
constexpr float kButtonWidth = 168;
// One fixed client size in DIPs (the layout is in DIPs, so it is the same at every DPI; the Settings page
// scrolls). No sizing border and no maximize box: no resize cursor, no title-bar double-click maximize, no
// Win+Up, no snap. WM_GETMINMAXINFO, WM_SYSCOMMAND and WM_SIZE below catch any other path.
constexpr int kClientWidth = 672;
constexpr int kClientHeight = 540;
constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;

StateIcons g_windowIconsSmall, g_windowIconsLarge;

} // namespace

bool StatusWindow::Create(HINSTANCE instance, PreviewHost *preview, Actions actions, const std::wstring &settingsPath)
{
    settingsPath_ = settingsPath.empty() ? SettingsPath() : settingsPath;
    preview_ = preview;
    previewDetached_ = false;
    actions_ = std::move(actions);

    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // The theme background under everything: a paint that does not reach the screen leaves the window dark, not white.
    static const HBRUSH background = CreateSolidBrush(ui::Theme::Ref(theme_.background));
    windowClass.hbrBackground = background;
    windowClass.lpszClassName = kWindowClass;
    RegisterClassExW(&windowClass);
    WNDCLASSEXW previewClass{sizeof(previewClass)};
    previewClass.lpfnWndProc = PreviewProc;
    previewClass.hInstance = instance;
    previewClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    previewClass.lpszClassName = kPreviewClass;
    RegisterClassExW(&previewClass);

    dpi_ = GetDpiForSystem();
    RECT frame{0, 0, Px(kClientWidth), Px(kClientHeight)};
    AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, dpi_);
    window_ = CreateWindowExW(0, kWindowClass, L"Link", kStyle, CW_USEDEFAULT, CW_USEDEFAULT,
                              frame.right - frame.left, frame.bottom - frame.top, nullptr, nullptr, instance, this);
    if (!window_)
        return false;
    if (const UINT actual = GetDpiForWindow(window_); actual != dpi_) {
        dpi_ = actual;
        frame = {0, 0, Px(kClientWidth), Px(kClientHeight)};
        AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, dpi_);
        SetWindowPos(window_, nullptr, 0, 0, frame.right - frame.left, frame.bottom - frame.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    previewWindow_ = CreateWindowExW(0, kPreviewClass, nullptr, WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 0, 0, window_,
                                     nullptr, instance, nullptr);

    // "Hide window from stream" (Settings, off by default): the window is excluded from every screen capture,
    // the stream included (WGC honours display affinity). Off: it is captured like any other window.
    SetHiddenFromStream(GetPrivateProfileIntW(L"Window", L"HideFromStream", 0, settingsPath_.c_str()) != 0);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(window_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    // Windows 11: title bar in the header colour, hairline window edge (ignored on Windows 10).
    const COLORREF caption = ui::Theme::Ref(theme_.shell), edge = ui::Theme::Ref(theme_.hairline);
    DwmSetWindowAttribute(window_, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
    DwmSetWindowAttribute(window_, DWMWA_BORDER_COLOR, &edge, sizeof(edge));

    canvas_.Attach(window_, theme_);
    CreateEditFont();
    editBrush_ = CreateSolidBrush(theme_.FieldColorRef());
    g_windowIconsSmall.Create(GetSystemMetricsForDpi(SM_CXSMICON, dpi_));
    g_windowIconsLarge.Create(GetSystemMetricsForDpi(SM_CXICON, dpi_));
    SendMessageW(window_, WM_SETICON, ICON_SMALL, LPARAM(g_windowIconsSmall.stopped));
    SendMessageW(window_, WM_SETICON, ICON_BIG, LPARAM(g_windowIconsLarge.stopped));

    streamTab_.text = L"Stream";
    streamTab_.selected = true;
    streamTab_.onClick = [this] { SetPage(Page::Stream); };
    settingsTab_.text = L"Settings";
    settingsTab_.onClick = [this] { SetPage(Page::Settings); };
    toggleButton_.kind = ui::Button::Kind::Primary;
    toggleButton_.text = L"Please wait";
    toggleButton_.enabled = false;
    toggleButton_.onClick = [this] {
        if (ndiMissing_) {
            if (actions_.ndiRuntime) actions_.ndiRuntime();
        } else if (actions_.toggle) {
            actions_.toggle();
        }
    };
    restartButton_.kind = ui::Button::Kind::Warning;
    restartButton_.text = L"Restart streaming to apply";
    restartButton_.visible = false;
    restartButton_.onClick = [this] {
        if (actions_.restart)
            actions_.restart();
    };
    runtimeRetryButton_.kind = ui::Button::Kind::Subtle;
    runtimeRetryButton_.text = L"Check again";
    runtimeRetryButton_.onClick = [this] { if (actions_.toggle) actions_.toggle(); };
    ndiLink_.text = kNdiInfoUrl;
    ndiLink_.onClick = [this] { if (actions_.ndiInfo) actions_.ndiInfo(); };
    showPreview_ = GetPrivateProfileIntW(L"Window", L"ShowPreview", 1, settingsPath_.c_str()) != 0;
    previewButton_.kind = ui::Button::Kind::Subtle;
    previewButton_.text = showPreview_ ? L"Hide preview" : L"Show preview";
    previewButton_.onClick = [this] { SetPreviewShown(!showPreview_); };
    settings_.Create(window_, SettingsView::Callbacks{
                                  [this] { PostMessageW(window_, WM_RELAYOUT, 0, 0); },
                                  [this] {
                                      UpdateRestartButton();
                                      InvalidateRect(window_, nullptr, FALSE);
                                  },
                                  [this] { if (actions_.ndiInfo) actions_.ndiInfo(); },
                                  [this](bool hide) { SetHiddenFromStream(hide); }}, settingsPath_);
    settings_.SetFont(editFont_);
    settings_.SetVisible(false);
    Layout();
    if (preview_)
        preview_->window = previewWindow_;
    return true;
}

void StatusWindow::SetHiddenFromStream(bool hide)
{
    const BOOL applied = SetWindowDisplayAffinity(window_, hide ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    DWORD affinity = 0;
    GetWindowDisplayAffinity(window_, &affinity);
    hiddenFromStream_ = applied && affinity == WDA_EXCLUDEFROMCAPTURE;
    Logf("Window: hidden from stream %s%s (affinity 0x%lx)", hiddenFromStream_ ? "on" : "off",
         applied ? "" : " (could not be changed)", affinity);
    PublishPreviewState(); // the signature follows the setting at once
}

void StatusWindow::DetachPreview(DWORD timeoutMs)
{
    if (!preview_)
        return;
    // The pump below also dispatches a WM_PUBLISH_PREVIEW queued by a resize or activation; without this
    // flag it would turn the preview back on and the video thread would keep the swap chain until the timeout.
    previewDetached_ = true;
    preview_->visible = false;
    preview_->signature = false;
    preview_->generation++;
    if (previewWindow_)
        ShowWindow(previewWindow_, SW_HIDE);
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (preview_->attached.load()) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            Logf("Preview: the video thread did not release the preview within %lu ms; continuing", timeoutMs);
            break;
        }
        // Only this window's messages (including sent messages, which PeekMessage delivers regardless of filter).
        MsgWaitForMultipleObjectsEx(0, nullptr, DWORD(std::min<ULONGLONG>(deadline - now, 20)), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG message;
        while (window_ && PeekMessageW(&message, window_, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}

void StatusWindow::Destroy()
{
    if (preview_) {
        preview_->visible = false;
        preview_->signature = false;
    }
    settings_.Destroy();
    if (window_)
        DestroyWindow(window_);
    window_ = previewWindow_ = nullptr;
    if (editFont_)
        DeleteObject(editFont_);
    if (editBrush_)
        DeleteObject(editBrush_);
    editFont_ = nullptr;
    editBrush_ = nullptr;
    g_windowIconsSmall.Destroy();
    g_windowIconsLarge.Destroy();
}

void StatusWindow::CreateEditFont()
{
    if (editFont_)
        DeleteObject(editFont_);
    editFont_ = CreateFontW(-MulDiv(14, int(dpi_), 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, theme_.fontFamily);
}

void StatusWindow::Show()
{
    if (!window_)
        return;
    // Every opening draws on a new render target: one made before a hidden start or a display change is not reused.
    canvas_.Release();
    ShowWindow(window_, IsIconic(window_) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window_);
    SetPage(page_);
    InvalidateRect(window_, nullptr, TRUE);
}

void StatusWindow::ShowSettings()
{
    if (!window_)
        return;
    page_ = Page::Settings;
    Show();
}

void StatusWindow::SetPage(Page page)
{
    const bool entering = page != page_ || page == Page::Settings;
    page_ = page;
    streamTab_.selected = page == Page::Stream;
    settingsTab_.selected = page == Page::Settings;
    if (page == Page::Settings && entering)
        settings_.Reload(); // reflect changes made elsewhere (tray menu, settings file)
    settings_.SetVisible(page == Page::Settings);
    UpdatePreviewWindow();
    hover_ = pressed_ = nullptr;
    Layout();
    PublishPreviewState();
    UpdateRestartButton();
    InvalidateRect(window_, nullptr, FALSE);
}

void StatusWindow::Layout()
{
    RECT client;
    GetClientRect(window_, &client);
    const float width = client.right * 96.0f / float(dpi_), height = client.bottom * 96.0f / float(dpi_);
    streamTab_.rect = {10, 8, 96, kHeaderHeight - 2};
    settingsTab_.rect = {96, 8, 186, kHeaderHeight - 2};
    const float restartWidth = width < 600 ? 170.0f : 226.0f;
    restartButton_.text = width < 600 ? L"Restart to apply" : L"Restart streaming to apply";
    restartButton_.rect = {width - kMargin - restartWidth, 10, width - kMargin, kHeaderHeight - 10};

    previewRect_ = {kMargin, kHeaderHeight + 6, std::max(kMargin + 40, width - kMargin),
                    std::max(kHeaderHeight + 46, height - kPanelHeight)};
    panelRect_ = {kMargin, previewRect_.bottom, width - kMargin, height};
    const float buttonTop = panelRect_.top + 12; // centred on the state title
    toggleButton_.rect = {width - kMargin - kButtonWidth, buttonTop, width - kMargin, buttonTop + 38};
    previewButton_.rect = {toggleButton_.rect.left, buttonTop + 44, width - kMargin, buttonTop + 74};
    runtimeRetryButton_.rect = previewButton_.rect;
    const float noticeTop = panelRect_.top + 100; // the caption line under a two-line reason (PaintStream)
    ndiLink_.rect = {toggleButton_.rect.left, noticeTop,
                     std::min(width - kMargin, toggleButton_.rect.left + canvas_.TextWidth(ndiLink_.text, ui::TextStyle::Caption) + 2),
                     noticeTop + 18};
    MoveWindow(previewWindow_, Px(previewRect_.left), Px(previewRect_.top), Px(previewRect_.right) - Px(previewRect_.left),
               Px(previewRect_.bottom) - Px(previewRect_.top), TRUE);

    settings_.Layout(ui::Rect{0, kHeaderHeight + 1, width, height}, dpi_, canvas_);
}

void StatusWindow::PublishPreviewState()
{
    if (!preview_ || !window_)
        return;
    RECT rect{};
    GetClientRect(previewWindow_, &rect);
    const bool visible = !previewDetached_ && live_ && showPreview_ && page_ == Page::Stream &&
                         IsWindowVisible(window_) && !IsIconic(window_) && rect.right > 0 && rect.bottom > 0;
    const bool sizeChanged = preview_->width.load() != UINT(rect.right) || preview_->height.load() != UINT(rect.bottom);
    preview_->window = previewWindow_;
    preview_->width = UINT(rect.right);
    preview_->height = UINT(rect.bottom);
    const bool wasVisible = preview_->visible.load();
    if (sizeChanged || (visible && !wasVisible))
        preview_->generation++;
    preview_->visible = visible; // the video thread draws only while this is true
    if (visible != wasVisible)
        Logf("Preview: %s (window %s%s, %s, %s page%s, %ldx%ld)", visible ? "on" : "off",
             IsWindowVisible(window_) ? "shown" : "hidden", IsIconic(window_) ? " minimized" : "",
             live_ ? "streaming" : "not streaming", page_ == Page::Stream ? "stream" : "settings",
             showPreview_ ? "" : ", preview hidden by the user", rect.right, rect.bottom);

    // Signature: only while the window is hidden from the stream (the plate stands in for it), streaming,
    // and this window is shown, not minimized, the active (foreground) window, and on the display being
    // captured. A game cannot have focus at the same time, so the signature never appears during active
    // gameplay. A window that is not hidden is in the stream itself, so there is no plate.
    const HMONITOR captured = preview_->capturedMonitor.load();
    const char *reason = previewDetached_                    ? "preview detached"
                         : !hiddenFromStream_                ? "window not hidden from stream"
                         : !live_                            ? "not streaming"
                         : !IsWindowVisible(window_)         ? "window hidden"
                         : IsIconic(window_)                 ? "window minimized"
                         : GetForegroundWindow() != window_  ? "window not active"
                         : !captured                         ? "no capture display"
                         : MonitorFromWindow(window_, MONITOR_DEFAULTTONULL) != captured ? "window on another display"
                                                             : nullptr;
    const bool signature = reason == nullptr;
    if (signature != preview_->signature.load()) {
        preview_->signature = signature;
        Logf("Signature: %s%s%s", signature ? "on" : "off", reason ? " - " : "", reason ? reason : "");
    }
}

void StatusWindow::UpdatePreviewWindow()
{
    ShowWindow(previewWindow_, live_ && showPreview_ && page_ == Page::Stream ? SW_SHOWNA : SW_HIDE);
}

void StatusWindow::SetPreviewShown(bool shown)
{
    // Hidden: the video thread draws nothing and releases its swap chain; the stream is not affected.
    showPreview_ = shown;
    previewButton_.text = shown ? L"Hide preview" : L"Show preview";
    SaveSetting(settingsPath_, L"Window", L"ShowPreview", shown ? L"1" : L"0");
    Logf("Preview: %s by the user (remembered)", shown ? "shown" : "hidden");
    UpdatePreviewWindow();
    PublishPreviewState();
    InvalidateRect(window_, nullptr, FALSE);
}

void StatusWindow::UpdateRestartButton()
{
    const bool needed = live_ && !busy_ && !runningFingerprint_.empty() &&
                        settings_.SavedFingerprint() != runningFingerprint_;
    if (needed == restartNeeded_)
        return;
    restartNeeded_ = needed;
    restartButton_.visible = needed;
    Logf("Settings: %s", needed ? "saved changes differ from the running stream; restart offered"
                                : "running stream matches the saved settings");
    InvalidateRect(window_, nullptr, FALSE);
}

void StatusWindow::Update(const SessionStatus &status, bool busy, const std::string &runningFingerprint)
{
    if (!window_)
        return;
    // Re-check visibility on every refresh (twice a second): covers hide/minimize paths that do not
    // deliver WM_SHOWWINDOW/WM_SIZE, so the preview never keeps drawing for a window nobody sees.
    PublishPreviewState();
    if (!IsWindowVisible(window_) || IsIconic(window_))
        canvas_.Release(); // no-op when already released

    const bool live = status.state == SessionState::Live;
    std::wstring stateText, connection, audio, detail, warning, placeholder = L"Not streaming";
    if (busy)
        stateText = placeholder = live ? L"Stopping\x2026" : L"Starting\x2026";
    else if (live)
        stateText = status.problem.empty() ? L"Live" : L"Live \x2014 " + Widen(status.problem);
    else if (status.state == SessionState::Failed)
        stateText = L"Can't start streaming";
    else
        stateText = L"Stopped";
    if (live) {
        connection = status.mainConnections > 0 ? L"Streaming PC connected" : L"Waiting for the Streaming PC to connect";
        if (status.routeSources > 0)
            audio = L"Audio sources: " + std::to_wstring(status.routesConnected) + L" of " +
                    std::to_wstring(status.routeSources) + L" connected";
        detail = L"\x201C" + Widen(status.mainName) + L"\x201D  \x00B7  " + Widen(status.format);
        if (!status.problemDetail.empty()) // degraded: what is sent instead, in the warning colour
            warning = Widen(status.problemDetail);
    } else if (status.state == SessionState::Failed && !busy) {
        connection = Widen(status.message);
    } else if (!busy) {
        connection = L"Your screen and audio are not being sent.";
    }

    const bool liveChanged = live != live_;
    const bool changed = liveChanged || busy != busy_ || status.state != state_ || stateText != stateText_ ||
                         connection != connectionText_ || audio != audioText_ || detail != detailText_ ||
                         warning != warningText_ || placeholder != placeholderText_ ||
                         runningFingerprint != runningFingerprint_;
    if (!changed)
        return;
    ndiMissing_ = !live && !busy && status.error == SessionError::NdiRuntime;
    ndiNotice_ = !live && !busy && (ndiMissing_ || connection.find(L"NDI") != std::wstring::npos);
    warningText_ = warning;
    const bool iconChanged = status.state != state_ || liveChanged;
    state_ = status.state;
    busy_ = busy;
    live_ = live;
    runningFingerprint_ = runningFingerprint;
    stateText_ = stateText;
    connectionText_ = connection;
    audioText_ = audio;
    detailText_ = detail;
    placeholderText_ = placeholder;
    toggleButton_.kind = live ? ui::Button::Kind::Danger : ui::Button::Kind::Primary;
    toggleButton_.text = live ? L"Stop streaming" : ndiMissing_ ? L"Install NDI Runtime" : L"Start streaming";
    toggleButton_.enabled = !busy;
    restartButton_.enabled = !busy;
    if (liveChanged) {
        Layout();
        UpdatePreviewWindow(); // preview only while streaming
        PublishPreviewState();
    }
    UpdateRestartButton();
    if (iconChanged) {
        const bool problem = status.state == SessionState::Failed;
        SendMessageW(window_, WM_SETICON, ICON_SMALL,
                     LPARAM(live ? g_windowIconsSmall.live : problem ? g_windowIconsSmall.problem : g_windowIconsSmall.stopped));
        SendMessageW(window_, WM_SETICON, ICON_BIG,
                     LPARAM(live ? g_windowIconsLarge.live : problem ? g_windowIconsLarge.problem : g_windowIconsLarge.stopped));
    }
    InvalidateRect(window_, nullptr, FALSE);
}

void StatusWindow::PaintStream(ui::Canvas &canvas, const ui::Theme &theme)
{
    if (!live_ || !showPreview_) { // otherwise the preview window covers this area
        canvas.Fill(previewRect_, theme.previewBackground);
        const bool hidden = live_ && !busy_;
        const float middle = (previewRect_.top + previewRect_.bottom) / 2;
        canvas.Text(hidden ? L"Preview hidden" : placeholderText_,
                    ui::Rect{previewRect_.left, middle - (hidden ? 24 : 14), previewRect_.right, middle + (hidden ? 4 : 14)},
                    ui::TextStyle::Placeholder, theme.textDim, DWRITE_TEXT_ALIGNMENT_CENTER);
        if (hidden)
            canvas.Text(L"Streaming continues normally.", ui::Rect{previewRect_.left, middle + 6, previewRect_.right, middle + 26},
                        ui::TextStyle::Caption, theme.textDim, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Status block, top to bottom: state, connection, audio sources, then the source details (smaller, dimmer).
    const float left = panelRect_.left, textRight = toggleButton_.rect.left - 16;
    const float stateTop = panelRect_.top + 18;
    const bool problem = state_ == SessionState::Failed;
    const ui::Color dot = live_ ? theme.error : problem ? theme.warning : theme.textDim;
    canvas.Circle(ui::Point{left + 6, stateTop + 13}, 6, dot);
    if (!live_ && !problem)
        canvas.Circle(ui::Point{left + 6, stateTop + 13}, 3.6f, theme.background); // ring = stopped
    canvas.Text(stateText_, ui::Rect{left + 20, stateTop, textRight, stateTop + 26}, ui::TextStyle::Title, theme.text);
    float y = stateTop + 34;
    if (state_ == SessionState::Failed) { // reason, up to two lines
        canvas.Text(connectionText_, ui::Rect{left, y, textRight, y + 40}, ui::TextStyle::Body, theme.textSecondary,
                    DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += 42;
    } else if (!connectionText_.empty()) {
        canvas.Text(connectionText_, ui::Rect{left, y, textRight, y + 20}, ui::TextStyle::Body,
                    live_ ? theme.text : theme.textSecondary);
        y += 22;
    }
    if (!audioText_.empty()) {
        canvas.Text(audioText_, ui::Rect{left, y, textRight, y + 20}, ui::TextStyle::Body, theme.textSecondary);
        y += 22;
    }
    if (!warningText_.empty())
        canvas.Text(warningText_, ui::Rect{left, y + 6, textRight, y + 24}, ui::TextStyle::Caption, theme.warning);
    else if (ndiNotice_) // NDI is named above: trademark statement here, ndi.video link beside it
        canvas.Text(kNdiTrademarkNotice, ui::Rect{left, y + 6, textRight, y + 40}, ui::TextStyle::Caption, theme.textDim,
                    DWRITE_TEXT_ALIGNMENT_LEADING, true);
    else if (!detailText_.empty())
        canvas.Text(detailText_, ui::Rect{left, y + 6, textRight, y + 24}, ui::TextStyle::Caption, theme.textDim);
    toggleButton_.Paint(canvas, theme, hover_ == &toggleButton_, pressed_ == &toggleButton_);
    if (ndiMissing_) runtimeRetryButton_.Paint(canvas, theme, hover_ == &runtimeRetryButton_, pressed_ == &runtimeRetryButton_);
    else previewButton_.Paint(canvas, theme, hover_ == &previewButton_, pressed_ == &previewButton_);
    if (ndiNotice_) ndiLink_.Paint(canvas, theme, hover_ == &ndiLink_, pressed_ == &ndiLink_);
}

void StatusWindow::Paint()
{
    PAINTSTRUCT paint;
    BeginPaint(window_, &paint);
    bool shown = false;
    if (canvas_.Begin()) {
        RECT client;
        GetClientRect(window_, &client);
        const float width = client.right * 96.0f / float(dpi_);
        canvas_.Clear(theme_.background);
        canvas_.Fill(ui::Rect{0, 0, width, kHeaderHeight}, theme_.shell);
        streamTab_.Paint(canvas_, theme_, hover_ == &streamTab_, pressed_ == &streamTab_);
        settingsTab_.Paint(canvas_, theme_, hover_ == &settingsTab_, pressed_ == &settingsTab_);
        if (restartButton_.visible)
            restartButton_.Paint(canvas_, theme_, hover_ == &restartButton_, pressed_ == &restartButton_);
        canvas_.Line(ui::Point{0, kHeaderHeight}, ui::Point{width, kHeaderHeight}, theme_.divider);
        if (page_ == Page::Stream)
            PaintStream(canvas_, theme_);
        else
            settings_.Paint(canvas_, theme_, hover_, pressed_);
        shown = canvas_.End();
    }
    EndPaint(window_, &paint);
    if (shown) {
        if (paintFailures_ > 0)
            Logf("Window: drawn again after %d failed paint(s)", paintFailures_);
        paintFailures_ = 0;
        return;
    }
    // BeginPaint has validated the window, so nothing would ask for this paint again: schedule it (100 ms, doubling to
    // at most 1 s, for as long as it fails). Until then the class background keeps the window dark.
    if (paintFailures_ == 0)
        Logf("Window: paint failed (0x%08lX); retrying", static_cast<unsigned long>(canvas_.LastError()));
    ++paintFailures_;
    const UINT delay = paintFailures_ >= 4 ? 1000u : 100u << (paintFailures_ - 1);
    SetTimer(window_, kRepaintTimer, delay, nullptr);
}

std::vector<ui::Widget *> StatusWindow::HitWidgets()
{
    std::vector<ui::Widget *> widgets{&streamTab_, &settingsTab_};
    if (restartButton_.visible)
        widgets.push_back(&restartButton_);
    if (page_ == Page::Stream) {
        widgets.push_back(&toggleButton_);
        widgets.push_back(ndiMissing_ ? static_cast<ui::Widget *>(&runtimeRetryButton_) : &previewButton_);
        if (ndiNotice_)
            widgets.push_back(&ndiLink_);
    }
    return widgets;
}

ui::Widget *StatusWindow::WidgetAt(ui::Point point)
{
    for (ui::Widget *widget : HitWidgets())
        if (widget->visible && widget->enabled && ui::Contains(widget->rect, point))
            return widget;
    if (page_ == Page::Settings && ui::Contains(settings_.Viewport(), point))
        for (ui::Widget *widget : settings_.Widgets())
            if (widget->visible && widget->enabled && ui::Contains(widget->rect, point))
                return widget;
    return nullptr;
}

ui::Point StatusWindow::ToDip(LPARAM lParam) const
{
    return ui::Point{GET_X_LPARAM(lParam) * 96.0f / float(dpi_), GET_Y_LPARAM(lParam) * 96.0f / float(dpi_)};
}

LRESULT StatusWindow::Handle(UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_MAXIMIZE)
            return 0; // the window is never maximized
        break;
    case WM_SIZE:
        if (wParam == SIZE_MAXIMIZED) { // maximized by another path (ShowWindow, a shell command): restore it
            ShowWindow(window_, SW_RESTORE);
            return 0;
        }
        if (wParam == SIZE_MINIMIZED)
            canvas_.Release(); // nothing is drawn while minimized
        else
            canvas_.Resize();
        Layout();
        PublishPreviewState();
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    case WM_SHOWWINDOW:
    case WM_ACTIVATE:
    case WM_ACTIVATEAPP:
    case WM_WINDOWPOSCHANGED: // moves between displays, z-order and show state
        PostMessageW(window_, WM_PUBLISH_PREVIEW, 0, 0); // re-evaluate once the new state has been applied
        break;
    case WM_PUBLISH_PREVIEW:
        PublishPreviewState();
        return 0;
    case WM_RELAYOUT:
        hover_ = pressed_ = nullptr; // controls may have been rebuilt
        Layout();
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    case WM_GETMINMAXINFO: {
        RECT frame{0, 0, Px(kClientWidth), Px(kClientHeight)};
        AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, dpi_);
        auto *info = reinterpret_cast<MINMAXINFO *>(lParam);
        info->ptMinTrackSize = info->ptMaxTrackSize = {frame.right - frame.left, frame.bottom - frame.top};
        return 0;
    }
    case WM_DPICHANGED: {
        dpi_ = HIWORD(wParam);
        canvas_.SetDpi(dpi_);
        CreateEditFont();
        settings_.SetFont(editFont_);
        const RECT *suggested = reinterpret_cast<const RECT *>(lParam);
        SetWindowPos(window_, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    }
    case WM_ERASEBKGND:
        break; // the class background (theme colour); the paint then covers it
    case WM_PAINT:
        Paint();
        return 0;
    case WM_TIMER:
        if (wParam == kRepaintTimer) {
            KillTimer(window_, kRepaintTimer);
            InvalidateRect(window_, nullptr, TRUE);
            return 0;
        }
        break;
    case WM_DISPLAYCHANGE: // displays added, removed or changed (for example while Windows starts): a new target
        canvas_.Release();
        InvalidateRect(window_, nullptr, TRUE);
        break;
    case WM_CTLCOLOREDIT: { // dark text fields
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, theme_.TextColorRef());
        SetBkColor(dc, theme_.FieldColorRef());
        return reinterpret_cast<LRESULT>(editBrush_);
    }
    case WM_COMMAND:
        if (lParam) // notifications from text fields
            settings_.OnEditCommand(LOWORD(wParam), HIWORD(wParam));
        return 0;
    case WM_MOUSEMOVE: {
        ui::Widget *widget = WidgetAt(ToDip(lParam));
        if (widget != hover_) {
            hover_ = widget;
            InvalidateRect(window_, nullptr, FALSE);
        }
        if (!trackingMouse_) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window_, 0};
            trackingMouse_ = TrackMouseEvent(&track) != FALSE;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (hover_) {
            hover_ = nullptr;
            InvalidateRect(window_, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN:
        SetFocus(window_); // commits any text field being edited
        pressed_ = WidgetAt(ToDip(lParam));
        if (pressed_)
            SetCapture(window_);
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        ui::Widget *target = pressed_;
        pressed_ = nullptr;
        if (!target)
            return 0;
        ReleaseCapture();
        const ui::Point point = ToDip(lParam);
        if (WidgetAt(point) == target)
            target->Click(point); // structural changes are deferred to the next layout
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (page_ == Page::Settings)
            settings_.Scroll(-float(GET_WHEEL_DELTA_WPARAM(wParam)) / WHEEL_DELTA * 56.0f);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT point;
            GetCursorPos(&point);
            ScreenToClient(window_, &point);
            if (WidgetAt(ui::Point{point.x * 96.0f / float(dpi_), point.y * 96.0f / float(dpi_)})) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            PostMessageW(window_, WM_CLOSE, 0, 0);
            return 0;
        }
        break;
    case WM_CLOSE: // closing only hides the window; streaming and the tray continue
        ShowWindow(window_, SW_HIDE);
        PublishPreviewState();
        canvas_.Release(); // no drawing resources are kept while the window is closed
        return 0;
    }
    return DefWindowProcW(window_, message, wParam, lParam);
}

LRESULT CALLBACK StatusWindow::WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCCREATE) {
        auto *self = static_cast<StatusWindow *>(reinterpret_cast<CREATESTRUCTW *>(lParam)->lpCreateParams);
        self->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, LONG_PTR(self));
    }
    auto *self = reinterpret_cast<StatusWindow *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    // Before Create() has finished (canvas/controls not ready), use default handling.
    if (!self || !self->window_ || !self->editBrush_ || message == WM_NCCREATE)
        return DefWindowProcW(window, message, wParam, lParam);
    return self->Handle(message, wParam, lParam);
}

LRESULT CALLBACK StatusWindow::PreviewProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: { // until the first preview frame arrives (the swap chain paints afterwards)
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        const auto &theme = ui::DefaultTheme();
        HBRUSH brush = CreateSolidBrush(RGB(int(theme.previewBackground.r * 255), int(theme.previewBackground.g * 255),
                                            int(theme.previewBackground.b * 255)));
        FillRect(dc, &paint.rcPaint, brush);
        DeleteObject(brush);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_NCHITTEST:
        return HTTRANSPARENT; // clicks and hover belong to the main window
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

} // namespace link
