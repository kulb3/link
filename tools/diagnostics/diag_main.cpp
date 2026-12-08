// Link Diagnostics
//
// Portable one-click collector for Link capture-border reports. It never
// modifies Link, its settings or the registry, never captures the screen,
// and needs no administrator rights. It waits for Link to start streaming,
// observes Windows' own screen-capture records for a while, then writes one ZIP
// next to itself (or on the Desktop) with a readable report and Link's log,
// both with the Windows user and PC name removed.
#include "diag_collect.h"
#include "diag_zip.h"

#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include <winrt/Windows.Foundation.h>

namespace linkdiag {

int RunSelfTest(const std::wstring &directory); // diag_selftest.cpp

namespace {

constexpr char kVersion[] = "1.0";
constexpr UINT WM_APP_STATUS = WM_APP + 1;
constexpr UINT WM_APP_DONE = WM_APP + 2;
enum : int { kIdFinish = 101, kIdYes, kIdNo, kIdShow, kIdClose };

struct Options {
    std::wstring outDir;     // --out (tests); default: next to this program, else Desktop
    int waitSeconds = 1200;  // waiting for Link to start streaming
    int observeSeconds = 60; // detailed observation once it streams
    int followSeconds = 600; // after that, wait for streaming to stop at most this long (from capture start)
    bool autoClose = false;  // tests: close when done, do not open Explorer
};

struct Shared {
    HWND window = nullptr;
    std::atomic<bool> finishNow{false};
    std::mutex mutex;
    std::vector<std::string> answers; // user's "border visible?" answers, timestamped
    std::wstring zipPath;
    bool zipOk = false;
};

Shared g;
HWND g_status = nullptr, g_yes = nullptr, g_no = nullptr, g_finish = nullptr, g_show = nullptr, g_close = nullptr;
HFONT g_font = nullptr, g_titleFont = nullptr;

void PostStatus(const std::string &text)
{
    if (g.window)
        PostMessageW(g.window, WM_APP_STATUS, 0, reinterpret_cast<LPARAM>(new std::wstring(Wide(text))));
}

std::string Clock()
{
    SYSTEMTIME now;
    GetLocalTime(&now);
    char text[16];
    snprintf(text, sizeof(text), "%02u:%02u:%02u", now.wHour, now.wMinute, now.wSecond);
    return text;
}

uint64_t NowFileTime()
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

bool Sleep1(int milliseconds = 1000)
{
    for (int waited = 0; waited < milliseconds; waited += 100) {
        if (g.finishNow)
            return false;
        Sleep(100);
    }
    return !g.finishNow;
}

std::wstring KnownFolderPath(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path)))
        result = path;
    CoTaskMemFree(path);
    return result;
}

// Observes what changes while Link streams: everything is recorded as timestamped differences.
class Observer {
public:
    explicit Observer(uint64_t startUtc) : startUtc_(startUtc) {}

    void Snapshot(SessionState logState)
    {
        const ConsentState consent = ReadConsent(HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE);
        last_ = consent;
        const ConsentApp *border = consent.Link("border-free");
        const ConsentApp *capture = consent.Link("screen capture");
        const bool borderInUse = border && border->InUse(), captureInUse = capture && capture->InUse();
        Change(linkBorder_, borderInUse ? "in use" : "not in use", "Windows records Link border-free capture as");
        Change(linkCapture_, captureInUse ? "in use" : "not in use", "Windows records Link screen capture as");
        borderFreeSeen_ |= borderInUse;

        std::set<std::string> others;
        for (const auto &app : consent.apps)
            if (app.InUse() && !(IsLinkExecutable(app.name) && !app.packaged))
                others.insert(sanitizer_.Apply(app.name) + " (" + app.store + ")");
        Diff(others_, others, "other app recorded capturing");
        if (linkCapturing_)
            othersDuringCapture_.insert(others.begin(), others.end());

        Diff(processes_, RelevantProcesses(), "process");
        const std::string foreground = ForegroundState();
        Change(foreground_, foreground, "Foreground:");
        exclusiveFullScreen_ |= foreground.find("exclusive Direct3D") != std::string::npos && linkCapturing_;
        Change(logState_, SessionStateName(logState), "Link log says:");
    }

    void SetCapturing(bool capturing) { linkCapturing_ = capturing; }
    void Note(const std::string &text) { timeline_ += Clock() + "  " + text + "\n"; }
    const std::string &Timeline() const { return timeline_; }
    const ConsentState &LastConsent() const { return last_; }
    bool BorderFreeSeen() const { return borderFreeSeen_; }
    bool ExclusiveFullScreen() const { return exclusiveFullScreen_; }
    const std::set<std::string> &OthersDuringCapture() const { return othersDuringCapture_; }

private:
    void Change(std::string &previous, const std::string &now, const char *label)
    {
        if (previous != now) {
            Note(std::string(label) + " " + now);
            previous = now;
        }
    }

    void Diff(std::set<std::string> &previous, const std::set<std::string> &now, const char *label)
    {
        for (const auto &item : now)
            if (!previous.count(item))
                Note(std::string(previous.empty() && !started_[label] ? "  " : "+ ") + label + " " + item);
        for (const auto &item : previous)
            if (!now.count(item))
                Note(std::string("- ") + label + " " + item);
        started_[label] = true;
        previous = now;
    }

    Sanitizer sanitizer_;
    uint64_t startUtc_;
    ConsentState last_;
    std::string timeline_, linkBorder_, linkCapture_, foreground_, logState_;
    std::set<std::string> others_, processes_, othersDuringCapture_;
    std::map<std::string, bool> started_;
    bool linkCapturing_ = false, borderFreeSeen_ = false, exclusiveFullScreen_ = false;
};

// The last value logged for "<label> <value>" in Link's log, e.g. "Borderless access Allowed".
std::string LastLogValue(const std::string &log, const char *label)
{
    const size_t at = log.rfind(label);
    if (at == std::string::npos)
        return "not logged";
    size_t end = at + strlen(label);
    while (end < log.size() && log[end] != ' ' && log[end] != ',' && log[end] != ')' && log[end] != '|' && log[end] != '\r' && log[end] != '\n')
        ++end;
    return log.substr(at + strlen(label), end - at - strlen(label));
}

void Collect(const Options &options)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const Sanitizer sanitizer;
    const uint64_t startUtc = NowFileTime();
    const std::string started = NowLocal();

    PostStatus("Collecting system information...");
    std::string system;
    system += "== Windows ==\n" + WindowsReport();
    system += "\n== Link ==\n" + LinkReport(sanitizer);
    system += "\n== Windows Graphics Capture ==\n" + CaptureApiReport();
    system += "\n== Graphics ==\n" + GraphicsReport();
    system += "\n== Monitors ==\n" + MonitorReport();
    system += "\n== Game capture settings ==\n" + GameCaptureSettingsReport();
    const std::string consentAtStart = ConsentReport(ReadConsent(HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE), sanitizer, startUtc);
    const std::string logDir = sanitizer.Apply(Utf8(LinkLogDirectory()));
    const auto logsAtStart = ListLogs(LinkLogDirectory());

    Observer observer(startUtc);
    LogWatcher watcher(LinkLogDirectory());
    observer.Note("Collector started");

    // 1. Wait for Link to stream.
    bool capturing = false;
    const ULONGLONG waitUntil = GetTickCount64() + ULONGLONG(options.waitSeconds) * 1000;
    while (!g.finishNow && GetTickCount64() < waitUntil) {
        const SessionState logState = watcher.Poll();
        observer.Snapshot(logState);
        const ConsentApp *border = observer.LastConsent().Link("border-free");
        capturing = logState == SessionState::Live || (logState == SessionState::Unknown && border && border->InUse());
        if (capturing)
            break;
        PostStatus(LinkRunning()
                       ? "Waiting for Link streaming...\n\nStart streaming in Link now. This continues automatically as soon as Link streams."
                       : "Link is not running.\n\nOpen Link and start streaming. This continues automatically as soon as Link streams.");
        Sleep1();
    }

    // 2. Observe while it streams, then wait for it to stop.
    std::string outcome;
    if (capturing) {
        observer.SetCapturing(true);
        observer.Note("Link streaming detected");
        const ULONGLONG captureStart = GetTickCount64();
        const ULONGLONG observeDeadline = captureStart + ULONGLONG(options.observeSeconds) * 1000;
        const ULONGLONG followDeadline = captureStart + ULONGLONG(options.followSeconds) * 1000;
        ULONGLONG nextSnapshot = 0;
        bool stillCapturing = true;
        std::string shown;
        while (!g.finishNow) {
            // Snapshots every 2 s; the countdown is redrawn every 250 ms from the deadlines so no second is skipped.
            const ULONGLONG now = GetTickCount64();
            if (now >= nextSnapshot) {
                const SessionState logState = watcher.Poll();
                observer.Snapshot(logState);
                const ConsentApp *border = observer.LastConsent().Link("border-free");
                stillCapturing = logState == SessionState::Live || (logState == SessionState::Unknown && border && border->InUse());
                nextSnapshot = now + 2000;
            }
            const int elapsed = int((now - captureStart) / 1000);
            if (!stillCapturing) {
                observer.Note("Link streaming stopped");
                outcome = "Link stopped streaming after " + std::to_string(elapsed) + " s.";
                Sleep(4000); // Windows records the end of the capture shortly after
                observer.SetCapturing(false);
                observer.Snapshot(watcher.Poll());
                break;
            }
            if (now >= followDeadline) {
                outcome = "Finished automatically after " + std::to_string(elapsed) + " s of streaming.";
                break;
            }
            std::string status;
            if (now < observeDeadline) {
                status = "Link is streaming. Collecting... " + std::to_string(SecondsLeft(observeDeadline, now)) +
                         " s left.\n\nIs the yellow border visible on your screen right now? Click Yes or No below (you can click again if it changes).";
            } else {
                const int remaining = SecondsLeft(followDeadline, now);
                status = "Observation complete.\n\nStop streaming in Link to finish, or click Finish now.\n(Finishes automatically in " +
                         (remaining >= 120 ? std::to_string((remaining + 59) / 60) + " minutes.)" : std::to_string(remaining) + " seconds.)");
            }
            if (status != shown) {
                PostStatus(status);
                shown = status;
            }
            Sleep1(250);
        }
        if (g.finishNow && outcome.empty())
            outcome = "Finished by the user while Link was streaming.";
    } else {
        outcome = g.finishNow ? "Finished by the user before Link started streaming."
                              : "Link did not start streaming within " + std::to_string(options.waitSeconds / 60) + " minutes.";
    }
    observer.Note(outcome);

    // 3. Logs: those written during this run, plus the newest one from before it.
    PostStatus("Writing the diagnostics file...");
    std::vector<LogFile> logs;
    for (const auto &log : ListLogs(LinkLogDirectory()))
        if (log.lastWrite >= startUtc && logs.size() < 3)
            logs.push_back(log);
    if (!logsAtStart.empty() && std::none_of(logs.begin(), logs.end(), [&](const LogFile &l) { return l.path == logsAtStart.front().path; }))
        logs.push_back(logsAtStart.front());

    // Raw logs never leave this PC: only allowlisted lines (IsRelevantLogLine) go into the ZIP.
    ZipWriter zip;
    std::string latestLog, history, excerpt;
    for (size_t i = 0; i < logs.size(); ++i) {
        const std::string content = sanitizer.Apply(ReadShared(logs[i].path));
        if (i == 0)
            latestLog = content;
        excerpt = "===== " + logs[i].name + " =====\n" + RelevantLines(content, 4000) + "\n" + excerpt;
    }
    zip.Add("link-log-excerpt.txt",
            "Capture, session, audio-route and environment lines from the Link logs of this run (and the one "
            "before), oldest first. Filtered: no raw log, no device or account details, user and PC names removed.\n\n" +
                excerpt);
    for (const auto &log : ListLogs(LinkLogDirectory())) {
        if (history.size() > 2 * 1024 * 1024)
            break;
        history = "===== " + log.name + " =====\n" + sanitizer.Apply(RelevantLines(ReadShared(log.path), 400)) + "\n" + history;
    }
    zip.Add("link-capture-history.txt",
            "Capture-related lines from every Link log in " + logDir + " (oldest first, user and PC names removed).\n\n" + history);

    // 4. Report.
    std::vector<std::string> answers;
    {
        std::lock_guard lock(g.mutex);
        answers = g.answers;
    }
    const auto &others = observer.OthersDuringCapture();
    std::string othersText;
    for (const auto &other : others)
        othersText += (othersText.empty() ? "" : ", ") + other;
    std::string answersText;
    for (const auto &answer : answers)
        answersText += (answersText.empty() ? "" : "; ") + answer;

    std::string report;
    Appendf(report, "Link Diagnostics %s\nCreated %s (started %s)\n\n", kVersion, NowLocal().c_str(), started.c_str());
    report += "== Summary ==\n";
    Appendf(report, "Result: %s\n", outcome.c_str());
    Appendf(report, "Link streaming detected: %s\n", capturing ? "yes" : "no");
    Appendf(report, "Windows recorded Link's border-free capture while it streamed: %s\n",
            !capturing ? "n/a" : observer.BorderFreeSeen() ? "yes" : "NO (border-free access was not recorded as used)");
    Appendf(report, "Link log, latest values: Borderless access %s | border required: %s\n",
            LastLogValue(latestLog, "Borderless access ").c_str(), LastLogValue(latestLog, "border required: ").c_str());
    Appendf(report, "Other apps recorded capturing while Link streamed: %s\n", othersText.empty() ? "none" : othersText.c_str());
    Appendf(report, "Exclusive full-screen app seen while streaming: %s\n", observer.ExclusiveFullScreen() ? "YES" : "no");
    Appendf(report, "User's answers (yellow border visible?): %s\n\n", answersText.empty() ? "none given" : answersText.c_str());
    report += system;
    report += "\n== Windows screen-capture records at start ==\n" + consentAtStart;
    report += "\n== Windows screen-capture records at end ==\n" + ConsentReport(observer.LastConsent(), sanitizer, startUtc);
    report += "\n== Timeline ==\n" + observer.Timeline();
    {
        std::string answerLines;
        for (const auto &answer : answers)
            answerLines += "  " + answer + "\n";
        if (!answerLines.empty())
            report += "User answers:\n" + answerLines;
    }
    report += "\n== Link log: capture-related lines (latest log) ==\n";
    report += logs.empty() ? std::string("No Link log found in ") + logDir + "\n" : RelevantLines(latestLog, 300);
    report += "\n== What this file contains ==\n"
              "- report.txt: this summary: Windows version and session, Link's version, process state and capture settings\n"
              "  (Monitor, Width, Height, FPS, Fit, Cursor), the Windows Graphics Capture API, GPUs and drivers, monitors\n"
              "  (name, connection, resolution, refresh rate, scaling, HDR), Game Bar capture settings, Windows' screen-capture\n"
              "  permission settings and records of which apps captured the screen during this run, the executable names of\n"
              "  running capture-related apps (recording, streaming, overlay, remote-desktop, browsers, Discord), the foreground\n"
              "  app's executable name and full-screen state, and the Yes/No answers given in this window.\n"
              "- link-log-excerpt.txt: the capture, session, audio-route and environment lines of Link's logs\n"
              "  from this run (and the one before). Link's raw log files are not included.\n"
              "- link-capture-history.txt: the same kind of lines from older Link logs.\n"
              "Removed everywhere: the Windows user name, the user profile folder and the PC name.\n"
              "Not collected: screenshots or screen content, window titles, command lines, messages or chats, browsing\n"
              "history, files or documents, passwords or sign-in tokens, the full list of running programs.\n"
              "Nothing on this PC was changed. Link, its settings and the registry were only read.\n";
    zip.Add("report.txt", report);

    // 5. Save: next to this program, else the Desktop, else Temp.
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t name[64];
    swprintf_s(name, L"Link-Diagnostics-%04u%02u%02u-%02u%02u%02u.zip", now.wYear, now.wMonth, now.wDay, now.wHour,
               now.wMinute, now.wSecond);
    std::vector<std::wstring> folders;
    if (!options.outDir.empty()) {
        folders.push_back(options.outDir);
    } else {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir = exe;
        folders.push_back(dir.substr(0, dir.find_last_of(L'\\')));
        folders.push_back(KnownFolderPath(FOLDERID_Desktop));
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        folders.push_back(temp);
    }
    for (const auto &folder : folders) {
        if (folder.empty())
            continue;
        std::wstring path = folder;
        if (path.back() != L'\\')
            path += L'\\';
        path += name;
        if (zip.Save(path)) {
            g.zipPath = path;
            g.zipOk = true;
            break;
        }
    }
    winrt::uninit_apartment();
    PostMessageW(g.window, WM_APP_DONE, 0, 0);
}

void Layout(HWND window)
{
    RECT client;
    GetClientRect(window, &client);
    const int dpi = int(GetDpiForWindow(window));
    auto s = [&](int v) { return MulDiv(v, dpi, 96); };
    const int width = client.right - client.left, margin = s(18);
    HWND title = GetDlgItem(window, 100);
    MoveWindow(title, margin, s(14), width - 2 * margin, s(28), TRUE);
    MoveWindow(g_status, margin, s(50), width - 2 * margin, client.bottom - s(50) - s(64), TRUE);
    const int y = client.bottom - s(50), h = s(32);
    MoveWindow(g_yes, margin, y, s(150), h, TRUE);
    MoveWindow(g_no, margin + s(160), y, s(150), h, TRUE);
    MoveWindow(g_show, margin, y, s(150), h, TRUE);
    MoveWindow(g_finish, width - margin - s(120), y, s(120), h, TRUE);
    MoveWindow(g_close, width - margin - s(120), y, s(120), h, TRUE);
}

void ApplyFonts(HWND window)
{
    const int dpi = int(GetDpiForWindow(window));
    if (g_font)
        DeleteObject(g_font);
    if (g_titleFont)
        DeleteObject(g_titleFont);
    g_font = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_titleFont = CreateFontW(-MulDiv(14, dpi, 72), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    for (HWND child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(GetDlgCtrlID(child) == 100 ? g_titleFont : g_font), TRUE);
}

Options g_options;

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE: {
        auto child = [&](const wchar_t *cls, const wchar_t *text, DWORD style, int id) {
            return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, window,
                                   reinterpret_cast<HMENU>(INT_PTR(id)), nullptr, nullptr);
        };
        child(L"STATIC", L"Link Diagnostics", SS_LEFT, 100);
        g_status = child(L"STATIC",
                         L"Collecting technical information about Link.\n\nNothing on this PC is changed. No screenshots, window titles, messages or browsing data are collected.",
                         SS_LEFT, 99);
        g_yes = child(L"BUTTON", L"Yes, I see the border", BS_PUSHBUTTON, kIdYes);
        g_no = child(L"BUTTON", L"No yellow border", BS_PUSHBUTTON, kIdNo);
        g_finish = child(L"BUTTON", L"Finish now", BS_PUSHBUTTON, kIdFinish);
        g_show = child(L"BUTTON", L"Show file", BS_PUSHBUTTON, kIdShow);
        g_close = child(L"BUTTON", L"Close", BS_PUSHBUTTON, kIdClose);
        ShowWindow(g_yes, SW_HIDE);
        ShowWindow(g_no, SW_HIDE);
        ShowWindow(g_show, SW_HIDE);
        ShowWindow(g_close, SW_HIDE);
        ApplyFonts(window);
        Layout(window);
        return 0;
    }
    case WM_SIZE:
        Layout(window);
        return 0;
    case WM_DPICHANGED: {
        const RECT *suggested = reinterpret_cast<RECT *>(lParam);
        SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        ApplyFonts(window);
        Layout(window);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode(reinterpret_cast<HDC>(wParam), TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    case WM_APP_STATUS: {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring *>(lParam));
        SetWindowTextW(g_status, text->c_str());
        const bool asking = text->find(L"Is the yellow border visible") != std::wstring::npos;
        ShowWindow(g_yes, asking ? SW_SHOW : SW_HIDE);
        ShowWindow(g_no, asking ? SW_SHOW : SW_HIDE);
        return 0;
    }
    case WM_APP_DONE: {
        ShowWindow(g_yes, SW_HIDE);
        ShowWindow(g_no, SW_HIDE);
        ShowWindow(g_finish, SW_HIDE);
        ShowWindow(g_close, SW_SHOW);
        if (g.zipOk) {
            const std::wstring name = g.zipPath.substr(g.zipPath.find_last_of(L'\\') + 1);
            SetWindowTextW(g_status, (L"Diagnostics complete.\n\nShare this file with whoever helps you:\n" + name +
                                      L"\n\nIt is in the folder that just opened.").c_str());
            ShowWindow(g_show, SW_SHOW);
            if (!g_options.autoClose)
                PostMessageW(window, WM_COMMAND, kIdShow, 0);
        } else {
            SetWindowTextW(g_status, L"Diagnostics could not be saved (no writable folder was found).");
        }
        if (g_options.autoClose)
            PostMessageW(window, WM_CLOSE, 0, 0);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kIdFinish:
            g.finishNow = true;
            EnableWindow(g_finish, FALSE);
            SetWindowTextW(g_status, L"Finishing...");
            return 0;
        case kIdYes:
        case kIdNo: {
            const bool yes = LOWORD(wParam) == kIdYes;
            std::lock_guard lock(g.mutex);
            g.answers.push_back(Clock() + (yes ? " yellow border VISIBLE" : " yellow border NOT visible"));
            SetWindowTextW(yes ? g_yes : g_no, yes ? L"Yes (noted)" : L"No (noted)");
            SetWindowTextW(yes ? g_no : g_yes, yes ? L"No yellow border" : L"Yes, I see the border");
            return 0;
        }
        case kIdShow:
            if (PIDLIST_ABSOLUTE item = ILCreateFromPathW(g.zipPath.c_str())) {
                SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
                ILFree(item);
            }
            return 0;
        case kIdClose:
            DestroyWindow(window);
            return 0;
        }
        break;
    case WM_CLOSE:
        g.finishNow = true; // the worker writes what it has, then the window closes
        if (IsWindowVisible(g_close) || g_options.autoClose)
            DestroyWindow(window);
        else
            SendMessageW(window, WM_COMMAND, kIdFinish, 0);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

} // namespace
} // namespace linkdiag

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    // First: every later DLL load (delay-loaded imports, DLLs that Windows components load for us) comes from
    // System32, never from the folder this tool runs in (usually Downloads).
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    using namespace linkdiag;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        auto next = [&] { return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring(); };
        if (arg == L"--selftest")
            return RunSelfTest(next());
        if (arg == L"--out")
            g_options.outDir = next();
        else if (arg == L"--wait")
            g_options.waitSeconds = _wtoi(next().c_str());
        else if (arg == L"--observe")
            g_options.observeSeconds = _wtoi(next().c_str());
        else if (arg == L"--follow")
            g_options.followSeconds = _wtoi(next().c_str());
        else if (arg == L"--auto-close")
            g_options.autoClose = true;
    }
    LocalFree(argv);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    windowClass.lpszClassName = L"LinkDiagnostics";
    RegisterClassExW(&windowClass);
    const UINT dpi = GetDpiForSystem();
    g.window = CreateWindowExW(0, windowClass.lpszClassName, L"Link Diagnostics", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                               CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(560, int(dpi), 96), MulDiv(330, int(dpi), 96), nullptr, nullptr, instance, nullptr);
    ShowWindow(g.window, SW_SHOWNORMAL);

    std::thread worker([] { Collect(g_options); });
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    g.finishNow = true;
    g.window = nullptr;
    worker.join();
    CoUninitialize();
    return g.zipOk ? 0 : 1;
}
