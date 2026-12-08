; Link installer (Inno Setup 6).
; Build with installer\build-installer.ps1, which builds the release app first, refuses a Dev build and
; passes the version from src\version.h.
;
; Per-user install (no administrator rights): %LOCALAPPDATA%\Programs\Link. The app itself manages its
; "Launch with Windows" entry (HKCU Run value "Link"); the uninstaller removes that entry.
; The NDI 6 Runtime is a separate download from NDI (ndi.video) and is not included; no NDI file is packaged.
; THIRD-PARTY-NOTICES.txt (installed) carries the NDI copyright, trademark, SDK header notices and NDI terms.
; Link's own AppId, single-instance mutex, tray window class, Run value and folders: nothing is shared with
; another product, so Link installs and runs beside it.

#ifndef AppVersion
  #error Pass /DAppVersion=x.y.z (installer\build-installer.ps1 does this).
#endif
#ifndef SourceCommit
  #error Pass /DSourceCommit=<full commit hash> (installer\build-installer.ps1 does this).
#endif
#define AppName "Link"
#define AppExe "Link.exe"

[Setup]
AppId={{9CC49EC8-A0C2-49DD-8900-28387C7B1BC4}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=kulb
VersionInfoVersion={#AppVersion}.0
VersionInfoProductName={#AppName}
VersionInfoDescription={#AppName} Setup (source {#SourceCommit})
VersionInfoCompany=kulb
VersionInfoCopyright=Copyright (C) 2026 kulb
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
; Per-user only: no /ALLUSERS override, so Setup never runs elevated and never Execs {app}\Link.exe
; from a user-writable folder with administrator rights.
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.22000
UninstallDisplayName={#AppName}
UninstallDisplayIcon={app}\{#AppExe}
SetupIconFile=..\build\gen\app.ico
OutputDir=..\build\installer
OutputBaseFilename=Link-{#AppVersion}-Setup
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
; The running app is closed with "Link.exe --exit" (see [Code]) rather than the Restart Manager.
CloseApplications=no
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a &desktop shortcut"; GroupDescription: "Additional shortcuts:"; Flags: unchecked

[Files]
Source: "..\build\{#AppExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExe}"; Parameters: "--show"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; Parameters: "--show"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExe}"; Parameters: "--show"; Description: "Start {#AppName}"; Flags: nowait postinstall skipifsilent runasoriginaluser

[UninstallDelete]
Type: dirifempty; Name: "{app}"

[Code]
const
  InstanceMutex = 'Local\Link.Instance.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4'; { the app's single-instance mutex (tray_main.cpp) }
  RunKey = 'Software\Microsoft\Windows\CurrentVersion\Run';
  StartupApprovedKey = 'Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run';
  RunValue = 'Link';
  TrayWindowClass = 'Link.Tray.9CC49EC8-A0C2-49DD-8900-28387C7B1BC4'; { the app's hidden tray window (tray_main.cpp) }
  WM_CLOSE = $0010;

#include "install-checks.iss"

{ A per-user Setup next to an all-users install would leave two copies, so it stops before the wizard. }
function InitializeSetup: Boolean;
begin
  Result := not OnlyAllUsersInstallExists;
  if not Result then
    SuppressibleMsgBox(AllUsersInstallText, mbError, MB_OK, IDOK);
end;

function IsAppRunning: Boolean;
begin
  Result := CheckForMutexes(InstanceMutex);
end;

{ Waits up to 15 s for Link to exit. }
function WaitForAppExit: Boolean;
var
  I: Integer;
begin
  for I := 1 to 75 do begin
    if not IsAppRunning then
      Break;
    Sleep(200);
  end;
  Result := not IsAppRunning;
end;

{ Asks the running Link to exit (a running stream is stopped cleanly). An instance that ignores --exit
  (some earlier versions did at startup) is then sent WM_CLOSE on its tray window, which every version handles
  as a normal exit. }
procedure StopRunningApp(const Exe: String);
var
  ResultCode: Integer;
  Wnd: HWND;
begin
  if not IsAppRunning then
    Exit;
  if FileExists(Exe) then begin
    Exec(Exe, '--exit', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    if WaitForAppExit then
      Exit;
  end;
  Wnd := FindWindowByClassName(TrayWindowClass);
  if Wnd <> 0 then begin
    PostMessage(Wnd, WM_CLOSE, 0, 0);
    WaitForAppExit;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Exe: String;
begin
  Result := '';
  Exe := ExpandConstant('{app}\{#AppExe}');
  if IsAppRunning and not FileExists(Exe) then begin
    { The packaged executable sends --exit to the running instance; no app startup occurs for --exit. }
    ExtractTemporaryFile('{#AppExe}');
    Exe := ExpandConstant('{tmp}\{#AppExe}');
  end;
  StopRunningApp(Exe);
  if IsAppRunning then
    Result := 'Link is still running. Exit it from its tray icon, then run Setup again.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and (GetEnv('NDI_RUNTIME_DIR_V6') = '') then
    { #174 = registered sign (kept as a character code so the script stays ASCII). }
    SuppressibleMsgBox('Link requires the official NDI' + #174 + ' 6 Runtime from NDI (https://ndi.video/), installed separately. It is not included in this installer.' + #13#10#13#10 +
      'If it is not installed, use the Install NDI Runtime button in Link, then choose Check again.' + #13#10#13#10 +
      'NDI' + #174 + ' is a registered trademark of Vizrt NDI AB.', mbInformation, MB_OK, IDOK);
end;

function InitializeUninstall: Boolean;
begin
  StopRunningApp(ExpandConstant('{app}\{#AppExe}'));
  Result := not IsAppRunning;
  if not Result then
    MsgBox('Link is still running. Exit it from its tray icon, then uninstall again.', mbError, MB_OK);
end;

function HasParam(const Name: String): Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
    if CompareText(ParamStr(I), Name) = 0 then
      Result := True;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Command: String;
  RemoveData: Boolean;
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;
  { "Launch with Windows" entry written by the app, only if it points at this installation. }
  if RegQueryStringValue(HKCU, RunKey, RunValue, Command) and
     (Pos(Lowercase(ExpandConstant('{app}\{#AppExe}')), Lowercase(Command)) > 0) then begin
    RegDeleteValue(HKCU, RunKey, RunValue);
    RegDeleteValue(HKCU, StartupApprovedKey, RunValue);
  end;
  { Settings and logs are kept unless the user chooses to remove them (silent: /REMOVEUSERDATA). }
  if UninstallSilent then
    RemoveData := HasParam('/REMOVEUSERDATA')
  else
    RemoveData := MsgBox('Also remove all Link settings and logs?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;
  if RemoveData then begin
    DelTree(ExpandConstant('{userappdata}\Link'), True, True, True);
    DelTree(ExpandConstant('{localappdata}\Link'), True, True, True);
  end;
end;
