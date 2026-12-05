<#
.SYNOPSIS
    Shared paths and pinned tool versions for all project scripts.

.DESCRIPTION
    Dot-source this file. Versions follow the official pico-vscode bundle for SDK 2.3.1
    (data/0.22.0/versionBundles.json). Tools are installed below $ToolsRoot only.
#>

$script:ProjectRoot = Split-Path -Parent $PSScriptRoot
$script:ToolsRoot   = if ($env:PICO_DEV_ROOT) { $env:PICO_DEV_ROOT } else { 'C:\pico-dev' }

$script:Versions = @{
    PicoSdk   = '2.3.1'
    Examples  = 'sdk-2.3.1'
    Picotool  = '2.3.1'
    SdkTools  = 'v2.3.1-0'
    CMake     = '4.3.4'
    Ninja     = '1.13.2'
    ArmGcc    = '15.2.rel1'
}

$script:Paths = @{
    Downloads   = Join-Path $ToolsRoot 'downloads'
    ArmGcc      = Join-Path $ToolsRoot "arm-gnu-toolchain-$($Versions.ArmGcc)"
    CMake       = Join-Path $ToolsRoot "cmake-$($Versions.CMake)"
    Ninja       = Join-Path $ToolsRoot "ninja-$($Versions.Ninja)"
    SdkTools    = Join-Path $ToolsRoot "pico-sdk-tools-$($Versions.PicoSdk)"
    Picotool    = Join-Path $ToolsRoot "picotool-$($Versions.Picotool)"
    PicoSdk     = Join-Path $ToolsRoot 'pico-sdk'
    Examples    = Join-Path $ToolsRoot 'pico-examples'
    References  = Join-Path $ToolsRoot 'ref'
    Venv        = Join-Path $ToolsRoot 'venv'
    Build       = Join-Path $ToolsRoot 'build'
}

# Flash regions (firmware/src/common/flash_layout.h): diagnostic log, config sector.
$script:LogStart  = 0x10200000
$script:LogEnd    = 0x103F0000
$script:CfgSector = 0x103F0000

function Get-ToolPath {
    <#
    .SYNOPSIS
        Returns the absolute path of an installed tool executable or throws if missing.
    .PARAMETER Name
        One of: cmake, ninja, gcc, picotool, python.
    #>
    param([Parameter(Mandatory)][ValidateSet('cmake', 'ninja', 'gcc', 'picotool', 'python')][string]$Name)

    $path = switch ($Name) {
        'cmake'    { Join-Path $Paths.CMake 'bin\cmake.exe' }
        'ninja'    { Join-Path $Paths.Ninja 'ninja.exe' }
        'gcc'      { Join-Path $Paths.ArmGcc 'bin\arm-none-eabi-gcc.exe' }
        'picotool' { Join-Path $Paths.Picotool 'picotool\picotool.exe' }
        'python'   { Join-Path $Paths.Venv 'Scripts\python.exe' }
    }
    if (-not (Test-Path $path)) { throw "Tool '$Name' not found at '$path'. Run scripts\setup.ps1 first." }
    return $path
}

function Set-BuildEnvironment {
    <#
    .SYNOPSIS
        Prepends toolchain directories to PATH and sets PICO_* variables for the current process.
    #>
    $env:PICO_SDK_PATH       = $Paths.PicoSdk
    $env:PICO_TOOLCHAIN_PATH = Join-Path $Paths.ArmGcc 'bin'
    $env:PATH = @(
        (Join-Path $Paths.ArmGcc 'bin'),
        (Join-Path $Paths.CMake 'bin'),
        $Paths.Ninja,
        (Join-Path $Paths.Picotool 'picotool'),
        $env:PATH
    ) -join ';'
}

function Get-WifiPassword {
    <#
    .SYNOPSIS
        Returns the WPA2 password of the diagnostic AP. Generated once and stored outside the
        repository ($ToolsRoot\wifi-ap-password.txt) so it never ends up in git.
    #>
    $file = Join-Path $ToolsRoot 'wifi-ap-password.txt'
    if (-not (Test-Path $file)) {
        $chars = 'abcdefghijkmnpqrstuvwxyz23456789'.ToCharArray()
        $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
        $bytes = New-Object byte[] 12
        $rng.GetBytes($bytes)
        $pw = -join ($bytes | ForEach-Object { $chars[$_ % $chars.Length] })
        Set-Content -Path $file -Value $pw -NoNewline -Encoding ascii
        Write-Host "Generated WLAN AP password in $file"
    }
    $pw = (Get-Content $file -Raw).Trim()
    if ($pw.Length -lt 8 -or $pw.Length -gt 63) { throw "WLAN password in $file must be 8..63 characters." }
    return $pw
}

function Invoke-Native {
    <#
    .SYNOPSIS
        Runs a native executable and throws on non-zero exit code.
    #>
    param([Parameter(Mandatory)][string]$FilePath, [string[]]$ArgumentList = @())
    & $FilePath @ArgumentList
    if ($LASTEXITCODE -ne 0) { throw "'$FilePath $($ArgumentList -join ' ')' failed with exit code $LASTEXITCODE" }
}
