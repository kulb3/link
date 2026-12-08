// Link
#include "input_audio.h"

#include "common.h"

#include <initguid.h>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
// After mmdeviceapi.h, which provides DEFINE_PROPERTYKEY.
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>

#include <winrt/base.h>

namespace link {

namespace {

constexpr REFERENCE_TIME kBufferDuration = 1'000'000; // 100 ms
constexpr int kRate = 48000, kChannels = 2;
constexpr int kSilenceBlockFrames = kRate / 100;       // 10 ms while the device is unavailable

// Reopens on a default-input change (when following the default) and when devices come and go,
// so an unplugged device is picked up again as soon as it returns.
class InputDeviceWatcher final : public IMMNotificationClient {
public:
    InputDeviceWatcher(HANDLE changed, bool followDefault) : changed_(changed), followDefault_(followDefault) {}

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
        if (followDefault_ && flow == eCapture && role == eConsole)
            SetEvent(changed_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return SetEvent(changed_), S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return SetEvent(changed_), S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return SetEvent(changed_), S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
    HANDLE changed_;
    bool followDefault_;
};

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

std::wstring DeviceId(IMMDevice *device)
{
    LPWSTR id = nullptr;
    std::wstring result;
    if (SUCCEEDED(device->GetId(&id)) && id)
        result = id;
    CoTaskMemFree(id);
    return result;
}

std::string Narrow(const std::wstring &text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), size, nullptr, nullptr);
    return result;
}

const char *Reason(HRESULT hr)
{
    switch (hr) {
    case E_ACCESSDENIED: return "access denied (Windows microphone privacy setting)";
    case AUDCLNT_E_DEVICE_IN_USE: return "device in use exclusively by another app";
    case AUDCLNT_E_DEVICE_INVALIDATED: return "device removed";
    default: return "device unavailable";
    }
}

// Runs fn with an MTA-initialized COM enumerator (callers may be on any thread).
template <typename Fn> void WithEnumerator(Fn fn)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        winrt::com_ptr<IMMDeviceEnumerator> enumerator;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.put()))))
            fn(enumerator.get());
    }
    if (SUCCEEDED(init))
        CoUninitialize();
}

} // namespace

std::vector<InputDeviceInfo> EnumerateInputDevices()
{
    std::vector<InputDeviceInfo> devices;
    WithEnumerator([&](IMMDeviceEnumerator *enumerator) {
        std::wstring defaultId;
        winrt::com_ptr<IMMDevice> fallback;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, fallback.put())))
            defaultId = DeviceId(fallback.get());
        winrt::com_ptr<IMMDeviceCollection> collection;
        UINT count = 0;
        if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, collection.put())) ||
            FAILED(collection->GetCount(&count)))
            return;
        for (UINT i = 0; i < count; ++i) {
            winrt::com_ptr<IMMDevice> device;
            if (FAILED(collection->Item(i, device.put())))
                continue;
            InputDeviceInfo info{DeviceId(device.get()), FriendlyName(device.get())};
            info.isDefault = !defaultId.empty() && info.id == defaultId;
            if (info.isDefault)
                devices.insert(devices.begin(), info);
            else
                devices.push_back(info);
        }
    });
    return devices;
}

std::wstring InputDeviceName(const std::wstring &id)
{
    std::wstring name;
    WithEnumerator([&](IMMDeviceEnumerator *enumerator) {
        winrt::com_ptr<IMMDevice> device;
        DWORD state = 0;
        if (SUCCEEDED(enumerator->GetDevice(id.c_str(), device.put())) && SUCCEEDED(device->GetState(&state)) &&
            state == DEVICE_STATE_ACTIVE)
            name = FriendlyName(device.get());
    });
    return name;
}

bool InputAudio::Start(const InputAudioConfig &config, const NdiLibrary &library)
{
    config_ = config;
    ndi_ = std::make_unique<NdiSender>(library);
    if (!ndi_->Create(config.name)) // audio-only NDI source
        return false;
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    deviceChanged_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
    return true;
}

void InputAudio::Stop()
{
    if (thread_.joinable()) {
        SetEvent(stop_);
        thread_.join();
    }
    for (HANDLE *h : {&stop_, &deviceChanged_}) {
        if (*h) {
            CloseHandle(*h);
            *h = nullptr;
        }
    }
}

void InputAudio::Run()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadDescription(GetCurrentThread(), L"link-input-audio");
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
    {
        winrt::com_ptr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.put())))) {
            Logf("Input audio: cannot create device enumerator; sending silence");
            enumerator = nullptr;
        }
        auto *watcher = new InputDeviceWatcher(deviceChanged_, config_.deviceId.empty());
        if (enumerator)
            enumerator->RegisterEndpointNotificationCallback(watcher);
        while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
            ResetEvent(deviceChanged_);
            if (enumerator && !RunEndpoint(enumerator.get()))
                break;
            if (!enumerator) { // keep the source alive with silence until Stop
                PreciseTimer timer;
                int64_t next = QpcNow();
                while (timer.WaitUntil(next += QpcFrequency() / 100, stop_))
                    SendSilence(QpcTo100ns(QpcNow()), kSilenceBlockFrames);
                break;
            }
            reopens_++;
        }
        if (enumerator)
            enumerator->UnregisterEndpointNotificationCallback(watcher);
        watcher->Release();
    }
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

void InputAudio::SendSilence(int64_t timecode, int frames)
{
    static const std::vector<float> silence(size_t(kSilenceBlockFrames) * kChannels, 0.0f);
    NDIlib_audio_frame_v3_t audio{};
    audio.sample_rate = kRate;
    audio.no_channels = kChannels;
    audio.no_samples = frames;
    audio.timecode = timecode;
    audio.FourCC = NDIlib_FourCC_audio_type_FLTP;
    audio.p_data = reinterpret_cast<uint8_t *>(const_cast<float *>(silence.data()));
    audio.channel_stride_in_bytes = frames * int(sizeof(float));
    ndi_->SendAudio(audio);
    std::lock_guard lock(statsMutex_);
    for (Stats *s : {&interval_, &total_})
        s->silentFrames += uint64_t(frames);
}

bool InputAudio::RunEndpoint(IMMDeviceEnumerator *enumerator)
{
    // While the device cannot be opened: silence every 10 ms, retry every 2 s or on a device change.
    auto waitWithSilence = [&](const std::string &why) {
        if (lastWait_ != why) { // log each distinct reason once, not every retry
            Logf("Input audio: %s; sending silence and retrying", why.c_str());
            lastWait_ = why;
            SetState("waiting: " + why);
        }
        PreciseTimer timer;
        const int64_t until = QpcNow() + 2 * QpcFrequency();
        int64_t next = QpcNow();
        while (QpcNow() < until) {
            next += QpcFrequency() / 100;
            if (!timer.WaitUntil(next, stop_))
                return false;
            SendSilence(QpcTo100ns(QpcNow()), kSilenceBlockFrames);
            if (WaitForSingleObject(deviceChanged_, 0) == WAIT_OBJECT_0)
                break;
        }
        return true;
    };

    winrt::com_ptr<IMMDevice> device;
    HRESULT hr = config_.deviceId.empty() ? enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, device.put())
                                          : enumerator->GetDevice(config_.deviceId.c_str(), device.put());
    DWORD deviceState = 0;
    if (FAILED(hr) || !device || FAILED(device->GetState(&deviceState)) || deviceState != DEVICE_STATE_ACTIVE)
        return waitWithSilence(config_.deviceId.empty() ? "no default input device" : "selected input device not present");

    // Ask Windows for 48 kHz float stereo; the audio engine converts (a mono input is duplicated).
    WAVEFORMATEX wanted{};
    wanted.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wanted.nChannels = kChannels;
    wanted.nSamplesPerSec = kRate;
    wanted.wBitsPerSample = 32;
    wanted.nBlockAlign = kChannels * 4;
    wanted.nAvgBytesPerSec = kRate * wanted.nBlockAlign;

    winrt::com_ptr<IAudioClient> capture;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, capture.put_void());
    if (SUCCEEDED(hr))
        hr = capture->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 kBufferDuration, 0, &wanted, nullptr);
    winrt::com_ptr<IAudioCaptureClient> captureClient;
    if (SUCCEEDED(hr))
        hr = capture->GetService(IID_PPV_ARGS(captureClient.put()));
    if (FAILED(hr)) {
        char why[160];
        snprintf(why, sizeof(why), "cannot open '%s': %s (0x%08X)", Narrow(FriendlyName(device.get())).c_str(), Reason(hr),
                 uint32_t(hr));
        return waitWithSilence(why);
    }

    capture->Start();
    lastWait_.clear();
    const std::string capturing = "capturing '" + Narrow(FriendlyName(device.get())) + "'";
    SetState(capturing);
    Logf("Input audio: %s at %d Hz, %d ch float -> NDI '%s'", capturing.c_str(), kRate, kChannels, config_.name.c_str());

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
            // Device list or default changed: reopen only if this device is affected.
            DWORD state = 0;
            const bool stillActive = SUCCEEDED(device->GetState(&state)) && state == DEVICE_STATE_ACTIVE;
            winrt::com_ptr<IMMDevice> current;
            const bool defaultMoved = config_.deviceId.empty() &&
                                      SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, current.put())) &&
                                      DeviceId(current.get()) != DeviceId(device.get());
            ResetEvent(deviceChanged_);
            if (!stillActive || defaultMoved) {
                Logf("Input audio: %s; reopening", defaultMoved ? "default input device changed" : "input device removed");
                break;
            }
        }

        UINT32 packetFrames = 0;
        while (SUCCEEDED(hr = captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePosition = 0, qpcPosition = 0;
            hr = captureClient->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition);
            if (FAILED(hr) || hr == AUDCLNT_S_BUFFER_EMPTY)
                break;

            // u64QPCPosition is in 100 ns units: the same clock as the video and the other audio sources.
            int64_t timecode = int64_t(qpcPosition);
            const bool timestampError = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || qpcPosition == 0;
            if (timestampError)
                timecode = expected >= 0 ? expected : QpcTo100ns(QpcNow());
            expected = timecode + int64_t(frames) * 10'000'000 / kRate;

            planar.resize(size_t(frames) * kChannels);
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                std::fill(planar.begin(), planar.end(), 0.0f);
            } else {
                const float *interleaved = reinterpret_cast<const float *>(data);
                for (UINT32 i = 0; i < frames; ++i)
                    for (int c = 0; c < kChannels; ++c)
                        planar[size_t(c) * frames + i] = interleaved[size_t(i) * kChannels + c];
            }
            captureClient->ReleaseBuffer(frames);

            NDIlib_audio_frame_v3_t audio{};
            audio.sample_rate = kRate;
            audio.no_channels = kChannels;
            audio.no_samples = int(frames);
            audio.timecode = timecode;
            audio.FourCC = NDIlib_FourCC_audio_type_FLTP;
            audio.p_data = reinterpret_cast<uint8_t *>(planar.data());
            audio.channel_stride_in_bytes = int(frames) * int(sizeof(float));
            const int64_t sendStart = QpcNow();
            ndi_->SendAudio(audio);
            const double sendMs = QpcToMs(QpcNow() - sendStart);

            std::lock_guard lock(statsMutex_);
            for (Stats *s : {&interval_, &total_}) {
                s->packets++;
                s->frames += frames;
                s->silentFrames += (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? frames : 0;
                s->discontinuities += (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
                s->timestampErrors += timestampError;
                s->sendMaxMs = std::max(s->sendMaxMs, sendMs);
            }
        }
        if (FAILED(hr)) {
            Logf("Input audio: capture error 0x%08X (%s); reopening", uint32_t(hr), Reason(hr));
            break;
        }
    }
    capture->Stop();
    return reopen;
}

void InputAudio::SetState(const std::string &state)
{
    capturing_ = state.rfind("capturing", 0) == 0;
    std::lock_guard lock(statsMutex_);
    state_ = state;
}

void InputAudio::Log(const char *label, const Stats &s, double seconds)
{
    Logf("%s '%s' %.1fs: %s | packets %llu | %.2f s captured | %.2f s silence | discontinuities %llu | "
         "timestamp errors %llu | reopens %llu | ndi send max %.2f ms",
         label, config_.name.c_str(), seconds, state_.c_str(), s.packets, double(s.frames) / kRate,
         double(s.silentFrames) / kRate, s.discontinuities, s.timestampErrors, reopens_.load(), s.sendMaxMs);
}

void InputAudio::LogInterval(double seconds)
{
    std::lock_guard lock(statsMutex_);
    Log("input audio", interval_, seconds);
    interval_ = Stats{};
}

void InputAudio::LogSummary(double seconds)
{
    std::lock_guard lock(statsMutex_);
    Log("input audio total", total_, seconds);
}

} // namespace link
