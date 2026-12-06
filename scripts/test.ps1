<#
.SYNOPSIS
    Automated tests: host unit tests, build, flash, iAP scenarios over USB HID, USB audio capture,
    log readout check and optional replay of recorded car sessions.

.DESCRIPTION
    Test levels (see README "Tests"):
      host      tools\test_hostlib.py (framing, log decoder; no hardware)
      iap       tools\iapsim.py test  (PC acts as head unit over the real USB HID interface)
      audio     tools\audiotest.py    (UAC1 capture of the test tone via WASAPI exclusive)
      load      tools\audiotest.py load (60 s tone while polling like the PA68L0 -> flash log writes)
      log       get-logs.ps1 + check for corrupt records, iAP traffic and missed ISO frames
                (plog.py --iso-check; the PC capture itself cannot see missed packets)
      replay    tools\iapsim.py replay <json> (recorded car traffic as regression input)
    The Pico is flashed with preset 'pctest' (iPod configuration #1, PID 0x1261) because Windows
    always selects configuration #1 and a third-party driver claims iPhone PIDs.

.PARAMETER SkipBuild
.PARAMETER SkipFlash
.PARAMETER Replay
    Replay file(s) exported by get-logs.ps1 (replay.json).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\test.ps1
#>
[CmdletBinding()]
param(
    [switch]$SkipBuild,
    [switch]$SkipFlash,
    [string[]]$Replay
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'env.ps1')
. (Join-Path $PSScriptRoot 'device.ps1')

$python = Get-ToolPath python
$tools = Join-Path $ProjectRoot 'tools'
$results = [ordered]@{}

function Write-Summary {
    Write-Host "`n=== Summary"
    $results.GetEnumerator() | ForEach-Object { Write-Host ("{0,-6} {1}" -f $_.Value, $_.Key) }
}

# -Required: the following steps depend on this one. A failed build would otherwise flash and test the old image.
function Invoke-Step {
    param([string]$Name, [scriptblock]$Body, [switch]$Required)
    Write-Host "`n=== $Name" -ForegroundColor Cyan
    try {
        & $Body
        $results[$Name] = 'PASS'
    } catch {
        Write-Host $_ -ForegroundColor Red
        $results[$Name] = 'FAIL'
        if ($Required) {
            Write-Summary
            Write-Host "Aborted: '$Name' failed." -ForegroundColor Red
            exit 1
        }
    }
}

function Invoke-Tool {
    param([string[]]$ArgumentList)
    Push-Location $tools
    try { Invoke-Native $python $ArgumentList } finally { Pop-Location }
}

Invoke-Step 'host unit tests' { Invoke-Tool @('-m', 'unittest', 'test_hostlib') }

if (-not $SkipBuild) {
    Invoke-Step 'build' -Required { & (Join-Path $PSScriptRoot 'build.ps1') -Target picopod_diag }
}
if (-not $SkipFlash) {
    Invoke-Step 'flash (preset pctest)' -Required {
        & (Join-Path $PSScriptRoot 'flash.ps1') -Target picopod_diag -Preset pctest -Log
        Start-Sleep -Seconds 3
    }
}

Invoke-Step 'iAP scenarios via USB HID' { Invoke-Tool @('iapsim.py', 'test') }
Invoke-Step 'USB audio 44.1 kHz' { Invoke-Tool @('audiotest.py', 'tone', '--rate', '44100', '--seconds', '5') }
Invoke-Step 'USB audio 48 kHz' { Invoke-Tool @('audiotest.py', 'tone', '--rate', '48000', '--seconds', '3') }
Invoke-Step 'USB audio under log load (60 s)' { Invoke-Tool @('audiotest.py', 'load', '--seconds', '60') }

foreach ($r in $Replay) {
    Invoke-Step "replay $r" { Invoke-Tool @('iapsim.py', 'replay', $r) }
}

Invoke-Step 'log readout' {
    & (Join-Path $PSScriptRoot 'get-logs.ps1') | Out-Host
    $dir = Get-ChildItem (Join-Path $ProjectRoot 'logs') -Directory | Sort-Object Name | Select-Object -Last 1
    $summary = & $python (Join-Path $tools 'plog.py') (Join-Path $dir.FullName 'log.bin') --summary |
               Select-String '^session' | Select-Object -Last 1
    Write-Host $summary
    if ($summary -notmatch 'problems=0') { throw 'last session has corrupt records' }
    if ($summary -notmatch 'iap_rx=[1-9]') { throw 'no iAP traffic logged in last session' }
    & $python (Join-Path $tools 'plog.py') (Join-Path $dir.FullName 'log.bin') --iso-check | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'missed ISO frames outside stream starts (or too few ISO stats)' }
}

Write-Summary
if ($results.Values -contains 'FAIL') { exit 1 }
