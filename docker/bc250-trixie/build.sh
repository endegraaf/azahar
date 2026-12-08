#!/usr/bin/env bash
set -euo pipefail

# Build Azahar inside a lightweight Debian Trixie Podman/Docker container.
# Supports Zen 2 (-march=znver2), bundled LSFG-VK V2, and 2-pass Clang PGO.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
IMAGE_NAME="azahar-builder:trixie"
RUNTIME="${CONTAINER_RUNTIME:-$(command -v podman || command -v docker)}"

ARCH="znver2"
BUNDLE_LSFG=1
PGO_MODE="off" # off | gen | use
JOBS=6

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch) ARCH="$2"; shift 2 ;;
        --no-lsfg) BUNDLE_LSFG=0; shift ;;
        --pgo-gen) PGO_MODE="gen"; shift ;;
        --pgo-use) PGO_MODE="use"; shift ;;
        --jobs|-j) JOBS="$2"; shift 2 ;;
        -h|--help)
            cat <<EOF
Usage: $0 [options]
  --arch <znver2|x86-64-v3|generic>   Target microarchitecture (default: znver2)
  --no-lsfg                           Do not bundle lsfg-vk Vulkan layer
  --pgo-gen                           Pass 1: build instrumented AppImage to collect PGO profiles
  --pgo-use                           Pass 2: merge pgo-data/*.profraw and build PGO AppImage
  -j, --jobs <N>                      Parallel Ninja jobs (default: 6)
EOF
            exit 0
            ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

# Build container image if missing
if ! "$RUNTIME" image exists "$IMAGE_NAME" 2>/dev/null; then
    echo "==> Building container image $IMAGE_NAME..."
    "$RUNTIME" build -t "$IMAGE_NAME" \
        -f "$REPO_ROOT/docker/bc250-trixie/Containerfile" \
        "$REPO_ROOT/docker/bc250-trixie"
fi

# Fetch/cache LSFG-VK V2 layer if requested
LSFG_CACHE="$REPO_ROOT/.lsfg-vk-cache"
LSFG_MOUNT_ARGS=()
LSFG_ENV_ARGS=()
if [[ "$BUNDLE_LSFG" -eq 1 ]]; then
    if [[ ! -f "$LSFG_CACHE/lib/liblsfg-vk-layer.so" ]]; then
        echo "==> Fetching latest LSFG-VK V2 release from builds.lsfg-vk.dev..."
        mkdir -p "$LSFG_CACHE"
        REL_PATH="$(curl -fsSL https://builds.lsfg-vk.dev/ | grep -m1 'Latest git version' | sed -n 's/.*href="\([^"]*\.tar\.xz\)".*/\1/p')"
        if [[ -z "$REL_PATH" ]]; then
            REL_PATH="$(curl -fsSL https://builds.lsfg-vk.dev/ | grep -m1 'Latest release (' | sed -n 's/.*href="\([^"]*\.tar\.xz\)".*/\1/p')"
        fi
        curl -fSL "https://builds.lsfg-vk.dev/${REL_PATH#./}" -o "$LSFG_CACHE/lsfg-vk.tar.xz"
        tar -xf "$LSFG_CACHE/lsfg-vk.tar.xz" -C "$LSFG_CACHE"
        chmod 0755 "$LSFG_CACHE/lib/liblsfg-vk-layer.so"
    fi
    LSFG_MOUNT_ARGS=(-v "$LSFG_CACHE:/lsfg-vk:ro")
    LSFG_ENV_ARGS=(-e LSFGVK_DIR=/lsfg-vk)
fi

ARCH_FLAGS=""
case "$ARCH" in
    znver2)    ARCH_FLAGS="-march=znver2 -mtune=znver2" ;;
    x86-64-v3) ARCH_FLAGS="-march=x86-64-v3" ;;
    generic)   ARCH_FLAGS="" ;;
    *)         ARCH_FLAGS="-march=${ARCH}" ;;
esac

BUILD_DIR="build-${ARCH}"
OUT_SUFFIX="${ARCH}"
PGO_FLAGS=""
PGO_LINK_FLAGS=""
LTO_OPTION="ON"

if [[ "$PGO_MODE" == "gen" ]]; then
    BUILD_DIR="build-${ARCH}-pgo-gen"
    OUT_SUFFIX="${ARCH}-pgo-gen"
    mkdir -p "$REPO_ROOT/pgo-data"
    PGO_FLAGS="-fprofile-generate=/src/pgo-data/azahar-%p.profraw"
    PGO_LINK_FLAGS="-fprofile-generate"
    LTO_OPTION="OFF"
elif [[ "$PGO_MODE" == "use" ]]; then
    BUILD_DIR="build-${ARCH}-pgo"
    OUT_SUFFIX="${ARCH}-pgo"
    if ! ls "$REPO_ROOT"/pgo-data/*.profraw >/dev/null 2>&1; then
        echo "Error: no .profraw files in $REPO_ROOT/pgo-data/. Run a --pgo-gen build and play a game first." >&2
        exit 1
    fi
    PGO_FLAGS="-fprofile-use=/src/pgo-data/merged.profdata -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date"
fi

if [[ "$BUNDLE_LSFG" -eq 1 ]]; then
    OUT_NAME="azahar-${OUT_SUFFIX}-lsfg.AppImage"
else
    OUT_NAME="azahar-${OUT_SUFFIX}.AppImage"
fi

EXTRA_RUN_ARGS=()
if [[ "$(basename "$RUNTIME")" == "podman" ]]; then
    EXTRA_RUN_ARGS=(--userns=keep-id --security-opt label=disable)
fi

"$RUNTIME" run --rm "${EXTRA_RUN_ARGS[@]}" \
    -v "$REPO_ROOT:/src" \
    "${LSFG_MOUNT_ARGS[@]}" \
    -w /src \
    -e HOME=/tmp \
    -e CCACHE_DIR=/src/.ccache \
    -e QMAKE=/usr/bin/qmake6 \
    -e EXTRA_QT_PLUGINS="waylandcompositor" \
    -e EXTRA_PLATFORM_PLUGINS="libqwayland-egl.so;libqwayland-generic.so" \
    "${LSFG_ENV_ARGS[@]}" \
    "$IMAGE_NAME" bash -exc "
git config --global --add safe.directory '*'
if [[ '$PGO_MODE' == 'use' ]]; then
    llvm-profdata merge -output=/src/pgo-data/merged.profdata /src/pgo-data/*.profraw
fi
cmake -B '$BUILD_DIR' -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_C_COMPILER_LAUNCHER=ccache \
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
    -DCMAKE_C_FLAGS='$ARCH_FLAGS $PGO_FLAGS' \
    -DCMAKE_CXX_FLAGS='$ARCH_FLAGS $PGO_FLAGS' \
    -DCMAKE_EXE_LINKER_FLAGS='-fuse-ld=lld $PGO_LINK_FLAGS' \
    -DCMAKE_SHARED_LINKER_FLAGS='-fuse-ld=lld $PGO_LINK_FLAGS' \
    -DCMAKE_MODULE_LINKER_FLAGS='-fuse-ld=lld $PGO_LINK_FLAGS' \
    -DENABLE_LTO=$LTO_OPTION \
    -DENABLE_ROOM_STANDALONE=OFF \
    -DENABLE_DISCORD_RPC=ON \
    -DENABLE_TESTS=OFF \
    -DCITRA_WARNINGS_AS_ERRORS=OFF
cmake --build '$BUILD_DIR' -- -j$JOBS
strip -s '$BUILD_DIR'/bin/Release/* || true
rm -rf '$BUILD_DIR/AppDir-azahar'
cmake --build '$BUILD_DIR' --target bundle
mv '$BUILD_DIR/bundle/azahar.AppImage' '$BUILD_DIR/bundle/$OUT_NAME'
ls -lh '$BUILD_DIR/bundle/$OUT_NAME'
"
