<#
.SYNOPSIS
    Installs the development environment (toolchain, SDK, references, Python venv) below C:\pico-dev.

.DESCRIPTION
    Idempotent: components already present are skipped. Nothing is installed system-wide,
    no drivers are changed and PATH is only modified for child processes of the scripts.

.PARAMETER SkipReferences
    Do not clone the reference implementations (ipod-gadget, ipod, bt2iap, rockbox/apps/iap).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\setup.ps1
#>
[CmdletBinding()]
param([switch]$SkipReferences)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is very slow with progress bar
. (Join-Path $PSScriptRoot 'env.ps1')

$tar = Join-Path $env:SystemRoot 'System32\tar.exe'

function Install-Archive {
    <#
    .SYNOPSIS
        Downloads a zip and extracts it to Destination unless Destination exists.
    .PARAMETER StripSingleTopDir
        If the archive contains exactly one top-level directory, its content becomes Destination.
    #>
    param(
        [Parameter(Mandatory)][string]$Url,
        [Parameter(Mandatory)][string]$Destination,
        [switch]$StripSingleTopDir
    )
    if (Test-Path $Destination) { Write-Host "[skip] $Destination"; return }

    $file = Join-Path $Paths.Downloads ([IO.Path]::GetFileName(([uri]$Url).LocalPath))
    if (-not (Test-Path $file)) {
        Write-Host "[download] $Url"
        Invoke-WebRequest -Uri $Url -OutFile "$file.part" -UseBasicParsing
        Move-Item "$file.part" $file
    }

    $tmp = "$Destination.tmp"
    if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
    New-Item -ItemType Directory $tmp | Out-Null
    Write-Host "[extract] $file"
    Invoke-Native $tar @('-xf', $file, '-C', $tmp)

    $entries = @(Get-ChildItem $tmp -Force | Where-Object Name -ne '.keep')
    if ($StripSingleTopDir -and $entries.Count -eq 1 -and $entries[0].PSIsContainer) {
        Move-Item $entries[0].FullName $Destination
        Remove-Item $tmp -Recurse -Force
    } else {
        Move-Item $tmp $Destination
    }
}

function Install-GitRepo {
    <#
    .SYNOPSIS
        Shallow-clones a git repository at a given ref unless Destination exists.
    #>
    param(
        [Parameter(Mandatory)][string]$Url,
        [Parameter(Mandatory)][string]$Destination,
        [string]$Ref,
        [switch]$Submodules,
        [string[]]$SparsePaths
    )
    if (Test-Path $Destination) { Write-Host "[skip] $Destination"; return }
    Write-Host "[clone] $Url $Ref"
    $gitArgs = @('-c', 'core.longpaths=true', 'clone', '--depth', '1')
    if ($Ref) { $gitArgs += @('--branch', $Ref) }
    if ($Submodules) { $gitArgs += @('--recurse-submodules', '--shallow-submodules') }
    if ($SparsePaths) { $gitArgs += @('--filter=blob:none', '--sparse') }
    Invoke-Native git ($gitArgs + @($Url, $Destination))
    if ($SparsePaths) {
        Invoke-Native git (@('-C', $Destination, 'sparse-checkout', 'set') + $SparsePaths)
    }
}

foreach ($dir in @($ToolsRoot, $Paths.Downloads, $Paths.References, $Paths.Build)) {
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory $dir | Out-Null }
}

# --- Toolchain -------------------------------------------------------------------------------
Install-Archive -StripSingleTopDir -Destination $Paths.ArmGcc `
    -Url "https://armkeil.blob.core.windows.net/developer/files/downloads/gnu/$($Versions.ArmGcc)/binrel/arm-gnu-toolchain-$($Versions.ArmGcc)-mingw-w64-x86_64-arm-none-eabi.zip"
Install-Archive -StripSingleTopDir -Destination $Paths.CMake `
    -Url "https://github.com/Kitware/CMake/releases/download/v$($Versions.CMake)/cmake-$($Versions.CMake)-windows-x86_64.zip"
Install-Archive -Destination $Paths.Ninja `
    -Url "https://github.com/ninja-build/ninja/releases/download/v$($Versions.Ninja)/ninja-win.zip"
Install-Archive -Destination $Paths.Picotool `
    -Url "https://github.com/raspberrypi/pico-sdk-tools/releases/download/$($Versions.SdkTools)/picotool-$($Versions.Picotool)-x64-win.zip"
Install-Archive -Destination $Paths.SdkTools `
    -Url "https://github.com/raspberrypi/pico-sdk-tools/releases/download/$($Versions.SdkTools)/pico-sdk-tools-$($Versions.PicoSdk)-x64-win.zip"

# --- SDK (includes TinyUSB, BTstack, cyw43-driver, lwIP, mbedtls as submodules) ---------------
Install-GitRepo -Url 'https://github.com/raspberrypi/pico-sdk.git' -Ref $Versions.PicoSdk -Submodules -Destination $Paths.PicoSdk
Install-GitRepo -Url 'https://github.com/raspberrypi/pico-examples.git' -Ref $Versions.Examples -Destination $Paths.Examples

# --- Reference implementations (read-only, not part of the build) ----------------------------
if (-not $SkipReferences) {
    Install-GitRepo -Url 'https://github.com/oandrew/ipod-gadget.git' -Destination (Join-Path $Paths.References 'ipod-gadget')
    Install-GitRepo -Url 'https://github.com/oandrew/ipod.git'        -Destination (Join-Path $Paths.References 'ipod')
    Install-GitRepo -Url 'https://github.com/twinn1013/bt2iap.git'    -Destination (Join-Path $Paths.References 'bt2iap')
    Install-GitRepo -Url 'https://github.com/Rockbox/rockbox.git'     -Destination (Join-Path $Paths.References 'rockbox') `
        -SparsePaths @('apps/iap', 'firmware/usbstack')
}

# --- Python venv for host tools --------------------------------------------------------------
if (-not (Test-Path $Paths.Venv)) {
    Write-Host '[venv] creating'
    Invoke-Native py @('-3', '-m', 'venv', $Paths.Venv)
}
$python = Get-ToolPath python
Invoke-Native $python @('-m', 'pip', 'install', '--quiet', '--disable-pip-version-check', '-r', (Join-Path $ProjectRoot 'tools\requirements.txt'))

# --- Verification ----------------------------------------------------------------------------
Write-Host ''
Write-Host '== Installed versions =='
Invoke-Native (Get-ToolPath gcc) @('--version') | Select-Object -First 1
Invoke-Native (Get-ToolPath cmake) @('--version') | Select-Object -First 1
Write-Host "ninja $(& (Get-ToolPath ninja) --version)"
Invoke-Native (Get-ToolPath picotool) @('version')
Invoke-Native $python @('--version')
Write-Host "pico-sdk $(git -C $Paths.PicoSdk describe --tags)"
Write-Host 'Setup complete.'
