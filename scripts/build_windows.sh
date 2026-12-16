#!/bin/sh
# Cross-compile both Windows x64 binaries with MinGW-w64 on Linux. The Windows job runs
# the tests against these same executables after packaging.
# Usage: [BUILD_DIR=dir] scripts/build_windows.sh

set -eu

cd "$(dirname "$0")/.."

if [ $# -ne 0 ]; then
    printf '%s\n' 'usage: [BUILD_DIR=dir] scripts/build_windows.sh' >&2
    exit 2
fi

BUILD_DIR=${BUILD_DIR:-build-windows}
mkdir -p "$BUILD_DIR"
BUILD_DIR=$(cd "$BUILD_DIR" && pwd -P)

# Keep host libraries out of both CMake's optional probes and Meson's link line.
export PKG_CONFIG_PATH=
export PKG_CONFIG_LIBDIR="$BUILD_DIR/deps/prefix/lib/pkgconfig"
cmake -DBUILD_DIR="$BUILD_DIR" -DCC=x86_64-w64-mingw32-gcc-posix -P scripts/windows_deps.cmake

meson setup "$BUILD_DIR" --cross-file scripts/windows.ini --buildtype=release -Dprefer_static=true
meson compile -C "$BUILD_DIR"

for bin in "$BUILD_DIR/hax.exe" "$BUILD_DIR/HaxPortable.exe"; do
    x86_64-w64-mingw32-strip "$bin"
    imports=$(LC_ALL=C x86_64-w64-mingw32-objdump -p "$bin")
    printf '%s\n' "$imports" | grep 'DLL Name:'
    printf '%s: %s, stripped\n' "$bin" "$(du -h "$bin" | cut -f1)"
done
