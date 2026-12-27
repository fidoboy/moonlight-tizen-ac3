#include "Limelight.h"
#include "opus_dolby_transcoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
#include <opus_multistream.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr int kRate = 48000;
constexpr int kChannels = 6;
constexpr int kPacketSamples = 960;
constexpr int64_t kPacketPeriodUs = 20000;
constexpr size_t kQueueLimit = 5; // 100 ms at 20 ms per input packet.
constexpr double kSilenceRms = 0.00005;

using Clock = std::chrono::steady_clock;

void Check(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct Fixture {
  OPUS_MULTISTREAM_CONFIGURATION config{};
  std::vector<std::vector<uint8_t>> packets;
};

Fixture MakeFixture(int count) {
  Fixture fixture;
  fixture.config.sampleRate = kRate;
  fixture.config.channelCount = kChannels;
  fixture.config.streams = 4;
  fixture.config.coupledStreams = 2;
  fixture.config.samplesPerFrame = kPacketSamples;
  for (int i = 0; i < kChannels; ++i)
    fixture.config.mapping[i] = static_cast<unsigned char>(i);

  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    kRate, kChannels, fixture.config.streams, fixture.config.coupledStreams,
    fixture.config.mapping, OPUS_APPLICATION_AUDIO, &error);
  Check(encoder != nullptr && error == OPUS_OK, "create Opus multistream encoder");

  std::vector<float> pcm(static_cast<size_t>(kPacketSamples) * kChannels);
  std::vector<unsigned char> encoded(8192);
  fixture.packets.reserve(static_cast<size_t>(count));
  constexpr double pi = 3.14159265358979323846;
  for (int packet = 0; packet < count; ++packet) {
    for (int sample = 0; sample < kPacketSamples; ++sample) {
      const int64_t position = static_cast<int64_t>(packet) * kPacketSamples + sample;
      for (int channel = 0; channel < kChannels; ++channel) {
        const double frequency = 190.0 + channel * 67.0;
        const double phase = 2.0 * pi * frequency * position / kRate;
        pcm[static_cast<size_t>(sample) * kChannels + channel] =
          static_cast<float>(0.16 * std::sin(phase));
      }
    }
    const int bytes = opus_multistream_encode_float(
      encoder, pcm.data(), kPacketSamples, encoded.data(),
      static_cast<opus_int32>(encoded.size()));
    Check(bytes > 0, "encode Opus stress fixture packet");
    fixture.packets.emplace_back(encoded.begin(), encoded.begin() + bytes);
  }
  opus_multistream_encoder_destroy(encoder);
  return fixture;
}

struct Timing {
  std::vector<int64_t> callsUs;
  int64_t totalUs = 0;
  int64_t maxUs = 0;
};

void RecordCall(Timing& timing, int64_t elapsedUs) {
  timing.callsUs.push_back(elapsedUs);
  timing.totalUs += elapsedUs;
  timing.maxUs = std::max(timing.maxUs, elapsedUs);
}

int64_t Percentile(std::vector<int64_t> values, double percentile) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  const size_t index = static_cast<size_t>(
    std::ceil(percentile * static_cast<double>(values.size()))) - 1;
  return values[std::min(index, values.size() - 1)];
}

struct DecodeSummary {
  int packets = 0;
  int frames = 0;
  int64_t samples = 0;
  int maxSilentFrameRun = 0;
  int currentSilentFrameRun = 0;
};

double FrameRms(const AVFrame* frame) {
  const auto format = static_cast<AVSampleFormat>(frame->format);
  const bool planar = av_sample_fmt_is_planar(format) != 0;
  const AVSampleFormat packed = av_get_packed_sample_fmt(format);
  const int bytes = av_get_bytes_per_sample(format);
  if (bytes <= 0 || frame->nb_samples <= 0 || frame->ch_layout.nb_channels <= 0)
    return 0.0;

  long double sum = 0.0;
  uint64_t count = 0;
  for (int channel = 0; channel < frame->ch_layout.nb_channels; ++channel) {
    const uint8_t* plane = frame->extended_data[planar ? channel : 0];
    for (int sample = 0; sample < frame->nb_samples; ++sample) {
      const int index = planar ? sample : sample * frame->ch_layout.nb_channels + channel;
      const uint8_t* value = plane + static_cast<size_t>(index) * bytes;
      double normalized = 0.0;
      if (packed == AV_SAMPLE_FMT_FLT) {
        float v = 0.0f;
        std::memcpy(&v, value, sizeof(v));
        normalized = v;
      } else if (packed == AV_SAMPLE_FMT_DBL) {
        double v = 0.0;
        std::memcpy(&v, value, sizeof(v));
        normalized = v;
      } else if (packed == AV_SAMPLE_FMT_S16) {
        int16_t v = 0;
        std::memcpy(&v, value, sizeof(v));
        normalized = static_cast<double>(v) / 32768.0;
      } else if (packed == AV_SAMPLE_FMT_S32) {
        int32_t v = 0;
        std::memcpy(&v, value, sizeof(v));
        normalized = static_cast<double>(v) / 2147483648.0;
      } else {
        return 0.0;
      }
      sum += normalized * normalized;
      ++count;
    }
  }
  return count == 0 ? 0.0 : std::sqrt(static_cast<double>(sum / count));
}

DecodeSummary VerifyEac3(const std::vector<std::vector<uint8_t>>& packets) {
  DecodeSummary summary;
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "find E-AC-3 verification decoder");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(decoder != nullptr && frame != nullptr, "allocate E-AC-3 verification decoder");
  Check(avcodec_open2(decoder, codec, nullptr) >= 0, "open E-AC-3 verification decoder");

  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr && av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate E-AC-3 verification packet");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sent = avcodec_send_packet(decoder, packet);
    av_packet_free(&packet);
    Check(sent >= 0, "submit E-AC-3 packet to verification decoder");
    ++summary.packets;

    while (true) {
      const int result = avcodec_receive_frame(decoder, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      Check(result >= 0, "decode E-AC-3 access unit");
      Check(frame->nb_samples > 0 && frame->ch_layout.nb_channels == kChannels,
        "E-AC-3 frame has expected 5.1 shape");
      ++summary.frames;
      summary.samples += frame->nb_samples;
      if (FrameRms(frame) <= kSilenceRms) {
        ++summary.currentSilentFrameRun;
        summary.maxSilentFrameRun = std::max(
          summary.maxSilentFrameRun, summary.currentSilentFrameRun);
      } else {
        summary.currentSilentFrameRun = 0;
      }
      av_frame_unref(frame);
    }
  }

  av_frame_free(&frame);
  avcodec_free_context(&decoder);
  return summary;
}

void PrintTiming(const std::string& name, const Timing& timing) {
  const double mean = timing.callsUs.empty() ? 0.0 :
    static_cast<double>(timing.totalUs) / timing.callsUs.size();
  std::printf(
    "transcode_timing,scenario=%s,calls=%zu,mean_us=%.1f,p95_us=%lld,p99_us=%lld,max_us=%lld\n",
    name.c_str(), timing.callsUs.size(), mean,
    static_cast<long long>(Percentile(timing.callsUs, 0.95)),
    static_cast<long long>(Percentile(timing.callsUs, 0.99)),
    static_cast<long long>(timing.maxUs));
}

void PrintDecode(const std::string& name, const DecodeSummary& decoded) {
  std::printf(
    "eac3_output,scenario=%s,packets=%d,frames=%d,samples=%lld,duration_ms=%.2f,max_silent_frames=%d\n",
    name.c_str(), decoded.packets, decoded.frames,
    static_cast<long long>(decoded.samples),
    1000.0 * static_cast<double>(decoded.samples) / kRate,
    decoded.maxSilentFrameRun);
  Check(decoded.frames > 0 && decoded.samples > 0,
    "scenario produced decodable E-AC-3 frames");
  Check(decoded.maxSilentFrameRun < 3,
    "E-AC-3 output contains no prolonged silent frame run");
}

struct RunOutput {
  Timing timing;
  std::vector<std::vector<uint8_t>> packets;
};

void TranscodeOne(
  OpusDolbyTranscoder& transcoder,
  const std::vector<uint8_t>& input,
  RunOutput& output
) {
  std::vector<std::vector<uint8_t>> produced;
  const auto start = Clock::now();
  const bool ok = transcoder.Transcode(
    input.data(), static_cast<int>(input.size()), produced);
  const auto end = Clock::now();
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
    end - start).count();
  RecordCall(output.timing, elapsed);
  Check(ok, "production OpusDolbyTranscoder::Transcode returned failure");
  output.packets.insert(output.packets.end(), produced.begin(), produced.end());
}

void RunPauseAndBurstTests(const Fixture& fixture) {
  const struct PauseCase { const char* name; int pauseAfter; int pauseMs; } cases[] = {
    {"pause_40ms", 60, 40},
    {"pause_100ms", 120, 100},
    {"pause_200ms", 180, 200}
  };
  for (const auto& test : cases) {
    OpusDolbyTranscoder transcoder;
    Check(transcoder.Initialize(&fixture.config, 6, false, true),
      "initialize production transcoder for pause test");
    RunOutput output;
    for (size_t i = 0; i < fixture.packets.size(); ++i) {
      std::this_thread::sleep_for(std::chrono::microseconds(kPacketPeriodUs));
      if (static_cast<int>(i) == test.pauseAfter)
        std::this_thread::sleep_for(std::chrono::milliseconds(test.pauseMs));
      TranscodeOne(transcoder, fixture.packets[i], output);
    }
    PrintTiming(test.name, output.timing);
    PrintDecode(test.name, VerifyEac3(output.packets));
    transcoder.Cleanup();
  }

  {
    OpusDolbyTranscoder transcoder;
    Check(transcoder.Initialize(&fixture.config, 6, false, true),
      "initialize production transcoder for burst test");
    RunOutput output;
    for (size_t i = 0; i < fixture.packets.size(); ++i) {
      TranscodeOne(transcoder, fixture.packets[i], output);
      if ((i + 1) % 10 == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    PrintTiming("bursts_10_packets_then_100ms_pause", output.timing);
    PrintDecode("bursts_10_packets_then_100ms_pause", VerifyEac3(output.packets));
    transcoder.Cleanup();
  }
}

enum class QueuePolicy { RejectNewest, DropOldest, FlushPending, ResetOnDiscontinuity };

struct QueueResult {
  RunOutput output;
  int accepted = 0;
  int dropped = 0;
  int expiredBeforeTranscode = 0;
  int expiredAfterTranscode = 0;
  int resets = 0;
  int maxQueue = 0;
  int64_t maxProcessingAgeUs = 0;
  int64_t maxDeliveredAgeUs = 0;
  int64_t maxSourceGapUs = 0;
  int64_t totalMissingInputUs = 0;
  int64_t maxDeliveredTimelineGapUs = 0;
  int64_t totalDeliveredTimelineGapUs = 0;
  int64_t discardedBufferedAudioUs = 0;
  int framesContainingSourceGap = 0;
  int64_t recoveryAfterOverloadUs = -1;
  int recoveryStreak = 0;
  int deadlineViolations = 0;
};

QueueResult RunOverloadPolicy(
  const Fixture& fixture,
  const char* name,
  QueuePolicy policy,
  int overloadStart,
  int overloadEnd,
  int injectedServiceDelayMs
) {
  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&fixture.config, 6, false, true),
    "initialize production transcoder for overload policy");
  transcoder.SetUpmixEnabled(true);

  QueueResult result;
  struct PendingPacket {
    int index;
    int64_t arrivalUs;
    bool resetBefore = false;
  };
  std::deque<PendingPacket> pending;
  bool resetNextAdmission = false;
  struct BufferedAudio {
    int samplesRemaining;
    int samplesConsumed;
    int64_t arrivalUs;
  };
  struct EncodedFrameTimeline {
    int64_t oldestSampleUs = -1;
    int64_t newestSampleEndUs = -1;
    int64_t totalGapUs = 0;
    int64_t maxGapUs = 0;
  };
  std::deque<BufferedAudio> transcoderFifoTimeline;
  const int encoderFrameSamples = transcoder.GetOutputFrameSamples();
  Check(encoderFrameSamples > 0, "read production E-AC-3 encoder frame size");
  int64_t lastFedSourceEndUs = -1;
  int64_t lastEncodedSourceEndUs = -1;
  int64_t lastDeliveredSourceEndUs = -1;
  int64_t workerAvailableUs = 0;
  const int64_t deadlineUs = 100000;
  const int64_t overloadEndUs = static_cast<int64_t>(overloadEnd) * kPacketPeriodUs;

  auto process = [&](int packetIndex, int64_t arrivalUs, bool resetBefore) {
    auto markNextDiscontinuity = [&]() {
      if (!pending.empty()) pending.front().resetBefore = true;
      else resetNextAdmission = true;
    };

    // A queued input that has already exhausted its end-to-end budget must
    // never enter the stateful Opus decoder.
    const int64_t startUs = std::max(workerAvailableUs, arrivalUs);
    const int64_t startAgeUs = startUs - arrivalUs;
    if (startAgeUs > deadlineUs) {
      ++result.expiredBeforeTranscode;
      markNextDiscontinuity();
      return;
    }

    if (policy == QueuePolicy::ResetOnDiscontinuity && resetBefore) {
      transcoder.Cleanup();
      Check(transcoder.Initialize(&fixture.config, 6, false, true),
        "reinitialize production transcoder after queue discontinuity");
      transcoder.SetUpmixEnabled(true);
      int64_t discardedSamples = 0;
      int64_t lastPendingEndUs = lastEncodedSourceEndUs;
      for (const auto& buffered : transcoderFifoTimeline) {
        discardedSamples += buffered.samplesRemaining;
        const int64_t bufferedEndUs = buffered.arrivalUs +
          static_cast<int64_t>(buffered.samplesConsumed + buffered.samplesRemaining) *
            1000000 / kRate;
        lastPendingEndUs = std::max(lastPendingEndUs, bufferedEndUs);
      }
      result.discardedBufferedAudioUs += discardedSamples * 1000000 / kRate;
      lastEncodedSourceEndUs = lastPendingEndUs;
      transcoderFifoTimeline.clear();
      ++result.resets;
    }

    const auto realStart = Clock::now();
    std::vector<std::vector<uint8_t>> produced;
    const bool ok = transcoder.Transcode(
      fixture.packets[static_cast<size_t>(packetIndex)].data(),
      static_cast<int>(fixture.packets[static_cast<size_t>(packetIndex)].size()),
      produced);
    const auto realEnd = Clock::now();
    const int64_t elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
      realEnd - realStart).count();
    RecordCall(result.output.timing, elapsedUs);
    Check(ok, "Transcode failed during overload-policy test");

    const int64_t injectedUs =
      (packetIndex >= overloadStart && packetIndex < overloadEnd)
        ? static_cast<int64_t>(injectedServiceDelayMs) * 1000 : 0;
    const int64_t finishUs = startUs + elapsedUs + injectedUs;
    workerAvailableUs = finishUs;
    const int64_t processingAgeUs = finishUs - arrivalUs;
    result.maxProcessingAgeUs = std::max(result.maxProcessingAgeUs, processingAgeUs);

    // Track the source age of samples retained inside the production encoder
    // FIFO. An E-AC-3 access unit represents encoderFrameSamples, not merely
    // the most recently submitted Opus packet.
    if (lastFedSourceEndUs >= 0 && arrivalUs > lastFedSourceEndUs) {
      const int64_t inputGapUs = arrivalUs - lastFedSourceEndUs;
      result.totalMissingInputUs += inputGapUs;
      result.maxSourceGapUs = std::max(result.maxSourceGapUs, inputGapUs);
    }
    lastFedSourceEndUs = arrivalUs + kPacketPeriodUs;
    transcoderFifoTimeline.push_back(BufferedAudio{kPacketSamples, 0, arrivalUs});

    auto consumeEncodedFrame = [&]() -> EncodedFrameTimeline {
      int remaining = encoderFrameSamples;
      EncodedFrameTimeline timeline;
      while (remaining > 0) {
        Check(!transcoderFifoTimeline.empty(),
          "encoder output is backed by tracked input audio samples");
        BufferedAudio& front = transcoderFifoTimeline.front();
        const int consumed = std::min(remaining, front.samplesRemaining);
        const int64_t chunkStartUs = front.arrivalUs +
          static_cast<int64_t>(front.samplesConsumed) * 1000000 / kRate;
        const int64_t chunkEndUs = front.arrivalUs +
          static_cast<int64_t>(front.samplesConsumed + consumed) * 1000000 / kRate;
        if (timeline.oldestSampleUs < 0) timeline.oldestSampleUs = chunkStartUs;
        if (lastEncodedSourceEndUs >= 0 && chunkStartUs > lastEncodedSourceEndUs) {
          const int64_t gapUs = chunkStartUs - lastEncodedSourceEndUs;
          timeline.totalGapUs += gapUs;
          timeline.maxGapUs = std::max(timeline.maxGapUs, gapUs);
        }
        lastEncodedSourceEndUs = std::max(lastEncodedSourceEndUs, chunkEndUs);
        timeline.newestSampleEndUs = chunkEndUs;
        front.samplesConsumed += consumed;
        front.samplesRemaining -= consumed;
        remaining -= consumed;
        if (front.samplesRemaining == 0) transcoderFifoTimeline.pop_front();
      }
      return timeline;
    };

    for (const auto& encoded : produced) {
      const EncodedFrameTimeline timeline = consumeEncodedFrame();
      const int64_t deliveredAgeUs = finishUs - timeline.oldestSampleUs;
      result.maxSourceGapUs = std::max(result.maxSourceGapUs, timeline.maxGapUs);
      if (timeline.totalGapUs > 0) ++result.framesContainingSourceGap;
      if (deliveredAgeUs > deadlineUs) {
        ++result.expiredAfterTranscode;
        markNextDiscontinuity();
        continue;
      }

      if (lastDeliveredSourceEndUs >= 0 &&
          timeline.oldestSampleUs > lastDeliveredSourceEndUs) {
        const int64_t outputGapUs = timeline.oldestSampleUs - lastDeliveredSourceEndUs;
        result.totalDeliveredTimelineGapUs += outputGapUs;
        result.maxDeliveredTimelineGapUs = std::max(
          result.maxDeliveredTimelineGapUs, outputGapUs);
      }
      lastDeliveredSourceEndUs = timeline.newestSampleEndUs;
      result.output.packets.push_back(encoded);
      result.maxDeliveredAgeUs = std::max(result.maxDeliveredAgeUs, deliveredAgeUs);
      if (result.maxDeliveredAgeUs > deadlineUs) ++result.deadlineViolations;
      if (finishUs >= overloadEndUs) {
        result.recoveryStreak = deliveredAgeUs <= 40000
          ? result.recoveryStreak + 1 : 0;
        if (result.recoveryStreak >= 5 && result.recoveryAfterOverloadUs < 0)
          result.recoveryAfterOverloadUs = finishUs - overloadEndUs;
      }
    }
  };

  for (int i = 0; i < static_cast<int>(fixture.packets.size()); ++i) {
    const int64_t arrivalUs = static_cast<int64_t>(i) * kPacketPeriodUs;

    // First service everything whose worker completion precedes this arrival.
    // Queue overflow must not discard a packet when the consumer is already
    // available to drain the existing backlog.
    while (!pending.empty() && workerAvailableUs <= arrivalUs) {
      const PendingPacket next = pending.front();
      pending.pop_front();
      process(next.index, next.arrivalUs, next.resetBefore);
    }

    PendingPacket incoming{i, arrivalUs, false};
    if (pending.size() >= kQueueLimit) {
      if (policy == QueuePolicy::RejectNewest) {
        ++result.dropped;
        resetNextAdmission = true;
      } else if (policy == QueuePolicy::DropOldest ||
                 policy == QueuePolicy::ResetOnDiscontinuity) {
        pending.pop_front();
        ++result.dropped;
        if (!pending.empty()) pending.front().resetBefore = true;
        else incoming.resetBefore = true;
        if (resetNextAdmission) {
          incoming.resetBefore = true;
          resetNextAdmission = false;
        }
        pending.push_back(incoming);
        ++result.accepted;
      } else {
        result.dropped += static_cast<int>(pending.size());
        pending.clear();
        incoming.resetBefore = true;
        resetNextAdmission = false;
        pending.push_back(incoming);
        ++result.accepted;
      }
    } else {
      if (resetNextAdmission) {
        incoming.resetBefore = true;
        resetNextAdmission = false;
      }
      pending.push_back(incoming);
      ++result.accepted;
    }

    result.maxQueue = std::max(result.maxQueue, static_cast<int>(pending.size()));

    // The consumer starts work only when it is actually available. There is
    // no fill threshold and no intentional wait before the first packet.
    while (!pending.empty() && workerAvailableUs <= arrivalUs) {
      const PendingPacket next = pending.front();
      pending.pop_front();
      process(next.index, next.arrivalUs, next.resetBefore);
    }
  }

  while (!pending.empty()) {
    const PendingPacket next = pending.front();
    pending.pop_front();
    process(next.index, next.arrivalUs, next.resetBefore);
  }

  PrintTiming(name, result.output.timing);
  const DecodeSummary decoded = VerifyEac3(result.output.packets);
  PrintDecode(name, decoded);
  std::printf(
    "deadline_policy,scenario=%s,accepted=%d,dropped=%d,expired_before_transcode=%d,expired_after_transcode=%d,resets=%d,max_pending_packets=%d,max_processing_age_ms=%.2f,max_delivered_age_ms=%.2f,max_source_gap_ms=%.2f,total_missing_input_ms=%.2f,frames_with_source_gap=%d,max_delivered_timeline_gap_ms=%.2f,total_delivered_timeline_gap_ms=%.2f,discarded_fifo_audio_ms=%.2f,deadline_violations=%d,recovery_after_overload_ms=%.2f,deadline_ms=100,injected_service_delay_ms=%d\\n",
    name, result.accepted, result.dropped, result.expiredBeforeTranscode,
    result.expiredAfterTranscode, result.resets, result.maxQueue,
    result.maxProcessingAgeUs / 1000.0, result.maxDeliveredAgeUs / 1000.0,
    result.maxSourceGapUs / 1000.0, result.totalMissingInputUs / 1000.0,
    result.framesContainingSourceGap, result.maxDeliveredTimelineGapUs / 1000.0,
    result.totalDeliveredTimelineGapUs / 1000.0,
    result.discardedBufferedAudioUs / 1000.0, result.deadlineViolations,
    result.recoveryAfterOverloadUs < 0 ? -1.0 : result.recoveryAfterOverloadUs / 1000.0,
    injectedServiceDelayMs);
  Check(result.deadlineViolations == 0 && result.maxDeliveredAgeUs <= deadlineUs,
    "no E-AC-3 output is delivered after the strict 100 ms age deadline");
  transcoder.Cleanup();
  return result;
}

void RunOverloadTests(const Fixture& fixture) {
  // The injected delay is an explicit virtual worker-service penalty, not
  // FFmpeg CPU time. Actual Transcode() wall time is measured independently.
  const int count = static_cast<int>(fixture.packets.size());
  RunOverloadPolicy(fixture, "transient_reject_newest", QueuePolicy::RejectNewest,
    90, 115, 25);
  RunOverloadPolicy(fixture, "transient_drop_oldest", QueuePolicy::DropOldest,
    90, 115, 25);
  RunOverloadPolicy(fixture, "transient_flush_pending", QueuePolicy::FlushPending,
    90, 115, 25);
  RunOverloadPolicy(fixture, "transient_reset_on_discontinuity",
    QueuePolicy::ResetOnDiscontinuity, 90, 115, 25);
  RunOverloadPolicy(fixture, "sustained_reject_newest", QueuePolicy::RejectNewest,
    0, count, 25);
  RunOverloadPolicy(fixture, "sustained_drop_oldest", QueuePolicy::DropOldest,
    0, count, 25);
  RunOverloadPolicy(fixture, "sustained_flush_pending", QueuePolicy::FlushPending,
    0, count, 25);
  RunOverloadPolicy(fixture, "sustained_reset_on_discontinuity",
    QueuePolicy::ResetOnDiscontinuity, 0, count, 25);
}

void RunLibopusStateRecoveryTests(const Fixture& fixture) {
  auto createDecoder = [&]() -> OpusMSDecoder* {
    int error = OPUS_OK;
    OpusMSDecoder* decoder = opus_multistream_decoder_create(
      kRate, kChannels, fixture.config.streams, fixture.config.coupledStreams,
      fixture.config.mapping, &error);
    Check(decoder != nullptr && error == OPUS_OK,
      "create libopus multistream decoder for state-recovery test");
    return decoder;
  };

  std::vector<std::vector<float>> reference(fixture.packets.size());
  OpusMSDecoder* referenceDecoder = createDecoder();
  std::vector<float> pcm(static_cast<size_t>(kPacketSamples) * kChannels);
  for (size_t i = 0; i < fixture.packets.size(); ++i) {
    const auto& packet = fixture.packets[i];
    const int samples = opus_multistream_decode_float(
      referenceDecoder, packet.data(), static_cast<opus_int32>(packet.size()),
      pcm.data(), kPacketSamples, 0);
    Check(samples == kPacketSamples, "decode reference Opus packet");
    reference[i].assign(pcm.begin(), pcm.end());
  }
  opus_multistream_decoder_destroy(referenceDecoder);

  auto runPolicy = [&](const char* name, int mode) {
    // mode 0: omit lost packets; mode 1: request real libopus PLC for each
    // lost frame; mode 2: recreate the decoder at the next valid packet.
    OpusMSDecoder* decoder = createDecoder();
    std::vector<double> errorsByLoss[2];
    bool pendingReset = false;
    int concealedFrames = 0;
    const int lossRanges[][2] = {{100, 105}, {200, 203}};

    for (size_t i = 0; i < fixture.packets.size(); ++i) {
      int lossEvent = -1;
      for (int event = 0; event < 2; ++event) {
        if (static_cast<int>(i) >= lossRanges[event][0] &&
            static_cast<int>(i) < lossRanges[event][1]) {
          lossEvent = event;
          break;
        }
      }

      if (lossEvent >= 0) {
        if (mode == 1) {
          const int samples = opus_multistream_decode_float(
            decoder, nullptr, 0, pcm.data(), kPacketSamples, 0);
          Check(samples == kPacketSamples, "libopus PLC returns a missing 20 ms frame");
          long double energy = 0.0;
          for (float value : pcm) {
            Check(std::isfinite(value), "libopus PLC output is finite");
            energy += static_cast<long double>(value) * value;
          }
          Check(energy > 0.0, "libopus PLC output contains non-zero concealment");
          ++concealedFrames;
        } else if (mode == 2) {
          pendingReset = true;
        }
        continue;
      }

      if (mode == 2 && pendingReset) {
        opus_multistream_decoder_destroy(decoder);
        decoder = createDecoder();
        pendingReset = false;
      }

      const auto& packet = fixture.packets[i];
      const int samples = opus_multistream_decode_float(
        decoder, packet.data(), static_cast<opus_int32>(packet.size()),
        pcm.data(), kPacketSamples, 0);
      Check(samples == kPacketSamples, "decode valid Opus packet after discontinuity");

      int postLossEvent = -1;
      for (int event = 0; event < 2; ++event) {
        if (static_cast<int>(i) >= lossRanges[event][1] &&
            static_cast<int>(i) < lossRanges[event][1] + 20) {
          postLossEvent = event;
          break;
        }
      }
      if (postLossEvent < 0) continue;

      long double errorEnergy = 0.0;
      long double referenceEnergy = 0.0;
      for (size_t sample = 0; sample < pcm.size(); ++sample) {
        const double difference = static_cast<double>(pcm[sample]) -
          reference[i][sample];
        errorEnergy += difference * difference;
        referenceEnergy += static_cast<long double>(reference[i][sample]) *
          reference[i][sample];
      }
      const double normalizedError = referenceEnergy > 1e-12
        ? std::sqrt(static_cast<double>(errorEnergy / referenceEnergy)) : 0.0;
      Check(std::isfinite(normalizedError), "post-loss Opus state error is finite");
      errorsByLoss[postLossEvent].push_back(normalizedError);
    }
    opus_multistream_decoder_destroy(decoder);

    for (int event = 0; event < 2; ++event) {
      const auto& errors = errorsByLoss[event];
      Check(!errors.empty(), "state-recovery policy produced post-loss measurements");
      const size_t firstFive = std::min<size_t>(5, errors.size());
      const size_t firstTen = std::min<size_t>(10, errors.size());
      double firstFiveSum = 0.0;
      for (size_t i = 0; i < firstFive; ++i) firstFiveSum += errors[i];
      const double firstFiveMean = firstFiveSum / firstFive;
      const double firstTenMax = *std::max_element(
        errors.begin(), errors.begin() + static_cast<std::ptrdiff_t>(firstTen));

      // Recovery is observational, not a pass/fail quality threshold: three
      // consecutive frames within 15% normalized error identify convergence.
      int recoveryOffset = -1;
      int streak = 0;
      for (size_t i = 0; i < errors.size(); ++i) {
        streak = errors[i] <= 0.15 ? streak + 1 : 0;
        if (streak == 3) {
          recoveryOffset = static_cast<int>(i) - 2;
          break;
        }
      }
      std::printf(
        "opus_state_recovery,policy=%s,loss_event=%d,loss_frames=%d,first_post_loss_nrmse=%.6f,mean_first5_nrmse=%.6f,max_first10_nrmse=%.6f,recovery_offset_packets=%d,plc_frames=%d\\n",
        name, event + 1, lossRanges[event][1] - lossRanges[event][0],
        errors.front(), firstFiveMean, firstTenMax, recoveryOffset,
        concealedFrames);
    }
    return concealedFrames;
  };

  runPolicy("skip_without_plc", 0);
  const int plcFrames = runPolicy("libopus_plc", 1);
  runPolicy("decoder_reset", 2);
  Check(plcFrames == 8,
    "PLC policy concealed all eight deliberately lost Opus frames");
  // These metrics compare the three decoder-state strategies; they do not
  // assert that one is universally superior for every loss pattern.
}


} // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);
  const Fixture fixture = MakeFixture(300);

  RunPauseAndBurstTests(fixture);
  RunOverloadTests(fixture);
  RunLibopusStateRecoveryTests(fixture);

  std::puts("PASS: real EMSS OpusDolbyTranscoder strict age deadline, overload policies, E-AC-3 decode and libopus state-recovery comparison");
  return 0;
}
