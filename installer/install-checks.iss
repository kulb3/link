{ Link installer: the all-users check ([Code] include, Pascal only).
  Included by Link.iss and by test-install-checks.iss (test-install-checks.ps1). }

const
  { Written by Link's Setup (its AppId); in HKLM only for an all-users install made some other way. }
  UninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{9CC49EC8-A0C2-49DD-8900-28387C7B1BC4}_is1';
  AllUsersInstallText = 'Link is installed for all users on this PC. Uninstall it in Settings > Apps > Installed apps first, then run this Setup again.';

{ This Setup is per-user and finds an earlier install only in HKCU. When only an all-users install exists, it would
  add a second copy next to it, so it refuses instead. }
function RefuseAllUsersOnly(HasUserInstall, HasAllUsersInstall: Boolean): Boolean;
begin
  Result := HasAllUsersInstall and not HasUserInstall;
end;

function OnlyAllUsersInstallExists: Boolean;
begin
  Result := RefuseAllUsersOnly(RegKeyExists(HKCU, UninstallKey), RegKeyExists(HKLM, UninstallKey));
end;
