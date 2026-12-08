// Link
#pragma once

#include "display_identity.h"
#include "session.h"

#include <string>

namespace link {

struct StartupSettings {
    bool startStreamingAtLogon = false; // only applies when launched with Windows (--autostart)
    bool hideWindowFromStream = false;  // [Window] HideFromStream: the window is excluded from screen capture
};

std::wstring RoamingDataDir(); // %APPDATA%\Link (created if missing)
std::wstring LocalDataDir();   // %LOCALAPPDATA%\Link (created if missing)
std::wstring SettingsPath();   // %APPDATA%\Link\settings.ini
std::wstring LogDirectory();   // %LOCALAPPDATA%\Link\logs

// Log cleanup at tray startup. Only "link-YYYYMMDD-HHMMSS.log" files in `dir` are considered, and the
// active log (`activeName`) is never touched. Previous logs are ranked newest first by last write: one is
// deleted when it is older than maxAgeDays (the keepNewest most recent are exempt, so the last sessions
// survive a long break), or when keeping it would exceed maxFiles or maxTotalBytes (the most recent
// previous log is always kept). Once the count or size budget is spent, every older log goes too.
struct LogRetentionPolicy {
    int maxAgeDays = 14;
    size_t keepNewest = 5;
    size_t maxFiles = 100;
    uint64_t maxTotalBytes = 100ull * 1024 * 1024;
};
struct LogRetentionResult {
    size_t kept = 0, deleted = 0, failed = 0; // failed: could not be deleted (in use, read-only); left in place
    uint64_t keptBytes = 0, deletedBytes = 0;
};
LogRetentionResult PruneLogs(const std::wstring &dir, const std::wstring &activeName,
                             const LogRetentionPolicy &policy = {}, uint64_t nowFileTime = 0); // 0 = now (UTC)

// Creates the settings file with the defaults if missing. Returns true when it was created (first run of Link).
bool EnsureSettingsFile(const std::wstring &path);
const wchar_t *DefaultSettingsText(); // the commented defaults written to a new settings file
// Reads the settings file; invalid values fall back to defaults with a log warning. Load and the Save*
// functions below hold one process-wide lock: a Start on the controller thread that re-reads the file
// never sees half of a multi-key save from the Settings page (for example a new Width with the old Height).
void LoadSettings(const std::wstring &path, SessionConfig &config, StartupSettings &startup);
bool SaveStartStreamingAtLogon(const std::wstring &path, bool enabled); // the user's own switch only
bool SaveHideWindowFromStream(const std::wstring &path, bool enabled);  // [Window] HideFromStream
bool SaveSetting(const std::wstring &path, const wchar_t *section, const wchar_t *key, const std::wstring &value);
bool SaveVideoSettings(const std::wstring &path, const SessionConfig &config); // size, FPS, fit, monitor
bool SaveAudioRoutes(const std::wstring &path, const std::vector<AudioRouteConfig> &routes);
bool SaveInputAudio(const std::wstring &path, const InputAudioConfig &input); // [InputAudio] Enabled, Name, Device

// Settings from 0.4.1 and earlier name the display by its position (Monitor=N), which can point at another
// display once the order changes. While N names an attached display, this turns it into that display's
// identity (Display=<id>, Monitor=-1) in `config`; the caller saves it. Returns true when it did.
bool MigrateLegacyDisplay(SessionConfig &config, const std::vector<DisplayInfo> &displays);

// Everything that requires a restart when it differs from the running session.
std::string SessionFingerprint(const SessionConfig &config);

// "Name=a.exe,b.exe" or "a.exe,b.exe" (then named "Link <a>"). "Name=" (no apps yet) is accepted;
// returns false only when there is neither a name nor an executable.
bool ParseAudioRoute(const std::wstring &spec, AudioRouteConfig &route);
// Route lines are "Name=app.exe,other.exe": a route name may not contain '=' or ',' nor start with ';', '#'
// or '[' (they become '-' / are dropped, surrounding blanks trimmed), and an application name may not contain
// ',' or '=' (or path characters). Applied at commit time in Settings and again by SaveAudioRoutes.
std::string SanitizeRouteName(const std::string &name);
bool IsValidRouteExecutable(const std::wstring &exe);

// Launch with Windows through the per-user Run entry. `disabledInWindows` reports whether the user
// disabled the entry in Windows (Task Manager / Settings > Apps > Startup), which Link does not override.
// A read only: it never changes the entry, so another copy (a test harness, a second build) cannot take it over.
bool IsLaunchWithWindowsEnabled(bool *disabledInWindows = nullptr);
bool SetLaunchWithWindows(bool enabled);
// At the tray's own start: when the entry exists but names another executable (the installation moved), point it
// at this one. Returns true when it changed the entry.
bool RepairLaunchWithWindows();

} // namespace link
