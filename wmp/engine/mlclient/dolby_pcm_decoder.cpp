#include "dolby_pcm_decoder.h"
#include "surround_upmix.hpp"
#include "Limelight.h"
#include <chrono>
#include <new>
#include <vector>
#include <atomic>
#include <cstring>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

class DolbyPcmDecoder {
public:
  ~DolbyPcmDecoder() { Cleanup(); }
  void SetUpmixEnabled(bool enabled) { m_UpmixEnabled.store(enabled, std::memory_order_release); }
  bool InitializeOpus(const OPUS_MULTISTREAM_CONFIGURATION* config, int channels) {
    Cleanup();
    if (!config || channels != config->channelCount ||
        (channels != 2 && channels != 6 && channels != 8) ||
        config->streams <= 0 || config->coupledStreams < 0 ||
        config->coupledStreams > config->streams ||
        config->streams + config->coupledStreams > 255) return false;
    const AVCodec* decoder = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    if (!decoder) return false;
    m_Context = avcodec_alloc_context3(decoder);
    m_Frame = av_frame_alloc();
    if (!m_Context || !m_Frame) { Cleanup(); return false; }
    const int extraSize = channels == 2 ? 19 : 21 + channels;
    m_Context->extradata = static_cast<uint8_t*>(
      av_mallocz(static_cast<size_t>(extraSize) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!m_Context->extradata) { Cleanup(); return false; }
    m_Context->extradata_size = extraSize;
    uint8_t* head = m_Context->extradata;
    std::memcpy(head, "OpusHead", 8);
    head[8] = 1; head[9] = static_cast<uint8_t>(channels);
    head[10] = head[11] = 0;
    head[12] = 0x80; head[13] = 0xBB; head[14] = head[15] = 0;
    head[16] = head[17] = 0;
    head[18] = channels == 2 ? 0 : 255;
    if (channels > 2) {
      head[19] = static_cast<uint8_t>(config->streams);
      head[20] = static_cast<uint8_t>(config->coupledStreams);
      for (int i = 0; i < channels; ++i) head[21 + i] = config->mapping[i];
    }
    m_Context->thread_count = 1;
    m_Context->sample_rate = 48000;
    m_Channels = channels;
    m_OutputLayout = channels == 2 ? AV_CH_LAYOUT_STEREO :
      (channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1);
    m_OpusInputLayout = channels == 2 ? AV_CH_LAYOUT_STEREO :
      (channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK);
    if (avcodec_open2(m_Context, decoder, nullptr) < 0) { Cleanup(); return false; }
    m_IsOpus = true;
    return true;
  }
  bool Initialize(bool eac3, int channels) {
    Cleanup();
    if (channels != 2 && channels != 6 && channels != 8) return false;
    const AVCodec* decoder = avcodec_find_decoder(eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3);
    if (!decoder) return false;
    m_Context = avcodec_alloc_context3(decoder);
    m_Frame = av_frame_alloc();
    if (!m_Context || !m_Frame) { Cleanup(); return false; }
    m_Context->thread_count = 1;
    m_Context->sample_rate = 48000;
    m_Channels = channels;
    m_OutputLayout = channels == 2 ? AV_CH_LAYOUT_STEREO :
      (channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1);
    if (avcodec_open2(m_Context, decoder, nullptr) < 0) { Cleanup(); return false; }
    return true;
  }
  bool Decode(const uint8_t* data, int size, std::vector<int16_t>& pcm,
              int& samples, bool stats) {
    const bool upmixEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
    pcm.clear(); samples = 0;
    if (!m_Context || !m_Frame || !data || size <= 0) return false;
    const auto start = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    AVPacket* packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, size) < 0) { av_packet_free(&packet); return false; }
    std::memcpy(packet->data, data, static_cast<size_t>(size));
    const int sent = avcodec_send_packet(m_Context, packet);
    av_packet_free(&packet);
    if (sent < 0) return false;
    for (;;) {
      const int received = avcodec_receive_frame(m_Context, m_Frame);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) break;
      if (received < 0 || m_Frame->nb_samples <= 0) { av_frame_unref(m_Frame); return false; }
      if (m_IsOpus) {
        av_channel_layout_uninit(&m_Frame->ch_layout);
        if (av_channel_layout_from_mask(&m_Frame->ch_layout, m_OpusInputLayout) < 0) {
          av_frame_unref(m_Frame); return false;
        }
      }
      if (upmixEnabled) {
        // Keep this packet's filtered output private until the complete filter
        // operation succeeds. A failed optional filter must not fail decoding.
        std::vector<int16_t> upmixedPcm;
        m_UpmixFilter.SetOutputLayout(m_OutputLayout);
        if (m_UpmixFilter.Process(m_Frame, [&](AVFrame* upmixed, int validSamples) {
              return AppendPcm(upmixed, validSamples, upmixedPcm);
            })) {
          pcm.insert(pcm.end(), upmixedPcm.begin(), upmixedPcm.end());
          av_frame_unref(m_Frame);
          continue;
        }

        // The original decoded frame is still owned by m_Frame (the filter
        // source uses KEEP_REF). Discard filter state and its provisional
        // output, reset swresample, then process this frame normally.
        m_UpmixFilter.Cleanup();
        ResetResampler();
      }
      if (!m_UpmixFilter.Flush([&](AVFrame* upmixed, int validSamples) {
            return AppendPcm(upmixed, validSamples, pcm);
          })) {
        // Flush belongs to the optional filter. Drop its remaining state and
        // continue decoding the current frame through the ordinary path.
        m_UpmixFilter.Cleanup();
        ResetResampler();
      }
      AVChannelLayout input = {};
      if (m_Frame->ch_layout.nb_channels > 0) {
        if (av_channel_layout_copy(&input, &m_Frame->ch_layout) < 0) { av_frame_unref(m_Frame); return false; }
      } else av_channel_layout_default(&input, m_Channels);
      const int rate = m_Frame->sample_rate > 0 ? m_Frame->sample_rate : m_Context->sample_rate;
      const bool ready = rate > 0 && Configure(input, static_cast<AVSampleFormat>(m_Frame->format), rate);
      av_channel_layout_uninit(&input);
      if (!ready) { av_frame_unref(m_Frame); return false; }
      const int capacity = swr_get_out_samples(m_Resampler, m_Frame->nb_samples);
      if (capacity <= 0) { av_frame_unref(m_Frame); return false; }
      const size_t offset = pcm.size();
      pcm.resize(offset + static_cast<size_t>(capacity) * static_cast<size_t>(m_Channels));
      uint8_t* output[] = { reinterpret_cast<uint8_t*>(pcm.data() + offset) };
      const int converted = swr_convert(m_Resampler, output, capacity,
        const_cast<const uint8_t**>(m_Frame->extended_data), m_Frame->nb_samples);
      av_frame_unref(m_Frame);
      if (converted < 0) return false;
      pcm.resize(offset + static_cast<size_t>(converted) * static_cast<size_t>(m_Channels));
    }
    if (pcm.size() % static_cast<size_t>(m_Channels) != 0) return false;
    samples = static_cast<int>(pcm.size() / static_cast<size_t>(m_Channels));
    if (stats) {
      const auto elapsed = std::chrono::steady_clock::now() - start;
      m_TimeNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()), std::memory_order_relaxed);
      m_Count.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
  }
  uint32_t AverageUs() const {
    const uint64_t count = m_Count.load(std::memory_order_relaxed);
    if (!count) return 0;
    const uint64_t value = m_TimeNs.load(std::memory_order_relaxed) / count / 1000ull;
    return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
  }
  void Cleanup() {
    m_UpmixFilter.Cleanup();
    swr_free(&m_Resampler);
    if (m_InputLayout) { av_channel_layout_uninit(m_InputLayout); av_freep(&m_InputLayout); }
    av_frame_free(&m_Frame);
    avcodec_free_context(&m_Context);
    m_Channels = 0; m_InputFormat = AV_SAMPLE_FMT_NONE; m_InputRate = 0;
    m_IsOpus = false; m_OpusInputLayout = 0;
    m_TimeNs.store(0, std::memory_order_relaxed); m_Count.store(0, std::memory_order_relaxed);
  }
private:
  void ResetResampler() {
    swr_free(&m_Resampler);
    if (m_InputLayout) {
      av_channel_layout_uninit(m_InputLayout);
      av_freep(&m_InputLayout);
    }
    m_InputFormat = AV_SAMPLE_FMT_NONE;
    m_InputRate = 0;
  }

  bool AppendPcm(AVFrame* frame, int validSamples, std::vector<int16_t>& pcm) {
    AVChannelLayout input = {};
    if (av_channel_layout_copy(&input, &frame->ch_layout) < 0) return false;
    const bool ready = Configure(input, static_cast<AVSampleFormat>(frame->format), frame->sample_rate);
    av_channel_layout_uninit(&input);
    if (!ready) return false;
    const int capacity = swr_get_out_samples(m_Resampler, validSamples);
    if (capacity <= 0) return false;
    const size_t offset = pcm.size();
    pcm.resize(offset + static_cast<size_t>(capacity) * static_cast<size_t>(m_Channels));
    uint8_t* output[] = { reinterpret_cast<uint8_t*>(pcm.data() + offset) };
    const int converted = swr_convert(m_Resampler, output, capacity,
      const_cast<const uint8_t**>(frame->extended_data), validSamples);
    if (converted < 0) return false;
    pcm.resize(offset + static_cast<size_t>(converted) * static_cast<size_t>(m_Channels));
    return true;
  }
  bool Configure(const AVChannelLayout& input, AVSampleFormat format, int rate) {
    if (m_Resampler && m_InputLayout && av_channel_layout_compare(m_InputLayout, &input) == 0 &&
        m_InputFormat == format && m_InputRate == rate) return true;
    swr_free(&m_Resampler);
    if (m_InputLayout) { av_channel_layout_uninit(m_InputLayout); av_freep(&m_InputLayout); }
    AVChannelLayout output = {};
    av_channel_layout_from_mask(&output, m_OutputLayout);
    const int result = swr_alloc_set_opts2(&m_Resampler, &output, AV_SAMPLE_FMT_S16, 48000,
      &input, format, rate, 0, nullptr);
    av_channel_layout_uninit(&output);
    if (result < 0 || !m_Resampler || swr_init(m_Resampler) < 0) return false;
    m_InputLayout = static_cast<AVChannelLayout*>(av_mallocz(sizeof(AVChannelLayout)));
    if (!m_InputLayout || av_channel_layout_copy(m_InputLayout, &input) < 0) {
      if (m_InputLayout) av_freep(&m_InputLayout);
      swr_free(&m_Resampler); return false;
    }
    m_InputFormat = format; m_InputRate = rate;
    return true;
  }
  SurroundUpmixFilter m_UpmixFilter;
  std::atomic<bool> m_UpmixEnabled{false};
  AVCodecContext* m_Context = nullptr;
  AVFrame* m_Frame = nullptr;
  SwrContext* m_Resampler = nullptr;
  AVChannelLayout* m_InputLayout = nullptr;
  AVSampleFormat m_InputFormat = AV_SAMPLE_FMT_NONE;
  int m_InputRate = 0, m_Channels = 0;
  uint64_t m_OutputLayout = 0;
  uint64_t m_OpusInputLayout = 0;
  bool m_IsOpus = false;
  std::atomic<uint64_t> m_TimeNs{0}, m_Count{0};
};

/* The manually mapped host does not run C++ global constructors. */
static DolbyPcmDecoder* s_decoder;
static std::vector<int16_t>* s_pcm;
extern "C" int dolby_pcm_decoder_init_opus(const void* opusConfiguration, int channels) {
  dolby_pcm_decoder_cleanup();
  s_decoder = new (std::nothrow) DolbyPcmDecoder();
  s_pcm = new (std::nothrow) std::vector<int16_t>();
  if (!s_decoder || !s_pcm ||
      !s_decoder->InitializeOpus(
        static_cast<const OPUS_MULTISTREAM_CONFIGURATION*>(opusConfiguration), channels)) {
    dolby_pcm_decoder_cleanup(); return -1;
  }
  return 0;
}
extern "C" int dolby_pcm_decoder_init(int eac3, int channels) {
  dolby_pcm_decoder_cleanup();
  s_decoder = new (std::nothrow) DolbyPcmDecoder();
  s_pcm = new (std::nothrow) std::vector<int16_t>();
  if (!s_decoder || !s_pcm || !s_decoder->Initialize(eac3 != 0, channels)) {
    dolby_pcm_decoder_cleanup(); return -1;
  }
  return 0;
}
extern "C" int dolby_pcm_decoder_set_upmix_enabled(int enabled) {
  if (!s_decoder) return -1;
  s_decoder->SetUpmixEnabled(enabled != 0);
  return 0;
}
extern "C" int dolby_pcm_decoder_process(const uint8_t* data, int size, int stats,
    const int16_t** pcm, int* samples) {
  if (!pcm || !samples || !s_decoder || !s_pcm) return -1;
  *pcm = nullptr; *samples = 0;
  if (!s_decoder->Decode(data, size, *s_pcm, *samples, stats != 0)) return -1;
  *pcm = s_pcm->empty() ? nullptr : s_pcm->data();
  return 0;
}
extern "C" uint32_t dolby_pcm_decoder_average_latency_us(void) {
  return s_decoder ? s_decoder->AverageUs() : 0;
}
extern "C" void dolby_pcm_decoder_cleanup(void) {
  if (s_decoder) { s_decoder->Cleanup(); delete s_decoder; s_decoder = nullptr; }
  if (s_pcm) { delete s_pcm; s_pcm = nullptr; }
}
