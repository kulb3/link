// Link
#include <unknwn.h>

#include "app_audio.h"

#include "common.h"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <tlhelp32.h>

#include <cmath>
#include <cstring>
#include <cwctype>
#include <deque>
#include <map>
#include <unordered_map>

#include <winrt/base.h>

namespace link {

namespace {

constexpr int kRate = 48000;
constexpr int kChannels = 2;
constexpr int64_t kBlockFrames = 480;   // 10 ms output blocks
constexpr int64_t kSnapFrames = 96;     // timestamps within 2 ms of the expected position are treated as contiguous
constexpr int64_t kNoPosition = INT64_MIN;

int64_t FramesTo100ns(int64_t frames) { return frames * 625 / 3; }                       // 1e7 / 48000
int64_t FramesFrom100ns(int64_t t) { return t >= 0 ? (t * 3 + 312) / 625 : -((-t * 3 + 312) / 625); }

std::wstring Lower(std::wstring text)
{
    for (auto &c : text)
        c = wchar_t(std::towlower(c));
    return text;
}

struct ProcessInfo {
    DWORD parent = 0;
    std::wstring exe;
};
using ProcessMap = std::unordered_map<DWORD, ProcessInfo>;

ProcessMap SnapshotProcesses()
{
    ProcessMap processes;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return processes;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry))
        processes[entry.th32ProcessID] = {entry.th32ParentProcessID, entry.szExeFile};
    CloseHandle(snapshot);
    return processes;
}

// Topmost ancestor with the same executable name: the application's root process.
DWORD AppRoot(DWORD pid, const ProcessMap &processes)
{
    auto it = processes.find(pid);
    if (it == processes.end())
        return pid;
    const std::wstring name = Lower(it->second.exe);
    DWORD current = pid;
    for (int depth = 0; depth < 64; ++depth) {
        const DWORD parent = processes.at(current).parent;
        auto p = processes.find(parent);
        if (parent == current || p == processes.end() || Lower(p->second.exe) != name)
            break;
        current = parent;
    }
    return current;
}

struct ActivationHandler : winrt::implements<ActivationHandler, IActivateAudioInterfaceCompletionHandler> {
    winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *) noexcept override
    {
        SetEvent(done.get());
        return S_OK;
    }
};

// Opens a loopback client that captures only `pid` and its descendants (supported since Windows 10 20348).
HRESULT ActivateProcessLoopback(DWORD pid, winrt::com_ptr<IAudioClient> &client)
{
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT activation{};
    activation.vt = VT_BLOB;
    activation.blob.cbSize = sizeof(params);
    activation.blob.pBlobData = reinterpret_cast<BYTE *>(&params);

    auto handler = winrt::make_self<ActivationHandler>();
    winrt::com_ptr<IActivateAudioInterfaceAsyncOperation> operation;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &activation,
                                             handler.get(), operation.put());
    if (FAILED(hr))
        return hr;
    if (WaitForSingleObject(handler->done.get(), 5000) != WAIT_OBJECT_0)
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    HRESULT result = E_FAIL;
    winrt::com_ptr<::IUnknown> unknown;
    hr = operation->GetActivateResult(&result, unknown.put());
    if (FAILED(hr))
        return hr;
    if (FAILED(result))
        return result;
    return unknown->QueryInterface(IID_PPV_ARGS(client.put()));
}

WAVEFORMATEX StereoFloat48k()
{
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = kChannels;
    format.nSamplesPerSec = kRate;
    format.wBitsPerSample = 32;
    format.nBlockAlign = kChannels * 4;
    format.nAvgBytesPerSec = kRate * kChannels * 4;
    return format;
}

std::string PeakText(float peak)
{
    if (peak <= 0.0f)
        return "silent";
    char text[32];
    snprintf(text, sizeof(text), "%.1f dBFS", 20.0 * std::log10(double(peak)));
    return text;
}

} // namespace

struct AudioRoute::Source {
    struct Stats {
        uint64_t packets = 0, frames = 0, silentPackets = 0, gaps = 0, timestampFallbacks = 0, lateFrames = 0;
        float peak = 0;
    };
    struct Chunk {
        int64_t start; // output frame index
        std::vector<float> samples; // interleaved stereo
        int64_t End() const { return start + int64_t(samples.size() / kChannels); }
    };

    std::wstring exe;
    DWORD pid = 0;
    winrt::handle process;
    winrt::handle event;
    winrt::com_ptr<IAudioClient> client;
    winrt::com_ptr<IAudioCaptureClient> capture;
    std::deque<Chunk> chunks;
    int64_t nextFrame = kNoPosition;
    bool failed = false;
    Stats interval, total;
};

AudioRoute::AudioRoute() = default;
AudioRoute::~AudioRoute()
{
    Stop();
    sources_.clear(); // COM objects are free-threaded (MTA)
}

bool AudioRoute::Start(const AudioRouteConfig &config, const NdiLibrary &library)
{
    config_ = config;
    ndi_ = std::make_unique<NdiSender>(library);
    if (!ndi_->Create(config.name)) // audio-only NDI source
        return false;
    latency100ns_ = int64_t(config.latencyMs) * 10000;
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
    return true;
}

void AudioRoute::Stop()
{
    if (thread_.joinable()) {
        SetEvent(stop_);
        thread_.join();
    }
    if (stop_) {
        CloseHandle(stop_);
        stop_ = nullptr;
    }
}

void AudioRoute::Run()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadDescription(GetCurrentThread(), L"link-audio-route");
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);

    origin100ns_ = QpcTo100ns(QpcNow());
    emittedFrames_ = 0;
    PreciseTimer timer;
    const int64_t step = QpcFrequency() / 200; // 5 ms
    int64_t next = QpcNow();
    int64_t nextScan = 0;
    for (;;) {
        next += step;
        if (QpcNow() - next > 4 * step)
            next = QpcNow();
        if (!timer.WaitUntil(next, stop_))
            break;
        if (QpcNow() >= nextScan) {
            Rescan();
            nextScan = QpcNow() + QpcFrequency();
        }
        std::lock_guard lock(mutex_);
        for (auto &source : sources_)
            if (!source->failed)
                Poll(*source);
        EmitDueBlocks();
    }

    {
        std::lock_guard lock(mutex_);
        for (auto &source : sources_)
            source->client->Stop(); // released with the object; totals stay available for LogSummary
    }
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

void AudioRoute::Rescan()
{
    const int connections = ndi_->Connections();
    if (connections != connections_) {
        Logf("NDI '%s': receiver connections %d -> %d", config_.name.c_str(), connections_, connections);
        connections_ = connections;
    }

    const ProcessMap processes = SnapshotProcesses();

    // Close captures whose root process exited or whose stream failed.
    {
        std::lock_guard lock(mutex_);
        for (auto it = sources_.begin(); it != sources_.end();) {
            Source &source = **it;
            const bool exited = WaitForSingleObject(source.process.get(), 0) == WAIT_OBJECT_0;
            if (exited || source.failed) {
                const Source::Stats &t = source.total;
                Logf("Route '%s': %ls (pid %lu) %s; capture closed after %.2f s (peak %s, gaps %llu, late %llu)",
                     config_.name.c_str(), source.exe.c_str(), source.pid, exited ? "exited" : "stream failed", double(t.frames) / kRate,
                     PeakText(t.peak).c_str(), t.gaps, t.lateFrames);
                source.client->Stop();
                it = sources_.erase(it);
                closed_++;
            } else {
                ++it;
            }
        }
    }

    // Open a capture for every running root process of a selected application.
    std::set<std::wstring> waiting;
    bool failing = false;
    for (const auto &selected : config_.executables) {
        const std::wstring name = Lower(selected);
        bool running = false;
        for (const auto &[pid, info] : processes) {
            if (Lower(info.exe) != name || AppRoot(pid, processes) != pid)
                continue;
            running = true;
            bool known = false;
            {
                std::lock_guard lock(mutex_);
                for (auto &source : sources_)
                    known |= source->pid == pid;
            }
            if (known)
                continue;
            if (const auto retry = retries_.find(pid); retry != retries_.end() && QpcNow() < retry->second.nextQpc) {
                failing = true; // in back-off after a failed activation: the route sends silence for it meanwhile
                continue;
            }

            auto source = std::make_unique<Source>();
            source->exe = info.exe;
            source->pid = pid;
            source->process.attach(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            source->event.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            if (!source->process)
                continue; // e.g. exited between snapshot and open; retried on the next scan
            const int64_t activateStart = QpcNow();
            HRESULT hr = ActivateProcessLoopback(pid, source->client);
            WAVEFORMATEX format = StereoFloat48k();
            if (SUCCEEDED(hr))
                hr = source->client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                                2'000'000, 0, &format, nullptr);
            if (SUCCEEDED(hr))
                hr = source->client->SetEventHandle(source->event.get()); // required by the stream; we poll
            if (SUCCEEDED(hr))
                hr = source->client->GetService(IID_PPV_ARGS(source->capture.put()));
            if (SUCCEEDED(hr))
                hr = source->client->Start();
            if (FAILED(hr)) {
                // Exponential back-off per process (1, 2, 4 ... 60 s); the failure is logged when it first
                // happens and when its HRESULT changes, not on every scan.
                Retry &retry = retries_[pid];
                const bool first = retry.delaySeconds == 0;
                retry.delaySeconds = first ? 1 : std::min(60, retry.delaySeconds * 2);
                retry.nextQpc = QpcNow() + retry.delaySeconds * QpcFrequency();
                if (first || hr != retry.lastError)
                    Logf("Route '%s': cannot capture %ls (pid %lu): 0x%08X; retrying with back-off (up to every 60 s)",
                         config_.name.c_str(), info.exe.c_str(), pid, uint32_t(hr));
                retry.lastError = hr;
                failing = true;
                continue;
            }
            const bool recovered = retries_.erase(pid) > 0;
            Logf("Route '%s': capturing %ls (pid %lu, process tree), opened in %.1f ms%s", config_.name.c_str(), info.exe.c_str(), pid,
                 QpcToMs(QpcNow() - activateStart), recovered ? " (after earlier failures)" : "");
            std::lock_guard lock(mutex_);
            sources_.push_back(std::move(source));
            opened_++;
        }
        if (!running)
            waiting.insert(selected);
    }
    for (auto it = retries_.begin(); it != retries_.end();) { // processes that exited while in back-off
        if (processes.count(it->first)) {
            ++it;
        } else {
            Logf("Route '%s': pid %lu exited before its audio could be captured", config_.name.c_str(), it->first);
            it = retries_.erase(it);
        }
    }

    captureFailing_ = failing;
    std::lock_guard lock(mutex_);
    for (const auto &name : waiting)
        if (!waiting_.count(name))
            Logf("Route '%s': %ls is not running; waiting for it", config_.name.c_str(), name.c_str());
    waiting_ = std::move(waiting);
}

void AudioRoute::Poll(Source &source)
{
    for (;;) {
        UINT32 packetFrames = 0;
        HRESULT hr = source.capture->GetNextPacketSize(&packetFrames);
        if (FAILED(hr)) {
            Logf("Route '%s': %ls (pid %lu) capture error 0x%08X", config_.name.c_str(), source.exe.c_str(), source.pid, uint32_t(hr));
            source.failed = true;
            return;
        }
        if (packetFrames == 0)
            return;
        BYTE *data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 devicePosition = 0, qpcPosition = 0;
        hr = source.capture->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition);
        if (FAILED(hr)) {
            Logf("Route '%s': %ls (pid %lu) GetBuffer error 0x%08X", config_.name.c_str(), source.exe.c_str(), source.pid, uint32_t(hr));
            source.failed = true;
            return;
        }
        if (hr == AUDCLNT_S_BUFFER_EMPTY || frames == 0)
            return;

        // Place the packet on the output timeline by its capture timestamp (same QPC clock as video).
        const int64_t now100ns = QpcTo100ns(QpcNow());
        const int64_t timestamp = int64_t(qpcPosition);
        const bool valid = qpcPosition != 0 && !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) &&
                           timestamp <= now100ns + 10'000 && now100ns - timestamp < 5'000'000;
        int64_t start;
        if (valid)
            start = FramesFrom100ns(timestamp - origin100ns_);
        else if (source.nextFrame != kNoPosition)
            start = source.nextFrame;
        else
            start = FramesFrom100ns(now100ns - FramesTo100ns(frames) - origin100ns_);
        if (source.nextFrame != kNoPosition) {
            const int64_t delta = start - source.nextFrame;
            if (delta >= -kSnapFrames && delta <= kSnapFrames)
                start = source.nextFrame; // absorb timestamp jitter: keep packets contiguous
        }

        Source::Chunk chunk{start, {}};
        chunk.samples.assign(size_t(frames) * kChannels, 0.0f);
        float peak = 0;
        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
            std::memcpy(chunk.samples.data(), data, chunk.samples.size() * sizeof(float));
            for (float s : chunk.samples)
                peak = std::max(peak, std::fabs(s));
        }
        source.capture->ReleaseBuffer(frames);

        // Drop overlap with the previous packet and anything the mixer already sent.
        const int64_t floor = std::max(emittedFrames_, source.nextFrame == kNoPosition ? INT64_MIN : source.nextFrame);
        uint64_t late = 0;
        if (chunk.start < emittedFrames_)
            late = uint64_t(std::min<int64_t>(chunk.End(), emittedFrames_) - chunk.start);
        const bool gap = source.nextFrame != kNoPosition && chunk.start > source.nextFrame;
        if (chunk.start < floor) {
            const int64_t skip = std::min<int64_t>(floor - chunk.start, int64_t(frames));
            chunk.samples.erase(chunk.samples.begin(), chunk.samples.begin() + skip * kChannels);
            chunk.start += skip;
        }
        source.nextFrame = std::max(source.nextFrame, chunk.start + int64_t(chunk.samples.size() / kChannels));
        if (!chunk.samples.empty())
            source.chunks.push_back(std::move(chunk));

        for (auto *s : {&source.interval, &source.total}) {
            s->packets++;
            s->frames += frames;
            s->silentPackets += (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            s->gaps += gap;
            s->timestampFallbacks += !valid;
            s->lateFrames += late;
            s->peak = std::max(s->peak, peak);
        }
    }
}

void AudioRoute::EmitDueBlocks()
{
    const int64_t dueFrames = FramesFrom100ns(QpcTo100ns(QpcNow()) - latency100ns_ - origin100ns_);
    if (dueFrames - emittedFrames_ > kRate) {
        // Fell behind by more than a second (e.g. a stalled thread): jump ahead instead of bursting.
        const int64_t target = dueFrames - dueFrames % kBlockFrames;
        for (auto *s : {&interval_, &total_})
            s->skippedFrames += uint64_t(target - emittedFrames_);
        emittedFrames_ = target;
    }

    std::vector<float> mix(size_t(kBlockFrames) * kChannels);
    std::vector<float> planar(mix.size());
    while (emittedFrames_ + kBlockFrames <= dueFrames) {
        const int64_t blockStart = emittedFrames_, blockEnd = emittedFrames_ + kBlockFrames;
        std::fill(mix.begin(), mix.end(), 0.0f);
        for (auto &source : sources_) {
            auto &chunks = source->chunks;
            for (const auto &chunk : chunks) {
                if (chunk.start >= blockEnd)
                    break;
                const int64_t from = std::max(blockStart, chunk.start), to = std::min(blockEnd, chunk.End());
                for (int64_t f = from; f < to; ++f)
                    for (int c = 0; c < kChannels; ++c)
                        mix[size_t(f - blockStart) * kChannels + c] +=
                            chunk.samples[size_t(f - chunk.start) * kChannels + c];
            }
            while (!chunks.empty() && chunks.front().End() <= blockEnd)
                chunks.pop_front();
        }
        for (int64_t f = 0; f < kBlockFrames; ++f)
            for (int c = 0; c < kChannels; ++c)
                planar[size_t(c) * kBlockFrames + f] = mix[size_t(f) * kChannels + c];

        NDIlib_audio_frame_v3_t audio{};
        audio.sample_rate = kRate;
        audio.no_channels = kChannels;
        audio.no_samples = int(kBlockFrames);
        audio.timecode = origin100ns_ + FramesTo100ns(blockStart);
        audio.FourCC = NDIlib_FourCC_audio_type_FLTP;
        audio.p_data = reinterpret_cast<uint8_t *>(planar.data());
        audio.channel_stride_in_bytes = int(kBlockFrames * sizeof(float));
        audio.p_metadata = nullptr;
        audio.timestamp = 0;
        const int64_t sendStart = QpcNow();
        ndi_->SendAudio(audio);
        const double sendMs = QpcToMs(QpcNow() - sendStart);

        for (auto *s : {&interval_, &total_}) {
            s->blocks++;
            s->sendMaxMs = std::max(s->sendMaxMs, sendMs);
        }
        emittedFrames_ = blockEnd;
    }
}

void AudioRoute::Log(const char *label, bool total, double seconds)
{
    const MixStats &mix = total ? total_ : interval_;
    std::string sources;
    uint64_t late = 0;
    for (auto &source : sources_) {
        const Source::Stats &s = total ? source->total : source->interval;
        late += s.lateFrames;
        char line[256];
        snprintf(line, sizeof(line), " %ls[%lu] pkts %llu, %.2f s, peak %s, gaps %llu, ts-fallback %llu, late %llu;",
                 source->exe.c_str(), source->pid, s.packets, double(s.frames) / kRate, PeakText(s.peak).c_str(),
                 s.gaps, s.timestampFallbacks, s.lateFrames);
        sources += line;
    }
    std::string waiting;
    for (const auto &name : waiting_) {
        char narrow[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, narrow, MAX_PATH, nullptr, nullptr);
        waiting += std::string(" ") + narrow;
    }
    Logf("%s '%s' %.1fs: %.2f s sent (%.1f%% of wall time) | skipped %llu frames | NDI send max %.2f ms | "
         "connections %d | captures open %zu (opened %llu, closed %llu) |%s%s%s",
         label, config_.name.c_str(), seconds, double(mix.blocks * kBlockFrames) / kRate,
         seconds > 0 ? 100.0 * double(mix.blocks * kBlockFrames) / kRate / seconds : 0.0, mix.skippedFrames,
         mix.sendMaxMs, ndi_ ? ndi_->Connections() : 0, sources_.size(), opened_, closed_,
         sources.empty() ? " none;" : sources.c_str(),
         waiting.empty() ? "" : " | waiting:", waiting.c_str());
    (void)late;
}

void AudioRoute::LogInterval(double seconds)
{
    std::lock_guard lock(mutex_);
    Log("route", false, seconds);
    interval_ = MixStats{};
    for (auto &source : sources_)
        source->interval = Source::Stats{};
}

void AudioRoute::LogSummary(double seconds)
{
    std::lock_guard lock(mutex_);
    Log("route total", true, seconds);
}

namespace {

struct AudioSessionEntry {
    std::wstring exe;
    std::set<DWORD> roots, sessionPids;
    std::set<std::wstring> devices;
    bool active = false;
};

// Applications with (non-expired) audio sessions on active output devices, keyed by lower-case exe name.
std::map<std::wstring, AudioSessionEntry> CollectAudioSessions()
{
    const ProcessMap processes = SnapshotProcesses();
    std::map<std::wstring, AudioSessionEntry> apps;

    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    winrt::com_ptr<IMMDeviceCollection> devices;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.put()))) ||
        FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, devices.put()))) {
        Logf("Audio apps: cannot enumerate output devices");
        return apps;
    }
    UINT deviceCount = 0;
    devices->GetCount(&deviceCount);
    for (UINT d = 0; d < deviceCount; ++d) {
        winrt::com_ptr<IMMDevice> device;
        winrt::com_ptr<IAudioSessionManager2> manager;
        winrt::com_ptr<IAudioSessionEnumerator> sessions;
        if (FAILED(devices->Item(d, device.put())) ||
            FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, manager.put_void())) ||
            FAILED(manager->GetSessionEnumerator(sessions.put())))
            continue;
        std::wstring deviceName = L"?";
        winrt::com_ptr<IPropertyStore> store;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, store.put()))) {
            PROPVARIANT value;
            PropVariantInit(&value);
            if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
                deviceName = value.pwszVal;
            PropVariantClear(&value);
        }
        int count = 0;
        sessions->GetCount(&count);
        for (int i = 0; i < count; ++i) {
            winrt::com_ptr<IAudioSessionControl> control;
            if (FAILED(sessions->GetSession(i, control.put())))
                continue;
            auto control2 = control.try_as<IAudioSessionControl2>();
            DWORD pid = 0;
            AudioSessionState state = AudioSessionStateExpired;
            if (!control2 || control2->IsSystemSoundsSession() == S_OK || FAILED(control2->GetProcessId(&pid)) ||
                pid == 0 || pid == GetCurrentProcessId() || FAILED(control->GetState(&state)) ||
                state == AudioSessionStateExpired)
                continue;
            auto process = processes.find(pid);
            if (process == processes.end())
                continue;
            AudioSessionEntry &entry = apps[Lower(process->second.exe)];
            entry.exe = process->second.exe;
            entry.roots.insert(AppRoot(pid, processes));
            entry.sessionPids.insert(pid);
            entry.devices.insert(deviceName);
            entry.active |= state == AudioSessionStateActive;
        }
    }
    return apps;
}

bool IsWindowsComponent(DWORD pid)
{
    static const std::wstring windowsDir = [] {
        wchar_t dir[MAX_PATH] = {};
        GetWindowsDirectoryW(dir, MAX_PATH);
        return Lower(std::wstring(dir) + L"\\");
    }();
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;
    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    const bool ok = QueryFullProcessImageNameW(process, 0, path, &size) != 0;
    CloseHandle(process);
    return ok && Lower(path).rfind(windowsDir, 0) == 0;
}

} // namespace

std::vector<AudioAppInfo> EnumerateAudioApplications()
{
    std::vector<AudioAppInfo> result;
    for (const auto &[key, entry] : CollectAudioSessions()) {
        // Hide Windows' own components (e.g. svchost.exe): the picker offers user applications.
        if (!entry.sessionPids.empty() && IsWindowsComponent(*entry.sessionPids.begin()))
            continue;
        result.push_back({entry.exe, entry.active});
    }
    std::stable_sort(result.begin(), result.end(), [](const AudioAppInfo &a, const AudioAppInfo &b) {
        return a.active != b.active ? a.active : Lower(a.exe) < Lower(b.exe);
    });
    return result;
}

void ListAudioApplications()
{
    const auto apps = CollectAudioSessions();
    Logf("Audio applications (sessions on active output devices; 'active' = currently playing):");
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto &[key, entry] : apps) {
            if (entry.active != (pass == 0))
                continue;
            std::wstring roots, sessionPids, deviceNames;
            for (DWORD pid : entry.roots)
                roots += std::to_wstring(pid) + L" ";
            for (DWORD pid : entry.sessionPids)
                sessionPids += std::to_wstring(pid) + L" ";
            for (const auto &name : entry.devices)
                deviceNames += name + L"; ";
            Logf("  %-26ls %-8s root pid %ls| session pid %ls| %ls", entry.exe.c_str(),
                 entry.active ? "active" : "inactive", roots.c_str(), sessionPids.c_str(), deviceNames.c_str());
        }
    }
    if (apps.empty())
        Logf("  (none)");
    Logf("Route with --audio-route \"Route Name=app.exe[,app2.exe]\" (repeatable; each route is its own NDI source)");
}

} // namespace link
