#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="${FFMPEG_TEST_PREFIX:-$ROOT/.cache/surround-upmix-ffmpeg}"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

pkg-config --exists opus libavfilter libavcodec libavutil libswresample || {
    echo "FFmpeg 9.0.2 host build is required; run scripts/test-surround-upmix.sh first." >&2
    exit 1
}

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/dolby-bypass-asan.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT
TEST_BINARY="$WORK_DIR/dolby_pcm_bypass_equivalence_test"

c++ -std=c++17 -O1 -g -Wall -Wextra -DMOONLIGHT_UPMIX_TESTING \
    -fsanitize=address,leak -fno-omit-frame-pointer \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$ROOT/wmp/engine/mlclient" \
    -I"$PREFIX/include" \
    "$ROOT/tests/dolby_pcm_bypass_equivalence_test.cpp" \
    "$ROOT/wmp/engine/mlclient/opus_eac3_transcoder.cpp" \
    -o "$TEST_BINARY" \
    $(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
      pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --cflags --libs opus) \
    -lm -pthread -fsanitize=address,leak

ASAN_OPTIONS="detect_leaks=1:halt_on_error=1" \
LSAN_OPTIONS="exitcode=23:report_objects=1" \
"$TEST_BINARY"
