#!/bin/sh
# pkg-config wrapper for Android cross builds
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ANDROID_DEPS="${ANDROID_DEPS:-$SCRIPT_DIR/../build/android-deps}"
export PKG_CONFIG_LIBDIR="$ANDROID_DEPS/lib/pkgconfig"
exec pkg-config "$@"
