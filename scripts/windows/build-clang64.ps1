<#
.SYNOPSIS
    Configures and builds Azahar natively on Windows using MSYS2 CLANG64 + Ninja + ccache.

.DESCRIPTION
    Designed for fast local iteration (~10-15s incremental rebuilds after the first build).
    Automatically initializes git submodules if missing, detects whether MSYS2's FFmpeg
    matches Azahar's libavutil 59 requirement, and optionally bundles or launches azahar.exe.

.EXAMPLE
    # First build (or fast incremental rebuild):
    .\scripts\windows\build-clang64.ps1

    # Incremental rebuild and immediately launch azahar.exe:
    .\scripts\windows\build-clang64.ps1 -Run

    # Build standalone portable bundle in build-clang64\bundle\:
    .\scripts\windows\build-clang64.ps1 -Bundle
#>
[CmdletBinding()]
param(
    [string]$MsysDir = 'C:\msys64',
    [string]$BuildDir = 'build-clang64',
    [ValidateSet('Release', 'RelWithDebInfo', 'Debug')]
    [string]$BuildType = 'Release',
    [int]$Jobs = 0,
    [switch]$Reconfigure,
    [switch]$Clean,
    [switch]$UpdateSubmodules,
    [switch]$Lto,
    [switch]$Bundle,
    [switch]$Run
)

$ErrorActionPreference = 'Stop'

$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$MsysDir = [System.IO.Path]::GetFullPath($MsysDir)
$clangBin = Join-Path $MsysDir 'clang64\bin'
$usrBin = Join-Path $MsysDir 'usr\bin'

if (-not (Test-Path -LiteralPath (Join-Path $clangBin 'clang++.exe'))) {
    throw "MSYS2 CLANG64 toolchain not found at $clangBin. Run .\scripts\windows\setup-clang64.ps1 first."
}

if ([System.IO.Path]::IsPathRooted($BuildDir)) {
    $buildPath = $BuildDir
} else {
    $buildPath = Join-Path $repoRoot $BuildDir
}

# Prepend CLANG64 bin to PATH for this process only (does not modify system PATH).
$env:PATH = "$clangBin;$env:PATH;$usrBin"
$env:PKG_CONFIG_PATH = Join-Path $MsysDir 'clang64\lib\pkgconfig'
$env:MSYSTEM = 'CLANG64'
$env:CCACHE_DIR = Join-Path $repoRoot '.ccache-clang64'
$env:CCACHE_SLOPPINESS = 'time_macros'

if ($Jobs -le 0) {
    $Jobs = [Environment]::ProcessorCount
    if ($Jobs -lt 1) { $Jobs = 4 }
}

Push-Location $repoRoot
try {
    # 1. Initialize submodules on first build (or if explicitly requested).
    $submodulesReady = (Test-Path -LiteralPath (Join-Path $repoRoot 'externals\dynarmic\CMakeLists.txt')) -and
                       (Test-Path -LiteralPath (Join-Path $repoRoot 'externals\sdl2\CMakeLists.txt'))
    if ($UpdateSubmodules -or -not $submodulesReady) {
        Write-Host '==> Initializing git submodules (shallow)...' -ForegroundColor Cyan
        & git submodule update --init --recursive --depth 1
        if ($LASTEXITCODE -ne 0) {
            Write-Host '    Shallow submodule fetch failed for some submodule; retrying full fetch...' -ForegroundColor Yellow
            & git submodule update --init --recursive
            if ($LASTEXITCODE -ne 0) {
                throw "git submodule update failed with exit code $LASTEXITCODE"
            }
        }
    }

    if ($Clean -and (Test-Path -LiteralPath $buildPath)) {
        Write-Host "==> Cleaning $buildPath..." -ForegroundColor Yellow
        Remove-Item -LiteralPath $buildPath -Recurse -Force
    }

    # 2. Configure with CMake if needed.
    $cacheFile = Join-Path $buildPath 'CMakeCache.txt'
    if ($Reconfigure -or -not (Test-Path -LiteralPath $cacheFile)) {
        # Azahar requires FFmpeg 7.x (libavutil 59.x). Auto-disable if MSYS2 ships another major.
        $enableFfmpeg = 'OFF'
        $avutilVer = (& pkg-config.exe --modversion libavutil 2>$null)
        if ($LASTEXITCODE -eq 0 -and $avutilVer -match '^59\.') {
            $enableFfmpeg = 'ON'
            Write-Host "==> Detected compatible FFmpeg (libavutil $avutilVer): ENABLE_FFMPEG=ON" -ForegroundColor Green
        } else {
            Write-Host "==> MSYS2 libavutil is '$avutilVer' (Azahar requires 59.x / FFmpeg 7.x): ENABLE_FFMPEG=OFF (video dumping disabled)" -ForegroundColor Yellow
        }

        $enableLto = if ($Lto) { 'ON' } else { 'OFF' }
        Write-Host "==> Configuring CMake ($BuildType, Ninja, Clang + LLD + ccache, LTO=$enableLto)..." -ForegroundColor Cyan
        $cmakeArgs = @(
            '-B', $buildPath
            '-G', 'Ninja'
            "-DCMAKE_BUILD_TYPE=$BuildType"
            '-DCMAKE_C_COMPILER=clang'
            '-DCMAKE_CXX_COMPILER=clang++'
            '-DCMAKE_C_COMPILER_LAUNCHER=ccache'
            '-DCMAKE_CXX_COMPILER_LAUNCHER=ccache'
            # Clang 23 / libc++ 23 removed transitive <vector> include needed by dynarmic's ir_emitter.h.
            '-DCMAKE_CXX_FLAGS=-include vector'
            '-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld'
            '-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld'
            '-DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=lld'
            "-DENABLE_LTO=$enableLto"
            '-DUSE_SYSTEM_QT=ON'
            '-DUSE_SYSTEM_OPENSSL=ON'
            "-DENABLE_FFMPEG=$enableFfmpeg"
            '-DENABLE_ROOM_STANDALONE=OFF'
            '-DENABLE_DISCORD_RPC=ON'
            '-DENABLE_TESTS=OFF'
            '-DCITRA_WARNINGS_AS_ERRORS=OFF'
        )
        & cmake.exe @cmakeArgs
        if ($LASTEXITCODE -ne 0) {
            throw "CMake configure failed with exit code $LASTEXITCODE"
        }
    }

    # 3. Compile azahar.exe.
    Write-Host "==> Building azahar.exe (-j $Jobs)..." -ForegroundColor Cyan
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    & cmake.exe --build $buildPath --target citra_meta -- -j $Jobs
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed with exit code $LASTEXITCODE"
    }
    $sw.Stop()
    Write-Host ("==> Build succeeded in {0:mm\:ss\.f}" -f $sw.Elapsed) -ForegroundColor Green

    $exePath = Join-Path $buildPath "bin\$BuildType\azahar.exe"
    if (-not (Test-Path -LiteralPath $exePath)) {
        $exePath = Join-Path $buildPath 'bin\azahar.exe'
    }
    Write-Host "    Binary: $exePath" -ForegroundColor Green

    # Copy RIFE v4.6 ncnn model next to azahar.exe if installed by setup-clang64.ps1.
    $rifeModelSrc = Join-Path $MsysDir 'clang64\share\azahar\models\rife-v4.6'
    if (Test-Path -LiteralPath (Join-Path $rifeModelSrc 'flownet.bin')) {
        $exeModelDst = Join-Path (Split-Path -Parent $exePath) 'models\rife-v4.6'
        New-Item -ItemType Directory -Path $exeModelDst -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $rifeModelSrc 'flownet.param') -Destination $exeModelDst -Force
        Copy-Item -LiteralPath (Join-Path $rifeModelSrc 'flownet.bin') -Destination $exeModelDst -Force
    }

    # 4. Optional portable bundle (runs windeployqt + copies DLLs into build-clang64\bundle\).
    if ($Bundle) {
        Write-Host '==> Bundling standalone portable folder...' -ForegroundColor Cyan
        & cmake.exe --build $buildPath --target bundle
        if ($LASTEXITCODE -ne 0) {
            throw "Bundle target failed with exit code $LASTEXITCODE"
        }
        if (Test-Path -LiteralPath (Join-Path $rifeModelSrc 'flownet.bin')) {
            $bundleModelDst = Join-Path $buildPath 'bundle\models\rife-v4.6'
            New-Item -ItemType Directory -Path $bundleModelDst -Force | Out-Null
            Copy-Item -LiteralPath (Join-Path $rifeModelSrc 'flownet.param') -Destination $bundleModelDst -Force
            Copy-Item -LiteralPath (Join-Path $rifeModelSrc 'flownet.bin') -Destination $bundleModelDst -Force
        }
        $bundleExe = Join-Path $buildPath 'bundle\azahar.exe'
        Write-Host "    Portable bundle: $bundleExe" -ForegroundColor Green
        if (Test-Path -LiteralPath $bundleExe) {
            $exePath = $bundleExe
        }
    }

    # 5. Optional launch right after build.
    if ($Run) {
        $env:QT_PLUGIN_PATH = Join-Path $MsysDir 'clang64\share\qt6\plugins'
        Write-Host "==> Launching $exePath..." -ForegroundColor Cyan
        # Use UseShellExecute = $false so azahar.exe inherits our CLANG64 PATH & QT_PLUGIN_PATH.
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $exePath
        $psi.WorkingDirectory = Split-Path -Parent $exePath
        $psi.UseShellExecute = $false
        [void][System.Diagnostics.Process]::Start($psi)
    }
} finally {
    Pop-Location
}
