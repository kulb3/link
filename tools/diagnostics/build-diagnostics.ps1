# Builds build\diagnostics\Link-Diagnostics.exe: the portable, one-click diagnostic collector
# for capture-border reports (tools\diagnostics). Separate from Link: it shares no code with
# Link.exe, needs no installer, no administrator rights and no runtime (static CRT).
# Same toolchain discovery as build.ps1 (tools\Find-Toolchain.ps1).
$ErrorActionPreference = 'Stop'
$root = Split-Path (Split-Path $PSScriptRoot)
. (Join-Path $root 'tools\Find-Toolchain.ps1')
$vc = Find-Msvc
$bin = Join-Path $vc 'bin\Hostx64\x64'
$sdkInfo = Find-WindowsSdk
$sdk = $sdkInfo.Root
$sdkVersion = $sdkInfo.Version
$sdkInclude = Join-Path $sdk "Include\$sdkVersion"
$env:PATH = "$bin;$sdk\bin\$sdkVersion\x64;$env:PATH" # the linker runs rc.exe to embed the manifest
$env:INCLUDE = @("$vc\include", "$sdkInclude\ucrt", "$sdkInclude\shared", "$sdkInclude\um", "$sdkInclude\winrt", "$sdkInclude\cppwinrt") -join ';'
$env:LIB = @("$vc\lib\x64", "$sdk\Lib\$sdkVersion\ucrt\x64", "$sdk\Lib\$sdkVersion\um\x64") -join ';'

$out = Join-Path $root 'build\diagnostics'
$gen = Join-Path $out 'gen'
$obj = Join-Path $out 'obj'
New-Item -ItemType Directory -Force -Path $gen, $obj | Out-Null

& (Join-Path $root 'tools\Make-AppIcon.ps1') -OutFile (Join-Path $gen 'app.ico')
$res = Join-Path $obj 'diag.res'
& (Join-Path $sdk "bin\$sdkVersion\x64\rc.exe") /nologo "/I$gen" "/fo$res" (Join-Path $PSScriptRoot 'diag.rc')
if ($LASTEXITCODE) { throw 'Resource compilation failed' }

$sources = Get-ChildItem $PSScriptRoot -Filter *.cpp
$clArgs = @('/nologo', '/c', '/std:c++20', '/permissive-', '/EHsc', '/O2', '/MT', '/W4', '/wd4100', '/utf-8', '/Zc:__cplusplus',
    '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DWINRT_NO_SOURCE_LOCATION', "/Fo$obj/") +
    @($sources | ForEach-Object FullName)
& (Join-Path $bin 'cl.exe') @clArgs
if ($LASTEXITCODE) { throw 'Compilation failed' }

$exe = Join-Path $out 'Link-Diagnostics.exe'
# Testers run this tool from Downloads, where a site can drop a DLL next to it. Static imports resolve from
# System32 only (DEPENDENTLOADFLAG 0x800 = LOAD_LIBRARY_SEARCH_SYSTEM32); version.dll and dxgi.dll (not
# KnownDLLs) are delay-loaded after wWinMain has restricted the DLL search to System32.
$linkArgs = @('/nologo', "/OUT:$exe", '/SUBSYSTEM:WINDOWS', '/MANIFEST:EMBED', "/MANIFESTUAC:level='asInvoker' uiAccess='false'",
    '/DEPENDENTLOADFLAG:0x800', '/DELAYLOAD:version.dll', '/DELAYLOAD:dxgi.dll',
    "/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'",
    $res) + @($sources | ForEach-Object { Join-Path $obj ($_.BaseName + '.obj') }) +
    @('user32.lib', 'gdi32.lib', 'shell32.lib', 'ole32.lib', 'advapi32.lib', 'dxgi.lib', 'shcore.lib', 'version.lib', 'windowsapp.lib',
      'delayimp.lib')
& (Join-Path $bin 'link.exe') @linkArgs
if ($LASTEXITCODE) { throw 'Link failed' }
Get-Item $exe | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize | Out-String
