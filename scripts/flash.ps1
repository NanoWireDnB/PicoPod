<#
.SYNOPSIS
    Flashes a firmware image to the Pico 2 W via picotool or UF2 copy.

.DESCRIPTION
    If the Pico is not in BOOTSEL mode, a software reboot into BOOTSEL is attempted:
      1. picotool reboot -f -u (works for firmware with the SDK USB reset interface, e.g. hello)
      2. tools\picoctl.py bootsel (HID debug command of the iPod firmware)
    The config sector (USB profile, flash log on/off) is always written for the iPod firmware,
    so the flash log is off unless -Log is given. The log area is only touched with -Log.

.PARAMETER Target
    Name of the firmware target (e.g. hello, picopod_diag). Resolved below the build directory.

.PARAMETER File
    Explicit path to a .uf2/.elf file. Overrides Target.

.PARAMETER Method
    picotool (default) or uf2 (copy onto the RP2350 mass storage drive; config is not written).

.PARAMETER NoRun
    Stay in BOOTSEL after loading (picotool method only).

.PARAMETER Preset
    USB profile written to the config sector (e.g. gadget, pctest). Default: gadget.

.PARAMETER Log
    Enable the diagnostic flash log. The current log is saved first (scripts\get-logs.ps1),
    then the log area is erased so the new log starts empty.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\flash.ps1 -Target picopod -Log
#>
[CmdletBinding()]
param(
    [string]$Target = 'picopod',
    [string]$File,
    [ValidateSet('picotool', 'uf2')][string]$Method = 'picotool',
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo', 'MinSizeRel')][string]$BuildType = 'Release',
    [switch]$NoRun,
    [string]$Preset,
    [switch]$Log
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'env.ps1')
. (Join-Path $PSScriptRoot 'device.ps1')

if (-not $File) {
    $File = Join-Path $Paths.Build "$($BuildType.ToLower())\apps\$Target\$Target.uf2"
}
if (-not (Test-Path $File)) { throw "Firmware image '$File' not found. Build it first." }
$writeConfig = $Method -eq 'picotool' -and $Target -ne 'hello'
if (-not $Preset) { $Preset = 'gadget' }
if ($Log -and -not $writeConfig) { throw '-Log requires the picotool method and an iPod firmware target.' }
Write-Host "Image: $File"

if ($Log) {
    # Keep the existing log before erasing (logs are never discarded unsaved).
    & (Join-Path $PSScriptRoot 'get-logs.ps1') -NoRestart
}

Enter-Bootsel

if ($Method -eq 'picotool') {
    $picotool = Get-ToolPath picotool
    if ($Log) {
        Invoke-Native $picotool @('erase', '-r', ('0x{0:X8}' -f $LogStart), ('0x{0:X8}' -f $LogEnd))
    }
    Invoke-Native $picotool @('load', '-v', $File)
    if ($writeConfig) {
        $cfgBin = Join-Path $Paths.Build "config-$Preset.bin"
        $cfgArgs = @((Join-Path $ProjectRoot 'tools\picoctl.py'), 'config-bin', '--preset', $Preset, '--out', $cfgBin)
        if ($Log) { $cfgArgs += '--log' }
        Invoke-Native (Get-ToolPath python) $cfgArgs
        Invoke-Native $picotool @('load', '-v', '-o', ('0x{0:X8}' -f $CfgSector), $cfgBin)
    }
    if (-not $NoRun) { Invoke-Native $picotool @('reboot') }
} else {
    $drive = Wait-BootselDrive -TimeoutSec 15
    Write-Host "Copying to $drive"
    Copy-Item $File "$drive\" -Force
}

if (-not $NoRun) {
    $mode = Wait-PicoMode -NotMode 'bootsel' -TimeoutSec 45   # VMware re-attach of the app device took > 15 s
    Write-Host "Device now in mode: $mode"
}
