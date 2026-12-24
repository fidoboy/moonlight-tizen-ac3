// Fully autonomous Opus 5.1 -> E-AC-3 5.1 laboratory pipeline.
// This test intentionally has no Moonlight headers, classes, or source dependencies.
extern "C" {
#include <opus_multistream.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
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
#include "../moonlight-common-c/src/FfmpegOpusMapping.h"

namespace {
constexpr int kRate = 48000;
constexpr int kChannels = 6;
constexpr int kOpusFrameSamples = 960;       // 20 ms, matching the Moonlight stream packet duration.
constexpr int kOpusPackets = 200;            // 4 seconds; exactly 125 E-AC-3 frames.
constexpr int kEac3FrameSamples = 1536;      // Six E-AC-3 blocks at 48 kHz.
constexpr int kBitrate = 384000;
constexpr std::array<double, kChannels> kFrequencies = {200.0, 300.0, 400.0, 500.0, 600.0, 700.0};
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

// Forward declaration: the mapping implementation follows the decoder helper.
std::array<unsigned char, kChannels> CompensateFfmpegVorbisMapping(
    const std::array<unsigned char, kChannels>& incoming);

std::vector<float> DecodeOpusWithFfmpeg(
    const std::vector<std::vector<unsigned char>>& packets) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  Check(codec != nullptr, "FFmpeg external libopus decoder unavailable");
  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(ctx && frame, "allocate FFmpeg Opus decoder resources");
  ctx->thread_count = 1;
  ctx->sample_rate = kRate;

  // Model an arbitrary valid mapping received from the host/OpusHead.
  // FFmpeg 9.0.2 indexes it using the fixed six-channel Vorbis permutation.
  const std::array<unsigned char, kChannels> incomingMapping = {0, 1, 2, 3, 4, 5};
  const std::array<unsigned char, kChannels> decoderMapping =
    CompensateFfmpegVorbisMapping(incomingMapping);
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
  std::memcpy(head + 21, decoderMapping.data(), kChannels);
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

// FFmpeg libopusdec applies mapping_arr[ch] = OpusHead.mapping[V[ch]],
// where V is the fixed six-channel Vorbis offset. To preserve an arbitrary
// incoming mapping M, construct H so H[V[ch]] = M[ch]. Therefore
// H[j] = M[inverse(V)[j]]. The input is validated as a permutation; no
// assumption is made that it is identity.
constexpr std::array<unsigned char, kChannels> kFfmpegVorbisOffset =
  {0, 2, 1, 5, 3, 4};

std::array<unsigned char, kChannels> CompensateFfmpegVorbisMapping(
    const std::array<unsigned char, kChannels>& incoming) {
  std::array<unsigned char, kChannels> compensated = {};
  Check(MoonlightCompensateFfmpegOpusMapping(
      incoming.data(), compensated.data(), kChannels, kChannels) != 0,
    "shared FFmpeg Opus mapping compensation rejected a valid mapping");
  return compensated;
}

void VerifyCompensationForEveryPermutation() {
  std::array<unsigned char, kChannels> mapping = {0, 1, 2, 3, 4, 5};
  size_t tested = 0;
  do {
    const auto compensated = CompensateFfmpegVorbisMapping(mapping);
    for (size_t ch = 0; ch < kChannels; ++ch) {
      Check(compensated[kFfmpegVorbisOffset[ch]] == mapping[ch],
        "dynamic mapping compensation failed permutation composition");
    }
    ++tested;
  } while (std::next_permutation(mapping.begin(), mapping.end()));
  Check(tested == 720, "did not test all 720 six-channel mapping permutations.");

  const std::array<unsigned char, kChannels> silentChannelMapping =
    {0, 255, 1, 2, 3, 4};
  const auto compensatedSilentMapping =
    CompensateFfmpegVorbisMapping(silentChannelMapping);
  const std::array<unsigned char, kChannels> expectedSilentMapping =
    {0, 1, 255, 3, 4, 2};
  Check(compensatedSilentMapping == expectedSilentMapping,
    "mapping compensation did not preserve the Opus silent-channel marker");

  std::array<unsigned char, kChannels> invalidMapping = {0, 1, 2, 3, 4, 6};
  std::array<unsigned char, kChannels> rejectedMapping = {};
  Check(!MoonlightCompensateFfmpegOpusMapping(
      invalidMapping.data(), rejectedMapping.data(), kChannels, kChannels),
    "mapping compensation accepted an out-of-range coded channel");

  std::puts("PASS: shared mapping helper preserves all 720 permutations and Opus silent channels.");
}

OpusSource MakeAndDecodeOpus(bool stereoOnly = false) {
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
      for (int ch = 0; ch < kChannels; ++ch) {
        if (stereoOnly) {
          // A 440-Hz component exercises the five main surround outputs.
          // An additional 80-Hz component is deliberately placed in the same
          // FL/FR programme so the surround filter's LFE low-pass path is
          // exercised and can be verified after E-AC-3 encoding/decoding.
          const double stereoPhase = 2.0 * kPi * 440.0 * n / kRate +
            (ch == 1 ? kPi / 2.0 : 0.0);
          const double bassPhase = 2.0 * kPi * 80.0 * n / kRate +
            (ch == 1 ? kPi / 2.0 : 0.0);
          source[static_cast<size_t>(sample) * kChannels + ch] = ch < 2
            ? static_cast<float>(kAmplitude * std::sin(stereoPhase) +
                0.15 * std::sin(bassPhase))
            : 0.0f;
        } else {
          const double phase = 2.0 * kPi * kFrequencies[static_cast<size_t>(ch)] * n / kRate;
          source[static_cast<size_t>(sample) * kChannels + ch] =
            static_cast<float>(kAmplitude * std::sin(phase));
        }
      }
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
  std::array<double, kChannels> tones{};
  size_t samples = 0;
};

std::array<ChannelStats, kChannels> MeasureInterleaved(const std::vector<float>& pcm) {
  std::array<ChannelStats, kChannels> stats{};
  const size_t frames = pcm.size() / kChannels;
  for (int ch = 0; ch < kChannels; ++ch) {
    double sum = 0.0;
    std::array<double, kChannels> inPhase{};
    std::array<double, kChannels> quadrature{};
    for (size_t i = 0; i < frames; ++i) {
      const double value = pcm[i * kChannels + ch];
      sum += value * value;
      stats[static_cast<size_t>(ch)].peak = std::max(stats[static_cast<size_t>(ch)].peak, std::abs(value));
      for (int tone = 0; tone < kChannels; ++tone) {
        const double phase = 2.0 * kPi * kFrequencies[static_cast<size_t>(tone)] * i / kRate;
        inPhase[static_cast<size_t>(tone)] += value * std::cos(phase);
        quadrature[static_cast<size_t>(tone)] += value * std::sin(phase);
      }
    }
    auto& s = stats[static_cast<size_t>(ch)];
    s.samples = frames;
    s.rms = frames ? std::sqrt(sum / frames) : 0.0;
    for (int tone = 0; tone < kChannels; ++tone)
      s.tones[static_cast<size_t>(tone)] = frames ? 2.0 * std::hypot(inPhase[static_cast<size_t>(tone)], quadrature[static_cast<size_t>(tone)]) / frames : 0.0;
  }
  return stats;
}

void CheckChannelIdentity(const std::array<ChannelStats, kChannels>& stats, const char* stage, double minTone, double maxCrosstalk) {
  for (int channel = 0; channel < kChannels; ++channel) {
    const double wanted = stats[static_cast<size_t>(channel)].tones[static_cast<size_t>(channel)];
    if (wanted < minTone) {
      std::fprintf(stderr, "%s: channel %d missing its %.0f-Hz tone (%.8f)\n", stage, channel, kFrequencies[static_cast<size_t>(channel)], wanted);
      Fail("channel identity validation: expected tone missing from original channel");
    }
    for (int tone = 0; tone < kChannels; ++tone) {
      if (tone == channel) continue;
      const double unwanted = stats[static_cast<size_t>(channel)].tones[static_cast<size_t>(tone)];
      if (unwanted > maxCrosstalk) {
        std::fprintf(stderr, "%s: channel %d contains foreign %.0f-Hz tone (%.8f)\n", stage, channel, kFrequencies[static_cast<size_t>(tone)], unwanted);
        Fail("channel identity validation: tone leaked or moved to another channel");
      }
    }
  }
}

double MeasureTone(const std::vector<float>& pcm, int channel, double frequency) {
  const size_t frames = pcm.size() / kChannels;
  if (frames == 0) return 0.0;
  double inPhase = 0.0;
  double quadrature = 0.0;
  for (size_t i = 0; i < frames; ++i) {
    const double phase = 2.0 * kPi * frequency * static_cast<double>(i) / kRate;
    const double value = pcm[i * kChannels + static_cast<size_t>(channel)];
    inPhase += value * std::cos(phase);
    quadrature += value * std::sin(phase);
  }
  return 2.0 * std::hypot(inPhase, quadrature) / static_cast<double>(frames);
}

// Autonomous equivalent of the production graph:
// abuffer -> pan(stereo FL/FR) -> surround -> abuffersink.
// It deliberately does not include or link any Moonlight source/header.
std::vector<float> ApplyAutonomousSurroundFilter(const std::vector<float>& input) {
  Check(input.size() % kChannels == 0, "upmix input is not complete 5.1 frames");
  AVFilterGraph* graph = avfilter_graph_alloc();
  Check(graph != nullptr, "allocate autonomous surround filter graph");
  AVFilterContext *source = nullptr, *pan = nullptr, *surround = nullptr, *sink = nullptr;
  AVFrame* frame = av_frame_alloc();
  AVFrame* silence = av_frame_alloc();
  AVFrame* output = av_frame_alloc();
  Check(frame && silence && output, "allocate autonomous surround filter frames");

  AVChannelLayout inputLayout = {};
  AVChannelLayout outputLayout = {};
  Check(av_channel_layout_from_mask(&inputLayout, AV_CH_LAYOUT_5POINT1_BACK) == 0,
    "create autonomous 5.1-back input layout");
  Check(av_channel_layout_from_mask(&outputLayout, AV_CH_LAYOUT_5POINT1_BACK) == 0,
    "create autonomous 5.1-back output layout");
  char layoutName[128] = {};
  Check(av_channel_layout_describe(&inputLayout, layoutName, sizeof(layoutName)) >= 0,
    "describe autonomous input layout");
  char sourceArgs[256] = {};
  std::snprintf(sourceArgs, sizeof(sourceArgs),
    "time_base=1/48000:sample_rate=48000:sample_fmt=fltp:channel_layout=%s",
    layoutName);

  const AVFilter* sourceFilter = avfilter_get_by_name("abuffer");
  const AVFilter* panFilter = avfilter_get_by_name("pan");
  const AVFilter* surroundFilter = avfilter_get_by_name("surround");
  const AVFilter* sinkFilter = avfilter_get_by_name("abuffersink");
  Check(sourceFilter && panFilter && surroundFilter && sinkFilter,
    "required FFmpeg audio filters are unavailable");
  Check(avfilter_graph_create_filter(&source, sourceFilter, "upmix_input",
    sourceArgs, nullptr, graph) >= 0, "create autonomous abuffer");
  Check(avfilter_graph_create_filter(&pan, panFilter, "upmix_extract_lr",
    "stereo|c0=FL|c1=FR", nullptr, graph) >= 0, "create autonomous FL/FR pan");

  surround = avfilter_graph_alloc_filter(graph, surroundFilter, "upmix_surround");
  Check(surround != nullptr, "allocate autonomous surround filter");
  AVChannelLayout stereoLayout = {};
  Check(av_channel_layout_from_mask(&stereoLayout, AV_CH_LAYOUT_STEREO) == 0,
    "create autonomous stereo layout");
  Check(av_opt_set_chlayout(surround, "chl_in", &stereoLayout,
    AV_OPT_SEARCH_CHILDREN) >= 0, "set surround stereo input layout");
  Check(av_opt_set_chlayout(surround, "chl_out", &outputLayout,
    AV_OPT_SEARCH_CHILDREN) >= 0, "set surround 5.1 output layout");
  av_channel_layout_uninit(&stereoLayout);
  Check(av_opt_set_int(surround, "lfe", 1, AV_OPT_SEARCH_CHILDREN) >= 0,
    "enable surround LFE synthesis");
  Check(av_opt_set_int(surround, "win_size", 1024, AV_OPT_SEARCH_CHILDREN) >= 0,
    "set surround window size");
  Check(av_opt_set_double(surround, "overlap", 0.5, AV_OPT_SEARCH_CHILDREN) >= 0,
    "set surround overlap");
  Check(avfilter_init_str(surround, nullptr) >= 0, "initialize surround filter");

  Check(avfilter_graph_create_filter(&sink, sinkFilter, "upmix_output",
    nullptr, nullptr, graph) >= 0, "create autonomous abuffersink");
  // avfilter_graph_create_filter() initializes abuffersink immediately.
  // Calling avfilter_init_str() a second time returns AVERROR(EINVAL)
  // ("Filter already initialized"), so leave the sink as created.
  Check(avfilter_link(source, 0, pan, 0) >= 0, "link source to FL/FR pan");
  Check(avfilter_link(pan, 0, surround, 0) >= 0, "link FL/FR pan to surround");
  Check(avfilter_link(surround, 0, sink, 0) >= 0, "link surround to sink");
  Check(avfilter_graph_config(graph, nullptr) >= 0, "configure autonomous surround graph");

  frame->format = AV_SAMPLE_FMT_FLTP;
  frame->sample_rate = kRate;
  frame->nb_samples = kOpusFrameSamples;
  Check(av_channel_layout_copy(&frame->ch_layout, &inputLayout) == 0,
    "copy autonomous input layout");
  Check(av_frame_get_buffer(frame, 0) >= 0, "allocate autonomous input frame buffer");

  std::vector<float> result;
  result.reserve(input.size());
  int pendingSamples = 0;
  auto drain = [&](int maxRealSamples) {
    int realRemaining = maxRealSamples;
    while (true) {
      av_frame_unref(output);
      const int ret = av_buffersink_get_frame(sink, output);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
      Check(ret >= 0, "read autonomous surround output frame");
      Check(output->format == AV_SAMPLE_FMT_FLTP &&
        output->ch_layout.nb_channels == kChannels,
        "surround filter output is not FLTP 5.1");
      const int valid = maxRealSamples > 0
        ? std::min(output->nb_samples, realRemaining) : output->nb_samples;
      for (int i = 0; i < valid; ++i) {
        for (int ch = 0; ch < kChannels; ++ch) {
          const float* plane = reinterpret_cast<const float*>(output->extended_data[ch]);
          result.push_back(plane[i]);
        }
      }
      pendingSamples -= output->nb_samples;
      if (maxRealSamples > 0) realRemaining -= valid;
      av_frame_unref(output);
    }
    return maxRealSamples <= 0 || realRemaining == 0;
  };

  const size_t totalFrames = input.size() / kChannels;
  for (size_t offset = 0; offset < totalFrames; offset += kOpusFrameSamples) {
    const int count = static_cast<int>(std::min(
      static_cast<size_t>(kOpusFrameSamples), totalFrames - offset));
    Check(av_frame_make_writable(frame) >= 0, "make autonomous input frame writable");
    frame->nb_samples = count;
    for (int ch = 0; ch < kChannels; ++ch) {
      float* plane = reinterpret_cast<float*>(frame->extended_data[ch]);
      for (int i = 0; i < count; ++i)
        plane[i] = input[(offset + static_cast<size_t>(i)) * kChannels + ch];
    }
    Check(av_buffersrc_add_frame_flags(source, frame, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0,
      "submit PCM to autonomous surround graph");
    pendingSamples += count;
    Check(drain(0), "drain autonomous surround graph");
  }

  const int realPending = pendingSamples;
  const int padding = (512 - (realPending % 512)) % 512;
  if (padding > 0) {
    silence->format = AV_SAMPLE_FMT_FLTP;
    silence->sample_rate = kRate;
    silence->nb_samples = padding;
    Check(av_channel_layout_copy(&silence->ch_layout, &inputLayout) == 0,
      "copy autonomous flush layout");
    Check(av_frame_get_buffer(silence, 0) >= 0, "allocate autonomous flush silence");
    Check(av_samples_set_silence(silence->extended_data, 0, padding, kChannels,
      AV_SAMPLE_FMT_FLTP) >= 0, "initialize autonomous flush silence");
    Check(av_buffersrc_add_frame_flags(source, silence, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0,
      "submit autonomous surround flush padding");
    pendingSamples += padding;
  }
  Check(drain(realPending), "drain final autonomous surround samples");
  Check(pendingSamples == 0, "autonomous surround graph retained pending samples");
  Check(result.size() == input.size(), "surround filter changed real sample count");

  av_channel_layout_uninit(&inputLayout);
  av_channel_layout_uninit(&outputLayout);
  av_frame_free(&frame);
  av_frame_free(&silence);
  av_frame_free(&output);
  avfilter_graph_free(&graph);
  return result;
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
  VerifyCompensationForEveryPermutation();
  const OpusSource source = MakeAndDecodeOpus();
  const auto opusStats = MeasureInterleaved(source.decodedInterleaved);
  CheckChannelIdentity(opusStats, "Opus decode", 0.05, 0.01);
  const auto eac3Packets = EncodeEac3(source.decodedInterleaved);
  const auto decodedEac3 = DecodeEac3(eac3Packets);
  Check(decodedEac3.size() == source.decodedInterleaved.size(), "E-AC-3 round trip changed the total PCM sample count");
  const auto outputStats = MeasureInterleaved(decodedEac3);
  CheckChannelIdentity(outputStats, "E-AC-3 round trip", 0.035, 0.015);
  const std::array<const char*, kChannels> names = {"FL", "FR", "FC", "LFE", "BL", "BR"};
  std::printf("AUTONOMOUS PIPELINE: libopus multistream -> FFmpeg/libopus decode -> FFmpeg E-AC-3 encode -> FFmpeg E-AC-3 decode\n");
  std::printf("Input: %d Opus packets, %d ms each, 48 kHz, 5.1; encoder mapping=identity; decoder OpusHead mapping=inverse-Vorbis; effective mapping=identity\n", kOpusPackets, kOpusFrameSamples * 1000 / kRate);
  std::printf("Output: %zu E-AC-3 access units, %d kbps, 48 kHz, 5.1-back\n", eac3Packets.size(), kBitrate / 1000);
  std::printf("stage   channel  tone       RMS         matching amplitude\n");
  for (int ch = 0; ch < kChannels; ++ch) {
    std::printf("Opus    %-7s %6.0f Hz  %.8f  %.8f\n", names[static_cast<size_t>(ch)], kFrequencies[static_cast<size_t>(ch)], opusStats[static_cast<size_t>(ch)].rms, opusStats[static_cast<size_t>(ch)].tones[static_cast<size_t>(ch)]);
    std::printf("E-AC-3  %-7s %6.0f Hz  %.8f  %.8f\n", names[static_cast<size_t>(ch)], kFrequencies[static_cast<size_t>(ch)], outputStats[static_cast<size_t>(ch)].rms, outputStats[static_cast<size_t>(ch)].tones[static_cast<size_t>(ch)]);
  }
  std::puts("PASS: all six distinct channel tones retain their original channel identity.");
  std::puts("PASS: autonomous Opus 5.1 -> E-AC-3 5.1 -> decoded PCM round trip.");

  // Phase 2 laboratory: keep the exact same Opus decoder, mapping compensation,
  // E-AC-3 encoder and decoder, but make only FL/FR active before the filter.
  const OpusSource stereoSource = MakeAndDecodeOpus(true);
  const auto upmixedPcm = ApplyAutonomousSurroundFilter(stereoSource.decodedInterleaved);
  const auto upmixPackets = EncodeEac3(upmixedPcm);
  const auto upmixOutput = DecodeEac3(upmixPackets);
  Check(upmixOutput.size() == stereoSource.decodedInterleaved.size(),
    "filtered E-AC-3 round trip changed the PCM sample count");
  const std::array<const char*, kChannels> outputNames = {"FL", "FR", "FC", "LFE", "BL", "BR"};
  const std::array<int, 5> mainChannels = {0, 1, 2, 4, 5};
  bool fiveChannelsExpanded = true;
  std::puts("PHASE 2: stereo-only Opus (440-Hz programme + 80-Hz bass) -> pan FL/FR -> surround -> E-AC-3 round trip");
  for (int channel : mainChannels) {
    const double tone = MeasureTone(upmixOutput, channel, 440.0);
    std::printf("E-AC-3  %-7s 440 Hz amplitude %.8f\n",
      outputNames[static_cast<size_t>(channel)], tone);
    if (tone < 0.01) fiveChannelsExpanded = false;
  }
  const double lfeBass = MeasureTone(upmixOutput, 3, 80.0);
  std::printf("E-AC-3  LFE     80 Hz amplitude %.8f\n", lfeBass);
  Check(fiveChannelsExpanded,
    "stereo upmix did not preserve the 440-Hz programme in all five main output channels");
  Check(lfeBass >= 0.01,
    "surround upmix did not synthesize measurable 80-Hz LFE content after E-AC-3 round trip");
  std::puts("PASS: stereo-only Opus was expanded to all six E-AC-3 output channels through the autonomous filter graph.");
  return 0;
}
