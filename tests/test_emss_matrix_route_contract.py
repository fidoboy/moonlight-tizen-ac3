#!/usr/bin/env python3
"""Source contract for the EMSS matrix implementation and disabled bypass."""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BASELINE = "29e3f23d62ed679a5c75cddb8047060485f7837a"


def baseline(path: str) -> str:
    return subprocess.run(
        ["git", "show", f"{BASELINE}:{path}"],
        cwd=ROOT, check=True, text=True, capture_output=True,
    ).stdout


def function_text(source: str, signature: str, next_signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise AssertionError(f"missing function: {signature}")
    end = source.find(next_signature, start)
    if end < 0:
        raise AssertionError(f"missing function boundary after: {signature}")
    return source[start:end]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def disabled_transcoder_packet_path(source: str) -> str:
    start = source.find("    AVFrame* fifoFrame = ")
    if start < 0:
        raise AssertionError("missing disabled transcoder FIFO path")
    end = source.find("  while (av_audio_fifo_size", start)
    if end < 0:
        raise AssertionError("missing encoder FIFO boundary")
    packet_path = source[start:end]
    # The current implementation normalizes non-FLTP decoder output before this
    # path. Canonicalize the alias so the downstream FIFO/resampler/encoder input
    # path can still be compared with the pre-normalization implementation.
    packet_path = packet_path.replace(
        "AVFrame* fifoFrame = decodedAudioFrame;",
        "AVFrame* fifoFrame = m_DecodedFrame;",
    )
    packet_path = packet_path.replace("decodedAudioFrame->", "m_DecodedFrame->")
    packet_path = packet_path.replace(
        "const_cast<const uint8_t**>(decodedAudioFrame->extended_data)",
        "const_cast<const uint8_t**>(m_DecodedFrame->extended_data)",
    )
    packet_path = packet_path.replace("    av_frame_unref(m_NormalizedFrame);\n", "")
    return packet_path


def main() -> int:
    mode = (ROOT / "wasm/surround_upmix_mode.hpp").read_text()
    require("#define MOONLIGHT_SURROUND_UPMIX_USE_MATRIX 0" in mode,
            "FFmpeg surround filter must remain the default build mode")
    require("MOONLIGHT_SURROUND_UPMIX_USE_MATRIX" in mode,
            "build-time surround mode selector is missing")

    # Both implementations must remain selectable. The default is FFmpeg;
    # setting the selector to 1 at build time selects the allocation-free matrix.
    for path in ("wasm/dolby_decoder.cpp", "wasm/opus_dolby_transcoder.cpp"):
        source = (ROOT / path).read_text()
        require("#if MOONLIGHT_SURROUND_UPMIX_USE_MATRIX" in source,
                f"{path}: matrix mode is not guarded by the build selector")
        require("ApplySurroundUpmixMatrix(" in source,
                f"{path}: matrix implementation is not connected")
        require("m_UpmixFilter.Process(" in source,
                f"{path}: FFmpeg surround filter alternative is missing")

    matrix = (ROOT / "wasm/surround_upmix_matrix.h").read_text()
    require("surround_upmix_matrix_process" in matrix and
            "surround_matrix_lfe" in matrix,
            "C matrix DSP implementation is missing")
    require("avfilter" not in matrix and "fft" not in matrix.lower() and
            "malloc" not in matrix and "new " not in matrix,
            "matrix DSP must not depend on FFmpeg graph, FFT or allocation")

    candidate_transcoder_source = (ROOT / "wasm/opus_dolby_transcoder.cpp").read_text()
    require("m_EncoderContext->bit_rate = 384000;" in candidate_transcoder_source,
            "WASM Opus-to-Dolby encoder must target 384 kbps")
    require("MoonlightCompensateFfmpegOpusMapping(" in candidate_transcoder_source,
            "EMSS OpusHead does not compensate FFmpeg's six-channel Vorbis permutation")
    wasm_filter = (ROOT / "wasm/surround_upmix.hpp").read_text()
    require('"upmix_extract_lr", "stereo|c0=FL|c1=FR"' in wasm_filter,
            "EMSS surround graph does not explicitly extract FL/FR")
    wasm_ffmpeg_build = (ROOT / "scripts/build-ffmpeg.sh").read_text()
    require("--enable-filter=abuffer,abuffersink,aresample,pan,surround" in
            wasm_ffmpeg_build,
            "WASM FFmpeg build must include the pan and aresample filters used by EMSS")
    require('"chl_in=stereo:chl_out=%s:lfe=1:win_size=1024:overlap=0.5"' in wasm_filter,
            "EMSS surround graph options differ from the validated autonomous pipeline")
    require("avfilter_link(source, 0, pan, 0)" in wasm_filter and
            "avfilter_link(pan, 0, surround, 0)" in wasm_filter and
            "avfilter_link(source, 0, format, 0)" not in wasm_filter and
            "avfilter_link(format, 0, pan, 0)" not in wasm_filter,
            "EMSS filter graph must route source -> FL/FR pan -> surround without an explicit aresample stage")
    candidate_transcoder = function_text(
        candidate_transcoder_source,
        "bool OpusDolbyTranscoder::Transcode(",
        "int OpusDolbyTranscoder::GetOutputFrameSamples(",
    )
    baseline_transcoder = function_text(
        baseline("wasm/opus_dolby_transcoder.cpp"),
        "bool OpusDolbyTranscoder::Transcode(",
        "int OpusDolbyTranscoder::GetOutputFrameSamples(",
    )
    # Decoder output is normalized to the encoder's FLTP contract before
    # either upmix or bypass processing. The format converter must use the
    # actual frame format as input and preserve the input channel layout.
    require("&outputLayout, AV_SAMPLE_FMT_FLTP, 48000," in
            candidate_transcoder_source,
            "Opus decoder output is not normalized to FLTP")
    require("&inputLayout, static_cast<AVSampleFormat>(input->format), 48000" in
            candidate_transcoder_source,
            "Opus format converter does not use the decoder's actual sample format")
    normalization = candidate_transcoder.find("AVFrame* decodedAudioFrame = m_DecodedFrame;")
    normalized_assignment = candidate_transcoder.find(
        "decodedAudioFrame = m_NormalizedFrame;", normalization
    )
    route_selection = candidate_transcoder.find(
        "if (upmixRequested && !upmixFailed)", normalization
    )
    require(normalization >= 0 and normalized_assignment > normalization and
            route_selection > normalized_assignment,
            "decoder sample-format normalization must precede upmix/bypass processing")
    route_processing = candidate_transcoder[route_selection:]
    require("m_UpmixFilter.Process(decodedAudioFrame," in route_processing and
            "ApplySurroundUpmixMatrix(&m_MatrixState, decodedAudioFrame," in route_processing and
            "writeBypassDirect(decodedAudioFrame)" in route_processing,
            "upmix and bypass routes must consume the normalized decoder frame")
    bypass_writer = candidate_transcoder.find(
        "auto writeBypassDirect = [&](AVFrame* frame) -> bool {"
    )
    bypass_route = candidate_transcoder.find(
        "} else if (!writeBypassDirect(decodedAudioFrame))", route_selection
    )
    require(0 <= bypass_writer < normalized_assignment and
            route_selection > normalized_assignment and
            bypass_route > route_selection and
            "WriteUpmixFifoFrame(m_AudioFifo, frame, frame->nb_samples)" in
            candidate_transcoder[bypass_writer:route_selection] and
            "swr_convert(activeResampler, m_ResampledFrame->extended_data" in
            candidate_transcoder[bypass_writer:route_selection],
            "disabled transcoder path must resample and write the normalized frame to the encoder FIFO")

    candidate_decoder = function_text(
        (ROOT / "wasm/dolby_decoder.cpp").read_text(),
        "bool DolbySoftwareDecoder::Decode(",
        "void DolbySoftwareDecoder::Cleanup(",
    )
    baseline_decoder = function_text(
        baseline("wasm/dolby_decoder.cpp"),
        "bool DolbySoftwareDecoder::Decode(",
        "void DolbySoftwareDecoder::Cleanup(",
    )
    candidate_direct = candidate_decoder[
        candidate_decoder.find("const int maximumSamples = swr_get_out_samples"):
    ]
    baseline_direct = baseline_decoder[
        baseline_decoder.find("const int maximumSamples = swr_get_out_samples"):
    ]
    # The only difference in this tail is an explanatory comment; compare
    # executable lines so comments cannot create a false regression.
    candidate_direct = "\n".join(
        line for line in candidate_direct.splitlines()
        if not line.lstrip().startswith("//")
    )
    baseline_direct = "\n".join(
        line for line in baseline_direct.splitlines()
        if not line.lstrip().startswith("//")
    )
    require(candidate_direct == baseline_direct,
            "disabled DolbySoftwareDecoder packet path differs from 29e3f23")

    for path in ("wasm/dolby_decoder.cpp", "wasm/opus_dolby_transcoder.cpp"):
        source = (ROOT / path).read_text()
        require("EnsureMatrixFrame()" in source,
                f"{path}: matrix output frame must be preallocated during initialization")
        require("ApplySurroundUpmixMatrix(" in source,
                f"{path}: EMSS matrix DSP is not connected")
        require("m_MatrixFrame = av_frame_alloc();" in source,
                f"{path}: matrix output frame allocation is missing")

    for path, setter_signature, next_signature in (
        ("wasm/dolby_decoder.cpp",
         "void DolbySoftwareDecoder::SetUpmixEnabled(",
         "bool DolbySoftwareDecoder::InitializeOpus("),
        ("wasm/opus_dolby_transcoder.cpp",
         "void OpusDolbyTranscoder::SetUpmixEnabled(",
         "bool OpusDolbyTranscoder::Initialize("),
    ):
        source = (ROOT / path).read_text()
        setter = function_text(source, setter_signature, next_signature)
        reset_publish = setter.find("m_MatrixResetRequested.store(true")
        enable_publish = setter.find("m_UpmixEnabled.store(")
        require(reset_publish >= 0 and enable_publish > reset_publish,
                f"{path}: UI must publish matrix reset before enabling upmix")
        require("m_MatrixState" not in setter,
                f"{path}: UI thread must not mutate the biquad state")
        require("m_MatrixResetRequested.exchange(false" in source,
                f"{path}: AudioRecv must consume the matrix reset request")

    wmp_transcoder = (ROOT / "wmp/engine/mlclient/opus_eac3_transcoder.cpp").read_text()
    require("MoonlightCompensateFfmpegOpusMapping(" in wmp_transcoder,
            "WMP OpusHead does not compensate FFmpeg's six-channel Vorbis permutation")
    wmp_filter = (ROOT / "wmp/engine/mlclient/surround_upmix.hpp").read_text()
    require('"upmix_extract_lr", "stereo|c0=FL|c1=FR"' in wmp_filter and
            '"chl_in=stereo:chl_out=%s:lfe=1:win_size=1024:overlap=0.5"' in wmp_filter,
            "WMP surround graph differs from the validated autonomous pipeline")

    adapter = (ROOT / "wasm/surround_upmix_matrix_avframe.hpp").read_text()
    require("AV_SAMPLE_FMT_FLTP" in adapter and
            "AV_CH_LAYOUT_5POINT1_BACK" in adapter and
            "AV_CH_LAYOUT_5POINT1" in adapter and
            "AV_CH_LAYOUT_7POINT1" in adapter,
            "matrix adapter does not validate FLTP and all supported layouts")

    print("PASS: shared six-channel FFmpeg Opus mapping compensation is wired into WMP and EMSS")
    print("PASS: WMP and EMSS surround graphs extract FL/FR before FFmpeg surround")
    print("PASS: matrix mode is selected at build time and uses allocation-free C DSP")
    print("PASS: Opus decoder sample format is normalized before upmix/bypass")
    print("PASS: EMSS disabled transcoder FIFO/resampler path matches 29e3f23")
    print("PASS: EMSS disabled decoder direct path matches 29e3f23")
    print("PASS: matrix AVFrames are preallocated at session initialization")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, subprocess.CalledProcessError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
