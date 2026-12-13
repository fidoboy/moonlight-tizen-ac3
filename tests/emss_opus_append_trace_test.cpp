#include "Limelight.h"
#include "opus_dolby_transcoder.hpp"

#include <opus_multistream.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace {
constexpr int kRate = 48000;
constexpr int kFrameSamples = 960;
constexpr int kPacketCount = 24;

void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

void WriteU32(std::ofstream& output, uint32_t value) {
  const unsigned char bytes[4] = {
    static_cast<unsigned char>(value),
    static_cast<unsigned char>(value >> 8),
    static_cast<unsigned char>(value >> 16),
    static_cast<unsigned char>(value >> 24)
  };
  output.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

void WriteU64(std::ofstream& output, uint64_t value) {
  WriteU32(output, static_cast<uint32_t>(value));
  WriteU32(output, static_cast<uint32_t>(value >> 32));
}
}

int main(int argc, char** argv) {
  Check(argc == 2, "usage: emss_opus_append_trace_test output.trace");
  OPUS_MULTISTREAM_CONFIGURATION config{};
  config.sampleRate = kRate;
  config.channelCount = 6;
  config.streams = 6;
  config.coupledStreams = 0;
  config.samplesPerFrame = kFrameSamples;
  for (int channel = 0; channel < config.channelCount; ++channel) {
    config.mapping[channel] = static_cast<unsigned char>(channel);
  }

  int opusError = OPUS_OK;
  OpusMSEncoder* opusEncoder = opus_multistream_encoder_create(
    kRate, config.channelCount, config.streams, config.coupledStreams,
    config.mapping, OPUS_APPLICATION_AUDIO, &opusError);
  Check(opusEncoder != nullptr && opusError == OPUS_OK,
    "create deterministic Opus fixture encoder");

  std::vector<float> pcm(static_cast<size_t>(kFrameSamples) * config.channelCount);
  std::vector<unsigned char> opusPacket(8192);
  std::vector<std::vector<uint8_t>> fixture;
  fixture.reserve(kPacketCount);
  for (int frame = 0; frame < kPacketCount; ++frame) {
    for (int sample = 0; sample < kFrameSamples; ++sample) {
      for (int channel = 0; channel < config.channelCount; ++channel) {
        const double frequency = 180.0 + channel * 73.0;
        const double phase = (frame * kFrameSamples + sample) * frequency *
          6.283185307179586 / kRate;
        pcm[static_cast<size_t>(sample) * config.channelCount + channel] =
          static_cast<float>(0.12 * std::sin(phase));
      }
    }
    const int size = opus_multistream_encode_float(
      opusEncoder, pcm.data(), kFrameSamples, opusPacket.data(),
      static_cast<opus_int32>(opusPacket.size()));
    Check(size > 0, "encode deterministic Opus fixture packet");
    fixture.emplace_back(opusPacket.begin(), opusPacket.begin() + size);
  }
  opus_multistream_encoder_destroy(opusEncoder);

  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&config, 6, false, true),
    "initialize baseline EMSS Opus-to-E-AC-3 transcoder");
  transcoder.SetUpmixEnabled(false);
  const int frameSamples = transcoder.GetOutputFrameSamples();
  Check(frameSamples > 0, "E-AC-3 encoder returned invalid frame size");

  std::ofstream trace(argv[1], std::ios::binary | std::ios::trunc);
  Check(trace.good(), "open AppendPacket trace output");
  trace.write("EMSSAPP1", 8);
  WriteU32(trace, static_cast<uint32_t>(kRate));
  WriteU32(trace, static_cast<uint32_t>(frameSamples));
  uint64_t ptsSamples = 0;
  uint32_t packetCount = 0;

  for (const auto& packet : fixture) {
    std::vector<std::vector<uint8_t>> encoded;
    Check(transcoder.Transcode(packet.data(), static_cast<int>(packet.size()),
      encoded, false), "transcode Opus fixture packet");
    for (const auto& accessUnit : encoded) {
      // These fields are the exact timing and payload arguments used to build
      // the ElementaryMediaPacket passed to AppendPacket() by the direct route.
      WriteU64(trace, ptsSamples);
      WriteU32(trace, static_cast<uint32_t>(frameSamples));
      WriteU32(trace, static_cast<uint32_t>(accessUnit.size()));
      trace.write(reinterpret_cast<const char*>(accessUnit.data()),
        static_cast<std::streamsize>(accessUnit.size()));
      Check(trace.good(), "write AppendPacket trace record");
      ptsSamples += static_cast<uint64_t>(frameSamples);
      ++packetCount;
    }
  }

  WriteU32(trace, packetCount);
  trace.close();
  transcoder.Cleanup();
  Check(packetCount > 0, "direct EMSS route produced no E-AC-3 access units");
  std::printf("PASS: captured %u direct-route AppendPacket payloads\n", packetCount);
  return 0;
}
