// Link
//
// Tray-first host: launches with Windows, sits quietly in the notification area, and starts/stops
// streaming with one click. "Open Link" shows the status window with the live preview;
// closing that window only hides it.
//
// Command line: --autostart (launched with Windows), --start, --stop, --toggle, --show, --exit
// (all but --autostart are forwarded to a running instance).
#include "about_links.h"
#include "common.h"
#include "ndi_sender.h"
#include "preview_host.h"
#include "session.h"
#include "settings.h"
#include "status_window.h"
#include "tray_lifecycle.h"
#include "ui_common.h"
#include "version.h"

#include <shellapi.h>
#include <windowsx.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <string>
#include <thread>

#include <winrt/base.h>

namespace {

using namespace link;

// The single-instance rule and command forwarding; the installer waits on the same mutex and window class.
// The suffix is the installer's AppId, so these names are Link's own.
constexpr wchar_t kWindowClass[] = L"Link.Tray.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4";
constexpr wchar_t kInstanceMutex[] = L"Local\\Link.Instance.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4";
// A second instance forwards its command line through this registered message, sent synchronously with its
// own process ID; the running instance honours it only from a process running the same executable. A plain
// WM_COMMAND to the tray window is never honoured (menu commands come back through TPM_RETURNCMD).
constexpr wchar_t kForwardedCommandMessage[] = L"Link.ForwardedCommand.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4";
constexpr wchar_t kBorderlessSettingsUri[] = L"ms-settings:privacy-graphicscapturewithoutborder";
constexpr UINT kTrayId = 1;
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_SESSION_CHANGED = WM_APP + 2;
constexpr UINT WM_ALREADY_RUNNING = WM_APP + 3;
constexpr UINT WM_FORWARDED_ACCEPTED = WM_APP + 7; // wParam: a verified forwarded command (runs after the sender was answered)
constexpr UINT_PTR kStatusTimer = 1;

enum : UINT {
    kCmdToggle = 100,
    kCmdStart,
    kCmdStop,
    kCmdLaunchWithWindows,
    kCmdStartAtLogon,
    kCmdOpenSettings,
    kCmdOpenLogs,
    kCmdExit,
    kCmdStatus,
    kCmdShow,
    kCmdSettings,
    kCmdAboutVersion,
    kCmdAboutCredit,
    kCmdAboutNdi,
    kCmdAboutNotices,
};

// Start/Stop run on one MTA worker thread so the UI thread never waits for capture or NDI setup.
class Controller {
public:
    enum class Command { Start, Stop, Restart, Quit };

    Controller(HWND notify, PreviewHost *preview) : notify_(notify), preview_(preview), thread_([this] { Run(); }) {}
    ~Controller()
    {
        Post(Command::Quit);
        thread_.join();
    }
    void Post(Command command)
    {
        {
            std::lock_guard lock(mutex_);
            if (command == Command::Quit) {
                // Nothing queued runs after Quit, least of all a Start during Exit or WM_ENDSESSION.
                quitting_ = true;
                queue_.clear();
                queue_.push_front(command);
            } else if (quitting_) {
                return;
            } else {
                queue_.push_back(command);
            }
        }
        wake_.notify_one();
    }
    bool Busy()
    {
        std::lock_guard lock(mutex_);
        return busy_ || !queue_.empty();
    }
    SessionStatus Status() { return session_.Status(); }
    std::string RunningFingerprint() // settings the live session was started with ("" when not live)
    {
        std::lock_guard lock(mutex_);
        return runningFingerprint_;
    }

private:
    bool Quitting()
    {
        std::lock_guard lock(mutex_);
        return quitting_;
    }
    void StartSession()
    {
        SessionConfig config;
        StartupSettings startup;
        LoadSettings(SettingsPath(), config, startup); // re-read: saved changes apply on the next start
        if (MigrateLegacyDisplay(config, EnumerateDisplays())) {
            SaveVideoSettings(SettingsPath(), config);
            Logf("Settings: display from 0.4.1 (position) saved as that display's identity");
        }
        const std::string fingerprint = SessionFingerprint(config);
        config.preview = preview_;
        if (Quitting()) { // Quit arrived while this command was being prepared
            Logf("Tray: start skipped: exiting");
            return;
        }
        if (session_.Start(config)) {
            std::lock_guard lock(mutex_);
            runningFingerprint_ = fingerprint;
        }
    }
    void StopSession()
    {
        session_.Stop();
        std::lock_guard lock(mutex_);
        runningFingerprint_.clear();
    }

    void Run()
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        SetThreadDescription(GetCurrentThread(), L"link-controller");
        for (bool quit = false; !quit;) {
            Command command;
            bool quitting = false;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return !queue_.empty(); });
                command = queue_.front();
                queue_.pop_front();
                busy_ = true;
                quitting = quitting_;
            }
            PostMessageW(notify_, WM_SESSION_CHANGED, 0, 0); // show "Starting…/Stopping…"
            if (command == Command::Start && !session_.Live() && !quitting) {
                StartSession();
            } else if (command == Command::Stop && session_.Live()) {
                StopSession();
                LogProcessResources("after stop");
            } else if (command == Command::Restart && session_.Live()) {
                Logf("Tray: restarting the stream to apply saved settings");
                StopSession();
                StartSession();
            } else if (command == Command::Quit) {
                StopSession();
                quit = true;
            }
            {
                std::lock_guard lock(mutex_);
                busy_ = false;
            }
            PostMessageW(notify_, WM_SESSION_CHANGED, 0, 0);
        }
        winrt::uninit_apartment();
    }

    HWND notify_;
    PreviewHost *preview_;
    StreamingSession session_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Command> queue_;
    bool busy_ = false;
    bool quitting_ = false; // Quit posted: no Start runs any more
    std::string runningFingerprint_;
    std::thread thread_; // last: starts after every other member exists
};

struct TrayState {
    HWND window = nullptr;
    UINT taskbarCreated = 0;
    UINT forwardedCommand = 0;    // RegisterWindowMessage(kForwardedCommandMessage)
    bool cliStartPending = false; // a Start requested from the command line: notified once the stream is live
    std::deque<UINT> verifiedForwarded; // forwarded commands whose sender was verified, waiting to run
    PreviewHost preview;
    StatusWindow statusWindow;
    std::unique_ptr<Controller> controller;
    StateIcons icons;
    HICON shownIcon = nullptr;
    std::wstring shownTip;
    SessionError notifiedError = SessionError::None;
    SessionState lastState = SessionState::Stopped;
    ULONGLONG lastToggle = 0;
} g;

void AddTrayIcon()
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g.window;
    data.uID = kTrayId;
    data.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    data.uCallbackMessage = WM_TRAY;
    data.hIcon = g.shownIcon ? g.shownIcon : g.icons.stopped;
    wcsncpy_s(data.szTip, g.shownTip.empty() ? L"Link - Stopped" : g.shownTip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_ADD, &data);
    data.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &data);
}

void RemoveTrayIcon()
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g.window;
    data.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &data);
}

void ShowNotification(const std::wstring &title, const std::wstring &text, DWORD flags)
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g.window;
    data.uID = kTrayId;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = flags;
    wcsncpy_s(data.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(data.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

std::wstring StatusLine(const SessionStatus &status, bool busy)
{
    if (busy)
        return L"Working...";
    switch (status.state) {
    case SessionState::Live:
        return (status.problem.empty() ? L"Live - " : L"Live, " + Widen(status.problem) + L" - ") +
               Widen(status.summary) + L" - receivers: " + std::to_wstring(status.mainConnections);
    case SessionState::Failed:
        return L"Problem: " + Widen(status.message);
    default:
        return L"Stopped";
    }
}

void RefreshTray()
{
    if (!g.controller)
        return;
    const SessionStatus status = g.controller->Status();
    const bool busy = g.controller->Busy();
    g.statusWindow.Update(status, busy, g.controller->RunningFingerprint());
    const bool live = status.state == SessionState::Live;
    HICON icon = live ? g.icons.live : status.state == SessionState::Failed ? g.icons.problem : g.icons.stopped;
    std::wstring tip = L"Link - " + StatusLine(status, busy);
    if (tip.size() > 127)
        tip = tip.substr(0, 124) + L"...";
    if (icon == g.shownIcon && tip == g.shownTip)
        return;
    g.shownIcon = icon;
    g.shownTip = tip;
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g.window;
    data.uID = kTrayId;
    data.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.hIcon = icon;
    wcsncpy_s(data.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void OnSessionChanged()
{
    if (!g.controller)
        return; // late message during shutdown
    RefreshTray();
    const SessionStatus status = g.controller->Status();
    if (g.cliStartPending && !g.controller->Busy()) {
        // A Start that did not come from the window or the tray icon is announced, so the user notices.
        const bool live = status.state == SessionState::Live;
        if (live && g.lastState != SessionState::Live)
            ShowNotification(L"Link is streaming",
                             L"Streaming was started from the command line, not from the Link window or tray icon.", NIIF_INFO);
        g.cliStartPending = false;
    }
    if (status.state == SessionState::Failed && !g.controller->Busy()) {
        if (g.notifiedError != status.error || g.lastState != SessionState::Failed) {
            std::wstring text = Widen(status.message);
            if (status.error == SessionError::BorderlessDenied)
                text += L" Click here to open the setting.";
            ShowNotification(L"Link could not start", text, NIIF_WARNING);
            g.notifiedError = status.error;
        }
    } else if (status.state != SessionState::Failed) {
        g.notifiedError = SessionError::None;
    }
    g.lastState = status.state;
}

void Toggle(const char *source)
{
    // One action per click: ignore bursts (e.g. double clicks) and clicks while starting/stopping.
    const ULONGLONG now = GetTickCount64();
    if (!g.controller || g.controller->Busy() || now - g.lastToggle < 600)
        return;
    g.lastToggle = now;
    const bool live = g.controller->Status().state == SessionState::Live;
    Logf("Tray: %s requested (%s)", live ? "stop" : "start", source);
    g.controller->Post(live ? Controller::Command::Stop : Controller::Command::Start);
    RefreshTray();
}

void OnCommand(UINT id);

void ShowMenu(POINT at)
{
    if (!g.controller)
        return;
    const SessionStatus status = g.controller->Status();
    const bool busy = g.controller->Busy();
    const bool live = status.state == SessionState::Live;
    bool disabledInWindows = false;
    const bool launch = IsLaunchWithWindowsEnabled(&disabledInWindows);
    SessionConfig config;
    StartupSettings startup;
    LoadSettings(SettingsPath(), config, startup);

    std::wstring statusText = StatusLine(status, busy);
    if (statusText.size() > 90)
        statusText = statusText.substr(0, 87) + L"...";
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kCmdShow, L"Open Link");
    AppendMenuW(menu, MF_STRING, kCmdSettings, L"Settings\x2026");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | MF_GRAYED, kCmdStatus, statusText.c_str());
    AppendMenuW(menu, MF_STRING | (busy ? MF_GRAYED : 0), kCmdToggle, live ? L"Stop streaming" : L"Start streaming");
    SetMenuDefaultItem(menu, kCmdToggle, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (launch ? MF_CHECKED : 0), kCmdLaunchWithWindows,
                disabledInWindows ? L"Launch with Windows (turned off in Windows Startup apps)" : L"Launch with Windows");
    AppendMenuW(menu, MF_STRING | (startup.startStreamingAtLogon ? MF_CHECKED : 0) | (launch ? 0 : MF_GRAYED),
                kCmdStartAtLogon, L"Start streaming at logon");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    // Every user setting is in the Settings page; the raw file (with the troubleshooting-only [Advanced]
    // keys) is offered only when Shift is held while opening the menu.
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) // the tray thread has no keyboard input of its own
        AppendMenuW(menu, MF_STRING, kCmdOpenSettings, L"Open settings file");
    AppendMenuW(menu, MF_STRING, kCmdOpenLogs, L"Open log folder");
    HMENU about = CreatePopupMenu();
    AppendMenuW(about, MF_STRING | MF_GRAYED, kCmdAboutVersion, L"Link " LINK_VERSION);
    AppendMenuW(about, MF_STRING | MF_GRAYED, kCmdAboutCredit, kAboutCredit);
    AppendMenuW(about, MF_STRING | MF_GRAYED, kCmdAboutNdi, kNdiTrademarkNotice); // NDI SDK documentation, Licensing
    AppendMenuW(about, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(about, MF_STRING, kCmdAboutNotices, L"Third-party notices");
    AppendMenuW(menu, MF_POPUP, UINT_PTR(about), L"About Link");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"Exit");

    SetForegroundWindow(g.window); // required so the menu closes when clicking elsewhere
    const UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    // TPM_RETURNCMD: the choice comes back here instead of as a WM_COMMAND, which the tray window ignores.
    const UINT chosen = UINT(TrackPopupMenuEx(menu, align | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD, at.x, at.y,
                                              g.window, nullptr));
    PostMessageW(g.window, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (chosen)
        OnCommand(chosen);
}

// A forwarded command is honoured only while its sender is a process running this same executable (the
// sender waits in SendMessageTimeout, so it is still alive when checked).
bool FromOwnExecutable(DWORD pid)
{
    if (!pid || pid == GetCurrentProcessId())
        return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;
    wchar_t sender[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    const bool ok = QueryFullProcessImageNameW(process, 0, sender, &size) != 0;
    CloseHandle(process);
    wchar_t own[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, own, MAX_PATH);
    return ok && _wcsicmp(sender, own) == 0;
}

// The THIRD-PARTY-NOTICES.txt installed next to Link.exe (about_links.h).
void OpenInstalledNotices()
{
    wchar_t module[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
    std::wstring path(module, length);
    path = path.substr(0, path.find_last_of(L'\\') + 1) + kInstalledNoticesFile;
    if (length && length < MAX_PATH && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        Logf("Tray: About: opening the installed third-party notices");
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else {
        Logf("Tray: About: no %ls next to the executable", kInstalledNoticesFile);
    }
}

void OnCommand(UINT id)
{
    if (id == kCmdExit) { // always honoured, also after a shutdown left no controller
        DestroyWindow(g.window);
        return;
    }
    if (id == kCmdAboutNotices) { // needs no controller either
        OpenInstalledNotices();
        return;
    }
    if (!g.controller)
        return;
    switch (id) {
    case kCmdToggle:
        Toggle(g.cliStartPending ? "command line" : "menu");
        break;
    case kCmdStart: // command line only (--start forwarded to the running instance)
        Logf("Tray: start requested (command line)");
        if (g.controller->Status().state != SessionState::Live)
            g.controller->Post(Controller::Command::Start);
        break;
    case kCmdStop:
        Logf("Tray: stop requested (command line)");
        g.controller->Post(Controller::Command::Stop);
        break;
    case kCmdShow:
        g.statusWindow.Show();
        break;
    case kCmdSettings:
        g.statusWindow.ShowSettings();
        break;
    case kCmdLaunchWithWindows:
        SetLaunchWithWindows(!IsLaunchWithWindowsEnabled());
        break;
    case kCmdStartAtLogon: {
        SessionConfig config;
        StartupSettings startup;
        LoadSettings(SettingsPath(), config, startup);
        SaveStartStreamingAtLogon(SettingsPath(), !startup.startStreamingAtLogon);
        Logf("Settings: start streaming at logon %s", startup.startStreamingAtLogon ? "off" : "on");
        break;
    }
    case kCmdOpenSettings:
        ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + SettingsPath() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        break;
    case kCmdOpenLogs:
        ShellExecuteW(nullptr, L"open", LogDirectory().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    RefreshTray();
}

void Shutdown(const char *reason)
{
    if (!g.controller)
        return;
    Logf("Tray: shutting down (%s)", reason);
    g.statusWindow.DetachPreview(1000); // the video thread lets go of the preview window before it is joined
    g.controller.reset(); // stops the session (and the preview) first: all NDI sources are removed
    g.statusWindow.Destroy();
    RemoveTrayIcon();
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == g.taskbarCreated && g.taskbarCreated) {
        AddTrayIcon(); // Explorer restarted
        return 0;
    }
    if (message == g.forwardedCommand && g.forwardedCommand) { // the sender is checked while it waits
        const UINT id = UINT(wParam);
        const DWORD sender = DWORD(lParam);
        if (FromOwnExecutable(sender)) {
            g.verifiedForwarded.push_back(id); // WM_FORWARDED_ACCEPTED runs only what was verified here
            PostMessageW(window, WM_FORWARDED_ACCEPTED, id, 0); // answered first, run afterwards
            return 1;
        }
        Logf("Tray: forwarded command %u from pid %lu ignored (not Link)", id, sender);
        return 0;
    }
    switch (message) {
    case WM_FORWARDED_ACCEPTED: {
        // WM_APP + 7 can be posted by any process: only a command verified above (in order) is run.
        const UINT id = UINT(wParam);
        if (g.verifiedForwarded.empty() || g.verifiedForwarded.front() != id) {
            Logf("Tray: forwarded command %u was not verified; ignored", id);
            return 0;
        }
        g.verifiedForwarded.pop_front();
        Logf("Tray: command %u forwarded from a second Link instance", id);
        if (id == kCmdStart || id == kCmdToggle)
            g.cliStartPending = true; // announced once the stream is live
        OnCommand(id);
        return 0;
    }
    case WM_TRAY:
        switch (LOWORD(lParam)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
            Toggle("tray icon click");
            break;
        case WM_CONTEXTMENU:
            ShowMenu(POINT{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
            break;
        case NIN_BALLOONUSERCLICK:
            if (g.notifiedError == SessionError::BorderlessDenied)
                ShellExecuteW(nullptr, L"open", kBorderlessSettingsUri, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        return 0;
    case WM_SESSION_CHANGED:
        OnSessionChanged();
        return 0;
    case WM_ALREADY_RUNNING: // launched again: open the window
        if (g.controller)
            g.statusWindow.Show();
        return 0;
    case WM_TIMER:
        RefreshTray();
        return 0;
    case WM_COMMAND: { // nothing legitimate arrives here; a posted Start from another program is dropped
        static bool logged = false;
        if (!logged) {
            logged = true;
            Logf("Tray: WM_COMMAND %u from another window or process ignored (further ones not logged)", LOWORD(wParam));
        }
        return 0;
    }
    case WM_ENDSESSION:
        HandleEndSession(window, wParam, lParam, Shutdown);
        return 0;
    case WM_DESTROY:
        Shutdown("exit");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

UINT CommandFromArgs(int argc, wchar_t **argv, bool *autostart)
{
    UINT command = 0;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--autostart")
            *autostart = true;
        else if (arg == L"--start")
            command = kCmdStart;
        else if (arg == L"--stop")
            command = kCmdStop;
        else if (arg == L"--toggle")
            command = kCmdToggle;
        else if (arg == L"--show")
            command = kCmdShow;
        else if (arg == L"--exit")
            command = kCmdExit;
    }
    return command;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool autostart = false;
    const UINT command = argv ? CommandFromArgs(argc, argv, &autostart) : 0;
    LocalFree(argv);

    // Single instance: forward commands to the running tray and exit.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, kInstanceMutex);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // At logon the first instance may hold the mutex before its window exists; wait up to ~2 s for it.
        HWND existing = nullptr;
        for (int attempt = 0; attempt < 40 && !(existing = FindWindowW(kWindowClass, nullptr)); ++attempt)
            Sleep(50);
        if (existing) {
            AllowSetForegroundWindow(ASFW_ANY); // let the running instance bring its window to the front
            if (command) { // synchronous, so the running instance can verify this process while it waits
                DWORD_PTR accepted = 0;
                SendMessageTimeoutW(existing, RegisterWindowMessageW(kForwardedCommandMessage), command, GetCurrentProcessId(),
                                    SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &accepted);
            } else if (!autostart) {
                PostMessageW(existing, WM_ALREADY_RUNNING, 0, 0);
            }
        }
        CloseHandle(mutex);
        return 0;
    }
    if (command == kCmdExit || command == kCmdStop) {
        CloseHandle(mutex);
        return 0; // nothing running to stop
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t logName[64];
    swprintf_s(logName, L"\\link-%04u%02u%02u-%02u%02u%02u.log", now.wYear, now.wMonth, now.wDay, now.wHour,
               now.wMinute, now.wSecond);
    LogOpen(LogDirectory() + logName);
    LogSystemInfo("Link " LINK_VERSION " (tray, source " LINK_SOURCE_COMMIT ")");
    const LogRetentionResult logs = PruneLogs(LogDirectory(), logName + 1); // never the log just opened
    Logf("Logs: kept %zu previous log(s) (%.1f MB), removed %zu (%.1f MB), %zu could not be removed", logs.kept,
         logs.keptBytes / 1048576.0, logs.deleted, logs.deletedBytes / 1048576.0, logs.failed);

    const std::wstring settingsPath = SettingsPath();
    const bool firstRun = EnsureSettingsFile(settingsPath);
    if (firstRun)
        SetLaunchWithWindows(true); // default: Link starts with Windows
    // The Run entry follows this executable when it moved (only here, at the app's own start; reads never write it).
    RepairLaunchWithWindows();
    SessionConfig config;
    StartupSettings startup;
    LoadSettings(settingsPath, config, startup);
    bool disabledInWindows = false;
    const bool launch = IsLaunchWithWindowsEnabled(&disabledInWindows);
    Logf("Tray: settings %ls | launch with Windows %s%s | start streaming at logon %s | launched %s",
         settingsPath.c_str(), launch ? "on" : "off", disabledInWindows ? " (turned off in Windows)" : "",
         startup.startStreamingAtLogon ? "on" : "off", autostart ? "with Windows" : "manually");

    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    RegisterClassExW(&windowClass);
    // A hidden top-level window (not message-only) so the TaskbarCreated broadcast reaches it.
    g.window = CreateWindowExW(0, kWindowClass, L"Link tray", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr,
                               instance, nullptr);
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g.window, g.taskbarCreated, MSGFLT_ALLOW, nullptr);
    g.forwardedCommand = RegisterWindowMessageW(kForwardedCommandMessage);

    g.icons.Create(GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()));
    g.statusWindow.Create(instance, &g.preview,
                          StatusWindow::Actions{[] { Toggle("window button"); },
                                                [] {
                                                    if (g.controller && !g.controller->Busy()) {
                                                        Logf("Tray: restart requested (window, apply settings)");
                                                        g.controller->Post(Controller::Command::Restart);
                                                    }
                                                },
                                                [] { ShellExecuteW(nullptr,L"open",kNdiRuntimeDownloadUrl,nullptr,nullptr,SW_SHOWNORMAL); },
                                                [] { ShellExecuteW(nullptr,L"open",kNdiInfoUrl,nullptr,nullptr,SW_SHOWNORMAL); }});
    g.controller = std::make_unique<Controller>(g.window, &g.preview);
    AddTrayIcon();
    RefreshTray();
    SetTimer(g.window, kStatusTimer, 500, nullptr);

    if (firstRun)
        ShowNotification(L"Link is ready",
                         std::wstring(L"It starts with Windows and waits in the tray. Click the icon to start streaming. ") +
                             kNdiNetworkNotice,
                         NIIF_INFO);
    if (autostart && startup.startStreamingAtLogon) {
        Logf("Tray: launched with Windows and 'Start streaming at logon' is on; starting");
        g.controller->Post(Controller::Command::Start);
    } else if (command == kCmdStart || command == kCmdToggle) {
        Logf("Tray: started with --start; starting");
        g.cliStartPending = true;
        g.controller->Post(Controller::Command::Start);
    } else if (command == kCmdShow) {
        g.statusWindow.Show();
    }

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    g.icons.Destroy();
    Logf("Tray: exit");
    LogClose();
    CoUninitialize();
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return 0;
}
