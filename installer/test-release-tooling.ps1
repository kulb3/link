# Tests the release provenance guards (installer\release-guards.ps1) and how build-installer.ps1 uses them.
# Builds nothing and never runs Inno Setup; the last check reads the existing build\Link.exe (run
# build.ps1 first). Exit code = number of failures.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
. (Join-Path $PSScriptRoot 'release-guards.ps1')
$failed = 0
function Check($ok, $name) { if ($ok) { "PASS $name" } else { "FAIL $name"; $script:failed++ } }
function Throws([scriptblock]$block) { try { & $block | Out-Null; $false } catch { $true } } # output discarded: only the outcome counts

$work = Join-Path ([IO.Path]::GetTempPath()) ('link-release-test-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory $work | Out-Null
try {
    Check (-not (Throws { Assert-CleanTree @() }) -and -not (Throws { Assert-CleanTree @('') })) 'clean tree: no changes passes'
    Check ((Throws { Assert-CleanTree @(' M src/session.cpp') }) -and (Throws { Assert-CleanTree @('?? notes.txt') })) 'clean tree: modified or untracked files stop a release build'

    # A folder that is not a Git repository: git fails, and that must stop the release, not read as clean.
    $notRepo = Join-Path $work 'not-a-repo'
    New-Item -ItemType Directory $notRepo | Out-Null
    $env:GIT_CEILING_DIRECTORIES = $work
    try {
        Check ((Throws { Invoke-Git $notRepo @('status', '--porcelain') }) -and (Throws { Get-ReleaseCommit $notRepo })) 'git: a failed git call stops the release (never an empty, "clean" status)'
    } finally { Remove-Item Env:GIT_CEILING_DIRECTORIES }
    Check ((Get-ReleaseCommit $root) -match '^[0-9a-f]{40}$') 'git: the source commit of this checkout is read as a full hash'

    $setup = Join-Path $work 'Link-9.9.9-Setup.exe'
    Check (-not (Throws { Assert-NewSetup $setup })) 'setup: a new version can be built'
    [IO.File]::WriteAllBytes($setup, [byte[]](1, 2, 3))
    Check (Throws { Assert-NewSetup $setup }) 'setup: an existing setup of the same version is never overwritten'

    $commit = 'a' * 40
    $binary = "x Link 0.4.2 (tray, source $commit) y"
    Check (-not (Throws { Assert-EmbeddedCommit $binary $commit })) 'commit: a binary built from the released commit passes'
    Check (Throws { Assert-EmbeddedCommit $binary ('b' * 40) }) 'commit: a binary from another commit is refused'
    Check (Throws { Assert-EmbeddedCommit "x (tray, source $commit-dirty) y" $commit }) 'commit: a binary built with uncommitted changes is refused'
    Check (Throws { Assert-EmbeddedCommit $binary 'aaaaaaa' }) 'commit: a short or malformed hash is refused'

    $exe = Join-Path $work 'Link.exe'
    [IO.File]::WriteAllBytes($exe, [byte[]](4, 5))
    $text = New-ReleaseManifestText '9.9.9' $commit $exe ('c' * 64) $setup ('d' * 64) ([datetime]'2026-10-20T12:00:00')
    Check ($text.Contains("source commit: $commit") -and $text.Contains('Link 9.9.9') -and $text.Contains('c' * 64) -and $text.Contains('d' * 64)) 'manifest: names the version, commit and both SHA-256 values'
    $manifest = Join-Path $work 'Link-9.9.9-Setup.release.txt'
    Write-ReleaseManifest $manifest $text
    Check ((Get-Content -Raw $manifest).Contains($commit) -and (Throws { Write-ReleaseManifest $manifest 'other' })) 'manifest: written once, never overwritten'

    $script = Get-Content -Raw (Join-Path $PSScriptRoot 'build-installer.ps1')
    Check (-not $script.Contains('NoBuild') -and -not ($script -match '(?m)^\s*param\(')) 'build-installer: no -NoBuild (the app is always rebuilt from the clean tree)'
    Check ((([regex]::Matches($script, 'Assert-CleanTree')).Count -ge 2) -and $script.Contains('Assert-EmbeddedCommit') -and
           $script.Contains('Write-ReleaseManifest') -and $script.Contains('"/DSourceCommit=$commit"') -and -not ($script -match '(?m)^[^#]*\bgit -C')) 'build-installer: clean before and after the build, commit verified, stamped and recorded; every git call checked'
    $forbiddenList = [regex]::Match($script, "foreach \(\`$forbidden in ([^{]+)\{").Groups[1].Value
    Check (('C:\Users\', '\Documents\' | Where-Object { -not $forbiddenList.Contains("'$_'") }).Count -eq 0 -and -not $script.Contains('$required')) 'build-installer: local paths are forbidden in Link.exe, nothing is required'
    $iss = Get-Content -Raw (Join-Path $PSScriptRoot 'Link.iss')
    Check ($iss.Contains('#ifndef SourceCommit') -and $iss.Contains('VersionInfoDescription={#AppName} Setup (source {#SourceCommit})')) 'installer: the setup version information carries the source commit'
    Check (($iss -match '(?m)^PrivilegesRequired=lowest') -and -not ($iss -match '(?m)^PrivilegesRequiredOverridesAllowed')) 'installer: per-user only, no /ALLUSERS override'

    # The Inno Setup compiler is pinned by the SHA-256 of ISCC.exe.
    $fakeIscc = Join-Path $work 'ISCC.exe'
    [IO.File]::WriteAllBytes($fakeIscc, [byte[]](7, 8, 9))
    $fakeHash = (Get-FileHash -LiteralPath $fakeIscc -Algorithm SHA256).Hash
    Check (-not (Throws { Assert-InnoSetupPinned $fakeIscc @{ '6.9.9' = $fakeHash.ToLowerInvariant() } })) 'inno: a pinned compiler passes (hash compared case-insensitively)'
    Check ((Throws { Assert-InnoSetupPinned $fakeIscc @{ '6.9.9' = ('e' * 64) } }) -and (Throws { Assert-InnoSetupPinned $fakeIscc @{} }) -and
           (Throws { Assert-InnoSetupPinned (Join-Path $work 'missing.exe') @{ '6.9.9' = $fakeHash } })) 'inno: an unknown, unlisted or missing compiler stops the release'
    Check ($script.Contains('Assert-InnoSetupPinned $iscc $pinnedInnoSetup') -and ($script -match "'6\.\d+\.\d+'\s*=\s*'[0-9A-Fa-f]{64}'")) 'build-installer: the Inno Setup compiler is pinned by version and SHA-256'
    $tray = [regex]::Match((Get-Content -Raw (Join-Path $root 'src\tray_main.cpp')), 'kWindowClass\[\] = L"([^"]+)"').Groups[1].Value
    Check ($tray -and $iss.Contains("TrayWindowClass = '$tray';") -and $iss.Contains('PostMessage(Wnd, WM_CLOSE, 0, 0)') -and
           $iss.Contains('FindWindowByClassName(TrayWindowClass)')) "installer: an instance that ignores --exit is closed through its tray window ($tray)"

    $head = (git -C $root rev-parse HEAD).Trim()
    $built = Join-Path $root 'build\Link.exe'
    $binaryText = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($built))
    Check ($binaryText -match "source $head(-dirty)?\)") "build.ps1: Link.exe carries the commit it was built from ($($head.Substring(0, 7)))"
} finally {
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
"$failed failure(s)"
exit $failed
