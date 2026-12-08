// Link
#pragma once

#include "app_audio.h"
#include "desktop_audio.h"
#include "input_audio.h"
#include "ndi_sender.h"
#include "video_pipeline.h"

#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace link {

struct SessionConfig {
    std::string mainName = "Link"; // main NDI source: video + desktop audio
    VideoConfig video;
    bool videoEnabled = true; // test harness only: false isolates NDI/audio lifecycles from capture
    bool desktopAudio = true;
    AudioConfig desktop;
    std::vector<AudioRouteConfig> routes; // additional audio-only NDI sources
    InputAudioConfig input;               // optional input-device audio source (off by default)
    std::wstring ndiRuntimeDir;           // empty: the installed runtime (Program Files, NDI_RUNTIME_DIR_V6), last the exe folder
    std::wstring ndiConfigDir;            // optional NDI_CONFIG_DIR for this process
    double statsSeconds = 10;
    PreviewHost *preview = nullptr;       // optional preview window (not owned)
};

enum class SessionState { Stopped, Live, Failed };
enum class SessionError { None, CaptureUnsupported, BorderToggleUnavailable, BorderlessDenied, NdiRuntime, NdiSource, Capture };

struct SessionStatus {
    SessionState state = SessionState::Stopped;
    SessionError error = SessionError::None;
    std::string message;   // user-facing reason when Failed
    int mainConnections = 0;
    int routeSources = 0;    // audio-only sources: app routes plus the input audio source
    int routesConnected = 0; // audio routes with at least one receiver
    std::string mainName;
    std::string summary;   // e.g. "1920x1080 @ 90 fps, 2 audio routes"
    std::string format;    // e.g. "1920x1080 · 90 fps"
    // Live but not sending what was configured (empty when everything works): a short title such as
    // "Display unavailable" and one sentence on what is being sent instead. Never shown as plain Live.
    std::string problem;
    std::string problemDetail;
};

// What a live session is actually sending, per component (see StreamingSession::Monitor).
struct SessionHealth {
    VideoProblem video = VideoProblem::None;
    bool desktopAudioDown = false;              // desktop audio enabled but no loopback running
    bool inputAudioDown = false;                // input source on but the device is not open (silence)
    bool inputAudioFailed = false;              // input source could not be created at Start
    std::vector<std::string> routesFailing;     // a selected app runs but its audio cannot be captured
    std::vector<std::string> routesNotStarted;  // route source could not be created at Start
};

// The user-facing problem of a live session from its components' states; title empty when none.
struct SessionProblem {
    std::string title, detail;
};
SessionProblem DescribeSessionProblem(const SessionHealth &health);
inline SessionProblem DescribeSessionProblem(VideoProblem video)
{
    SessionHealth health;
    health.video = video;
    return DescribeSessionProblem(health);
}

// A problem is shown only once it has lasted this long, so a normal device switch does not flash it.
constexpr double kProblemDebounceSeconds = 2.0;

// One streaming session: while live, the main NDI source (video + desktop audio) and every audio route
// exist; Stop removes all of them. Start/Stop must be called from one MTA thread; Status from any thread.
class StreamingSession {
public:
    StreamingSession() = default;
    ~StreamingSession() { Stop(); }

    bool Start(const SessionConfig &config);
    void Stop();
    SessionStatus Status();
    bool Live() const { return live_; }

private:
    bool Fail(SessionError error, const std::string &message);
    void Monitor();

    SessionConfig config_;
    NdiLibrary library_; // loaded on first start, kept for the process lifetime
    std::unique_ptr<NdiSender> main_;
    std::unique_ptr<VideoPipeline> video_;
    std::unique_ptr<DesktopAudio> desktop_;
    std::vector<std::unique_ptr<AudioRoute>> routes_;
    std::unique_ptr<InputAudio> input_;
    std::vector<std::string> routesNotStarted_;
    bool inputFailed_ = false;
    std::thread monitor_;
    HANDLE monitorStop_ = nullptr;
    int64_t startQpc_ = 0;
    bool live_ = false;

    std::mutex mutex_;
    SessionStatus status_;
};

// Logs private bytes, working set, handles, threads and GDI/USER objects of this process.
void LogProcessResources(const char *label);
// Logs the product/version line, Windows build and monitors.
void LogSystemInfo(const char *product);

} // namespace link
