# Builds build\Link.exe (Link, the tray app) and build\link-proto.exe (console test harness,
# never distributed), x64, static CRT. Uses the Visual Studio C++ build tools (MSVC) and the Windows 10/11 SDK
# only; no third-party libraries are linked. The installer is built separately (installer\build-installer.ps1).
#
# Requirements: Visual Studio 2022 or the Build Tools for Visual Studio 2022 with the "Desktop development with
# C++" workload (MSVC v143 x64 and a Windows 11 SDK). The toolset is found through vswhere; set LINK_MSVC to an
# MSVC toolset folder (...\VC\Tools\MSVC\<version>) to use another one.
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
. (Join-Path $root 'tools\Find-Toolchain.ps1')

$vc = Find-Msvc
$bin = Join-Path $vc 'bin\Hostx64\x64'
$sdkInfo = Find-WindowsSdk
$sdk = $sdkInfo.Root
$sdkVersion = $sdkInfo.Version
$sdkInclude = Join-Path $sdk "Include\$sdkVersion"

$env:PATH = "$bin;$env:PATH"
$env:INCLUDE = @("$vc\include", "$sdkInclude\ucrt", "$sdkInclude\shared", "$sdkInclude\um", "$sdkInclude\winrt", "$sdkInclude\cppwinrt") -join ';'
$env:LIB = @("$vc\lib\x64", "$sdk\Lib\$sdkVersion\ucrt\x64", "$sdk\Lib\$sdkVersion\um\x64") -join ';'

$out = Join-Path $root 'build'
$gen = Join-Path $out 'gen'
$obj = Join-Path $out 'obj'
New-Item -ItemType Directory -Force -Path $gen, $obj | Out-Null

$fxc = Join-Path $sdk "bin\$sdkVersion\x64\fxc.exe"
$shader = Join-Path $root 'src\shaders\uyvy.hlsl'
foreach ($stage in @(@{Profile = 'vs_5_0'; Entry = 'vs_main'}, @{Profile = 'ps_5_0'; Entry = 'ps_main'}, @{Profile = 'ps_5_0'; Entry = 'ps_preview'})) {
    & $fxc /nologo /O3 /T $stage.Profile /E $stage.Entry /Vn "g_$($stage.Entry)" /Fh (Join-Path $gen "$($stage.Entry).h") $shader | Out-Null
    if ($LASTEXITCODE) { throw "Shader compilation failed: $($stage.Entry)" }
}

# Source commit for the binaries (src\version.h); "-dirty" with uncommitted changes, or when the tree's state
# cannot be read. Without git or outside a checkout it is "unknown" and the build goes on; build-installer.ps1
# refuses to package a binary whose commit it cannot establish.
$commit = 'unknown'
if (Get-Command git -CommandType Application -ErrorAction SilentlyContinue) {
    $ErrorActionPreference = 'Continue' # git's error output must not stop the build before its exit code is read
    try {
        $head = git -C $root rev-parse HEAD 2>$null
        if ($LASTEXITCODE -eq 0 -and "$head" -match '^[0-9a-f]{40}$') {
            $commit = "$head"
            $status = git -C $root status --porcelain 2>$null
            if ($LASTEXITCODE -ne 0 -or $status) { $commit += '-dirty' }
        }
    } finally { $ErrorActionPreference = 'Stop' }
}
Set-Content -Encoding ASCII -Path (Join-Path $gen 'source_commit.h') -Value "#define LINK_SOURCE_COMMIT `"$commit`""

# Application icon (generated) and version information for Link.exe.
& (Join-Path $root 'tools\Make-AppIcon.ps1') -OutFile (Join-Path $gen 'app.ico')
$res = Join-Path $obj 'app.res'
& (Join-Path $sdk "bin\$sdkVersion\x64\rc.exe") /nologo "/I$gen" "/I$(Join-Path $root 'src')" "/fo$res" (Join-Path $root 'src\app.rc')
if ($LASTEXITCODE) { throw 'Resource compilation failed' }

# Engine sources are shared; each executable adds its own entry point (the CLI also its test code).
$sources = Get-ChildItem (Join-Path $root 'src') -Filter *.cpp
$entryPoints = @('cli_main.cpp', 'cli_ui_tests.cpp', 'cli_stress.cpp', 'tray_main.cpp')
$defines = @('/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00',
    '/DWINRT_NO_SOURCE_LOCATION') # C++/WinRT would embed absolute source paths
$clArgs = @('/nologo', '/c', '/std:c++20', '/permissive-', '/EHsc', '/O2', '/MT', '/W4', '/wd4100', '/utf-8', '/Zc:__cplusplus') +
    $defines + @("/I$(Join-Path $root 'src')", "/I$gen", "/I$(Join-Path $root 'third_party\ndi\include')", "/Fo$obj/") + # '/' not '\': a trailing '\' would escape the quote around a path with spaces
    @($sources | ForEach-Object FullName)
& (Join-Path $bin 'cl.exe') @clArgs
if ($LASTEXITCODE) { throw 'Compilation failed' }

$engineObjs = @($sources | Where-Object { $entryPoints -notcontains $_.Name } | ForEach-Object { Join-Path $obj ($_.BaseName + '.obj') })
$libs = @('d3d11.lib', 'dxgi.lib', 'windowsapp.lib', 'ole32.lib', 'oleaut32.lib', 'avrt.lib', 'user32.lib', 'mmdevapi.lib',
    'advapi32.lib', 'shell32.lib', 'gdi32.lib', 'dwmapi.lib', 'd2d1.lib', 'dwrite.lib', 'crypt32.lib', 'wintrust.lib')
$targets = @(
    @{ Exe = 'link-proto.exe'; Entry = @('cli_main.obj', 'cli_ui_tests.obj', 'cli_stress.obj'); Subsystem = 'CONSOLE' }, # engine test harness
    @{ Exe = 'Link.exe'; Entry = @('tray_main.obj', 'app.res'); Subsystem = 'WINDOWS' }                                   # Link
)
foreach ($target in $targets) {
    $linkArgs = @('/nologo', "/OUT:$(Join-Path $out $target.Exe)", "/SUBSYSTEM:$($target.Subsystem)") +
        @($target.Entry | ForEach-Object { Join-Path $obj $_ }) + $engineObjs + $libs
    & (Join-Path $bin 'link.exe') @linkArgs
    if ($LASTEXITCODE) { throw "Link failed: $($target.Exe)" }
}
"Build: Release, MSVC $(Split-Path $vc -Leaf), SDK $sdkVersion, commit $commit"
$targets | ForEach-Object { Get-Item (Join-Path $out $_.Exe) } | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize | Out-String
