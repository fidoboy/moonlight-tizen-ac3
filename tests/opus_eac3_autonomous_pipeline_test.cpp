// Fully autonomous Opus 5.1 -> E-AC-3 5.1 laboratory pipeline.
// This test intentionally has no Moonlight headers, classes, or source dependencies.
extern "C" {
#include <opus_multistream.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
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
constexpr int kOpusFrameSamples = 960;       // 20 ms, matching the Moonlight stream packet duration.
constexpr int kOpusPackets = 200;            // 4 seconds; exactly 125 E-AC-3 frames.
constexpr int kEac3FrameSamples = 1536;      // Six E-AC-3 blocks at 48 kHz.
constexpr int kBitrate = 384000;
constexpr double kFrequency = 440.0;
constexpr double kAmplitude = 0.25;
constexpr double kPi = 3.14159265358979323846;

[[noreturn]] void Fail(const char* message) {
  std::fprintf(stderr, "FAIL: %s\n", message);
  std::exit(1);
}
void Check(bool ok, const char* message) { if (!ok) Fail(message); }

struct OpusSource {
  std::vector<std::vector<unsigned char>> packets;
  std::vector<float> decodedInterleaved;
};

float ReadPcmSample(const uint8_t* p, AVSampleFormat format) {
  switch (av_get_packed_sample_fmt(format)) {
    case AV_SAMPLE_FMT_U8: return (static_cast<int>(*p) - 128) / 128.0f;
    case AV_SAMPLE_FMT_S16: { int16_t v; std::memcpy(&v,p,sizeof(v)); return v/32768.0f; }
    case AV_SAMPLE_FMT_S32: { int32_t v; std::memcpy(&v,p,sizeof(v)); return static_cast<float>(v/2147483648.0); }
    case AV_SAMPLE_FMT_FLT: { float v; std::memcpy(&v,p,sizeof(v)); return v; }
    case AV_SAMPLE_FMT_DBL: { double v; std::memcpy(&v,p,sizeof(v)); return static_cast<float>(v); }
    default: Fail("unsupported FFmpeg Opus decoder sample format");
  }
}

std::vector<float> DecodeOpusWithFfmpeg(
    const std::vector<std::vector<unsigned char>>& packets) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  Check(codec != nullptr, "FFmpeg external libopus decoder unavailable");
  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(ctx && frame, "allocate FFmpeg Opus decoder resources");
  ctx->thread_count = 1;
  ctx->sample_rate = kRate;

  // Match Moonlight's current OpusHead construction exactly: family 255,
  // Sunshine's identity mapping, 4 streams and 2 coupled streams. FFmpeg
  // 9.0.2 applies its Vorbis six-channel offset to this custom mapping too;
  // the resulting plane permutation is intentionally preserved in this
  // baseline so phase 2 can configure the filter against the real input.
  const unsigned char decoderMapping[kChannels] = {0, 1, 2, 3, 4, 5};
  ctx->extradata_size = 21 + kChannels;
  ctx->extradata = static_cast<uint8_t*>(
    av_mallocz(static_cast<size_t>(ctx->extradata_size) + AV_INPUT_BUFFER_PADDING_SIZE));
  Check(ctx->extradata != nullptr, "allocate OpusHead extradata");
  uint8_t* head = ctx->extradata;
  std::memcpy(head, "OpusHead", 8);
  head[8] = 1;
  head[9] = kChannels;
  head[12] = 0x80;
  head[13] = 0xBB;
  head[18] = 255;
  head[19] = 4;
  head[20] = 2;
  std::memcpy(head + 21, decoderMapping, kChannels);
  Check(avcodec_open2(ctx, codec, nullptr) >= 0,
    "open FFmpeg external libopus decoder");

  std::vector<float> pcm;
  auto drain = [&]() {
    while (true) {
      const int ret = avcodec_receive_frame(ctx, frame);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) return;
      Check(ret >= 0, "decode Opus packet with FFmpeg/libopus");
      Check(frame->ch_layout.nb_channels == kChannels && frame->sample_rate == kRate,
        "FFmpeg Opus decoder did not return six channels at 48 kHz");
      const AVSampleFormat format = static_cast<AVSampleFormat>(frame->format);
      const bool planar = av_sample_fmt_is_planar(format) != 0;
      const int bytesPerSample = av_get_bytes_per_sample(format);
      Check(bytesPerSample > 0, "invalid FFmpeg Opus decoder sample format");
      for (int i = 0; i < frame->nb_samples; ++i) {
        for (int ch = 0; ch < kChannels; ++ch) {
          const uint8_t* plane = planar ? frame->extended_data[ch] : frame->extended_data[0];
          const int sampleIndex = planar ? i : i * kChannels + ch;
          pcm.push_back(ReadPcmSample(
            plane + static_cast<size_t>(sampleIndex) * bytesPerSample, format));
        }
      }
      av_frame_unref(frame);
    }
  };

  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr, "allocate Opus AVPacket");
    Check(av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate Opus packet payload");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int ret = avcodec_send_packet(ctx, packet);
    av_packet_free(&packet);
    Check(ret >= 0, "submit Opus packet to FFmpeg decoder");
    drain();
  }
  Check(avcodec_send_packet(ctx, nullptr) >= 0, "flush FFmpeg Opus decoder");
  drain();
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return pcm;
}

OpusSource MakeAndDecodeOpus() {
  // Sunshine's normal 5.1 encoder arrangement: 4 elementary streams,
  // 2 coupled streams, and identity speaker mapping FL FR FC LFE BL BR.
  const unsigned char mapping[kChannels] = {0, 1, 2, 3, 4, 5};
  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    kRate, kChannels, 4, 2, mapping, OPUS_APPLICATION_AUDIO, &error);
  Check(encoder && error == OPUS_OK, "create 5.1 Opus multistream encoder");
  Check(opus_multistream_encoder_ctl(encoder, OPUS_SET_BITRATE(kBitrate)) == OPUS_OK,
    "configure Opus bitrate");
  Check(opus_multistream_encoder_ctl(encoder, OPUS_SET_VBR(0)) == OPUS_OK,
    "configure Opus CBR mode");

  OpusSource result;
  result.packets.reserve(kOpusPackets);
  result.decodedInterleaved.reserve(
    static_cast<size_t>(kOpusPackets) * kOpusFrameSamples * kChannels);
  std::array<float, kOpusFrameSamples * kChannels> source{};
  std::array<unsigned char, 4096> packet{};

  for (int frame = 0; frame < kOpusPackets; ++frame) {
    for (int sample = 0; sample < kOpusFrameSamples; ++sample) {
      const int64_t n = static_cast<int64_t>(frame) * kOpusFrameSamples + sample;
      const double phase = 2.0 * kPi * kFrequency * n / kRate;
      source[static_cast<size_t>(sample) * kChannels] =
        static_cast<float>(kAmplitude * std::sin(phase));
      source[static_cast<size_t>(sample) * kChannels + 1] =
        static_cast<float>(kAmplitude * std::sin(phase + kPi / 2.0));
      // FC, LFE, BL and BR deliberately remain silent. This is the
      // multichannel-transport/stereo-programme case under investigation.
    }
    const int bytes = opus_multistream_encode_float(
      encoder, source.data(), kOpusFrameSamples, packet.data(),
      static_cast<opus_int32>(packet.size()));
    Check(bytes > 0, "encode an Opus 5.1 packet");
    result.packets.emplace_back(packet.begin(), packet.begin() + bytes);

  }

  opus_multistream_encoder_destroy(encoder);
  Check(result.packets.size() == kOpusPackets, "Opus packet count mismatch");
  result.decodedInterleaved = DecodeOpusWithFfmpeg(result.packets);
  Check(result.decodedInterleaved.size() ==
    static_cast<size_t>(kOpusPackets) * kOpusFrameSamples * kChannels,
    "decoded Opus PCM sample count mismatch");
  return result;
}

struct ChannelStats {
  double rms = 0.0;
  double peak = 0.0;
  double tone = 0.0;
  size_t samples = 0;
};

std::array<ChannelStats, kChannels> MeasureInterleaved(
    const std::vector<float>& pcm) {
  std::array<ChannelStats, kChannels> stats{};
  const size_t frames = pcm.size() / kChannels;
  for (int ch = 0; ch < kChannels; ++ch) {
    double sum = 0.0, inPhase = 0.0, quadrature = 0.0;
    for (size_t i = 0; i < frames; ++i) {
      const double value = pcm[i * kChannels + ch];
      const double phase = 2.0 * kPi * kFrequency * i / kRate;
      sum += value * value;
      stats[static_cast<size_t>(ch)].peak =
        std::max(stats[static_cast<size_t>(ch)].peak, std::abs(value));
      inPhase += value * std::cos(phase);
      quadrature += value * std::sin(phase);
    }
    auto& s = stats[static_cast<size_t>(ch)];
    s.samples = frames;
    s.rms = frames ? std::sqrt(sum / frames) : 0.0;
    s.tone = frames ? 2.0 * std::hypot(inPhase, quadrature) / frames : 0.0;
  }
  return stats;
}

std::vector<std::vector<unsigned char>> EncodeEac3(
    const std::vector<float>& pcm) {
  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "FFmpeg E-AC-3 encoder unavailable");
  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(ctx && frame, "allocate E-AC-3 encoder resources");

  ctx->sample_rate = kRate;
  ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
  ctx->bit_rate = kBitrate;
  ctx->time_base = AVRational{1, kRate};
  Check(av_channel_layout_from_mask(&ctx->ch_layout, AV_CH_LAYOUT_5POINT1_BACK) == 0,
    "set E-AC-3 5.1-back channel layout");
  Check(avcodec_open2(ctx, codec, nullptr) >= 0, "open E-AC-3 encoder");
  Check(ctx->frame_size == kEac3FrameSamples,
    "E-AC-3 encoder did not select 1536 samples per frame");

  frame->format = ctx->sample_fmt;
  frame->sample_rate = ctx->sample_rate;
  frame->nb_samples = ctx->frame_size;
  Check(av_channel_layout_copy(&frame->ch_layout, &ctx->ch_layout) == 0,
    "copy E-AC-3 frame channel layout");
  Check(av_frame_get_buffer(frame, 0) >= 0, "allocate E-AC-3 input frame");

  std::vector<std::vector<unsigned char>> packets;
  auto drain = [&]() {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr, "allocate E-AC-3 output packet");
    while (true) {
      const int ret = avcodec_receive_packet(ctx, packet);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
      Check(ret >= 0, "receive E-AC-3 encoded packet");
      packets.emplace_back(packet->data, packet->data + packet->size);
      av_packet_unref(packet);
    }
    av_packet_free(&packet);
  };

  const size_t totalFrames = pcm.size() / kChannels;
  Check(totalFrames % kEac3FrameSamples == 0,
    "Opus decoded PCM is not an integral number of E-AC-3 frames");
  for (size_t offset = 0; offset < totalFrames; offset += kEac3FrameSamples) {
    Check(av_frame_make_writable(frame) >= 0, "make E-AC-3 input frame writable");
    for (int ch = 0; ch < kChannels; ++ch) {
      float* dst = reinterpret_cast<float*>(frame->extended_data[ch]);
      for (int i = 0; i < kEac3FrameSamples; ++i)
        dst[i] = pcm[(offset + static_cast<size_t>(i)) * kChannels + ch];
    }
    frame->pts = static_cast<int64_t>(offset);
    Check(avcodec_send_frame(ctx, frame) >= 0, "submit PCM frame to E-AC-3 encoder");
    drain();
  }
  Check(avcodec_send_frame(ctx, nullptr) >= 0, "flush E-AC-3 encoder");
  drain();

  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  Check(packets.size() == 125, "4-second programme did not produce 125 E-AC-3 frames");
  return packets;
}

std::vector<float> DecodeEac3(
    const std::vector<std::vector<unsigned char>>& packets) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "FFmpeg E-AC-3 decoder unavailable");
  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(ctx && frame, "allocate E-AC-3 decoder resources");
  ctx->thread_count = 1;
  Check(avcodec_open2(ctx, codec, nullptr) >= 0, "open E-AC-3 decoder");

  std::vector<float> pcm;
  auto drain = [&]() {
    while (true) {
      const int ret = avcodec_receive_frame(ctx, frame);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) return;
      Check(ret >= 0, "decode E-AC-3 access unit");
      Check(frame->sample_rate == kRate &&
        frame->ch_layout.nb_channels == kChannels,
        "decoded E-AC-3 is not six-channel 48 kHz");
      const std::array<AVChannel, kChannels> order = {
        AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_FRONT_CENTER,
        AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT
      };
      std::array<int, kChannels> indexes{};
      for (int ch = 0; ch < kChannels; ++ch) {
        indexes[static_cast<size_t>(ch)] =
          av_channel_layout_index_from_channel(&frame->ch_layout, order[static_cast<size_t>(ch)]);
        if (ch == 4 && indexes[4] < 0)
          indexes[4] = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_SIDE_LEFT);
        if (ch == 5 && indexes[5] < 0)
          indexes[5] = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_SIDE_RIGHT);
        if (indexes[static_cast<size_t>(ch)] < 0) {
          char layout[128] = {};
          av_channel_layout_describe(&frame->ch_layout, layout, sizeof(layout));
          std::fprintf(stderr, "Decoded E-AC-3 layout: %s\\n", layout);
          Fail("decoded E-AC-3 layout is missing an expected speaker");
        }
      }
      const AVSampleFormat fmt = static_cast<AVSampleFormat>(frame->format);
      const bool planar = av_sample_fmt_is_planar(fmt) != 0;
      const AVSampleFormat packed = av_get_packed_sample_fmt(fmt);
      const int bps = av_get_bytes_per_sample(fmt);
      Check(bps > 0, "unsupported decoded E-AC-3 sample format");
      for (int i = 0; i < frame->nb_samples; ++i) {
        for (int ch = 0; ch < kChannels; ++ch) {
          const int plane = planar ? indexes[static_cast<size_t>(ch)] : 0;
          const int sample = planar ? i : i * kChannels + indexes[static_cast<size_t>(ch)];
          const uint8_t* p = frame->extended_data[plane] +
            static_cast<size_t>(sample) * bps;
          float value = 0.0f;
          switch (packed) {
            case AV_SAMPLE_FMT_FLT: std::memcpy(&value, p, sizeof(value)); break;
            case AV_SAMPLE_FMT_S16: { int16_t v; std::memcpy(&v,p,sizeof(v)); value=v/32768.0f; break; }
            case AV_SAMPLE_FMT_S32: { int32_t v; std::memcpy(&v,p,sizeof(v)); value=static_cast<float>(v/2147483648.0); break; }
            case AV_SAMPLE_FMT_DBL: { double v; std::memcpy(&v,p,sizeof(v)); value=static_cast<float>(v); break; }
            default: Fail("unsupported decoded E-AC-3 sample representation");
          }
          pcm.push_back(value);
        }
      }
      av_frame_unref(frame);
    }
  };

  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr, "allocate E-AC-3 input packet");
    Check(av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate E-AC-3 packet payload");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int ret = avcodec_send_packet(ctx, packet);
    av_packet_free(&packet);
    Check(ret >= 0, "submit E-AC-3 packet to decoder");
    drain();
  }
  Check(avcodec_send_packet(ctx, nullptr) >= 0, "flush E-AC-3 decoder");
  drain();
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return pcm;
}
} // namespace

int main() {
  const OpusSource source = MakeAndDecodeOpus();
  const auto opusStats = MeasureInterleaved(source.decodedInterleaved);
  Check(opusStats[0].tone > 0.05 && opusStats[2].tone > 0.05,
    "FFmpeg Opus decoder did not retain the two encoded front-channel tones");
  for (int ch : {1, 3, 4, 5})
    Check(opusStats[static_cast<size_t>(ch)].rms < 0.002,
      "FFmpeg Opus decoder unexpectedly populated an otherwise silent plane");

  const auto eac3Packets = EncodeEac3(source.decodedInterleaved);
  const auto decodedEac3 = DecodeEac3(eac3Packets);
  Check(decodedEac3.size() == source.decodedInterleaved.size(),
    "E-AC-3 round trip changed the total PCM sample count");
  const auto outputStats = MeasureInterleaved(decodedEac3);

  const std::array<const char*, kChannels> names = {
    "FL", "FR", "FC", "LFE", "BL", "BR"
  };
  std::printf("AUTONOMOUS PIPELINE: libopus multistream -> FFmpeg/libopus decode -> "
    "FFmpeg E-AC-3 encode -> FFmpeg E-AC-3 decode\n");
  std::printf("Input: %d Opus packets, %d ms each, 48 kHz, 5.1, "
    "encoder/OpusHead mapping=identity, streams=4, coupled=2\n",
    kOpusPackets, kOpusFrameSamples * 1000 / kRate);
  std::printf("Output: %zu E-AC-3 access units, %d kbps, 48 kHz, 5.1-back\n",
    eac3Packets.size(), kBitrate / 1000);
  std::printf("stage   channel  RMS         440-Hz amplitude\n");
  for (int ch = 0; ch < kChannels; ++ch) {
    std::printf("Opus    %-7s %.8f  %.8f\n", names[static_cast<size_t>(ch)],
      opusStats[static_cast<size_t>(ch)].rms, opusStats[static_cast<size_t>(ch)].tone);
    std::printf("E-AC-3  %-7s %.8f  %.8f\n", names[static_cast<size_t>(ch)],
      outputStats[static_cast<size_t>(ch)].rms, outputStats[static_cast<size_t>(ch)].tone);
  }

  Check(outputStats[0].tone > 0.04 && outputStats[2].tone > 0.04,
    "E-AC-3 round trip did not preserve the two decoded Opus signal planes");
  for (int ch : {1, 3, 4, 5})
    Check(outputStats[static_cast<size_t>(ch)].rms < 0.003,
      "bypass E-AC-3 round trip introduced material signal into a silent plane");
  std::puts("PASS: autonomous Opus 5.1 -> E-AC-3 5.1 -> decoded PCM round trip.");
  return 0;
}
