// Link. CLI-only UI/runtime tests; no network, NDI runtime or capture.
#include "cli_window_access.h"
#include "status_window.h"
#include "settings.h"
#include "session.h"
#include "display_identity.h"
#include "tray_lifecycle.h"
#include "ui_common.h"
#include "about_links.h"
#include "version.h"
#include "video_pipeline.h"
#include "common.h"
#include "desktop_audio.h"
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <atomic>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <thread>
namespace {
std::string ReadFileBytes(const std::wstring &path){std::ifstream in(path,std::ios::binary);return std::string(std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>());}
std::wstring RepoRoot(){ // build\link-proto.exe -> repository root
    wchar_t module[MAX_PATH]={};GetModuleFileNameW(nullptr,module,MAX_PATH);std::wstring path=module;
    for(int up=0;up<2;++up) path=path.substr(0,path.find_last_of(L'\\'));
    return path;
}
bool Has(const std::string &text,const char *needle){return text.find(needle)!=std::string::npos;}
std::wstring UniqueSuffix(){wchar_t text[48];swprintf_s(text,L"%08lX%016llX",GetCurrentProcessId(),static_cast<unsigned long long>(GetTickCount64()));return text;}
// A hidden tray-like window: WM_ENDSESSION goes through the tray's own handler, WM_DESTROY ends the loop
// (as in tray_main.cpp). Returns whether the message loop ended, i.e. whether main() would release the
// single-instance mutex and the process would exit.
struct EndSessionProbe{std::string reason;bool destroyed=false;};
EndSessionProbe *g_probe=nullptr;
LRESULT CALLBACK ProbeProc(HWND w,UINT m,WPARAM wp,LPARAM lp){
    if(m==WM_ENDSESSION){link::HandleEndSession(w,wp,lp,[](const char *why){if(g_probe)g_probe->reason=why;});return 0;}
    if(m==WM_DESTROY){if(g_probe)g_probe->destroyed=true;PostQuitMessage(0);return 0;}
    return DefWindowProcW(w,m,wp,lp);
}
bool RunEndSession(WPARAM ending,LPARAM flags,EndSessionProbe &probe){
    g_probe=&probe;
    WNDCLASSW wc{};wc.lpfnWndProc=ProbeProc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"LinkEndSessionProbe";RegisterClassW(&wc);
    HWND w=CreateWindowExW(0,wc.lpszClassName,L"",0,0,0,0,0,HWND_MESSAGE,nullptr,wc.hInstance,nullptr);
    SendMessageW(w,WM_ENDSESSION,ending,flags);
    PostMessageW(w,WM_NULL,0,0);bool loopEnded=false;MSG msg;
    for(ULONGLONG until=GetTickCount64()+2000;GetTickCount64()<until;){
        if(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){if(msg.message==WM_QUIT){loopEnded=true;break;}DispatchMessageW(&msg);}else Sleep(5);
    }
    g_probe=nullptr; // the cleanup below is not part of what is being tested
    if(IsWindow(w))DestroyWindow(w);
    for(;PeekMessageW(&msg,nullptr,0,0,PM_REMOVE);){} // drop this probe's own WM_QUIT
    UnregisterClassW(wc.lpszClassName,wc.hInstance);return loopEnded;
}
}
int RunUiSelfTest(){
    using namespace link;
    SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX|SEM_NOOPENFILEERRORBOX);setvbuf(stdout,nullptr,_IONBF,0);
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    int failed=0,tests=0;auto check=[&](bool ok,const char *name){++tests;if(!ok)++failed;printf("%s %s\n",ok?"PASS":"FAIL",name);};
    wchar_t temp[MAX_PATH]={};GetTempPathW(MAX_PATH,temp);const std::wstring folder=std::wstring(temp)+L"link-ui-tests-"+UniqueSuffix();CreateDirectoryW(folder.c_str(),nullptr);
    const std::wstring ini=folder+L"\\settings.ini";
    WritePrivateProfileStringW(L"Stream",L"Name",L"Link",ini.c_str());
    // Redirect HKCU inside this process only: no startup setting is read/repaired in the user's hive.
    const std::wstring registry=L"Software\\Link UI Tests\\"+UniqueSuffix();
    HKEY isolated=nullptr;RegCreateKeyExW(HKEY_CURRENT_USER,registry.c_str(),0,nullptr,0,KEY_ALL_ACCESS,nullptr,&isolated,nullptr);
    if(!isolated || RegOverridePredefKey(HKEY_CURRENT_USER,isolated)!=ERROR_SUCCESS)return 1;
    // Launch with Windows, using only the isolated process hive: the Run value is named "Link".
    const wchar_t *run=L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    const wchar_t *approvedKey=L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
    {
        check(SetLaunchWithWindows(true)&&IsLaunchWithWindowsEnabled(),"Startup: launch with Windows turns on");
        wchar_t command[1024]={};DWORD commandSize=sizeof(command);
        check(RegGetValueW(HKEY_CURRENT_USER,run,L"Link",RRF_RT_REG_SZ,nullptr,command,&commandSize)==ERROR_SUCCESS&&wcsstr(command,L"--autostart"),"Startup: the Run value is named 'Link' and starts with --autostart");
        const BYTE disabled[12]={3};RegSetKeyValueW(HKEY_CURRENT_USER,approvedKey,L"Link",REG_BINARY,disabled,sizeof(disabled));
        bool disabledInWindows=false;
        check(IsLaunchWithWindowsEnabled(&disabledInWindows)&&disabledInWindows,"Startup: an entry turned off in Windows is reported, not overridden");
        RegDeleteKeyValueW(HKEY_CURRENT_USER,approvedKey,L"Link");
        check(SetLaunchWithWindows(false)&&!IsLaunchWithWindowsEnabled(),"Startup: launch with Windows turns off");
    }
    int ndiInfoOpened=0,runtimeOpened=0;
    {
        StatusWindow window;PreviewHost preview;StatusWindow::Actions actions;
        actions.ndiInfo=[&]{++ndiInfoOpened;};actions.ndiRuntime=[&]{++runtimeOpened;};
        check(window.Create(GetModuleHandleW(nullptr),&preview,actions,ini),"compiled UI creates with isolated settings");window.Show();
        window.Update({},false,{});window.ShowSettings();
        check(WindowTestAccess::SettingsPage(window),"Settings: the Settings page opens");
        {const HWND handle=WindowTestAccess::Handle(window);const LONG_PTR style=GetWindowLongPtrW(handle,GWL_STYLE);
         RECT before{};GetWindowRect(handle,&before);
         SendMessageW(handle,WM_SYSCOMMAND,SC_MAXIMIZE,0);const bool bySysCommand=IsZoomed(handle)!=FALSE;
         ShowWindow(handle,SW_MAXIMIZE);const bool byShow=IsZoomed(handle)!=FALSE;
         SetWindowPos(handle,nullptr,0,0,(before.right-before.left)+200,(before.bottom-before.top)+150,SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE);
         RECT after{};GetWindowRect(handle,&after);RECT client{};GetClientRect(handle,&client);const UINT dpi=GetDpiForWindow(handle);
         const bool sameSize=after.right-after.left==before.right-before.left&&after.bottom-before.top>=0&&after.bottom-after.top==before.bottom-before.top;
         const bool fixedClient=client.right==MulDiv(672,int(dpi),96)&&client.bottom==MulDiv(540,int(dpi),96);
         check(!(style&WS_MAXIMIZEBOX)&&!(style&WS_THICKFRAME)&&!bySysCommand&&!byShow&&sameSize&&fixedClient,
               "Window: one fixed size, 672x540 DIP client (no sizing border, no maximize box; SC_MAXIMIZE, SW_MAXIMIZE and a resize are undone)");}
        WindowTestAccess::Snapshot(window,folder+L"\\settings.bmp");
        check(WindowTestAccess::HideToggleListed(window)&&!WindowTestAccess::HideToggleOn(window)&&!window.HiddenFromStream()&&WindowTestAccess::Affinity(window)==WDA_NONE,
              "Hide from stream: off by default; the window can be captured");
        WindowTestAccess::ClickHideToggle(window);
        {
            link::SessionConfig saved;link::StartupSettings startup;link::LoadSettings(ini,saved,startup);
            check(WindowTestAccess::HideToggleOn(window)&&window.HiddenFromStream()&&WindowTestAccess::Affinity(window)==WDA_EXCLUDEFROMCAPTURE&&startup.hideWindowFromStream,
                  "Hide from stream: on excludes the window from capture at once and is saved to settings.ini");
        }
        WindowTestAccess::ClickHideToggle(window);
        {
            link::SessionConfig saved;link::StartupSettings startup;link::LoadSettings(ini,saved,startup);
            check(!window.HiddenFromStream()&&WindowTestAccess::Affinity(window)==WDA_NONE&&!startup.hideWindowFromStream&&!preview.signature.load(),
                  "Hide from stream: off again makes the window capturable; no signature while it is visible");
        }
        check(WindowTestAccess::SettingsNdiNotice(window),"NDI: Settings shows NDI\xC2\xAE, the trademark statement and a https://ndi.video/ link");
        check(WindowTestAccess::SettingsNetworkNotice(window),"NDI: Settings tells the user the stream can be found and viewed on the local network");
        {
            const std::wstring notice=kNdiNetworkNotice;
            bool noClaims=true;for(const wchar_t *claim:{L"encrypt",L"secure",L"private",L"protected",L"safe"})noClaims&=notice.find(claim)==std::wstring::npos;
            check(notice.find(L"local network")!=std::wstring::npos&&notice.find(L"NDI-compatible software")!=std::wstring::npos&&noClaims,"NDI: the network notice explains discovery and makes no security or encryption claim");
        }
        WindowTestAccess::ScrollSettingsToEnd(window);WindowTestAccess::Snapshot(window,folder+L"\\settings-end.bmp");
        WindowTestAccess::ClickSettingsNdiLink(window);
        check(ndiInfoOpened==1&&runtimeOpened==0,"NDI: Settings link opens ndi.video (not the runtime download)");
        window.ShowSettings();
        check(WindowTestAccess::InputOffState(window),"Input audio: off by default; only the toggle is shown");
        WindowTestAccess::ToggleInput(window);
        check(WindowTestAccess::InputOnState(window,"Link Input"),"Input audio: turning on shows device (default input device) and source name");
        check(WindowTestAccess::InputPickerHasDefaultRow(window),"Input audio: device picker offers the default input device first");
        {
            link::SessionConfig saved;link::StartupSettings startup;link::LoadSettings(ini,saved,startup);
            check(saved.input.enabled&&saved.input.name=="Link Input"&&saved.input.deviceId.empty(),"Input audio: toggle is saved to settings.ini");
        }
        WindowTestAccess::ToggleInput(window);
        check(WindowTestAccess::InputOffState(window),"Input audio: turning off hides the device and name controls");
        window.Update({},false,{});WindowTestAccess::ShowStreamPage(window);
        check(!WindowTestAccess::StreamNdiNotice(window),"NDI: Stream page shows no NDI notice while NDI is not named");
        SessionStatus missing;missing.state=SessionState::Failed;missing.error=SessionError::NdiRuntime;missing.message="NDI® 6 Runtime is required. Install the official NDI Runtime, then choose Check again.";
        window.Update(missing,false,{});
        check(WindowTestAccess::RuntimeInstall(window),"I: missing runtime offers official install action");WindowTestAccess::Snapshot(window,folder+L"\\ndi-missing.bmp");
        check(WindowTestAccess::StreamNdiNotice(window),"NDI: missing runtime shows the trademark statement and a https://ndi.video/ link");
        WindowTestAccess::ClickStreamNdiLink(window);
        check(ndiInfoOpened==2&&runtimeOpened==0,"NDI: Stream link opens ndi.video (not the runtime download)");
        SessionStatus noSource;noSource.state=SessionState::Failed;noSource.error=SessionError::NdiSource;noSource.message="The NDI® source 'Link' could not be created.";
        window.Update(noSource,false,{});
        check(WindowTestAccess::StreamNdiNotice(window),"NDI: NDI source failure shows the trademark statement and link");
        window.Destroy();
    }
    {
        // NDI names stay unique: an input source never takes the main source's name.
        const std::wstring file=folder+L"\\input-names.ini";
        WritePrivateProfileStringW(L"Stream",L"Name",L"Link Input",file.c_str());
        StatusWindow window;PreviewHost preview;
        window.Create(GetModuleHandleW(nullptr),&preview,{},file);window.Show();
        window.Update({},false,{});window.ShowSettings();
        WindowTestAccess::ToggleInput(window);
        check(WindowTestAccess::InputOnState(window,"Link Input 2"),"Input audio: source name is made unique against the main source");
        window.Destroy();
    }
    {
        // A selected display that is not connected: degraded Live (never plain Live) and Settings shows it as not connected.
        const std::wstring file=folder+L"\\display.ini";
        WritePrivateProfileStringW(L"Stream",L"Display",L"\\\\?\\DISPLAY#TST0000#not-connected",file.c_str());
        StatusWindow window;PreviewHost preview;
        window.Create(GetModuleHandleW(nullptr),&preview,{},file);window.Show();
        const SessionProblem problem=DescribeSessionProblem(VideoProblem::DisplayUnavailable);
        SessionStatus live;live.state=SessionState::Live;live.mainConnections=1;live.problem=problem.title;live.problemDetail=problem.detail;
        window.Update(live,false,{});
        check(WindowTestAccess::StateText(window)==L"Live \x2014 Display unavailable"&&WindowTestAccess::WarningText(window)==Widen(problem.detail),"Display: an unavailable display shows a degraded Live state, not plain Live");
        WindowTestAccess::Snapshot(window,folder+L"\\display-unavailable.bmp");
        live.problem.clear();live.problemDetail.clear();window.Update(live,false,{});
        check(WindowTestAccess::StateText(window)==L"Live"&&WindowTestAccess::WarningText(window).empty(),"Display: plain Live returns once the same display is back");
        SessionHealth silent;silent.routesFailing={"Game"};const SessionProblem audio=DescribeSessionProblem(silent);
        live.problem=audio.title;live.problemDetail=audio.detail;window.Update(live,false,{});
        check(WindowTestAccess::StateText(window)==L"Live \x2014 Audio problem"&&WindowTestAccess::WarningText(window)==Widen(audio.detail),"Health: an audio problem shows a degraded Live state, not plain Live");
        live.problem.clear();live.problemDetail.clear();window.Update(live,false,{});
        check(WindowTestAccess::WarningText(window).empty(),"Health: the warning line clears once the problem is gone");
        window.Update({},false,{});
        check(WindowTestAccess::StateText(window)==L"Stopped","Status: a stopped session shows Stopped");
        window.ShowSettings();
        check(WindowTestAccess::DisplayPickerVisible(window)&&WindowTestAccess::DisplayChoice(window)==L"Selected display (not connected)","Display: Settings shows the selected display as not connected, never another display");
        window.Destroy();
    }
    {
        // White window after an autostart (2026-12-09): the window is created hidden, the status refresh runs, then it is
        // opened from the tray. A first paint that fails must be repainted, and a paint that never succeeds must still
        // show the dark background, never white. Faults are forced in ui::Canvas (test-only counters).
        const auto openAfterAutostart=[&](const wchar_t *name,int failCreate,int failPresent,bool displayChange,DWORD wait){
            StatusWindow window;PreviewHost preview;
            window.Create(GetModuleHandleW(nullptr),&preview,{},folder+L"\\paint-"+name+L".ini"); // hidden, like --autostart
            window.Update({},false,{});window.Update({},false,{});
            if(displayChange){window.Show();WindowTestAccess::DarkShareAfter(window,200,folder+L"\\paint-before.bmp");
                WindowTestAccess::Hide(window);window.Update({},false,{});
                SendMessageW(WindowTestAccess::Handle(window),WM_DISPLAYCHANGE,32,MAKELPARAM(2560,1440));}
            ui::Canvas::testFailCreate=failCreate;ui::Canvas::testFailPresent=failPresent;
            window.Show();
            const double dark=WindowTestAccess::DarkShareAfter(window,wait,folder+L"\\paint-"+name+L".bmp");
            ui::Canvas::testFailCreate=ui::Canvas::testFailPresent=0;
            window.Destroy();
            printf("  %ls: %.0f%% dark\n",name,dark*100);
            return dark;
        };
        check(openAfterAutostart(L"normal",0,0,false,400)>0.8,"Paint: opened after a hidden start, the window is drawn dark");
        check(openAfterAutostart(L"lost-target",0,1,false,1500)>0.8,"Paint: a first paint whose target is lost (D2DERR_RECREATE_TARGET) is repainted, not left white");
        check(openAfterAutostart(L"create-fails",1,0,false,1500)>0.8,"Paint: a first paint whose render target cannot be created is retried, not left white");
        check(openAfterAutostart(L"display-change",0,1,true,1500)>0.8,"Paint: a display change between hide and the first paint, then a lost target, still ends drawn");
        check(openAfterAutostart(L"never-paints",1000,0,false,2500)>0.8,"Paint: a window whose paint never succeeds shows the dark background, never white");
    }
    RegOverridePredefKey(HKEY_CURRENT_USER,nullptr);RegCloseKey(isolated);RegDeleteTreeW(HKEY_CURRENT_USER,registry.c_str());
    {
        // The captured display is an identity chosen at Start: never a position, never a fallback to another display.
        const HMONITOR main=HMONITOR(0x10),game=HMONITOR(0x20),gameAgain=HMONITOR(0x30);
        const std::vector<DisplayInfo> both{{main,L"id-main",true,1920,1080},{game,L"id-game",false,2560,1440}};
        const std::vector<DisplayInfo> mainOnly{{main,L"id-main",true,1920,1080}};
        const std::vector<DisplayInfo> gameBack{{main,L"id-main",true,1920,1080},{gameAgain,L"id-game",false,2560,1440}};
        const std::vector<DisplayInfo> promoted{{game,L"id-game",true,2560,1440}}; // the main display left; Windows promoted the other
        const std::wstring session=ResolveSessionDisplay(both,L"id-game",-1);
        check(session==L"id-game"&&FindDisplay(both,session)==game,"Display: the selected display is captured");
        check(FindDisplay(mainOnly,session)==nullptr,"Display: the selected display disappearing never falls back to the main display");
        check(FindDisplay(gameBack,session)==gameAgain,"Display: the same display is recovered when it returns (new handle)");
        const std::wstring followMain=ResolveSessionDisplay(both,L"",-1);
        check(followMain==L"id-main"&&FindDisplay(promoted,followMain)==nullptr,"Display: the main display is pinned at Start; a newly promoted display is never captured");
        check(ResolveSessionDisplay(both,L"",1)==L"id-game","Display: a legacy index names the display at that position");
        const std::wstring stale=ResolveSessionDisplay(mainOnly,L"",1);
        check(!stale.empty()&&FindDisplay(mainOnly,stale)==nullptr,"Display: a stale legacy index never falls back to the main display");
        check(ResolveSessionDisplay({},L"",-1).empty()&&FindDisplay(both,L"")==nullptr,"Display: no display attached means nothing is captured");
        // A legacy index that names no display at Start (TV off at logon) stays unresolved and is resolved again
        // later to the display at that same position, never to another one in the meantime.
        check(IsUnresolvedLegacyDisplay(stale)&&!IsUnresolvedLegacyDisplay(L"id-game")&&ResolveSessionDisplay(both,L"",1)==L"id-game",
              "Display: an unresolved legacy index is retried and captures its display once it appears");
        // Cloned displays and identities saved while display configuration was unavailable still find the display.
        DisplayInfo cloned{game,L"path-b1",false,2560,1440,{L"path-b1",L"path-b2",L"gdi:\\\\.\\DISPLAY2"}};
        const std::vector<DisplayInfo> withClone{{main,L"id-main",true,1920,1080,{L"id-main",L"gdi:\\\\.\\DISPLAY1"}},cloned};
        check(FindDisplay(withClone,L"path-b2")==game&&FindDisplay(withClone,L"path-b1")==game,"Display: any target of a cloned display finds it (path order does not matter)");
        check(FindDisplay(withClone,L"gdi:\\\\.\\DISPLAY2")==game&&FindDisplay(withClone,L"gdi:\\\\.\\DISPLAY9")==nullptr,"Display: an identity saved in GDI form still finds its display, and only that one");
        // 0.4.1 settings: the index becomes an identity once, while it names an attached display.
        SessionConfig fromOld;fromOld.video.monitorIndex=1;
        check(MigrateLegacyDisplay(fromOld,both)&&fromOld.video.displayId==L"id-game"&&fromOld.video.monitorIndex==-1,"Display: a 0.4.1 index is migrated to its display's identity");
        SessionConfig offAtStart;offAtStart.video.monitorIndex=1;
        check(!MigrateLegacyDisplay(offAtStart,mainOnly)&&offAtStart.video.displayId.empty()&&offAtStart.video.monitorIndex==1,"Display: an index naming no attached display is kept, not migrated to another display");
        SessionConfig chosen;chosen.video.displayId=L"id-main";chosen.video.monitorIndex=1;
        check(!MigrateLegacyDisplay(chosen,both)&&chosen.video.displayId==L"id-main","Display: a stored identity is never overridden by a leftover index");
        const SessionProblem problem=DescribeSessionProblem(VideoProblem::DisplayUnavailable);
        check(problem.title=="Display unavailable"&&Has(problem.detail,"black")&&DescribeSessionProblem(VideoProblem::None).title.empty(),"Display: an unavailable display is a named problem; black is sent");
        const std::vector<DisplayInfo> attached=EnumerateDisplays();bool unique=!attached.empty();
        for(size_t i=0;i<attached.size();++i)for(size_t j=i+1;j<attached.size();++j)unique&=attached[i].id!=attached[j].id;
        for(const auto &d:attached)unique&=!d.id.empty()&&FindDisplay(attached,d.id)==d.monitor;
        check(unique,"Display: every attached display has a unique identity that finds it again");
    }
    {
        // A re-publish queued by a resize or activation (WM_WINDOWPOSCHANGED/WM_ACTIVATE post WM_PUBLISH_PREVIEW)
        // must not turn the preview back on while DetachPreview waits for the video thread to let go of it.
        StatusWindow window;PreviewHost preview;
        window.Create(GetModuleHandleW(nullptr),&preview,{},folder+L"\\detach.ini");window.Show();
        SessionStatus live;live.state=SessionState::Live;live.mainConnections=1;
        window.Update(live,false,{});
        MSG message;while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){TranslateMessage(&message);DispatchMessageW(&message);}
        const bool shown=preview.visible.load();
        // Fake video thread: like VideoPipeline::UpdatePreview it holds the preview while visible and lets go on its next tick.
        std::atomic<bool> stop{false};
        std::thread video([&]{while(!stop){preview.attached=preview.visible.load();Sleep(30);}});
        for(int i=0;i<100&&!preview.attached.load();++i) Sleep(10);
        const bool held=preview.attached.load();
        const HWND handle=WindowTestAccess::Handle(window);
        RECT frame{};GetWindowRect(handle,&frame);
        SetWindowPos(handle,nullptr,0,0,frame.right-frame.left+40,frame.bottom-frame.top+20,SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE);
        PostMessageW(handle,WM_ACTIVATE,WA_ACTIVE,0);
        const ULONGLONG begin=GetTickCount64();window.DetachPreview(1000);const ULONGLONG took=GetTickCount64()-begin;
        const bool released=!preview.attached.load(),off=!preview.visible.load()&&!preview.signature.load();
        stop=true;video.join();
        check(shown&&held&&released&&off&&took<500,"Exit: a resize or activation queued before Exit does not turn the preview back on while DetachPreview waits");
        window.Destroy();
    }
    {
        // A Restart Manager close (ENDSESSION_CLOSEAPP) or logoff ends the process; a cancelled end does not.
        EndSessionProbe rm;
        check(RunEndSession(TRUE,ENDSESSION_CLOSEAPP,rm)&&rm.destroyed&&Has(rm.reason,"Restart Manager"),"Session end: a Restart Manager close stops, destroys the window and ends the loop (no hidden process)");
        EndSessionProbe logoff;
        check(RunEndSession(TRUE,ENDSESSION_LOGOFF,logoff)&&logoff.destroyed&&Has(logoff.reason,"session ending"),"Session end: logoff/shutdown also ends the loop cleanly");
        EndSessionProbe cancelled;
        check(!RunEndSession(FALSE,0,cancelled)&&!cancelled.destroyed&&cancelled.reason.empty(),"Session end: a cancelled end of session keeps Link running");
    }
    {
        // Live is plain "Live" only when every configured component is really sending.
        check(DescribeSessionProblem(SessionHealth{}).title.empty(),"Health: a fully working session has no problem");
        const SessionProblem capture=DescribeSessionProblem(VideoProblem::CaptureUnavailable),lost=DescribeSessionProblem(VideoProblem::DeviceLost);
        check(capture.title=="No picture"&&Has(capture.detail,"black")&&lost.title=="No picture"&&Has(lost.detail,"no video"),"Health: failed capture start and a lost graphics device are \"No picture\", not Live");
        SessionHealth audio;audio.desktopAudioDown=true;
        check(DescribeSessionProblem(audio).title=="Audio problem"&&Has(DescribeSessionProblem(audio).detail,"Desktop audio"),"Health: desktop audio without loopback is an audio problem");
        SessionHealth routes;routes.routesFailing={"Game"};routes.routesNotStarted={"Music"};
        const SessionProblem r=DescribeSessionProblem(routes);
        check(r.title=="Audio problem"&&Has(r.detail,"'Game' cannot capture")&&Has(r.detail,"'Music' could not start"),"Health: a route that cannot capture its app, or did not start, is named");
        SessionHealth input;input.inputAudioDown=true;
        SessionHealth inputFailed;inputFailed.inputAudioFailed=true;inputFailed.inputAudioDown=true;
        check(Has(DescribeSessionProblem(input).detail,"sends silence")&&Has(DescribeSessionProblem(inputFailed).detail,"could not start")&&!Has(DescribeSessionProblem(inputFailed).detail,"sends silence"),"Health: input device missing or input source failed is reported");
        SessionHealth both;both.video=VideoProblem::DeviceLost;both.desktopAudioDown=true;
        const SessionProblem b=DescribeSessionProblem(both);
        check(b.title=="No picture"&&Has(b.detail,"graphics device")&&Has(b.detail,"Desktop audio"),"Health: several problems: the picture first, every problem in the detail");
        check(kProblemDebounceSeconds>0&&kProblemDebounceSeconds<=5,"Health: problems are debounced briefly (no flash on a device switch), never hidden for long");
    }
    {
        // Display identity round-trips through settings.ini and changes the restart fingerprint.
        const std::wstring file=folder+L"\\display-settings.ini";
        SessionConfig config;StartupSettings startup;LoadSettings(file,config,startup);
        check(config.video.displayId.empty()&&config.video.monitorIndex==-1,"Display: default is the main display (no identity stored)");
        const std::string before=SessionFingerprint(config);
        config.video.displayId=L"\\\\?\\DISPLAY#TST0001#id";SaveVideoSettings(file,config);
        SessionConfig reloaded;LoadSettings(file,reloaded,startup);
        check(reloaded.video.displayId==config.video.displayId&&SessionFingerprint(reloaded)!=before,"Display: the selected display identity is saved and offers a restart");
    }
    {
        StreamingSession session;SessionConfig config;config.ndiRuntimeDir=folder+L"\\missing-runtime";
        for(int i=0;i<5;++i){check(!session.Start(config)&&session.Status().error==SessionError::NdiRuntime,"I/repeated Start: missing runtime fails before capture permissions");session.Stop();session.Stop();}
        check(session.Status().message.rfind("NDI® 6 Runtime is required.",0)==0,"NDI: runtime-missing message starts with NDI\xC2\xAE 6 Runtime");
    }
    {
        // Only an NDI-signed runtime DLL is loaded; a tampered or unsigned copy next to the exe is refused with instructions.
        check(IsTrustedNdiSigner(L"Vizrt AG")&&IsTrustedNdiSigner(L"Vizrt NDI AB")&&IsTrustedNdiSigner(L"NewTek, Inc.")&&!IsTrustedNdiSigner(L"Contoso Ltd")&&!IsTrustedNdiSigner(L"")&&
              !IsTrustedNdiSigner(L"Not Vizrt AG")&&!IsTrustedNdiSigner(L"NewTek Fan Club"),
              "NDI: the signer allowlist accepts Vizrt and NewTek only, by their whole name");
        const std::wstring fake=folder+L"\\fake-runtime";CreateDirectoryW(fake.c_str(),nullptr);
        {std::ofstream dll(fake+L"\\Processing.NDI.Lib.x64.dll",std::ios::binary);dll<<"MZ this is not the NDI runtime";}
        std::wstring signer;std::string why;
        check(!VerifyNdiRuntime(fake+L"\\Processing.NDI.Lib.x64.dll",signer,why)&&why=="not signed","NDI: an unsigned DLL does not verify (reason: not signed)");
        StreamingSession session;SessionConfig config;config.ndiRuntimeDir=fake;
        check(!session.Start(config)&&session.Status().error==SessionError::NdiRuntime&&Has(session.Status().message,"not signed")&&Has(session.Status().message,"https://ndi.video/"),
              "NDI: a session refuses the unsigned runtime with the reason and where to get the official one");
        const std::wstring installed=FindNdiRuntimeDir();
        if(installed.empty())printf("SKIP NDI: no installed runtime on this PC; the positive signature check was not run\n");
        else check(VerifyNdiRuntime(installed+L"\\Processing.NDI.Lib.x64.dll",signer,why)&&IsTrustedNdiSigner(signer),"NDI: the installed runtime verifies with an NDI publisher signature");
        DeleteFileW((fake+L"\\Processing.NDI.Lib.x64.dll").c_str());RemoveDirectoryW(fake.c_str());
    }
    {
        // New settings.ini (the defaults template; not EnsureSettingsFile, which writes into this user's
        // profile): NDI on first use is NDI®, with the statement and the ndi.video link.
        const std::wstring text=DefaultSettingsText();
        const size_t first=text.find(L"NDI");
        check(first!=std::wstring::npos&&first+3<text.size()&&text[first+3]==L'®',"NDI: settings.ini first mention is NDI\xC2\xAE");
        check(text.find(kNdiTrademarkNotice)!=std::wstring::npos&&text.find(kNdiInfoUrl)!=std::wstring::npos,"NDI: settings.ini carries the trademark statement and https://ndi.video/");
        check(text.find(L"[InputAudio]")!=std::wstring::npos&&text.find(L"\r\nEnabled=0\r\n")!=std::wstring::npos,"Input audio: new settings.ini has [InputAudio] Enabled=0");
        check(text.find(L"[Window]\r\n")!=std::wstring::npos&&text.find(L"\r\nHideFromStream=0\r\n")!=std::wstring::npos,"Hide from stream: new settings.ini has [Window] HideFromStream=0");
    }
    {
        // Input audio settings: absent section = off (existing settings files); round-trip; restart fingerprint.
        const std::wstring file=folder+L"\\input-settings.ini";
        WritePrivateProfileStringW(L"Stream",L"Name",L"Main",file.c_str());
        SessionConfig config;StartupSettings startup;LoadSettings(file,config,startup);
        check(!config.input.enabled&&config.input.name=="Link Input"&&config.input.deviceId.empty(),"Input audio: missing [InputAudio] section means off");
        const std::string before=SessionFingerprint(config);
        check(before.find("input")==std::string::npos,"Input audio: off does not change the restart fingerprint of existing setups");
        InputAudioConfig input;input.enabled=true;input.name="Line In";input.deviceId=L"{0.0.1.00000000}.{test-device}";
        check(SaveInputAudio(file,input),"Input audio: settings can be saved");
        LoadSettings(file,config,startup);
        check(config.input.enabled&&config.input.name=="Line In"&&config.input.deviceId==input.deviceId,"Input audio: name and device ID round-trip");
        const std::string on=SessionFingerprint(config);
        config.input.deviceId=L"other";
        check(on!=before&&SessionFingerprint(config)!=on,"Input audio: turning on or changing the device offers a restart");
        check(InputDeviceName(L"{0.0.1.00000000}.{not-a-real-device}").empty(),"Input audio: a missing device has no name (shown as not connected)");
    }
    {
        // Installer and shipped notices (NDI SDK License Agreement 3(d), 3(f), 3(g)); no NDI binary is packaged.
        const std::wstring root=RepoRoot();
        const std::string iss=ReadFileBytes(root+L"\\installer\\Link.iss"),checks=ReadFileBytes(root+L"\\installer\\install-checks.iss"),
                          notices=ReadFileBytes(root+L"\\THIRD-PARTY-NOTICES.txt");
        check(Has(iss,"Source: \"..\\THIRD-PARTY-NOTICES.txt\"; DestDir: \"{app}\""),"NDI: installer ships THIRD-PARTY-NOTICES.txt");
        {const std::string license=ReadFileBytes(root+L"\\LICENSE"),readme=ReadFileBytes(root+L"\\README.md");
         check(Has(license,"MIT License")&&Has(license,"Copyright (c) 2026 kulb")&&Has(license,"Permission is hereby granted, free of charge")&&
               Has(license,"The NDI\xC2\xAE SDK header files and the NDI Runtime are not covered by this license.")&&Has(license,"THIRD-PARTY-NOTICES.txt")&&
               Has(iss,"Source: \"..\\LICENSE\"; DestDir: \"{app}\"; DestName: \"LICENSE.txt\"")&&Has(readme,"MIT License"),
               "License: MIT with the NDI paragraph; installed as LICENSE.txt beside the notices; named in the README");}
        {auto count=[](const std::string &text,const char *what){size_t n=0;for(size_t at=text.find(what);at!=std::string::npos;at=text.find(what,at+1))++n;return n;};
         check(!Has(iss,"LicenseFile=")&&!Has(iss,"EULA")&&count(iss+checks,"http")==count(iss+checks,"https://ndi.video/"),
               "Installer: no license page, no EULA file and no web link other than https://ndi.video/");}
        {const std::string header=ReadFileBytes(root+L"\\src\\version.h");const char define[]="#define LINK_VERSION \"";const size_t at=header.find(define),from=at+sizeof(define)-1;
         const std::string released=at==std::string::npos?"":header.substr(from,header.find('"',from)-from); // build-installer.ps1 reads this define
         check(!released.empty()&&released==LINK_VERSION,"Version: the installer's version (LINK_VERSION in version.h) is this build's");}
        // Link's own AppId, mutex and tray window class: it installs and runs beside another product's install.
        const std::string tray=ReadFileBytes(root+L"\\src\\tray_main.cpp");
        check(Has(iss,"\n#include \"install-checks.iss\"")&&Has(iss,"\nAppId={{9CC49EC8-A0C2-49DD-8900-28387C7B1BC4}")&&
              Has(checks,"\\Uninstall\\{9CC49EC8-A0C2-49DD-8900-28387C7B1BC4}_is1';")&&
              Has(iss,"Result := not OnlyAllUsersInstallExists;")&&Has(iss,"SuppressibleMsgBox(AllUsersInstallText, "),
              "Installer: Link's own AppId; Setup refuses beside an all-users install");
        check(Has(iss,"InstanceMutex = 'Local\\Link.Instance.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4';")&&Has(tray,"L\"Local\\\\Link.Instance.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4\"")&&
              Has(iss,"TrayWindowClass = 'Link.Tray.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4';")&&Has(tray,"L\"Link.Tray.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4\"")&&
              Has(iss,"RunValue = 'Link';")&&Has(iss,"\n#define AppName \"Link\"")&&Has(iss,"\nDefaultDirName={autopf}\\{#AppName}"),
              "Installer: the mutex, tray window class, Run value and folder are the app's own");
        check(Has(tray,"AppendMenuW(about, MF_STRING | MF_GRAYED, kCmdAboutNdi, kNdiTrademarkNotice);")&&
              tray.find("kCmdAboutCredit, kAboutCredit);")<tray.find("kCmdAboutNdi, kNdiTrademarkNotice);")&&
              tray.find("kCmdAboutNdi, kNdiTrademarkNotice);")<tray.find("AppendMenuW(about, MF_STRING, kCmdAboutNotices")&&
              std::wstring(kNdiTrademarkNotice)==L"NDI\x00AE is a registered trademark of Vizrt NDI AB.",
              "About: a greyed NDI\xC2\xAE trademark line under the credit");
        check(std::wstring(kAboutCredit)==L"made by kulb"&&std::wstring(kInstalledNoticesFile)==L"THIRD-PARTY-NOTICES.txt","About: the credit is \"made by kulb\"; the installed notices file is THIRD-PARTY-NOTICES.txt");
        {bool fits=true;std::string sizes; // the signature plate at every output size (16:9): whole, even pixels, bottom-left, small
         for(const int h:{720,1080,1440,2160}){const int w=h*16/9;const SignaturePlate p=MeasureSignature(h);
             char line[96];snprintf(line,sizeof(line)," %dp=%.0fx%.0f",h,p.width,p.height);sizes+=line;
             fits&=p.ok&&p.height>=24&&p.width==std::floor(p.width)&&p.height==std::floor(p.height)&&int(p.width)%2==0&&int(p.left)%2==0&&
                   h-p.margin-p.height>=0&&p.left+p.width<=0.25f*w&&std::abs(p.height-h*52.0f/1080.0f)<=1.0f;}
         printf("Signature plate:%s\n",sizes.c_str());
         check(fits,"Signature: the plate fits at 720p, 1080p, 1440p and 2160p (whole even pixels, under a quarter of the width)");}
        {const std::string pipeline=ReadFileBytes(root+L"\\src\\video_pipeline.cpp");
         check(Has(pipeline,"kSignatureBrand[] = L\"Link\";")&&Has(pipeline,"kSignatureSite[] = L\"@kulb_\";")&&!Has(pipeline,"L\"made by kulb\"")&&!Has(pipeline,"kSignatureDivider")&&Has(pipeline,"out.padLeft = (out.width - content) / 2.0f;"),
               "Signature: the plate reads \"Link\", the white accent bar, \"@kulb_\" (no divider glyph, equal padding)");}
        check(Has(iss,"official NDI' + #174 + ' 6 Runtime from NDI (https://ndi.video/)")&&Has(iss,"'NDI' + #174 + ' is a registered trademark of Vizrt NDI AB.'"),"NDI: installer runtime message has NDI\xC2\xAE, the statement and https://ndi.video/");
        bool bundlesNdi=false;size_t at=0;
        while((at=iss.find("\nSource:",at))!=std::string::npos){const std::string line=iss.substr(at,iss.find('\n',at+1)-at);bundlesNdi|=Has(line,".dll")||Has(line,"NDI 6 Runtime")||Has(line,"Processing.NDI");++at;}
        check(!bundlesNdi,"NDI: installer packages no NDI runtime file");
        const std::string rc=ReadFileBytes(root+L"\\src\\app.rc");
        check(Has(notices,"Link, made by kulb.")&&!Has(notices,"proprietary software")&&!Has(notices,"trading as")&&
              Has(iss,"\nVersionInfoCopyright=Copyright (C) 2026 kulb")&&Has(iss,"\nAppPublisher=kulb")&&!Has(iss,"trading as")&&
              Has(rc,"\"LegalCopyright\", \"Copyright (C) 2026 kulb\"")&&!Has(rc,"trading as"),
              "Identity: notices, installer and app.rc name kulb");
        check(Has(notices,"NDI\xC2\xAE is a registered trademark of Vizrt NDI AB.")&&Has(notices,"Copyright (C) 2023-2026 Vizrt NDI AB. All rights reserved.")&&
              Has(notices,"Permission is hereby granted, free of charge")&&Has(notices,"https://ndi.video/")&&Has(notices,"is NOT included with Link"),
              "NDI: THIRD-PARTY-NOTICES has the copyright, trademark, SDK header MIT notice and runtime note");
        check(Has(notices,"reverse engineer, disassemble, decompile or recompile the NDI Software")&&Has(notices,"circumvent any technical limitations")&&
              Has(notices,"remove, obscure or alter any proprietary notices")&&Has(notices,"ON BEHALF OF NDI AND")&&Has(notices,"NDI AND ITS LICENSORS ARE NOT")&&
              Has(notices,"export laws"),"NDI: THIRD-PARTY-NOTICES carries the NDI SDK 3(d) terms");
    }
    {
        // Log retention (PruneLogs) in isolated folders; file ages are set through the last-write time.
        FILETIME nowTime;GetSystemTimeAsFileTime(&nowTime);
        const uint64_t now=(uint64_t(nowTime.dwHighDateTime)<<32)|nowTime.dwLowDateTime,day=24ull*3600*10'000'000;
        int folders=0;auto newDir=[&]{const std::wstring dir=folder+L"\\logs-"+std::to_wstring(++folders);CreateDirectoryW(dir.c_str(),nullptr);return dir;};
        auto make=[&](const std::wstring &dir,const std::wstring &name,uint64_t bytes,double daysAgo){
            HANDLE file=CreateFileW((dir+L"\\"+name).c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
            const std::string data(size_t(bytes),'x');DWORD written=0;WriteFile(file,data.data(),DWORD(data.size()),&written,nullptr);
            const uint64_t at=now-uint64_t(daysAgo*double(day));FILETIME time{DWORD(at),DWORD(at>>32)};SetFileTime(file,nullptr,nullptr,&time);CloseHandle(file);
        };
        auto log=[](int n){wchar_t name[40];swprintf_s(name,L"link-202601%02d-120000.log",n);return std::wstring(name);};
        auto exists=[](const std::wstring &dir,const std::wstring &name){return GetFileAttributesW((dir+L"\\"+name).c_str())!=INVALID_FILE_ATTRIBUTES;};
        auto keptOnly=[&](const std::wstring &dir,std::initializer_list<int> kept,int total){
            for(int n=1;n<=total;++n)if(exists(dir,log(n))!=(std::find(kept.begin(),kept.end(),n)!=kept.end()))return false;
            return true;
        };
        {
            const std::wstring dir=newDir();
            for(int n=1;n<=6;++n)make(dir,log(n),100,n);   // 1..6 days old
            make(dir,log(7),100,15);make(dir,log(8),100,40);  // past 14 days, behind the 5 newest
            make(dir,L"link-20250101-000000.log",100,60); // the active log, even when old
            for(const wchar_t *other:{L"notes.txt",L"link-old.log",L"link-proto-20250101-000000.log",L"link-20250101-000000.log.bak"})make(dir,other,100,90);
            CreateDirectoryW((dir+L"\\link-20250102-000000.log").c_str(),nullptr);
            const LogRetentionResult r=PruneLogs(dir,L"link-20250101-000000.log",{},now);
            check(keptOnly(dir,{1,2,3,4,5,6},8)&&r.kept==6&&r.deleted==2&&r.deletedBytes==200&&r.failed==0,"Logs: previous logs older than 14 days are removed");
            check(exists(dir,L"link-20250101-000000.log"),"Logs: the active log is never removed");
            check(exists(dir,L"notes.txt")&&exists(dir,L"link-old.log")&&exists(dir,L"link-proto-20250101-000000.log")&&exists(dir,L"link-20250101-000000.log.bak")&&
                  exists(dir,L"link-20250102-000000.log"),"Logs: only link-YYYYMMDD-HHMMSS.log files are touched");
        }
        {
            const std::wstring dir=newDir();
            for(int n=1;n<=7;++n)make(dir,log(n),100,30+n); // a long break: every log is old
            PruneLogs(dir,L"link-20250101-000000.log",{},now);
            check(keptOnly(dir,{1,2,3,4,5},7),"Logs: the 5 most recent previous logs survive a long break");
        }
        {
            const std::wstring dir=newDir();
            for(int n=1;n<=6;++n)make(dir,log(n),100,n);
            LogRetentionPolicy policy;policy.maxFiles=3;
            PruneLogs(dir,L"link-20250101-000000.log",policy,now);
            check(keptOnly(dir,{1,2,3},6),"Logs: the file-count cap keeps the newest");
        }
        {
            const std::wstring dir=newDir();
            make(dir,log(1),600,1);make(dir,log(2),300,2);make(dir,log(3),200,3);make(dir,log(4),50,4);
            LogRetentionPolicy policy;policy.maxTotalBytes=1000;
            const LogRetentionResult r=PruneLogs(dir,L"link-20250101-000000.log",policy,now);
            check(keptOnly(dir,{1,2},4)&&r.keptBytes==900,"Logs: the size cap keeps the newest logs that fit, and nothing older");
            const std::wstring big=newDir();
            make(big,log(1),2000,1);make(big,log(2),10,2);
            PruneLogs(big,L"link-20250101-000000.log",policy,now);
            check(keptOnly(big,{1},2),"Logs: the most recent previous log is kept even when it alone exceeds the size cap");
        }
        {
            const std::wstring dir=newDir();
            make(dir,log(1),100,1);make(dir,log(2),100,20);make(dir,log(3),100,21);make(dir,log(4),100,22);make(dir,log(5),100,23);make(dir,log(6),100,24);
            HANDLE open=CreateFileW((dir+L"\\"+log(6)).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr); // held without delete sharing
            const LogRetentionResult r=PruneLogs(dir,L"link-20250101-000000.log",{},now);
            CloseHandle(open);
            check(r.failed==1&&r.deleted==0&&exists(dir,log(6)),"Logs: a log that cannot be deleted is left in place and reported");
        }
    }
    {
        // Route and app names that would break the "Name=app.exe,other.exe" line are sanitized at commit and on save.
        check(SanitizeRouteName("Game=Voice")=="Game-Voice"&&SanitizeRouteName("a,b")=="a-b"&&SanitizeRouteName(";hidden")=="hidden"&&SanitizeRouteName("#x")=="x"&&
              SanitizeRouteName("[Stream]")=="Stream]"&&SanitizeRouteName("  ok  ")=="ok"&&SanitizeRouteName("Game Audio")=="Game Audio","Routes: '=' and ',' become '-', a leading ';', '#' or '[' is dropped, plain names are kept");
        check(IsValidRouteExecutable(L"discord.exe")&&!IsValidRouteExecutable(L"a,b.exe")&&!IsValidRouteExecutable(L"a=b.exe")&&!IsValidRouteExecutable(L"c:\\x.exe")&&!IsValidRouteExecutable(L""),
              "Routes: an app name with ',' or '=' (or a path) is rejected");
        const std::wstring file=folder+L"\\routes.ini";
        std::vector<AudioRouteConfig> routes(3);
        routes[0].name="Game=Voice";routes[0].executables={L"game.exe"};
        routes[1].name=";Music";routes[1].executables={L"spotify.exe",L"bad,name.exe"};
        routes[2].name="Chat, Friends";routes[2].executables={L"discord.exe"};
        SaveAudioRoutes(file,routes);
        SessionConfig loaded;StartupSettings startup;LoadSettings(file,loaded,startup);
        check(loaded.routes.size()==3&&loaded.routes[0].name=="Game-Voice"&&loaded.routes[0].executables==std::vector<std::wstring>{L"game.exe"}&&
              loaded.routes[1].name=="Music"&&loaded.routes[1].executables==std::vector<std::wstring>{L"spotify.exe"}&&
              loaded.routes[2].name=="Chat- Friends"&&loaded.routes[2].executables==std::vector<std::wstring>{L"discord.exe"},
              "Routes: every route survives the save/load round trip with its apps (no route hidden, no app split)");
    }
    {
        // A Start re-reading the file while Settings saves width and height never sees a mixed size.
        const std::wstring file=folder+L"\\race.ini";SessionConfig initial;SaveVideoSettings(file,initial);
        std::atomic<bool> stop{false};std::atomic<int> mixed{0},reads{0};
        std::thread reader([&]{while(!stop){SessionConfig c;StartupSettings s;LoadSettings(file,c,s);++reads;
            if(!((c.video.width==1920&&c.video.height==1080)||(c.video.width==2560&&c.video.height==1440)))++mixed;
            Sleep(1);}}); // the lock is not fair: a reader that re-locks at once can starve the writer for minutes
        for(int i=0;i<120;++i){SessionConfig c;c.video.width=i%2?2560:1920;c.video.height=i%2?1440:1080;SaveVideoSettings(file,c);Sleep(1);} // and the reader gets its turns
        stop=true;reader.join();
        check(mixed==0&&reads>10,"Settings: saving a resolution while another thread loads it never yields a mixed width/height");
    }
    {
        // Without a waitable timer the pacing wait sleeps until the deadline (no spin) and still honours stop.
        PreciseTimer fallback(false);HANDLE stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        const int64_t before=QpcNow();const bool waited=fallback.WaitUntil(before+QpcFrequency()/50,stop); // 20 ms
        const double elapsedMs=QpcToMs(QpcNow()-before);
        SetEvent(stop);const int64_t stopAt=QpcNow();const bool stopped=!fallback.WaitUntil(QpcNow()+QpcFrequency(),stop);
        const double stopMs=QpcToMs(QpcNow()-stopAt);CloseHandle(stop);
        check(waited&&elapsedMs>=15&&elapsedMs<500&&stopped&&stopMs<200,"Timer: without a waitable timer the wait sleeps until the deadline and returns at once on stop");
    }
    {
        // The desktop-audio watcher the capture thread registers. Only a new default output device (render,
        // console) reopens a running capture; a state or engine-format change of any endpoint (a headset, Bluetooth
        // or HDMI audio) only wakes a waiting retry, so desktop audio is not cut mid-stream.
        HANDLE reopen=CreateEventW(nullptr,TRUE,FALSE,nullptr),wake=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        IMMNotificationClient *watcher=NewDesktopDeviceWatcher(reopen,wake);
        auto set=[](HANDLE h){return WaitForSingleObject(h,0)==WAIT_OBJECT_0;};
        auto after=[&](auto notify,bool reopens,bool wakes){ResetEvent(reopen);ResetEvent(wake);notify();return set(reopen)==reopens&&set(wake)==wakes;};
        const bool state=after([&]{watcher->OnDeviceStateChanged(L"{0.0.0.00000000}.{headset}",DEVICE_STATE_ACTIVE);},false,true)&&
                         after([&]{watcher->OnDeviceStateChanged(L"{0.0.0.00000000}.{hdmi}",DEVICE_STATE_UNPLUGGED);},false,true);
        const bool format=after([&]{watcher->OnPropertyValueChanged(L"{0.0.0.00000000}.{bluetooth}",PKEY_AudioEngine_DeviceFormat);},false,true);
        const bool quiet=after([&]{watcher->OnPropertyValueChanged(L"{0.0.0.00000000}.{hdmi}",PKEY_Device_FriendlyName);},false,false)&&
                         after([&]{watcher->OnDeviceAdded(L"{0.0.0.00000000}.{bluetooth}");watcher->OnDeviceRemoved(L"{0.0.0.00000000}.{bluetooth}");},false,false)&&
                         after([&]{watcher->OnDefaultDeviceChanged(eCapture,eConsole,L"{0.0.1.00000000}.{mic}");watcher->OnDefaultDeviceChanged(eRender,eCommunications,L"{0.0.0.00000000}.{headset}");},false,false);
        const bool newDefault=after([&]{watcher->OnDefaultDeviceChanged(eRender,eConsole,L"{0.0.0.00000000}.{speakers}");},true,false);
        watcher->Release();CloseHandle(reopen);CloseHandle(wake);
        check(state&&format&&quiet,"Desktop audio: a device state or format change only wakes a waiting retry and never reopens a running capture");
        check(newDefault,"Desktop audio: a new default output device reopens the capture on it");
    }
    {
        // Every log line masks the Windows profile folder (and so the account name), in any letter case.
        const std::string profile="C:\\Users\\Test User";
        check(MaskUserProfile("Tray: settings C:\\Users\\Test User\\AppData\\Roaming\\Link\\settings.ini",profile)=="Tray: settings %USERPROFILE%\\AppData\\Roaming\\Link\\settings.ini","Logs: profile folder masked as %USERPROFILE%");
        check(MaskUserProfile("a c:\\users\\test user\\x and C:\\USERS\\TEST USER\\y",profile)=="a %USERPROFILE%\\x and %USERPROFILE%\\y","Logs: masking is case-insensitive and repeats");
        check(MaskUserProfile("NDI loaded from C:\\Program Files\\NDI",profile)=="NDI loaded from C:\\Program Files\\NDI"&&MaskUserProfile("x",std::string())=="x","Logs: other paths unchanged");
    }
    printf("UI captures (isolated test files): %ls\n",folder.c_str());printf("%d of %d UI/runtime checks passed\n",tests-failed,tests);
    winrt::uninit_apartment();return failed?1:0;
}
