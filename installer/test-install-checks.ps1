# Tests the all-users check (installer\install-checks.iss) in Inno Setup's own script engine: compiles
# test-install-checks.iss into build\install-checks-test and runs it. That Setup only evaluates the cases and exits
# before its wizard: nothing is installed or registered. Exit code = number of failures.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$iscc = @($env:LINK_ISCC, "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
    "$env:ProgramFiles\Inno Setup 6\ISCC.exe") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $iscc) { 'FAIL install checks: Inno Setup 6 (ISCC.exe) not found; set LINK_ISCC'; exit 1 }

$out = Join-Path $root 'build\install-checks-test'
New-Item -ItemType Directory -Force $out | Out-Null
$result = Join-Path $out 'result.txt'
if (Test-Path $result) { Remove-Item -LiteralPath $result }
& $iscc /Q "/O$out" (Join-Path $PSScriptRoot 'test-install-checks.iss') | Out-Host
if ($LASTEXITCODE) { 'FAIL install checks: test-install-checks.iss does not compile'; exit 1 }
$setup = Join-Path $out 'link-install-checks-test.exe'
Start-Process -FilePath $setup -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', "/result=`"$result`"") -Wait | Out-Null
if (-not (Test-Path $result)) { 'FAIL install checks: the test Setup wrote no result'; exit 1 }

$lines = @(Get-Content -LiteralPath $result | Where-Object { $_ })
$lines
$failed = @($lines | Where-Object { $_ -notlike 'PASS *' }).Count
if ($lines.Count -ne 4) { "FAIL install checks: expected 4 results, got $($lines.Count)"; $failed++ }
"$failed failure(s)"
exit $failed
