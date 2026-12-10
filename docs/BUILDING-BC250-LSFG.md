# Building Azahar for AMD BC-250 / Bazzite (Zen 2 + LSFG-VK + Vulkan Shaders)

Reproducible container-based workflow for building this fork (`lsfg-vk-builtin`) into a self-contained Linux `.AppImage` tuned for **AMD Zen 2** (such as the AMD BC-250 running Bazzite).

## What's Included on `lsfg-vk-builtin`

- **Built-in Lossless Scaling Frame Generation (`lsfg-vk` V2 on Linux & Native App Integration on Windows):**
  - **Linux:** Bundles `liblsfg-vk-layer.so` and `VkLayer_LSFGVK_frame_generation.json` inside the AppImage (`CMakeModules/BundleTarget.cmake`), exposes native controls in **Emulation → Configure → Graphics → Enhancements** (Enable, Frame Multiplier `2x`/`3x`/`4x`, Flow Scale `100%`–`25%`, Performance Mode, DLL path picker, live status, per-game overrides), registers `VK_ADD_IMPLICIT_LAYER_PATH` + `LSFGVK_*` env vars before `vkCreateInstance`, enforces Vulkan FIFO VSync pacing (`vk_swapchain.cpp`), and skips duplicate frames.
  - **Windows:** Exposes **Lossless Scaling (Windows)** in **Graphics → Enhancements** (global & per-game overrides), auto-detects `LosslessScaling.exe` via Steam registry & `libraryfolders.vdf`, automatically skips duplicate frames in Vulkan & OpenGL, launches Lossless Scaling minimized on game boot without stealing focus, activates scaling after the loading screen finishes (skipping the hotkey automatically if LS AutoScale is enabled for `azahar.exe`), deactivates scaling on game stop, and adds **Emulation → Toggle Lossless Scaling**.
- **Unlocked Hardware Vulkan MSAA (`2x` / `4x` / `8x`):**
  - Unhidden in **Anti-Aliasing** with automatic runtime clamping against GPU color+depth sample-count limits (`RendererVulkan::GetSampleCount`).
- **6 Built-in Vulkan Post-Processing Shaders (hot-swappable live in-game):**
  - `FXAA (builtin)`
  - `AMD CAS (builtin)`
  - `FXAA + AMD CAS (builtin)`
  - `AMD FSR 1.0 (builtin)` (12-tap directional EASU + RCAS)
  - `3DS LCD Grid (builtin)`
  - `3DS Color Correction (builtin)`
- **Zen 2 Target & Optional 2-Pass Clang PGO:**
  - Compiles with `-march=znver2 -mtune=znver2` (unlocking AVX2, FMA, BMI2, AES-NI, SHA-NI, F16C), Clang + LLD, and LTO.

## Why Debian Trixie (`docker/bc250-trixie/Containerfile`)?

- **FFmpeg 7.x requirement:** Azahar requires FFmpeg 7.x (`libavutil` 59). `debian:trixie-slim` ships FFmpeg 7.1 alongside Qt 6.8 (with Wayland plugins), Clang, LLD, and LLVM PGO tools in a ~2.9 GB image (vs 10+ GB uncompressed for the upstream CI container).
- **Immutable-OS friendly:** Builds cleanly with rootless Podman on Bazzite/Fedora Atomic without layering host packages.

## One-Time Steam Requirement for Lossless Scaling

LSFG-VK V2 uses `lsfg-vk.dll` from your Steam copy of **Lossless Scaling**:

1. In Steam, right-click **Lossless Scaling** → **Properties** → **Betas**.
2. Select the **`lsfg-vk`** branch so Steam downloads `lsfg-vk.dll`.
3. Azahar auto-detects `~/.local/share/Steam/steamapps/common/Lossless Scaling/lsfg-vk.dll` (or pick a custom path in **Enhancements**).

## Quick Build (One Command)

From the repository root:

```bash
./docker/bc250-trixie/build.sh
```

Output: `build-znver2/bundle/azahar-znver2-lsfg.AppImage`

### Useful Options

```bash
# Generic x86-64 build (portable to older CPUs)
./docker/bc250-trixie/build.sh --arch generic

# Zen 2 build without bundled LSFG-VK
./docker/bc250-trixie/build.sh --no-lsfg

# Custom parallelism (default: 6 jobs for 11 GiB RAM systems)
./docker/bc250-trixie/build.sh -j 4
```

## Optional: 2-Pass Clang PGO Build

Profile-Guided Optimization records real execution hot paths while playing a demanding 3DS title and recompiles with optimized branch layout and inlining:

```bash
# Pass 1: build instrumented AppImage
./docker/bc250-trixie/build.sh --pgo-gen

# Play a demanding 3DS game for ~60–120 seconds, then exit cleanly:
LLVM_PROFILE_FILE="$PWD/pgo-data/azahar-%p.profraw" \
  ./build-znver2-pgo-gen/bundle/azahar-znver2-pgo-gen-lsfg.AppImage

# Pass 2: merge profiles and build PGO + LTO optimized AppImage
./docker/bc250-trixie/build.sh --pgo-use
```

Output: `build-znver2-pgo/bundle/azahar-znver2-pgo-lsfg.AppImage`

## Syncing with Upstream `azahar-emu/azahar`

```bash
git fetch upstream
git checkout lsfg-vk-builtin
git merge upstream/master
git push origin lsfg-vk-builtin
./docker/bc250-trixie/build.sh
```

## GitHub Actions CI

Pushing to `lsfg-vk-builtin`, triggering **Build Azahar (Linux Zen 2 + LSFG-VK & Windows)** manually via **Actions → Run workflow**, or pushing a tag matching `v*-lsfg*` automatically builds and uploads both the Linux AppImage and a portable Windows `.zip` (with unlocked Vulkan MSAA and built-in Vulkan post-processing shaders) via `.github/workflows/build-znver2-lsfg.yml`.

## Installing on Bazzite

Close any running Azahar instance first, then swap in the built AppImage:

```bash
cp ~/Applications/azahar.AppImage ~/Applications/azahar.AppImage.bak
cp ./build-znver2/bundle/azahar-znver2-lsfg.AppImage ~/Applications/azahar.AppImage
```
