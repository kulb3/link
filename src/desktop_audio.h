// Link
#pragma once

#include "ndi_sender.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

struct IMMDeviceEnumerator;
struct IMMNotificationClient;

namespace link {

// The endpoint notification client the capture thread registers (also the self-test's entry point). `reopen` is
// set only for a new default render (console) endpoint; `retryWake` for a state or engine-format change of any
// endpoint, which only wakes a waiting retry. A change of the captured device itself reaches a running
// capture as a capture error. The caller owns the returned reference (Release).
IMMNotificationClient *NewDesktopDeviceWatcher(HANDLE reopen, HANDLE retryWake);

struct AudioConfig {
    // Plays silence on the captured endpoint so loopback delivers a continuous,
    // device-clocked stream even when nothing else is playing.
    bool keepAlive = true;
};

// Desktop audio: WASAPI loopback of the default render endpoint -> NDI (48 kHz float stereo).
// Follows default-device changes.
class DesktopAudio {
public:
    ~DesktopAudio() { Stop(); }

    bool Start(const AudioConfig &config, NdiSender *ndi);
    void Stop();
    bool Capturing() const { return capturing_.load(); } // loopback running on the default output device
    void LogInterval(double seconds);
    void LogSummary(double seconds);

private:
    struct Stats {
        uint64_t packets = 0, frames = 0, silentPackets = 0, discontinuities = 0, timestampErrors = 0;
        double maxGapMs = 0;
        double sendMaxMs = 0; // NDI send_audio call duration
        uint64_t sendSlow = 0; // calls blocking > 5 ms
    };
    void Run();
    // Captures from the current default endpoint. Returns true to reopen, false on stop.
    bool RunEndpoint(IMMDeviceEnumerator *enumerator);
    // A failed open: logged once per distinct failure, then waits with exponential back-off (1 s ... 30 s;
    // `fixedWaitMs` instead when given), woken early by a new default or a device state/format change. Returns
    // true to try again, false on stop.
    bool RetryLater(const char *what, HRESULT hr, DWORD fixedWaitMs = 0);
    void Log(const char *label, const Stats &stats, double seconds);

    AudioConfig config_;
    NdiSender *ndi_ = nullptr;
    HANDLE stop_ = nullptr;
    HANDLE deviceChanged_ = nullptr; // a new default output device: a running capture reopens
    HANDLE retryWake_ = nullptr;     // any device state or format change: only a waiting retry wakes
    std::thread thread_;
    std::atomic<uint64_t> restarts_{0};
    std::atomic<bool> capturing_{false};
    DWORD retryDelayMs_ = 0;             // current back-off (0 = none yet)
    std::string lastFailure_;            // what was logged last, so a repeating failure is logged once
    HRESULT lastFailureHr_ = S_OK;
    std::mutex statsMutex_;
    Stats interval_, total_;
    int sampleRate_ = 0, channels_ = 0;
};

} // namespace link
