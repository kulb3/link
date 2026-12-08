// Link Diagnostics
// --selftest <dir>: unit checks for the collector. Writes selftest.txt (results)
// and selftest.zip plus the expected entry contents (expected-*.bin) to <dir> so
// tools/diagnostics/test-diagnostics.ps1 can verify the ZIP with .NET's reader.
// The registry checks use a throwaway key under HKCU\Software\Link Diagnostics
// Tests that is deleted afterwards; a normal run never writes to the registry.
#include "diag_collect.h"
#include "diag_zip.h"

#include <dxgi.h>

#include <cstdio>
#include <random>

namespace linkdiag {

int RunSelfTest(const std::wstring &directory)
{
    if (directory.empty())
        return 2;
    CreateDirectoryW(directory.c_str(), nullptr);
    std::string results;
    int failed = 0, total = 0;
    auto check = [&](bool ok, const char *name) {
        ++total;
        failed += ok ? 0 : 1;
        Appendf(results, "%s %s\n", ok ? "PASS" : "FAIL", name);
    };

    // --- DLL search: testers run this tool from Downloads; a DLL planted next to it must never load ---
    {
        DWORD ignored = 0;
        GetFileVersionInfoSizeW(L"kernel32.dll", &ignored); // the loads the collector itself makes
        IDXGIFactory1 *factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
            factory->Release();
        wchar_t system[MAX_PATH] = {};
        const UINT systemLength = GetSystemDirectoryW(system, MAX_PATH);
        auto fromSystem = [&](const wchar_t *name) {
            wchar_t path[MAX_PATH] = {};
            const HMODULE module = GetModuleHandleW(name);
            return module && GetModuleFileNameW(module, path, MAX_PATH) && systemLength &&
                   _wcsnicmp(path, system, systemLength) == 0 && path[systemLength] == L'\\';
        };
        check(fromSystem(L"version.dll") && fromSystem(L"dxgi.dll"),
              "DLL search: version.dll and dxgi.dll are loaded from System32, not from the tool's folder");
    }

    // --- Sanitizer ---
    {
        const Sanitizer s("C:\\Users\\Sam Doe", "Sam Doe", "DESKTOP-ABC123");
        check(s.Apply("loaded from C:\\Users\\Sam Doe\\Documents\\ndi") == "loaded from %USERPROFILE%\\Documents\\ndi", "Sanitizer: profile path");
        check(s.Apply("c:/users/sam doe/AppData/x") == "%USERPROFILE%/AppData/x", "Sanitizer: forward slashes, any case");
        check(s.Apply("C:#Users#Sam Doe#AppData#Local#Programs#Link#Link.exe") == "%USERPROFILE%#AppData#Local#Programs#Link#Link.exe",
              "Sanitizer: consent-store key form");
        check(s.Apply("D:\\Users\\Someone\\x.exe") == "D:\\Users\\<user>\\x.exe", "Sanitizer: another profile on another drive");
        check(s.Apply("C:\\Users\\Public\\x") == "C:\\Users\\Public\\x", "Sanitizer: Public profile stays");
        check(s.Apply("signed in as sam doe today") == "signed in as <user> today", "Sanitizer: user name as a word");
        check(s.Apply("PC DESKTOP-ABC123 ok") == "PC <pc> ok", "Sanitizer: computer name");
        const Sanitizer shortName("C:\\Users\\al", "al", "PC");
        check(shortName.Apply("normal alpha text") == "normal alpha text", "Sanitizer: short names are not replaced inside words");
        const Sanitizer word("C:\\Users\\sam", "sam", "X1");
        check(word.Apply("samba sam") == "samba <user>", "Sanitizer: whole words only");
    }

    // --- Link log parsing ---
    {
        const std::string log = "10:00:00.000 Link 0.4.1 (tray) | Windows 10.0 build 26200 | pid 1\r\n"
                                "10:00:01.000 WGC: supported yes | IsBorderRequired API yes | Borderless access Allowed | cursor API yes\r\n"
                                "10:00:01.100 WGC: capturing monitor 2560x1440 (border required: no, cursor: on, min interval: 5.50 ms)\r\n"
                                "10:00:01.200 Session: live\r\n"
                                "10:00:11.000 video 10.0s: frames 900\r\n"
                                "10:00:21.000 route 'Game Audio' 10.0s: packets\r\n";
        check(LastSessionState(log) == SessionState::Live, "Log: Session: live -> streaming");
        check(LastSessionState(log + "10:01:00.000 Session: stopped after 59.0 s; all NDI sources removed\r\n") == SessionState::Stopped,
              "Log: Session: stopped -> stopped");
        check(LastSessionState("x Session: start failed: Windows is not allowing\n") == SessionState::Failed, "Log: start failed");
        check(LastSessionState("nothing here\n") == SessionState::Unknown, "Log: no session lines -> unknown");
        const std::string relevant = RelevantLines(log, 100);
        check(relevant.find("Borderless access Allowed") != std::string::npos && relevant.find("border required: no") != std::string::npos &&
                  relevant.find("Session: live") != std::string::npos && relevant.find("video 10.0s") == std::string::npos &&
                  relevant.find("route 'Game Audio'") == std::string::npos,
              "Log: capture lines kept, periodic stats left out");

        // The ZIP carries only allowlisted lines: lines in the form Link logs them.
        const char *const kept[] = {
            "18:19:11.567 Link 0.4.1 (tray) | Windows 10.0 build 22631 | pid 2264",
            "18:19:11.567 Monitor 0: \\\\.\\DISPLAY1 1920x1080 at (0,0) primary",
            "18:19:11.573 Window: hidden from stream on (affinity 0x11)",
            "18:19:13.586 Tray: start requested (tray icon click)",
            "18:19:13.587 Session: audio route 'Audio Source': Game-Win64-Shipping.exe",
            "18:19:13.744 D3D11: device on 'Example GPU' (feature level b100)",
            "23:04:36.458 Route 'Audio Source': capturing Game-Win64-Shipping.exe (pid 20364, process tree), opened in 0.3 ms",
            "18:19:13.772 Audio: loopback on 'Headphones' at 48000 Hz, 2 ch float (keep-alive on)",
            "18:19:16.122 video total: pool recreates 0, capture restarts 0, device resets 0",
            "18:19:13.656 NDI: runtime NDI SDK WIN64 6.3.2.0 loaded from C:\\Program Files\\NDI\\NDI 6 Runtime\\v6"};
        const char *const dropped[] = {
            "18:19:21.000 video 10.0s: frames 600 (rendered 600)",
            "18:19:21.000 route 'Audio Source' 10.0s: 10.00 s sent",
            "18:19:21.000 input audio 'Link Input' 10.0s: capturing",
            "18:19:15.727 NDI 'Link': receiver connections 0 -> 2",
            "23:01:57.945 Signature: on",
            "23:02:46.192 Preview: shown by the user (remembered)"};
        bool allKept = true, noneLeaked = true;
        for (const char *line : kept)
            allKept &= IsRelevantLogLine(line);
        for (const char *line : dropped)
            noneLeaked &= !IsRelevantLogLine(line);
        check(allKept, "Log excerpt: capture, session, audio-route and environment lines kept");
        check(noneLeaked, "Log excerpt: periodic statistics and UI lines left out");
    }

    // --- Log watcher over a growing file and a new file ---
    {
        const std::wstring dir = directory + L"\\watch";
        CreateDirectoryW(dir.c_str(), nullptr);
        auto write = [&](const wchar_t *name, const std::string &text, bool append) {
            HANDLE file = CreateFileW((dir + L"\\" + name).c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                      append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD written = 0;
            WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr);
            CloseHandle(file);
        };
        write(L"link-20260101-100000.log", "a Session: live\n", false);
        LogWatcher watcher(dir);
        check(watcher.Poll() == SessionState::Live && watcher.CurrentName() == "link-20260101-100000.log", "Watcher: reads the newest log");
        write(L"link-20260101-100000.log", "b video stats\nc Session: stopped after 5 s\n", true);
        check(watcher.Poll() == SessionState::Stopped, "Watcher: follows appended lines");
        write(L"link-20260101-100000.log", "d Session: li", true); // incomplete line
        check(watcher.Poll() == SessionState::Stopped, "Watcher: waits for a complete line");
        write(L"link-20260101-100000.log", "ve\n", true);
        check(watcher.Poll() == SessionState::Live, "Watcher: completes a split line");
        Sleep(20);
        write(L"link-20260101-110000.log", "e Link 0.4.1 (tray)\n", false);
        check(watcher.Poll() == SessionState::Unknown && watcher.CurrentName() == "link-20260101-110000.log",
              "Watcher: a new Link launch starts a fresh state");
        write(L"other.log", "Session: live\n", false);
        check(ListLogs(dir).size() == 2, "Watcher: only link-*.log files");
    }

    // --- Consent store, from an isolated registry tree ---
    {
        wchar_t suffix[32];
        swprintf_s(suffix, L"%08lX", GetTickCount());
        const std::wstring root = std::wstring(L"Software\\Link Diagnostics Tests\\") + suffix;
        HKEY user = nullptr, machine = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\user").c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &user, nullptr);
        RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\machine").c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr);
        const std::wstring store = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\";
        auto text = [](HKEY base, const std::wstring &key, const wchar_t *value) {
            RegSetKeyValueW(base, key.c_str(), L"Value", REG_SZ, value, DWORD((wcslen(value) + 1) * sizeof(wchar_t)));
        };
        auto used = [](HKEY base, const std::wstring &key, uint64_t start, uint64_t stop) {
            RegSetKeyValueW(base, key.c_str(), L"LastUsedTimeStart", REG_QWORD, &start, sizeof(start));
            RegSetKeyValueW(base, key.c_str(), L"LastUsedTimeStop", REG_QWORD, &stop, sizeof(stop));
        };
        const std::wstring border = store + L"graphicsCaptureWithoutBorder", capture = store + L"graphicsCaptureProgrammatic";
        text(user, border, L"Allow");
        text(user, border + L"\\NonPackaged", L"Deny");
        text(machine, border, L"Allow");
        const DWORD deny = 2;
        RegSetKeyValueW(machine, L"Software\\Policies\\Microsoft\\Windows\\AppPrivacy", L"LetAppsAccessGraphicsCaptureWithoutBorder", REG_DWORD, &deny, sizeof(deny));
        used(user, border + L"\\NonPackaged\\C:#Users#Sam#AppData#Local#Programs#Link#Link.exe", 500, 100);
        used(user, border + L"\\NonPackaged\\C:#Program Files#obs-studio#bin#64bit#obs64.exe", 300, 400);
        used(user, capture + L"\\NonPackaged\\C:#Apps#Discord.exe", 600, 0);
        used(user, capture + L"\\Microsoft.ScreenSketch_8wekyb3d8bbwe", 700, 0);

        const ConsentState c = ReadConsent(user, machine);
        check(c.borderUser == "Allow" && c.borderDesktopApps == "Deny" && c.borderMachine == "Allow" && c.policyBorder == 2 &&
                  c.captureUser.empty() && c.policyCapture == 0,
              "Consent: global, desktop-app, machine and policy settings");
        const ConsentApp *link = c.Link("border-free");
        check(link && link->InUse() && link->lastStart == 500 && !c.Link("screen capture"), "Consent: Link's border-free use found by executable name");
        int inUse = 0;
        bool packaged = false, obsStopped = false;
        for (const auto &app : c.apps) {
            inUse += app.InUse();
            packaged |= app.packaged && app.name == "Microsoft.ScreenSketch_8wekyb3d8bbwe" && app.InUse();
            obsStopped |= app.name == "obs64.exe" && !app.InUse();
        }
        check(inUse == 3 && packaged && obsStopped, "Consent: in-use and stopped apps, desktop and packaged");
        const std::string report = ConsentReport(c, Sanitizer("C:\\Users\\Sam", "Sam", "PC1"), 450);
        check(report.find("Sam") == std::string::npos && report.find("IN USE NOW") != std::string::npos && report.find("Discord.exe") != std::string::npos &&
                  report.find("obs64.exe") == std::string::npos,
              "Consent: report is sanitized and lists only current or recent use");
        HKEY none = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\empty").c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &none, nullptr);
        const ConsentState empty = ReadConsent(none, none);
        RegCloseKey(none);
        check(empty.apps.empty() && empty.borderUser.empty() && !empty.Link("border-free"), "Consent: a missing store reads as empty");
        RegCloseKey(user);
        RegCloseKey(machine);
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Link Diagnostics Tests");
    }

    // --- Countdown: redrawn every 250 ms from the deadline, so every second is shown ---
    {
        std::string shown;
        int last = -1;
        const uint64_t start = 1000000, deadline = start + 6000;
        for (uint64_t now = start + 37; now < deadline; now += 250) { // arbitrary phase, like a real loop
            const int left = SecondsLeft(deadline, now);
            if (left != last)
                shown += std::to_string(left) + " ";
            last = left;
        }
        check(shown == "6 5 4 3 2 1 ", "Countdown: 6 5 4 3 2 1, no second skipped");
        check(SecondsLeft(deadline, deadline) == 0 && SecondsLeft(deadline, deadline + 5) == 0 && SecondsLeft(deadline, start) == 6,
              "Countdown: 0 at and after the deadline, full value at the start");
    }

    // --- Processes ---
    check(IsRelevantProcess("obs64.exe") && IsRelevantProcess("medal.exe") && IsRelevantProcess("rustdesk.exe") &&
              IsRelevantProcess("link.exe") && IsRelevantProcess("somescreenrecorder.exe") && !IsRelevantProcess("notepad.exe") &&
              !IsRelevantProcess("explorer.exe"),
          "Processes: capture-related names only");
    check(IsLinkExecutable("LINK.EXE") && !IsLinkExecutable("link-proto.exe"), "Processes: Link executable name");

    // --- DEFLATE and ZIP (verified externally by test-diagnostics.ps1) ---
    {
        std::vector<std::pair<std::string, std::string>> entries;
        std::string text;
        for (int i = 0; i < 20000; ++i)
            text += "12:00:00.000 video 10.0s: frames 900 (rendered 899, repeated 1) | wgc arrivals " + std::to_string(i % 97) + "\r\n";
        std::string random(150000, '\0');
        std::mt19937 rng(42);
        for (auto &ch : random)
            ch = char(rng());
        std::string runs(300000, 'a');
        runs[150000] = 'b';
        entries = {{"report.txt", text}, {"logs/random.bin", random}, {"empty.txt", ""}, {"one.txt", "x"}, {"runs.txt", runs},
                   {"unicode-\xC3\xA9.txt", "caf\xC3\xA9 \xE2\x80\x94 NDI\xC2\xAE"}};
        ZipWriter zip;
        for (size_t i = 0; i < entries.size(); ++i) {
            zip.Add(entries[i].first, entries[i].second);
            const std::wstring expected = directory + L"\\expected-" + std::to_wstring(i) + L".bin";
            HANDLE file = CreateFileW(expected.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD written = 0;
            WriteFile(file, entries[i].second.data(), DWORD(entries[i].second.size()), &written, nullptr);
            CloseHandle(file);
            Appendf(results, "ENTRY %zu %s\n", i, entries[i].first.c_str());
        }
        const std::vector<uint8_t> compressed = Deflate(reinterpret_cast<const uint8_t *>(text.data()), text.size());
        check(compressed.size() * 8 < text.size(), "Deflate: repetitive log text compresses more than 8x");
        check(ZipWriter::StoredIsSmaller(random.size(), Deflate(reinterpret_cast<const uint8_t *>(random.data()), random.size()).size()),
              "ZIP: incompressible data is stored, not inflated by DEFLATE");
        check(Crc32("123456789", 9) == 0xCBF43926u, "CRC-32 check value");
        DeleteFileW((directory + L"\\selftest.zip").c_str());
        check(zip.Save(directory + L"\\selftest.zip"), "ZIP: saved");
        check(!zip.Save(directory + L"\\selftest.zip"), "ZIP: never overwrites an existing file");
    }

    Appendf(results, "%d of %d checks passed\n", total - failed, total);
    HANDLE file = CreateFileW((directory + L"\\selftest.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    WriteFile(file, results.data(), DWORD(results.size()), &written, nullptr);
    CloseHandle(file);
    return failed ? 1 : 0;
}

} // namespace linkdiag
