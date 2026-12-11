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
    'mingw-w64-clang-x86_64-vulkan-headers'
    'mingw-w64-clang-x86_64-vulkan-loader'
    'mingw-w64-clang-x86_64-glslang'
    'mingw-w64-clang-x86_64-spirv-tools'
    'mingw-w64-clang-x86_64-ffmpeg'
)

$pkgList = $packages -join ' '
Write-Host "==> Installing CLANG64 toolchain, Qt 6, CMake, Ninja, ccache, and FFmpeg..." -ForegroundColor Cyan
$code = Invoke-MsysBash "pacman -S --needed --noconfirm $pkgList"
if ($code -ne 0) {
    throw "pacman package install failed with exit code $code"
}

# Build and install Tencent ncnn (shared library with Vulkan compute support) into CLANG64 if not yet present.
# Using NCNN_SHARED_LIB=ON keeps ncnn's system glslang/SPIRV-Tools private so they never collide with Azahar's bundled copies.
$ncnnLib = Join-Path $MsysDir 'clang64\lib\libncnn.dll.a'
if (-not (Test-Path -LiteralPath $ncnnLib)) {
    Write-Host '==> Building and installing Tencent ncnn (shared, Vulkan) into CLANG64...' -ForegroundColor Cyan
    Remove-Item -LiteralPath (Join-Path $MsysDir 'clang64\lib\libncnn.a') -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath (Join-Path $MsysDir 'clang64\lib\cmake\ncnn') -Recurse -Force -ErrorAction SilentlyContinue
    $ncnnSrc = Join-Path $env:TEMP 'ncnn-src'
    $ncnnBuild = Join-Path $env:TEMP 'ncnn-build-clang64'
    if (-not (Test-Path -LiteralPath (Join-Path $ncnnSrc 'CMakeLists.txt'))) {
        if (Test-Path -LiteralPath $ncnnSrc) {
            Remove-Item -LiteralPath $ncnnSrc -Recurse -Force
        }
        & git clone --depth 1 https://github.com/Tencent/ncnn.git $ncnnSrc
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to clone Tencent/ncnn (exit code $LASTEXITCODE)"
        }
    }

    $clangBin = Join-Path $MsysDir 'clang64\bin'
    $savedPath = $env:PATH
    $env:PATH = "$clangBin;$env:PATH"
    try {
        $jobs = [Environment]::ProcessorCount
        if ($jobs -lt 1) { $jobs = 4 }
        Remove-Item -LiteralPath $ncnnBuild -Recurse -Force -ErrorAction SilentlyContinue
        & cmake.exe -S $ncnnSrc -B $ncnnBuild -G Ninja `
            -DCMAKE_BUILD_TYPE=Release `
            -DCMAKE_C_COMPILER=clang `
            -DCMAKE_CXX_COMPILER=clang++ `
            -DCMAKE_C_COMPILER_LAUNCHER=ccache `
            -DCMAKE_CXX_COMPILER_LAUNCHER=ccache `
            "-DCMAKE_INSTALL_PREFIX=$(Join-Path $MsysDir 'clang64')" `
            -DNCNN_SHARED_LIB=ON `
            -DNCNN_VULKAN=ON `
            -DNCNN_SYSTEM_GLSLANG=ON `
            -DNCNN_OPENMP=ON `
            -DNCNN_BUILD_EXAMPLES=OFF `
            -DNCNN_BUILD_TOOLS=OFF `
            -DNCNN_BUILD_TESTS=OFF `
            -DNCNN_BUILD_BENCHMARK=OFF `
            -DNCNN_PYTHON=OFF
        if ($LASTEXITCODE -ne 0) {
            throw "ncnn CMake configure failed (exit code $LASTEXITCODE)"
        }
        & cmake.exe --build $ncnnBuild -- -j $jobs
        if ($LASTEXITCODE -ne 0) {
            throw "ncnn build failed (exit code $LASTEXITCODE)"
        }
        & cmake.exe --install $ncnnBuild
        if ($LASTEXITCODE -ne 0) {
            throw "ncnn install failed (exit code $LASTEXITCODE)"
        }
    } finally {
        $env:PATH = $savedPath
    }
    Remove-Item -LiteralPath $ncnnBuild -Recurse -Force -ErrorAction SilentlyContinue
} else {
    Write-Host "==> Found existing ncnn at $ncnnLib" -ForegroundColor Green
}

# Fetch MIT-licensed RIFE v4.6 model files for built-in ncnn Vulkan frame generation.
$rifeModelDir = Join-Path $MsysDir 'clang64\share\azahar\models\rife-v4.6'
New-Item -ItemType Directory -Path $rifeModelDir -Force | Out-Null
foreach ($modelFile in @('flownet.param', 'flownet.bin')) {
    $dest = Join-Path $rifeModelDir $modelFile
    if (-not (Test-Path -LiteralPath $dest)) {
        Write-Host "==> Downloading RIFE v4.6 $modelFile..." -ForegroundColor Cyan
        & curl.exe -fSLsS "https://raw.githubusercontent.com/nihui/rife-ncnn-vulkan/master/models/rife-v4.6/$modelFile" -o $dest
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to download RIFE v4.6 $modelFile"
        }
    }
}

Write-Host '==> Verifying installed tools:' -ForegroundColor Green
$env:MSYSTEM = 'CLANG64'
$env:CHERE_INVOKING = '1'
[void](Invoke-MsysBash 'export PATH="/clang64/bin:$PATH" PKG_CONFIG_PATH="/clang64/lib/pkgconfig"; clang++ --version | head -n1; cmake --version | head -n1; ninja --version; ccache --version | head -n1; qmake6 --version | tail -n1; echo "libavutil: $(pkg-config --modversion libavutil 2>/dev/null || echo none)"')

Write-Host ''
Write-Host 'Setup complete! Next, build Azahar with:' -ForegroundColor Green
Write-Host "    .\scripts\windows\build-clang64.ps1 -MsysDir `"$MsysDir`"" -ForegroundColor Yellow
