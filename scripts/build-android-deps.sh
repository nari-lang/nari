#!/usr/bin/env bash
# Build the static Android (aarch64-linux-android) OpenSSL + curl
# dependencies that toolchain/android-aarch64.txt expects in build/android-deps/
set -euo pipefail

OPENSSL_VERSION="3.5.2"
OPENSSL_SHA256="c53a47e5e441c930c3928cf7bf6fb00e5d129b630e0aa873b08258656e7345ec"
CURL_VERSION="8.18.0"
CURL_SHA256="40df79166e74aa20149365e11ee4c798a46ad57c34e4f68fd13100e2c9a91946"
ZLIB_VERSION="1.3.1"
ZLIB_SHA256="17e88863f3600672ab49182f217281b6fc4d3c762bde361935e436a95214d05c"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export ANDROID_API="${ANDROID_API:-24}"
DEPS="${ANDROID_DEPS:-$ROOT/build/android-deps}"
WORK="$DEPS/src"
CACHE="$DEPS/cache"
mkdir -p "$WORK" "$CACHE"

if [ -f "$DEPS/lib/libcurl.a" ] && [ -f "$DEPS/lib/libssl.a" ] && [ -f "$DEPS/lib/libz.a" ] && [ "${FORCE:-0}" != "1" ]; then
    echo "Android deps already built in $DEPS (FORCE=1 to rebuild)"
    exit 0
fi

# locate the NDK
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
if [ -z "$NDK" ]; then
    NDK="$(ls -d "$HOME"/Android/Sdk/ndk/*/ 2>/dev/null | sort -V | tail -1)"
fi
if [ -z "$NDK" ] || [ ! -d "$NDK/toolchains/llvm/prebuilt" ]; then
    echo "error: Android NDK not found (set ANDROID_NDK_HOME or ANDROID_NDK_ROOT)" >&2
    exit 1
fi
NDK="$(cd "$NDK" && pwd)"
PREBUILT="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
export ANDROID_NDK_ROOT="$NDK" ANDROID_NDK_HOME="$NDK"
export PATH="$PREBUILT/bin:$PATH"
echo "NDK: $NDK (API $ANDROID_API)"
echo "Deps: $DEPS"

# url dest sha256
fetch() {
    if [ ! -f "$2" ]; then
        echo "Downloading $1"
        curl -fsSL --retry 3 -o "$2" "$1"
    fi
    echo "$3  $2" | sha256sum -c - >/dev/null || { echo "error: checksum mismatch for $2" >&2; exit 1; }
}

# OpenSSL
fetch "https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL_VERSION/openssl-$OPENSSL_VERSION.tar.gz" \
      "$CACHE/openssl-$OPENSSL_VERSION.tar.gz" "$OPENSSL_SHA256"
if [ ! -d "$WORK/openssl-$OPENSSL_VERSION" ]; then
    tar xzf "$CACHE/openssl-$OPENSSL_VERSION.tar.gz" -C "$WORK"
fi
cd "$WORK/openssl-$OPENSSL_VERSION"
make distclean >/dev/null 2>&1 || true
./Configure android-arm64 no-shared no-tests \
    --prefix="$DEPS" --openssldir="$DEPS/ssl" >/dev/null
make -j"$(nproc)" build_sw >/dev/null
make install_sw >/dev/null
echo "OpenSSL installed"

# zlib
fetch "https://github.com/madler/zlib/archive/refs/tags/v$ZLIB_VERSION.tar.gz" \
      "$CACHE/zlib-$ZLIB_VERSION.tar.gz" "$ZLIB_SHA256"
if [ ! -d "$WORK/zlib-$ZLIB_VERSION" ]; then
    tar xzf "$CACHE/zlib-$ZLIB_VERSION.tar.gz" -C "$WORK"
fi
cd "$WORK/zlib-$ZLIB_VERSION"
CHOST=aarch64-linux-android CC="aarch64-linux-android$ANDROID_API-clang" \
./configure --prefix="$DEPS" --static >/dev/null
make -j"$(nproc)" >/dev/null
make install >/dev/null
echo "zlib installed"

# curl
fetch "https://curl.se/download/curl-$CURL_VERSION.tar.xz" \
      "$CACHE/curl-$CURL_VERSION.tar.xz" "$CURL_SHA256"
if [ ! -d "$WORK/curl-$CURL_VERSION" ]; then
    tar xf "$CACHE/curl-$CURL_VERSION.tar.xz" -C "$WORK"
fi
cd "$WORK/curl-$CURL_VERSION"
CC="aarch64-linux-android$ANDROID_API-clang" \
CXX="aarch64-linux-android$ANDROID_API-clang++" \
AR=llvm-ar RANLIB=llvm-ranlib \
./configure --host=aarch64-linux-android \
    --prefix="$DEPS" \
    --with-ssl="$DEPS" \
    --with-zlib="$DEPS" \
    --enable-static --disable-shared \
    --with-ca-bundle="${ANDROID_CA_BUNDLE:-/data/data/com.termux/files/usr/etc/tls/cert.pem}" \
    --without-libpsl --without-brotli --without-zstd --without-nghttp2 \
    --without-libidn2 --disable-ldap >/dev/null
make -j"$(nproc)" >/dev/null
make install >/dev/null
echo "curl installed"
echo
echo "Android deps ready in $DEPS"
echo "Configure nari with:"
echo "  meson setup build/android-termux --cross-file toolchain/android-aarch64.txt \\"
echo "    --buildtype=release -Dsystem_deps=true -Ddefault_library=static \\"
echo "    -Dmimalloc=disabled -Db_lto=true -Db_ndebug=true"
