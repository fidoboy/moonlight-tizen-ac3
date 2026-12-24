#ifndef __STDC_CONSTANT_MACROS
#define __STDC_CONSTANT_MACROS
#endif
#include "../wmp/engine/mlclient/surround_upmix.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
constexpr int kSampleRate = 48000;
constexpr int kChannels = 6;
constexpr int kFrameSamples = 960;
constexpr int kFrameCount = 200;
constexpr double kFrequencyHz = 440.0;
constexpr double kAmplitude = 0.25;
constexpr double kPi = 3.14159265358979323846;
constexpr double kRightPhase = kPi / 2.0;
constexpr double kMinimumToneAmplitude = 0.0001;

struct ChannelStats {
  std::vector<float> samples;
  double peak = 0.0;
  double sumSquares = 0.0;
  size_t nonZero = 0;
};

void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

double MeasureTone(const std::vector<float>& samples) {
  if (samples.empty()) return 0.0;
  double inPhase = 0.0;
  double quadrature = 0.0;
  for (size_t i = 0; i < samples.size(); ++i) {
    const double phase = 2.0 * kPi * kFrequencyHz *
      static_cast<double>(i) / kSampleRate;
    inPhase += samples[i] * std::cos(phase);
    quadrature += samples[i] * std::sin(phase);
  }
  return 2.0 * std::hypot(inPhase, quadrature) /
    static_cast<double>(samples.size());
}

void Capture(AVFrame* frame, int validSamples,
             std::array<ChannelStats, kChannels>& stats) {
  Check(frame != nullptr, "filter returned a null frame");
  Check(frame->format == AV_SAMPLE_FMT_FLTP, "filter output is not FLTP");
  Check(frame->ch_layout.nb_channels == kChannels,
        "filter output does not contain six channels");
  Check(validSamples > 0 && validSamples <= frame->nb_samples,
        "filter returned an invalid sample count");

  for (int channel = 0; channel < kChannels; ++channel) {
    const float* plane = reinterpret_cast<const float*>(
      frame->extended_data[channel]);
    ChannelStats& channelStats = stats[static_cast<size_t>(channel)];
    for (int i = 0; i < validSamples; ++i) {
      const double value = plane[i];
      channelStats.samples.push_back(static_cast<float>(value));
      channelStats.peak = std::max(channelStats.peak, std::abs(value));
      channelStats.sumSquares += value * value;
      if (value != 0.0) ++channelStats.nonZero;
    }
  }
}

} // namespace

int main() {
  AVFrame* input = av_frame_alloc();
  Check(input != nullptr, "input frame allocation failed");
  input->format = AV_SAMPLE_FMT_FLTP;
  input->sample_rate = kSampleRate;
  input->nb_samples = kFrameSamples;
  Check(av_channel_layout_from_mask(
    &input->ch_layout, AV_CH_LAYOUT_5POINT1_BACK) >= 0,
    "5.1-back input layout creation failed");
  Check(av_frame_get_buffer(input, 0) >= 0,
    "input audio buffer allocation failed");

  SurroundUpmixFilter filter;
  filter.SetOutputLayout(AV_CH_LAYOUT_5POINT1_BACK);
  std::array<ChannelStats, kChannels> stats;
  int64_t absoluteSample = 0;

  auto capture = [&](AVFrame* frame, int samples) {
    Capture(frame, samples, stats);
    return true;
  };

  for (int frameIndex = 0; frameIndex < kFrameCount; ++frameIndex) {
    Check(av_frame_make_writable(input) >= 0,
      "input frame is not writable");
    for (int sample = 0; sample < kFrameSamples; ++sample) {
      const double phase = 2.0 * kPi * kFrequencyHz *
        static_cast<double>(absoluteSample + sample) / kSampleRate;
      reinterpret_cast<float*>(input->extended_data[0])[sample] =
        static_cast<float>(kAmplitude * std::sin(phase));
      reinterpret_cast<float*>(input->extended_data[1])[sample] =
        static_cast<float>(kAmplitude * std::sin(phase + kRightPhase));
      for (int channel = 2; channel < kChannels; ++channel) {
        reinterpret_cast<float*>(input->extended_data[channel])[sample] = 0.0f;
      }
    }
    absoluteSample += kFrameSamples;
    Check(filter.Process(input, capture), "SurroundUpmixFilter::Process failed");
  }

  Check(filter.Flush(capture), "SurroundUpmixFilter::Flush failed");
  Check(filter.IsActive() == false, "filter did not release its graph on flush");
  av_frame_free(&input);

  const std::array<const char*, kChannels> names = {
    "FL", "FR", "FC", "LFE", "BL", "BR"
  };
  bool allFiveMainChannelsHaveTone = true;
  std::printf("Input: 5.1 BACK, FL=440 Hz, FR=440 Hz with +90 degree phase, "
              "FC/LFE/BL/BR=silence; %.2f seconds\n",
              static_cast<double>(kFrameCount * kFrameSamples) / kSampleRate);
  std::printf("Output channel | samples | non-zero | peak | RMS | 440-Hz amplitude\n");

  for (int channel = 0; channel < kChannels; ++channel) {
    const ChannelStats& value = stats[static_cast<size_t>(channel)];
    const double rms = value.samples.empty() ? 0.0 :
      std::sqrt(value.sumSquares / static_cast<double>(value.samples.size()));
    const double tone = MeasureTone(value.samples);
    std::printf("%-14s | %7zu | %8zu | %.7f | %.7f | %.7f\n",
      names[static_cast<size_t>(channel)], value.samples.size(),
      value.nonZero, value.peak, rms, tone);

    if (channel != 3 && tone < kMinimumToneAmplitude) {
      allFiveMainChannelsHaveTone = false;
    }
  }

  Check(allFiveMainChannelsHaveTone,
    "one or more main 5.1 channels did not contain the 440-Hz test tone");
  std::puts("PASS: the 440-Hz tone is present in FL, FR, FC, BL and BR.");
  return 0;
}
