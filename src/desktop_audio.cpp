// Link
#include "desktop_audio.h"

#include "common.h"

#include <initguid.h>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
// After mmdeviceapi.h, which provides DEFINE_PROPERTYKEY.
#include <functiondiscoverykeys_devpkey.h>

#include <cmath>
#include <vector>

#include <winrt/base.h>

namespace link {

namespace {

const GUID kSubtypeIeeeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr REFERENCE_TIME kBufferDuration = 1'000'000; // 100 ms

class DefaultDeviceWatcher final : public IMMNotificationClient {
public:
    DefaultDeviceWatcher(HANDLE reopen, HANDLE retryWake) : reopen_(reopen), retryWake_(retryWake) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG refs = --refs_;
        if (!refs)
            delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *out = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        if (flow == eRender && role == eConsole)
            SetEvent(reopen_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    // A device coming back or changing its engine format wakes a waiting retry (not only a new default).
    // It never reopens a running capture: plugging in a headset or a Bluetooth/HDMI change on another
    // endpoint would cut desktop audio; the captured device's own change ends its stream with a capture error.
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override
    {
        SetEvent(retryWake_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override
    {
        if (IsEqualPropertyKey(key, PKEY_AudioEngine_DeviceFormat))
            SetEvent(retryWake_);
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
    HANDLE reopen_;
    HANDLE retryWake_;
};

bool IsFloat32(const WAVEFORMATEX *format)
{
    if (format->wBitsPerSample != 32)
        return false;
    if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        return true;
    return format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
           reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(format)->SubFormat == kSubtypeIeeeFloat;
}

std::wstring FriendlyName(IMMDevice *device)
{
    winrt::com_ptr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.put())))
        return L"?";
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring name = L"?";
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
        name = value.pwszVal;
    PropVariantClear(&value);
    return name;
}

} // namespace

IMMNotificationClient *NewDesktopDeviceWatcher(HANDLE reopen, HANDLE retryWake)
{
    return new DefaultDeviceWatcher(reopen, retryWake);
}

bool DesktopAudio::Start(const AudioConfig &config, NdiSender *ndi)
{
    config_ = config;
    ndi_ = ndi;
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    deviceChanged_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    retryWake_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
    return true;
}

void DesktopAudio::Stop()
{
    if (thread_.joinable()) {
        SetEvent(stop_);
        thread_.join();
    }
    for (HANDLE *h : {&stop_, &deviceChanged_, &retryWake_}) {
        if (*h) {
            CloseHandle(*h);
            *h = nullptr;
        }
    }
}

void DesktopAudio::Run()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadDescription(GetCurrentThread(), L"link-audio");
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
    {
        winrt::com_ptr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.put())))) {
            Logf("Audio: cannot create device enumerator");
        } else {
            IMMNotificationClient *watcher = NewDesktopDeviceWatcher(deviceChanged_, retryWake_);
            enumerator->RegisterEndpointNotificationCallback(watcher);
            while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
                ResetEvent(deviceChanged_);
                ResetEvent(retryWake_);
                if (!RunEndpoint(enumerator.get()))
                    break;
                restarts_++;
                if (WaitForSingleObject(stop_, 250) == WAIT_OBJECT_0)
                    break;
            }
            enumerator->UnregisterEndpointNotificationCallback(watcher);
            watcher->Release();
        }
    }
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

bool DesktopAudio::RetryLater(const char *what, HRESULT hr, DWORD fixedWaitMs)
{
    if (what != lastFailure_ || hr != lastFailureHr_) {
        lastFailure_ = what;
        lastFailureHr_ = hr;
        Logf("Audio: %s (0x%08X); retrying%s, the same failure is not logged again", what, uint32_t(hr),
             fixedWaitMs ? " every 10 s or on a device change" : " with back-off up to 30 s");
    }
    if (!fixedWaitMs)
        retryDelayMs_ = retryDelayMs_ ? std::min<DWORD>(30000, retryDelayMs_ * 2) : 1000;
    HANDLE waits[3] = {stop_, deviceChanged_, retryWake_};
    return WaitForMultipleObjects(3, waits, FALSE, fixedWaitMs ? fixedWaitMs : retryDelayMs_) != WAIT_OBJECT_0;
}

bool DesktopAudio::RunEndpoint(IMMDeviceEnumerator *enumerator)
{
    capturing_ = false; // until loopback runs on this (re)opened device
    struct Idle {
        std::atomic<bool> &flag;
        ~Idle() { flag = false; }
    } idle{capturing_};
    winrt::com_ptr<IMMDevice> device;
    if (const HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put()); FAILED(hr))
        return RetryLater("no default output device", hr);

    // Ask Windows for 48 kHz float stereo directly; the audio engine converts for us.
    WAVEFORMATEX wanted{};
    wanted.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wanted.nChannels = 2;
    wanted.nSamplesPerSec = 48000;
    wanted.wBitsPerSample = 32;
    wanted.nBlockAlign = 8;
    wanted.nAvgBytesPerSec = 48000 * 8;

    winrt::com_ptr<IAudioClient> capture;
    HRESULT activation = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, capture.put_void());
    if (FAILED(activation) || !capture)
        return RetryLater("output device became unavailable during activation", activation);
    WAVEFORMATEX *mixFormat = nullptr;
    const WAVEFORMATEX *format = &wanted;
    HRESULT hr = capture->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     kBufferDuration, 0, &wanted, nullptr);
    if (FAILED(hr)) {
        Logf("Audio: 48 kHz stereo loopback not accepted (0x%08X); using the device mix format", uint32_t(hr));
        capture = nullptr;
        activation = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, capture.put_void());
        if (FAILED(activation) || !capture)
            return RetryLater("output device became unavailable during fallback activation", activation);
        if (FAILED(capture->GetMixFormat(&mixFormat)) || !IsFloat32(mixFormat)) {
            CoTaskMemFree(mixFormat);
            // The same device may change its format back; checked every 10 s or on a device/format change.
            return RetryLater("unsupported mix format; desktop audio off until the device or its format changes", hr, 10000);
        }
        format = mixFormat;
        hr = capture->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, kBufferDuration, 0, format,
                                 nullptr);
    }
    winrt::com_ptr<IAudioCaptureClient> captureClient;
    if (FAILED(hr) || FAILED(capture->GetService(IID_PPV_ARGS(captureClient.put())))) {
        CoTaskMemFree(mixFormat);
        return RetryLater("loopback initialization failed", hr);
    }
    const int rate = int(format->nSamplesPerSec);
    const int channels = int(format->nChannels);

    // Optional silent render stream on the same endpoint keeps loopback packets flowing.
    winrt::com_ptr<IAudioClient> render;
    winrt::com_ptr<IAudioRenderClient> renderClient;
    UINT32 renderFrames = 0;
    if (config_.keepAlive) {
        const HRESULT renderActivation = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, render.put_void());
        const DWORD renderFlags = format == &wanted
                                      ? AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
                                      : 0;
        if (FAILED(renderActivation) || !render || FAILED(render->Initialize(AUDCLNT_SHAREMODE_SHARED, renderFlags, kBufferDuration, 0, format, nullptr)) ||
            FAILED(render->GetBufferSize(&renderFrames)) ||
            FAILED(render->GetService(IID_PPV_ARGS(renderClient.put())))) {
            Logf("Audio: keep-alive stream unavailable; loopback may pause during silence");
            render = nullptr;
            renderClient = nullptr;
        }
    }
    auto topUpSilence = [&] {
        if (!renderClient)
            return;
        UINT32 padding = 0;
        if (FAILED(render->GetCurrentPadding(&padding)) || padding >= renderFrames)
            return;
        BYTE *data = nullptr;
        const UINT32 frames = renderFrames - padding;
        if (SUCCEEDED(renderClient->GetBuffer(frames, &data)))
            renderClient->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
    };
    topUpSilence();
    if (render)
        render->Start();
    capture->Start();
    {
        std::lock_guard lock(statsMutex_);
        sampleRate_ = rate;
        channels_ = channels;
    }
    Logf("Audio: loopback on '%ls' at %d Hz, %d ch float%s", FriendlyName(device.get()).c_str(), rate, channels,
         renderClient ? " (keep-alive on)" : "");
    capturing_ = true;
    retryDelayMs_ = 0; // the next failure starts a new back-off and is logged again
    lastFailure_.clear();

    PreciseTimer timer;
    const int64_t step = QpcFrequency() / 200; // poll every 5 ms
    int64_t next = QpcNow();
    int64_t expected = -1;
    std::vector<float> planar;
    bool reopen = true;

    for (;;) {
        next += step;
        if (QpcNow() - next > 4 * step)
            next = QpcNow();
        if (!timer.WaitUntil(next, stop_)) {
            reopen = false;
            break;
        }
        if (WaitForSingleObject(deviceChanged_, 0) == WAIT_OBJECT_0) {
            Logf("Audio: default output device changed; reopening");
            break;
        }
        topUpSilence();

        UINT32 packetFrames = 0;
        while (SUCCEEDED(hr = captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePosition = 0, qpcPosition = 0;
            hr = captureClient->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition);
            if (FAILED(hr) || hr == AUDCLNT_S_BUFFER_EMPTY)
                break;

            // u64QPCPosition is already in 100 ns units: the same clock as video timecodes.
            int64_t timecode = int64_t(qpcPosition);
            const bool timestampError = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || qpcPosition == 0;
            if (timestampError)
                timecode = expected >= 0 ? expected : QpcTo100ns(QpcNow());
            const double gapMs = expected >= 0 ? std::abs(double(timecode - expected)) / 10000.0 : 0.0;
            expected = timecode + int64_t(frames) * 10'000'000 / rate;

            planar.resize(size_t(frames) * channels);
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                std::fill(planar.begin(), planar.end(), 0.0f);
            } else {
                const float *interleaved = reinterpret_cast<const float *>(data);
                for (UINT32 i = 0; i < frames; ++i)
                    for (int c = 0; c < channels; ++c)
                        planar[size_t(c) * frames + i] = interleaved[size_t(i) * channels + c];
            }
            captureClient->ReleaseBuffer(frames);

            NDIlib_audio_frame_v3_t audio{};
            audio.sample_rate = rate;
            audio.no_channels = channels;
            audio.no_samples = int(frames);
            audio.timecode = timecode;
            audio.FourCC = NDIlib_FourCC_audio_type_FLTP;
            audio.p_data = reinterpret_cast<uint8_t *>(planar.data());
            audio.channel_stride_in_bytes = int(frames) * int(sizeof(float));
            audio.p_metadata = nullptr;
            audio.timestamp = 0;
            const int64_t sendStart = QpcNow();
            ndi_->SendAudio(audio);
            const double sendMs = QpcToMs(QpcNow() - sendStart);

            std::lock_guard lock(statsMutex_);
            for (Stats *s : {&interval_, &total_}) {
                s->packets++;
                s->frames += frames;
                s->silentPackets += (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                s->discontinuities += (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
                s->timestampErrors += timestampError;
                s->maxGapMs = std::max(s->maxGapMs, gapMs);
                s->sendMaxMs = std::max(s->sendMaxMs, sendMs);
                s->sendSlow += sendMs > 5.0;
            }
        }
        if (FAILED(hr)) {
            Logf("Audio: capture error 0x%08X; reopening", uint32_t(hr));
            break;
        }
    }

    capture->Stop();
    if (render)
        render->Stop();
    CoTaskMemFree(mixFormat);
    return reopen;
}

void DesktopAudio::Log(const char *label, const Stats &s, double seconds)
{
    Logf("%s %.1fs: %d Hz %d ch | packets %llu | %.2f s of audio (%.1f%% of wall time) | silent packets %llu | "
         "discontinuities %llu | timestamp errors %llu | max timeline gap %.2f ms | reopens %llu | "
         "ndi send max %.2f ms (>5ms %llu)",
         label, seconds, sampleRate_, channels_, s.packets, sampleRate_ ? double(s.frames) / sampleRate_ : 0.0,
         sampleRate_ && seconds > 0 ? 100.0 * s.frames / sampleRate_ / seconds : 0.0, s.silentPackets,
         s.discontinuities, s.timestampErrors, s.maxGapMs, restarts_.load(), s.sendMaxMs, s.sendSlow);
}

void DesktopAudio::LogInterval(double seconds)
{
    std::lock_guard lock(statsMutex_);
    Log("audio", interval_, seconds);
    interval_ = Stats{};
}

void DesktopAudio::LogSummary(double seconds)
{
    std::lock_guard lock(statsMutex_);
    Log("audio total", total_, seconds);
}

} // namespace link
