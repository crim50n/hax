#!/usr/bin/env python3
"""Build a standalone Windows x64 executable with MinGW-w64, natively or from Linux."""

import hashlib
import os
import subprocess
import tarfile
from pathlib import Path
from urllib.request import urlretrieve

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / os.environ.get("BUILD_DIR", "build-windows")
DEPS = BUILD / "deps"
PREFIX = DEPS / "prefix"
CROSS = os.name != "nt"
CC = "x86_64-w64-mingw32-gcc-posix" if CROSS else "gcc"


def build_library(url: str, digest: str, *options: str) -> None:
    archive = DEPS / url.rsplit("/", 1)[1]
    if not archive.exists():
        urlretrieve(url, archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != digest:
        raise SystemExit(f"Checksum mismatch: {archive}")
    source = DEPS / archive.name.removesuffix(".tar.gz")
    if not source.exists():
        with tarfile.open(archive) as tar:
            tar.extractall(DEPS, filter="data")
    out = DEPS / f"{source.name}-build"
    subprocess.run(
        [
            "cmake",
            "-G",
            "Ninja",
            "-S",
            source,
            "-B",
            out,
            "-DCMAKE_SYSTEM_NAME=Windows",
            f"-DCMAKE_C_COMPILER={CC}",
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DCMAKE_INSTALL_PREFIX={PREFIX}",
            "-DCMAKE_INSTALL_LIBDIR=lib",
            "-DBUILD_SHARED_LIBS=OFF",
            *options,
        ],
        check=True,
    )
    subprocess.run(["cmake", "--build", out, "--target", "install"], check=True)


def main() -> None:
    os.chdir(ROOT)
    DEPS.mkdir(parents=True, exist_ok=True)
    # Keep host libraries out of both CMake's optional probes and Meson's link line.
    os.environ["PKG_CONFIG_PATH"] = ""
    os.environ["PKG_CONFIG_LIBDIR"] = str(PREFIX / "lib/pkgconfig")
    build_library(
        "https://github.com/akheron/jansson/releases/download/v2.15.1/jansson-2.15.1.tar.gz",
        "0c7114dc0b2d22a670724a1f95922029d7077c19dbf79a584cb8084d2f267f2f",
        "-DJANSSON_BUILD_DOCS=OFF",
        "-DJANSSON_WITHOUT_TESTS=ON",
    )
    build_library(
        "https://curl.se/download/curl-8.23.0.tar.gz",
        "e3de77cfa6367083c776a26647fc9f633b538c06c3baa73d931a252ac8f72b49",
        "-DBUILD_STATIC_LIBS=ON",
        "-DBUILD_CURL_EXE=OFF",
        "-DBUILD_TESTING=OFF",
        "-DBUILD_LIBCURL_DOCS=OFF",
        "-DBUILD_MISC_DOCS=OFF",
        "-DENABLE_CURL_MANUAL=OFF",
        *(
            f"-DCURL_DISABLE_{name}=ON"
            for name in (
                "DICT FILE FTP GOPHER IMAP IPFS LDAP MQTT POP3 RTSP SMTP TELNET TFTP WEBSOCKETS"
            ).split()
        ),
        "-DCURL_USE_SCHANNEL=ON",
        "-DCURL_USE_OPENSSL=OFF",
        "-DCURL_ZLIB=OFF",
        "-DCURL_BROTLI=OFF",
        "-DCURL_ZSTD=OFF",
        "-DUSE_NGHTTP2=OFF",
        "-DCURL_USE_LIBPSL=OFF",
        "-DCURL_USE_LIBSSH2=OFF",
        "-DUSE_LIBIDN2=OFF",
    )
    args = ["--cross-file", "scripts/windows.ini"] if CROSS else []
    os.environ["CC"] = CC
    subprocess.run(
        ["meson", "setup", BUILD, "--buildtype=release", "-Dprefer_static=true", *args],
        check=True,
    )
    subprocess.run(["meson", "compile", "-C", BUILD, "hax"], check=True)
    strip = "x86_64-w64-mingw32-strip" if CROSS else "strip"
    subprocess.run([strip, BUILD / "hax.exe"], check=True)


if __name__ == "__main__":
    main()
