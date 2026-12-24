#include "Limelight.h"
#include "opus_eac3_transcoder.hpp"
#include "../moonlight-common-c/src/FfmpegOpusMapping.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/log.h>
#include <opus_multistream.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
constexpr int kRate = 48000;
constexpr int kChannels = 6;
constexpr int kFrameSamples = 960;
constexpr int kPacketCount = 201; // 4.02 seconds; enough to cover the filter hop tail and emit 125 E-AC-3 frames.
constexpr double kFrequency = 440.0;
constexpr double kAmplitude = 0.25;
constexpr double kPi = 3.14159265358979323846;
constexpr double kMinimumTone = 0.001;
constexpr double kMinimumRms = 0.001;

void Check(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct OpusFixture {
  OPUS_MULTISTREAM_CONFIGURATION config{};
  std::vector<std::vector<uint8_t>> packets;
};

OpusFixture MakeOpusFixture() {
  OpusFixture fixture;
  fixture.config.sampleRate = kRate;
  fixture.config.channelCount = kChannels;
  fixture.config.streams = 4;
  fixture.config.coupledStreams = 2;
  fixture.config.samplesPerFrame = kFrameSamples;
  const std::array<unsigned char, kChannels> sunshineMapping = {
    0, 1, 2, 3, 4, 5
  };
  // Keep the host's actual mapping in the fixture. The production WMP
  // transcoder must compensate it when constructing OpusHead for FFmpeg.
  std::copy(sunshineMapping.begin(), sunshineMapping.end(), fixture.config.mapping);

  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    kRate, kChannels, fixture.config.streams, fixture.config.coupledStreams,
    sunshineMapping.data(), OPUS_APPLICATION_AUDIO, &error);
  Check(encoder != nullptr && error == OPUS_OK,
    "create 5.1 Opus multistream encoder");
  Check(opus_multistream_encoder_ctl(encoder, OPUS_SET_BITRATE(384000)) == OPUS_OK,
    "set Opus multistream bitrate");

  std::vector<float> pcm(static_cast<size_t>(kFrameSamples) * kChannels);
  std::vector<unsigned char> packet(8192);
  fixture.packets.reserve(kPacketCount);
  for (int frame = 0; frame < kPacketCount; ++frame) {
    for (int sample = 0; sample < kFrameSamples; ++sample) {
      const int64_t absolute = static_cast<int64_t>(frame) * kFrameSamples + sample;
      const double phase = 2.0 * kPi * kFrequency * absolute / kRate;
      const double bassPhase = 2.0 * kPi * 80.0 * absolute / kRate;
      pcm[static_cast<size_t>(sample) * kChannels] =
        static_cast<float>(kAmplitude * std::sin(phase) +
          0.15 * std::sin(bassPhase));
      pcm[static_cast<size_t>(sample) * kChannels + 1] =
        static_cast<float>(kAmplitude * std::sin(phase + kPi / 2.0) +
          0.15 * std::sin(bassPhase + kPi / 2.0));
      for (int channel = 2; channel < kChannels; ++channel)
        pcm[static_cast<size_t>(sample) * kChannels + channel] = 0.0f;
    }
    const int bytes = opus_multistream_encode_float(
      encoder, pcm.data(), kFrameSamples, packet.data(),
      static_cast<opus_int32>(packet.size()));
    Check(bytes > 0, "encode synthetic 5.1 Opus packet");
    fixture.packets.emplace_back(packet.begin(), packet.begin() + bytes);
  }
  opus_multistream_encoder_destroy(encoder);
  return fixture;
}

struct ChannelCapture {
  std::vector<float> samples;
  double peak = 0.0;
  double sumSquares = 0.0;
  size_t nonZero = 0;
};

std::array<double, kChannels> MeasureDecodedOpusPlanes(const OpusFixture& fixture) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  Check(codec != nullptr, "FFmpeg Opus decoder is unavailable");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(decoder != nullptr && frame != nullptr, "allocate Opus decoder resources");
  decoder->thread_count = 1;
  decoder->sample_rate = kRate;
  decoder->extradata_size = 21 + kChannels;
  decoder->extradata = static_cast<uint8_t*>(
    av_mallocz(static_cast<size_t>(decoder->extradata_size) + AV_INPUT_BUFFER_PADDING_SIZE));
  Check(decoder->extradata != nullptr, "allocate OpusHead extradata");
  uint8_t* head = decoder->extradata;
  std::memcpy(head, "OpusHead", 8);
  head[8] = 1;
  head[9] = kChannels;
  head[12] = 0x80;
  head[13] = 0xBB;
  head[18] = 255;
  head[19] = static_cast<uint8_t>(fixture.config.streams);
  head[20] = static_cast<uint8_t>(fixture.config.coupledStreams);
  std::array<uint8_t, kChannels> compensatedMapping = {};
  Check(MoonlightCompensateFfmpegOpusMapping(
      fixture.config.mapping, compensatedMapping.data(), kChannels,
      fixture.config.streams + fixture.config.coupledStreams),
    "compensate mapping for standalone FFmpeg Opus plane check");
  for (int i = 0; i < kChannels; ++i)
    head[21 + i] = compensatedMapping[static_cast<size_t>(i)];
  Check(avcodec_open2(decoder, codec, nullptr) >= 0, "open Opus decoder");

  std::array<double, kChannels> sums{};
  uint64_t samples = 0;
  auto drain = [&]() {
    while (true) {
      const int result = avcodec_receive_frame(decoder, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      Check(result >= 0, "decode standalone Opus fixture");
      if (frame->ch_layout.nb_channels != kChannels) {
        char layout[128] = {};
        av_channel_layout_describe(&frame->ch_layout, layout, sizeof(layout));
        std::fprintf(stderr,
          "Standalone Opus decoder format=%s channels=%d layout=%s\\n",
          av_get_sample_fmt_name(static_cast<AVSampleFormat>(frame->format)),
          frame->ch_layout.nb_channels, layout);
        Check(false, "standalone Opus decoder did not return six channels");
      }
      const AVSampleFormat sampleFormat =
        static_cast<AVSampleFormat>(frame->format);
      const AVSampleFormat packedFormat = av_get_packed_sample_fmt(sampleFormat);
      const bool planar = av_sample_fmt_is_planar(sampleFormat) != 0;
      const int bytesPerSample = av_get_bytes_per_sample(sampleFormat);
      Check(bytesPerSample > 0, "standalone Opus decoder returned an unsupported sample format");
      for (int ch = 0; ch < kChannels; ++ch) {
        const uint8_t* plane = planar ? frame->extended_data[ch] : frame->extended_data[0];
        for (int i = 0; i < frame->nb_samples; ++i) {
          const int sampleIndex = planar ? i : i * kChannels + ch;
          const uint8_t* sample = plane + static_cast<size_t>(sampleIndex) * bytesPerSample;
          double value = 0.0;
          switch (packedFormat) {
            case AV_SAMPLE_FMT_U8:
              value = (static_cast<int>(*sample) - 128) / 128.0;
              break;
            case AV_SAMPLE_FMT_S16: {
              int16_t v; std::memcpy(&v, sample, sizeof(v));
              value = v / 32768.0;
              break;
            }
            case AV_SAMPLE_FMT_S32: {
              int32_t v; std::memcpy(&v, sample, sizeof(v));
              value = v / 2147483648.0;
              break;
            }
            case AV_SAMPLE_FMT_FLT: {
              float v; std::memcpy(&v, sample, sizeof(v));
              value = v;
              break;
            }
            case AV_SAMPLE_FMT_DBL: {
              double v; std::memcpy(&v, sample, sizeof(v));
              value = v;
              break;
            }
            default:
              Check(false, "standalone Opus decoder returned an unsupported sample format");
          }
          sums[static_cast<size_t>(ch)] += value * value;
        }
      }
      samples += static_cast<uint64_t>(frame->nb_samples);
      av_frame_unref(frame);
    }
  };
  for (const auto& bytes : fixture.packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr, "allocate standalone Opus packet");
    Check(av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate standalone Opus packet payload");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sent = avcodec_send_packet(decoder, packet);
    av_packet_free(&packet);
    Check(sent >= 0, "submit standalone Opus packet");
    drain();
  }
  Check(avcodec_send_packet(decoder, nullptr) >= 0, "flush standalone Opus decoder");
  drain();
  av_frame_free(&frame);
  avcodec_free_context(&decoder);
  std::array<double, kChannels> rms{};
  for (int ch = 0; ch < kChannels; ++ch)
    rms[static_cast<size_t>(ch)] = samples
      ? std::sqrt(sums[static_cast<size_t>(ch)] / samples) : 0.0;
  return rms;
}

double MeasureTone(const std::vector<float>& samples, double frequency = kFrequency) {
  double inPhase = 0.0;
  double quadrature = 0.0;
  for (size_t i = 0; i < samples.size(); ++i) {
    const double phase = 2.0 * kPi * frequency * i / kRate;
    inPhase += samples[i] * std::cos(phase);
    quadrature += samples[i] * std::sin(phase);
  }
  return samples.empty() ? 0.0 :
    2.0 * std::hypot(inPhase, quadrature) / samples.size();
}

void CaptureEac3Frame(AVFrame* frame,
                      std::array<ChannelCapture, kChannels>& channels) {
  Check(frame != nullptr, "E-AC-3 decoder returned null frame");
  Check(frame->format == AV_SAMPLE_FMT_FLTP,
    "E-AC-3 decoder output is not FLTP");
  Check(frame->sample_rate == kRate, "decoded E-AC-3 sample rate is not 48 kHz");
  Check(frame->ch_layout.nb_channels == kChannels,
    "decoded E-AC-3 output is not 5.1");

  const std::array<enum AVChannel, kChannels> ids = {
    AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_FRONT_CENTER,
    AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT
  };
  for (int channel = 0; channel < kChannels; ++channel) {
    int index = av_channel_layout_index_from_channel(
      &frame->ch_layout, ids[static_cast<size_t>(channel)]);
    if (channel == 4 && index < 0)
      index = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_SIDE_LEFT);
    if (channel == 5 && index < 0)
      index = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_SIDE_RIGHT);
    Check(index >= 0, "decoded E-AC-3 layout is missing an expected speaker");
    const float* plane = reinterpret_cast<const float*>(
      frame->extended_data[index]);
    ChannelCapture& result = channels[static_cast<size_t>(channel)];
    for (int i = 0; i < frame->nb_samples; ++i) {
      const float value = plane[i];
      result.samples.push_back(value);
      result.peak = std::max(result.peak, std::abs(static_cast<double>(value)));
      result.sumSquares += static_cast<double>(value) * value;
      if (value != 0.0f) ++result.nonZero;
    }
  }
}

std::array<ChannelCapture, kChannels> DecodeEac3(
  const std::vector<std::vector<uint8_t>>& packets) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "FFmpeg E-AC-3 decoder is unavailable");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(decoder != nullptr && frame != nullptr,
    "allocate E-AC-3 decoder resources");
  decoder->thread_count = 1;
  Check(avcodec_open2(decoder, codec, nullptr) >= 0,
    "open E-AC-3 decoder");

  std::array<ChannelCapture, kChannels> captured;
  auto drain = [&]() {
    while (true) {
      const int result = avcodec_receive_frame(decoder, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      Check(result >= 0, "decode E-AC-3 output packet");
      CaptureEac3Frame(frame, captured);
      av_frame_unref(frame);
    }
  };

  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr, "allocate E-AC-3 AVPacket");
    Check(av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate E-AC-3 packet payload");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sent = avcodec_send_packet(decoder, packet);
    av_packet_free(&packet);
    Check(sent >= 0, "submit E-AC-3 packet to decoder");
    drain();
  }
  Check(avcodec_send_packet(decoder, nullptr) >= 0,
    "flush E-AC-3 decoder");
  drain();
  av_frame_free(&frame);
  avcodec_free_context(&decoder);
  return captured;
}

std::array<ChannelCapture, kChannels> RunWmpPipeline(
  const OpusFixture& fixture, bool upmixEnabled,
  std::vector<std::vector<uint8_t>>& encodedPackets) {
  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&fixture.config, kChannels, true, true),
    "initialize production WMP Opus-to-E-AC-3 transcoder");
  Check(transcoder.GetOutputFrameSamples() == 1536,
    "WMP E-AC-3 encoder frame size is not 1536 samples");
  transcoder.SetUpmixEnabled(upmixEnabled);

  for (size_t i = 0; i < fixture.packets.size(); ++i) {
    const auto& input = fixture.packets[i];
    std::vector<std::vector<uint8_t>> output;
    Check(transcoder.Transcode(input.data(), static_cast<int>(input.size()),
      output, false), "production WMP OpusDolbyTranscoder::Transcode failed");
    encodedPackets.insert(encodedPackets.end(), output.begin(), output.end());
  }
  transcoder.Cleanup();
  Check(encodedPackets.size() == 125,
    "4.02-second input did not produce the expected 125 E-AC-3 frames");
  return DecodeEac3(encodedPackets);
}

} // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);
  const OpusFixture fixture = MakeOpusFixture();
  const auto opusPlaneRms = MeasureDecodedOpusPlanes(fixture);
  std::printf("Standalone Opus decoder planes (FFmpeg-remap-compensated OpusHead):");
  for (int ch = 0; ch < kChannels; ++ch)
    std::printf(" ch%d=%.7f", ch, opusPlaneRms[static_cast<size_t>(ch)]);
  std::printf("\\n");
  std::vector<std::vector<uint8_t>> bypassPackets;
  std::vector<std::vector<uint8_t>> upmixedPackets;

  const auto bypass = RunWmpPipeline(fixture, false, bypassPackets);
  const auto upmixed = RunWmpPipeline(fixture, true, upmixedPackets);

  const std::array<const char*, kChannels> names = {
    "FL", "FR", "FC", "LFE", "SL/BL", "SR/BR"
  };
  bool bypassFrontsOnly = true;
  bool bypassLfeClear = true;
  bool upmixFiveMainChannels = true;
  std::printf("Pipeline: 5.1 PCM -> 5.1 Opus multistream -> production WMP "
    "OpusDolbyTranscoder -> 5.1 E-AC-3 -> FFmpeg E-AC-3 decoder\n");
  std::printf("Input: 4.020 s, 48 kHz, FL/FR=440 Hz (+90 deg) + 80-Hz bass, "
    "FC/LFE/BL/BR=silence; Opus packets=%zu; E-AC-3 frames=%zu\n",
    fixture.packets.size(), upmixedPackets.size());
  std::printf("Route | channel | samples | non-zero | peak | RMS | 440-Hz | 80-Hz\n");

  for (int channel = 0; channel < kChannels; ++channel) {
    for (int route = 0; route < 2; ++route) {
      const ChannelCapture& value = route == 0
        ? bypass[static_cast<size_t>(channel)]
        : upmixed[static_cast<size_t>(channel)];
      const double rms = value.samples.empty() ? 0.0 :
        std::sqrt(value.sumSquares / value.samples.size());
      const double tone = MeasureTone(value.samples, 440.0);
      const double bass = MeasureTone(value.samples, 80.0);
      std::printf("%-6s | %-7s | %7zu | %8zu | %.7f | %.7f | %.7f | %.7f\n",
        route == 0 ? "bypass" : "upmix", names[static_cast<size_t>(channel)],
        value.samples.size(), value.nonZero, value.peak, rms, tone, bass);
      if (route == 0) {
        if (channel < 2) {
          if (tone < kMinimumTone) bypassFrontsOnly = false;
        } else if (tone > kMinimumTone) {
          bypassFrontsOnly = false;
        }
        if (channel == 3 && bass > kMinimumTone) bypassLfeClear = false;
      } else if (channel == 3) {
        if (bass < kMinimumTone) upmixFiveMainChannels = false;
      } else if (tone < kMinimumTone || rms < kMinimumRms) {
        upmixFiveMainChannels = false;
      }
    }
  }

  Check(bypassFrontsOnly && bypassLfeClear,
    "bypass reference did not preserve the stereo programme in FL/FR without synthesized LFE");
  Check(upmixFiveMainChannels,
    "production WMP surround filter did not expand the programme to all five main channels and synthesize LFE");
  std::puts("PASS: WMP Opus 5.1 -> E-AC-3 5.1 surround filter expands FL/FR to all six output channels.");
  return 0;
}
