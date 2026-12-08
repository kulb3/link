# Tests build\diagnostics\Link-Diagnostics.exe: its --selftest checks, then reads the ZIP it
# wrote with .NET's own ZIP reader and compares every entry byte for byte. Also checks that the
# executable needs no runtime DLLs beyond Windows itself and never asks for administrator rights.
$ErrorActionPreference = 'Stop'
$root = Split-Path (Split-Path $PSScriptRoot)
$exe = Join-Path $root 'build\diagnostics\Link-Diagnostics.exe'
$work = Join-Path ([IO.Path]::GetTempPath()) ('link-diagnostics-test-' + [guid]::NewGuid().ToString('N'))
$failed = 0
function Check($ok, $name) { if ($ok) { "PASS $name" } else { "FAIL $name"; $script:failed++ } }

try {
    $process = Start-Process -FilePath $exe -ArgumentList @('--selftest', "`"$work`"") -Wait -PassThru
    $results = Get-Content -Encoding UTF8 (Join-Path $work 'selftest.txt')
    $results | Where-Object { $_ -match '^(PASS|FAIL)' }
    $failed += @($results | Where-Object { $_ -like 'FAIL*' }).Count
    Check ($process.ExitCode -eq 0) 'selftest exit code 0'

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead((Join-Path $work 'selftest.zip'))
    try {
        $names = @($results | Where-Object { $_ -like 'ENTRY *' } | ForEach-Object { ($_ -split ' ', 3)[2] })
        Check ($zip.Entries.Count -eq $names.Count) ".NET reads all $($names.Count) ZIP entries"
        for ($i = 0; $i -lt $names.Count; $i++) {
            $entry = $zip.GetEntry($names[$i])
            $expected = [IO.File]::ReadAllBytes((Join-Path $work "expected-$i.bin"))
            $stream = $entry.Open(); $buffer = New-Object IO.MemoryStream; $stream.CopyTo($buffer); $stream.Dispose()
            $actual = $buffer.ToArray()
            $same = $actual.Length -eq $expected.Length -and [Linq.Enumerable]::SequenceEqual([byte[]]$actual, [byte[]]$expected)
            Check ($entry -and $same) "ZIP entry '$($names[$i])' inflates to the original ($($expected.Length) bytes, $($entry.CompressedLength) compressed)"
        }
    } finally { $zip.Dispose() }

    . (Join-Path (Split-Path (Split-Path $PSScriptRoot)) 'tools\Find-Toolchain.ps1')
    $vc = Find-Msvc
    $dependents = & (Join-Path $vc 'bin\Hostx64\x64\dumpbin.exe') /nologo /dependents $exe | Where-Object { $_ -match '\.dll' } | ForEach-Object { $_.Trim().ToLowerInvariant() }
    $nonSystem = @($dependents | Where-Object { $_ -match '^(vcruntime|msvcp|ucrtbase)' })
    Check ($nonSystem.Count -eq 0) "no Visual C++ runtime DLLs needed (imports: $($dependents -join ', '))"
    $loadConfig = & (Join-Path $vc 'bin\Hostx64\x64\dumpbin.exe') /nologo /loadconfig $exe | Out-String
    Check ($loadConfig -match '800 Dependent Load Flag') 'DLL search: static imports resolve from System32 only (DependentLoadFlags 0x800)'

    # DLL planting: testers run the tool from Downloads. Run a copy next to planted copies of the DLLs it
    # uses (valid copies, so a wrong load shows as a failed check rather than a crash or error dialog).
    $plant = Join-Path ([IO.Path]::GetTempPath()) ('link-diagnostics-plant-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory $plant | Out-Null
    try {
        Copy-Item $exe $plant
        foreach ($dll in 'version.dll', 'dxgi.dll') { Copy-Item (Join-Path $env:SystemRoot "System32\$dll") $plant }
        $plantWork = Join-Path $plant 'work'
        $planted = Start-Process -FilePath (Join-Path $plant (Split-Path $exe -Leaf)) -ArgumentList @('--selftest', "`"$plantWork`"") -Wait -PassThru
        $plantedResults = @(Get-Content -Encoding UTF8 (Join-Path $plantWork 'selftest.txt') -ErrorAction SilentlyContinue)
        Check ($planted.ExitCode -eq 0 -and ($plantedResults -match '^PASS DLL search:').Count -eq 1) 'DLL planting: DLLs planted next to the tool are ignored'
    } finally { Remove-Item -Recurse -Force $plant -ErrorAction SilentlyContinue }

    $bytes = [IO.File]::ReadAllBytes($exe); $text = [Text.Encoding]::ASCII.GetString($bytes)
    Check ($text.Contains("level='asInvoker'") -and -not $text.Contains('requireAdministrator')) 'manifest: runs without administrator rights'
} finally {
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
"$failed failure(s)"
exit $failed
