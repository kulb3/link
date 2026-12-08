// Link Diagnostics
// Read-only collection of the information needed to investigate capture-border
// reports. Nothing here writes to the registry, to Link's files or settings,
// or starts any capture of its own.
#pragma once

#include <windows.h>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace linkdiag {

std::string Utf8(const std::wstring &text);
std::wstring Wide(const std::string &text);
void Appendf(std::string &out, const char *format, ...);
std::string FormatFileTime(uint64_t utcFileTime); // local time, "never" for 0
std::string NowLocal();                           // "YYYY-MM-DD HH:MM:SS"

// Whole seconds left until a GetTickCount64 deadline, rounded up (shows 6..1, never 0 before the end).
inline int SecondsLeft(uint64_t deadlineMs, uint64_t nowMs) { return nowMs >= deadlineMs ? 0 : int((deadlineMs - nowMs + 999) / 1000); }

// Removes the Windows user name, the profile folder and the computer name from text.
class Sanitizer {
public:
    Sanitizer(); // this user and PC
    Sanitizer(std::string profileDir, std::string userName, std::string computerName);
    std::string Apply(const std::string &text) const;

private:
    std::string profile_, user_, computer_;
};

// --- Windows' screen-capture consent store (CapabilityAccessManager) ---

struct ConsentApp {
    std::string store;  // "border-free" (graphicsCaptureWithoutBorder) or "screen capture" (graphicsCaptureProgrammatic)
    std::string name;   // executable basename, or the package family name of a Store app
    std::string key;    // registry key name, unsanitized (sanitize before writing anywhere)
    std::string value;  // per-app "Value" (Allow/Deny), empty = follows the global setting
    uint64_t lastStart = 0, lastStop = 0; // FILETIME UTC
    bool packaged = false;
    bool InUse() const { return lastStart != 0 && lastStop < lastStart; }
};

struct ConsentState {
    std::string borderUser, borderDesktopApps, borderMachine;    // "Value" of graphicsCaptureWithoutBorder
    std::string captureUser, captureDesktopApps, captureMachine; // "Value" of graphicsCaptureProgrammatic
    DWORD policyBorder = 0, policyCapture = 0;                   // AppPrivacy policy, 0 = not set
    std::vector<ConsentApp> apps;

    // Link's entry in the given store ("border-free" or "screen capture"), or null.
    const ConsentApp *Link(const char *store) const;
};

ConsentState ReadConsent(HKEY user, HKEY machine);
bool IsLinkExecutable(const std::string &basename); // Link.exe

// --- Link's own log (read-only, shared with the running app) ---

enum class SessionState { Unknown, Live, Stopped, Failed };
const char *SessionStateName(SessionState state);
SessionState LastSessionState(const std::string &logText); // from "Session: live/stopped/start failed" lines
// Allowlist of the Link log lines the ZIP may carry: capture, session, audio route and environment.
bool IsRelevantLogLine(const std::string &line);
std::string RelevantLines(const std::string &logText, size_t maxLines);

struct LogFile {
    std::wstring path;
    std::string name;
    uint64_t lastWrite = 0;
    uint64_t size = 0;
};
std::wstring LinkLogDirectory(); // %LOCALAPPDATA%\Link\logs
std::vector<LogFile> ListLogs(const std::wstring &directory); // newest first, link-*.log only
std::string ReadShared(const std::wstring &path, uint64_t offset = 0);

// Follows the newest Link log as it grows and keeps the latest session state.
class LogWatcher {
public:
    explicit LogWatcher(std::wstring directory) : directory_(std::move(directory)) {}
    SessionState Poll();
    const std::string &CurrentName() const { return name_; }
    bool HasLog() const { return !path_.empty(); }

private:
    std::wstring directory_, path_;
    std::string name_, partial_;
    uint64_t offset_ = 0;
    SessionState state_ = SessionState::Unknown;
};

// --- Processes (executable basenames only; never titles or command lines) ---

bool IsRelevantProcess(const std::string &lowerBasename);
std::set<std::string> RelevantProcesses(); // lowercase basenames currently running
bool LinkRunning();
std::string ForegroundState(); // display state and the foreground app's executable basename

// --- Static reports ---

std::string WindowsReport();
std::string LinkReport(const Sanitizer &sanitizer);
std::string CaptureApiReport();
std::string GraphicsReport();
std::string MonitorReport();
std::string GameCaptureSettingsReport();
std::string ConsentReport(const ConsentState &consent, const Sanitizer &sanitizer, uint64_t sinceUtc);

} // namespace linkdiag
