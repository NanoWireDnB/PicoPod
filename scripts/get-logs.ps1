<#
.SYNOPSIS
    Reads the persistent diagnostic log from the Pico and decodes it.

.DESCRIPTION
    Puts the Pico into BOOTSEL (software path or already there), saves the log flash region
    with picotool (works independently of the firmware state), restarts the firmware and
    writes three files into logs\<timestamp>\:
      log.bin          raw region dump
      log.txt          full decoded text (tools\plog.py)
      replay.json      accessory->iPod packets for tools\iapsim.py replay

    The log region is not modified. Fallback if no software path works: hold BOOTSEL while
    plugging in the Pico, then run this script.

.PARAMETER File
    Decode an existing dump (e.g. downloaded via WLAN /log.bin) instead of reading the device.

.PARAMETER NoRestart
    Leave the Pico in BOOTSEL after reading.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\get-logs.ps1
#>
[CmdletBinding()]
param(
    [string]$File,
    [switch]$NoRestart
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'env.ps1')
. (Join-Path $PSScriptRoot 'device.ps1')
# $LogStart/$LogEnd: env.ps1

$outDir = Join-Path $ProjectRoot ("logs\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory $outDir -Force | Out-Null
$bin = Join-Path $outDir 'log.bin'

if ($File) {
    Copy-Item $File $bin
} else {
    Enter-Bootsel
    $picotool = Get-ToolPath picotool
    Invoke-Native $picotool @('save', '-r', ('0x{0:X8}' -f $LogStart), ('0x{0:X8}' -f $LogEnd), $bin)
    if (-not $NoRestart) {
        Invoke-Native $picotool @('reboot')
        $mode = Wait-PicoMode -NotMode 'bootsel' -TimeoutSec 45   # VMware re-attach of the app device took > 15 s
        Write-Host "Device restarted in mode: $mode"
    }
}

$python = Get-ToolPath python
$plog = Join-Path $ProjectRoot 'tools\plog.py'
# Log texts contain phone metadata (e.g. '•'); the pipe default is cp1252 on both sides.
$env:PYTHONIOENCODING = 'utf-8'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
& $python $plog $bin | Set-Content -Path (Join-Path $outDir 'log.txt') -Encoding utf8
if ($LASTEXITCODE -ne 0) { throw 'plog.py failed' }
Invoke-Native $python @($plog, $bin, '--replay', (Join-Path $outDir 'replay.json'))
& $python $plog $bin --summary | Select-String -Pattern '^session|PROBLEM' | ForEach-Object { Write-Host $_.Line }
Write-Host "Logs written to $outDir"
