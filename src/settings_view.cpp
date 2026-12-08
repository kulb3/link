// Link
#include "settings_view.h"

#include "common.h"
#include "display_identity.h"
#include "ui_common.h"

#include <algorithm>
#include <cwctype>

namespace link {

namespace {

using ui::Rect;

struct Resolution {
    int width, height;
};
constexpr Resolution kResolutions[] = {{1280, 720}, {1920, 1080}, {2560, 1440}};
constexpr int kFrameRates[] = {60, 90, 120};

constexpr float kLabelWidth = 190;
constexpr float kRowHeight = 34;
constexpr float kToggleWidth = 44;
constexpr float kMaxContentWidth = 640;

std::wstring Trim(const std::wstring &text)
{
    const size_t begin = text.find_first_not_of(L" \t");
    if (begin == std::wstring::npos)
        return {};
    return text.substr(begin, text.find_last_not_of(L" \t") - begin + 1);
}

std::wstring Lower(std::wstring text)
{
    for (auto &c : text)
        c = wchar_t(std::towlower(c));
    return text;
}

std::string Narrow(const std::wstring &text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), size, nullptr, nullptr);
    return result;
}

bool FullyInside(const Rect &inner, const Rect &outer)
{
    return inner.top >= outer.top && inner.bottom <= outer.bottom && inner.left >= outer.left && inner.right <= outer.right;
}

} // namespace

void SettingsView::Create(HWND window, Callbacks callbacks, const std::wstring &settingsPath)
{
    window_ = window;
    callbacks_ = std::move(callbacks);
    path_ = settingsPath.empty() ? SettingsPath() : settingsPath;

    resolution_.options = {L"720p", L"1080p", L"1440p"};
    resolution_.onChange = [this](int i) {
        config_.video.width = kResolutions[i].width;
        config_.video.height = kResolutions[i].height;
        SaveVideoSettings(path_, config_);
        Changed();
    };
    fps_.options = {L"60 fps", L"90 fps", L"120 fps"};
    fps_.onChange = [this](int i) {
        config_.video.fpsNum = kFrameRates[i];
        config_.video.fpsDen = 1;
        SaveVideoSettings(path_, config_);
        Changed();
    };
    fit_.options = {L"Fit", L"Stretch"};
    fit_.onChange = [this](int i) {
        config_.video.stretch = i == 1;
        SaveVideoSettings(path_, config_);
        Changed();
    };
    display_.onChange = [this](int i) {
        if (i < 0 || i >= int(monitors_.size()))
            return; // "Selected display (not connected)": nothing to change
        config_.video.displayId = monitors_[size_t(i)].id; // a display, not a position: never another one later
        config_.video.monitorIndex = -1;
        SaveVideoSettings(path_, config_);
        Changed();
    };
    cursor_.onChange = [this](bool on) {
        config_.video.cursor = on;
        SaveSetting(path_, L"Stream", L"Cursor", on ? L"1" : L"0");
        Changed();
    };
    desktopAudio_.onChange = [this](bool on) {
        config_.desktopAudio = on;
        SaveSetting(path_, L"Stream", L"DesktopAudio", on ? L"1" : L"0");
        Changed();
    };
    launchToggle_.onChange = [this](bool on) {
        SetLaunchWithWindows(on);
        launch_ = IsLaunchWithWindowsEnabled(&launchDisabledInWindows_);
        launchToggle_.on = launch_;
        logonToggle_.enabled = launch_;
        callbacks_.relayout();
    };
    logonToggle_.onChange = [this](bool on) {
        startup_.startStreamingAtLogon = on;
        SaveStartStreamingAtLogon(path_, on);
    };
    hideToggle_.onChange = [this](bool on) {
        startup_.hideWindowFromStream = on;
        SaveHideWindowFromStream(path_, on);
        if (callbacks_.hideFromStream)
            callbacks_.hideFromStream(on); // applies at once, not on the next Start
    };
    addRoute_.text = L"+   Add audio source";
    addRoute_.kind = ui::Button::Kind::Secondary;
    addRoute_.onClick = [this] {
        AudioRouteConfig route;
        route.name = UniqueRouteName("Audio Source", SIZE_MAX);
        config_.routes.push_back(route);
        SaveRoutes();
        OpenPicker(config_.routes.size() - 1);
    };
    inputToggle_.onChange = [this](bool on) {
        config_.input.enabled = on;
        if (on)
            config_.input.name = UniqueInputName(config_.input.name);
        inputName_.SetText(Widen(config_.input.name));
        inputPickerOpen_ = false;
        needsRebuild_ = true;
        SaveInput();
        callbacks_.relayout();
    };
    inputDevice_.kind = ui::Button::Kind::Secondary;
    inputDevice_.onClick = [this] {
        inputPickerOpen_ = !inputPickerOpen_;
        if (inputPickerOpen_)
            inputDevices_ = EnumerateInputDevices();
        needsRebuild_ = true;
        callbacks_.relayout();
    };
    inputName_.Create(window_, nextId_++, 60);
    inputName_.onCommit = [this](const std::wstring &text) {
        std::string name = Narrow(Trim(text));
        if (name.empty())
            name = config_.input.name; // the source always needs a name
        config_.input.name = UniqueInputName(name);
        inputName_.SetText(Widen(config_.input.name));
        SaveInput();
    };
    ndiLink_.text = kNdiInfoUrl;
    ndiLink_.onClick = [this] {
        if (callbacks_.ndiInfo)
            callbacks_.ndiInfo();
    };
    name_.Create(window_, nextId_++, 60);
    name_.onCommit = [this](const std::wstring &text) {
        const std::wstring typed = Trim(text);
        if (typed.empty()) {
            name_.SetText(Widen(config_.mainName)); // the main source always needs a name
            return;
        }
        config_.mainName = UniqueMainName(Narrow(typed)); // Never the name of a route or the input source
        const std::wstring name = Widen(config_.mainName);
        name_.SetText(name);
        SaveSetting(path_, L"Stream", L"Name", name);
        Changed();
    };
    Reload();
}

void SettingsView::Destroy()
{
    name_.Destroy();
    inputName_.Destroy();
    for (auto &route : routes_) {
        route->name.Destroy();
        route->manual.Destroy();
    }
    routes_.clear();
}

void SettingsView::Reload()
{
    LoadSettings(path_, config_, startup_);
    launch_ = IsLaunchWithWindowsEnabled(&launchDisabledInWindows_);

    monitors_.clear();
    const std::vector<DisplayInfo> displays = EnumerateDisplays();
    for (const auto &display : displays)
        monitors_.push_back({display.width, display.height, display.primary, display.id});
    primaryIndex_ = 0;
    display_.options.clear();
    for (size_t i = 0; i < monitors_.size(); ++i) {
        if (monitors_[i].primary)
            primaryIndex_ = int(i);
        display_.options.push_back(L"Display " + std::to_wstring(i + 1) + (monitors_[i].primary ? L" (main)" : L""));
    }
    // The display a session would capture now (ResolveSessionDisplay); a selected display that is not
    // connected is shown as such, never as whichever display is main at the moment.
    const std::wstring session = ResolveSessionDisplay(displays, config_.video.displayId, config_.video.monitorIndex);
    display_.selected = primaryIndex_;
    selectedDisplayMissing_ = !session.empty() && !FindDisplay(displays, session);
    for (size_t i = 0; i < monitors_.size(); ++i)
        if (monitors_[i].id == session)
            display_.selected = int(i);
    if (selectedDisplayMissing_) {
        display_.options.push_back(L"Selected display (not connected)");
        display_.selected = int(display_.options.size()) - 1;
    }

    resolution_.selected = -1;
    for (int i = 0; i < int(std::size(kResolutions)); ++i)
        if (kResolutions[i].width == config_.video.width && kResolutions[i].height == config_.video.height)
            resolution_.selected = i;
    fps_.selected = -1;
    for (int i = 0; i < int(std::size(kFrameRates)); ++i)
        if (config_.video.fpsDen == 1 && kFrameRates[i] == config_.video.fpsNum)
            fps_.selected = i;
    fit_.selected = config_.video.stretch ? 1 : 0;
    cursor_.on = config_.video.cursor;
    desktopAudio_.on = config_.desktopAudio;
    launchToggle_.on = launch_;
    logonToggle_.on = startup_.startStreamingAtLogon;
    logonToggle_.enabled = launch_;
    hideToggle_.on = startup_.hideWindowFromStream;
    name_.SetText(Widen(config_.mainName));
    inputToggle_.on = config_.input.enabled;
    inputName_.SetText(Widen(config_.input.name));
    SelectInputDevice(config_.input.deviceId); // label only; nothing is saved
    inputPickerOpen_ = false;
    openPicker_ = -1;
    needsRebuild_ = true;
}

void SettingsView::SelectInputDevice(const std::wstring &id)
{
    if (id.empty()) {
        inputDevice_.text = L"Default input device";
        return;
    }
    const std::wstring name = InputDeviceName(id);
    inputDevice_.text = name.empty() ? L"Selected device (not connected)" : name;
}

void SettingsView::BuildInputPicker()
{
    inputRows_.clear();
    if (!inputPickerOpen_)
        return;
    auto add = [this](const std::wstring &text, const std::wstring &tag, const std::wstring &id) {
        auto row = std::make_unique<ui::ListRow>();
        row->text = text;
        row->tag = tag;
        row->onClick = [this, id] {
            config_.input.deviceId = id;
            SelectInputDevice(id);
            inputPickerOpen_ = false;
            needsRebuild_ = true;
            SaveInput();
            callbacks_.relayout();
        };
        inputRows_.push_back(std::move(row));
    };
    add(L"Default input device", config_.input.deviceId.empty() ? L"Selected" : L"", L"");
    for (const auto &device : inputDevices_)
        add(device.name, device.id == config_.input.deviceId ? L"Selected" : L"", device.id);
}

void SettingsView::SaveInput()
{
    SaveInputAudio(path_, config_.input);
    Changed();
}

std::string SettingsView::UniqueInputName(std::string name) const
{
    auto taken = [&](const std::string &candidate) {
        const std::wstring lower = Lower(Widen(candidate));
        if (lower == Lower(Widen(config_.mainName)))
            return true;
        for (const auto &route : config_.routes)
            if (Lower(Widen(route.name)) == lower)
                return true;
        return false;
    };
    if (!taken(name))
        return name;
    for (int n = 2;; ++n)
        if (!taken(name + " " + std::to_string(n)))
            return name + " " + std::to_string(n);
}

void SettingsView::BuildRoutes()
{
    for (auto &route : routes_) {
        route->name.Destroy();
        route->manual.Destroy();
    }
    routes_.clear();
    for (size_t i = 0; i < config_.routes.size(); ++i) {
        auto route = std::make_unique<RouteUi>();
        route->name.Create(window_, nextId_++, 40);
        route->name.SetFont(font_);
        route->name.SetText(Widen(config_.routes[i].name));
        route->name.onCommit = [this, i](const std::wstring &text) {
            std::string name = SanitizeRouteName(Narrow(Trim(text))); // '=' and ',' would split the saved line
            if (name.empty())
                name = config_.routes[i].name;
            name = UniqueRouteName(name, i);
            config_.routes[i].name = name;
            routes_[i]->name.SetText(Widen(name));
            SaveRoutes();
            Changed();
        };
        const auto &apps = config_.routes[i].executables;
        for (size_t a = 0; a < apps.size(); ++a) {
            auto chip = std::make_unique<ui::Chip>();
            chip->text = apps[a];
            chip->onRemove = [this, i, a] {
                auto &exes = config_.routes[i].executables;
                if (a < exes.size())
                    exes.erase(exes.begin() + a);
                SaveRoutes();
                Changed();
                needsRebuild_ = true; // rebuilt outside of this click
                callbacks_.relayout();
            };
            route->chips.push_back(std::move(chip));
        }
        route->addApp.text = L"+  Add app";
        route->addApp.kind = ui::Button::Kind::Secondary;
        route->addApp.onClick = [this, i] {
            if (openPicker_ == int(i)) {
                openPicker_ = -1;
                needsRebuild_ = true;
                callbacks_.relayout();
            } else {
                OpenPicker(i);
            }
        };
        route->remove.text = L"Remove";
        route->remove.kind = ui::Button::Kind::Subtle;
        route->remove.onClick = [this, i] {
            if (i < config_.routes.size())
                config_.routes.erase(config_.routes.begin() + i);
            openPicker_ = -1;
            SaveRoutes();
            Changed();
            needsRebuild_ = true;
            callbacks_.relayout();
        };
        route->pickerOpen = openPicker_ == int(i);
        if (route->pickerOpen) {
            for (const auto &app : pickerApps_) {
                bool alreadyAdded = false;
                for (const auto &exe : apps)
                    alreadyAdded |= Lower(exe) == Lower(app.exe);
                if (alreadyAdded)
                    continue;
                auto row = std::make_unique<ui::ListRow>();
                row->text = app.exe;
                row->tag = app.active ? L"Playing" : L"";
                row->onClick = [this, i, exe = app.exe] { AddApp(i, exe); };
                route->pickerRows.push_back(std::move(row));
            }
            route->manual.Create(window_, nextId_++, 80);
            route->manual.SetFont(font_);
            route->manual.onCommit = [this, i](const std::wstring &text) {
                if (!Trim(text).empty())
                    AddApp(i, text);
            };
            route->manualAdd.text = L"Add";
            route->manualAdd.kind = ui::Button::Kind::Secondary;
            route->manualAdd.onClick = [this, i] { AddApp(i, routes_[i]->manual.Text()); };
        }
        routes_.push_back(std::move(route));
    }
}

void SettingsView::OpenPicker(size_t route)
{
    pickerApps_ = EnumerateAudioApplications(); // apps with audio open right now, playing first
    openPicker_ = int(route);
    needsRebuild_ = true;
    callbacks_.relayout();
}

void SettingsView::AddApp(size_t route, std::wstring exe)
{
    exe = Trim(exe);
    if (route >= config_.routes.size() || !IsValidRouteExecutable(exe)) // ',' and '=' would split the saved line
        return;
    if (exe.size() < 4 || Lower(exe.substr(exe.size() - 4)) != L".exe")
        exe += L".exe";
    auto &apps = config_.routes[route].executables;
    for (const auto &existing : apps)
        if (Lower(existing) == Lower(exe))
            return;
    apps.push_back(exe);
    openPicker_ = -1;
    SaveRoutes();
    Changed();
    needsRebuild_ = true;
    callbacks_.relayout();
}

void SettingsView::SaveRoutes() { SaveAudioRoutes(path_, config_.routes); }

void SettingsView::Changed()
{
    if (callbacks_.changed)
        callbacks_.changed();
}

std::string SettingsView::UniqueMainName(std::string name) const
{
    auto taken = [&](const std::string &candidate) {
        const std::wstring lower = Lower(Widen(candidate));
        if (config_.input.enabled && lower == Lower(Widen(config_.input.name)))
            return true;
        for (const auto &route : config_.routes)
            if (Lower(Widen(route.name)) == lower)
                return true;
        return false;
    };
    if (!taken(name))
        return name;
    for (int n = 2;; ++n)
        if (!taken(name + " " + std::to_string(n)))
            return name + " " + std::to_string(n);
}

std::string SettingsView::UniqueRouteName(std::string name, size_t except) const
{
    auto taken = [&](const std::string &candidate) {
        const std::wstring lower = Lower(Widen(candidate));
        if (lower == Lower(Widen(config_.mainName)))
            return true;
        if (config_.input.enabled && lower == Lower(Widen(config_.input.name)))
            return true;
        for (size_t i = 0; i < config_.routes.size(); ++i)
            if (i != except && Lower(Widen(config_.routes[i].name)) == lower)
                return true;
        return false;
    };
    if (!taken(name))
        return name;
    for (int n = 2;; ++n)
        if (!taken(name + " " + std::to_string(n)))
            return name + " " + std::to_string(n);
}

void SettingsView::AddLabel(float x, float y, float w, float h, const std::wstring &text, ui::TextStyle style, int tone,
                            bool wrap)
{
    labels_.push_back({Rect{x, y, x + w, y + h}, text, style, tone, wrap});
}

void SettingsView::Layout(const ui::Rect &viewport, UINT dpi, ui::Canvas &canvas)
{
    viewport_ = viewport;
    dpi_ = dpi;
    if (needsRebuild_) {
        needsRebuild_ = false;
        BuildRoutes();
        BuildInputPicker();
    }
    labels_.clear();
    const float width = std::min(ui::Width(viewport) - 48.0f, kMaxContentWidth);
    const float left = viewport.left + 24, right = left + width, control = left + kLabelWidth;
    float y = viewport.top + 20 - scroll_;
    using ui::TextStyle;

    auto section = [&](const wchar_t *title) {
        AddLabel(left, y, width, 18, title, TextStyle::Section, 2);
        y += 30;
    };
    auto rowLabel = [&](const wchar_t *text) { AddLabel(left, y, kLabelWidth - 12, kRowHeight, text, TextStyle::Body, 0); };
    auto caption = [&](const wchar_t *text, float x) {
        AddLabel(x, y, right - x, 18, text, TextStyle::Caption, 2);
        y += 20;
    };
    auto toggleRow = [&](const wchar_t *label, ui::Toggle &toggle) {
        rowLabel(label);
        toggle.rect = {right - kToggleWidth, y, right, y + kRowHeight};
        y += kRowHeight + 2;
    };

    section(L"VIDEO");
    rowLabel(L"Display");
    if (monitors_.size() > 1 || selectedDisplayMissing_) {
        display_.visible = true;
        display_.rect = {control, y, right, y + kRowHeight};
    } else {
        display_.visible = false;
        const std::wstring text = monitors_.empty() ? L"Main display"
                                                    : L"Main display \x00B7 " + std::to_wstring(monitors_[0].width) +
                                                          L"\x00D7" + std::to_wstring(monitors_[0].height);
        AddLabel(control, y, right - control, kRowHeight, text, TextStyle::Body, 1);
    }
    y += kRowHeight + 14;
    rowLabel(L"Resolution");
    resolution_.rect = {control, y, right, y + kRowHeight};
    y += kRowHeight + 14;
    rowLabel(L"Frame rate");
    fps_.rect = {control, y, right, y + kRowHeight};
    y += kRowHeight + 6;
    caption(L"Match the frame rate your Streaming PC outputs.", control);
    y += 8;
    rowLabel(L"Picture");
    fit_.rect = {control, y, right, y + kRowHeight};
    y += kRowHeight + 6;
    caption(L"Fit keeps the aspect ratio with black bars (for example 4:3).", control);
    y += 8;
    toggleRow(L"Mouse cursor", cursor_);
    caption(L"Shows the mouse pointer in the picture.", left);
    y += 22;

    section(L"AUDIO");
    toggleRow(L"Desktop audio", desktopAudio_);
    caption(L"All desktop audio is sent with the main source.", left);
    y += 14;
    AddLabel(left, y, width, 22, L"App audio sources", TextStyle::BodyStrong, 0);
    y += 24;
    AddLabel(left, y, width, 18, L"Each is a separate audio-only NDI® source with only the apps you choose.",
             TextStyle::Caption, 2);
    y += 28;
    for (size_t i = 0; i < routes_.size(); ++i) {
        RouteUi &route = *routes_[i];
        const float top = y, innerLeft = left + 14, innerRight = right - 14;
        float cy = top + 14;
        route.name.rect = {innerLeft, cy, std::min(innerRight - 110, innerLeft + 280), cy + kRowHeight};
        route.remove.rect = {innerRight - 90, cy, innerRight, cy + kRowHeight};
        cy += kRowHeight + 12;
        float x = innerLeft;
        for (auto &chip : route.chips) {
            const float w = std::min(innerRight - innerLeft, canvas.TextWidth(chip->text, TextStyle::Body) + 46);
            if (x + w > innerRight && x > innerLeft) {
                x = innerLeft;
                cy += 38;
            }
            chip->rect = {x, cy, x + w, cy + 30};
            x += w + 8;
        }
        const float addWidth = 118;
        if (x + addWidth > innerRight && x > innerLeft) {
            x = innerLeft;
            cy += 38;
        }
        route.addApp.rect = {x, cy - 2, x + addWidth, cy + 32};
        if (route.chips.empty())
            AddLabel(x + addWidth + 12, cy, innerRight - x - addWidth - 12, 30, L"No apps yet", TextStyle::Caption, 2);
        cy += 32 + 12;
        if (route.pickerOpen) {
            AddLabel(innerLeft, cy, innerRight - innerLeft, 18, L"Apps with audio open now", TextStyle::Caption, 2);
            cy += 22;
            for (auto &row : route.pickerRows) {
                row->rect = {innerLeft - 4, cy, innerRight + 4, cy + 32};
                cy += 32;
            }
            if (route.pickerRows.empty()) {
                AddLabel(innerLeft, cy, innerRight - innerLeft, 22, L"No other apps have audio open right now.",
                         TextStyle::Body, 1);
                cy += 26;
            }
            cy += 8;
            AddLabel(innerLeft, cy, innerRight - innerLeft, 18, L"Or type the app's program name (for example discord.exe)",
                     TextStyle::Caption, 2);
            cy += 22;
            route.manual.rect = {innerLeft, cy, innerRight - 86, cy + kRowHeight};
            route.manualAdd.rect = {innerRight - 76, cy, innerRight, cy + kRowHeight};
            cy += kRowHeight + 14;
        }
        route.card = {left, top, right, cy};
        y = cy + 12;
    }
    addRoute_.rect = {left, y, left + 200, y + kRowHeight};
    y += kRowHeight + 22;

    // Optional input audio source: a Windows audio input device as its own NDI source.
    AddLabel(left, y, width, 22, L"Input device source", TextStyle::BodyStrong, 0);
    y += 24;
    AddLabel(left, y, width, 18, L"Sends a microphone, line-in or other audio input on this PC as its own audio-only source.",
             TextStyle::Caption, 2);
    y += 24;
    toggleRow(L"Send input device", inputToggle_);
    if (config_.input.enabled) {
        const float top = y, innerLeft = left + 14, innerRight = right - 14;
        float cy = top + 14;
        AddLabel(innerLeft, cy, kLabelWidth - 26, kRowHeight, L"Device", TextStyle::Body, 0);
        inputDevice_.rect = {control, cy, innerRight, cy + kRowHeight};
        cy += kRowHeight + 8;
        if (inputPickerOpen_) {
            for (auto &row : inputRows_) {
                row->rect = {control - 4, cy, innerRight + 4, cy + 32};
                cy += 32;
            }
            if (inputDevices_.empty()) {
                AddLabel(control, cy, innerRight - control, 22, L"No other input devices are active right now.",
                         TextStyle::Body, 1);
                cy += 26;
            }
            cy += 8;
        }
        AddLabel(innerLeft, cy, kLabelWidth - 26, kRowHeight, L"Source name", TextStyle::Body, 0);
        inputName_.rect = {control, cy, innerRight, cy + kRowHeight};
        cy += kRowHeight + 6;
        AddLabel(control, cy, innerRight - control, 18, L"Leave off if the input is connected to the Streaming PC.",
                 TextStyle::Caption, 2);
        cy += 20 + 12;
        inputCard_ = {left, top, right, cy};
        y = cy + 12;
    } else {
        inputCard_ = {};
    }
    y += 16;

    section(L"GENERAL");
    rowLabel(L"Source name");
    name_.rect = {control, y, right, y + kRowHeight};
    y += kRowHeight + 6;
    caption(L"How the main source appears on your Streaming PC.", control);
    y += 10;
    toggleRow(L"Launch with Windows", launchToggle_);
    if (launchDisabledInWindows_)
        caption(L"Turned off in Windows Startup apps; turn it on there to launch with Windows.", left);
    y += 8;
    toggleRow(L"Start streaming at logon", logonToggle_);
    caption(L"Only when Link starts with Windows.", left);
    y += 8;
    toggleRow(L"Hide window from stream", hideToggle_);
    caption(L"Keeps this window out of screen capture. Applies at once.", left);
    y += 24;
    AddLabel(left, y, width, 18, L"Changes are saved automatically and apply the next time streaming starts.",
             TextStyle::Caption, 2);
    y += 36;

    section(L"NETWORK");
    AddLabel(left, y, width, 54, kNdiNetworkNotice, TextStyle::Caption, 1, true); // up to three wrapped lines
    y += 60;

    // NDI attribution footnote for this page (NDI SDK documentation, Licensing).
    AddLabel(left, y, width, 18, kNdiTrademarkNotice, TextStyle::Caption, 2);
    y += 20;
    ndiLink_.rect = {left, y, std::min(right, left + canvas.TextWidth(ndiLink_.text, TextStyle::Caption) + 2), y + 18};
    y += 36;

    contentHeight_ = y + scroll_ - viewport.top;
    const float maxScroll = std::max(0.0f, contentHeight_ - ui::Height(viewport));
    if (scroll_ > maxScroll) { // content shrank: settle and lay out again
        scroll_ = maxScroll;
        Layout(viewport, dpi, canvas);
        return;
    }

    // Native text fields: shown only when fully inside the viewport (they are not clipped by Direct2D).
    auto place = [&](ui::TextField &field, bool active) {
        field.Place(field.rect, dpi_, visible_ && active && FullyInside(field.rect, viewport_));
    };
    place(name_, true);
    place(inputName_, config_.input.enabled);
    for (auto &route : routes_) {
        place(route->name, true);
        place(route->manual, route->pickerOpen);
    }
}

void SettingsView::Paint(ui::Canvas &canvas, const ui::Theme &theme, const ui::Widget *hover, const ui::Widget *pressed)
{
    canvas.PushClip(viewport_);
    for (auto &route : routes_) {
        canvas.Fill(route->card, theme.surface, theme.radius);
        canvas.Stroke(route->card, theme.hairline, theme.radius);
    }
    if (config_.input.enabled) {
        canvas.Fill(inputCard_, theme.surface, theme.radius);
        canvas.Stroke(inputCard_, theme.hairline, theme.radius);
    }
    for (const auto &label : labels_) {
        const ui::Color color = label.tone == 0 ? theme.text : label.tone == 1 ? theme.textSecondary : theme.textDim;
        canvas.Text(label.text, label.rect, label.style, color, DWRITE_TEXT_ALIGNMENT_LEADING, label.wrap);
    }
    auto frame = [&](const ui::TextField &field) { // the native control sits inside this frame
        canvas.Fill(field.rect, theme.field, theme.radius);
        canvas.Stroke(field.rect, field.HasFocus() ? theme.text : theme.controlBorder, theme.radius);
        if (!FullyInside(field.rect, viewport_) || !visible_) // control hidden while partly scrolled out
            canvas.Text(field.Text(), ui::Rect{field.rect.left + 10, field.rect.top, field.rect.right - 10, field.rect.bottom},
                        ui::TextStyle::Body, theme.text);
    };
    frame(name_);
    if (config_.input.enabled)
        frame(inputName_);
    for (auto &route : routes_) {
        frame(route->name);
        if (route->pickerOpen)
            frame(route->manual);
    }
    for (ui::Widget *widget : Widgets())
        widget->Paint(canvas, theme, widget == hover, widget == pressed);

    const float viewHeight = ui::Height(viewport_);
    if (contentHeight_ > viewHeight + 1) {
        const float thumb = std::max(40.0f, viewHeight * viewHeight / contentHeight_);
        const float top = viewport_.top + (viewHeight - thumb) * (scroll_ / (contentHeight_ - viewHeight));
        canvas.Fill(ui::Rect{viewport_.right - 7, top + 2, viewport_.right - 3, top + thumb - 2}, theme.scrollThumb, 2);
    }
    canvas.PopClip();
}

std::vector<ui::Widget *> SettingsView::Widgets()
{
    std::vector<ui::Widget *> widgets;
    if (display_.visible)
        widgets.push_back(&display_);
    widgets.insert(widgets.end(), {&resolution_, &fps_, &fit_, &cursor_, &desktopAudio_});
    for (auto &route : routes_) {
        for (auto &chip : route->chips)
            widgets.push_back(chip.get());
        widgets.push_back(&route->addApp);
        widgets.push_back(&route->remove);
        if (route->pickerOpen) {
            for (auto &row : route->pickerRows)
                widgets.push_back(row.get());
            widgets.push_back(&route->manualAdd);
        }
    }
    widgets.push_back(&addRoute_);
    widgets.push_back(&inputToggle_);
    if (config_.input.enabled) {
        widgets.push_back(&inputDevice_);
        for (auto &row : inputRows_)
            widgets.push_back(row.get());
    }
    widgets.insert(widgets.end(), {&launchToggle_, &logonToggle_, &hideToggle_, &ndiLink_});
    return widgets;
}

void SettingsView::SetVisible(bool visible)
{
    visible_ = visible;
    if (!visible) {
        for (ui::TextField *field : {&name_, &inputName_})
            ShowWindow(field->Hwnd(), SW_HIDE);
        for (auto &route : routes_) {
            ShowWindow(route->name.Hwnd(), SW_HIDE);
            if (route->manual.Hwnd())
                ShowWindow(route->manual.Hwnd(), SW_HIDE);
        }
    }
}

void SettingsView::Scroll(float deltaDip)
{
    const float maxScroll = std::max(0.0f, contentHeight_ - ui::Height(viewport_));
    const float next = std::clamp(scroll_ + deltaDip, 0.0f, maxScroll);
    if (next == scroll_)
        return;
    scroll_ = next;
    callbacks_.relayout();
}

void SettingsView::OnEditCommand(int id, int code)
{
    if (code != EN_KILLFOCUS && code != EN_SETFOCUS)
        return;
    std::vector<ui::TextField *> fields{&name_, &inputName_};
    for (auto &route : routes_) {
        fields.push_back(&route->name);
        fields.push_back(&route->manual);
    }
    for (ui::TextField *field : fields) {
        if (field->Id() != id)
            continue;
        if (code == EN_KILLFOCUS)
            field->Commit();
        callbacks_.relayout(); // repaint the focus ring
    }
}

void SettingsView::SetFont(HFONT font)
{
    font_ = font;
    name_.SetFont(font);
    inputName_.SetFont(font);
    for (auto &route : routes_) {
        route->name.SetFont(font);
        route->manual.SetFont(font);
    }
}

} // namespace link
