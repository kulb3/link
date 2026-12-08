// Link
#include "settings.h"

#include "common.h"

#include <shlobj.h>

#include <mutex>
#include <vector>

namespace link {

namespace {

constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kStartupApprovedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr wchar_t kRunValue[] = L"Link";
constexpr wchar_t kDataFolder[] = L"\\Link"; // %APPDATA% / %LOCALAPPDATA% subfolder

constexpr wchar_t kDefaultSettings[] =
    L"; Link settings. Changes apply the next time streaming starts.\r\n"
    L"; Link sends your screen and audio as NDI® sources. NDI® is a registered trademark of Vizrt NDI AB.\r\n"
    L"; About NDI: https://ndi.video/\r\n"
    L"\r\n"
    L"[Stream]\r\n"
    L"; NDI name of the main source (video + all desktop audio)\r\n"
    L"Name=Link\r\n"
    L"; Output size and frame rate sent to the Streaming PC (FPS 60, 90 or 120; the capture cadence is\r\n"
    L"; chosen automatically for the frame rate)\r\n"
    L"Width=1920\r\n"
    L"Height=1080\r\n"
    L"FPS=90\r\n"
    L"; fit = keep aspect ratio with black bars, stretch = fill the frame\r\n"
    L"Fit=fit\r\n"
    L"; Display to capture (set in Settings): empty = the main display when streaming starts. A selected\r\n"
    L"; display that is not connected is never replaced by another one: Link sends black instead.\r\n"
    L"Display=\r\n"
    L"; 1 = include the mouse cursor in the picture\r\n"
    L"Cursor=1\r\n"
    L"; 1 = include all desktop audio in the main source\r\n"
    L"DesktopAudio=1\r\n"
    L"\r\n"
    L"[AudioRoutes]\r\n"
    L"; Each line adds a separate audio-only NDI source carrying only these applications\r\n"
    L"; (child processes included):   Route Name=app.exe[,other.exe]\r\n"
    L"; Game Audio=game.exe\r\n"
    L"; Voice Audio=discord.exe\r\n"
    L"\r\n"
    L"[InputAudio]\r\n"
    L"; 1 = send a Windows audio input device (microphone, line-in, audio interface) as its own\r\n"
    L"; audio-only NDI source\r\n"
    L"Enabled=0\r\n"
    L"; NDI name of the input audio source\r\n"
    L"Name=Link Input\r\n"
    L"; Windows device ID of the input (empty: the default input device; choose it in Link Settings)\r\n"
    L"Device=\r\n"
    L"\r\n"
    L"[Startup]\r\n"
    L"; 1 = start streaming automatically when Link is launched with Windows\r\n"
    L"StartStreamingAtLogon=0\r\n"
    L"\r\n"
    L"[Window]\r\n"
    L"; 1 = hide the Link window from screen capture, so it never appears in the stream\r\n"
    L"HideFromStream=0\r\n"
    L"\r\n"
    L"[Advanced]\r\n"
    L"; Troubleshooting only - leave these empty / at their defaults unless you know you need to change them.\r\n"
    L"; Folder containing Processing.NDI.Lib.x64.dll (empty: the installed NDI 6 Runtime, last the Link.exe folder)\r\n"
    L"NdiRuntimeDir=\r\n"
    L"; NDI configuration folder for Link only (empty: the NDI configuration made with NDI Access Manager)\r\n"
    L"NdiConfigDir=\r\n"
    L"; Mixing delay for app audio sources in ms (10-500)\r\n"
    L"AudioRouteLatencyMs=30\r\n";

std::wstring KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &path)))
        result = path;
    CoTaskMemFree(path);
    return result;
}

std::wstring ExecutablePath()
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

std::wstring Trim(const std::wstring &text)
{
    const size_t begin = text.find_first_not_of(L" \t");
    if (begin == std::wstring::npos)
        return {};
    return text.substr(begin, text.find_last_not_of(L" \t") - begin + 1);
}

std::string Narrow(const std::wstring &text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring Expand(const std::wstring &text)
{
    wchar_t expanded[MAX_PATH] = {};
    return ExpandEnvironmentStringsW(text.c_str(), expanded, MAX_PATH) ? std::wstring(expanded) : text;
}

std::wstring ExpectedRunCommand() { return L"\"" + ExecutablePath() + L"\" --autostart"; }

// One lock around every read and write of the settings file (see settings.h, LoadSettings).
std::recursive_mutex &SettingsLock()
{
    static std::recursive_mutex lock;
    return lock;
}

} // namespace

std::string SanitizeRouteName(const std::string &name)
{
    std::string out;
    for (char c : name)
        out += (c == '=' || c == ',') ? '-' : c;
    size_t begin = 0;
    while (begin < out.size() && (out[begin] == ';' || out[begin] == '#' || out[begin] == '[' || out[begin] == ' ' || out[begin] == '\t'))
        ++begin;
    out.erase(0, begin);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t'))
        out.pop_back();
    return out;
}

bool IsValidRouteExecutable(const std::wstring &exe)
{
    return !exe.empty() && exe.find_first_of(L",=\\/:*?\"<>|") == std::wstring::npos;
}

std::wstring RoamingDataDir()
{
    const std::wstring dir = KnownFolder(FOLDERID_RoamingAppData) + kDataFolder;
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring LocalDataDir()
{
    const std::wstring dir = KnownFolder(FOLDERID_LocalAppData) + kDataFolder;
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}


std::wstring SettingsPath() { return RoamingDataDir() + L"\\settings.ini"; }

std::wstring LogDirectory()
{
    const std::wstring dir = LocalDataDir() + L"\\logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

namespace {

bool IsTrayLogName(const wchar_t *name) // link-YYYYMMDD-HHMMSS.log
{
    if (wcslen(name) != 24 || _wcsnicmp(name, L"link-", 5) != 0 || name[13] != L'-' || _wcsicmp(name + 20, L".log") != 0)
        return false;
    for (int i = 5; i < 20; ++i) {
        if (i != 13 && (name[i] < L'0' || name[i] > L'9'))
            return false;
    }
    return true;
}

uint64_t FileTimeValue(const FILETIME &time) { return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime; }

} // namespace

LogRetentionResult PruneLogs(const std::wstring &dir, const std::wstring &activeName, const LogRetentionPolicy &policy,
                             uint64_t nowFileTime)
{
    struct LogFile {
        std::wstring name;
        uint64_t lastWrite;
        uint64_t size;
    };
    std::vector<LogFile> logs;
    WIN32_FIND_DATAW found;
    HANDLE find = FindFirstFileW((dir + L"\\link-*.log").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((found.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
                !IsTrayLogName(found.cFileName) || _wcsicmp(found.cFileName, activeName.c_str()) == 0)
                continue;
            logs.push_back({found.cFileName, FileTimeValue(found.ftLastWriteTime),
                            (uint64_t(found.nFileSizeHigh) << 32) | found.nFileSizeLow});
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    std::sort(logs.begin(), logs.end(), [](const LogFile &a, const LogFile &b) {
        return a.lastWrite != b.lastWrite ? a.lastWrite > b.lastWrite : _wcsicmp(a.name.c_str(), b.name.c_str()) > 0;
    });

    if (nowFileTime == 0) {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        nowFileTime = FileTimeValue(now);
    }
    const uint64_t maxAge = uint64_t(std::max(policy.maxAgeDays, 0)) * 24 * 3600 * 10'000'000ull;
    LogRetentionResult result;
    bool budgetSpent = false;
    for (size_t i = 0; i < logs.size(); ++i) {
        const LogFile &log = logs[i];
        bool keep = i < policy.keepNewest || log.lastWrite >= nowFileTime || nowFileTime - log.lastWrite <= maxAge;
        if (keep && i > 0 &&
            (budgetSpent || result.kept >= policy.maxFiles || result.keptBytes + log.size > policy.maxTotalBytes)) {
            keep = false;
            budgetSpent = true;
        }
        if (keep) {
            result.kept++;
            result.keptBytes += log.size;
        } else if (DeleteFileW((dir + L"\\" + log.name).c_str())) {
            result.deleted++;
            result.deletedBytes += log.size;
        } else {
            result.failed++;
        }
    }
    return result;
}

const wchar_t *DefaultSettingsText() { return kDefaultSettings; }

bool EnsureSettingsFile(const std::wstring &path)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false; // exists (or cannot be created)
    // UTF-16 LE with BOM so the profile APIs keep non-ASCII names intact.
    const wchar_t bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(file, &bom, sizeof(bom), &written, nullptr);
    WriteFile(file, kDefaultSettings, DWORD(wcslen(kDefaultSettings) * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
    Logf("Settings: created %ls with defaults", path.c_str());
    return true;
}

bool ParseAudioRoute(const std::wstring &spec, AudioRouteConfig &route)
{
    std::wstring list = spec;
    route = AudioRouteConfig{};
    if (const size_t eq = spec.find(L'='); eq != std::wstring::npos) {
        route.name = Narrow(Trim(spec.substr(0, eq)));
        list = spec.substr(eq + 1);
    }
    for (size_t begin = 0; begin <= list.size();) {
        size_t end = list.find(L',', begin);
        if (end == std::wstring::npos)
            end = list.size();
        const std::wstring item = Trim(list.substr(begin, end - begin));
        if (!item.empty())
            route.executables.push_back(item);
        begin = end + 1;
    }
    if (route.executables.empty())
        return !route.name.empty(); // a named route without apps yet (kept for the Settings UI)
    if (route.name.empty()) {
        std::wstring stem = route.executables.front();
        if (stem.size() > 4 && _wcsicmp(stem.c_str() + stem.size() - 4, L".exe") == 0)
            stem.resize(stem.size() - 4);
        route.name = "Link " + Narrow(stem);
    }
    return true;
}

void LoadSettings(const std::wstring &path, SessionConfig &config, StartupSettings &startup)
{
    std::lock_guard lock(SettingsLock());
    auto text = [&](const wchar_t *section, const wchar_t *key, const wchar_t *fallback) {
        wchar_t value[1024] = {};
        GetPrivateProfileStringW(section, key, fallback, value, 1024, path.c_str());
        return Trim(value);
    };
    auto number = [&](const wchar_t *section, const wchar_t *key, double fallback) {
        const std::wstring value = text(section, key, L"");
        return value.empty() ? fallback : _wtof(value.c_str());
    };

    config = SessionConfig{};
    const std::wstring name = text(L"Stream", L"Name", L"Link");
    config.mainName = name.empty() ? "Link" : Narrow(name);

    VideoConfig &video = config.video;
    const int width = int(number(L"Stream", L"Width", 1920)), height = int(number(L"Stream", L"Height", 1080));
    if (width >= 64 && height >= 64 && width % 2 == 0 && width <= 7680 && height <= 4320) {
        video.width = width;
        video.height = height;
    } else {
        Logf("Settings: invalid output size %dx%d (width must be even); using %dx%d", width, height, video.width,
             video.height);
    }
    const std::wstring fps = text(L"Stream", L"FPS", L"90");
    const int num = _wtoi(fps.c_str());
    const size_t slash = fps.find(L'/');
    const int den = slash == std::wstring::npos ? 1 : _wtoi(fps.c_str() + slash + 1);
    if (num > 0 && den > 0 && double(num) / den <= 240) {
        video.fpsNum = num;
        video.fpsDen = den;
    } else {
        Logf("Settings: invalid FPS '%ls'; using %d", fps.c_str(), video.fpsNum);
    }
    video.stretch = _wcsicmp(text(L"Stream", L"Fit", L"fit").c_str(), L"stretch") == 0;
    video.displayId = text(L"Stream", L"Display", L"");
    video.monitorIndex = int(number(L"Stream", L"Monitor", -1)); // legacy (0.4.1 and earlier)
    video.cursor = number(L"Stream", L"Cursor", 1) != 0;
    video.minUpdateInterval100ns = -1; // capture cadence is chosen automatically from the frame rate
    config.desktopAudio = number(L"Stream", L"DesktopAudio", 1) != 0;

    const int latency = std::clamp(int(number(L"Advanced", L"AudioRouteLatencyMs", 30)), 10, 500);
    std::vector<wchar_t> section(32768);
    const DWORD length = GetPrivateProfileSectionW(L"AudioRoutes", section.data(), DWORD(section.size()), path.c_str());
    for (const wchar_t *line = section.data(); line < section.data() + length && *line; line += wcslen(line) + 1) {
        const std::wstring entry = Trim(line);
        if (entry.empty() || entry[0] == L';' || entry[0] == L'#')
            continue;
        AudioRouteConfig route;
        if (!ParseAudioRoute(entry, route)) {
            Logf("Settings: ignoring audio route '%ls' (no application)", entry.c_str());
            continue;
        }
        route.latencyMs = latency;
        config.routes.push_back(route);
    }

    // Optional input audio source; missing section = off (settings files from earlier versions).
    config.input.enabled = number(L"InputAudio", L"Enabled", 0) != 0;
    const std::wstring inputName = text(L"InputAudio", L"Name", L"Link Input");
    config.input.name = inputName.empty() ? "Link Input" : Narrow(inputName);
    config.input.deviceId = text(L"InputAudio", L"Device", L"");

    config.ndiRuntimeDir = Expand(text(L"Advanced", L"NdiRuntimeDir", L""));
    config.ndiConfigDir = Expand(text(L"Advanced", L"NdiConfigDir", L""));
    startup.startStreamingAtLogon = number(L"Startup", L"StartStreamingAtLogon", 0) != 0;
    startup.hideWindowFromStream = number(L"Window", L"HideFromStream", 0) != 0;
}

bool SaveStartStreamingAtLogon(const std::wstring &path, bool enabled)
{
    std::lock_guard lock(SettingsLock());
    return WritePrivateProfileStringW(L"Startup", L"StartStreamingAtLogon", enabled ? L"1" : L"0", path.c_str()) != 0;
}

bool SaveHideWindowFromStream(const std::wstring &path, bool enabled)
{
    std::lock_guard lock(SettingsLock());
    return WritePrivateProfileStringW(L"Window", L"HideFromStream", enabled ? L"1" : L"0", path.c_str()) != 0;
}

bool SaveSetting(const std::wstring &path, const wchar_t *section, const wchar_t *key, const std::wstring &value)
{
    std::lock_guard lock(SettingsLock());
    return WritePrivateProfileStringW(section, key, value.c_str(), path.c_str()) != 0;
}

bool SaveVideoSettings(const std::wstring &path, const SessionConfig &config)
{
    std::lock_guard lock(SettingsLock()); // all keys of the size/rate/display change become visible together
    const VideoConfig &v = config.video;
    const std::wstring fps = v.fpsDen == 1 ? std::to_wstring(v.fpsNum)
                                           : std::to_wstring(v.fpsNum) + L"/" + std::to_wstring(v.fpsDen);
    const bool ok = SaveSetting(path, L"Stream", L"Width", std::to_wstring(v.width)) &&
                    SaveSetting(path, L"Stream", L"Height", std::to_wstring(v.height)) &&
                    SaveSetting(path, L"Stream", L"FPS", fps) &&
                    SaveSetting(path, L"Stream", L"Fit", v.stretch ? L"stretch" : L"fit") &&
                    SaveSetting(path, L"Stream", L"Display", v.displayId) &&
                    SaveSetting(path, L"Stream", L"Monitor", std::to_wstring(v.monitorIndex));
    WritePrivateProfileStringW(L"Stream", L"MinUpdateIntervalMs", nullptr, path.c_str()); // legacy key: now automatic
    return ok;
}

bool SaveInputAudio(const std::wstring &path, const InputAudioConfig &input)
{
    std::lock_guard lock(SettingsLock());
    const int size = MultiByteToWideChar(CP_UTF8, 0, input.name.c_str(), -1, nullptr, 0);
    std::wstring name(size_t(std::max(size, 1)) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.name.c_str(), -1, name.data(), size);
    return SaveSetting(path, L"InputAudio", L"Enabled", input.enabled ? L"1" : L"0") &&
           SaveSetting(path, L"InputAudio", L"Name", name) && SaveSetting(path, L"InputAudio", L"Device", input.deviceId);
}

bool SaveAudioRoutes(const std::wstring &path, const std::vector<AudioRouteConfig> &routes)
{
    std::lock_guard lock(SettingsLock());
    // A profile section is written as "line\0line\0\0"; the comment lines are kept for hand editing.
    std::wstring section = L"; Each line adds a separate audio-only NDI source carrying only these applications";
    section.push_back(L'\0');
    section += L"; (child processes included):   Route Name=app.exe[,other.exe]";
    section.push_back(L'\0');
    for (const auto &route : routes) {
        // A name or app that would split or hide the line cannot be written as is (the Settings page has already
        // applied the same rules; this keeps a hand-made or older config from losing a route on the next save).
        std::string safeName = SanitizeRouteName(route.name);
        if (safeName.empty())
            safeName = "Audio Source";
        const int size = MultiByteToWideChar(CP_UTF8, 0, safeName.c_str(), -1, nullptr, 0);
        std::wstring name(size_t(std::max(size, 1)) - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, safeName.c_str(), -1, name.data(), size);
        std::wstring line = name + L"=";
        bool first = true;
        for (const auto &exe : route.executables) {
            if (!IsValidRouteExecutable(exe)) {
                Logf("Settings: audio route '%s': application '%ls' not saved (',' or '=' in the name)", safeName.c_str(), exe.c_str());
                continue;
            }
            line += (first ? L"" : L",") + exe;
            first = false;
        }
        section += line;
        section.push_back(L'\0');
    }
    section.push_back(L'\0');
    return WritePrivateProfileSectionW(L"AudioRoutes", section.c_str(), path.c_str()) != 0;
}

bool MigrateLegacyDisplay(SessionConfig &config, const std::vector<DisplayInfo> &displays)
{
    VideoConfig &v = config.video;
    if (!v.displayId.empty() || v.monitorIndex < 0 || v.monitorIndex >= int(displays.size()))
        return false;
    v.displayId = displays[size_t(v.monitorIndex)].id;
    v.monitorIndex = -1;
    return true;
}

std::string SessionFingerprint(const SessionConfig &config)
{
    const VideoConfig &v = config.video;
    std::string text = config.mainName + "|" + std::to_string(v.width) + "x" + std::to_string(v.height) + "@" +
                       std::to_string(v.fpsNum) + "/" + std::to_string(v.fpsDen) + (v.stretch ? "|stretch" : "|fit") +
                       "|m" + std::to_string(v.monitorIndex) + "|d" + Narrow(v.displayId) + (v.cursor ? "|c" : "|nc") +
                       (config.desktopAudio ? "|da" : "|noda");
    for (const auto &route : config.routes) {
        if (route.executables.empty())
            continue; // not started by the session
        text += "|route:" + route.name + "=";
        for (const auto &exe : route.executables)
            text += Narrow(exe) + ",";
    }
    if (config.input.enabled)
        text += "|input:" + config.input.name + "=" + Narrow(config.input.deviceId);
    return text;
}

bool IsLaunchWithWindowsEnabled(bool *disabledInWindows)
{
    if (disabledInWindows)
        *disabledInWindows = false;
    wchar_t command[1024] = {};
    DWORD size = sizeof(command);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, command, &size) != ERROR_SUCCESS)
        return false;
    if (disabledInWindows) {
        BYTE approved[12] = {};
        DWORD approvedSize = sizeof(approved);
        if (RegGetValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue, RRF_RT_REG_BINARY, nullptr, approved,
                         &approvedSize) == ERROR_SUCCESS &&
            approvedSize > 0)
            *disabledInWindows = (approved[0] & 1) != 0; // odd first byte = disabled by the user
    }
    return true;
}

bool RepairLaunchWithWindows()
{
    wchar_t command[1024] = {};
    DWORD size = sizeof(command);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, command, &size) != ERROR_SUCCESS ||
        _wcsicmp(command, ExpectedRunCommand().c_str()) == 0)
        return false;
    Logf("Settings: the launch-with-Windows entry pointed at another executable; now at this one");
    return SetLaunchWithWindows(true);
}

bool SetLaunchWithWindows(bool enabled)
{
    LSTATUS result;
    if (enabled) {
        const std::wstring command = ExpectedRunCommand();
        result = RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, REG_SZ, command.c_str(),
                                 DWORD((command.size() + 1) * sizeof(wchar_t)));
    } else {
        result = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue);
        if (result == ERROR_FILE_NOT_FOUND)
            result = ERROR_SUCCESS;
    }
    Logf("Settings: launch with Windows %s%s", enabled ? "enabled" : "disabled",
         result == ERROR_SUCCESS ? "" : " (registry update failed)");
    return result == ERROR_SUCCESS;
}

} // namespace link
