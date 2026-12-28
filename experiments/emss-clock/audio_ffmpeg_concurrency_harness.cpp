// Real-thread ownership and saturation harness using the production FFmpeg
// Opus -> E-AC-3 transcoder. No Moonlight network or EMSS code is linked.
#include "Limelight.h"
#include "opus_dolby_transcoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <opus_multistream.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int kRate = 48000;
constexpr int kChannels = 6;
constexpr int kPacketSamples = 960;
constexpr int64_t kInputPacketUs = 20000;
constexpr int64_t kOutputFrameUs = 32000;
constexpr int64_t kMaxAgeUs = 100000;
constexpr int kInputCapacityPackets = 5;
constexpr int kPacketCount = 120;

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
  for (int channel = 0; channel < kChannels; ++channel)
    fixture.config.mapping[channel] = static_cast<unsigned char>(channel);

  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    kRate, kChannels, fixture.config.streams, fixture.config.coupledStreams,
    fixture.config.mapping, OPUS_APPLICATION_AUDIO, &error);
  Check(encoder != nullptr && error == OPUS_OK,
    "create libopus multistream fixture encoder");

  std::vector<float> pcm(static_cast<size_t>(kPacketSamples) * kChannels);
  std::vector<unsigned char> encoded(8192);
  fixture.packets.reserve(static_cast<size_t>(count));
  constexpr double pi = 3.14159265358979323846;
  for (int packet = 0; packet < count; ++packet) {
    for (int sample = 0; sample < kPacketSamples; ++sample) {
      const int64_t position = static_cast<int64_t>(packet) * kPacketSamples + sample;
      for (int channel = 0; channel < kChannels; ++channel) {
        const double frequency = 190.0 + channel * 67.0;
        pcm[static_cast<size_t>(sample) * kChannels + channel] =
          static_cast<float>(0.16 * std::sin(2.0 * pi * frequency * position / kRate));
      }
    }
    const int bytes = opus_multistream_encode_float(
      encoder, pcm.data(), kPacketSamples, encoded.data(),
      static_cast<opus_int32>(encoded.size()));
    Check(bytes > 0, "generate a valid multistream Opus packet");
    fixture.packets.emplace_back(encoded.begin(), encoded.begin() + bytes);
  }
  opus_multistream_encoder_destroy(encoder);
  return fixture;
}

struct InputPacket {
  int sequence = 0;
  Clock::time_point arrival;
  std::vector<uint8_t> bytes;
};

struct InputQueue {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<InputPacket> packets;
  bool closed = false;
};

struct OutputPacket {
  int64_t oldest_source_us = 0;
  int64_t newest_source_end_us = 0;
  Clock::time_point oldest_source_arrival;
  Clock::time_point produced;
  std::vector<uint8_t> bytes;
};

struct OutputQueue {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<OutputPacket> packets;
  int64_t queued_duration_us = 0;
  bool closed = false;
};

struct Metrics {
  std::atomic<int> input_accepted{0};
  std::atomic<int> input_dropped_capacity{0};
  std::atomic<int> input_dropped_age{0};
  std::atomic<int> ffmpeg_calls{0};
  std::atomic<int> output_produced{0};
  std::atomic<int> output_dropped_capacity{0};
  std::atomic<int> output_dropped_age{0};
  std::atomic<int> output_delivered{0};
  std::atomic<int> recovery_frames{0};
  std::atomic<int> codec_initializations{0};
  std::atomic<int> codec_cleanups{0};
  std::atomic<int64_t> lost_input_us{0};
  std::atomic<int64_t> total_transcode_us{0};
  std::atomic<int64_t> max_transcode_us{0};
  std::atomic<int64_t> lost_output_us{0};
  std::atomic<int64_t> internal_pcm_tail_us{0};
  std::atomic<int64_t> max_input_age_us{0};
  std::atomic<int64_t> max_output_age_us{0};
  std::atomic<int64_t> source_gap_us{0};
  std::atomic<int64_t> max_input_queue_packets{0};
  std::atomic<int64_t> max_output_queue_us{0};
};

void UpdateMax(std::atomic<int64_t>& target, int64_t value) {
  int64_t current = target.load(std::memory_order_relaxed);
  while (current < value &&
         !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
}

struct SourceSpan {
  int64_t start_us;
  Clock::time_point arrival;
  int samples_remaining;
  int samples_consumed = 0;
};

struct Scenario {
  const char* name;
  int worker_slow_packets = 0;
  int worker_delay_ms = 0;
  int consumer_delay_ms = 0;
};

std::vector<std::vector<uint8_t>> RunScenario(
    const Fixture& fixture, const Scenario& scenario) {
  InputQueue input;
  OutputQueue output;
  Metrics metrics;
  std::vector<std::vector<uint8_t>> delivered;
  std::mutex delivered_mutex;
  std::atomic<bool> worker_ready{false};
  std::atomic<bool> worker_failed{false};

  std::thread worker([&]() {
    // The FFmpeg object is constructed, initialized, used and destroyed only
    // on this thread. No other thread can call into either codec context.
    OpusDolbyTranscoder transcoder;
    if (!transcoder.Initialize(&fixture.config, 6, true, true)) {
      worker_failed.store(true, std::memory_order_release);
      worker_ready.store(true, std::memory_order_release);
      return;
    }
    metrics.codec_initializations.fetch_add(1, std::memory_order_relaxed);
    worker_ready.store(true, std::memory_order_release);

    std::deque<SourceSpan> source_ledger;
    int64_t last_source_end_us = -1;
    const int output_samples = transcoder.GetOutputFrameSamples();
    Check(output_samples == 1536, "E-AC-3 encoder frame size is 1536 samples");

    auto consume_source_frame = [&]() {
      int remaining = output_samples;
      OutputPacket item;
      item.oldest_source_us = -1;
      while (remaining > 0) {
        Check(!source_ledger.empty(),
          "every real E-AC-3 frame must map to decoded Opus source samples");
        SourceSpan& span = source_ledger.front();
        const int64_t chunk_start = span.start_us +
          static_cast<int64_t>(span.samples_consumed) * 1000000 / kRate;
        const int consumed = std::min(remaining, span.samples_remaining);
        const int64_t chunk_end = span.start_us +
          static_cast<int64_t>(span.samples_consumed + consumed) * 1000000 / kRate;
        if (item.oldest_source_us < 0) {
          item.oldest_source_us = chunk_start;
          item.oldest_source_arrival = span.arrival;
        }
        if (last_source_end_us >= 0 && chunk_start > last_source_end_us)
          metrics.source_gap_us.fetch_add(chunk_start - last_source_end_us,
            std::memory_order_relaxed);
        last_source_end_us = std::max(last_source_end_us, chunk_end);
        item.newest_source_end_us = chunk_end;
        span.samples_consumed += consumed;
        span.samples_remaining -= consumed;
        remaining -= consumed;
        if (span.samples_remaining == 0) source_ledger.pop_front();
      }
      return item;
    };

    while (true) {
      InputPacket packet;
      {
        std::unique_lock<std::mutex> lock(input.mutex);
        input.ready.wait(lock, [&]() { return input.closed || !input.packets.empty(); });
        if (input.packets.empty() && input.closed) break;
        packet = std::move(input.packets.front());
        input.packets.pop_front();
      }

      const int64_t input_age = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - packet.arrival).count();
      UpdateMax(metrics.max_input_age_us, input_age);
      if (input_age > kMaxAgeUs) {
        metrics.input_dropped_age.fetch_add(1, std::memory_order_relaxed);
        metrics.lost_input_us.fetch_add(kInputPacketUs, std::memory_order_relaxed);
        continue;
      }

      std::vector<std::vector<uint8_t>> encoded;
      const auto transcode_start = Clock::now();
      const bool ok = transcoder.Transcode(
        packet.bytes.data(), static_cast<int>(packet.bytes.size()), encoded);
      const int64_t transcode_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
          Clock::now() - transcode_start).count();
      metrics.total_transcode_us.fetch_add(transcode_us, std::memory_order_relaxed);
      UpdateMax(metrics.max_transcode_us, transcode_us);
      metrics.ffmpeg_calls.fetch_add(1, std::memory_order_relaxed);
      Check(ok, "production OpusDolbyTranscoder::Transcode succeeded on worker");
      metrics.input_accepted.fetch_add(1, std::memory_order_relaxed);
      source_ledger.push_back(SourceSpan{
        static_cast<int64_t>(packet.sequence) * kInputPacketUs,
        packet.arrival, kPacketSamples, 0});

      for (const auto& bytes : encoded) {
        Check(!bytes.empty(), "FFmpeg produced a non-empty E-AC-3 access unit");
        OutputPacket item = consume_source_frame();
        item.produced = Clock::now();
        item.bytes = bytes;
        metrics.output_produced.fetch_add(1, std::memory_order_relaxed);

        // Independent output budget: this frame has already advanced both
        // FFmpeg codecs. Dropping it must never reset or touch codec state.
        std::lock_guard<std::mutex> lock(output.mutex);
        while (!output.packets.empty() &&
               output.queued_duration_us + kOutputFrameUs > kMaxAgeUs) {
          output.packets.pop_front();
          output.queued_duration_us -= kOutputFrameUs;
          metrics.output_dropped_capacity.fetch_add(1, std::memory_order_relaxed);
          metrics.lost_output_us.fetch_add(kOutputFrameUs, std::memory_order_relaxed);
        }
        if (output.queued_duration_us + kOutputFrameUs > kMaxAgeUs) {
          metrics.output_dropped_capacity.fetch_add(1, std::memory_order_relaxed);
          metrics.lost_output_us.fetch_add(kOutputFrameUs, std::memory_order_relaxed);
          continue;
        }
        output.queued_duration_us += kOutputFrameUs;
        UpdateMax(metrics.max_output_queue_us, output.queued_duration_us);
        output.packets.push_back(std::move(item));
        output.ready.notify_one();
      }

      if (scenario.worker_delay_ms > 0 &&
          packet.sequence < scenario.worker_slow_packets) {
        std::this_thread::sleep_for(std::chrono::milliseconds(scenario.worker_delay_ms));
      }
    }

    // The production transcoder has no public drain API. Account for the
    // decoded PCM still waiting in its encoder FIFO instead of misclassifying
    // that tail as an E-AC-3 output packet or silently losing its duration.
    int64_t tail_samples = 0;
    for (const auto& span : source_ledger)
      tail_samples += span.samples_remaining;
    Check(tail_samples < output_samples,
      "unencoded PCM tail is smaller than one E-AC-3 encoder frame");
    metrics.internal_pcm_tail_us.store(
      tail_samples * 1000000 / kRate, std::memory_order_relaxed);

    // No cross-thread flush/reset. The worker alone performs final cleanup.
    transcoder.Cleanup();
    metrics.codec_cleanups.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> lock(output.mutex);
      output.closed = true;
    }
    output.ready.notify_all();
  });

  while (!worker_ready.load(std::memory_order_acquire))
    std::this_thread::yield();
  Check(!worker_failed.load(std::memory_order_acquire),
    "worker initialized the real Opus decoder and E-AC-3 encoder");

  std::thread consumer([&]() {
    while (true) {
      OutputPacket item;
      {
        std::unique_lock<std::mutex> lock(output.mutex);
        output.ready.wait(lock, [&]() { return output.closed || !output.packets.empty(); });
        if (output.packets.empty() && output.closed) break;
        item = std::move(output.packets.front());
        output.packets.pop_front();
        output.queued_duration_us -= kOutputFrameUs;
      }

      const int64_t age = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - item.oldest_source_arrival).count();
      UpdateMax(metrics.max_output_age_us, age);
      if (age > kMaxAgeUs) {
        metrics.output_dropped_age.fetch_add(1, std::memory_order_relaxed);
        metrics.lost_output_us.fetch_add(kOutputFrameUs, std::memory_order_relaxed);
        continue;
      }
      if (std::string(scenario.name) == "transient_worker_overload_then_recovery" &&
          item.newest_source_end_us >=
            static_cast<int64_t>(scenario.worker_slow_packets) * kInputPacketUs &&
          age <= 40000) {
        metrics.recovery_frames.fetch_add(1, std::memory_order_relaxed);
      }

      if (scenario.consumer_delay_ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(scenario.consumer_delay_ms));
      {
        std::lock_guard<std::mutex> lock(delivered_mutex);
        delivered.push_back(std::move(item.bytes));
      }
      metrics.output_delivered.fetch_add(1, std::memory_order_relaxed);
    }
  });

  std::thread producer([&]() {
    const auto origin = Clock::now() + std::chrono::milliseconds(20);
    for (int i = 0; i < static_cast<int>(fixture.packets.size()); ++i) {
      const auto deadline = origin + std::chrono::microseconds(
        static_cast<int64_t>(i) * kInputPacketUs);
      std::this_thread::sleep_until(deadline);
      InputPacket packet;
      packet.sequence = i;
      packet.arrival = Clock::now();
      packet.bytes = fixture.packets[static_cast<size_t>(i)];

      std::lock_guard<std::mutex> lock(input.mutex);
      // The input queue is independently bounded to 100 ms. Drop only
      // unprocessed Opus; an in-flight Transcode call is never cancelled.
      while (input.packets.size() >= static_cast<size_t>(kInputCapacityPackets)) {
        input.packets.pop_front();
        metrics.input_dropped_capacity.fetch_add(1, std::memory_order_relaxed);
        metrics.lost_input_us.fetch_add(kInputPacketUs, std::memory_order_relaxed);
      }
      input.packets.push_back(std::move(packet));
      UpdateMax(metrics.max_input_queue_packets,
        static_cast<int64_t>(input.packets.size()));
      input.ready.notify_one();
    }
    {
      std::lock_guard<std::mutex> lock(input.mutex);
      input.closed = true;
    }
    input.ready.notify_all();
  });

  producer.join();
  worker.join();
  consumer.join();

  Check(metrics.codec_initializations.load() == 1 &&
        metrics.codec_cleanups.load() == 1,
    "the worker alone initialized and released the FFmpeg state");
  Check(metrics.ffmpeg_calls.load() == metrics.input_accepted.load(),
    "only admitted Opus packets reached FFmpeg");
  Check(metrics.input_accepted.load() + metrics.input_dropped_capacity.load() +
        metrics.input_dropped_age.load() == static_cast<int>(fixture.packets.size()),
    "every source Opus packet is accounted as accepted or dropped before FFmpeg");
  Check(metrics.output_produced.load() == metrics.output_delivered.load() +
        metrics.output_dropped_capacity.load() + metrics.output_dropped_age.load(),
    "every produced E-AC-3 access unit is accounted as delivered or discarded");
  Check(!delivered.empty(), "real FFmpeg pipeline delivered E-AC-3 packets");

  const bool input_loss = metrics.input_dropped_capacity.load() > 0 ||
    metrics.input_dropped_age.load() > 0;
  const bool output_loss = metrics.output_dropped_capacity.load() > 0 ||
    metrics.output_dropped_age.load() > 0;
  const std::string scenario_name(scenario.name);
  if (scenario_name == "real_threads_normal") {
    Check(!input_loss && !output_loss,
      "normal-load scenario must not discard input or produced output");
    Check(metrics.source_gap_us.load() == 0,
      "normal-load source timeline must remain continuous");
  } else if (scenario_name == "worker_overload_drops_pending_opus") {
    Check(input_loss, "worker overload must discard pending Opus input");
    Check(metrics.output_dropped_capacity.load() == 0,
      "input-only overload must not overflow the independent E-AC-3 queue");
    Check(metrics.source_gap_us.load() > 0,
      "input loss must be visible as a source-timeline discontinuity");
  } else if (scenario_name == "transient_worker_overload_then_recovery") {
    Check(input_loss, "transient worker overload must discard pending Opus input");
    Check(metrics.output_dropped_capacity.load() == 0,
      "transient input overload must not overflow the independent E-AC-3 queue");
    Check(metrics.source_gap_us.load() > 0,
      "transient input loss must be visible as a source-timeline discontinuity");
    Check(metrics.recovery_frames.load() >= 5,
      "worker did not restore a stable low-age output streak after transient overload");
  } else if (scenario_name == "consumer_overload_drops_produced_eac3") {
    Check(!input_loss,
      "consumer-only overload must not discard pending Opus input");
    Check(metrics.output_dropped_capacity.load() > 0,
      "consumer overload must overflow the produced E-AC-3 queue");
    Check(metrics.source_gap_us.load() == 0,
      "output-only loss must not create an input-source gap");
  }

  const AVCodec* decoderCodec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(decoderCodec != nullptr, "find E-AC-3 verification decoder");
  AVCodecContext* decoder = avcodec_alloc_context3(decoderCodec);
  AVFrame* frame = av_frame_alloc();
  Check(decoder != nullptr && frame != nullptr, "allocate E-AC-3 verification decoder");
  Check(avcodec_open2(decoder, decoderCodec, nullptr) >= 0,
    "open E-AC-3 verification decoder");
  int decodedFrames = 0;
  for (const auto& bytes : delivered) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr && av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate delivered E-AC-3 verification packet");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sent = avcodec_send_packet(decoder, packet);
    av_packet_free(&packet);
    Check(sent >= 0, "delivered E-AC-3 access unit remains decodable");
    while (true) {
      const int result = avcodec_receive_frame(decoder, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      Check(result >= 0, "decode delivered E-AC-3 frame");
      Check(frame->sample_rate == kRate &&
            frame->ch_layout.nb_channels == kChannels &&
            frame->nb_samples == 1536,
        "decoded E-AC-3 output has 5.1/48 kHz/1536-sample shape");
      ++decodedFrames;
      av_frame_unref(frame);
    }
  }
  av_frame_free(&frame);
  avcodec_free_context(&decoder);
  Check(decodedFrames > 0, "verification decoder consumed delivered E-AC-3 frames");

  std::printf(
    "threaded_ffmpeg_scenario=%s,input_accepted=%d,input_drop_capacity=%d,"
    "input_drop_age=%d,ffmpeg_calls=%d,output_produced=%d,"
    "output_drop_capacity=%d,output_drop_age=%d,output_delivered=%d,"
    "decoded_eac3_frames=%d,recovery_frames=%d,lost_input_ms=%.2f,lost_output_ms=%.2f,"
    "internal_pcm_tail_ms=%.2f,"
    "mean_transcode_us=%.1f,max_transcode_us=%lld,"
    "max_input_age_ms=%.2f,max_output_age_ms=%.2f,source_gap_ms=%.2f,"
    "max_input_queue_packets=%lld,max_output_queue_ms=%.2f\n",
    scenario.name,
    metrics.input_accepted.load(), metrics.input_dropped_capacity.load(),
    metrics.input_dropped_age.load(), metrics.ffmpeg_calls.load(),
    metrics.output_produced.load(), metrics.output_dropped_capacity.load(),
    metrics.output_dropped_age.load(), metrics.output_delivered.load(),
    decodedFrames, metrics.recovery_frames.load(), metrics.lost_input_us.load() / 1000.0,
    metrics.lost_output_us.load() / 1000.0,
    metrics.internal_pcm_tail_us.load() / 1000.0,
    metrics.ffmpeg_calls.load() > 0
      ? static_cast<double>(metrics.total_transcode_us.load()) /
          metrics.ffmpeg_calls.load() : 0.0,
    static_cast<long long>(metrics.max_transcode_us.load()),
    metrics.max_input_age_us.load() / 1000.0,
    metrics.max_output_age_us.load() / 1000.0,
    metrics.source_gap_us.load() / 1000.0,
    static_cast<long long>(metrics.max_input_queue_packets.load()),
    metrics.max_output_queue_us.load() / 1000.0);

  Check(metrics.max_input_queue_packets.load() <= kInputCapacityPackets,
    "input queue stayed within its independent five-packet bound");
  Check(metrics.max_output_queue_us.load() <= kMaxAgeUs,
    "produced-output queue stayed within its independent 100 ms bound");
  return delivered;
}

} // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);
  const Fixture fixture = MakeFixture(kPacketCount);
  RunScenario(fixture, Scenario{"real_threads_normal", 0, 0, 0});
  RunScenario(fixture, Scenario{"worker_overload_drops_pending_opus", kPacketCount, 35, 0});
  RunScenario(fixture, Scenario{"consumer_overload_drops_produced_eac3", 0, 0, 55});
  RunScenario(fixture, Scenario{"transient_worker_overload_then_recovery", 30, 35, 0});
  std::puts("PASS: real producer/FFmpeg-worker/consumer threads, production Opus->E-AC-3 codecs, independent input/output discard budgets and worker-only codec ownership");
  return 0;
}
