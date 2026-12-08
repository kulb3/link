// Link
#include "session.h"

#include "common.h"
#include "wgc_capture.h"

#include <psapi.h>
#include <tlhelp32.h>

namespace link {

namespace {

std::string Narrow(const std::wstring &text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), size, nullptr, nullptr);
    return result;
}

} // namespace

bool StreamingSession::Fail(SessionError error, const std::string &message)
{
    Logf("Session: start failed: %s", message.c_str());
    std::lock_guard lock(mutex_);
    status_ = SessionStatus{};
    status_.state = SessionState::Failed;
    status_.error = error;
    status_.message = message;
    return false;
}

bool StreamingSession::Start(const SessionConfig &config)
{
    if (live_)
        return true;
    config_ = config;
    const auto &v = config.video;
    Logf("Session: starting | main '%s' %dx%d @ %d/%d fps, %s, desktop audio %s | %zu audio route(s)",
         config.mainName.c_str(), v.width, v.height, v.fpsNum, v.fpsDen, v.stretch ? "stretch" : "fit",
         config.desktopAudio ? "on" : "off", config.routes.size());
    for (const auto &route : config.routes) {
        std::string apps;
        for (const auto &exe : route.executables)
            apps += " " + Narrow(exe);
        Logf("Session: audio route '%s':%s", route.name.c_str(), apps.c_str());
    }
    if (config.input.enabled)
        Logf("Session: input audio source '%s' from %s", config.input.name.c_str(),
             config.input.deviceId.empty() ? "the default input device" : "a selected input device");

    if (!library_.Loaded()) {
        if (!config.ndiConfigDir.empty())
            SetEnvironmentVariableW(L"NDI_CONFIG_DIR", config.ndiConfigDir.c_str());
        const std::wstring dir = FindNdiRuntimeDir(config.ndiRuntimeDir);
        if (!library_.Load(dir))
            return Fail(SessionError::NdiRuntime,
                        library_.LastError().empty() // missing: install; refused (signature): the specific reason
                            ? "NDI® 6 Runtime is required. Install the official NDI Runtime, then choose Check again. Your screen and audio are not being sent."
                            : library_.LastError());
    }


    // Border-free WGC is required on every start (the permission can change at any time).
    const WgcCapabilities caps = QueryWgcCapabilities();
    Logf("WGC: supported %s | IsBorderRequired API %s | Borderless access %s | cursor API %s | MinUpdateInterval API %s",
         caps.captureSupported ? "yes" : "no", caps.borderToggleApi ? "yes" : "no", caps.borderlessAccessName,
         caps.cursorToggleApi ? "yes" : "no", caps.minIntervalApi ? "yes" : "no");
    if (!caps.captureSupported)
        return Fail(SessionError::CaptureUnsupported, "Windows Graphics Capture is not supported on this PC.");
    if (!caps.borderToggleApi)
        return Fail(SessionError::BorderToggleUnavailable,
                    "This Windows version cannot hide the capture border. Windows 11 is required.");
    if (!caps.BorderlessAllowed())
        return Fail(SessionError::BorderlessDenied,
                    std::string("Windows is not allowing border-free screen capture (") + caps.borderlessAccessName +
                        "). Allow it in Windows Settings > Privacy & security, then start again.");


    main_ = std::make_unique<NdiSender>(library_);
    if (!main_->Create(config.mainName)) {
        main_.reset();
        return Fail(SessionError::NdiSource, "The NDI® source '" + config.mainName + "' could not be created.");
    }
    if (config.videoEnabled) {
        video_ = std::make_unique<VideoPipeline>();
        if (!video_->Start(config.video, caps, main_.get(), config.preview)) {
            video_.reset();
            main_.reset();
            return Fail(SessionError::Capture, "Screen capture could not start.");
        }
    }
    if (config.desktopAudio) {
        desktop_ = std::make_unique<DesktopAudio>();
        desktop_->Start(config.desktop, main_.get());
    }
    for (const auto &routeConfig : config.routes) {
        if (routeConfig.executables.empty()) {
            Logf("Session: audio route '%s' has no applications yet; not started", routeConfig.name.c_str());
            continue;
        }
        auto route = std::make_unique<AudioRoute>();
        if (route->Start(routeConfig, library_)) {
            routes_.push_back(std::move(route));
        } else {
            Logf("Session: audio route '%s' could not start", routeConfig.name.c_str());
            routesNotStarted_.push_back(routeConfig.name);
        }
    }
    if (config.input.enabled) { // optional: never fails the session
        input_ = std::make_unique<InputAudio>();
        if (!input_->Start(config.input, library_)) {
            Logf("Session: input audio source '%s' could not start", config.input.name.c_str());
            input_.reset();
            inputFailed_ = true;
        }
    }
    const int audioSources = int(routes_.size()) + (input_ ? 1 : 0);

    startQpc_ = QpcNow();
    live_ = true;
    {
        std::lock_guard lock(mutex_);
        status_ = SessionStatus{};
        status_.state = SessionState::Live;
        status_.routeSources = audioSources;
        status_.mainName = config.mainName;
        char summary[128];
        snprintf(summary, sizeof(summary), "%dx%d @ %g fps, %zu audio route%s", v.width, v.height,
                 double(v.fpsNum) / v.fpsDen, routes_.size(), routes_.size() == 1 ? "" : "s");
        status_.summary = summary;
        snprintf(summary, sizeof(summary), "%d\xC3\x97%d \xC2\xB7 %g fps", v.width, v.height, double(v.fpsNum) / v.fpsDen);
        status_.format = summary; // UTF-8 "1920×1080 · 90 fps"
    }
    monitorStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    monitor_ = std::thread([this] { Monitor(); });
    Logf("Session: live");
    return true;
}

void StreamingSession::Stop()
{
    if (!live_)
        return;
    SetEvent(monitorStop_);
    monitor_.join();
    CloseHandle(monitorStop_);
    monitorStop_ = nullptr;

    for (auto &route : routes_)
        route->Stop();
    if (input_)
        input_->Stop();
    if (desktop_)
        desktop_->Stop();
    if (video_)
        video_->Stop();
    const double seconds = QpcToMs(QpcNow() - startQpc_) / 1000.0;
    if (video_)
        video_->LogSummary(seconds);
    if (desktop_)
        desktop_->LogSummary(seconds);
    for (auto &route : routes_)
        route->LogSummary(seconds);
    if (input_)
        input_->LogSummary(seconds);

    // Destroying the senders removes every Link NDI source from the network.
    routes_.clear();
    routesNotStarted_.clear();
    inputFailed_ = false;
    input_.reset();
    desktop_.reset();
    video_.reset();
    main_.reset();
    live_ = false;
    {
        std::lock_guard lock(mutex_);
        status_ = SessionStatus{};
    }
    Logf("Session: stopped after %.1f s; all NDI sources removed", seconds);
}

SessionStatus StreamingSession::Status()
{
    std::lock_guard lock(mutex_);
    return status_;
}

SessionProblem DescribeSessionProblem(const SessionHealth &health)
{
    SessionProblem problem;
    auto add = [&](const char *title, const std::string &detail) {
        if (problem.title.empty())
            problem.title = title;
        problem.detail += (problem.detail.empty() ? "" : " ") + detail;
    };
    switch (health.video) {
    case VideoProblem::DisplayUnavailable:
        add("Display unavailable",
            "The selected display is not connected. Sending black until it is back; no other display is shown.");
        break;
    case VideoProblem::CaptureUnavailable:
        add("No picture", "Windows screen capture did not start. Sending black and retrying.");
        break;
    case VideoProblem::DeviceLost:
        add("No picture", "The graphics device was reset (for example by a driver update). Recovering; no video is sent meanwhile.");
        break;
    case VideoProblem::None:
        break;
    }
    auto list = [](const std::vector<std::string> &names) {
        std::string text;
        for (size_t i = 0; i < names.size(); ++i)
            text += (i ? ", '" : "'") + names[i] + "'";
        return text;
    };
    if (health.desktopAudioDown)
        add("Audio problem", "Desktop audio is not being captured (no usable output device).");
    if (!health.routesFailing.empty())
        add("Audio problem", "Audio route " + list(health.routesFailing) + " cannot capture a running app; it sends silence for it.");
    if (!health.routesNotStarted.empty())
        add("Audio problem", "Audio route " + list(health.routesNotStarted) + " could not start.");
    if (health.inputAudioFailed)
        add("Audio problem", "The input audio source could not start.");
    else if (health.inputAudioDown)
        add("Audio problem", "The input device is not available; the input source sends silence.");
    return problem;
}

void StreamingSession::Monitor()
{
    SetThreadDescription(GetCurrentThread(), L"link-session-monitor");
    int lastConnections = 0;
    int64_t lastStats = QpcNow();
    int64_t lastRouteCheck = 0;
    SessionProblem pendingProblem, shownProblem;
    int64_t pendingSince = QpcNow();
    while (WaitForSingleObject(monitorStop_, 50) == WAIT_TIMEOUT) {
        if (QpcNow() - lastRouteCheck >= QpcFrequency() / 2) {
            int connected = 0;
            for (auto &route : routes_)
                connected += route->Connections() > 0;
            if (input_)
                connected += input_->Connections() > 0;
            SessionHealth health;
            health.video = video_ ? video_->Problem() : VideoProblem::None;
            health.desktopAudioDown = desktop_ && !desktop_->Capturing();
            health.inputAudioDown = input_ && !input_->Capturing();
            health.inputAudioFailed = inputFailed_;
            for (auto &route : routes_)
                if (route->CaptureFailing())
                    health.routesFailing.push_back(route->Name());
            health.routesNotStarted = routesNotStarted_;
            const SessionProblem current = DescribeSessionProblem(health);
            // Shown (and logged) only once it has lasted kProblemDebounceSeconds; cleared at once when it ends.
            if (current.detail != pendingProblem.detail) {
                pendingProblem = current;
                pendingSince = QpcNow();
            }
            const bool lasting = QpcToMs(QpcNow() - pendingSince) / 1000.0 >= kProblemDebounceSeconds;
            const SessionProblem problem = current.title.empty() || lasting ? current : shownProblem;
            if (problem.detail != shownProblem.detail) {
                Logf("Session: %s", problem.title.empty() ? "all sources working" : ("degraded: " + problem.detail).c_str());
                shownProblem = problem;
            }
            std::lock_guard lock(mutex_);
            status_.routesConnected = connected;
            status_.problem = problem.title;
            status_.problemDetail = problem.detail;
            lastRouteCheck = QpcNow();
        }
        const int connections = main_->Connections();
        if (connections != lastConnections) {
            Logf("NDI '%s': receiver connections %d -> %d", config_.mainName.c_str(), lastConnections, connections);
            lastConnections = connections;
            std::lock_guard lock(mutex_);
            status_.mainConnections = connections;
        }
        const double sinceStats = QpcToMs(QpcNow() - lastStats) / 1000.0;
        if (sinceStats >= config_.statsSeconds) {
            if (video_)
                video_->LogInterval(sinceStats);
            if (desktop_)
                desktop_->LogInterval(sinceStats);
            for (auto &route : routes_)
                route->LogInterval(sinceStats);
            if (input_)
                input_->LogInterval(sinceStats);
            lastStats = QpcNow();
        }
    }
}

void LogSystemInfo(const char *product)
{
    using RtlGetVersionFn = LONG(WINAPI *)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW version{sizeof(version)};
    if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
        fn(&version);
    Logf("%s | Windows %lu.%lu build %lu | pid %lu", product, version.dwMajorVersion, version.dwMinorVersion,
         version.dwBuildNumber, GetCurrentProcessId());
    int index = 0;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            int &i = *reinterpret_cast<int *>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            GetMonitorInfoW(monitor, &info);
            Logf("Monitor %d: %ls %ldx%ld at (%ld,%ld)%s", i++, info.szDevice, info.rcMonitor.right - info.rcMonitor.left,
                 info.rcMonitor.bottom - info.rcMonitor.top, info.rcMonitor.left, info.rcMonitor.top,
                 (info.dwFlags & MONITORINFOF_PRIMARY) ? " primary" : "");
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&index));
}

void LogProcessResources(const char *label)
{
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&memory), sizeof(memory));
    DWORD handles = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles);
    int threads = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry{sizeof(entry)};
        for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
            threads += entry.th32OwnerProcessID == GetCurrentProcessId();
        CloseHandle(snapshot);
    }
    Logf("Resources %s: private %.1f MB, working set %.1f MB, handles %lu, threads %d, GDI %lu, USER %lu", label,
         memory.PrivateUsage / 1048576.0, memory.WorkingSetSize / 1048576.0, handles, threads,
         GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS), GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS));
}

} // namespace link
