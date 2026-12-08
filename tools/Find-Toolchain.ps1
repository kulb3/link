# Finds the MSVC toolset and the Windows SDK for build.ps1 and the diagnostics scripts (dot-source it).
# MSVC: %LINK_MSVC% (an MSVC toolset folder, ...\VC\Tools\MSVC\<version>), else the newest Visual Studio 2022 or
# Build Tools install with the C++ x64 tools, found through vswhere. SDK: the newest Windows 10/11 SDK with the
# C++/WinRT headers and rc.exe.

function Find-Msvc {
    if ($env:LINK_MSVC) { return $env:LINK_MSVC }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $install = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($LASTEXITCODE -eq 0 -and $install) {
            $versionFile = Join-Path $install 'VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt'
            if (Test-Path -LiteralPath $versionFile) {
                $tools = Join-Path $install ('VC\Tools\MSVC\' + (Get-Content -LiteralPath $versionFile -TotalCount 1).Trim())
                if (Test-Path -LiteralPath $tools) { return $tools }
            }
        }
    }
    throw 'MSVC was not found. Install Visual Studio 2022 or the Build Tools for Visual Studio 2022 with "Desktop development with C++", or set LINK_MSVC to an MSVC toolset folder.'
}

function Find-WindowsSdk {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
    $version = Get-ChildItem -LiteralPath (Join-Path $kits 'Include') -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^10\.0\.\d+\.\d+$' -and (Test-Path -LiteralPath (Join-Path $_.FullName 'cppwinrt')) -and
                       (Test-Path -LiteralPath (Join-Path $kits "bin\$($_.Name)\x64\rc.exe")) } |
        Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
    if (-not $version) { throw "No Windows 10/11 SDK with C++/WinRT headers was found under $kits." }
    return @{ Root = $kits; Version = $version.Name }
}
