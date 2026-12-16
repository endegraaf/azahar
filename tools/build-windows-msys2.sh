#!/bin/bash
# Local Windows build of this fork using MSYS2 UCRT64 (no Visual Studio needed).
#
# One-time setup (from any shell):
#   C:\msys64\usr\bin\bash -lc "pacman -Syu --noconfirm"
#   C:\msys64\usr\bin\bash -lc "pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-{toolchain,cmake,ninja,ccache,qt6-base,qt6-multimedia,qt6-tools,qt6-translations,python} git"
#   git submodule update --init --recursive
#
# Usage (from Git Bash or PowerShell):
#   C:\msys64\usr\bin\bash tools/build-windows-msys2.sh [--reconfigure]
#
# Output: build/msys2/bundle/azahar.exe with all required DLLs next to it.
#
# Notes:
#  - FFmpeg is disabled: MSYS2 ships FFmpeg 8+/9, Azahar requires 7.x. Only video dumping is lost.
#  - Warnings-as-errors is off because MSYS2's GCC is newer than what upstream CI tests.
#  - LTO is off: GCC LTO + MinGW ld drops CryptoPP thunks ("defined in discarded section").

# The MSYS2 login profile drops some Windows variables that ccache needs.
_saved_userprofile="${USERPROFILE:-}"
export MSYSTEM=UCRT64
export CHERE_INVOKING=1
# shellcheck disable=SC1091
source /etc/profile
set -euo pipefail
export USERPROFILE="${_saved_userprofile:-$(cygpath -w "$HOME")}"
export LOCALAPPDATA="${LOCALAPPDATA:-$(cygpath -w "$HOME/AppData/Local")}"
export CCACHE_DIR="${CCACHE_DIR:-$(cygpath -m "$HOME")/.ccache-azahar}"

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$REPO_DIR/build/msys2"
cd "$REPO_DIR"

if [[ "${1:-}" == "--reconfigure" ]]; then
    rm -f "$BUILD_DIR/CMakeCache.txt"
fi

if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    cmake -S . -B "$BUILD_DIR" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DUSE_SYSTEM_QT=ON \
        -DENABLE_FFMPEG=OFF \
        -DENABLE_TESTS=OFF \
        -DCITRA_WARNINGS_AS_ERRORS=OFF \
        -DENABLE_CCACHE=ON \
        -DENABLE_LTO=OFF \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -Wno-dev
fi

ninja -C "$BUILD_DIR" -j"$(nproc)" citra_meta

# Assemble a self-contained folder: exe + Qt plugins + every MinGW DLL it links against.
BUNDLE="$BUILD_DIR/bundle"
mkdir -p "$BUNDLE"
cp -f "$BUILD_DIR/bin/Release/azahar.exe" "$BUNDLE/" 2>/dev/null ||
    cp -f "$BUILD_DIR/bin/azahar.exe" "$BUNDLE/"

windeployqt6 --release --no-compiler-runtime --no-system-d3d-compiler --no-opengl-sw \
    --dir "$BUNDLE" "$BUNDLE/azahar.exe" >/dev/null

# Copy transitive DLL dependencies from the UCRT64 prefix (exe + Qt plugins).
copy_deps() {
    ldd "$1" | awk '/\/ucrt64\// {print $3}' | while read -r dll; do
        [[ -f "$BUNDLE/$(basename "$dll")" ]] || cp -f "$dll" "$BUNDLE/"
    done
}
copy_deps "$BUNDLE/azahar.exe"
find "$BUNDLE" -name '*.dll' -print0 | while IFS= read -r -d '' f; do copy_deps "$f"; done

# Portable mode: keep config next to the exe so it never touches an installed Azahar.
mkdir -p "$BUNDLE/user"

echo
echo "Built: $(cygpath -w "$BUNDLE/azahar.exe")"
