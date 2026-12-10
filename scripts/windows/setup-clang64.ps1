<#
.SYNOPSIS
    Installs a self-contained MSYS2 CLANG64 toolchain for building Azahar on Windows.

.DESCRIPTION
    Downloads the official MSYS2 base self-extracting archive (no interactive installer
    and no admin privileges required), updates pacman, and installs Clang/LLD, CMake,
    Ninja, ccache, pkgconf, Qt 6, and FFmpeg for the CLANG64 environment.

    Safe to re-run on an existing MSYS2 installation to update/verify packages, and
    portable across any Windows 10/11 PC (e.g. desktop, legion5-edg, torrent-edg).

.EXAMPLE
    .\scripts\windows\setup-clang64.ps1
    .\scripts\windows\setup-clang64.ps1 -MsysDir D:\msys64
#>
[CmdletBinding()]
param(
    [string]$MsysDir = 'C:\msys64',
    [switch]$SkipUpdate
)

$ErrorActionPreference = 'Stop'

function Invoke-MsysBash {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Command
    )
    $bash = Join-Path $MsysDir 'usr\bin\bash.exe'
    & $bash -lc $Command | Out-Host
    return $LASTEXITCODE
}

$MsysDir = [System.IO.Path]::GetFullPath($MsysDir)
$bashExe = Join-Path $MsysDir 'usr\bin\bash.exe'

if (-not (Test-Path -LiteralPath $bashExe)) {
    Write-Host "==> MSYS2 not found at $MsysDir. Downloading latest msys2-base-x86_64 archive..." -ForegroundColor Cyan

    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $release = Invoke-RestMethod -Uri 'https://api.github.com/repos/msys2/msys2-installer/releases/latest' `
        -Headers @{ 'User-Agent' = 'azahar-clang64-setup' }
    $asset = $release.assets | Where-Object { $_.name -match '^msys2-base-x86_64-.*\.sfx\.exe$' } | Select-Object -First 1
    if (-not $asset) {
        throw 'Could not locate msys2-base-x86_64-*.sfx.exe in the latest MSYS2 GitHub release.'
    }

    $sfxPath = Join-Path $env:TEMP $asset.name
    if (-not (Test-Path -LiteralPath $sfxPath)) {
        Write-Host "    Downloading $($asset.name) ($([math]::Round($asset.size / 1MB, 1)) MB)..."
        & curl.exe -fSLsS $asset.browser_download_url -o $sfxPath
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to download $($asset.browser_download_url)"
        }
    } else {
        Write-Host "    Reusing cached installer at $sfxPath"
    }

    $parentDir = Split-Path -Parent $MsysDir
    $leafName = Split-Path -Leaf $MsysDir
    if (-not (Test-Path -LiteralPath $parentDir)) {
        New-Item -ItemType Directory -Path $parentDir -Force | Out-Null
    }

    # The SFX archive always extracts a top-level "msys64" directory.
    if ($leafName -ieq 'msys64') {
        $extractRoot = $parentDir
    } else {
        $extractRoot = Join-Path $env:TEMP ("msys2-extract-" + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Path $extractRoot -Force | Out-Null
    }

    Write-Host "==> Extracting MSYS2 into $MsysDir..." -ForegroundColor Cyan
    & $sfxPath -y "-o$extractRoot"
    if ($LASTEXITCODE -ne 0) {
        throw "MSYS2 extraction failed with exit code $LASTEXITCODE"
    }

    if ($leafName -ine 'msys64') {
        Move-Item -LiteralPath (Join-Path $extractRoot 'msys64') -Destination $MsysDir
        Remove-Item -LiteralPath $extractRoot -Recurse -Force -ErrorAction SilentlyContinue
    }

    # First-run initialization creates /etc/profile files and pacman keyring.
    Write-Host '==> Initializing MSYS2 environment (first run)...' -ForegroundColor Cyan
    [void](Invoke-MsysBash 'exit 0')
} else {
    Write-Host "==> Found existing MSYS2 at $MsysDir" -ForegroundColor Green
}

if (-not $SkipUpdate) {
    Write-Host '==> Updating MSYS2 core packages (pass 1)...' -ForegroundColor Cyan
    # Pass 1 may restart msys2 runtime and return a non-zero exit code; pass 2 completes sync.
    [void](Invoke-MsysBash 'pacman -Syu --noconfirm')

    Write-Host '==> Completing MSYS2 package update (pass 2)...' -ForegroundColor Cyan
    $code = Invoke-MsysBash 'pacman -Su --noconfirm'
    if ($code -ne 0) {
        throw "pacman -Su failed with exit code $code"
    }
}

$packages = @(
    'mingw-w64-clang-x86_64-toolchain'
    'mingw-w64-clang-x86_64-cmake'
    'mingw-w64-clang-x86_64-ninja'
    'mingw-w64-clang-x86_64-ccache'
    'mingw-w64-clang-x86_64-pkgconf'
    'mingw-w64-clang-x86_64-qt6-base'
    'mingw-w64-clang-x86_64-qt6-multimedia'
    'mingw-w64-clang-x86_64-qt6-tools'
    'mingw-w64-clang-x86_64-qt6-translations'
    'mingw-w64-clang-x86_64-openssl'
    'mingw-w64-clang-x86_64-ffmpeg'
)

$pkgList = $packages -join ' '
Write-Host "==> Installing CLANG64 toolchain, Qt 6, CMake, Ninja, ccache, and FFmpeg..." -ForegroundColor Cyan
$code = Invoke-MsysBash "pacman -S --needed --noconfirm $pkgList"
if ($code -ne 0) {
    throw "pacman package install failed with exit code $code"
}

Write-Host '==> Verifying installed tools:' -ForegroundColor Green
$env:MSYSTEM = 'CLANG64'
$env:CHERE_INVOKING = '1'
[void](Invoke-MsysBash 'export PATH="/clang64/bin:$PATH" PKG_CONFIG_PATH="/clang64/lib/pkgconfig"; clang++ --version | head -n1; cmake --version | head -n1; ninja --version; ccache --version | head -n1; qmake6 --version | tail -n1; echo "libavutil: $(pkg-config --modversion libavutil 2>/dev/null || echo none)"')

Write-Host ''
Write-Host 'Setup complete! Next, build Azahar with:' -ForegroundColor Green
Write-Host "    .\scripts\windows\build-clang64.ps1 -MsysDir `"$MsysDir`"" -ForegroundColor Yellow
