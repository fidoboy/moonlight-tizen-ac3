#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../moonlight-common-c/src/FfmpegOpusMapping.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <opus_multistream.h>
}

namespace {
constexpr int kRate = 48000;
constexpr int kFrameSamples = 960;
constexpr int kPackets = 24;
constexpr double kPi = 3.14159265358979323846;

void Check(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct Fixture {
  int channels = 0;
  int streams = 0;
  int coupled = 0;
  std::array<unsigned char, 8> mapping{};
  std::vector<std::vector<unsigned char>> packets;
};

Fixture MakeFixture(int channels) {
  Check(channels == 6 || channels == 8, "only 5.1 and 7.1 are under test");
  Fixture f;
  f.channels = channels;
  f.streams = channels == 6 ? 4 : 5;
  f.coupled = channels == 6 ? 2 : 3;
  for (int c = 0; c < channels; ++c) f.mapping[c] = static_cast<unsigned char>(c);

  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    kRate, channels, f.streams, f.coupled, f.mapping.data(),
    OPUS_APPLICATION_AUDIO, &error);
  Check(encoder != nullptr && error == OPUS_OK, "create libopus multistream encoder");

  std::vector<float> input(static_cast<size_t>(kFrameSamples) * channels);
  std::vector<unsigned char> packet(8192);
  for (int frame = 0; frame < kPackets; ++frame) {
    for (int sample = 0; sample < kFrameSamples; ++sample) {
      const int64_t absolute = static_cast<int64_t>(frame) * kFrameSamples + sample;
      for (int channel = 0; channel < channels; ++channel) {
        const double frequency = 181.0 + channel * 71.0;
        input[static_cast<size_t>(sample) * channels + channel] =
          static_cast<float>(0.18 * std::sin(2.0 * kPi * frequency * absolute / kRate));
      }
    }
    const int size = opus_multistream_encode_float(
      encoder, input.data(), kFrameSamples, packet.data(),
      static_cast<opus_int32>(packet.size()));
    Check(size > 0, "encode distinguishable per-channel Opus tones");
    f.packets.emplace_back(packet.begin(), packet.begin() + size);
  }
  opus_multistream_encoder_destroy(encoder);
  return f;
}

std::vector<int16_t> Decode(const Fixture& f, const uint8_t* mapping) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  Check(codec != nullptr, "find FFmpeg libopus decoder");
  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(ctx != nullptr && frame != nullptr, "allocate FFmpeg Opus decoder");

  const int extraSize = 21 + f.channels;
  ctx->extradata = static_cast<uint8_t*>(
    av_mallocz(static_cast<size_t>(extraSize) + AV_INPUT_BUFFER_PADDING_SIZE));
  Check(ctx->extradata != nullptr, "allocate OpusHead");
  ctx->extradata_size = extraSize;
  uint8_t* head = ctx->extradata;
  std::memcpy(head, "OpusHead", 8);
  head[8] = 1;
  head[9] = static_cast<uint8_t>(f.channels);
  head[12] = static_cast<uint8_t>(kRate & 0xff);
  head[13] = static_cast<uint8_t>((kRate >> 8) & 0xff);
  head[14] = static_cast<uint8_t>((kRate >> 16) & 0xff);
  head[15] = static_cast<uint8_t>((kRate >> 24) & 0xff);
  head[18] = 255;
  head[19] = static_cast<uint8_t>(f.streams);
  head[20] = static_cast<uint8_t>(f.coupled);
  std::memcpy(head + 21, mapping, static_cast<size_t>(f.channels));
  ctx->thread_count = 1;
  ctx->sample_rate = kRate;
  Check(avcodec_open2(ctx, codec, nullptr) >= 0, "open FFmpeg libopus decoder");

  const uint64_t layoutMask = f.channels == 6
    ? AV_CH_LAYOUT_5POINT1_BACK : AV_CH_LAYOUT_7POINT1;
  SwrContext* swr = nullptr;
  std::vector<int16_t> pcm;

  auto drain = [&]() {
    while (true) {
      const int result = avcodec_receive_frame(ctx, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      Check(result >= 0, "receive decoded Opus frame");
      av_channel_layout_uninit(&frame->ch_layout);
      Check(av_channel_layout_from_mask(&frame->ch_layout, layoutMask) >= 0,
        "apply the same explicit input layout used by production PCM decoders");

      if (swr == nullptr) {
        AVChannelLayout outputLayout = {};
        Check(av_channel_layout_from_mask(&outputLayout, layoutMask) >= 0,
          "create PCM output layout");
        const int alloc = swr_alloc_set_opts2(&swr, &outputLayout, AV_SAMPLE_FMT_S16,
          kRate, &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
          frame->sample_rate, 0, nullptr);
        av_channel_layout_uninit(&outputLayout);
        Check(alloc >= 0 && swr != nullptr && swr_init(swr) >= 0,
          "initialize PCM sample-format conversion");
      }

      const int capacity = swr_get_out_samples(swr, frame->nb_samples);
      Check(capacity > 0, "get PCM conversion capacity");
      const size_t oldSize = pcm.size();
      pcm.resize(oldSize + static_cast<size_t>(capacity) * f.channels);
      uint8_t* output[] = {
        reinterpret_cast<uint8_t*>(pcm.data() + oldSize)
      };
      const int converted = swr_convert(swr, output, capacity,
        const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
      Check(converted >= 0, "convert decoded Opus to interleaved PCM");
      pcm.resize(oldSize + static_cast<size_t>(converted) * f.channels);
      av_frame_unref(frame);
    }
  };

  for (const auto& bytes : f.packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr && av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate Opus packet");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sent = avcodec_send_packet(ctx, packet);
    av_packet_free(&packet);
    Check(sent >= 0, "submit Opus packet to FFmpeg");
    drain();
  }
  Check(avcodec_send_packet(ctx, nullptr) >= 0, "flush FFmpeg Opus decoder");
  drain();
  Check(!pcm.empty(), "Opus decoder produced PCM");
  swr_free(&swr);
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return pcm;
}

std::vector<double> MeasureToneMatrix(const Fixture& f,
    const std::vector<int16_t>& pcm) {
  const size_t samples = pcm.size() / static_cast<size_t>(f.channels);
  std::vector<double> matrix(static_cast<size_t>(f.channels) * f.channels, 0.0);
  for (int output = 0; output < f.channels; ++output) {
    for (int source = 0; source < f.channels; ++source) {
      const double frequency = 181.0 + source * 71.0;
      double real = 0.0, imag = 0.0;
      for (size_t i = 0; i < samples; ++i) {
        const double phase = 2.0 * kPi * frequency * static_cast<double>(i) / kRate;
        const double value = pcm[i * static_cast<size_t>(f.channels) +
          static_cast<size_t>(output)] / 32768.0;
        real += value * std::cos(phase);
        imag += value * std::sin(phase);
      }
      matrix[static_cast<size_t>(output) * f.channels + source] =
        samples ? 2.0 * std::hypot(real, imag) / static_cast<double>(samples) : 0.0;
    }
  }
  return matrix;
}

bool HasIdentity(const Fixture& f, const std::vector<double>& matrix,
                 const char* label) {
  bool identity = true;
  for (int output = 0; output < f.channels; ++output) {
    int strongest = -1;
    double strongestAmplitude = 0.0;
    double expectedAmplitude = 0.0;
    for (int source = 0; source < f.channels; ++source) {
      const double amplitude = matrix[static_cast<size_t>(output) * f.channels + source];
      if (amplitude > strongestAmplitude) {
        strongestAmplitude = amplitude;
        strongest = source;
      }
      if (source == output) expectedAmplitude = amplitude;
    }
    std::printf("%s %dch output[%d] -> tone[%d], expected %.5f, strongest %.5f\n",
      label, f.channels, output, strongest, expectedAmplitude, strongestAmplitude);
    if (strongest != output || expectedAmplitude < 0.06) identity = false;
  }
  return identity;
}

void TestChannelCount(int channels) {
  const Fixture f = MakeFixture(channels);
  std::array<uint8_t, 8> compensated = {};
  Check(MoonlightCompensateFfmpegOpusMapping(
      f.mapping.data(), compensated.data(), channels, f.streams + f.coupled),
    "shared production mapping helper accepts the 5.1/7.1 fixture");
  std::array<uint8_t, 8> restored = {};
  Check(MoonlightRestoreFfmpegOpusMapping(
      compensated.data(), restored.data(), channels, f.streams + f.coupled),
    "inverse mapping helper accepts compensated 5.1/7.1 mappings");
  Check(restored == f.mapping,
    "restoring a compensated mapping reproduces the original host mapping");

  if (channels == 6) {
    const std::array<uint8_t, 6> containerMapping = {0, 4, 1, 2, 3, 5};
    std::array<uint8_t, 6> hostMapping = {};
    std::array<uint8_t, 6> roundTrip = {};
    Check(MoonlightRestoreFfmpegOpusMapping(containerMapping.data(),
        hostMapping.data(), 6, f.streams + f.coupled),
      "restore the 5.1 Ogg OpusHead mapping");
    Check(MoonlightCompensateFfmpegOpusMapping(hostMapping.data(),
        roundTrip.data(), 6, f.streams + f.coupled),
      "reapply FFmpeg's Opus mapping compensation");
    Check(roundTrip == containerMapping,
      "OpusHead mapping survives inverse/forward compensation exactly");
  }

  const auto originalPcm = Decode(f, f.mapping.data());
  const auto compensatedPcm = Decode(f, compensated.data());
  const bool originalIdentity = HasIdentity(f, MeasureToneMatrix(f, originalPcm), "original");
  const bool compensatedIdentity = HasIdentity(
    f, MeasureToneMatrix(f, compensatedPcm), "compensated");

  Check(compensatedIdentity,
    "precompensated OpusHead did not preserve the identity of every PCM channel");
  Check(!originalIdentity,
    "the uncompensated OpusHead unexpectedly preserved every PCM channel identity");
  std::printf("PASS: FFmpeg libopus %d-channel PCM requires and is restored by mapping compensation\n",
    channels);
}
} // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);
  TestChannelCount(6);
  TestChannelCount(8);
  std::puts("PASS: autonomous FFmpeg libopus PCM channel-mapping experiment");
  return 0;
}
