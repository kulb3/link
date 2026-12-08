// Link
#pragma once

#include "ndi_sender.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct IMMDevice;
struct IMMDeviceEnumerator;

namespace link {

// Optional input audio source: one Windows audio input device (microphone, line-in, audio interface,
// virtual input) sent as its own audio-only NDI source. Off by default.
struct InputAudioConfig {
    bool enabled = false;
    std::string name = "Link Input"; // NDI source name
    std::wstring deviceId;               // Windows endpoint ID; empty = the default input device
};

struct InputDeviceInfo {
    std::wstring id;   // endpoint ID (stable across reboots)
    std::wstring name; // friendly name, e.g. "Microphone (USB Audio)"
    bool isDefault = false; // the Windows default input device
};
// Active Windows audio input devices, default device first.
std::vector<InputDeviceInfo> EnumerateInputDevices();
// Friendly name of an input endpoint, or empty when it is not present.
std::wstring InputDeviceName(const std::wstring &id);

// Shared-mode WASAPI capture of one input endpoint, requested as 48 kHz float stereo (Windows converts,
// so a mono microphone arrives on both channels), sent with capture timestamps on the same QPC clock as
// the video and the other audio sources. It never stops the session: without the device, without
// microphone permission or while another app holds the device exclusively, the source stays on the
// network sending silence and the device is reopened when it becomes available. With no device ID it
// follows the Windows default input device.
class InputAudio {
public:
    InputAudio() = default;
    ~InputAudio() { Stop(); }

    bool Start(const InputAudioConfig &config, const NdiLibrary &library); // false only if the NDI source fails
    void Stop();
    void LogInterval(double seconds);
    void LogSummary(double seconds);
    int Connections() { return ndi_ ? ndi_->Connections() : 0; }
    bool Capturing() const { return capturing_.load(); } // the input device is open (not sending silence)

private:
    struct Stats {
        uint64_t packets = 0, frames = 0, silentFrames = 0, discontinuities = 0, timestampErrors = 0;
        double sendMaxMs = 0;
    };
    void Run();
    bool RunEndpoint(IMMDeviceEnumerator *enumerator); // true to reopen, false on stop
    void SendSilence(int64_t timecode, int frames);
    void SetState(const std::string &state); // under statsMutex_ (read by the log thread)
    void Log(const char *label, const Stats &stats, double seconds);

    InputAudioConfig config_;
    std::unique_ptr<NdiSender> ndi_;
    HANDLE stop_ = nullptr;
    HANDLE deviceChanged_ = nullptr;
    std::thread thread_;
    std::atomic<uint64_t> reopens_{0};
    std::atomic<bool> capturing_{false};
    std::mutex statsMutex_;
    Stats interval_, total_;
    std::string state_ = "starting"; // e.g. "capturing 'Microphone (USB)'", "waiting: ..."; guarded by statsMutex_
    std::string lastWait_;           // audio thread only: last logged reason for waiting
};

} // namespace link
