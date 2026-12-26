#include "opus_dolby_transcoder.hpp"
#include "surround_upmix.hpp"
#include "surround_upmix_mode.hpp"
#include "surround_upmix_matrix_avframe.hpp"
#include "../moonlight-common-c/src/FfmpegOpusMapping.h"

extern "C" {
#include "Limelight.h"
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cstring>
#include <limits>
#include <map>

// The FIFO and staging buffers are reserved during Initialize(). Audio
// processing never reallocates the FIFO on the receive thread.
static int WriteAudioFifoFrame(AVAudioFifo* fifo, AVFrame* frame, int samples) {
  if (samples <= 0) return 0;
  if (fifo == nullptr || frame == nullptr || frame->extended_data == nullptr ||
      av_audio_fifo_space(fifo) < samples) return 0;
  return av_audio_fifo_write(
    fifo, reinterpret_cast<void**>(frame->extended_data), samples);
}

static bool WriteUpmixFifoFrame(AVAudioFifo* fifo, AVFrame* frame, int samples) {
  return samples <= 0 || WriteAudioFifoFrame(fifo, frame, samples) == samples;
}

struct EmssAudioStagingState {
  AVFrame* bypassFrame = nullptr;
  SwrContext* bypassResampler = nullptr;
  bool shadowPrepared = false;
  int upmixSamples = 0;
  int bypassSamples = 0;
};

static std::map<OpusDolbyTranscoder*, EmssAudioStagingState> s_audioStaging;

// The map is populated during Initialize() and only read while streaming.
// Cleanup() erases the entry after the audio thread has stopped.
static EmssAudioStagingState& GetAudioStaging(OpusDolbyTranscoder* transcoder) {
  return s_audioStaging[transcoder];
}

static EmssAudioStagingState* FindAudioStaging(OpusDolbyTranscoder* transcoder) {
  auto it = s_audioStaging.find(transcoder);
  return it == s_audioStaging.end() ? nullptr : &it->second;
}

static void ReleaseAudioStaging(OpusDolbyTranscoder* transcoder) {
  auto it = s_audioStaging.find(transcoder);
  if (it == s_audioStaging.end()) return;
  av_frame_free(&it->second.bypassFrame);
  swr_free(&it->second.bypassResampler);
  s_audioStaging.erase(it);
}

OpusDolbyTranscoder::~OpusDolbyTranscoder() {
  Cleanup();
}

void OpusDolbyTranscoder::SetUpmixEnabled(bool enabled) {
  const bool wasEnabled = m_UpmixEnabled.load(std::memory_order_acquire);
  if (enabled && !wasEnabled) {
    // Publish the reset before enabling so AudioRecv observes both atomics in order.
    m_MatrixResetRequested.store(true, std::memory_order_release);
  }
  const EmssAudioStagingState* staging = FindAudioStaging(this);
  const bool stagingReady = m_Channels <= 2 ||
    (m_MatrixFrame != nullptr && staging != nullptr && staging->bypassFrame != nullptr);
  m_UpmixEnabled.store(enabled && m_InputChannels >= 6 && m_Channels >= 6 &&
    stagingReady, std::memory_order_release);
}

bool OpusDolbyTranscoder::Initialize(
  const void* opusConfiguration,
  int outputChannels,
  bool useBackSurround,
  bool eac3,
  uint16_t preSkipSamples
) {
  Cleanup();

  const auto* opusConfig =
    static_cast<const OPUS_MULTISTREAM_CONFIGURATION*>(opusConfiguration);
  if (opusConfig == nullptr ||
      (opusConfig->channelCount != 2 && opusConfig->channelCount != 6 && opusConfig->channelCount != 8) ||
      (outputChannels != 2 && outputChannels != 6) ||
      (eac3 && outputChannels > 6) ||
      opusConfig->streams <= 0 ||
      opusConfig->coupledStreams < 0 ||
      opusConfig->coupledStreams > opusConfig->streams ||
      opusConfig->streams + opusConfig->coupledStreams > 255) {
    return false;
  }

  // The Opus decoder follows the negotiated input stream layout. Dolby encoders
  // are configured independently: the E-AC-3 path is limited to stereo or 5.1,
  // so an unexpected 7.1 Opus stream is downmixed before encoding.
  m_InputChannels = opusConfig->channelCount;
  m_InputChannelLayout = m_InputChannels == 2 ? AV_CH_LAYOUT_STEREO :
    (m_InputChannels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK);
  m_Channels = outputChannels;
  m_ChannelLayout = outputChannels == 2 ? AV_CH_LAYOUT_STEREO :
    (useBackSurround ? AV_CH_LAYOUT_5POINT1_BACK : AV_CH_LAYOUT_5POINT1);

  const AVCodec* decoder = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  const AVCodec* encoder = avcodec_find_encoder(eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3);
  if (decoder == nullptr || encoder == nullptr) {
    Cleanup();
    return false;
  }

  m_DecoderContext = avcodec_alloc_context3(decoder);
  m_DecodedFrame = av_frame_alloc();
  m_NormalizedFrame = av_frame_alloc();
  if (m_DecoderContext == nullptr || m_DecodedFrame == nullptr ||
      m_NormalizedFrame == nullptr) {
    Cleanup();
    return false;
  }

  // FFmpeg 9.0.2 libopusdec applies its six-channel Vorbis permutation even
  // to mapping family 255. Compensate the host mapping in OpusHead so decoded
  // AVFrame planes retain the channel order negotiated by Moonlight.
  const int extradataSize = m_InputChannels == 2 ? 19 : 21 + m_InputChannels;
  m_DecoderContext->extradata = static_cast<uint8_t*>(
    av_mallocz(static_cast<size_t>(extradataSize) + AV_INPUT_BUFFER_PADDING_SIZE));
  if (m_DecoderContext->extradata == nullptr) {
    Cleanup();
    return false;
  }
  m_DecoderContext->extradata_size = extradataSize;
  uint8_t* head = m_DecoderContext->extradata;
  std::memcpy(head, "OpusHead", 8);
  head[8] = 1;
  head[9] = static_cast<uint8_t>(m_InputChannels);
  head[10] = static_cast<uint8_t>(preSkipSamples & 0xff);
  head[11] = static_cast<uint8_t>((preSkipSamples >> 8) & 0xff);
  head[12] = 0x80; // 48000 Hz, little-endian input sample rate.
  head[13] = 0xBB;
  head[14] = 0;
  head[15] = 0;
  head[16] = 0; // Output gain.
  head[17] = 0;
  head[18] = m_InputChannels == 2 ? 0 : 255;
  if (m_InputChannels > 2) {
    uint8_t compensatedMapping[8] = {};
    head[19] = static_cast<uint8_t>(opusConfig->streams);
    head[20] = static_cast<uint8_t>(opusConfig->coupledStreams);
    if (!MoonlightCompensateFfmpegOpusMapping(
          opusConfig->mapping, compensatedMapping, m_InputChannels,
          opusConfig->streams + opusConfig->coupledStreams)) {
      Cleanup();
      return false;
    }
    for (int i = 0; i < m_InputChannels; ++i) {
      head[21 + i] = compensatedMapping[i];
    }
  }

  m_DecoderContext->thread_count = 1;
  m_DecoderContext->sample_rate = 48000;
  if (avcodec_open2(m_DecoderContext, decoder, nullptr) < 0) {
    Cleanup();
    return false;
  }

  if (m_InputChannelLayout != m_ChannelLayout) {
    AVChannelLayout outputLayout = {};
    AVChannelLayout inputLayout = {};
    int layoutResult = av_channel_layout_from_mask(&outputLayout, m_ChannelLayout);
    if (layoutResult >= 0) {
      layoutResult = av_channel_layout_from_mask(&inputLayout, m_InputChannelLayout);
    }
    if (layoutResult >= 0) {
      layoutResult = swr_alloc_set_opts2(
        &m_Resampler,
        &outputLayout, AV_SAMPLE_FMT_FLTP, 48000,
        &inputLayout, AV_SAMPLE_FMT_FLTP, 48000,
        0, nullptr);
    }
    av_channel_layout_uninit(&outputLayout);
    av_channel_layout_uninit(&inputLayout);
    if (layoutResult < 0 || m_Resampler == nullptr || swr_init(m_Resampler) < 0) {
      Cleanup();
      return false;
    }
  }

  m_EncoderContext = avcodec_alloc_context3(encoder);
  m_EncodeFrame = av_frame_alloc();
  m_ResampledFrame = m_Resampler != nullptr ? av_frame_alloc() : nullptr;
  m_EncodedPacket = av_packet_alloc();
  if (m_EncoderContext == nullptr || m_EncodeFrame == nullptr ||
      (m_Resampler != nullptr && m_ResampledFrame == nullptr) ||
      m_EncodedPacket == nullptr) {
    Cleanup();
    return false;
  }

  m_EncoderContext->sample_fmt = AV_SAMPLE_FMT_FLTP;
  m_EncoderContext->sample_rate = 48000;
  if (av_channel_layout_from_mask(&m_EncoderContext->ch_layout, m_ChannelLayout) < 0) {
    Cleanup();
    return false;
  }
  m_EncoderContext->time_base = AVRational{1, 48000};
  // Use 384 kbps for both AC-3 and E-AC-3, regardless of whether the output
  // is stereo or 5.1. E-AC-3 retains the encoder-selected frame duration.
  m_EncoderContext->bit_rate = 384000;
  m_EncoderContext->thread_count = 1;
  if (avcodec_open2(m_EncoderContext, encoder, nullptr) < 0 ||
      m_EncoderContext->frame_size <= 0) {
    Cleanup();
    return false;
  }

  // Keep enough capacity for the residual encoder frame, one maximum
  // Opus packet and the original-channel staging window. The audio path
  // must not resize this FIFO while receiving packets.
  const int64_t fifoCapacity64 = outputChannels > 2
    ? std::max<int64_t>(
        static_cast<int64_t>(m_EncoderContext->frame_size) * 2,
        static_cast<int64_t>(m_EncoderContext->frame_size - 1) + 6336 + 5760)
    : static_cast<int64_t>(m_EncoderContext->frame_size) * 2;
  if (fifoCapacity64 <= 0 || fifoCapacity64 > std::numeric_limits<int>::max()) {
    Cleanup();
    return false;
  }
  m_AudioFifo = av_audio_fifo_alloc(
    m_EncoderContext->sample_fmt, outputChannels, static_cast<int>(fifoCapacity64));
  if (m_AudioFifo == nullptr) {
    Cleanup();
    return false;
  }

  EmssAudioStagingState& staging = GetAudioStaging(this);
  if (outputChannels > 2) {
    staging.bypassFrame = av_frame_alloc();
    if (staging.bypassFrame == nullptr) {
      Cleanup();
      return false;
    }
    staging.bypassFrame->format = AV_SAMPLE_FMT_FLTP;
    staging.bypassFrame->sample_rate = 48000;
    staging.bypassFrame->nb_samples = 6336;
    if (av_channel_layout_from_mask(&staging.bypassFrame->ch_layout, m_ChannelLayout) < 0 ||
        av_frame_get_buffer(staging.bypassFrame, 0) < 0 || !EnsureMatrixFrame()) {
      Cleanup();
      return false;
    }
  }

  m_NextEncoderPts = 0;
  surround_matrix_init(&m_MatrixState, 48000);
  m_MatrixResetRequested.store(false, std::memory_order_relaxed);
  return true;
}

bool OpusDolbyTranscoder::EnsureInputFormatConverter(const AVFrame* input) {
  if (input == nullptr || input->format < 0 ||
      av_get_bytes_per_sample(static_cast<AVSampleFormat>(input->format)) <= 0 ||
      input->sample_rate != 48000) {
    return false;
  }
  if (input->format == AV_SAMPLE_FMT_FLTP) {
    m_InputSampleFormat = input->format;
    return true;
  }
  if (m_FormatConverter != nullptr && m_InputSampleFormat == input->format) {
    return true;
  }

  swr_free(&m_FormatConverter);
  AVChannelLayout inputLayout = {};
  AVChannelLayout outputLayout = {};
  int result = av_channel_layout_from_mask(&inputLayout, m_InputChannelLayout);
  if (result >= 0) result = av_channel_layout_from_mask(&outputLayout, m_InputChannelLayout);
  if (result >= 0) {
    result = swr_alloc_set_opts2(&m_FormatConverter,
      &outputLayout, AV_SAMPLE_FMT_FLTP, 48000,
      &inputLayout, static_cast<AVSampleFormat>(input->format), 48000, 0, nullptr);
  }
  av_channel_layout_uninit(&inputLayout);
  av_channel_layout_uninit(&outputLayout);
  if (result < 0 || m_FormatConverter == nullptr || swr_init(m_FormatConverter) < 0) {
    swr_free(&m_FormatConverter);
    return false;
  }
  m_InputSampleFormat = input->format;
  return true;
}

bool OpusDolbyTranscoder::EnsureMatrixFrame() {
  if (m_MatrixFrame != nullptr) return true;
  if (m_Channels != 6 && m_Channels != 8) return false;

  m_MatrixFrame = av_frame_alloc();
  if (m_MatrixFrame == nullptr) return false;
  m_MatrixFrame->format = AV_SAMPLE_FMT_FLTP;
  m_MatrixFrame->sample_rate = 48000;
  m_MatrixFrame->nb_samples = 8192;
  if (av_channel_layout_from_mask(&m_MatrixFrame->ch_layout, m_ChannelLayout) < 0 ||
      av_frame_get_buffer(m_MatrixFrame, 0) < 0) {
    av_frame_free(&m_MatrixFrame);
    return false;
  }
  return true;
}

bool OpusDolbyTranscoder::Transcode(
  const uint8_t* data,
  int size,
  std::vector<std::vector<uint8_t>>& encodedPackets,
  uint32_t skipSamples,
  uint32_t discardPaddingSamples
) {
  encodedPackets.clear();
  if (m_DecoderContext == nullptr || m_EncoderContext == nullptr ||
      m_DecodedFrame == nullptr || m_NormalizedFrame == nullptr ||
      m_AudioFifo == nullptr || data == nullptr || size <= 0) return false;

  EmssAudioStagingState* stagingState = FindAudioStaging(this);
  if (stagingState == nullptr) return false;
  EmssAudioStagingState& staging = *stagingState;
  AVPacket* inputPacket = av_packet_alloc();
  if (inputPacket == nullptr || av_new_packet(inputPacket, size) < 0) {
    av_packet_free(&inputPacket);
    return false;
  }
  std::memcpy(inputPacket->data, data, static_cast<size_t>(size));
  if (skipSamples != 0 || discardPaddingSamples != 0) {
    uint8_t* trim = av_packet_new_side_data(inputPacket, AV_PKT_DATA_SKIP_SAMPLES, 10);
    if (trim == nullptr) {
      av_packet_free(&inputPacket);
      return false;
    }
    for (int i = 0; i < 4; ++i) {
      trim[i] = static_cast<uint8_t>((skipSamples >> (i * 8)) & 0xff);
      trim[4 + i] = static_cast<uint8_t>((discardPaddingSamples >> (i * 8)) & 0xff);
    }
    trim[8] = 0;
    trim[9] = 0;
  }
  const int sendResult = avcodec_send_packet(m_DecoderContext, inputPacket);
  av_packet_free(&inputPacket);
  if (sendResult < 0) return false;

  bool upmixRequested = m_UpmixEnabled.load(std::memory_order_acquire) &&
    m_Channels > 2 && m_MatrixFrame != nullptr && staging.bypassFrame != nullptr;

  // If the upmix filter is being disabled, flush its retained samples into
  // the processed staging frame before committing the original-channel tail.
  staging.upmixSamples = 0;
  if (!upmixRequested && staging.bypassSamples > 0) {
#if !MOONLIGHT_SURROUND_UPMIX_USE_MATRIX
    if (!m_UpmixFilter.Flush([&](AVFrame* upmixed, int validSamples) {
          if (validSamples < 0 || validSamples > 8192 - staging.upmixSamples) return false;
          for (int channel = 0; channel < m_Channels; ++channel) {
            std::memcpy(m_MatrixFrame->extended_data[channel] +
                static_cast<size_t>(staging.upmixSamples) * sizeof(float),
              upmixed->extended_data[channel],
              static_cast<size_t>(validSamples) * sizeof(float));
          }
          staging.upmixSamples += validSamples;
          return true;
        })) {
      m_UpmixFilter.Cleanup();
      staging.upmixSamples = 0;
    }
#endif
    if (staging.upmixSamples > 0) {
      const int written = WriteAudioFifoFrame(m_AudioFifo, m_MatrixFrame, staging.upmixSamples);
      const int consumed = std::min(written, staging.bypassSamples);
      if (consumed > 0) {
        const int remaining = staging.bypassSamples - consumed;
        for (int channel = 0; channel < m_Channels; ++channel) {
          float* plane = reinterpret_cast<float*>(staging.bypassFrame->extended_data[channel]);
          std::memmove(plane, plane + consumed, static_cast<size_t>(remaining) * sizeof(float));
        }
        staging.bypassSamples = remaining;
      }
    }
    while (staging.bypassSamples > 0) {
      const int written = WriteAudioFifoFrame(m_AudioFifo,
        staging.bypassFrame, staging.bypassSamples);
      if (written <= 0) return false;
      const int remaining = staging.bypassSamples - written;
      for (int channel = 0; channel < m_Channels; ++channel) {
        float* plane = reinterpret_cast<float*>(staging.bypassFrame->extended_data[channel]);
        std::memmove(plane, plane + written, static_cast<size_t>(remaining) * sizeof(float));
      }
      staging.bypassSamples = remaining;
    }
  }

  // A shadow converter preserves the original-channel stream without advancing
  // the normal bypass converter while an upmix transaction is in progress.
  if (upmixRequested && !staging.shadowPrepared) {
    bool shadowReady = true;
    if (m_Resampler != nullptr) {
      shadowReady = swr_get_delay(m_Resampler, 48000) == 0;
      AVChannelLayout inputLayout = {};
      AVChannelLayout outputLayout = {};
      int result = shadowReady
        ? av_channel_layout_from_mask(&inputLayout, m_InputChannelLayout) : -1;
      if (result >= 0) result = av_channel_layout_from_mask(&outputLayout, m_ChannelLayout);
      if (result >= 0) {
        result = swr_alloc_set_opts2(&staging.bypassResampler,
          &outputLayout, AV_SAMPLE_FMT_FLTP, 48000,
          &inputLayout, AV_SAMPLE_FMT_FLTP, 48000, 0, nullptr);
      }
      av_channel_layout_uninit(&inputLayout);
      av_channel_layout_uninit(&outputLayout);
      if (result < 0 || staging.bypassResampler == nullptr ||
          swr_init(staging.bypassResampler) < 0) shadowReady = false;
    }
    if (shadowReady) staging.shadowPrepared = true;
    else {
      swr_free(&staging.bypassResampler);
      staging.shadowPrepared = false;
      while (staging.bypassSamples > 0) {
        const int written = WriteAudioFifoFrame(
          m_AudioFifo, staging.bypassFrame, staging.bypassSamples);
        if (written <= 0) return false;
        const int remaining = staging.bypassSamples - written;
        for (int channel = 0; channel < m_Channels; ++channel) {
          float* plane = reinterpret_cast<float*>(staging.bypassFrame->extended_data[channel]);
          std::memmove(plane, plane + written, static_cast<size_t>(remaining) * sizeof(float));
        }
        staging.bypassSamples = remaining;
      }
      upmixRequested = false;
      m_UpmixEnabled.store(false, std::memory_order_release);
      m_UpmixFilter.Cleanup();
    }
  }

  auto commitBypassStaging = [&]() -> bool {
    while (staging.bypassSamples > 0) {
      const int written = WriteAudioFifoFrame(
        m_AudioFifo, staging.bypassFrame, staging.bypassSamples);
      if (written <= 0) return false;
      const int remaining = staging.bypassSamples - written;
      for (int channel = 0; channel < m_Channels; ++channel) {
        float* plane = reinterpret_cast<float*>(staging.bypassFrame->extended_data[channel]);
        std::memmove(plane, plane + written, static_cast<size_t>(remaining) * sizeof(float));
      }
      staging.bypassSamples = remaining;
    }
    return true;
  };

  auto appendBypassToStaging = [&](const AVFrame* frame) -> bool {
    const int capacity = staging.bypassResampler != nullptr
      ? swr_get_out_samples(staging.bypassResampler, frame->nb_samples)
      : frame->nb_samples;
    if (capacity <= 0 || staging.bypassSamples < 0 ||
        staging.bypassSamples > 6336 || capacity > 6336 - staging.bypassSamples)
      return false;
    if (staging.bypassResampler != nullptr) {
      uint8_t* output[8] = {};
      for (int channel = 0; channel < m_Channels; ++channel) {
        output[channel] = reinterpret_cast<uint8_t*>(
          staging.bypassFrame->extended_data[channel] +
          static_cast<size_t>(staging.bypassSamples) * sizeof(float));
      }
      const int converted = swr_convert(staging.bypassResampler, output, capacity,
        const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
      if (converted <= 0 || converted > capacity) return false;
      staging.bypassSamples += converted;
    } else {
      for (int channel = 0; channel < m_Channels; ++channel) {
        std::memcpy(staging.bypassFrame->extended_data[channel] +
            static_cast<size_t>(staging.bypassSamples) * sizeof(float),
          frame->extended_data[channel],
          static_cast<size_t>(frame->nb_samples) * sizeof(float));
      }
      staging.bypassSamples += frame->nb_samples;
    }
    return true;
  };

  auto writeBypassDirect = [&](AVFrame* frame) -> bool {
    SwrContext* activeResampler = staging.shadowPrepared
      ? staging.bypassResampler : m_Resampler;
    if (activeResampler == nullptr)
      return WriteUpmixFifoFrame(m_AudioFifo, frame, frame->nb_samples);
    if (m_ResampledFrame == nullptr) return false;
    const int maximumSamples = swr_get_out_samples(activeResampler, frame->nb_samples);
    if (maximumSamples <= 0) return false;
    av_frame_unref(m_ResampledFrame);
    m_ResampledFrame->format = AV_SAMPLE_FMT_FLTP;
    m_ResampledFrame->sample_rate = 48000;
    m_ResampledFrame->nb_samples = maximumSamples;
    if (av_channel_layout_from_mask(&m_ResampledFrame->ch_layout, m_ChannelLayout) < 0 ||
        av_frame_get_buffer(m_ResampledFrame, 0) < 0) return false;
    const int converted = swr_convert(activeResampler, m_ResampledFrame->extended_data,
      maximumSamples, const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
    if (converted <= 0) {
      av_frame_unref(m_ResampledFrame);
      return false;
    }
    m_ResampledFrame->nb_samples = converted;
    const bool written = WriteUpmixFifoFrame(m_AudioFifo, m_ResampledFrame, converted);
    av_frame_unref(m_ResampledFrame);
    return written;
  };

  bool upmixFailed = false;
  while (true) {
    const int receiveResult = avcodec_receive_frame(m_DecoderContext, m_DecodedFrame);
    if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF) break;
    if (receiveResult < 0 ||
        av_get_bytes_per_sample(static_cast<AVSampleFormat>(m_DecodedFrame->format)) <= 0 ||
        m_DecodedFrame->ch_layout.nb_channels != m_InputChannels ||
        m_DecodedFrame->sample_rate != 48000 || m_DecodedFrame->nb_samples <= 0) {
      av_frame_unref(m_DecodedFrame);
      av_frame_unref(m_NormalizedFrame);
      return false;
    }

    av_channel_layout_uninit(&m_DecodedFrame->ch_layout);
    if (av_channel_layout_from_mask(&m_DecodedFrame->ch_layout, m_InputChannelLayout) < 0) {
      av_frame_unref(m_DecodedFrame);
      return false;
    }

    av_frame_unref(m_NormalizedFrame);
    AVFrame* decodedAudioFrame = m_DecodedFrame;
    if (m_DecodedFrame->format != AV_SAMPLE_FMT_FLTP) {
      if (!EnsureInputFormatConverter(m_DecodedFrame)) {
        av_frame_unref(m_DecodedFrame);
        return false;
      }
      m_NormalizedFrame->format = AV_SAMPLE_FMT_FLTP;
      m_NormalizedFrame->sample_rate = 48000;
      m_NormalizedFrame->nb_samples = swr_get_out_samples(
        m_FormatConverter, m_DecodedFrame->nb_samples);
      if (m_NormalizedFrame->nb_samples <= 0 ||
          av_channel_layout_from_mask(&m_NormalizedFrame->ch_layout, m_InputChannelLayout) < 0 ||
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
      decodedAudioFrame = m_NormalizedFrame;
    }

    if (upmixRequested && !upmixFailed) {
      if (!appendBypassToStaging(decodedAudioFrame)) {
        upmixFailed = true;
        if (!commitBypassStaging() || !writeBypassDirect(decodedAudioFrame)) {
          av_frame_unref(m_DecodedFrame);
          av_frame_unref(m_NormalizedFrame);
          return false;
        }
      } else {
#if MOONLIGHT_SURROUND_UPMIX_USE_MATRIX
        if (m_MatrixResetRequested.exchange(false, std::memory_order_acq_rel))
          surround_matrix_init(&m_MatrixState, 48000);
        if (!EnsureMatrixFrame() ||
            !ApplySurroundUpmixMatrix(&m_MatrixState, decodedAudioFrame,
              m_MatrixFrame, m_ChannelLayout, staging.upmixSamples)) {
          upmixFailed = true;
        } else {
          staging.upmixSamples += decodedAudioFrame->nb_samples;
        }
#else
        m_UpmixFilter.SetOutputLayout(m_ChannelLayout);
        if (!m_UpmixFilter.Process(decodedAudioFrame,
              [&](AVFrame* upmixed, int validSamples) {
                if (validSamples < 0 || validSamples > 8192 - staging.upmixSamples)
                  return false;
                for (int channel = 0; channel < m_Channels; ++channel) {
                  std::memcpy(m_MatrixFrame->extended_data[channel] +
                      static_cast<size_t>(staging.upmixSamples) * sizeof(float),
                    upmixed->extended_data[channel],
                    static_cast<size_t>(validSamples) * sizeof(float));
                }
                staging.upmixSamples += validSamples;
                return true;
              })) upmixFailed = true;
#endif
      }
      if (upmixFailed) {
        m_UpmixEnabled.store(false, std::memory_order_release);
        m_UpmixFilter.Cleanup();
      }
    } else if (upmixFailed) {
      // The filter transaction failed. Retain the remaining original samples;
      // if the fixed staging window is full, commit its prefix and bypass this
      // frame directly through the same shadow converter.
      if (!appendBypassToStaging(decodedAudioFrame)) {
        if (!commitBypassStaging() || !writeBypassDirect(decodedAudioFrame)) {
          av_frame_unref(m_DecodedFrame);
          av_frame_unref(m_NormalizedFrame);
          return false;
        }
      }
    } else if (!writeBypassDirect(decodedAudioFrame)) {
      av_frame_unref(m_DecodedFrame);
      av_frame_unref(m_NormalizedFrame);
      return false;
    }

    av_frame_unref(m_DecodedFrame);
    av_frame_unref(m_NormalizedFrame);
  }

  if (upmixRequested && !upmixFailed) {
    const int written = WriteAudioFifoFrame(m_AudioFifo, m_MatrixFrame, staging.upmixSamples);
    const int consumed = std::min(written, staging.bypassSamples);
    if (consumed > 0) {
      const int remaining = staging.bypassSamples - consumed;
      for (int channel = 0; channel < m_Channels; ++channel) {
        float* plane = reinterpret_cast<float*>(staging.bypassFrame->extended_data[channel]);
        std::memmove(plane, plane + consumed, static_cast<size_t>(remaining) * sizeof(float));
      }
      staging.bypassSamples = remaining;
    }
    if (written != staging.upmixSamples) upmixFailed = true;
  }

  if (upmixFailed) {
    m_UpmixEnabled.store(false, std::memory_order_release);
    m_UpmixFilter.Cleanup();
    if (!commitBypassStaging()) return false;
  }

  while (av_audio_fifo_size(m_AudioFifo) >= m_EncoderContext->frame_size) {
    av_frame_unref(m_EncodeFrame);
    m_EncodeFrame->format = m_EncoderContext->sample_fmt;
    m_EncodeFrame->sample_rate = m_EncoderContext->sample_rate;
    if (av_channel_layout_from_mask(&m_EncodeFrame->ch_layout, m_ChannelLayout) < 0)
      return false;
    m_EncodeFrame->nb_samples = m_EncoderContext->frame_size;
    m_EncodeFrame->pts = m_NextEncoderPts;
    if (av_frame_get_buffer(m_EncodeFrame, 0) < 0 ||
        av_audio_fifo_read(m_AudioFifo,
          reinterpret_cast<void**>(m_EncodeFrame->extended_data),
          m_EncodeFrame->nb_samples) != m_EncodeFrame->nb_samples) return false;
    const int encodeResult = avcodec_send_frame(m_EncoderContext, m_EncodeFrame);
    if (encodeResult < 0) return false;
    m_NextEncoderPts += m_EncodeFrame->nb_samples;
    if (!DrainEncoder(encodedPackets)) return false;
  }
  return true;
}
int OpusDolbyTranscoder::GetOutputFrameSamples() const {
  return m_EncoderContext != nullptr ? m_EncoderContext->frame_size : 0;
}

bool OpusDolbyTranscoder::DrainEncoder(
  std::vector<std::vector<uint8_t>>& encodedPackets
) {
  while (true) {
    const int result = avcodec_receive_packet(m_EncoderContext, m_EncodedPacket);
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
      return true;
    }
    if (result < 0 || m_EncodedPacket->size <= 0) {
      av_packet_unref(m_EncodedPacket);
      return false;
    }

    encodedPackets.emplace_back(
      m_EncodedPacket->data,
      m_EncodedPacket->data + m_EncodedPacket->size);
    av_packet_unref(m_EncodedPacket);
  }
}

void OpusDolbyTranscoder::Cleanup() {
  m_UpmixEnabled.store(false, std::memory_order_release);
  m_UpmixFilter.Cleanup();
  av_frame_free(&m_MatrixFrame);
  ReleaseAudioStaging(this);
  av_audio_fifo_free(m_AudioFifo);
  m_AudioFifo = nullptr;
  swr_free(&m_Resampler);
  swr_free(&m_FormatConverter);
  av_packet_free(&m_EncodedPacket);
  av_frame_free(&m_EncodeFrame);
  av_frame_free(&m_ResampledFrame);
  av_frame_free(&m_DecodedFrame);
  av_frame_free(&m_NormalizedFrame);
  avcodec_free_context(&m_EncoderContext);
  avcodec_free_context(&m_DecoderContext);
  m_InputChannelLayout = 0;
  m_ChannelLayout = 0;
  m_InputChannels = 0;
  m_InputSampleFormat = -1;
  m_Channels = 0;
  m_NextEncoderPts = 0;
}
