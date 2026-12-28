#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE_DIR="$ROOT/ffmpeg"
WORK_BASE="${FFMPEG_TEST_WORK_DIR:-$ROOT}"
PREFIX="${FFMPEG_TEST_PREFIX:-$WORK_BASE/.cache/surround-upmix-ffmpeg}"

JOBS="${JOBS:-2}"
FFMPEG_VERSION="9.0.2-surround-upmix-host-libopus-v1"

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

AVAILABILITY_TEST_BINARY="$(mktemp "${TMPDIR:-/tmp}/surround_upmix_availability_test.XXXXXX")"
cc -std=c11 -Wall -Wextra -Werror "$ROOT/tests/surround_upmix_availability_test.c" -o "$AVAILABILITY_TEST_BINARY"
"$AVAILABILITY_TEST_BINARY"
rm -f "$AVAILABILITY_TEST_BINARY"

# The matrix DSP is a standalone C routine: test its gains, channel isolation,
# 5.1/7.1 channel order, clipping guard and persistent LFE filter state.
MATRIX_TEST_BINARY="$(mktemp "${TMPDIR:-/tmp}/surround_upmix_matrix_test.XXXXXX")"
trap 'rm -f "$MATRIX_TEST_BINARY"' EXIT
cc -std=c11 -O2 -Wall -Wextra \
    "$ROOT/tests/surround_upmix_matrix_test.c" \
    -o "$MATRIX_TEST_BINARY" -lm
"$MATRIX_TEST_BINARY"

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

OPUS_PREFIX="$PREFIX/libopus"
export PKG_CONFIG_PATH="$OPUS_PREFIX/lib/pkgconfig:$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
CACHE_READY=1
for artifact in \
    "$PREFIX/.ffmpeg-version" \
    "$OPUS_PREFIX/lib/libopus.a" \
    "$OPUS_PREFIX/include/opus/opus_multistream.h" \
    "$OPUS_PREFIX/lib/pkgconfig/opus.pc" \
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

prepare_opus_pkg_config() {
    local opus_pc="$OPUS_PREFIX/lib/pkgconfig/opus.pc"
    test -s "$opus_pc" || {
        echo "Vendored libopus pkg-config metadata is missing: $opus_pc" >&2
        exit 1
    }
    if ! grep -q '^Libs:.*-lm' "$opus_pc"; then
        sed -i '/^Libs:/ s/$/ -lm/' "$opus_pc"
    fi
    grep -q '^Libs:.*-lm' "$opus_pc" || {
        echo "Failed to add -lm to the public libopus linker flags." >&2
        exit 1
    }
    [[ "$(pkg-config --variable=libdir opus)" == "$OPUS_PREFIX/lib" ]] || {
        echo "pkg-config resolved opus outside the vendored static prefix." >&2
        exit 1
    }
    pkg-config --libs opus | grep -q -- '-lm' || {
        echo "pkg-config does not expose -lm in the libopus linker flags." >&2
        exit 1
    }
}

if [[ "$CACHE_READY" -eq 1 ]] &&
   [[ "$(cat "$PREFIX/.ffmpeg-version")" == "$FFMPEG_VERSION" ]] &&
   pkg-config --exists libavfilter libavcodec libavutil libswresample opus &&
   [[ "$(pkg-config --variable=libdir opus)" == "$OPUS_PREFIX/lib" ]]; then
    echo "Using cached FFmpeg $FFMPEG_VERSION and vendored static libopus: $PREFIX"
else
    echo "FFmpeg/libopus host-build cache miss; compiling vendored static libopus and FFmpeg $FFMPEG_VERSION."
    OPUS_SOURCE_DIR="$WORK_DIR/libopus-source"
    mkdir -p "$OPUS_SOURCE_DIR"
    git -C "$ROOT" archive --format=tar HEAD opus |
        tar -C "$OPUS_SOURCE_DIR" --strip-components=1 -xf -
    test -s "$OPUS_SOURCE_DIR/configure"

    (
        cd "$OPUS_SOURCE_DIR"
        ./configure \
            --prefix="$OPUS_PREFIX" \
            --disable-shared \
            --enable-static \
            --disable-doc \
            --disable-extra-programs \
            --disable-intrinsics \
            CFLAGS="-O2"
        make -j"$JOBS"
        make install
    )
    # FFmpeg's configure link probe needs -lm exposed before it checks
    # the statically linked libopus dependency.
    prepare_opus_pkg_config
    test -s "$OPUS_PREFIX/lib/libopus.a"
    test -s "$OPUS_PREFIX/include/opus/opus_multistream.h"
    test -s "$OPUS_PREFIX/lib/pkgconfig/opus.pc"
    [[ "$(pkg-config --variable=libdir opus)" == "$OPUS_PREFIX/lib" ]]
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
        --enable-decoder=libopus,ac3,eac3 \
        --disable-decoder=opus \
        --enable-libopus \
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
        --enable-small \
        --extra-cflags="-I$OPUS_PREFIX/include/opus" \
        --extra-ldflags="-L$OPUS_PREFIX/lib"

    grep -q '^#define CONFIG_LIBOPUS_DECODER 1' config_components.h || {
        echo "FFmpeg did not enable the external libopus decoder." >&2
        exit 1
    }
    if grep -q '^#define CONFIG_OPUS_DECODER 1' config_components.h; then
        echo "FFmpeg unexpectedly enabled its internal Opus decoder." >&2
        exit 1
    fi

    make -j"$JOBS"
    make install-libs install-headers
    printf '%s\n' "$FFMPEG_VERSION" > "$PREFIX/.ffmpeg-version"
fi

# Also normalize restored metadata on cache hits. The operation is idempotent.
prepare_opus_pkg_config

pkg-config --exists libavfilter libavcodec libavutil libswresample opus || {
    echo "FFmpeg pkg-config metadata was not installed correctly." >&2
    exit 1
}

# The diagnostic workflow can reuse this exact pinned FFmpeg/libopus build
# without running the unrelated surround regression matrix.
if [[ "${FFMPEG_TEST_ONLY_CONCURRENCY:-0}" == "1" ]]; then
    BINARY="$WORK_DIR/audio_ffmpeg_concurrency_harness"
    SOURCE="$ROOT/experiments/emss-clock/audio_ffmpeg_concurrency_harness.cpp"
    c++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread \
        -I"$ROOT/wasm" \
        -I"$ROOT/moonlight-common-c/src" \
        -I"$OPUS_PREFIX/include" \
        -I"$PREFIX/include" \
        "$SOURCE" "$ROOT/wasm/opus_dolby_transcoder.cpp" \
        -o "$BINARY" \
        $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
        $(pkg-config --static --cflags --libs opus) \
        -lm -pthread
    "$BINARY"

    if command -v clang++ >/dev/null; then
        SANITIZED="$WORK_DIR/audio_ffmpeg_concurrency_harness_asan_ubsan"
        clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -pthread \
            -fsanitize=address,undefined -fno-omit-frame-pointer \
            -I"$ROOT/wasm" \
            -I"$ROOT/moonlight-common-c/src" \
            -I"$OPUS_PREFIX/include" \
            -I"$PREFIX/include" \
            "$SOURCE" "$ROOT/wasm/opus_dolby_transcoder.cpp" \
            -o "$SANITIZED" \
            $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
            $(pkg-config --static --cflags --libs opus) \
            -lm -pthread
        "$SANITIZED"
    fi

    TSAN="$WORK_DIR/audio_ffmpeg_concurrency_harness_tsan"
    c++ -std=c++17 -O1 -g -Wall -Wextra -Werror -pthread \
        -fsanitize=thread -fno-omit-frame-pointer \
        -I"$ROOT/wasm" \
        -I"$ROOT/moonlight-common-c/src" \
        -I"$OPUS_PREFIX/include" \
        -I"$PREFIX/include" \
        "$SOURCE" "$ROOT/wasm/opus_dolby_transcoder.cpp" \
        -o "$TSAN" \
        $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
        $(pkg-config --static --cflags --libs opus) \
        -lm -pthread
    TSAN_OPTIONS="halt_on_error=1" "$TSAN"
    exit 0
fi


# Phase 1: a fully autonomous reference machine. It generates Sunshine-shaped
# 5.1 Opus multistream packets with libopus, decodes them with libopus, encodes
# E-AC-3 with FFmpeg, then decodes E-AC-3 and verifies channel preservation.
# This binary includes no Moonlight headers, classes, or production source files.
AUTONOMOUS_TEST_BINARY="$WORK_DIR/opus_eac3_autonomous_pipeline_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$PREFIX/include" \
    "$ROOT/tests/opus_eac3_autonomous_pipeline_test.cpp" \
    -o "$AUTONOMOUS_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --static --cflags --libs opus) \
    -lm -pthread

"$AUTONOMOUS_TEST_BINARY"

TEST_BINARY="$WORK_DIR/surround_upmix_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$PREFIX/include" \
    "$ROOT/tests/surround_upmix_test.cpp" \
    -o "$TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --static --cflags --libs opus) \
    -lm -pthread

"$TEST_BINARY"

# Feed a synthetic 440 Hz tone only to FL/FR of a 5.1 frame through the
# production WMP filter. Verify that all five main output channels carry it.
TONE_TEST_BINARY="$WORK_DIR/surround_upmix_tone_test"
c++ -std=c++17 -O2 -Wall -Wextra -D__STDC_CONSTANT_MACROS \
    -I"$ROOT/wmp/engine/mlclient" \
    -I"$PREFIX/include" \
    "$ROOT/tests/surround_upmix_tone_test.cpp" \
    -o "$TONE_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    -lm -pthread

"$TONE_TEST_BINARY"

# Exercise the complete production WMP Opus 5.1 -> E-AC-3 5.1 route,
# including host mapping compensation, live upmix graph and synthesized LFE.
WMP_INTEGRATION_TEST_BINARY="$WORK_DIR/wmp_opus_eac3_surround_integration_test"
c++ -std=c++17 -O2 -Wall -Wextra -D__STDC_CONSTANT_MACROS \
    -I"$ROOT/wmp/engine/mlclient" \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$OPUS_PREFIX/include" \
    -I"$PREFIX/include" \
    "$ROOT/tests/wmp_opus_eac3_surround_integration_test.cpp" \
    "$ROOT/wmp/engine/mlclient/opus_eac3_transcoder.cpp" \
    -o "$WMP_INTEGRATION_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --static --cflags --libs opus) \
    -lm -pthread

"$WMP_INTEGRATION_TEST_BINARY"

# Independently characterize FFmpeg libopus Opus -> PCM channel identity.
# This lab binary uses only libopus and FFmpeg; it does not include Moonlight code.
PCM_MAPPING_TEST_BINARY="$WORK_DIR/opus_pcm_channel_mapping_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$PREFIX/include" \
    "$ROOT/tests/opus_pcm_channel_mapping_test.cpp" \
    -o "$PCM_MAPPING_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavcodec libavutil libswresample) \
    $(pkg-config --static --cflags --libs opus) \
    -lm -pthread

"$PCM_MAPPING_TEST_BINARY"

# Compile the production EMSS Opus decoder and transcoder against the same
# host FFmpeg build, then exercise both routes with real multistream Opus packets.
EMSS_TEST_BINARY="$WORK_DIR/emss_opus_upmix_integration_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$ROOT/wasm" \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$PREFIX/include" \
    "$ROOT/tests/emss_opus_upmix_integration_test.cpp" \
    "$ROOT/wasm/dolby_decoder.cpp" \
    "$ROOT/wasm/opus_dolby_transcoder.cpp" \
    -o "$EMSS_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --static --cflags --libs opus) \
    -lm -pthread

"$EMSS_TEST_BINARY"

# Stress the production EMSS transcoder with real Opus packets. This measures
# each Transcode() call, enforces a strict 100 ms admission-to-delivery age
# deadline in the queue model, compares overload/discontinuity policies, verifies
# decoded E-AC-3 output, and probes loss/corruption recovery through FFmpeg libopusdec.
EMSS_STRESS_TEST_BINARY="$WORK_DIR/emss_opus_transcoder_stress_test"
c++ -std=c++17 -O2 -Wall -Wextra \
    -I"$ROOT/wasm" \
    -I"$ROOT/moonlight-common-c/src" \
    -I"$OPUS_PREFIX/include" \
    -I"$PREFIX/include" \
    "$ROOT/tests/emss_opus_transcoder_stress_test.cpp" \
    "$ROOT/wasm/opus_dolby_transcoder.cpp" \
    -o "$EMSS_STRESS_TEST_BINARY" \
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample) \
    $(pkg-config --static --cflags --libs opus) \
    -lm -pthread

"$EMSS_STRESS_TEST_BINARY"

# Byte-compare the disabled EMSS Opus->E-AC-3 path against the immutable baseline.
BASELINE_SHA="29e3f23d62ed679a5c75cddb8047060485f7837a"
if ! git cat-file -e "${BASELINE_SHA}^{commit}" 2>/dev/null; then
    git fetch --no-tags --depth=1 origin "$BASELINE_SHA"
fi
python3 "$ROOT/tests/test_emss_matrix_route_contract.py"
BASELINE_DIR="$WORK_DIR/baseline-matrix-disabled"
mkdir -p "$BASELINE_DIR"
for source in opus_dolby_transcoder.hpp opus_dolby_transcoder.cpp surround_upmix.hpp; do
    git show "$BASELINE_SHA:wasm/$source" > "$BASELINE_DIR/$source"
done

# Keep the historical packet-processing implementation, but use the current
# production encoder bitrate on both sides. Otherwise the byte comparison
# measures the intentional 640 -> 384 kbps change rather than route equivalence.
python3 - "$BASELINE_DIR/opus_dolby_transcoder.cpp" <<'PY'
from pathlib import Path
import sys

path = Path(sys.argv[1])
source = path.read_text()
old = "m_EncoderContext->bit_rate = 640000;"
new = "m_EncoderContext->bit_rate = 384000;"
if source.count(old) != 1:
    raise SystemExit("Could not locate the historical 640 kbps encoder setting")
path.write_text(source.replace(old, new))
PY

# The historical transcoder only accepted FLTP, while this harness's external
# libopus decoder emits S16. Add a test-only input-format adapter to the extracted
# baseline so the byte comparison measures the old bypass pipeline, not that
# baseline's inability to consume the host decoder's sample format.
python3 - "$BASELINE_DIR" <<'PY'
from pathlib import Path
import sys

baseline = Path(sys.argv[1])
header_path = baseline / "opus_dolby_transcoder.hpp"
source_path = baseline / "opus_dolby_transcoder.cpp"
header = header_path.read_text()
source = source_path.read_text()

header_old = "  AVFrame* m_DecodedFrame = nullptr;\n"
header_new = header_old + "  AVFrame* m_NormalizedFrame = nullptr;\n"
if header.count(header_old) != 1:
    raise SystemExit("Could not locate legacy decoded-frame member")
header = header.replace(header_old, header_new)
resampler_old = "  SwrContext* m_Resampler = nullptr;\n"
if header.count(resampler_old) != 1:
    raise SystemExit("Could not locate legacy resampler member")
header = header.replace(resampler_old, resampler_old + "  SwrContext* m_FormatConverter = nullptr;\n")

alloc_old = "  m_DecodedFrame = av_frame_alloc();\n  if (m_DecoderContext == nullptr || m_DecodedFrame == nullptr) {"
alloc_new = "  m_DecodedFrame = av_frame_alloc();\n  m_NormalizedFrame = av_frame_alloc();\n  if (m_DecoderContext == nullptr || m_DecodedFrame == nullptr ||\n      m_NormalizedFrame == nullptr) {"
if source.count(alloc_old) != 1:
    raise SystemExit("Could not locate legacy frame allocation")
source = source.replace(alloc_old, alloc_new)

format_old = "        m_DecodedFrame->format != AV_SAMPLE_FMT_FLTP ||\n"
format_new = "        av_get_bytes_per_sample(static_cast<AVSampleFormat>(m_DecodedFrame->format)) <= 0 ||\n"
if source.count(format_old) != 1:
    raise SystemExit("Could not locate legacy FLTP-only decoder check")
source = source.replace(format_old, format_new)

layout_old = """    if (av_channel_layout_from_mask(&m_DecodedFrame->ch_layout, inputLayout) < 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    if (m_UpmixEnabled.load(std::memory_order_acquire)) {"""
layout_new = """    if (av_channel_layout_from_mask(&m_DecodedFrame->ch_layout, inputLayout) < 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    // Normalize the host libopus decoder's S16 output to the FLTP format
    // expected by the immutable legacy bypass implementation.
    if (m_DecodedFrame->format != AV_SAMPLE_FMT_FLTP) {
      if (m_FormatConverter == nullptr) {
        AVChannelLayout converterInputLayout = {};
        AVChannelLayout converterOutputLayout = {};
        int converterResult = av_channel_layout_from_mask(
          &converterInputLayout, m_InputChannelLayout);
        if (converterResult >= 0) {
          converterResult = av_channel_layout_from_mask(
            &converterOutputLayout, m_InputChannelLayout);
        }
        if (converterResult >= 0) {
          converterResult = swr_alloc_set_opts2(&m_FormatConverter,
            &converterOutputLayout, AV_SAMPLE_FMT_FLTP, 48000,
            &converterInputLayout,
            static_cast<AVSampleFormat>(m_DecodedFrame->format), 48000,
            0, nullptr);
        }
        av_channel_layout_uninit(&converterInputLayout);
        av_channel_layout_uninit(&converterOutputLayout);
        if (converterResult < 0 || m_FormatConverter == nullptr ||
            swr_init(m_FormatConverter) < 0) {
          swr_free(&m_FormatConverter);
          av_frame_unref(m_DecodedFrame);
          return false;
        }
      }

      av_frame_unref(m_NormalizedFrame);
      m_NormalizedFrame->format = AV_SAMPLE_FMT_FLTP;
      m_NormalizedFrame->sample_rate = 48000;
      m_NormalizedFrame->nb_samples = swr_get_out_samples(
        m_FormatConverter, m_DecodedFrame->nb_samples);
      if (m_NormalizedFrame->nb_samples <= 0 ||
          av_channel_layout_from_mask(
            &m_NormalizedFrame->ch_layout, m_InputChannelLayout) < 0 ||
          av_frame_get_buffer(m_NormalizedFrame, 0) < 0) {
        av_frame_unref(m_DecodedFrame);
        av_frame_unref(m_NormalizedFrame);
        return false;
      }
      const int normalizedSamples = swr_convert(m_FormatConverter,
        m_NormalizedFrame->extended_data, m_NormalizedFrame->nb_samples,
        const_cast<const uint8_t**>(m_DecodedFrame->extended_data),
        m_DecodedFrame->nb_samples);
      if (normalizedSamples <= 0) {
        av_frame_unref(m_DecodedFrame);
        av_frame_unref(m_NormalizedFrame);
        return false;
      }
      m_NormalizedFrame->nb_samples = normalizedSamples;
      av_frame_unref(m_DecodedFrame);
      av_frame_move_ref(m_DecodedFrame, m_NormalizedFrame);
    }

    if (m_UpmixEnabled.load(std::memory_order_acquire)) {"""
if source.count(layout_old) != 1:
    raise SystemExit("Could not locate legacy channel-layout normalization point")
source = source.replace(layout_old, layout_new)

cleanup_old = "  swr_free(&m_Resampler);\n"
if source.count(cleanup_old) != 1:
    raise SystemExit("Could not locate legacy resampler cleanup")
source = source.replace(cleanup_old, cleanup_old + "  swr_free(&m_FormatConverter);\n")
frame_cleanup_old = "  av_frame_free(&m_DecodedFrame);\n"
if source.count(frame_cleanup_old) != 1:
    raise SystemExit("Could not locate legacy decoded-frame cleanup")
source = source.replace(frame_cleanup_old, frame_cleanup_old + "  av_frame_free(&m_NormalizedFrame);\n")

header_path.write_text(header)
source_path.write_text(source)
PY

EQUIVALENCE_FLAGS=(
    -std=c++17 -O2 -Wall -Wextra
    -I"$ROOT/moonlight-common-c/src"
    -I"$PREFIX/include"
)
EQUIVALENCE_LIBS=(
    $(pkg-config --static --cflags --libs libavfilter libavcodec libavutil libswresample)
    $(pkg-config --static --cflags --libs opus)
    -lm -pthread
)
CANDIDATE_EQ="$WORK_DIR/emss-matrix-disabled-candidate"
BASELINE_EQ="$WORK_DIR/emss-matrix-disabled-baseline"
c++ "${EQUIVALENCE_FLAGS[@]}" -I"$ROOT/wasm" \
    "$ROOT/tests/emss_matrix_equivalence_test.cpp" \
    "$ROOT/wasm/opus_dolby_transcoder.cpp" \
    -o "$CANDIDATE_EQ" "${EQUIVALENCE_LIBS[@]}"
c++ "${EQUIVALENCE_FLAGS[@]}" -DMOONLIGHT_TEST_PRECOMPENSATED_MAPPING \
    -I"$BASELINE_DIR" \
    "$ROOT/tests/emss_matrix_equivalence_test.cpp" \
    "$BASELINE_DIR/opus_dolby_transcoder.cpp" \
    -o "$BASELINE_EQ" "${EQUIVALENCE_LIBS[@]}"

"$CANDIDATE_EQ" "$WORK_DIR/matrix-disabled-candidate.bin"
"$BASELINE_EQ" "$WORK_DIR/matrix-disabled-baseline.bin"
cmp "$WORK_DIR/matrix-disabled-baseline.bin" "$WORK_DIR/matrix-disabled-candidate.bin"
echo "PASS: disabled EMSS E-AC-3 access units are byte-identical to $BASELINE_SHA"
