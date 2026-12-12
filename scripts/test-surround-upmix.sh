#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE_DIR="$ROOT/ffmpeg"
WORK_BASE="${FFMPEG_TEST_WORK_DIR:-$ROOT}"

JOBS="${JOBS:-2}"

test -s "$SOURCE_DIR/configure" || {
    echo "Vendored FFmpeg source is missing: $SOURCE_DIR/configure" >&2
    exit 1
}
command -v cc >/dev/null
command -v c++ >/dev/null
command -v make >/dev/null
command -v pkg-config >/dev/null

# Use a unique disposable directory. Never recursively delete caller-provided
# paths: WORK_BASE is only a parent for this run, not a directory to clean.
mkdir -p "$WORK_BASE"
WORK_BASE="$(cd "$WORK_BASE" && pwd)"
if [[ "$WORK_BASE" == "/" || "$WORK_BASE" == "$SOURCE_DIR" || "$WORK_BASE" == "$SOURCE_DIR/"* ]]; then
    echo "Unsafe test work directory: $WORK_BASE" >&2
    exit 1
fi
WORK_DIR="$(mktemp -d "$WORK_BASE/surround-upmix-test.XXXXXX")"
BUILD_SOURCE_DIR="$WORK_DIR/source"
PREFIX="$WORK_DIR/install"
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
