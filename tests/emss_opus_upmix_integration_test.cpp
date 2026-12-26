#include "Limelight.h"
#include "dolby_decoder.hpp"
#include "opus_dolby_transcoder.hpp"
#include "../moonlight-common-c/src/FfmpegOpusMapping.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <opus_multistream.h>
}

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kSampleRate = 48000;
constexpr int kFrameSamples = 960;

void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct OpusFixture {
  OPUS_MULTISTREAM_CONFIGURATION config{};
  std::vector<std::vector<uint8_t>> packets;
};

OpusFixture MakeOpusFixture(int channels, int packetCount, bool stereoProgramme = false) {
  Check(channels == 2 || channels == 6 || channels == 8,
    "fixture channel count must be stereo, 5.1 or 7.1");

  OpusFixture fixture;
  fixture.config.sampleRate = kSampleRate;
  fixture.config.channelCount = channels;
  fixture.config.streams = channels == 2 ? 1 : (channels == 6 ? 4 : 5);
  fixture.config.coupledStreams = channels == 2 ? 1 : (channels == 6 ? 2 : 3);
  fixture.config.samplesPerFrame = kFrameSamples;
  for (int channel = 0; channel < channels; ++channel) {
    fixture.config.mapping[channel] = static_cast<unsigned char>(channel);
  }

  int error = OPUS_OK;
  OpusEncoder* stereoEncoder = nullptr;
  OpusMSEncoder* multistreamEncoder = nullptr;
  if (channels == 2) {
    stereoEncoder = opus_encoder_create(
      kSampleRate, channels, OPUS_APPLICATION_AUDIO, &error);
    Check(stereoEncoder != nullptr && error == OPUS_OK,
      "create stereo Opus fixture encoder");
  } else {
    multistreamEncoder = opus_multistream_encoder_create(
      kSampleRate, channels, fixture.config.streams, fixture.config.coupledStreams,
      fixture.config.mapping, OPUS_APPLICATION_AUDIO, &error);
    Check(multistreamEncoder != nullptr && error == OPUS_OK,
      "create Opus multistream fixture encoder");
  }

  std::vector<float> input(static_cast<size_t>(kFrameSamples) * channels);
  std::vector<unsigned char> packet(8192);
  fixture.packets.reserve(static_cast<size_t>(packetCount));
  for (int frame = 0; frame < packetCount; ++frame) {
    for (int sample = 0; sample < kFrameSamples; ++sample) {
      for (int channel = 0; channel < channels; ++channel) {
        const int64_t absolute = static_cast<int64_t>(frame) * kFrameSamples + sample;
        if (stereoProgramme) {
          if (channel < 2) {
            const double phase = 2.0 * 3.14159265358979323846 * 440.0 *
              absolute / kSampleRate + (channel == 1 ? 3.14159265358979323846 / 2.0 : 0.0);
            const double bassPhase = 2.0 * 3.14159265358979323846 * 80.0 *
              absolute / kSampleRate + (channel == 1 ? 3.14159265358979323846 / 2.0 : 0.0);
            input[static_cast<size_t>(sample) * channels + channel] =
              static_cast<float>(0.25 * std::sin(phase) + 0.15 * std::sin(bassPhase));
          } else {
            input[static_cast<size_t>(sample) * channels + channel] = 0.0f;
          }
        } else {
          const double frequency = 180.0 + channel * 73.0;
          const double phase = absolute * frequency * 6.283185307179586 / kSampleRate;
          input[static_cast<size_t>(sample) * channels + channel] =
            static_cast<float>(0.12 * std::sin(phase));
        }
      }
    }
    const int packetSize = channels == 2
      ? opus_encode_float(stereoEncoder, input.data(), kFrameSamples, packet.data(),
          static_cast<opus_int32>(packet.size()))
      : opus_multistream_encode_float(multistreamEncoder, input.data(), kFrameSamples,
          packet.data(), static_cast<opus_int32>(packet.size()));
    Check(packetSize > 0, "encode Opus fixture packet");
    fixture.packets.emplace_back(packet.begin(), packet.begin() + packetSize);
  }

  if (stereoEncoder != nullptr) opus_encoder_destroy(stereoEncoder);
  if (multistreamEncoder != nullptr) opus_multistream_encoder_destroy(multistreamEncoder);
  return fixture;
}

std::vector<int16_t> RunPcmDecode(const OpusFixture& fixture, bool upmixEnabled) {
  DolbySoftwareDecoder decoder;
  Check(decoder.InitializeOpus(
    kSampleRate, fixture.config.channelCount, fixture.config.channelCount,
    fixture.config.streams, fixture.config.coupledStreams, fixture.config.mapping,
    fixture.config.channelCount == 6 ? DolbyOpusOutputLayout::FiveOne : DolbyOpusOutputLayout::SevenOne),
    "initialize EMSS Opus-to-PCM decoder");
  decoder.SetUpmixEnabled(upmixEnabled);

  std::vector<int16_t> captured;
  for (size_t packetIndex = 0; packetIndex < fixture.packets.size(); ++packetIndex) {
    // Exercise live on -> off -> on -> off transitions. The first packet
    // after each disable must flush the filter's pending DSP hop before
    // bypass PCM is appended, without losing or duplicating samples.
    if (upmixEnabled && packetIndex == 6) decoder.SetUpmixEnabled(false);
    if (upmixEnabled && packetIndex == 7) decoder.SetUpmixEnabled(true);
    if (upmixEnabled && packetIndex + 1 == fixture.packets.size())
      decoder.SetUpmixEnabled(false);

    const auto& packet = fixture.packets[packetIndex];
    std::vector<int16_t> pcm;
    int samplesPerChannel = 0;
    if (!decoder.Decode(packet.data(), static_cast<int>(packet.size()),
        pcm, samplesPerChannel)) {
      std::fprintf(stderr,
        "EMSS PCM decode failed: channels=%d upmix=%d packet=%zu\n",
        fixture.config.channelCount, upmixEnabled ? 1 : 0, packetIndex);
      Check(false, "decode Opus packet through EMSS PCM route");
    }
    if (samplesPerChannel == 0) {
      Check(pcm.empty(), "PCM route returned samples without a sample count");
      continue;
    }
    Check(pcm.size() == static_cast<size_t>(samplesPerChannel) *
      fixture.config.channelCount, "PCM route output channel count");
    captured.insert(captured.end(), pcm.begin(), pcm.end());
  }
  decoder.Cleanup();
  Check(!captured.empty(), "EMSS Opus-to-PCM route produced no PCM");
  return captured;
}

bool TryRunDolbyTranscode(
  const OpusFixture& fixture,
  bool upmixEnabled,
  bool useBackSurround,
  std::vector<std::vector<uint8_t>>& encoded,
  bool& initialized,
  int* failedPacketIndex = nullptr,
  bool* allPacketsTranscoded = nullptr
) {
  initialized = false;
  if (failedPacketIndex != nullptr) *failedPacketIndex = -1;
  if (allPacketsTranscoded != nullptr) *allPacketsTranscoded = false;
  OpusDolbyTranscoder transcoder;
  if (!transcoder.Initialize(&fixture.config, 6, useBackSurround, true)) {
    return false;
  }
  initialized = true;
  Check(transcoder.GetOutputFrameSamples() > 0,
    "E-AC-3 encoder did not expose a frame size");
  transcoder.SetUpmixEnabled(upmixEnabled);

  for (size_t packetIndex = 0; packetIndex < fixture.packets.size(); ++packetIndex) {
    const auto& packet = fixture.packets[packetIndex];
    std::vector<std::vector<uint8_t>> output;
    if (!transcoder.Transcode(packet.data(), static_cast<int>(packet.size()),
        output)) {
      if (failedPacketIndex != nullptr) *failedPacketIndex = static_cast<int>(packetIndex);
      transcoder.Cleanup();
      return false;
    }
    encoded.insert(encoded.end(), output.begin(), output.end());
  }
  if (allPacketsTranscoded != nullptr) *allPacketsTranscoded = true;
  transcoder.Cleanup();
  return !encoded.empty();
}

static void PrintStageError(const char* stage, int packetIndex, int error) {
  char errorText[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, errorText, sizeof(errorText));
  if (packetIndex >= 0) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: packet %d: %s failed: %s (%d)\n",
      packetIndex + 1, stage, errorText, error);
  } else {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: initialization: %s failed: %s (%d)\n",
      stage, errorText, error);
  }
}

// Rebuild the same FFmpeg stages used by OpusDolbyTranscoder, but report the
// first failing operation directly. This intentionally stays in the harness.
static bool RunIndependentPipelineDiagnostic(
  const OpusFixture& fixture,
  bool useBackSurround
) {
  const uint64_t inputMask = fixture.config.channelCount == 8
    ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK;
  const uint64_t outputMask = useBackSurround
    ? AV_CH_LAYOUT_5POINT1_BACK : AV_CH_LAYOUT_5POINT1;
  AVCodecContext* decoder = nullptr;
  AVCodecContext* encoder = nullptr;
  AVFrame* decodedFrame = nullptr;
  AVFrame* convertedFrame = nullptr;
  AVFrame* encodeFrame = nullptr;
  AVPacket* encodedPacket = nullptr;
  AVAudioFifo* fifo = nullptr;
  SwrContext* resampler = nullptr;
  AVChannelLayout inputLayout = {};
  AVChannelLayout outputLayout = {};
  bool success = false;
  int decodedFrameCount = 0;
  int encodedPacketCount = 0;
  int64_t nextEncoderPts = 0;

  const AVCodec* decoderCodec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  const AVCodec* encoderCodec = avcodec_find_encoder(AV_CODEC_ID_EAC3);
  if (decoderCodec == nullptr || encoderCodec == nullptr) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: required Opus decoder or E-AC-3 encoder unavailable\n");
    goto cleanup;
  }
  decoder = avcodec_alloc_context3(decoderCodec);
  decodedFrame = av_frame_alloc();
  if (decoder == nullptr || decodedFrame == nullptr) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: allocate Opus decoder resources failed\n");
    goto cleanup;
  }

  {
    const int extradataSize = fixture.config.channelCount == 2
      ? 19 : 21 + fixture.config.channelCount;
    decoder->extradata = static_cast<uint8_t*>(
      av_mallocz(static_cast<size_t>(extradataSize) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (decoder->extradata == nullptr) {
      std::fprintf(stderr, "STAGE DIAGNOSTIC: allocate OpusHead extradata failed\n");
      goto cleanup;
    }
    decoder->extradata_size = extradataSize;
    uint8_t* head = decoder->extradata;
    std::memcpy(head, "OpusHead", 8);
    head[8] = 1;
    head[9] = static_cast<uint8_t>(fixture.config.channelCount);
    head[10] = 0;
    head[11] = 0;
    head[12] = 0x80;
    head[13] = 0xBB;
    head[14] = 0;
    head[15] = 0;
    head[16] = 0;
    head[17] = 0;
    head[18] = fixture.config.channelCount == 2 ? 0 : 255;
    if (fixture.config.channelCount > 2) {
      head[19] = static_cast<uint8_t>(fixture.config.streams);
      head[20] = static_cast<uint8_t>(fixture.config.coupledStreams);
      uint8_t compensatedMapping[8] = {};
      if (!MoonlightCompensateFfmpegOpusMapping(
            fixture.config.mapping, compensatedMapping,
            fixture.config.channelCount,
            fixture.config.streams + fixture.config.coupledStreams)) {
        std::fprintf(stderr, "STAGE DIAGNOSTIC: invalid Opus mapping in independent pipeline\n");
        goto cleanup;
      }
      for (int i = 0; i < fixture.config.channelCount; ++i) {
        head[21 + i] = compensatedMapping[i];
      }
    }
  }
  decoder->thread_count = 1;
  decoder->sample_rate = kSampleRate;
  {
    const int result = avcodec_open2(decoder, decoderCodec, nullptr);
    if (result < 0) {
      PrintStageError("avcodec_open2(Opus)", -1, result);
      goto cleanup;
    }
  }

  if (av_channel_layout_from_mask(&inputLayout, inputMask) < 0 ||
      av_channel_layout_from_mask(&outputLayout, outputMask) < 0) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: create input/output channel layouts failed\n");
    goto cleanup;
  }
  encoder = avcodec_alloc_context3(encoderCodec);
  encodeFrame = av_frame_alloc();
  convertedFrame = av_frame_alloc();
  encodedPacket = av_packet_alloc();
  if (encoder == nullptr || encodeFrame == nullptr ||
      convertedFrame == nullptr || encodedPacket == nullptr) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: allocate E-AC-3 encoder resources failed\n");
    goto cleanup;
  }
  encoder->sample_fmt = AV_SAMPLE_FMT_FLTP;
  encoder->sample_rate = kSampleRate;
  if (av_channel_layout_copy(&encoder->ch_layout, &outputLayout) < 0) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: copy E-AC-3 channel layout failed\n");
    goto cleanup;
  }
  encoder->time_base = AVRational{1, kSampleRate};
  encoder->bit_rate = 384000;
  encoder->thread_count = 1;
  {
    const int result = avcodec_open2(encoder, encoderCodec, nullptr);
    if (result < 0) {
      PrintStageError("avcodec_open2(E-AC-3)", -1, result);
      goto cleanup;
    }
  }
  if (encoder->frame_size <= 0) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: E-AC-3 encoder returned invalid frame_size=%d\n",
      encoder->frame_size);
    goto cleanup;
  }
  fifo = av_audio_fifo_alloc(encoder->sample_fmt,
    encoder->ch_layout.nb_channels, encoder->frame_size * 2);
  if (fifo == nullptr) {
    std::fprintf(stderr, "STAGE DIAGNOSTIC: allocate audio FIFO failed\n");
    goto cleanup;
  }

  for (size_t packetIndex = 0; packetIndex < fixture.packets.size(); ++packetIndex) {
    const auto& bytes = fixture.packets[packetIndex];
    AVPacket* inputPacket = av_packet_alloc();
    if (inputPacket == nullptr) {
      std::fprintf(stderr, "STAGE DIAGNOSTIC: packet %zu: allocate Opus AVPacket failed\n",
        packetIndex + 1);
      goto cleanup;
    }
    int result = av_new_packet(inputPacket, static_cast<int>(bytes.size()));
    if (result < 0) {
      PrintStageError("av_new_packet(Opus)", static_cast<int>(packetIndex), result);
      av_packet_free(&inputPacket);
      goto cleanup;
    }
    std::memcpy(inputPacket->data, bytes.data(), bytes.size());
    result = avcodec_send_packet(decoder, inputPacket);
    av_packet_free(&inputPacket);
    if (result < 0) {
      PrintStageError("avcodec_send_packet(Opus)", static_cast<int>(packetIndex), result);
      goto cleanup;
    }

    while (true) {
      result = avcodec_receive_frame(decoder, decodedFrame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      if (result < 0) {
        PrintStageError("avcodec_receive_frame(Opus)", static_cast<int>(packetIndex), result);
        goto cleanup;
      }
      if (av_get_bytes_per_sample(static_cast<AVSampleFormat>(decodedFrame->format)) <= 0 ||
          decodedFrame->ch_layout.nb_channels != fixture.config.channelCount ||
          decodedFrame->sample_rate != kSampleRate || decodedFrame->nb_samples <= 0) {
        std::fprintf(stderr,
          "STAGE DIAGNOSTIC: packet %zu: decoded frame contract mismatch: format=%d channels=%d rate=%d samples=%d\n",
          packetIndex + 1, decodedFrame->format, decodedFrame->ch_layout.nb_channels,
          decodedFrame->sample_rate, decodedFrame->nb_samples);
        goto cleanup;
      }
      ++decodedFrameCount;
      av_channel_layout_uninit(&decodedFrame->ch_layout);
      if (av_channel_layout_copy(&decodedFrame->ch_layout, &inputLayout) < 0) {
        std::fprintf(stderr, "STAGE DIAGNOSTIC: packet %zu: assign decoded input layout failed\n",
          packetIndex + 1);
        goto cleanup;
      }

      if (resampler == nullptr &&
          (decodedFrame->format != AV_SAMPLE_FMT_FLTP || inputMask != outputMask)) {
        result = swr_alloc_set_opts2(
          &resampler, &outputLayout, AV_SAMPLE_FMT_FLTP, kSampleRate,
          &inputLayout, static_cast<AVSampleFormat>(decodedFrame->format),
          kSampleRate, 0, nullptr);
        if (result < 0 || resampler == nullptr) {
          PrintStageError("swr_alloc_set_opts2", static_cast<int>(packetIndex),
            result < 0 ? result : AVERROR(ENOMEM));
          goto cleanup;
        }
        result = swr_init(resampler);
        if (result < 0) {
          PrintStageError("swr_init", static_cast<int>(packetIndex), result);
          goto cleanup;
        }
      }

      AVFrame* fifoFrame = decodedFrame;
      if (resampler != nullptr) {
        const int maximumSamples = swr_get_out_samples(resampler, decodedFrame->nb_samples);
        if (maximumSamples <= 0) {
          std::fprintf(stderr,
            "STAGE DIAGNOSTIC: packet %zu: swr_get_out_samples returned %d for %d input samples\n",
            packetIndex + 1, maximumSamples, decodedFrame->nb_samples);
          goto cleanup;
        }
        av_frame_unref(convertedFrame);
        convertedFrame->format = AV_SAMPLE_FMT_FLTP;
        convertedFrame->sample_rate = kSampleRate;
        if (av_channel_layout_copy(&convertedFrame->ch_layout, &outputLayout) < 0) {
          std::fprintf(stderr, "STAGE DIAGNOSTIC: packet %zu: assign resampled output layout failed\n",
            packetIndex + 1);
          goto cleanup;
        }
        convertedFrame->nb_samples = maximumSamples;
        result = av_frame_get_buffer(convertedFrame, 0);
        if (result < 0) {
          PrintStageError("av_frame_get_buffer(resampled)", static_cast<int>(packetIndex), result);
          goto cleanup;
        }
        const int convertedSamples = swr_convert(
          resampler, convertedFrame->extended_data, maximumSamples,
          const_cast<const uint8_t**>(decodedFrame->extended_data),
          decodedFrame->nb_samples);
        if (convertedSamples <= 0) {
          std::fprintf(stderr,
            "STAGE DIAGNOSTIC: packet %zu: swr_convert returned %d (input samples=%d, capacity=%d)\n",
            packetIndex + 1, convertedSamples, decodedFrame->nb_samples, maximumSamples);
          goto cleanup;
        }
        convertedFrame->nb_samples = convertedSamples;
        fifoFrame = convertedFrame;
      }

      result = av_audio_fifo_realloc(fifo,
        av_audio_fifo_size(fifo) + fifoFrame->nb_samples);
      if (result < 0) {
        PrintStageError("av_audio_fifo_realloc", static_cast<int>(packetIndex), result);
        goto cleanup;
      }
      const int written = av_audio_fifo_write(fifo,
        reinterpret_cast<void**>(fifoFrame->extended_data), fifoFrame->nb_samples);
      if (written != fifoFrame->nb_samples) {
        std::fprintf(stderr,
          "STAGE DIAGNOSTIC: packet %zu: audio FIFO wrote %d of %d samples\n",
          packetIndex + 1, written, fifoFrame->nb_samples);
        goto cleanup;
      }
      av_frame_unref(decodedFrame);
      if (fifoFrame == convertedFrame) av_frame_unref(convertedFrame);
    }

    while (av_audio_fifo_size(fifo) >= encoder->frame_size) {
      av_frame_unref(encodeFrame);
      encodeFrame->format = encoder->sample_fmt;
      encodeFrame->sample_rate = encoder->sample_rate;
      if (av_channel_layout_copy(&encodeFrame->ch_layout, &outputLayout) < 0) {
        std::fprintf(stderr, "STAGE DIAGNOSTIC: packet %zu: assign encoder frame layout failed\n",
          packetIndex + 1);
        goto cleanup;
      }
      encodeFrame->nb_samples = encoder->frame_size;
      encodeFrame->pts = nextEncoderPts;
      result = av_frame_get_buffer(encodeFrame, 0);
      if (result < 0) {
        PrintStageError("av_frame_get_buffer(encoder)", static_cast<int>(packetIndex), result);
        goto cleanup;
      }
      const int read = av_audio_fifo_read(fifo,
        reinterpret_cast<void**>(encodeFrame->extended_data), encodeFrame->nb_samples);
      if (read != encodeFrame->nb_samples) {
        std::fprintf(stderr,
          "STAGE DIAGNOSTIC: packet %zu: audio FIFO read %d of %d samples\n",
          packetIndex + 1, read, encodeFrame->nb_samples);
        goto cleanup;
      }
      result = avcodec_send_frame(encoder, encodeFrame);
      if (result < 0) {
        PrintStageError("avcodec_send_frame(E-AC-3)", static_cast<int>(packetIndex), result);
        goto cleanup;
      }
      nextEncoderPts += encodeFrame->nb_samples;
      while (true) {
        result = avcodec_receive_packet(encoder, encodedPacket);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
        if (result < 0) {
          PrintStageError("avcodec_receive_packet(E-AC-3)", static_cast<int>(packetIndex), result);
          goto cleanup;
        }
        if (encodedPacket->size <= 0) {
          std::fprintf(stderr, "STAGE DIAGNOSTIC: packet %zu: E-AC-3 encoder emitted empty packet\n",
            packetIndex + 1);
          goto cleanup;
        }
        ++encodedPacketCount;
        av_packet_unref(encodedPacket);
      }
    }
  }

  if (decodedFrameCount == 0 || encodedPacketCount == 0) {
    std::fprintf(stderr,
      "STAGE DIAGNOSTIC: pipeline completed without usable output (decoded frames=%d, encoded packets=%d)\n",
      decodedFrameCount, encodedPacketCount);
    goto cleanup;
  }
  std::fprintf(stderr,
    "STAGE DIAGNOSTIC: all %zu Opus packets passed decode, %s, FIFO and E-AC-3 encode stages (decoded frames=%d, encoded packets=%d); FIFO retains %d samples\n",
    fixture.packets.size(), resampler != nullptr ? "SWR conversion" : "no resampling",
    decodedFrameCount, encodedPacketCount, av_audio_fifo_size(fifo));
  success = true;

cleanup:
  av_audio_fifo_free(fifo);
  av_packet_free(&encodedPacket);
  av_frame_free(&encodeFrame);
  av_frame_free(&convertedFrame);
  av_frame_free(&decodedFrame);
  avcodec_free_context(&encoder);
  avcodec_free_context(&decoder);
  swr_free(&resampler);
  av_channel_layout_uninit(&inputLayout);
  av_channel_layout_uninit(&outputLayout);
  return success;
}

void TestOpusPreSkipAndPacketTrim() {
  const OpusFixture fixture = MakeOpusFixture(6, 2);
  DolbySoftwareDecoder decoder;
  Check(decoder.InitializeOpus(
      kSampleRate, fixture.config.channelCount, fixture.config.channelCount,
      fixture.config.streams, fixture.config.coupledStreams, fixture.config.mapping,
      DolbyOpusOutputLayout::FiveOne, 120),
    "initialize Opus decoder with the fixture pre-skip");
  decoder.SetUpmixEnabled(false);

  std::vector<int16_t> firstPcm;
  int firstSamples = 0;
  Check(decoder.Decode(fixture.packets[0].data(),
      static_cast<int>(fixture.packets[0].size()), firstPcm,
      firstSamples, 0, 0), "decode first Opus packet with pre-skip");
  Check(firstSamples == kFrameSamples - 120,
    "OpusHead pre-skip must remove exactly 120 initial samples");

  std::vector<int16_t> lastPcm;
  int lastSamples = 0;
  Check(decoder.Decode(fixture.packets[1].data(),
      static_cast<int>(fixture.packets[1].size()), lastPcm,
      lastSamples, 0, 172), "decode final Opus packet with discard padding");
  Check(lastSamples == kFrameSamples - 172,
    "packet discard padding must remove exactly 172 final samples");
  decoder.Cleanup();
}

std::vector<std::vector<uint8_t>> RunDolbyTranscode(
  const OpusFixture& fixture, bool upmixEnabled, bool useBackSurround = false) {
  std::vector<std::vector<uint8_t>> encoded;
  bool initialized = false;
  int failedPacketIndex = -1;
  const bool succeeded = TryRunDolbyTranscode(
    fixture, upmixEnabled, useBackSurround, encoded, initialized,
    &failedPacketIndex);
  Check(initialized, "initialize EMSS Opus-to-E-AC-3 5.1 transcoder");
  if (!succeeded && failedPacketIndex >= 0) {
    std::fprintf(stderr,
      "STAGE DIAGNOSTIC: independently replaying the complete Opus -> SWR -> FIFO -> E-AC-3 pipeline\n");
    RunIndependentPipelineDiagnostic(fixture, useBackSurround);
    std::fprintf(stderr,
      "DIAGNOSTIC: Opus-to-E-AC-3 Transcode failed on packet %d of %zu; replaying it in a fresh transcoder with FFmpeg debug logging\n",
      failedPacketIndex + 1, fixture.packets.size());

    OpusFixture replayFixture;
    replayFixture.config = fixture.config;
    replayFixture.packets.push_back(fixture.packets[static_cast<size_t>(failedPacketIndex)]);
    std::vector<std::vector<uint8_t>> replayOutput;
    bool replayInitialized = false;
    bool replayTranscoded = false;
    int replayFailedPacketIndex = -1;
    const int previousLogLevel = av_log_get_level();
    av_log_set_level(AV_LOG_DEBUG);
    const bool replayProducedOutput = TryRunDolbyTranscode(
      replayFixture, upmixEnabled, useBackSurround, replayOutput,
      replayInitialized, &replayFailedPacketIndex, &replayTranscoded);
    av_log_set_level(previousLogLevel);

    if (!replayInitialized) {
      std::fprintf(stderr, "DIAGNOSTIC: fresh transcoder could not initialize for packet replay\n");
    } else if (replayTranscoded) {
      std::fprintf(stderr,
        "DIAGNOSTIC: packet %d replayed successfully in a fresh transcoder (%zu encoded packets emitted)\n",
        failedPacketIndex + 1, replayOutput.size());
    } else {
      std::fprintf(stderr,
        "DIAGNOSTIC: packet %d also failed in a fresh transcoder\n",
        failedPacketIndex + 1);
    }
    (void)replayProducedOutput;
    (void)replayFailedPacketIndex;
  }
  Check(succeeded, useBackSurround
    ? "transcode Opus packet to E-AC-3 5.1 back without layout resampling"
    : "transcode Opus packet to E-AC-3 5.1 side with layout resampling");
  return encoded;
}

int DecodeEac3ChannelCount(const std::vector<std::vector<uint8_t>>& packets) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "find E-AC-3 decoder for output verification");
  AVCodecContext* context = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(context != nullptr && frame != nullptr, "allocate E-AC-3 verification decoder");
  Check(avcodec_open2(context, codec, nullptr) >= 0,
    "open E-AC-3 verification decoder");

  int decodedFrames = 0;
  int decodedChannels = 0;
  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr && av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate E-AC-3 verification packet");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sendResult = avcodec_send_packet(context, packet);
    av_packet_free(&packet);
    Check(sendResult >= 0, "submit E-AC-3 output to verification decoder");

    while (true) {
      const int result = avcodec_receive_frame(context, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      Check(result >= 0, "decode E-AC-3 output access unit");
      decodedChannels = frame->ch_layout.nb_channels;
      ++decodedFrames;
      av_frame_unref(frame);
    }
  }

  av_frame_free(&frame);
  avcodec_free_context(&context);
  Check(decodedFrames > 0, "E-AC-3 output could not be decoded");
  return decodedChannels;
}

bool SamePackets(
  const std::vector<std::vector<uint8_t>>& left,
  const std::vector<std::vector<uint8_t>>& right) {
  return left == right;
}

void TestPcmRoute(int channels) {
  const OpusFixture fixture = MakeOpusFixture(channels, 12);
  const auto bypass = RunPcmDecode(fixture, false);
  const auto upmixed = RunPcmDecode(fixture, true);
  Check(!bypass.empty() && !upmixed.empty(), "PCM route comparison has no samples");
  const size_t compared = std::min(bypass.size(), upmixed.size());
  Check(!std::equal(bypass.begin(), bypass.begin() + compared, upmixed.begin()),
    "manual surround-upmix toggle must alter eligible EMSS PCM output");
  Check(bypass.size() == upmixed.size(),
    "EMSS PCM output size changed when the surround filter was toggled");
  std::printf("PASS: EMSS Opus-to-PCM %d-channel input applies the optional surround filter\n",
    channels);
}

void TestEac3Route(int inputChannels) {
  const OpusFixture fixture = MakeOpusFixture(inputChannels, 16);

  // Independently verify that the decoder's actual sample format is converted
  // to FLTP for both an unchanged channel layout and the normal side layout.
  if (!RunIndependentPipelineDiagnostic(fixture, true)) {
    std::puts("INFO: independent direct-layout pipeline did not complete; this comparison is diagnostic only");
  }
  Check(RunIndependentPipelineDiagnostic(fixture, false),
    "independent Opus-to-E-AC-3 side-layout pipeline");

  // The E-AC-3 encoder must never be initialized with a 7.1 output layout.
  OpusDolbyTranscoder invalidOutput;
  Check(!invalidOutput.Initialize(&fixture.config, 8, false, true),
    "E-AC-3 7.1 output must be rejected");

  // First try to keep the 5.1(back) input layout all the way to the encoder.
  // This bypasses the swresample layout conversion and isolates that stage.
  if (inputChannels == 6) {
    std::vector<std::vector<uint8_t>> backLayoutOutput;
    bool initialized = false;
    const bool backLayoutSucceeded = TryRunDolbyTranscode(
      fixture, false, true, backLayoutOutput, initialized);
    if (!initialized) {
      std::puts("INFO: E-AC-3 encoder rejected 5.1(back); direct-layout comparison unavailable");
    } else if (!backLayoutSucceeded) {
      // This comparison is diagnostic only; keep testing the production side-layout path.
      std::puts("INFO: E-AC-3 5.1(back) direct-layout transcode failed; continuing with 5.1(side) resampling test");
    } else {
      Check(DecodeEac3ChannelCount(backLayoutOutput) == 6,
        "E-AC-3 output without layout resampling is not 5.1");
      std::puts("PASS: EMSS Opus 5.1(back) -> E-AC-3 5.1(back) without layout resampling");
    }
  }

  // The normal production route converts 5.1(back) and 7.1 input to the
  // encoder's 5.1(side) layout through swresample.
  const auto output = RunDolbyTranscode(fixture, false);
  Check(DecodeEac3ChannelCount(output) == 6,
    "E-AC-3 output from multichannel Opus input is not 5.1");

  std::printf("PASS: EMSS Opus %d-channel input -> E-AC-3 5.1 layout conversion\n",
    inputChannels);
}

std::array<double, 6> MeasureEac3ToneAmplitudes(
  const std::vector<std::vector<uint8_t>>& packets, double frequency) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "find E-AC-3 decoder for channel tone verification");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(decoder != nullptr && frame != nullptr, "allocate E-AC-3 tone decoder");
  decoder->thread_count = 1;
  Check(avcodec_open2(decoder, codec, nullptr) >= 0, "open E-AC-3 tone decoder");

  const std::array<enum AVChannel, 6> ids = {
    AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_FRONT_CENTER,
    AV_CHAN_LOW_FREQUENCY, AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT
  };
  std::array<double, 6> inPhase{};
  std::array<double, 6> quadrature{};
  uint64_t sampleOffset = 0;
  auto drain = [&]() {
    while (true) {
      const int result = avcodec_receive_frame(decoder, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      Check(result >= 0, "decode E-AC-3 while measuring channel tones");
      Check(frame->format == AV_SAMPLE_FMT_FLTP &&
        frame->ch_layout.nb_channels == 6 && frame->sample_rate == kSampleRate,
        "E-AC-3 tone decoder returned an unexpected PCM format");
      for (size_t channel = 0; channel < ids.size(); ++channel) {
        int index = av_channel_layout_index_from_channel(&frame->ch_layout, ids[channel]);
        if (channel == 4 && index < 0)
          index = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_BACK_LEFT);
        if (channel == 5 && index < 0)
          index = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_BACK_RIGHT);
        Check(index >= 0, "E-AC-3 tone output is missing a 5.1 speaker");
        const float* plane = reinterpret_cast<const float*>(frame->extended_data[index]);
        for (int i = 0; i < frame->nb_samples; ++i) {
          const double phase = 2.0 * 3.14159265358979323846 * frequency *
            static_cast<double>(sampleOffset + static_cast<uint64_t>(i)) / kSampleRate;
          inPhase[channel] += plane[i] * std::cos(phase);
          quadrature[channel] += plane[i] * std::sin(phase);
        }
      }
      sampleOffset += static_cast<uint64_t>(frame->nb_samples);
      av_frame_unref(frame);
    }
  };

  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr && av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate E-AC-3 tone packet");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sent = avcodec_send_packet(decoder, packet);
    av_packet_free(&packet);
    Check(sent >= 0, "submit E-AC-3 tone packet");
    drain();
  }
  Check(avcodec_send_packet(decoder, nullptr) >= 0, "flush E-AC-3 tone decoder");
  drain();
  av_frame_free(&frame);
  avcodec_free_context(&decoder);

  std::array<double, 6> amplitudes{};
  for (size_t channel = 0; channel < amplitudes.size(); ++channel) {
    amplitudes[channel] = sampleOffset > 0
      ? 2.0 * std::hypot(inPhase[channel], quadrature[channel]) / sampleOffset
      : 0.0;
  }
  return amplitudes;
}

void TestEac3SixChannelStereoProgrammeUpmix() {
  const OpusFixture fixture = MakeOpusFixture(6, 201, true);
  const auto encoded = RunDolbyTranscode(fixture, true);
  Check(DecodeEac3ChannelCount(encoded) == 6,
    "six-channel stereo-programme upmix did not encode E-AC-3 5.1");

  const auto programme = MeasureEac3ToneAmplitudes(encoded, 440.0);
  const auto bass = MeasureEac3ToneAmplitudes(encoded, 80.0);
  const std::array<const char*, 6> names = {"FL", "FR", "FC", "LFE", "SL", "SR"};
  for (size_t channel : {size_t(0), size_t(1), size_t(2), size_t(4), size_t(5)}) {
    std::printf("EMSS E-AC-3 %s 440-Hz amplitude %.8f\n", names[channel], programme[channel]);
    Check(programme[channel] >= 0.01,
      "EMSS surround filter did not expand stereo programme into every main 5.1 channel");
  }
  std::printf("EMSS E-AC-3 LFE 80-Hz amplitude %.8f\n", bass[3]);
  Check(bass[3] >= 0.01,
    "EMSS surround filter did not synthesize measurable LFE after E-AC-3 round trip");
  std::puts("PASS: EMSS 5.1 Opus with stereo-only content expands to all six E-AC-3 channels.");
}

void TestEac3StereoUpmix() {
  const OpusFixture fixture = MakeOpusFixture(2, 16);
  const auto bypass = RunDolbyTranscode(fixture, false);
  const auto upmixed = RunDolbyTranscode(fixture, true);
  Check(DecodeEac3ChannelCount(bypass) == 6,
    "stereo E-AC-3 bypass output is not 5.1");
  Check(DecodeEac3ChannelCount(upmixed) == 6,
    "stereo E-AC-3 upmix output is not 5.1");
  Check(SamePackets(bypass, upmixed),
    "stereo input must not activate the multichannel-only surround filter");

  std::puts("PASS: EMSS stereo Opus -> E-AC-3 5.1; optional surround filter remains unavailable");
}

} // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);

  TestOpusPreSkipAndPacketTrim();
  TestPcmRoute(6);
  TestPcmRoute(8);
  TestEac3Route(6);
  TestEac3Route(8);
  TestEac3SixChannelStereoProgrammeUpmix();
  TestEac3StereoUpmix();

  std::puts("PASS: EMSS Opus PCM and E-AC-3 integration coverage");
  return 0;
}
