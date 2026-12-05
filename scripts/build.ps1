<#
.SYNOPSIS
    Configures (if needed) and builds the firmware with CMake/Ninja.

.PARAMETER Target
    CMake target to build (e.g. hello, picopod_diag). Default: all targets.

.PARAMETER BuildType
    CMake build type. Default: Release.

.PARAMETER Clean
    Delete the build directory before configuring.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\build.ps1 -Target hello
#>
[CmdletBinding()]
param(
    [string]$Target = 'all',
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo', 'MinSizeRel')][string]$BuildType = 'Release',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'env.ps1')
Set-BuildEnvironment

$buildDir = Join-Path $Paths.Build $BuildType.ToLower()
if ($Clean -and (Test-Path $buildDir)) { Remove-Item $buildDir -Recurse -Force }

$wifiPassword = Get-WifiPassword

if (-not (Test-Path (Join-Path $buildDir 'build.ninja'))) {
    Invoke-Native (Get-ToolPath cmake) @(
        '-S', (Join-Path $ProjectRoot 'firmware'), '-B', $buildDir, '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=$BuildType",
        '-DPICO_BOARD=pico2_w',
        "-DPICO_SDK_PATH=$($Paths.PicoSdk)",
        "-Dpicotool_DIR=$(Join-Path $Paths.Picotool 'picotool')",
        "-Dpioasm_DIR=$(Join-Path $Paths.SdkTools 'pioasm')",
        "-DWIFI_AP_PASSWORD=$wifiPassword"
    )
}

Invoke-Native (Get-ToolPath cmake) @('--build', $buildDir, '--target', $Target)

Get-ChildItem $buildDir -Recurse -Filter *.uf2 |
    Where-Object { $_.FullName -notmatch '\\_deps\\|CMakeFiles' } |
    Select-Object Name, Length, LastWriteTime, FullName | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
