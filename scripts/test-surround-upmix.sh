#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE_DIR="$ROOT/ffmpeg"
WORK_BASE="${FFMPEG_TEST_WORK_DIR:-$ROOT}"
PREFIX="${FFMPEG_TEST_PREFIX:-$WORK_BASE/.cache/surround-upmix-ffmpeg}"

JOBS="${JOBS:-2}"

test -s "$SOURCE_DIR/configure" || {
    echo "Vendored FFmpeg source is missing: $SOURCE_DIR/configure" >&2
    exit 1
}
command -v cc >/dev/null
command -v c++ >/dev/null
command -v make >/dev/null
command -v pkg-config >/dev/null
command -v python3 >/dev/null

python3 "$ROOT/tests/test_upmix_state_snapshot.py"

# Fetch the immutable comparison point before source and byte-trace tests use git show.
BASELINE_SHA="29e3f23d62ed679a5c75cddb8047060485f7837a"
if ! git cat-file -e "${BASELINE_SHA}^{commit}" 2>/dev/null; then
    git fetch --no-tags --depth=1 origin "$BASELINE_SHA"
fi

# Prove the disabled/direct EMSS callback is unchanged and remains owned by AudioRecv.
python3 "$ROOT/tests/test_emss_direct_route_contract.py"

# Use a unique disposable directory. Never recursively delete caller-provided
# paths: WORK_BASE is only a parent for this run, not a directory to clean.
mkdir -p "$WORK_BASE"
WORK_BASE="$(cd "$WORK_BASE" && pwd)"
if [[ "$WORK_BASE" == "/" || "$WORK_BASE" == "$SOURCE_DIR" || "$WORK_BASE" == "$SOURCE_DIR/"* ]]; then
    echo "Unsafe test work directory: $WORK_BASE" >&2
    exit 1
fi
# The install prefix is persistent and may be restored by actions/cache.
# Never delete it: a cache miss builds into it, while a cache hit reuses it.
mkdir -p "$PREFIX"
PREFIX="$(cd "$PREFIX" && pwd)"
if [[ "$PREFIX" == "/" || "$PREFIX" == "$SOURCE_DIR" || "$PREFIX" == "$SOURCE_DIR/"* ]]; then
    echo "Unsafe FFmpeg install prefix: $PREFIX" >&2
    exit 1
fi

WORK_DIR="$(mktemp -d "$WORK_BASE/surround-upmix-test.XXXXXX")"
BUILD_SOURCE_DIR="$WORK_DIR/source"
mkdir -p "$BUILD_SOURCE_DIR"

export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
CACHE_READY=1
for artifact in \
    "$PREFIX/lib/libavfilter.a" \
    "$PREFIX/lib/libavcodec.a" \
    "$PREFIX/lib/libavutil.a" \
    "$PREFIX/lib/libswresample.a" \
    "$PREFIX/include/libavfilter/avfilter.h" \
    "$PREFIX/include/libavutil/channel_layout.h" \
    "$PREFIX/lib/pkgconfig/libavfilter.pc" \
    "$PREFIX/lib/pkgconfig/libavcodec.pc" \
    "$PREFIX/lib/pkgconfig/libavutil.pc" \
    "$PREFIX/lib/pkgconfig/libswresample.pc"; do
    [[ -s "$artifact" ]] || CACHE_READY=0
done

if [[ "$CACHE_READY" -eq 1 ]] && pkg-config --exists libavfilter libavcodec libavutil libswresample; then
    echo "Using cached FFmpeg 9.0.2 host build: $PREFIX"
else
    echo "FFmpeg host-build cache miss; compiling vendored FFmpeg 9.0.2."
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
fi

pkg-config --exists libavfilter libavcodec libavutil libswresample opus || {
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

# Compile the production EMSS Opus decoder and transcoder against the same
# host FFmpeg build, then exercise both routes with real multistream Opus packets.
EMSS_TEST_BINARY="$WORK_DIR/emss_opus_upmix_integration_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$ROOT/wasm" \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$ROOT/opus/include" \
    -I"$PREFIX/include" \
    "$ROOT/tests/emss_opus_upmix_integration_test.cpp" \
    "$ROOT/wasm/dolby_decoder.cpp" \
    "$ROOT/wasm/opus_dolby_transcoder.cpp" \
    -o "$EMSS_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --cflags --libs opus) \
    -lm -pthread

"$EMSS_TEST_BINARY"

# Compare the exact disabled-route AppendPacket payload/timing trace with 29e3f23.
# The same deterministic Opus fixture and FFmpeg build are used for both binaries.
BASELINE_DIR="$WORK_DIR/baseline-wasm"
mkdir -p "$BASELINE_DIR"
for source in opus_dolby_transcoder.hpp opus_dolby_transcoder.cpp surround_upmix.hpp; do
    git show "$BASELINE_SHA:wasm/$source" > "$BASELINE_DIR/$source"
done

TRACE_COMMON_FLAGS=(
    -std=c++17 -O2 -Wall -Wextra
    -I"$ROOT/moonlight-common-c/src"
    -I"$ROOT/opus/include"
    -I"$PREFIX/include"
)
TRACE_LIBS=(
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample)
    $(pkg-config --cflags --libs opus)
    -lm -pthread
)
CANDIDATE_TRACE="$WORK_DIR/emss-append-trace-candidate"
BASELINE_TRACE="$WORK_DIR/emss-append-trace-baseline"
c++ "${TRACE_COMMON_FLAGS[@]}" -I"$ROOT/wasm" \
    "$ROOT/tests/emss_opus_append_trace_test.cpp" \
    "$ROOT/wasm/opus_dolby_transcoder.cpp" \
    -o "$CANDIDATE_TRACE" "${TRACE_LIBS[@]}"
c++ "${TRACE_COMMON_FLAGS[@]}" -I"$BASELINE_DIR" \
    "$ROOT/tests/emss_opus_append_trace_test.cpp" \
    "$BASELINE_DIR/opus_dolby_transcoder.cpp" \
    -o "$BASELINE_TRACE" "${TRACE_LIBS[@]}"

"$CANDIDATE_TRACE" "$WORK_DIR/candidate.trace"
"$BASELINE_TRACE" "$WORK_DIR/baseline.trace"
cmp "$WORK_DIR/baseline.trace" "$WORK_DIR/candidate.trace"
echo "PASS: disabled EMSS AppendPacket payloads and PTS/durations are byte-identical to $BASELINE_SHA"
