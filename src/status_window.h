// Link
#pragma once

#include "preview_host.h"
#include "session.h"
#include "settings_view.h"
#include "ui_kit.h"

#include <functional>
#include <string>

namespace link {

// The Link window. "Stream": live preview of the exact frame being sent (can be hidden; the choice
// is remembered), state, basic connection status and Start/Stop. "Settings": saved immediately, applied on
// the next Start ("Restart streaming to apply" while live). Closing hides it (streaming continues).
// Captured like any other window unless "Hide window from stream" is on (Settings).
class StatusWindow {
public:
    struct Actions {
        std::function<void()> toggle;  // Start/Stop
        std::function<void()> restart; // apply saved settings to a live stream
        std::function<void()> ndiRuntime; // official runtime download in the system browser
        std::function<void()> ndiInfo;    // https://ndi.video/ in the system browser (NDI attribution link)
    };

    bool Create(HINSTANCE instance, PreviewHost *preview, Actions actions, const std::wstring &settingsPath = {});
    void Destroy();
    // Shutdown, before the video thread is joined: hides the preview, tells the video thread to release its
    // swap chain and pumps this window's messages until it has (or `timeoutMs` passed), so a DXGI call in flight on
    // the preview window cannot deadlock against the join.
    void DetachPreview(DWORD timeoutMs);
    void Show();         // brings the window up on its current page
    void ShowSettings(); // brings the window up on the Settings page
    void Update(const SessionStatus &status, bool busy, const std::string &runningFingerprint);
    // The Settings toggle: excludes the window from screen capture (or captures it again) at once while the
    // window is open; while it is closed, the next Show() applies it. Create only reads the saved setting.
    void SetHiddenFromStream(bool hide);
    bool HiddenFromStream() const { return hiddenFromStream_; }

private:
    friend struct WindowTestAccess; // CLI-only compiled UI tests
    enum class Page { Stream, Settings };

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK PreviewProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT Handle(UINT message, WPARAM wParam, LPARAM lParam);
    void SetPage(Page page);
    void Layout();
    void Paint();
    void PaintStream(ui::Canvas &canvas, const ui::Theme &theme);
    void PublishPreviewState();
    void UpdatePreviewWindow(); // preview child window shown only while live, on the Stream page and not hidden
    void SetPreviewShown(bool shown);
    void UpdateRestartButton();
    std::vector<ui::Widget *> HitWidgets();
    ui::Widget *WidgetAt(ui::Point point);
    ui::Point ToDip(LPARAM lParam) const;
    void CreateEditFont();
    int Px(float dip) const { return int(dip * float(dpi_) / 96.0f + 0.5f); }

    std::wstring settingsPath_;
    HWND window_ = nullptr;
    HWND previewWindow_ = nullptr;
    PreviewHost *preview_ = nullptr;
    Actions actions_;
    UINT dpi_ = 96;
    ui::Canvas canvas_;
    const ui::Theme &theme_ = ui::DefaultTheme();
    HFONT editFont_ = nullptr;
    HBRUSH editBrush_ = nullptr;
    Page page_ = Page::Stream;

    ui::Tab streamTab_, settingsTab_;
    ui::Button toggleButton_, restartButton_, previewButton_, runtimeRetryButton_;
    ui::Link ndiLink_;
    SettingsView settings_;
    ui::Rect previewRect_{}, panelRect_{};
    ui::Widget *hover_ = nullptr, *pressed_ = nullptr;
    bool trackingMouse_ = false;
    bool showPreview_ = true; // user preference ([Window] ShowPreview)
    bool previewDetached_ = false; // Set by DetachPreview (Exit/end of session); the preview stays off
    bool hiddenFromStream_ = false; // [Window] HideFromStream applied (WDA_EXCLUDEFROMCAPTURE confirmed)
    bool wantHiddenFromStream_ = false; // the setting; applied by ApplyDisplayAffinity() only while the window is shown
    void ApplyDisplayAffinity();
    int affinityCalls_ = 0; // SetWindowDisplayAffinity calls (the UI test checks none happens while hidden)

    // What is currently displayed.
    SessionState state_ = SessionState::Stopped;
    bool busy_ = false, live_ = false, restartNeeded_ = false;
    std::string runningFingerprint_;
    std::wstring stateText_ = L"Stopped", connectionText_, audioText_, detailText_, placeholderText_ = L"Not streaming";
    bool ndiMissing_ = false;
    bool ndiNotice_ = false; // the Stream page mentions NDI: trademark statement and ndi.video link shown
    std::wstring warningText_; // live but degraded: what is sent instead (the problem detail)
};

} // namespace link
