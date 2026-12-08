// Link. CLI-only bounded stress runs for manual tests (linked only into link-proto.exe,
// never into Link.exe):
//   --wgc-stress N           WGC capture start/stop N times under a full-refresh-rate load window
//   --preview-exit-stress N  exit and WM_ENDSESSION with the preview drawing (and a resize in progress), N times
//   --ndi-runtime-check      a tampered runtime copy next to the exe is refused; the installed runtime loads
// Every run is bounded by a watchdog, starts nothing that outlives it, and writes only next to the exe (b4-stress\).
// Nothing is saved from the captured picture; the exit run's NDI source exists only while each iteration runs.
#include "cli_window_access.h"
#include "common.h"
#include "ndi_sender.h"
#include "preview_host.h"
#include "session.h"
#include "status_window.h"
#include "tray_lifecycle.h"
#include "video_pipeline.h"
#include "wgc_capture.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>

namespace {

using namespace link;

std::wstring ExeDir()
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir = path;
    return dir.substr(0, dir.find_last_of(L'\\'));
}

struct Resources {
    DWORD handles = 0, gdi = 0, user = 0, threads = 0;
    size_t privateBytes = 0;
};

Resources Measure()
{
    Resources r;
    GetProcessHandleCount(GetCurrentProcess(), &r.handles);
    r.gdi = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    r.user = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&memory), sizeof(memory)))
        r.privateBytes = memory.PrivateUsage;
    if (HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); snapshot != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry{sizeof(entry)};
        for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
            r.threads += entry.th32OwnerProcessID == GetCurrentProcessId();
        CloseHandle(snapshot);
    }
    return r;
}

void PrintResources(const char *label, const Resources &r)
{
    wprintf(L"  %-18hs handles %lu, threads %lu, GDI %lu, USER %lu, private %.1f MB\n", label, r.handles, r.threads, r.gdi, r.user,
            double(r.privateBytes) / (1024.0 * 1024.0));
}

// Open handles of this process by object type (NtQueryObject, type information only), to name what grows.
std::map<std::wstring, int> HandleTypes()
{
    using QueryFn = NTSTATUS(NTAPI *)(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
    std::map<std::wstring, int> types;
    alignas(8) unsigned char buffer[1024];
    for (ULONG_PTR value = 4; query && value < 0x40000; value += 4) {
        DWORD flags = 0;
        const HANDLE handle = reinterpret_cast<HANDLE>(value);
        if (!GetHandleInformation(handle, &flags))
            continue;
        ULONG length = 0;
        if (query(handle, ObjectTypeInformation, buffer, sizeof(buffer), &length) >= 0) {
            const auto *info = reinterpret_cast<const PUBLIC_OBJECT_TYPE_INFORMATION *>(buffer);
            types[std::wstring(info->TypeName.Buffer, info->TypeName.Length / sizeof(wchar_t))]++;
        }
    }
    return types;
}

void PrintHandleGrowth(const std::map<std::wstring, int> &before, const std::map<std::wstring, int> &after)
{
    for (const auto &[type, count] : after) {
        const auto it = before.find(type);
        const int was = it == before.end() ? 0 : it->second;
        if (count != was)
            wprintf(L"    handle type %-20ls %d -> %d\n", type.c_str(), was, count);
    }
}

// Ends the process when one step takes longer than its bound: a hang is reported, and the operating system then
// closes every capture session, window and NDI source this process holds.
class Watchdog {
public:
    Watchdog() : thread_([this] { Run(); }) {}
    ~Watchdog()
    {
        done_ = true;
        thread_.join();
    }
    void Arm(DWORD milliseconds, int iteration, const char *step)
    {
        iteration_ = iteration;
        step_ = step;
        deadline_ = GetTickCount64() + milliseconds;
    }
    void Disarm() { deadline_ = 0; }

private:
    void Run()
    {
        while (!done_) {
            Sleep(100);
            const ULONGLONG deadline = deadline_.load();
            if (deadline && GetTickCount64() > deadline) {
                wprintf(L"HANG: iteration %d, step '%hs' exceeded its bound; ending the process\n", iteration_.load(), step_.load());
                fflush(stdout);
                TerminateProcess(GetCurrentProcess(), 9);
            }
        }
    }
    std::atomic<bool> done_{false};
    std::atomic<ULONGLONG> deadline_{0};
    std::atomic<int> iteration_{0};
    std::atomic<const char *> step_{""};
    std::thread thread_;
};

void Pump(DWORD milliseconds)
{
    const ULONGLONG end = GetTickCount64() + milliseconds;
    do {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        MsgWaitForMultipleObjectsEx(0, nullptr, 2, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    } while (GetTickCount64() < end);
}

// A small, non-activating, topmost window in the corner of the primary work area that presents a new frame on every
// vertical blank, so the desktop changes at the display's full refresh rate and WGC delivers frames continuously.
class LoadWindow {
public:
    void Start(const RECT &work)
    {
        thread_ = std::thread([this, work] { Run(work); });
        for (int i = 0; i < 300 && presents_ < 10 && !failed_; ++i)
            Sleep(10);
    }
    void Stop()
    {
        stop_ = true;
        if (thread_.joinable())
            thread_.join();
    }
    uint64_t Presents() const { return presents_; }
    bool Running() const { return presents_ >= 10 && !failed_; }

private:
    void Run(RECT work)
    {
        const wchar_t *cls = L"LinkStressLoad";
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = cls;
        RegisterClassW(&wc);
        const int width = 192, height = 108;
        HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, cls, L"Link stress load",
                                      WS_POPUP, work.right - width - 8, work.top + 8, width, height, nullptr, nullptr,
                                      wc.hInstance, nullptr);
        winrt::com_ptr<ID3D11Device> device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        winrt::com_ptr<IDXGISwapChain1> swap;
        if (window && SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                                  nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()))) {
            winrt::com_ptr<IDXGIDevice> dxgi = device.as<IDXGIDevice>();
            winrt::com_ptr<IDXGIAdapter> adapter;
            winrt::com_ptr<IDXGIFactory2> factory;
            dxgi->GetAdapter(adapter.put());
            adapter->GetParent(__uuidof(IDXGIFactory2), factory.put_void());
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = width;
            desc.Height = height;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 2;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            factory->CreateSwapChainForHwnd(device.get(), window, &desc, nullptr, nullptr, swap.put());
        }
        if (!swap) {
            failed_ = true;
        } else {
            ShowWindow(window, SW_SHOWNOACTIVATE);
            for (uint64_t frame = 0; !stop_; ++frame) {
                MSG message;
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                    DispatchMessageW(&message);
                winrt::com_ptr<ID3D11Texture2D> back;
                winrt::com_ptr<ID3D11RenderTargetView> target;
                swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void());
                device->CreateRenderTargetView(back.get(), nullptr, target.put());
                const float phase = float(frame % 120) / 120.0f;
                const float colour[4] = {phase, 1.0f - phase, float((frame / 7) % 2), 1.0f};
                context->ClearRenderTargetView(target.get(), colour);
                swap->Present(1, 0);
                ++presents_;
            }
        }
        swap = nullptr;
        context = nullptr;
        device = nullptr;
        if (window)
            DestroyWindow(window);
        UnregisterClassW(cls, GetModuleHandleW(nullptr));
    }
    std::thread thread_;
    std::atomic<bool> stop_{false}, failed_{false};
    std::atomic<uint64_t> presents_{0};
};

int RunWgcStress(int cycles)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    wprintf(L"WGC: capture start/stop %d times under load\n", cycles);
    const WgcCapabilities caps = QueryWgcCapabilities();
    wprintf(L"  WGC supported %d, borderless %hs (%hs)\n", caps.captureSupported, caps.BorderlessAllowed() ? "allowed" : "not allowed",
            caps.borderlessAccessName);
    if (!caps.captureSupported)
        return 3;
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, device.put(), nullptr, context.put())))
        return 3;
    const HMONITOR monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(monitor, &info);
    LoadWindow load;
    load.Start(info.rcWork);
    wprintf(L"  load window %hs\n", load.Running() ? "presenting" : "NOT presenting");

    Watchdog watchdog;
    const unsigned seed = GetTickCount();
    std::mt19937 random(seed);
    wprintf(L"  random seed %u\n", seed);
    WgcCapture longLived; // even cycles reuse one object (as the video thread does); odd cycles destroy theirs right after Stop
    int startFailures = 0, emptyCycles = 0;
    uint64_t arrivals = 0, fresh = 0;
    double slowestStopMs = 0;
    Resources warm{}, half{}, end{};
    std::map<std::wstring, int> warmTypes;
    const ULONGLONG began = GetTickCount64();
    for (int i = 1; i <= cycles; ++i) {
        watchdog.Arm(10000, i, "capture cycle");
        std::unique_ptr<WgcCapture> own = i % 2 ? std::make_unique<WgcCapture>() : nullptr;
        WgcCapture &capture = own ? *own : longLived;
        const uint64_t before = capture.Arrivals();
        if (!capture.Start(device.get(), monitor, caps, false, 10000)) { // 1 ms: as many frames as DWM composes
            ++startFailures;
            continue;
        }
        const ULONGLONG until = GetTickCount64() + 10 + random() % 190;
        while (GetTickCount64() < until) {
            fresh += capture.Acquire().fresh ? 1 : 0;
            Sleep(1);
        }
        const uint64_t got = capture.Arrivals() - before;
        arrivals += got;
        emptyCycles += got == 0;
        LARGE_INTEGER t0, t1, frequency;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&t0);
        if (own)
            own.reset(); // ~WgcCapture stops; callbacks may still be in flight on the pool's threads
        else
            capture.Stop();
        QueryPerformanceCounter(&t1);
        context->Flush(); // D3D11 destroys released objects (the pool's shared surfaces) on a flush, as the video thread's work does
        slowestStopMs = std::max(slowestStopMs, double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(frequency.QuadPart));
        Sleep(random() % 20); // 0: restart at once
        if (i == 10) {
            warm = Measure();
            warmTypes = HandleTypes();
        }
        if (i == cycles / 2)
            half = Measure();
    }
    watchdog.Arm(10000, cycles, "load window stop");
    load.Stop();
    longLived.Stop();
    context->Flush();
    Sleep(5000); // the system releases what it holds for the closed sessions
    watchdog.Disarm();
    end = Measure();
    const double seconds = double(GetTickCount64() - began) / 1000.0;
    wprintf(L"  %d cycles in %.1f s: %llu frames arrived, %llu fresh frames taken, %d cycles without a frame, %d start failures\n",
            cycles, seconds, arrivals, fresh, emptyCycles, startFailures);
    wprintf(L"  slowest Stop %.1f ms; load window presented %llu frames\n", slowestStopMs, load.Presents());
    PrintResources("after cycle 10", warm);
    PrintResources("half way", half);
    PrintResources("all + 5 s idle", end);
    PrintHandleGrowth(warmTypes, HandleTypes());
    const bool ok = startFailures == 0 && emptyCycles * 20 <= cycles && slowestStopMs < 1000;
    wprintf(L"%hs WGC: %d WGC start/stop cycles under load: no crash or hang%hs\n", ok ? "PASS" : "FAIL", cycles,
            ok ? ", frames in every cycle but at most 5%, Stop under 1 s" : " (see the counts above)");
    // Reported, not failed: what grows here is held for the closed capture sessions (the types are printed above).
    if (cycles > 20 && (end.handles > warm.handles + 64 || end.gdi > warm.gdi + 16 || end.user > warm.user + 16 || end.threads > warm.threads + 8))
        wprintf(L"WARN WGC: after cycle 10 the process grew by %ld handles, %ld threads, %ld GDI and %ld USER objects\n",
                long(end.handles) - long(warm.handles), long(end.threads) - long(warm.threads), long(end.gdi) - long(warm.gdi),
                long(end.user) - long(warm.user));
    winrt::uninit_apartment();
    return ok ? 0 : 1;
}

// The tray's shutdown order (Shutdown in tray_main.cpp): DetachPreview(1000), stop the session (joins the video
// thread while the UI thread pumps nothing), destroy the window. Run directly (Exit) or through HandleEndSession on
// a tray-like window (WM_ENDSESSION: logoff and Restart Manager close).
std::function<void(const char *)> g_endSession;
LRESULT CALLBACK ProbeProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_ENDSESSION) {
        HandleEndSession(window, wParam, lParam, g_endSession);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

int RunPreviewExitStress(int iterations)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    wprintf(L"Exit: exit and WM_ENDSESSION with the preview drawing, %d times\n", iterations);
    const WgcCapabilities caps = QueryWgcCapabilities();
    NdiLibrary ndi;
    if (!caps.captureSupported || !ndi.Load(FindNdiRuntimeDir())) {
        wprintf(L"FAIL Exit: needs WGC and the installed NDI runtime (%hs)\n", ndi.LastError().c_str());
        return 4;
    }
    const std::wstring dir = ExeDir() + L"\\b4-stress", settings = dir + L"\\preview-exit-settings.ini";
    CreateDirectoryW(dir.c_str(), nullptr);
    const wchar_t *probeClass = L"LinkStressProbe";
    WNDCLASSW wc{};
    wc.lpfnWndProc = ProbeProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = probeClass;
    RegisterClassW(&wc);
    const std::string source = "Link stress test " + std::to_string(GetCurrentProcessId());

    Watchdog watchdog;
    const unsigned seed = GetTickCount();
    std::mt19937 random(seed);
    wprintf(L"  random seed %u; NDI source '%hs' exists only during each iteration\n", seed, source.c_str());
    int drawn = 0, detachTimeouts = 0, stillAttached = 0, probeLeft = 0, startFailures = 0, resized = 0, byMode[3] = {};
    ULONGLONG slowestDetach = 0, slowestStop = 0;
    Resources warm{};
    for (int i = 1; i <= iterations; ++i) {
        watchdog.Arm(15000, i, "start");
        PreviewHost preview;
        StatusWindow window;
        window.Create(GetModuleHandleW(nullptr), &preview, {}, settings);
        const HWND handle = WindowTestAccess::Handle(window);
        ShowWindow(handle, SW_SHOWNOACTIVATE);
        SessionStatus live;
        live.state = SessionState::Live;
        live.mainName = source;
        live.format = "1280x720 \xC2\xB7 60 fps";
        window.Update(live, false, {});
        auto sender = std::make_unique<NdiSender>(ndi);
        VideoPipeline pipeline;
        VideoConfig video;
        video.width = 1280;
        video.height = 720;
        video.fpsNum = 60;
        video.cursor = false;
        if (!sender->Create(source) || !pipeline.Start(video, caps, sender.get(), &preview)) {
            ++startFailures;
            window.Destroy();
            continue;
        }
        for (int wait = 0; wait < 150 && !preview.attached; ++wait)
            Pump(20);
        drawn += preview.attached ? 1 : 0;
        Pump(100 + random() % 500);
        if (i % 2 == 0) { // a resize in progress: the video thread resizes its swap chain while shutdown begins
            ++resized;
            RECT rect;
            GetWindowRect(handle, &rect);
            for (int step = 1; step <= 3; ++step)
                SetWindowPos(handle, nullptr, 0, 0, rect.right - rect.left + 37 * step, rect.bottom - rect.top + 23 * step,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        ULONGLONG detachMs = 0, stopMs = 0;
        bool shutDown = false;
        auto shutdown = [&](const char *) {
            watchdog.Arm(15000, i, "shutdown");
            const ULONGLONG t0 = GetTickCount64();
            window.DetachPreview(1000);
            const ULONGLONG t1 = GetTickCount64();
            stillAttached += preview.attached ? 1 : 0;
            pipeline.Stop();
            const ULONGLONG t2 = GetTickCount64();
            sender.reset(); // the NDI source is removed
            window.Destroy();
            detachMs = t1 - t0;
            stopMs = t2 - t1;
            shutDown = true;
        };
        const int mode = i % 3;
        ++byMode[mode];
        if (mode == 0) {
            shutdown("exit");
        } else {
            g_endSession = shutdown;
            HWND probe = CreateWindowExW(0, probeClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
            SendMessageW(probe, WM_ENDSESSION, TRUE, mode == 2 ? ENDSESSION_CLOSEAPP : ENDSESSION_LOGOFF);
            probeLeft += IsWindow(probe) ? 1 : 0; // HandleEndSession destroys the window, so the message loop would end
            if (IsWindow(probe))
                DestroyWindow(probe);
            g_endSession = nullptr;
        }
        if (!shutDown)
            shutdown("not run");
        detachTimeouts += detachMs >= 1000 ? 1 : 0;
        slowestDetach = std::max(slowestDetach, detachMs);
        slowestStop = std::max(slowestStop, stopMs);
        watchdog.Arm(15000, i, "settle");
        Pump(30);
        if (i == 3)
            warm = Measure();
    }
    watchdog.Disarm();
    const Resources end = Measure();
    UnregisterClassW(probeClass, wc.hInstance);
    DeleteFileW(settings.c_str());
    RemoveDirectoryW(dir.c_str()); // only if empty
    wprintf(L"  %d iterations (exit %d, WM_ENDSESSION logoff %d, Restart Manager %d; %d with a resize in progress)\n", iterations,
            byMode[0], byMode[1], byMode[2], resized);
    wprintf(L"  preview drawn before shutdown %d/%d; start failures %d; DetachPreview timeouts %d; still attached after detach %d\n",
            drawn, iterations, startFailures, detachTimeouts, stillAttached);
    wprintf(L"  slowest DetachPreview %llu ms, slowest video thread join %llu ms; end-session window left %d\n", slowestDetach,
            slowestStop, probeLeft);
    PrintResources("after iteration 3", warm);
    PrintResources("after all", end);
    const bool leak = iterations > 10 && (end.gdi > warm.gdi + 32 || end.user > warm.user + 32); // window objects
    if (iterations > 10 && end.handles > warm.handles + 64) // reported as in the WGC run: each iteration also starts a capture
        wprintf(L"WARN Exit: after iteration 3 the process grew by %ld handles\n", long(end.handles) - long(warm.handles));
    const bool ok = startFailures == 0 && drawn == iterations && detachTimeouts == 0 && stillAttached == 0 && probeLeft == 0 &&
                    slowestStop < 3000 && !leak;
    wprintf(L"%hs Exit: exit/WM_ENDSESSION with the preview drawing: no hang%hs\n", ok ? "PASS" : "FAIL",
            ok ? ", the preview released before every join, no GDI/USER growth" : " (see the counts above)");
    winrt::uninit_apartment();
    return ok ? 0 : 1;
}

// A tampered copy of the installed runtime placed next to the exe (where the search looks last) is never used:
// the installed runtime is still chosen, an explicit load of the copy is refused with the reason and the official
// download, the copy is never mapped into the process, and the installed runtime loads.
int RunNdiRuntimeCheck()
{
    wprintf(L"NDI signature: runtime check with a tampered copy next to the exe\n");
    int failures = 0;
    auto check = [&](bool condition, const char *name) {
        failures += condition ? 0 : 1;
        wprintf(L"%hs %hs\n", condition ? "PASS" : "FAIL", name);
    };
    const std::wstring installed = FindNdiRuntimeDir(), exeDir = ExeDir();
    if (installed.empty() || _wcsicmp(installed.c_str(), exeDir.c_str()) == 0) {
        wprintf(L"SKIP NDI signature: no installed NDI runtime outside the exe folder\n");
        return 2;
    }
    const std::wstring source = installed + L"\\Processing.NDI.Lib.x64.dll", copy = exeDir + L"\\Processing.NDI.Lib.x64.dll";
    std::wstring signer;
    std::string why;
    check(VerifyNdiRuntime(source, signer, why) && IsTrustedNdiSigner(signer), "NDI signature: the installed runtime verifies (NDI publisher)");
    wprintf(L"  installed: %ls (signer '%ls')\n", installed.c_str(), signer.c_str());
    if (!CopyFileW(source.c_str(), copy.c_str(), TRUE)) { // never overwrites a file that is not ours
        wprintf(L"FAIL NDI signature: could not place the copy at %ls (error %lu)\n", copy.c_str(), GetLastError());
        return 1;
    }
    bool flipped = false;
    if (HANDLE file = CreateFileW(copy.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        file != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{}, middle{};
        GetFileSizeEx(file, &size);
        middle.QuadPart = size.QuadPart / 2; // inside the image sections, covered by the Authenticode digest
        unsigned char byte = 0;
        DWORD done = 0;
        if (SetFilePointerEx(file, middle, nullptr, FILE_BEGIN) && ReadFile(file, &byte, 1, &done, nullptr) && done == 1) {
            byte ^= 0xFF;
            flipped = SetFilePointerEx(file, middle, nullptr, FILE_BEGIN) && WriteFile(file, &byte, 1, &done, nullptr) && done == 1;
        }
        CloseHandle(file);
    }
    check(flipped, "NDI signature: one byte of the copy changed");
    check(!VerifyNdiRuntime(copy, signer, why) && why.rfind("modified after signing", 0) == 0, "NDI signature: the tampered copy does not verify (modified after signing)");
    wprintf(L"  reason: %hs\n", why.c_str());
    check(_wcsicmp(FindNdiRuntimeDir().c_str(), installed.c_str()) == 0, "NDI signature: with the copy next to the exe, the installed runtime is still chosen");
    {
        NdiLibrary tampered;
        const bool loaded = tampered.Load(exeDir);
        check(!loaded && tampered.LastError().find("modified after signing") != std::string::npos &&
                  tampered.LastError().find("https://ndi.video/") != std::string::npos,
              "NDI signature: an explicit load of the tampered copy is refused with the reason and the official download");
        wprintf(L"  message: %hs\n", tampered.LastError().c_str());
        check(GetModuleHandleW(copy.c_str()) == nullptr, "NDI signature: the tampered copy was never mapped into the process");
        NdiLibrary real;
        check(real.Load(FindNdiRuntimeDir()) && real.Loaded() && real.Api() && GetModuleHandleW(source.c_str()) != nullptr,
              "NDI signature: the installed runtime loads and initializes");
        if (real.Loaded())
            wprintf(L"  loaded: NDI %hs\n", real.Api()->version());
    }
    const bool removed = DeleteFileW(copy.c_str()) != FALSE;
    check(removed, "NDI signature: the copy is removed again");
    wprintf(L"%hs NDI signature (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

} // namespace

// Called from cli_main.cpp for --wgc-stress, --preview-exit-stress and --ndi-runtime-check.
int RunStressTool(int argc, wchar_t **argv)
{
    const int count = argc >= 3 ? std::max(1, _wtoi(argv[2])) : 0;
    if (wcscmp(argv[1], L"--wgc-stress") == 0)
        return RunWgcStress(count ? count : 200);
    if (wcscmp(argv[1], L"--preview-exit-stress") == 0)
        return RunPreviewExitStress(count ? count : 50);
    return RunNdiRuntimeCheck();
}
