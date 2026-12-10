# Local Windows Build (MSYS2 CLANG64)

Self-contained, repeatable local Windows build environment for fast iteration (~10–15 s incremental rebuilds after the initial build), with zero Visual Studio installer bloat.

## One-Time Setup (on any Windows PC)

```powershell
# 1. Clone your fork branch (if not already cloned)
git clone --branch lsfg-vk-builtin --single-branch https://github.com/endegraaf/azahar.git
cd azahar

# 2. Install MSYS2 CLANG64 + Clang/LLD, CMake, Ninja, ccache, Qt 6, FFmpeg
powershell -ExecutionPolicy Bypass -File .\scripts\windows\setup-clang64.ps1
```

*(Pass `-MsysDir D:\msys64` to install MSYS2 onto a different drive.)*

## Building & Iterating

```powershell
# First build (auto-initializes submodules, configures CMake, builds azahar.exe)
powershell -ExecutionPolicy Bypass -File .\scripts\windows\build-clang64.ps1

# Fast incremental rebuild + launch azahar.exe immediately
powershell -ExecutionPolicy Bypass -File .\scripts\windows\build-clang64.ps1 -Run

# Build a standalone portable folder in build-clang64\bundle\
powershell -ExecutionPolicy Bypass -File .\scripts\windows\build-clang64.ps1 -Bundle
```

## Useful Flags

- `-BuildType Release|RelWithDebInfo|Debug` (default: `Release`)
- `-Jobs <N>` — override parallel compile jobs (default: all logical CPUs)
- `-Reconfigure` — re-run CMake configure without wiping build artifacts
- `-Clean` — delete `build-clang64` and do a fresh configure + build
- `-UpdateSubmodules` — force `git submodule update --init --recursive`
- `-MsysDir <path>` — path to MSYS2 install (default: `C:\msys64`)

## Uninstall

Everything lives inside `C:\msys64` (or your chosen `-MsysDir`), `build-clang64\`, and `.ccache-clang64\` — delete those folders to remove cleanly.
