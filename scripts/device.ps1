<#
.SYNOPSIS
    Helpers to detect the Pico's USB mode and switch it into BOOTSEL. Dot-source after env.ps1.
#>

# VID/PID -> mode. Apple VID 05AC covers all iPod emulation profiles.
$script:PicoModes = @(
    @{ Mode = 'bootsel'; Pattern = '^USB\\VID_2E8A&PID_000F\\' },
    @{ Mode = 'stdio';   Pattern = '^USB\\VID_2E8A&PID_0009\\' },
    @{ Mode = 'ipod';    Pattern = '^USB\\VID_05AC&PID_[0-9A-F]{4}\\' }
)

function Get-PicoMode {
    <#
    .SYNOPSIS
        Returns 'bootsel', 'stdio', 'ipod' or 'absent' based on present USB devices.
    #>
    $ids = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_*' } |
             ForEach-Object InstanceId)
    foreach ($m in $PicoModes) {
        if ($ids | Where-Object { $_ -match $m.Pattern }) { return $m.Mode }
    }
    return 'absent'
}

function Wait-PicoMode {
    <#
    .SYNOPSIS
        Waits until the Pico is in (or, with -NotMode, leaves) the given mode. Returns the mode.
    #>
    param([string]$Mode, [string]$NotMode, [int]$TimeoutSec = 15)
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    do {
        $cur = Get-PicoMode
        if ($Mode -and $cur -eq $Mode) { return $cur }
        if ($NotMode -and $cur -ne $NotMode -and $cur -ne 'absent') { return $cur }
        Start-Sleep -Milliseconds 300
    } while ((Get-Date) -lt $deadline)
    throw "Timeout after $TimeoutSec s waiting for Pico mode (wanted '$Mode', not '$NotMode', current '$cur')."
}

function Wait-BootselDrive {
    <#
    .SYNOPSIS
        Waits for the RP2350 UF2 mass storage volume and returns its drive root (e.g. 'E:').
    #>
    param([int]$TimeoutSec = 15)
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    do {
        $vol = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -eq 'RP2350' -and $_.DriveLetter }
        if ($vol) { return "$($vol.DriveLetter):" }
        Start-Sleep -Milliseconds 300
    } while ((Get-Date) -lt $deadline)
    throw "RP2350 UF2 drive did not appear within $TimeoutSec s."
}

function Invoke-IpodBootsel {
    <#
    .SYNOPSIS
        Requests BOOTSEL from the running iPod firmware using the debug path Windows allows:
        1. iAP debug packet over HID (iPod config #1 and HID bound to the Windows HID driver)
        2. sampling rate sequence 8000/11025/8000 Hz on the iPod audio interface (WASAPI exclusive)
        3. three "Eject" requests on the empty mass storage drive (MSC config #1 profiles)
    #>
    $python = Get-ToolPath python
    $tools = Join-Path $ProjectRoot 'tools'
    $hid = & $python (Join-Path $tools 'picoctl.py') list 2>$null
    if ($hid -match 'usage_page=0xFF00') {
        Write-Host 'BOOTSEL via HID debug packet'
        Invoke-Native $python @((Join-Path $tools 'picoctl.py'), 'bootsel')
        return
    }
    $audio = Get-CimInstance Win32_PnPEntity | Where-Object { $_.PNPClass -eq 'AudioEndpoint' -and $_.Name -match 'iPod|iPhone' }
    if ($audio) {
        Write-Host 'BOOTSEL via audio sampling rate sequence'
        Push-Location $tools
        try { Invoke-Native $python @('audiotest.py', 'bootsel') } finally { Pop-Location }
        return
    }
    $drives = @(Get-CimInstance Win32_LogicalDisk -Filter 'DriveType=2' | Where-Object { -not $_.Size })
    if ($drives.Count -eq 1) {
        Write-Host "BOOTSEL via 3x eject of empty drive $($drives[0].DeviceID)"
        $shell = New-Object -ComObject Shell.Application
        for ($i = 0; $i -lt 3; $i++) {
            $item = $shell.Namespace(17).ParseName($drives[0].DeviceID)
            if ($item) { $item.InvokeVerb('Eject') }
            Start-Sleep -Milliseconds 800
        }
        return
    }
    throw 'No software BOOTSEL path available. Hold BOOTSEL while plugging in the Pico.'
}

function Enter-Bootsel {
    <#
    .SYNOPSIS
        Brings the Pico into BOOTSEL mode via software. Throws if this is not possible.
    #>
    $mode = Get-PicoMode
    Write-Host "Current Pico mode: $mode"
    switch ($mode) {
        'bootsel' { return }
        'stdio' {
            # SDK reset interface (pico_stdio_usb) is supported by picotool.
            Invoke-Native (Get-ToolPath picotool) @('reboot', '-f', '-u')
        }
        'ipod' { Invoke-IpodBootsel }
        'absent' { throw 'Pico not found on USB. Check VMware USB passthrough or press BOOTSEL while plugging in.' }
    }
    Wait-PicoMode -Mode 'bootsel' -TimeoutSec 45 | Out-Null   # VMware re-attach after MSC eject took > 15 s
    Write-Host 'Pico is in BOOTSEL mode.'
}
