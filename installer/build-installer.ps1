# Builds the Link installer: the release app (build.ps1), a release check of the binary, then
# installer\Link.iss with Inno Setup 6. Output: build\installer\Link-<version>-Setup.exe and, next to it,
# Link-<version>-Setup.release.txt (source commit, sizes, SHA-256 of the setup and of Link.exe).
# Inno Setup: %LINK_ISCC%, else the default per-user or per-machine install location.
#
# Provenance (installer\release-guards.ps1): the tree must be clean before and after the build, the app is
# always rebuilt here (no packaging of an existing binary), Link.exe must carry exactly the commit being
# released, the commit is stamped into the setup's version information, and an existing setup or manifest
# of the same version is never overwritten.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$exe = Join-Path $root 'build\Link.exe'
. (Join-Path $PSScriptRoot 'release-guards.ps1')

$version = [regex]::Match((Get-Content -Raw (Join-Path $root 'src\version.h')), '#define LINK_VERSION "([0-9]+\.[0-9]+\.[0-9]+)"').Groups[1].Value
if (-not $version) { throw 'LINK_VERSION not found in src\version.h' }
$setup = Join-Path $root "build\installer\Link-$version-Setup.exe"
$manifest = [IO.Path]::ChangeExtension($setup, '.release.txt')

Assert-CleanTree (Invoke-Git $root @('status', '--porcelain'))
$commit = Get-ReleaseCommit $root
Assert-NewSetup $setup
Assert-NewSetup $manifest

& (Join-Path $root 'build.ps1') | Out-Host
Assert-CleanTree (Invoke-Git $root @('status', '--porcelain')) # the build must not change tracked files
if ((Get-ReleaseCommit $root) -ne $commit) { throw 'HEAD moved during the build.' }

# Release check: a build of this version and commit, with no local paths in it.
$bytes = [IO.File]::ReadAllBytes($exe)
$text = [Text.Encoding]::GetEncoding(28591).GetString($bytes) + [Text.Encoding]::Unicode.GetString($bytes) +
    [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1)
foreach ($forbidden in 'C:\Users\', '\Documents\') {
    if ($text.Contains($forbidden)) { throw "Link.exe is not a clean release build (contains '$forbidden')." }
}
if ((Get-Item $exe).VersionInfo.ProductVersion -ne $version) { throw "Link.exe version does not match $version." }
Assert-EmbeddedCommit $text $commit

$iscc = @($env:LINK_ISCC, "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
    "$env:ProgramFiles\Inno Setup 6\ISCC.exe") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 (ISCC.exe) not found; set LINK_ISCC.' }
# The compiler is pinned. ISCC.exe carries no version resource, so the pin is the SHA-256 of ISCC.exe per
# Inno Setup version; a new version is adopted by adding its hash here after checking the download.
$pinnedInnoSetup = @{
    '6.7.3' = '0A8757031B33777E4C9CBFFEE40F11A5062B36D25CBE144C1DB73B6102B80AD7'
}
Assert-InnoSetupPinned $iscc $pinnedInnoSetup | Out-Host
Assert-NewSetup $setup # again, right before Inno Setup writes it
& $iscc /Q "/DAppVersion=$version" "/DSourceCommit=$commit" (Join-Path $PSScriptRoot 'Link.iss')
if ($LASTEXITCODE) { throw 'Inno Setup failed' }

$exeHash = (Get-FileHash $exe -Algorithm SHA256).Hash.ToLowerInvariant()
$setupHash = (Get-FileHash $setup -Algorithm SHA256).Hash.ToLowerInvariant()
$release = New-ReleaseManifestText $version $commit $exe $exeHash $setup $setupHash ([datetime]::UtcNow)
Write-ReleaseManifest $manifest $release
$release
