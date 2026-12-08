// Link
#pragma once

#include "ndi_sender.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace link {

// One application-audio route: a named, audio-only NDI source carrying the selected applications.
struct AudioRouteConfig {
    std::string name;                      // NDI source name, e.g. "Browser Audio"
    std::vector<std::wstring> executables; // e.g. L"chrome.exe"; matched case-insensitively
    int latencyMs = 30;                    // mixing delay that absorbs packet arrival jitter
};

// Prints applications with audio sessions on active output devices (to choose routes).
void ListAudioApplications();

// User applications with audio sessions on active output devices (Windows components excluded),
// currently playing first. For the in-app picker.
struct AudioAppInfo {
    std::wstring exe;
    bool active = false; // currently playing
};
std::vector<AudioAppInfo> EnumerateAudioApplications();

// For every running process tree whose root executable matches the route, a WASAPI process-loopback
// capture (target process tree included) is opened. The route's captures are mixed on one QPC-anchored
// 10 ms timeline into a 48 kHz stereo stream sent by the route's own audio-only NDI sender, using the
// same clock domain as the main video/desktop-audio source. The process list is rescanned every second,
// so selected apps that start, exit or restart are picked up automatically. A process whose audio cannot be
// captured (elevated, anti-cheat protected) is retried with a per-process exponential back-off (1, 2, 4 ... 60 s)
// and logged once per state change, not once a second.
class AudioRoute {
public:
    AudioRoute();
    ~AudioRoute();

    bool Start(const AudioRouteConfig &config, const NdiLibrary &library);
    void Stop();
    void LogInterval(double seconds);
    void LogSummary(double seconds);
    int Connections() { return ndi_ ? ndi_->Connections() : 0; }
    // A selected application is running but its audio could not be captured on the last scan (for example an
    // elevated or anti-cheat protected game): the route sends silence for it. Not running is not a failure.
    bool CaptureFailing() const { return captureFailing_.load(); }
    const std::string &Name() const { return config_.name; }

    struct Source;

private:
    struct MixStats {
        uint64_t blocks = 0, skippedFrames = 0;
        double sendMaxMs = 0;
    };

    void Run();
    void Rescan();
    void Poll(Source &source);
    void EmitDueBlocks();
    void Log(const char *label, bool total, double seconds);

    AudioRouteConfig config_;
    std::unique_ptr<NdiSender> ndi_;
    HANDLE stop_ = nullptr;
    std::thread thread_;

    std::mutex mutex_; // guards sources_, stats and waiting_
    std::vector<std::unique_ptr<Source>> sources_;
    std::set<std::wstring> waiting_;
    struct Retry { // a running process whose capture failed: next attempt and the failure already logged
        int64_t nextQpc = 0;
        int delaySeconds = 0;
        HRESULT lastError = S_OK;
    };
    std::map<DWORD, Retry> retries_; // route thread only
    MixStats interval_, total_;
    uint64_t opened_ = 0, closed_ = 0;
    int connections_ = 0;
    std::atomic<bool> captureFailing_{false};

    int64_t origin100ns_ = 0;   // output timeline origin (QPC, 100 ns)
    int64_t emittedFrames_ = 0; // output frames already sent
    int64_t latency100ns_ = 0;
};

} // namespace link
