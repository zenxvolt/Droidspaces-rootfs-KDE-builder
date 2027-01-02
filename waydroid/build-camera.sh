#!/usr/bin/env bash
# Build ds-camera-provider, Android's camera HAL for this rootfs (waydroid/camera).
#
# Needs an x86-64 machine with the Android NDK and the SDK build-tools (for
# aidl). The interface definitions come from Android 13's sources.
#
# Usage: build-camera.sh -n NDK -b BUILD_TOOLS [-o OUTPUT_DIR] [-w WORK_DIR]
#   The output has the same layout as build-gpu-drivers.sh: OUTPUT_DIR/vendor/...
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${AOSP_URL:=https://android.googlesource.com/platform}"
: "${AOSP_TAG:=android-13.0.0_r83}"
NDK=""; BUILD_TOOLS=""; OUT_DIR="$SCRIPT_DIR/out/camera"; WORK_DIR=""
while getopts "n:b:o:w:h" opt; do
  case "$opt" in
    n) NDK="$OPTARG" ;;
    b) BUILD_TOOLS="$OPTARG" ;;
    o) OUT_DIR="$OPTARG" ;;
    w) WORK_DIR="$OPTARG" ;;
    *) sed -n '2,9p' "$0"; exit 1 ;;
  esac
done
WORK_DIR="${WORK_DIR:-$OUT_DIR-work}"
BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[[ -x "$BIN/clang++" ]] || { echo "error: no NDK at '$NDK'" >&2; exit 1; }
[[ -x "$BUILD_TOOLS/aidl" ]] || { echo "error: no aidl in '$BUILD_TOOLS'" >&2; exit 1; }
mkdir -p "$WORK_DIR" "$OUT_DIR/vendor/bin/hw"
cd "$WORK_DIR"

fetch() { # project, path, destination
  [[ -d "$3" ]] && return
  mkdir -p "$3.part"
  curl -fsSL --retry 5 --retry-delay 10 "$AOSP_URL/$1/+archive/refs/tags/$AOSP_TAG/$2.tar.gz" | tar -xzf - -C "$3.part"
  mv "$3.part" "$3"
}
includes=()
for path in camera/common camera/device camera/metadata camera/provider common common/fmq graphics/common; do
  fetch hardware/interfaces "$path/aidl" "aidl-${path//\//-}"
  includes+=(-I "aidl-${path//\//-}")
done
fetch system/media camera/include metadata-include
mkdir -p include/android
for header in binder_manager.h binder_process.h binder_stability.h; do
  [[ -s "include/android/$header" ]] || curl -fsSL --retry 5 --retry-delay 10 \
    "$AOSP_URL/frameworks/native/+/refs/tags/$AOSP_TAG/libs/binder/ndk/include_platform/android/$header?format=TEXT" |
    base64 -d > "include/android/$header"
done

rm -rf gen; mkdir -p gen/include gen/src obj
for dir in aidl-*; do
  mapfile -t files < <(find "$dir/android" -name '*.aidl')
  "$BUILD_TOOLS/aidl" --lang=ndk --structured --stability=vintf --min_sdk_version=33 -v 1 --hash notfrozen \
    "${includes[@]}" -h gen/include -o gen/src "${files[@]}"
done

cxx=("$BIN/clang++" --target=aarch64-linux-android33 -std=c++17 -O2 -fPIC -ffunction-sections -fdata-sections
     -fvisibility=hidden -fvisibility-inlines-hidden -D__ANDROID_VNDK__
     -Iinclude -Imetadata-include -I"$SCRIPT_DIR/camera/include" -Igen/include)
rm -f obj/*
find gen/src -name '*.cpp' -print0 |
  xargs -0 -P "$(nproc)" -I{} sh -c 'src="$1"; shift; exec "$@" -w -c "$src" -o "obj/$(echo "$src" | tr / _).o"' _ {} "${cxx[@]}"
"$BIN/llvm-ar" rcs obj/libgen.a obj/*.o
stub() { # library, define
  "$BIN/clang" --target=aarch64-linux-android33 -shared -nostdlib "-D$2" -w -Wl,-soname,"$1.so" \
    -o "obj/$1.so" "$SCRIPT_DIR/camera/platform-stubs.c"
}
stub libbinder_ndk STUB_BINDER
mv obj/libbinder_ndk.so obj/libbinder_platform.so
stub libcamera_metadata STUB_METADATA
"${cxx[@]}" -Wall -Werror -static-libstdc++ -Wl,--gc-sections -s \
  -o "$OUT_DIR/vendor/bin/hw/ds-camera-provider" "$SCRIPT_DIR/camera/ds-camera-provider.cpp" \
  obj/libgen.a obj/libbinder_platform.so obj/libcamera_metadata.so -lbinder_ndk -llog
install -D -m 0644 "$SCRIPT_DIR/camera/ds-camera.xml" "$OUT_DIR/vendor/etc/vintf/manifest/ds-camera.xml"
install -D -m 0644 "$SCRIPT_DIR/camera/ds-camera.rc" "$OUT_DIR/vendor/etc/init/ds-camera.rc"
ls -l "$OUT_DIR/vendor/bin/hw/ds-camera-provider"
