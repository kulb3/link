// Link
#pragma once

#include "app_audio.h"
#include "session.h"
#include "settings.h"
#include "ui_kit.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace link {

// Settings page of the Link window. Every change is saved to settings.ini immediately; the session
// picks it up on its next Start (the window offers "Restart streaming to apply" while live).
class SettingsView {
public:
    struct Callbacks {
        std::function<void()> relayout; // structure changed (routes, picker)
        std::function<void()> changed;  // a setting was saved
        std::function<void()> ndiInfo;  // the https://ndi.video/ link in the NDI attribution footer
        std::function<void(bool)> hideFromStream; // "Hide window from stream" switched (saved already)
    };

    void Create(HWND window, Callbacks callbacks, const std::wstring &settingsPath = {});
    void Destroy();
    void Reload(); // from the settings file and the Windows startup entry
    // Structural changes (routes, picker) are applied here, never inside a click handler.
    void Layout(const ui::Rect &viewport, UINT dpi, ui::Canvas &canvas);
    void Paint(ui::Canvas &canvas, const ui::Theme &theme, const ui::Widget *hover, const ui::Widget *pressed);
    std::vector<ui::Widget *> Widgets();
    void SetVisible(bool visible);
    void Scroll(float deltaDip);
    void OnEditCommand(int id, int code);
    void SetFont(HFONT font);
    const ui::Rect &Viewport() const { return viewport_; }
    std::string SavedFingerprint() const { return SessionFingerprint(config_); }

private:
    friend struct WindowTestAccess; // CLI-only compiled UI tests
    struct Label {
        ui::Rect rect;
        std::wstring text;
        ui::TextStyle style;
        int tone; // 0 primary, 1 secondary, 2 dim
        bool wrap;
    };
    struct RouteUi {
        ui::TextField name;
        std::vector<std::unique_ptr<ui::Chip>> chips;
        ui::Button addApp, remove;
        bool pickerOpen = false;
        std::vector<std::unique_ptr<ui::ListRow>> pickerRows;
        ui::TextField manual;
        ui::Button manualAdd;
        ui::Rect card{};
    };
    struct MonitorInfo {
        int width, height;
        bool primary;
        std::wstring id; // DisplayInfo::id
    };

    void BuildRoutes();                      // (re)creates the per-route controls from config_.routes
    void OpenPicker(size_t route);
    void AddApp(size_t route, std::wstring exe);
    void SaveRoutes();
    void Changed();
    std::string UniqueRouteName(std::string name, size_t except) const;
    std::string UniqueInputName(std::string name) const;
    std::string UniqueMainName(std::string name) const; // Against routes and the input source
    void BuildInputPicker();                 // device rows of the open input-device picker
    void SelectInputDevice(const std::wstring &id);
    void SaveInput();
    void AddLabel(float x, float y, float w, float h, const std::wstring &text, ui::TextStyle style, int tone,
                  bool wrap = false);

    HWND window_ = nullptr;
    Callbacks callbacks_;
    std::wstring path_;
    SessionConfig config_;
    StartupSettings startup_;
    bool launch_ = false, launchDisabledInWindows_ = false;
    std::vector<MonitorInfo> monitors_;
    int primaryIndex_ = 0;
    bool selectedDisplayMissing_ = false; // the selected display is not connected (shown, never replaced)
    std::vector<AudioAppInfo> pickerApps_;

    ui::Segmented display_, resolution_, fps_, fit_;
    ui::Toggle cursor_, desktopAudio_, launchToggle_, logonToggle_, hideToggle_;
    ui::Button addRoute_;
    ui::Link ndiLink_;
    ui::TextField name_;
    std::vector<std::unique_ptr<RouteUi>> routes_;
    // Optional input audio source (a Windows audio input device as its own NDI source).
    ui::Toggle inputToggle_;
    ui::Button inputDevice_;  // shows the selected device; opens the device picker
    ui::TextField inputName_;
    bool inputPickerOpen_ = false;
    std::vector<InputDeviceInfo> inputDevices_;
    std::vector<std::unique_ptr<ui::ListRow>> inputRows_;
    ui::Rect inputCard_{};
    HFONT font_ = nullptr;
    UINT dpi_ = 96;
    bool visible_ = false;
    int nextId_ = 3000;
    int openPicker_ = -1;       // route whose app picker is open
    bool needsRebuild_ = true;  // route controls are rebuilt on the next Layout

    ui::Rect viewport_{};
    float scroll_ = 0, contentHeight_ = 0;
    std::vector<Label> labels_;
};

} // namespace link
