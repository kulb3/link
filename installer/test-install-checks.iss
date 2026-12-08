; Test of install-checks.iss (the all-users check) in Inno Setup's own script engine.
; installer\test-install-checks.ps1 compiles and runs it. This Setup only evaluates the cases below, writes them to
; /result=<file> and returns False from InitializeSetup, before any wizard page: nothing is installed or registered.
#define AppExe "Link.exe"

[Setup]
AppName=Link install checks test
AppVersion=0
CreateAppDir=no
Uninstallable=no
PrivilegesRequired=lowest
OutputBaseFilename=link-install-checks-test

[Code]
#include "install-checks.iss"

var
  Results: String;

procedure ExpectRefusal(HasUser, HasAllUsers, Refused: Boolean; const Name: String);
begin
  if RefuseAllUsersOnly(HasUser, HasAllUsers) = Refused then
    Results := Results + 'PASS all-users check: ' + Name + #13#10
  else
    Results := Results + 'FAIL all-users check: ' + Name + #13#10;
end;

function InitializeSetup: Boolean;
begin
  ExpectRefusal(False, True, True, 'only an all-users install is refused');
  ExpectRefusal(True, True, False, 'a per-user install next to an all-users one is updated');
  ExpectRefusal(True, False, False, 'a per-user install is updated');
  ExpectRefusal(False, False, False, 'a fresh install goes ahead');
  SaveStringToFile(ExpandConstant('{param:result}'), Results, False);
  Result := False;
end;
