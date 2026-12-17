#!/bin/sh
# Cross-compile for Termux on Android ARM64 from Debian or Ubuntu with the Android NDK.
# Usage: ANDROID_NDK_HOME=path [BUILD_DIR=dir] scripts/build_android.sh

set -eu

cd "$(dirname "$0")/.."

if [ $# -ne 0 ]; then
    printf '%s\n' 'usage: ANDROID_NDK_HOME=path [BUILD_DIR=dir] scripts/build_android.sh' >&2
    exit 2
fi

ndk=${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME to the Android NDK directory}
export PATH="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
BUILD_DIR=${BUILD_DIR:-build-android}
deps=$(mktemp -d)
trap 'rm -rf "$deps"' EXIT

# Termux replaces packages in place. Let apt verify the signed index and package hashes
# in a private directory without adding a repository to the host or installing any packages.
termux_apt() {
    apt-get -o APT::Architecture=aarch64 -o Acquire::Languages=none \
        -o Dir::Etc::sourceparts=- -o Dir::Etc::sourcelist="$deps/sources.list" \
        -o Dir::State::lists="$deps/lists" -o Dir::Cache= "$@"
}

(
    cd "$deps"
    revision=20fcc52b174f3fdf13b8102016e4d5e569e50fa5
    key_sha256=21c385d5a30107453bd60582d64e2f6e5f5ce11e340ac05e57f943f9c0235420
    url=https://raw.githubusercontent.com/termux/termux-packages/$revision/packages/termux-keyring
    curl -fsSL --retry 3 "$url/termux-autobuilds.gpg" -o termux.gpg
    printf '%s  termux.gpg\n' "$key_sha256" | sha256sum -c -
    printf 'deb [signed-by=%s/termux.gpg] https://packages.termux.dev/apt/termux-main stable main\n' \
        "$deps" > sources.list
    mkdir -p lists/partial
    termux_apt update
    termux_apt download libcurl libjansson libjansson-static
    for package in *.deb; do
        dpkg-deb -x "$package" root
    done
)

# Only libcurl is shared: it uses Android DNS and the Termux CA bundle. Its private
# dependencies are resolved on the device, not needed to compile against its headers.
export PKG_CONFIG_PATH=
export PKG_CONFIG_SYSROOT_DIR="$deps/root"
lib=$PKG_CONFIG_SYSROOT_DIR/data/data/com.termux/files/usr/lib
export PKG_CONFIG_LIBDIR="$lib/pkgconfig"
rm "$lib/libjansson.so"
sed -i '/^Requires\.private:/d' "$lib/pkgconfig/libcurl.pc"

wipe=
[ -d "$BUILD_DIR" ] && wipe=--wipe
meson setup $wipe "$BUILD_DIR" --cross-file scripts/android.ini --buildtype=release \
    --prefix="$deps/install"
meson compile -C "$BUILD_DIR" hax

# Installation drops Meson's temporary library search path from the executable.
meson install -C "$BUILD_DIR" --no-rebuild --strip --tags runtime
bin=$BUILD_DIR/hax
cp "$deps/install/bin/hax" "$bin"
llvm-readelf -h "$bin" | grep 'Machine:.*AArch64'
llvm-readelf -l "$bin" | grep 'interpreter: /system/bin/linker64'
dynamic=$(llvm-readelf -d "$bin")
printf '%s\n' "$dynamic" | grep 'NEEDED.*\[libcurl.so\]'
printf '%s\n' "$dynamic" | grep 'RUNPATH.*\[/data/data/com.termux/files/usr/lib\]'
if printf '%s\n' "$dynamic" | grep NEEDED | grep -Ev '\[lib(curl|c|dl|m)\.so\]'; then
    printf '%s\n' 'error: unexpected Android shared library' >&2
    exit 1
fi
