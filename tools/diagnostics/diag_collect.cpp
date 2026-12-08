// Link Diagnostics
#include "diag_collect.h"

#include <dxgi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <map>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>

namespace linkdiag {

namespace {

std::string Lower(std::string text)
{
    for (auto &c : text)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return text;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path)))
        result = path;
    CoTaskMemFree(path);
    return result;
}

std::string RegText(HKEY root, const std::wstring &key, const wchar_t *value)
{
    wchar_t text[512] = {};
    DWORD size = sizeof(text);
    if (RegGetValueW(root, key.c_str(), value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, text, &size) != ERROR_SUCCESS)
        return "";
    return Utf8(text);
}

bool RegDword(HKEY root, const std::wstring &key, const wchar_t *value, DWORD &out)
{
    DWORD size = sizeof(out);
    return RegGetValueW(root, key.c_str(), value, RRF_RT_REG_DWORD, nullptr, &out, &size) == ERROR_SUCCESS;
}

uint64_t RegQword(HKEY root, const std::wstring &key, const wchar_t *value)
{
    uint64_t result = 0;
    DWORD size = sizeof(result);
    if (RegGetValueW(root, key.c_str(), value, RRF_RT_REG_QWORD, nullptr, &result, &size) != ERROR_SUCCESS)
        return 0;
    return result;
}

std::vector<std::wstring> SubKeys(HKEY root, const std::wstring &key)
{
    std::vector<std::wstring> names;
    HKEY handle = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, &handle) != ERROR_SUCCESS)
        return names;
    wchar_t name[256];
    for (DWORD i = 0;; ++i) {
        DWORD length = DWORD(std::size(name));
        if (RegEnumKeyExW(handle, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        names.emplace_back(name, length);
    }
    RegCloseKey(handle);
    return names;
}

std::string OrNotSet(const std::string &value) { return value.empty() ? "not set" : value; }

std::string Basename(const std::wstring &path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return Utf8(slash == std::wstring::npos ? path : path.substr(slash + 1));
}

std::string FileVersion(const std::wstring &path)
{
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0)
        return "unknown";
    std::vector<uint8_t> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()))
        return "unknown";
    VS_FIXEDFILEINFO *info = nullptr;
    UINT length = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void **>(&info), &length) || !info)
        return "unknown";
    char text[64];
    snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
             HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
    return text;
}

// "yes", "no", or why it could not be determined.
std::string ProcessElevation(HANDLE process)
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token))
        return GetLastError() == ERROR_ACCESS_DENIED ? "unknown (access denied: usually means it runs as administrator)" : "unknown";
    TOKEN_ELEVATION elevation{};
    DWORD length = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &length);
    CloseHandle(token);
    return !ok ? "unknown" : elevation.TokenIsElevated ? "yes (runs as administrator)" : "no";
}

constexpr wchar_t kConsentStore[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\";
constexpr wchar_t kPolicyKey[] = L"Software\\Policies\\Microsoft\\Windows\\AppPrivacy";

} // namespace

std::string Utf8(const std::wstring &text)
{
    if (text.empty())
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(size_t(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring Wide(const std::string &text)
{
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring result(size_t(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), size);
    return result;
}

void Appendf(std::string &out, const char *format, ...)
{
    char buffer[4096];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    out += buffer;
}

std::string FormatFileTime(uint64_t utcFileTime)
{
    if (utcFileTime == 0)
        return "never";
    const FILETIME utc{DWORD(utcFileTime), DWORD(utcFileTime >> 32)};
    FILETIME local;
    SYSTEMTIME time;
    if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &time))
        return "?";
    char text[32];
    snprintf(text, sizeof(text), "%04u-%02u-%02u %02u:%02u:%02u", time.wYear, time.wMonth, time.wDay, time.wHour,
             time.wMinute, time.wSecond);
    return text;
}

std::string NowLocal()
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return FormatFileTime((uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime);
}

// ---------------------------------------------------------------------------

Sanitizer::Sanitizer()
{
    wchar_t user[256] = {};
    DWORD userLength = DWORD(std::size(user));
    GetUserNameW(user, &userLength);
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD computerLength = DWORD(std::size(computer));
    GetComputerNameW(computer, &computerLength);
    profile_ = Utf8(KnownFolder(FOLDERID_Profile));
    user_ = Utf8(user);
    computer_ = Utf8(computer);
}

Sanitizer::Sanitizer(std::string profileDir, std::string userName, std::string computerName)
    : profile_(std::move(profileDir)), user_(std::move(userName)), computer_(std::move(computerName))
{
}

std::string Sanitizer::Apply(const std::string &text) const
{
    std::string out = text;
    auto replaceAll = [&](const std::string &needle, const std::string &replacement, bool wholeWord) {
        if (needle.size() < (wholeWord ? 3u : 1u))
            return;
        const std::string lowerNeedle = Lower(needle);
        std::string lowerOut = Lower(out);
        size_t at = 0;
        while ((at = lowerOut.find(lowerNeedle, at)) != std::string::npos) {
            const auto isWord = [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '_' || c >= 0x80; };
            const bool startOk = at == 0 || !isWord(static_cast<unsigned char>(lowerOut[at - 1]));
            const size_t end = at + lowerNeedle.size();
            const bool endOk = end >= lowerOut.size() || !isWord(static_cast<unsigned char>(lowerOut[end]));
            if (wholeWord && !(startOk && endOk)) {
                at = end;
                continue;
            }
            out.replace(at, needle.size(), replacement);
            lowerOut.replace(at, needle.size(), Lower(replacement));
            at += replacement.size();
        }
    };

    // The profile folder in every separator style the logs and registry use.
    if (!profile_.empty()) {
        std::string slashes = profile_, hashes = profile_;
        std::replace(slashes.begin(), slashes.end(), '\\', '/');
        std::replace(hashes.begin(), hashes.end(), '\\', '#');
        replaceAll(profile_, "%USERPROFILE%", false);
        replaceAll(slashes, "%USERPROFILE%", false);
        replaceAll(hashes, "%USERPROFILE%", false);
    }

    // Any other ...\Users\<name>\ segment (another account, a different drive letter).
    for (const char separator : {'\\', '/', '#'}) {
        const std::string marker = std::string(1, separator) + "users" + separator;
        std::string lowerOut = Lower(out);
        size_t at = 0;
        while ((at = lowerOut.find(marker, at)) != std::string::npos) {
            const size_t nameStart = at + marker.size();
            size_t nameEnd = nameStart;
            while (nameEnd < out.size() && out[nameEnd] != separator && out[nameEnd] != '\r' && out[nameEnd] != '\n' &&
                   out[nameEnd] != '"' && out[nameEnd] != '\'')
                ++nameEnd;
            const std::string name = Lower(out.substr(nameStart, nameEnd - nameStart));
            if (nameEnd > nameStart && name != "public" && name != "default" && name != "all users" && name != "<user>") {
                out.replace(nameStart, nameEnd - nameStart, "<user>");
                lowerOut = Lower(out);
            }
            at = nameStart;
        }
    }

    replaceAll(user_, "<user>", true);
    replaceAll(computer_, "<pc>", true);
    return out;
}

// ---------------------------------------------------------------------------

const ConsentApp *ConsentState::Link(const char *store) const
{
    for (const auto &app : apps)
        if (app.store == store && !app.packaged && IsLinkExecutable(app.name))
            return &app;
    return nullptr;
}

bool IsLinkExecutable(const std::string &basename) { return Lower(basename) == "link.exe"; }

ConsentState ReadConsent(HKEY user, HKEY machine)
{
    ConsentState state;
    const std::wstring border = std::wstring(kConsentStore) + L"graphicsCaptureWithoutBorder";
    const std::wstring capture = std::wstring(kConsentStore) + L"graphicsCaptureProgrammatic";
    state.borderUser = RegText(user, border, L"Value");
    state.borderDesktopApps = RegText(user, border + L"\\NonPackaged", L"Value");
    state.borderMachine = RegText(machine, border, L"Value");
    state.captureUser = RegText(user, capture, L"Value");
    state.captureDesktopApps = RegText(user, capture + L"\\NonPackaged", L"Value");
    state.captureMachine = RegText(machine, capture, L"Value");
    if (!RegDword(machine, kPolicyKey, L"LetAppsAccessGraphicsCaptureWithoutBorder", state.policyBorder))
        state.policyBorder = 0;
    if (!RegDword(machine, kPolicyKey, L"LetAppsAccessGraphicsCaptureProgrammatic", state.policyCapture))
        state.policyCapture = 0;

    for (const auto &[base, store] : {std::pair{border, "border-free"}, std::pair{capture, "screen capture"}}) {
        auto add = [&](const std::wstring &key, const std::wstring &name, bool packaged) {
            ConsentApp app;
            app.store = store;
            app.key = Utf8(name);
            app.packaged = packaged;
            app.name = packaged ? Utf8(name) : Utf8(name.substr(name.find_last_of(L'#') + 1));
            app.value = RegText(user, key, L"Value");
            app.lastStart = RegQword(user, key, L"LastUsedTimeStart");
            app.lastStop = RegQword(user, key, L"LastUsedTimeStop");
            state.apps.push_back(std::move(app));
        };
        for (const auto &name : SubKeys(user, base))
            if (_wcsicmp(name.c_str(), L"NonPackaged") != 0)
                add(base + L"\\" + name, name, true);
        for (const auto &name : SubKeys(user, base + L"\\NonPackaged"))
            add(base + L"\\NonPackaged\\" + name, name, false);
    }
    return state;
}

std::string ConsentReport(const ConsentState &c, const Sanitizer &sanitizer, uint64_t sinceUtc)
{
    auto policy = [](DWORD v) {
        return v == 0 ? std::string("not set") : v == 1 ? std::string("1 (force allow)") : v == 2 ? std::string("2 (force deny)") : std::to_string(v);
    };
    std::string out;
    Appendf(out, "Screenshot borders (graphicsCaptureWithoutBorder): user %s | desktop apps %s | machine %s | policy %s\n",
            OrNotSet(c.borderUser).c_str(), OrNotSet(c.borderDesktopApps).c_str(), OrNotSet(c.borderMachine).c_str(),
            policy(c.policyBorder).c_str());
    Appendf(out, "Screenshots and screen recording (graphicsCaptureProgrammatic): user %s | desktop apps %s | machine %s | policy %s\n",
            OrNotSet(c.captureUser).c_str(), OrNotSet(c.captureDesktopApps).c_str(), OrNotSet(c.captureMachine).c_str(),
            policy(c.policyCapture).c_str());
    for (const char *store : {"border-free", "screen capture"}) {
        const ConsentApp *link = c.Link(store);
        Appendf(out, "Link in %s store: %s", store, link ? "recorded" : "no entry");
        if (link)
            Appendf(out, " | own setting %s | last used %s -> %s%s | key %s", OrNotSet(link->value).c_str(),
                    FormatFileTime(link->lastStart).c_str(), FormatFileTime(link->lastStop).c_str(),
                    link->InUse() ? " (IN USE NOW)" : "", sanitizer.Apply(link->key).c_str());
        out += "\n";
    }
    out += "Apps recorded using screen capture now or since the collector started (others omitted):\n";
    bool any = false;
    for (const auto &app : c.apps) {
        if (!app.InUse() && app.lastStart < sinceUtc && app.lastStop < sinceUtc)
            continue;
        any = true;
        Appendf(out, "  %-14s %-40s %s -> %s%s%s\n", app.store.c_str(), sanitizer.Apply(app.name).c_str(),
                FormatFileTime(app.lastStart).c_str(), FormatFileTime(app.lastStop).c_str(), app.InUse() ? "  IN USE" : "",
                app.value.empty() ? "" : (" | own setting " + app.value).c_str());
    }
    if (!any)
        out += "  none\n";
    return out;
}

// ---------------------------------------------------------------------------

const char *SessionStateName(SessionState state)
{
    switch (state) {
    case SessionState::Live: return "streaming";
    case SessionState::Stopped: return "stopped";
    case SessionState::Failed: return "start failed";
    default: return "unknown";
    }
}

namespace {

SessionState LineState(const std::string &line, SessionState current)
{
    if (line.find("Session: live") != std::string::npos)
        return SessionState::Live;
    if (line.find("Session: stopped") != std::string::npos)
        return SessionState::Stopped;
    if (line.find("Session: start failed") != std::string::npos)
        return SessionState::Failed;
    if (line.find("Tray: exit") != std::string::npos)
        return SessionState::Stopped;
    return current;
}

} // namespace

SessionState LastSessionState(const std::string &logText)
{
    SessionState state = SessionState::Unknown;
    size_t start = 0;
    while (start < logText.size()) {
        size_t end = logText.find('\n', start);
        if (end == std::string::npos)
            end = logText.size();
        state = LineState(logText.substr(start, end - start), state);
        start = end + 1;
    }
    return state;
}

bool IsRelevantLogLine(const std::string &line)
{
    // Allowlist on the message (after the "HH:MM:SS.mmm " timestamp): capture, session, audio-route and
    // environment lines only. Everything else stays out of the ZIP, notably periodic statistics and UI chatter.
    const size_t space = line.find(' ');
    const std::string message = space == std::string::npos ? line : line.substr(space + 1);
    static const char *const prefixes[] = {
        "Link 0.", "Link 1.", "Windows:", "Monitor ", "Window: hidden from stream", "WGC", "D3D11:", "Render:", "Fit:",
        "Capture cadence", "Session:", "video total", "Route '", "Audio:", "Input audio:", "NDI: runtime",
        "Tray: start requested", "Tray: stop requested", "Tray: restart", "Tray: launched", "Tray: exit",
        "Tray: shutting down", "Tray: automatic start", "Display:", "Video:", "Resources after stop"};
    for (const char *prefix : prefixes)
        if (message.rfind(prefix, 0) == 0)
            return true;
    return false;
}

std::string RelevantLines(const std::string &logText, size_t maxLines)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < logText.size()) {
        size_t end = logText.find('\n', start);
        if (end == std::string::npos)
            end = logText.size();
        std::string line = logText.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (IsRelevantLogLine(line))
            lines.push_back(std::move(line));
        start = end + 1;
    }
    std::string out;
    const size_t first = lines.size() > maxLines ? lines.size() - maxLines : 0;
    if (first > 0)
        Appendf(out, "(%zu earlier matching lines omitted)\n", first);
    for (size_t i = first; i < lines.size(); ++i)
        out += lines[i] + "\n";
    return out;
}

std::wstring LinkLogDirectory() { return KnownFolder(FOLDERID_LocalAppData) + L"\\Link\\logs"; }

std::vector<LogFile> ListLogs(const std::wstring &directory)
{
    std::vector<LogFile> logs;
    WIN32_FIND_DATAW found;
    HANDLE find = FindFirstFileW((directory + L"\\link-*.log").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE)
        return logs;
    do {
        if (found.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        LogFile log;
        log.path = directory + L"\\" + found.cFileName;
        log.name = Utf8(found.cFileName);
        log.lastWrite = (uint64_t(found.ftLastWriteTime.dwHighDateTime) << 32) | found.ftLastWriteTime.dwLowDateTime;
        log.size = (uint64_t(found.nFileSizeHigh) << 32) | found.nFileSizeLow;
        logs.push_back(std::move(log));
    } while (FindNextFileW(find, &found));
    FindClose(find);
    std::sort(logs.begin(), logs.end(), [](const LogFile &a, const LogFile &b) {
        return a.lastWrite != b.lastWrite ? a.lastWrite > b.lastWrite : a.name > b.name;
    });
    return logs;
}

std::string ReadShared(const std::wstring &path, uint64_t offset)
{
    // Read-only, sharing read/write/delete with Link, which keeps its log open.
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    std::string content;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && uint64_t(size.QuadPart) > offset) {
        LARGE_INTEGER position;
        position.QuadPart = LONGLONG(offset);
        SetFilePointerEx(file, position, nullptr, FILE_BEGIN);
        content.resize(size_t(uint64_t(size.QuadPart) - offset));
        DWORD read = 0;
        if (!ReadFile(file, content.data(), DWORD(content.size()), &read, nullptr))
            read = 0;
        content.resize(read);
    }
    CloseHandle(file);
    return content;
}

SessionState LogWatcher::Poll()
{
    const auto logs = ListLogs(directory_);
    if (logs.empty())
        return state_;
    if (logs.front().path != path_) { // Link was (re)started: a new log
        path_ = logs.front().path;
        name_ = logs.front().name;
        offset_ = 0;
        partial_.clear();
        state_ = SessionState::Unknown;
    }
    const std::string added = ReadShared(path_, offset_);
    offset_ += added.size();
    partial_ += added;
    const size_t lastNewline = partial_.rfind('\n');
    if (lastNewline != std::string::npos) {
        const SessionState latest = LastSessionState(partial_.substr(0, lastNewline + 1));
        if (latest != SessionState::Unknown)
            state_ = latest;
        partial_.erase(0, lastNewline + 1);
    }
    return state_;
}

// ---------------------------------------------------------------------------

bool IsRelevantProcess(const std::string &name)
{
    static const char *const exact[] = {
        "link.exe", "link-proto.exe",
        "obs64.exe", "obs32.exe", "obs.exe", "streamlabs obs.exe", "streamlabs desktop.exe", "xsplit.core.exe",
        "xsplitbroadcaster.exe", "vmix64.exe", "vmix.exe", "twitch studio.exe", "meld studio.exe",
        "discord.exe", "discordptb.exe", "discordcanary.exe",
        "nvidia overlay.exe", "nvidia share.exe", "nvsphelper64.exe", "nvidia app.exe", "nvidia geforce experience.exe",
        "amdrsserv.exe", "radeonsoftware.exe", "amdow.exe", "amdrssrcext.exe",
        "gamebar.exe", "gamebarftserver.exe", "gamebarpresencewriter.exe", "broadcastdvrserver.exe",
        "medal.exe", "medalencoder.exe", "overwolf.exe", "overwolfbrowser.exe", "insightscapture.exe", "outplayed.exe",
        "rustdesk.exe", "anydesk.exe", "teamviewer.exe", "parsecd.exe", "sunshine.exe", "chrome remote desktop host.exe",
        "remoting_host.exe", "steam.exe", "steamwebhelper.exe",
        "snippingtool.exe", "screenclippinghost.exe", "sharex.exe", "bdcam.exe", "bandicam.exe", "action.exe", "fraps.exe",
        "msteams.exe", "teams.exe", "ms-teams.exe", "zoom.exe", "slack.exe",
        "chrome.exe", "msedge.exe", "firefox.exe", "opera.exe", "brave.exe", "vivaldi.exe",
        "ndi screen capture.exe", "ndi screen capture hx.exe", "screen capture hx.exe", "ndi studio monitor.exe",
        "magnify.exe", "displayfusion.exe", "wallpaper64.exe", "lively.exe"};
    for (const char *candidate : exact)
        if (name == candidate)
            return true;
    for (const char *keyword : {"capture", "record", "screencast", "screenshot"})
        if (name.find(keyword) != std::string::npos)
            return true;
    return false;
}

std::set<std::string> RelevantProcesses()
{
    std::set<std::string> names;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return names;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        const std::string name = Lower(Utf8(entry.szExeFile));
        if (IsRelevantProcess(name))
            names.insert(name);
    }
    CloseHandle(snapshot);
    return names;
}

bool LinkRunning() { return RelevantProcesses().count("link.exe") > 0; }

std::string ForegroundState()
{
    QUERY_USER_NOTIFICATION_STATE state{};
    const char *name = "unknown";
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        switch (state) {
        case QUNS_NOT_PRESENT: name = "not present (locked, screen saver or another user)"; break;
        case QUNS_BUSY: name = "full-screen app"; break;
        case QUNS_RUNNING_D3D_FULL_SCREEN: name = "exclusive Direct3D full screen"; break;
        case QUNS_PRESENTATION_MODE: name = "presentation mode"; break;
        case QUNS_ACCEPTS_NOTIFICATIONS: name = "normal desktop"; break;
        case QUNS_QUIET_TIME: name = "quiet time"; break;
        case QUNS_APP: name = "Store app full screen"; break;
        }
    }
    std::string app = "none";
    DWORD pid = 0;
    if (HWND window = GetForegroundWindow(); window && GetWindowThreadProcessId(window, &pid) && pid) {
        if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t path[MAX_PATH];
            DWORD length = MAX_PATH;
            if (QueryFullProcessImageNameW(process, 0, path, &length))
                app = Basename(std::wstring(path, length));
            CloseHandle(process);
        }
    }
    return std::string(name) + ", foreground app " + app;
}

// ---------------------------------------------------------------------------

std::string WindowsReport()
{
    using RtlGetVersionFn = LONG(WINAPI *)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW version{sizeof(version)};
    if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
        fn(&version);
    const std::wstring key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    DWORD ubr = 0;
    RegDword(HKEY_LOCAL_MACHINE, key, L"UBR", ubr);
    std::string out;
    Appendf(out, "Windows %s %s, build %lu.%lu, edition %s (%s)\n", version.dwBuildNumber >= 22000 ? "11" : "10",
            RegText(HKEY_LOCAL_MACHINE, key, L"DisplayVersion").c_str(), version.dwBuildNumber, ubr,
            RegText(HKEY_LOCAL_MACHINE, key, L"EditionID").c_str(), RegText(HKEY_LOCAL_MACHINE, key, L"InstallationType").c_str());
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    Appendf(out, "This session: %s (session %lu, console session %lu)\n",
            GetSystemMetrics(SM_REMOTESESSION) ? "REMOTE (Remote Desktop)" : "local", session, WTSGetActiveConsoleSessionId());
    out += "This collector runs as administrator: " + ProcessElevation(GetCurrentProcess()) + "\n";
    return out;
}

std::string LinkReport(const Sanitizer &sanitizer)
{
    std::string out;
    bool installed = false;
    for (const auto &[root, view] : {std::pair{HKEY_CURRENT_USER, 0}, std::pair{HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY}, std::pair{HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY}}) {
        const std::wstring uninstall = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
        HKEY handle = nullptr;
        if (RegOpenKeyExW(root, uninstall.c_str(), 0, KEY_READ | view, &handle) != ERROR_SUCCESS)
            continue;
        wchar_t name[256];
        for (DWORD i = 0;; ++i) {
            DWORD length = DWORD(std::size(name));
            if (RegEnumKeyExW(handle, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            const std::string display = RegText(handle, name, L"DisplayName");
            if (display != "Link")
                continue;
            installed = true;
            Appendf(out, "Installed: %s %s (%s, installed %s) at %s\n", display.c_str(),
                    RegText(handle, name, L"DisplayVersion").c_str(), root == HKEY_CURRENT_USER ? "this user" : "all users",
                    OrNotSet(RegText(handle, name, L"InstallDate")).c_str(),
                    sanitizer.Apply(RegText(handle, name, L"InstallLocation")).c_str());
        }
        RegCloseKey(handle);
    }
    if (!installed)
        out += "Installed: no Link uninstall entry found\n";

    bool running = false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry{sizeof(entry)};
        for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
            const std::string name = Lower(Utf8(entry.szExeFile));
            if (name != "link.exe")
                continue;
            running = true;
            DWORD session = 0;
            ProcessIdToSessionId(entry.th32ProcessID, &session);
            std::string path = "unknown", version = "unknown", elevated = "unknown", started = "unknown";
            if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID)) {
                wchar_t image[MAX_PATH];
                DWORD length = MAX_PATH;
                if (QueryFullProcessImageNameW(process, 0, image, &length)) {
                    path = sanitizer.Apply(Utf8(std::wstring(image, length)));
                    version = FileVersion(std::wstring(image, length));
                }
                elevated = ProcessElevation(process);
                FILETIME created, exited, kernel, user;
                if (GetProcessTimes(process, &created, &exited, &kernel, &user))
                    started = FormatFileTime((uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime);
                CloseHandle(process);
            }
            Appendf(out, "Running: %s pid %lu | version %s | started %s | session %lu%s | administrator: %s | %s\n",
                    name.c_str(), entry.th32ProcessID, version.c_str(), started.c_str(), session,
                    session == WTSGetActiveConsoleSessionId() ? " (console)" : " (NOT the console session)",
                    elevated.c_str(), path.c_str());
        }
        CloseHandle(snapshot);
    }
    if (!running)
        out += "Running: Link is not running right now\n";

    // Only the capture-related keys of Link's settings (never audio app lists or names).
    const std::wstring ini = KnownFolder(FOLDERID_RoamingAppData) + L"\\Link\\settings.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        out += "Settings: no settings.ini found\n";
    } else {
        out += "Settings [Stream]:";
        for (const wchar_t *keyName : {L"Display", L"Monitor", L"Width", L"Height", L"FPS", L"Fit", L"Cursor"}) {
            wchar_t value[512] = {}; // Display is a monitor device path (model and port, no personal data)
            GetPrivateProfileStringW(L"Stream", keyName, L"(default)", value, DWORD(std::size(value)), ini.c_str());
            Appendf(out, " %s=%s", Utf8(keyName).c_str(), Utf8(value).c_str());
        }
        out += "\n";
    }
    return out;
}

std::string CaptureApiReport()
{
    std::string out;
    try {
        using winrt::Windows::Foundation::Metadata::ApiInformation;
        const wchar_t *session = L"Windows.Graphics.Capture.GraphicsCaptureSession";
        Appendf(out, "Windows Graphics Capture supported: %s | IsBorderRequired API: %s | GraphicsCaptureAccess API: %s\n",
                winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported() ? "yes" : "no",
                ApiInformation::IsPropertyPresent(session, L"IsBorderRequired") ? "yes" : "no",
                ApiInformation::IsTypePresent(L"Windows.Graphics.Capture.GraphicsCaptureAccess") ? "yes" : "no");
    } catch (winrt::hresult_error const &e) {
        Appendf(out, "Windows Graphics Capture API query failed 0x%08X\n", uint32_t(e.code().value));
    }
    return out;
}

std::string GraphicsReport()
{
    std::string out;
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) {
        return "GPU: DXGI not available\n";
    }
    for (UINT a = 0;; ++a) {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        LARGE_INTEGER driver{};
        const bool hasDriver = SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver));
        Appendf(out, "GPU %u: %s | vendor %04X device %04X | %llu MB dedicated | driver %s%s\n", a, Utf8(desc.Description).c_str(),
                desc.VendorId, desc.DeviceId, static_cast<unsigned long long>(desc.DedicatedVideoMemory / 1048576),
                hasDriver ? (std::to_string(HIWORD(driver.HighPart)) + "." + std::to_string(LOWORD(driver.HighPart)) + "." +
                             std::to_string(HIWORD(driver.LowPart)) + "." + std::to_string(LOWORD(driver.LowPart))).c_str()
                          : "unknown",
                (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " | software adapter" : "");
        for (UINT o = 0;; ++o) {
            IDXGIOutput *output = nullptr;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_OUTPUT_DESC outputDesc{};
            output->GetDesc(&outputDesc);
            Appendf(out, "  drives %s%s\n", Utf8(outputDesc.DeviceName).c_str(), outputDesc.AttachedToDesktop ? "" : " (not on desktop)");
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
    DWORD value = 0;
    Appendf(out, "Hardware-accelerated GPU scheduling (HwSchMode): %s\n",
            RegDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode", value)
                ? (value == 2 ? "on (2)" : value == 1 ? "off (1)" : std::to_string(value).c_str())
                : "not set");
    Appendf(out, "Multiplane overlay override (Dwm OverlayTestMode): %s\n",
            RegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"OverlayTestMode", value)
                ? (std::to_string(value) + (value == 5 ? " (MPO disabled)" : "")).c_str()
                : "not set");
    return out;
}

std::string MonitorReport()
{
    std::string out;
    UINT32 pathCount = 0, modeCount = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 3 && status == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
            break;
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
    }
    std::map<std::wstring, std::string> details;
    if (status == ERROR_SUCCESS) {
        paths.resize(pathCount);
        for (const auto &path : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id};
            DisplayConfigGetDeviceInfo(&source.header);
            DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
            target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), path.targetInfo.adapterId, path.targetInfo.id};
            DisplayConfigGetDeviceInfo(&target.header);
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
            color.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(color), path.targetInfo.adapterId, path.targetInfo.id};
            const bool hasColor = DisplayConfigGetDeviceInfo(&color.header) == ERROR_SUCCESS;
            const char *connection = "other";
            switch (target.outputTechnology) {
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI: connection = "HDMI"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: connection = "DisplayPort"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED: connection = "embedded DisplayPort (laptop panel)"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL: connection = "internal (laptop panel)"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI: connection = "DVI"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15: connection = "VGA"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EXTERNAL: connection = "USB-C/UDI"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED: connection = "INDIRECT (USB/dock display driver)"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL: connection = "VIRTUAL display driver"; break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST: connection = "Miracast"; break;
            default: break;
            }
            std::string text;
            Appendf(text, "%s | %s | %.2f Hz | HDR %s", Utf8(target.monitorFriendlyDeviceName).c_str(), connection,
                    path.targetInfo.refreshRate.Denominator ? double(path.targetInfo.refreshRate.Numerator) / path.targetInfo.refreshRate.Denominator : 0.0,
                    !hasColor ? "unknown" : !color.advancedColorSupported ? "not supported" : color.advancedColorEnabled ? "ON" : "off");
            details[source.viewGdiDeviceName] = text;
        }
    }

    struct Context { std::string *out; std::map<std::wstring, std::string> *details; int index; } context{&out, &details, 0};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto &c = *reinterpret_cast<Context *>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            GetMonitorInfoW(monitor, &info);
            UINT dpiX = 96, dpiY = 96;
            GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
            const auto detail = c.details->find(info.szDevice);
            Appendf(*c.out, "Monitor %d: %s %ldx%ld at (%ld,%ld)%s | scale %u%% | %s\n", c.index++, Utf8(info.szDevice).c_str(),
                    info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top, info.rcMonitor.left,
                    info.rcMonitor.top, (info.dwFlags & MONITORINFOF_PRIMARY) ? " PRIMARY" : "", dpiX * 100 / 96,
                    detail == c.details->end() ? "no display-config details" : detail->second.c_str());
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&context));
    out += "(Link's Display setting: the selected display's device path, empty = main display when streaming starts;\n"
           " Monitor is the index used by 0.4.1 and earlier: -1 = primary, otherwise the position in Windows' order above)\n";
    return out;
}

std::string GameCaptureSettingsReport()
{
    std::string out;
    auto dword = [](HKEY root, const wchar_t *key, const wchar_t *name) {
        DWORD value = 0;
        return RegDword(root, key, name, value) ? std::to_string(value) : std::string("not set");
    };
    Appendf(out, "Game DVR (GameConfigStore GameDVR_Enabled): %s | Xbox Game Bar captures (AppCaptureEnabled): %s | background recording (HistoricalCaptureEnabled): %s\n",
            dword(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_Enabled").c_str(),
            dword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled").c_str(),
            dword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"HistoricalCaptureEnabled").c_str());
    return out;
}

} // namespace linkdiag
