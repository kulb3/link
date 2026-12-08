// Link
//
// Console test harness for the streaming engine (the product host is the tray app, tray_main.cpp).
#include "app_audio.h"
#include "common.h"
#include "session.h"
#include "settings.h"
#include "wgc_capture.h"

#include <cwchar>
#include <string>

namespace {

HANDLE g_stop = nullptr;
HANDLE g_done = nullptr;

BOOL WINAPI OnConsoleControl(DWORD type)
{
    SetEvent(g_stop);
    // Closing the console window terminates the process when this returns; allow cleanup first.
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT)
        WaitForSingleObject(g_done, 4000);
    return TRUE;
}

struct Options {
    link::SessionConfig session;
    int routeLatencyMs = 30;
    bool listAudioApps = false;
    bool listInputDevices = false;
    std::wstring logDir = L"logs";
    bool checkOnly = false;
    double durationSeconds = 0;
    int cycles = 0;           // >0: repeated Start/Stop stability test in one process
    double cycleOnSeconds = 6;
    double cycleOffSeconds = 3;
};

void PrintUsage()
{
    wprintf(L"link-proto [options]\n"
            L"  --width N --height N     output size (default 1920x1080)\n"
            L"  --fps N[/D]              output frame rate (default 90)\n"
            L"  --fit | --stretch        keep aspect ratio with bars (default) or fill\n"
            L"  --monitor N              monitor index (default: primary)\n"
            L"  --no-cursor              do not capture the cursor\n"
            L"  --min-update-ms X        development override of the WGC MinUpdateInterval\n"
            L"                           (default: automatic from FPS; 0 = Windows default)\n"
            L"  --no-audio               main source without desktop audio\n"
            L"  --no-keepalive           desktop audio: no silent keep-alive render stream\n"
            L"  --audio-route \"Name=A.exe[,B.exe]\"\n"
            L"                           additional audio-only NDI source carrying only these\n"
            L"                           applications (and their child processes); repeatable.\n"
            L"                           Without 'Name=' the source is named 'Link <first app>'\n"
            L"  --route-latency-ms N     mixing delay for audio routes (default 30)\n"
            L"  --list-audio-apps        list applications with audio sessions and exit\n"
            L"  --input-audio            additional audio-only NDI source from a Windows audio input\n"
            L"                           device (default input device unless --input-device)\n"
            L"  --input-device ID        input endpoint ID for --input-audio (see --list-input-devices)\n"
            L"  --input-name TEXT        NDI name of the input audio source (default 'Link Input')\n"
            L"  --list-input-devices     list active audio input devices and exit\n"
            L"  --name TEXT              main NDI source name (video + desktop audio)\n"
            L"  --ndi-dir PATH           NDI runtime folder (default: the installed runtime, last the exe folder)\n"
            L"  --log-dir PATH           log folder (default: .\\logs)\n"
            L"  --duration S             stop after S seconds\n"
            L"  --stats S                stats interval (default 10)\n"
            L"  --cycles N [--cycle-on S] [--cycle-off S]\n"
            L"                           repeated Start/Stop test (default 6 s on, 3 s off)\n"
            L"  --check-borderless       only report WGC borderless availability\n"
           L"  --wgc-stress [N]         WGC start/stop N times (200) under a load window\n"
            L"  --preview-exit-stress [N]  exit/WM_ENDSESSION with the preview drawing, N times (50)\n"
            L"  --ndi-runtime-check      a tampered runtime copy next to the exe is refused\n"
           L"Stop: Ctrl+C, close the window, or signal event Local\\Link.Proto.Stop\n");
}

std::string Narrow(const wchar_t *text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
    return result;
}

bool ParseOptions(int argc, wchar_t **argv, Options &options)
{
    auto &session = options.session;
    auto &video = session.video;
    session.mainName = "Link Test";
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        auto next = [&]() -> const wchar_t * { return i + 1 < argc ? argv[++i] : nullptr; };
        const wchar_t *value = nullptr;
        if (arg == L"--width" && (value = next()))
            video.width = _wtoi(value);
        else if (arg == L"--height" && (value = next()))
            video.height = _wtoi(value);
        else if (arg == L"--fps" && (value = next())) {
            video.fpsNum = _wtoi(value);
            const wchar_t *slash = wcschr(value, L'/');
            video.fpsDen = slash ? _wtoi(slash + 1) : 1;
        } else if (arg == L"--fit")
            video.stretch = false;
        else if (arg == L"--stretch")
            video.stretch = true;
        else if (arg == L"--monitor" && (value = next()))
            video.monitorIndex = _wtoi(value);
        else if (arg == L"--no-cursor")
            video.cursor = false;
        else if (arg == L"--min-update-ms" && (value = next()))
            video.minUpdateInterval100ns = int64_t(_wtof(value) * 10000.0);
        else if (arg == L"--no-audio")
            session.desktopAudio = false;
        else if (arg == L"--no-video")
            session.videoEnabled = false; // lifecycle isolation tests only
        else if (arg == L"--no-keepalive")
            session.desktop.keepAlive = false;
        else if (arg == L"--audio-route" && (value = next())) {
            link::AudioRouteConfig route;
            if (!link::ParseAudioRoute(value, route) || route.executables.empty()) {
                wprintf(L"--audio-route needs at least one executable\n");
                return false;
            }
            session.routes.push_back(route);
        } else if (arg == L"--route-latency-ms" && (value = next()))
            options.routeLatencyMs = std::clamp(_wtoi(value), 10, 500);
        else if (arg == L"--list-audio-apps")
            options.listAudioApps = true;
        else if (arg == L"--input-audio")
            session.input.enabled = true;
        else if (arg == L"--input-device" && (value = next()))
            session.input.deviceId = value;
        else if (arg == L"--input-name" && (value = next()))
            session.input.name = Narrow(value);
        else if (arg == L"--list-input-devices")
            options.listInputDevices = true;
        else if (arg == L"--name" && (value = next()))
            session.mainName = Narrow(value);
        else if (arg == L"--ndi-dir" && (value = next()))
            session.ndiRuntimeDir = value;
        else if (arg == L"--log-dir" && (value = next()))
            options.logDir = value;
        else if (arg == L"--duration" && (value = next()))
            options.durationSeconds = _wtof(value);
        else if (arg == L"--stats" && (value = next()))
            session.statsSeconds = std::max(1.0, _wtof(value));
        else if (arg == L"--cycles" && (value = next()))
            options.cycles = std::max(0, _wtoi(value));
        else if (arg == L"--cycle-on" && (value = next()))
            options.cycleOnSeconds = std::max(1.0, _wtof(value));
        else if (arg == L"--cycle-off" && (value = next()))
            options.cycleOffSeconds = std::max(0.5, _wtof(value));
        else if (arg == L"--check-borderless")
            options.checkOnly = true;
        else {
            PrintUsage();
            return false;
        }
    }
    for (auto &route : session.routes)
        route.latencyMs = options.routeLatencyMs;
    if (video.width < 64 || video.height < 64 || video.width % 2 || video.fpsNum <= 0 || video.fpsDen <= 0) {
        wprintf(L"Invalid output size or frame rate (width must be even).\n");
        return false;
    }
    return true;
}

int ExitCodeFor(link::SessionError error)
{
    switch (error) {
    case link::SessionError::CaptureUnsupported:
    case link::SessionError::BorderToggleUnavailable:
    case link::SessionError::BorderlessDenied: return 3;
    case link::SessionError::NdiRuntime:
    case link::SessionError::NdiSource: return 4;
    default: return 5;
    }
}

} // namespace

int RunUiSelfTest();
int RunStressTool(int argc, wchar_t **argv); // cli_stress.cpp: bounded stress runs

int wmain(int argc, wchar_t **argv)
{
    using namespace link;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc == 2 && wcscmp(argv[1], L"--ui-selftest") == 0) return RunUiSelfTest();
    if (argc == 4 && wcscmp(argv[1], L"--signature-bmp") == 0) // --signature-bmp HEIGHT PATH: the live plate as a picture
        return link::RenderSignatureBmp(_wtoi(argv[2]), argv[3]) ? 0 : 1;
   if (argc >= 2 && (wcscmp(argv[1], L"--wgc-stress") == 0 || wcscmp(argv[1], L"--preview-exit-stress") == 0 ||
                      wcscmp(argv[1], L"--ndi-runtime-check") == 0))
        return RunStressTool(argc, argv);

    Options options;
    if (!ParseOptions(argc, argv, options))
        return 2;

    CreateDirectoryW(options.logDir.c_str(), nullptr);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t logName[64];
    swprintf_s(logName, L"\\link-proto-%04u%02u%02u-%02u%02u%02u.log", now.wYear, now.wMonth, now.wDay, now.wHour,
               now.wMinute, now.wSecond);
    LogOpen(options.logDir + logName);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    LogSystemInfo("Link engine test harness (CLI)");

    if (options.listAudioApps) {
        ListAudioApplications();
        LogClose();
        return 0;
    }
    if (options.listInputDevices) {
        const auto devices = link::EnumerateInputDevices();
        for (size_t i = 0; i < devices.size(); ++i)
            wprintf(L"%s%ls\n    %ls\n", devices[i].isDefault ? L"(default) " : L"", devices[i].name.c_str(), devices[i].id.c_str());
        if (devices.empty())
            wprintf(L"No active audio input devices.\n");
        LogClose();
        return 0;
    }
    if (options.checkOnly && options.cycles > 0) { // lifecycle isolation: repeated permission queries only
        LogProcessResources("before capability queries");
        for (int i = 1; i <= options.cycles; ++i) {
            QueryWgcCapabilities();
            if (i == 1 || i % 20 == 0) {
                char label[48];
                snprintf(label, sizeof(label), "after %d capability queries", i);
                LogProcessResources(label);
            }
        }
        LogClose();
        return 0;
    }
    if (options.checkOnly) {
        const WgcCapabilities caps = QueryWgcCapabilities();
        Logf("WGC: supported %s | IsBorderRequired API %s | Borderless access %s", caps.captureSupported ? "yes" : "no",
             caps.borderToggleApi ? "yes" : "no", caps.borderlessAccessName);
        LogClose();
        return caps.captureSupported && caps.BorderlessAllowed() ? 0 : 3;
    }

    // Named so a test harness can request a clean stop (SetEvent) without console access.
    g_stop = CreateEventW(nullptr, TRUE, FALSE, L"Local\\Link.Proto.Stop");
    if (GetLastError() == ERROR_ALREADY_EXISTS)
        ResetEvent(g_stop); // a stop request left over from a previous instance must not stop this one
    g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleControl, TRUE);

    int exitCode = 0;
    {
        StreamingSession session;
        if (options.cycles > 0) {
            LogProcessResources("before cycles");
            for (int cycle = 1; cycle <= options.cycles; ++cycle) {
                Logf("Cycle %d/%d: start", cycle, options.cycles);
                if (!session.Start(options.session)) {
                    exitCode = ExitCodeFor(session.Status().error);
                    break;
                }
                const bool stopped = WaitForSingleObject(g_stop, DWORD(options.cycleOnSeconds * 1000)) == WAIT_OBJECT_0;
                session.Stop();
                char label[32];
                snprintf(label, sizeof(label), "after cycle %d", cycle);
                LogProcessResources(label);
                if (stopped || WaitForSingleObject(g_stop, DWORD(options.cycleOffSeconds * 1000)) == WAIT_OBJECT_0)
                    break;
            }
        } else if (!session.Start(options.session)) {
            exitCode = ExitCodeFor(session.Status().error);
        } else {
            Logf("Streaming. Press Ctrl+C or close this window to stop.");
            const DWORD wait = options.durationSeconds > 0 ? DWORD(options.durationSeconds * 1000) : INFINITE;
            WaitForSingleObject(g_stop, wait);
            session.Stop();
        }
    }
    Logf("Exit %d", exitCode);
    LogClose();
    SetEvent(g_done);
    return exitCode;
}
