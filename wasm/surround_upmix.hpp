#pragma once

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <functional>

class SurroundUpmixFilter {
public:
  using OutputCallback = std::function<bool(AVFrame*, int)>;

  SurroundUpmixFilter() = default;
  ~SurroundUpmixFilter() { Cleanup(); }
  SurroundUpmixFilter(const SurroundUpmixFilter&) = delete;
  SurroundUpmixFilter& operator=(const SurroundUpmixFilter&) = delete;

  void SetOutputLayout(uint64_t layout) { m_OutputLayout = layout; }

  bool Process(AVFrame* input, const OutputCallback& output) {
    if (input == nullptr || input->nb_samples <= 0 || !output) {
      av_log(nullptr, AV_LOG_ERROR, "[SurroundUpmix] invalid Process arguments: frame=%p samples=%d callback=%d\n",
        static_cast<void*>(input), input != nullptr ? input->nb_samples : 0, output ? 1 : 0);
      return false;
    }
    if (m_Graph == nullptr && !Initialize(input)) return false;
    if (!Matches(input)) {
      char actualLayout[128] = "unknown";
      av_channel_layout_describe(&input->ch_layout, actualLayout, sizeof(actualLayout));
      av_log(nullptr, AV_LOG_ERROR, "[SurroundUpmix] input frame changed unexpectedly: format=%s rate=%d layout=%s; expected format=%s rate=%d\n",
        av_get_sample_fmt_name(static_cast<AVSampleFormat>(input->format)), input->sample_rate,
        actualLayout, av_get_sample_fmt_name(static_cast<AVSampleFormat>(m_InputFormat)), m_InputRate);
      return false;
    }

    m_PendingSamples += input->nb_samples;
    if (!m_SourceFirstFrameLogged) {
      av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] submitting first decoded frame to abuffer: samples=%d\n", input->nb_samples);
      m_SourceFirstFrameLogged = true;
    }
    const int result = av_buffersrc_add_frame_flags(
      m_Source, input, AV_BUFFERSRC_FLAG_KEEP_REF);
    if (result < 0) {
      LogError("av_buffersrc_add_frame_flags", result);
      return false;
    }
    return Drain(output, 0);
  }

  // The filter consumes complete 512-sample hops. Pad its final partial hop
  // with silence, but expose only the real samples to the caller.
  bool Flush(const OutputCallback& output) {
    if (m_Graph == nullptr) return true;
    const int realSamples = m_PendingSamples;
    if (realSamples > 0) {
      const int padding = (512 - (realSamples % 512)) % 512;
      if (padding > 0) {
        AVFrame* silence = av_frame_alloc();
        if (silence == nullptr) { LogError("allocate flush silence frame", AVERROR(ENOMEM)); return false; }
        silence->format = m_InputFormat;
        silence->sample_rate = m_InputRate;
        silence->nb_samples = padding;
        int flushResult = av_channel_layout_copy(&silence->ch_layout, &m_InputLayout);
        if (flushResult < 0) LogError("copy flush channel layout", flushResult);
        if (flushResult >= 0) { flushResult = av_frame_get_buffer(silence, 0); if (flushResult < 0) LogError("allocate flush frame buffer", flushResult); }
        if (flushResult >= 0) {
          flushResult = av_samples_set_silence(silence->extended_data, 0, padding,
            m_InputLayout.nb_channels, static_cast<AVSampleFormat>(m_InputFormat));
          if (flushResult < 0) LogError("fill flush frame with silence", flushResult);
        }
        if (flushResult < 0) { av_frame_free(&silence); return false; }
        m_PendingSamples += padding;
        const int result = av_buffersrc_add_frame_flags(m_Source, silence, 0);
        av_frame_free(&silence);
        if (result < 0) { LogError("append flush silence to filter", result); return false; }
      }
      if (!Drain(output, realSamples)) return false;
    }
    Cleanup();
    return true;
  }

  void Cleanup() {
    avfilter_graph_free(&m_Graph);
    m_Source = nullptr;
    m_Sink = nullptr;
    av_channel_layout_uninit(&m_InputLayout);
    m_InputFormat = AV_SAMPLE_FMT_NONE;
    m_InputRate = 0;
    m_PendingSamples = 0;
    m_SourceFirstFrameLogged = false;
    m_SinkFirstFrameLogged = false;
  }

private:
  static void LogError(const char* operation, int error) {
    char errorText[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(error, errorText, sizeof(errorText));
    av_log(nullptr, AV_LOG_ERROR, "[SurroundUpmix] %s failed: %d (%s)\n", operation, error, errorText);
  }

  bool Matches(const AVFrame* frame) const {
    return frame->format == m_InputFormat &&
      frame->sample_rate == m_InputRate &&
      av_channel_layout_compare(&frame->ch_layout, &m_InputLayout) == 0;
  }

  bool Initialize(const AVFrame* input) {
    char inputLayoutDescription[128] = "unknown";
    av_channel_layout_describe(&input->ch_layout, inputLayoutDescription, sizeof(inputLayoutDescription));
    av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] initializing: format=%s(%d) rate=%d channels=%d layout=%s samples=%d target_mask=0x%llx\n",
      av_get_sample_fmt_name(static_cast<AVSampleFormat>(input->format)), input->format,
      input->sample_rate, input->ch_layout.nb_channels, inputLayoutDescription,
      input->nb_samples, static_cast<unsigned long long>(m_OutputLayout));
    if (input->ch_layout.nb_channels <= 2 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_LEFT) < 0 ||
        av_channel_layout_index_from_channel(&input->ch_layout, AV_CHAN_FRONT_RIGHT) < 0 ||
        input->sample_rate <= 0 || av_get_sample_fmt_name(
          static_cast<AVSampleFormat>(input->format)) == nullptr) {
      av_log(nullptr, AV_LOG_ERROR, "[SurroundUpmix] unsupported input frame (stereo-or-less, missing FL/FR, invalid rate or format)\n");
      return false;
    }

    char layout[128];
    char outputLayout[128];
    int result = av_channel_layout_describe(&input->ch_layout, layout, sizeof(layout));
    if (result < 0) { LogError("describe input channel layout", result); return false; }
    AVChannelLayout target = {};
    if (m_OutputLayout != 0) {
      result = av_channel_layout_from_mask(&target, m_OutputLayout);
    } else if (input->ch_layout.nb_channels == 8) {
      result = av_channel_layout_from_mask(&target, AV_CH_LAYOUT_7POINT1);
    } else {
      result = av_channel_layout_from_mask(&target, AV_CH_LAYOUT_5POINT1);
    }
    if (result < 0) { LogError("create output channel layout", result); return false; }
    result = av_channel_layout_describe(&target, outputLayout, sizeof(outputLayout));
    if (result < 0) {
      LogError("describe output channel layout", result);
      av_channel_layout_uninit(&target);
      return false;
    }

    char sourceArgs[512];
    std::snprintf(sourceArgs, sizeof(sourceArgs),
      "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
      input->sample_rate, input->sample_rate,
      av_get_sample_fmt_name(static_cast<AVSampleFormat>(input->format)), layout);

    char surroundArgs[256];
    std::snprintf(surroundArgs, sizeof(surroundArgs),
      "chl_in=stereo:chl_out=%s:lfe=1:win_size=1024:overlap=0.5", outputLayout);

    AVFilterGraph* graph = avfilter_graph_alloc();
    AVFilterContext *source = nullptr, *pan = nullptr, *surround = nullptr, *sink = nullptr;
    const char* failedStage = "avfilter_graph_alloc";
    result = graph == nullptr ? AVERROR(ENOMEM) : 0;
    if (result >= 0) {
      failedStage = "create abuffer";
      av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage);
      result = avfilter_graph_create_filter(&source, avfilter_get_by_name("abuffer"),
        "upmix_input", sourceArgs, nullptr, graph);
    }
    if (result >= 0) {
      failedStage = "create pan";
      av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage);
      result = avfilter_graph_create_filter(&pan, avfilter_get_by_name("pan"),
        "upmix_extract_lr", "stereo|c0=FL|c1=FR", nullptr, graph);
    }
    if (result >= 0) {
      failedStage = "create surround";
      av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage);
      result = avfilter_graph_create_filter(&surround, avfilter_get_by_name("surround"),
        "upmix_surround", surroundArgs, nullptr, graph);
    }
    if (result >= 0) {
      failedStage = "create abuffersink";
      av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage);
      result = avfilter_graph_create_filter(&sink, avfilter_get_by_name("abuffersink"),
        "upmix_output", nullptr, nullptr, graph);
    }
    if (result >= 0) { failedStage = "link abuffer -> pan"; av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage); result = avfilter_link(source, 0, pan, 0); }
    if (result >= 0) { failedStage = "link pan -> surround"; av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage); result = avfilter_link(pan, 0, surround, 0); }
    if (result >= 0) { failedStage = "link surround -> abuffersink"; av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph stage: %s\n", failedStage); result = avfilter_link(surround, 0, sink, 0); }
    if (result >= 0) {
      const enum AVSampleFormat format = AV_SAMPLE_FMT_FLTP;
      failedStage = "set abuffersink sample_formats";
      result = av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN,
        0, 1, AV_OPT_TYPE_SAMPLE_FMT, &format);
    }
    if (result >= 0) {
      failedStage = "avfilter_graph_config";
      av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] entering graph configuration\n");
      result = avfilter_graph_config(graph, nullptr);
    }

    av_channel_layout_uninit(&target);
    if (result < 0) {
      LogError(failedStage, result);
      avfilter_graph_free(&graph);
      return false;
    }
    av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] graph configured successfully: input=%s output=%s\n", layout, outputLayout);

    m_Graph = graph;
    m_Source = source;
    m_Sink = sink;
    m_InputFormat = input->format;
    m_InputRate = input->sample_rate;
    result = av_channel_layout_copy(&m_InputLayout, &input->ch_layout);
    if (result < 0) {
      LogError("copy input channel layout", result);
      Cleanup();
      return false;
    }
    return true;
  }

  bool Drain(const OutputCallback& output, int maximumRealSamples) {
    int realRemaining = maximumRealSamples;
    while (true) {
      AVFrame* frame = av_frame_alloc();
      if (frame == nullptr) return false;
      if (!m_SinkFirstFrameLogged) {
        av_log(nullptr, AV_LOG_WARNING, "[SurroundUpmix] requesting first frame from abuffersink\n");
        m_SinkFirstFrameLogged = true;
      }
      const int result = av_buffersink_get_frame(m_Sink, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        av_frame_free(&frame);
        break;
      }
      if (result < 0) {
        LogError("av_buffersink_get_frame", result);
        av_frame_free(&frame);
        return false;
      }
      const int validSamples = maximumRealSamples > 0
        ? std::min(frame->nb_samples, realRemaining)
        : frame->nb_samples;
      if (validSamples > 0 && !output(frame, validSamples)) {
        av_log(nullptr, AV_LOG_ERROR, "[SurroundUpmix] output callback rejected frame: samples=%d valid=%d format=%s channels=%d rate=%d\n",
          frame->nb_samples, validSamples, av_get_sample_fmt_name(static_cast<AVSampleFormat>(frame->format)),
          frame->ch_layout.nb_channels, frame->sample_rate);
        av_frame_free(&frame);
        return false;
      }
      m_PendingSamples -= frame->nb_samples;
      if (maximumRealSamples > 0) realRemaining -= validSamples;
      av_frame_free(&frame);
    }
    return true;
  }

  AVFilterGraph* m_Graph = nullptr;
  AVFilterContext* m_Source = nullptr;
  AVFilterContext* m_Sink = nullptr;
  AVChannelLayout m_InputLayout = {};
  int m_InputFormat = AV_SAMPLE_FMT_NONE;
  int m_InputRate = 0;
  int m_PendingSamples = 0;
  uint64_t m_OutputLayout = 0;
  bool m_SourceFirstFrameLogged = false;
  bool m_SinkFirstFrameLogged = false;
};
