# Release provenance guards for installer\build-installer.ps1 (dot-sourced; tested by
# installer\test-release-tooling.ps1). Every shipped installer must come from one known commit of a clean
# tree, must never replace an existing installer of the same version, and must carry that commit in the app,
# the setup's version information and a release manifest next to the setup.

# Runs git in `repo` and returns its output lines. Any failure (git missing, not a repository, a git error)
# stops the release: an unreadable status must never pass as a clean tree.
function Invoke-Git([string]$repo, [string[]]$arguments) {
    if (-not (Get-Command git -CommandType Application -ErrorAction SilentlyContinue)) { throw 'git was not found.' }
    $ErrorActionPreference = 'Continue' # git's error output must not throw before its exit code is checked
    $output = & git -C $repo @arguments 2>$null
    if ($LASTEXITCODE -ne 0) { throw "git $($arguments -join ' ') failed in $repo (exit code $LASTEXITCODE)." }
    $output
}

function Get-ReleaseCommit([string]$repo) {
    $commit = "$(Invoke-Git $repo @('rev-parse', 'HEAD'))".Trim()
    if ($commit -notmatch '^[0-9a-f]{40}$') { throw "Could not read the source commit in $repo." }
    $commit
}

function Assert-CleanTree([string[]]$porcelain) {
    $changes = @($porcelain | Where-Object { $_ -and $_.Trim() })
    if ($changes.Count) {
        throw "Release builds need a clean Git tree; commit or stash first:`n  " + (($changes | Select-Object -First 10) -join "`n  ")
    }
}

function Assert-NewSetup([string]$setupPath) {
    if (Test-Path -LiteralPath $setupPath) {
        throw "$setupPath already exists. An installer is never overwritten: bump the version in src\version.h, or move the existing setup away first."
    }
}

# The installer is compiled only by a known Inno Setup build: `pinned` maps a version name to the SHA-256 of
# its ISCC.exe (the file has no version resource). Returns the matched version name.
function Assert-InnoSetupPinned([string]$isccPath, [hashtable]$pinned) {
    if (-not (Test-Path -LiteralPath $isccPath)) { throw "Inno Setup compiler not found: $isccPath" }
    $hash = (Get-FileHash -LiteralPath $isccPath -Algorithm SHA256).Hash.ToUpperInvariant()
    $match = @($pinned.Keys | Where-Object { "$($pinned[$_])".ToUpperInvariant() -eq $hash } | Select-Object -First 1)
    if (-not $match.Count) {
        throw "Inno Setup compiler $isccPath (SHA-256 $hash) is not a pinned build. Check the download, then add the hash to `$pinnedInnoSetup in installer\build-installer.ps1."
    }
    "Inno Setup $($match[0]) (pinned): $isccPath"
}

# The release build of Link.exe embeds exactly this commit (src\version.h, LINK_SOURCE_COMMIT).
function Assert-EmbeddedCommit([string]$binaryText, [string]$commit) {
    if ($commit -notmatch '^[0-9a-f]{40}$') { throw "Not a full commit hash: '$commit'." }
    if (-not $binaryText.Contains("source $commit)")) { throw "Link.exe does not carry source commit $commit." }
    if ($binaryText.Contains("source $commit-dirty")) { throw 'Link.exe was built from a tree with uncommitted changes.' }
}

function New-ReleaseManifestText([string]$version, [string]$commit, [string]$exePath, [string]$exeHash,
                                 [string]$setupPath, [string]$setupHash, [datetime]$builtUtc) {
    @(
        "Link $version release"
        "source commit: $commit"
        "built (UTC):   $($builtUtc.ToString('yyyy-MM-dd HH:mm:ss'))"
        "$(Split-Path $setupPath -Leaf)  $((Get-Item -LiteralPath $setupPath).Length) bytes  SHA-256 $setupHash"
        "$(Split-Path $exePath -Leaf)  $((Get-Item -LiteralPath $exePath).Length) bytes  SHA-256 $exeHash"
    ) -join "`r`n"
}

# Written once: an existing manifest is never replaced (same rule as the setup it describes).
function Write-ReleaseManifest([string]$path, [string]$text) {
    $stream = [IO.File]::Open($path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes($text + "`r`n")
        $stream.Write($bytes, 0, $bytes.Length)
    } finally { $stream.Dispose() }
}
