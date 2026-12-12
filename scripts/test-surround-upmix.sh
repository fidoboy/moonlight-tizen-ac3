#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE_DIR="$ROOT/ffmpeg"
WORK_DIR="${FFMPEG_TEST_WORK_DIR:-$ROOT/ffmpeg-test-build}"
BUILD_SOURCE_DIR="$WORK_DIR/source"
PREFIX="${FFMPEG_TEST_PREFIX:-$ROOT/ffmpeg-test-install}"
JOBS="${JOBS:-2}"

test -s "$SOURCE_DIR/configure" || {
    echo "Vendored FFmpeg source is missing: $SOURCE_DIR/configure" >&2
    exit 1
}
command -v cc >/dev/null
command -v c++ >/dev/null
command -v make >/dev/null
command -v pkg-config >/dev/null

# Build a disposable host copy. Never configure or compile inside the vendored
# FFmpeg source tree, and never use the ARM toolchain for this test.
rm -rf "$WORK_DIR" "$PREFIX"
mkdir -p "$BUILD_SOURCE_DIR" "$PREFIX"
tar -C "$SOURCE_DIR" \
    --exclude='./.git' --exclude='./build' --exclude='./install' \
    --exclude='./build/*' --exclude='./install/*' \
    -cf - . | tar -C "$BUILD_SOURCE_DIR" -xf -

cd "$BUILD_SOURCE_DIR"

./configure \
    --prefix="$PREFIX" \
    --target-os=linux \
    --disable-everything \
    --enable-swresample \
    --enable-decoder=opus,ac3,eac3 \
    --enable-encoder=eac3 \
    --enable-avfilter \
    --enable-filter=abuffer,abuffersink,aresample,pan,surround \
    --disable-programs \
    --disable-doc \
    --disable-network \
    --disable-autodetect \
    --disable-avdevice \
    --disable-avformat \
    --disable-swscale \
    --disable-muxers \
    --disable-demuxers \
    --disable-protocols \
    --disable-bsfs \
    --disable-devices \
    --disable-x86asm \
    --disable-debug \
    --disable-stripping \
    --enable-static \
    --disable-shared \
    --enable-pic \
    --enable-small

make -j"$JOBS"
make install-libs install-headers

export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --exists libavfilter libavcodec libavutil libswresample || {
    echo "FFmpeg pkg-config metadata was not installed correctly." >&2
    exit 1
}

TEST_BINARY="$WORK_DIR/surround_upmix_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$PREFIX/include" \
    "$ROOT/tests/surround_upmix_test.cpp" \
    -o "$TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    -lm -pthread

"$TEST_BINARY"
