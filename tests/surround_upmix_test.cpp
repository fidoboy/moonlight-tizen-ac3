// Characterization tests for the production SurroundUpmixFilter implementation.
// Build and run with scripts/test-surround-upmix.sh.
//
// This test deliberately exposes private members only in this translation unit,
// so it can observe m_PendingSamples and verify that the sink is drained without
// adding test hooks or changing production behavior.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
}

#define private public
#include "../wmp/engine/mlclient/surround_upmix.hpp"
#undef private

namespace {

constexpr int kRate = 48000;
constexpr int kWindowSize = 1024;
constexpr double kOverlap = 0.5;
constexpr int kHop = static_cast<int>(kWindowSize * (1.0 - kOverlap));
constexpr float kPi = 3.14159265358979323846f;

struct Stats {
    uint64_t inputSamples = 0;
    uint64_t outputSamples = 0;
    int pendingBeforeFlush = 0;
    int pendingAfterFlush = 0;
    int sinkResidualFrames = 0;
    double maxAdjacentDelta = 0.0;
    double previousFrontLeft = 0.0;
    bool havePreviousFrontLeft = false;
    std::array<double, 8> channelEnergy{};
    std::array<uint64_t, 8> channelSamples{};
};

void Fail(const char* message) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
}

void Check(bool condition, const char* message) {
    if (!condition) Fail(message);
}

uint64_t LayoutMask(const char* name) {
    if (std::string(name) == "5.1-back") return AV_CH_LAYOUT_5POINT1_BACK;
    if (std::string(name) == "5.1-side") return AV_CH_LAYOUT_5POINT1;
    if (std::string(name) == "7.1") return AV_CH_LAYOUT_7POINT1;
    Fail("unknown output layout");
    return 0;
}

AVFrame* MakeFrame(int samples, uint64_t inputLayout, int sequence,
                   bool impulse = false, bool warmup = false) {
    AVFrame* frame = av_frame_alloc();
    Check(frame != nullptr, "av_frame_alloc failed");
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = kRate;
    frame->nb_samples = samples;
    Check(av_channel_layout_from_mask(&frame->ch_layout, inputLayout) >= 0,
          "av_channel_layout_from_mask failed");
    Check(av_frame_get_buffer(frame, 0) >= 0, "av_frame_get_buffer failed");

    const int channels = frame->ch_layout.nb_channels;
    for (int channel = 0; channel < channels; ++channel) {
        float* dst = reinterpret_cast<float*>(frame->extended_data[channel]);
        for (int i = 0; i < samples; ++i) {
            float value = 0.0f;
            if (impulse) {
                value = (channel == 0 && sequence + i == 0) ? 1.0f : 0.0f;
            } else if (warmup) {
                // Deterministic broadband history, independent of the test signal.
                const uint32_t x = static_cast<uint32_t>((sequence + i + 1) *
                    (channel + 3) * 2654435761u);
                value = (static_cast<float>((x >> 8) & 0xffffu) / 32768.0f - 1.0f) * 0.12f;
            } else if (channel <= 1) {
                const uint32_t x = static_cast<uint32_t>((sequence + i + 1) *
                    (channel + 11) * 2246822519u);
                const float noise =
                    (static_cast<float>((x >> 8) & 0xffffu) / 32768.0f - 1.0f) * 0.12f;
                const double t = static_cast<double>(sequence + i) / kRate;
                const double f = channel == 0 ? 431.0 : 733.0;
                value = noise + static_cast<float>(
                    0.025 * std::sin(2.0 * kPi * f * t));
            }
            dst[i] = value;
        }
    }
    return frame;
}

void AccumulateOutput(Stats& stats, AVFrame* frame, int validSamples,
                      std::vector<float>* frontLeftCapture = nullptr) {
    const int channels = frame->ch_layout.nb_channels;
    const int fl = av_channel_layout_index_from_channel(
        &frame->ch_layout, AV_CHAN_FRONT_LEFT);
    Check(fl >= 0 && channels <= 8, "unexpected output channel layout");

    for (int channel = 0; channel < channels; ++channel) {
        const float* src = reinterpret_cast<const float*>(frame->extended_data[channel]);
        for (int i = 0; i < validSamples; ++i) {
            const double sample = src[i];
            stats.channelEnergy[channel] += sample * sample;
            ++stats.channelSamples[channel];
            if (channel == fl) {
                if (stats.havePreviousFrontLeft) {
                    stats.maxAdjacentDelta = std::max(
                        stats.maxAdjacentDelta,
                        std::fabs(sample - stats.previousFrontLeft));
                }
                stats.previousFrontLeft = sample;
                stats.havePreviousFrontLeft = true;
                if (frontLeftCapture) frontLeftCapture->push_back(src[i]);
            }
        }
    }
    stats.outputSamples += static_cast<uint64_t>(validSamples);
}

SurroundUpmixFilter::OutputCallback MakeCallback(
    Stats& stats, std::vector<float>* frontLeftCapture = nullptr) {
    return [&stats, frontLeftCapture](AVFrame* frame, int validSamples) {
        AccumulateOutput(stats, frame, validSamples, frontLeftCapture);
        return true;
    };
}

int CountSinkResidual(SurroundUpmixFilter& filter) {
    if (filter.m_Sink == nullptr) return 0;
    int count = 0;
    AVFrame* frame = av_frame_alloc();
    Check(frame != nullptr, "sink probe frame allocation failed");
    while (true) {
        const int result = av_buffersink_get_frame(filter.m_Sink, frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
        if (result < 0) {
            av_frame_free(&frame);
            Fail("av_buffersink_get_frame failed while checking residual sink data");
        }
        ++count;
        av_frame_unref(frame);
    }
    av_frame_free(&frame);
    return count;
}

void RunCycleCharacterization(const char* layoutName) {
    const uint64_t outputLayout = LayoutMask(layoutName);
    const uint64_t inputLayout = AV_CH_LAYOUT_5POINT1_BACK;
    const int packetSizes[] = {240, 120, 480};
    Stats stats;
    SurroundUpmixFilter filter;
    filter.SetOutputLayout(outputLayout);
    int inputPosition = 0;

    for (int cycle = 0; cycle < 100; ++cycle) {
        int cycleSinkResidualFrames = 0;
        for (int packet : packetSizes) {
            AVFrame* input = MakeFrame(packet, inputLayout, inputPosition);
            Check(filter.Process(input, MakeCallback(stats)),
                  "Process failed during 100-cycle characterization");
            inputPosition += packet;
            stats.inputSamples += static_cast<uint64_t>(packet);
            av_frame_free(&input);
            cycleSinkResidualFrames += CountSinkResidual(filter);
        }

        stats.pendingBeforeFlush = filter.m_PendingSamples;
        stats.sinkResidualFrames += cycleSinkResidualFrames;
        Check(filter.Flush(MakeCallback(stats)),
              "Flush failed during 100-cycle characterization");
        stats.pendingAfterFlush = filter.m_PendingSamples;
        Check(filter.m_Sink == nullptr, "Flush did not release the sink");
        Check(filter.m_Graph == nullptr, "Flush did not release the graph");
        std::printf("  cycle=%d pending-before-flush=%d pending-after-flush=%d "
                    "sink-residual-frames=%d\n",
                    cycle + 1, stats.pendingBeforeFlush, stats.pendingAfterFlush,
                    cycleSinkResidualFrames);

        // A disabled interval is represented by bypassing the filter entirely.
        // Include its front-left samples in the continuity trace.
        AVFrame* bypass = MakeFrame(240, inputLayout, inputPosition);
        const int fl = av_channel_layout_index_from_channel(
            &bypass->ch_layout, AV_CHAN_FRONT_LEFT);
        const float* samples = reinterpret_cast<const float*>(bypass->extended_data[fl]);
        for (int i = 0; i < bypass->nb_samples; ++i) {
            const double sample = samples[i];
            if (stats.havePreviousFrontLeft) {
                stats.maxAdjacentDelta = std::max(
                    stats.maxAdjacentDelta,
                    std::fabs(sample - stats.previousFrontLeft));
            }
            stats.previousFrontLeft = sample;
            stats.havePreviousFrontLeft = true;
        }
        inputPosition += bypass->nb_samples;
        av_frame_free(&bypass);
    }

    std::printf(
        "CYCLES %s: input=%llu output=%llu pending-before-last-flush=%d "
        "pending-after-last-flush=%d sink-residual-frames=%d "
        "max-FL-adjacent-delta=%g\n",
        layoutName,
        static_cast<unsigned long long>(stats.inputSamples),
        static_cast<unsigned long long>(stats.outputSamples),
        stats.pendingBeforeFlush, stats.pendingAfterFlush,
        stats.sinkResidualFrames, stats.maxAdjacentDelta);

    for (size_t channel = 0; channel < stats.channelSamples.size(); ++channel) {
        if (stats.channelSamples[channel] == 0) continue;
        const double rms = std::sqrt(stats.channelEnergy[channel] /
            static_cast<double>(stats.channelSamples[channel]));
        std::printf("  output-channel[%zu] rms=%g samples=%llu\n", channel, rms,
            static_cast<unsigned long long>(stats.channelSamples[channel]));
    }
    // Count, continuity and channel-energy are characterization metrics here.
    // They are intentionally reported rather than used as pass/fail criteria.
}

std::vector<float> RunImpulse() {
    Stats stats;
    std::vector<float> capture;
    SurroundUpmixFilter filter;
    filter.SetOutputLayout(AV_CH_LAYOUT_5POINT1);
    AVFrame* first = MakeFrame(kHop * 2, AV_CH_LAYOUT_5POINT1, 0, true);
    Check(filter.Process(first, MakeCallback(stats, &capture)),
          "Process failed in impulse latency test");
    av_frame_free(&first);
    Check(filter.Flush(MakeCallback(stats, &capture)),
          "Flush failed in impulse latency test");
    return capture;
}

void TestLatency() {
    const std::vector<float> output = RunImpulse();
    Check(!output.empty(), "impulse test produced no output");

    size_t peakIndex = 0;
    float peak = 0.0f;
    for (size_t i = 0; i < output.size(); ++i) {
        const float magnitude = std::fabs(output[i]);
        if (magnitude > peak) {
            peak = magnitude;
            peakIndex = i;
        }
    }
    std::printf("LATENCY: FL impulse peak index=%zu samples (%.3f ms), peak=%g; "
                "hop=%d derived from window=%d overlap=%.2f\n",
        peakIndex, 1000.0 * static_cast<double>(peakIndex) / kRate, peak,
        kHop, kWindowSize, kOverlap);
    Check(peak > 0.0f, "impulse did not reach the front-left output");
    Check(peakIndex == kHop, "surround filter impulse latency changed from 512 samples");
}

std::vector<std::vector<float>> RunBlocks(bool prewarm, uint64_t outputLayout,
                                          bool warmupSignal) {
    Stats stats;
    std::vector<std::vector<float>> blocks;
    SurroundUpmixFilter filter;
    filter.SetOutputLayout(outputLayout);

    auto feed = [&](int position, bool isWarmup) {
        std::vector<float> block;
        AVFrame* input = MakeFrame(kHop, AV_CH_LAYOUT_5POINT1,
                                   position, false, isWarmup);
        Check(filter.Process(input, MakeCallback(stats, &block)),
              "Process failed in convergence test");
        av_frame_free(&input);
        blocks.push_back(std::move(block));
    };

    if (prewarm) {
        for (int i = 0; i < 3; ++i) feed(i * kHop, warmupSignal);
        blocks.clear();
    }
    for (int i = 0; i < 3; ++i) feed(i * kHop, false);
    Check(filter.Flush(MakeCallback(stats)), "Flush failed in convergence test");
    return blocks;
}

double DifferenceDbfs(const std::vector<float>& a, const std::vector<float>& b) {
    const size_t count = std::min(a.size(), b.size());
    if (count == 0) return std::numeric_limits<double>::infinity();
    long double energy = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const long double d = static_cast<long double>(a[i]) - b[i];
        energy += d * d;
    }
    const double rms = std::sqrt(static_cast<double>(energy / count));
    return rms > 0.0 ? 20.0 * std::log10(rms) :
        -std::numeric_limits<double>::infinity();
}

void TestConvergence(const char* layoutName) {
    const uint64_t layout = LayoutMask(layoutName);
    const auto fresh = RunBlocks(false, layout, false);
    const auto warmed = RunBlocks(true, layout, true);
    Check(fresh.size() >= 3 && warmed.size() >= 3,
          "convergence test did not produce three complete hops");

    double hop3Dbfs = std::numeric_limits<double>::infinity();
    for (size_t hop = 0; hop < 3; ++hop) {
        Check(fresh[hop].size() == static_cast<size_t>(kHop) &&
              warmed[hop].size() == static_cast<size_t>(kHop),
              "convergence test did not receive a complete 512-sample output hop");
        const double dbfs = DifferenceDbfs(fresh[hop], warmed[hop]);
        std::printf("CONVERGENCE %s hop%zu: difference=%g dBFS\n",
                    layoutName, hop + 1, dbfs);
        if (hop == 2) hop3Dbfs = dbfs;
    }
    Check(hop3Dbfs <= -60.0,
          "surround filter convergence no longer reaches -60 dBFS by hop 3");
}

} // namespace

int main() {
    av_log_set_level(AV_LOG_ERROR);

    RunCycleCharacterization("5.1-back");
    RunCycleCharacterization("5.1-side");
    RunCycleCharacterization("7.1");

    TestLatency();
    TestConvergence("5.1-back");
    TestConvergence("5.1-side");
    TestConvergence("7.1");

    std::puts("PASS: latency and convergence reference checks");
    return 0;
}
