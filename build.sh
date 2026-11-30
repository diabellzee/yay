#!/usr/bin/env bash
# yay build script
# Requires: Android NDK r25c+ installed, NDK_PATH set or auto-detected below
# Usage: ./build.sh [release|debug] [NDK_PATH]
set -euo pipefail

# ─── Config ──────────────────────────────────────────────────────────────────
BUILD_TYPE="${1:-release}"
ANDROID_API=31          # Android 12 minimum (cmd game downscale API 31+)
ABI=arm64-v8a

# Auto-detect NDK if not provided
if [ -n "${2:-}" ]; then
    NDK="$2"
elif [ -n "${ANDROID_NDK_HOME:-}" ]; then
    NDK="$ANDROID_NDK_HOME"
elif [ -n "${NDK_PATH:-}" ]; then
    NDK="$NDK_PATH"
elif [ -d "$HOME/Android/Sdk/ndk" ]; then
    NDK=$(ls -d "$HOME/Android/Sdk/ndk"/*/ 2>/dev/null | sort -V | tail -1)
    NDK="${NDK%/}"
else
    echo "ERROR: NDK not found. Set ANDROID_NDK_HOME or pass path as second arg."
    exit 1
fi

echo "NDK : $NDK"
echo "API : $ANDROID_API"
echo "ABI : $ABI"
echo "TYPE: $BUILD_TYPE"
echo ""

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build_${ABI}_${BUILD_TYPE}"
OUT_DIR="$SCRIPT_DIR/bin"

# nlohmann/json is fetched automatically by CMake (FetchContent, pinned to
# a tagged release — see CMakeLists.txt) during the configure step below.
# No manual download needed here anymore. yay_inspect additionally links
# zlib (libz.so), which ships as part of every Android system image and
# is provided by the NDK sysroot — no extra fetch/vendoring needed for it.

# ─── CMake configure ─────────────────────────────────────────────────────────
CMAKE_BUILD_TYPE="Release"
[ "$BUILD_TYPE" = "debug" ] && CMAKE_BUILD_TYPE="Debug"

# -Wno-deprecated: the NDK's own android.toolchain.cmake / android-legacy.toolchain.cmake
# still declare `cmake_minimum_required(VERSION 3.6)`, which newer CMake flags with
# "Compatibility with CMake < 3.10 will be removed". It is a file inside the NDK
# (not ours to edit), so silence just that class of warning for this configure.
# This project's own CMakeLists.txt requires 3.22.
cmake -B "$BUILD_DIR" -Wno-deprecated \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$ABI" \
    -DANDROID_PLATFORM="android-$ANDROID_API" \
    -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DCMAKE_INSTALL_PREFIX="$SCRIPT_DIR" \
    "$SCRIPT_DIR"

# ─── Build ───────────────────────────────────────────────────────────────────
JOBS=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
cmake --build "$BUILD_DIR" --parallel "$JOBS"

# ─── Install ─────────────────────────────────────────────────────────────────
# cmake --install applies every install() rule in CMakeLists.txt against
# CMAKE_INSTALL_PREFIX (set to $SCRIPT_DIR above) — this alone produces
# bin/yay_apply, bin/yay_watch, bin/yay_inspect, bin/yay_dns, bin/yay_net, and (when the firmware-
# locked Zygisk target built successfully) zygisk/arm64-v8a.so. No manual
# copying needed.
cmake --install "$BUILD_DIR"

echo ""
echo "Build complete:"
ls -lh "$OUT_DIR"/yay_apply "$OUT_DIR"/yay_watch "$OUT_DIR"/yay_inspect "$OUT_DIR"/yay_dns "$OUT_DIR"/yay_net
file "$OUT_DIR"/yay_apply

if [ -f "$SCRIPT_DIR/zygisk/arm64-v8a.so" ]; then
    echo ""
    echo "SystemUI MediaMetadata NPE Fix (Zygisk):"
    ls -lh "$SCRIPT_DIR/zygisk/arm64-v8a.so"
    file "$SCRIPT_DIR/zygisk/arm64-v8a.so"
fi
