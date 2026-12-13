#include "moonlight_wasm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <mutex>
#include <string>

#include "audio_input_queue.hpp"

#include <emscripten.h>

#include "samsung/wasm/elementary_media_packet.h"
#include "dolby_decoder.hpp"
#include "opus_dolby_transcoder.hpp"

using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;
using TimeStamp = samsung::wasm::Seconds;

#define MAX_CHANNEL_COUNT 8
#define FRAME_SIZE 240

static constexpr TimeStamp kAudioBufferMargin = 100ms;

// Number of decoded frames kept in the Web Audio slot pool. Frames are handed to the main
// thread by pointer, so a slot must stay untouched long enough for the scheduler to read it.
// The pool covers well over a second of audio, because a slot that is overwritten before the
// main thread got to it is played as the audio of a later frame rather than being skipped.
static constexpr int kAudioSlotCount = 128;

// Largest number of samples per channel the Web Audio slot pool can hold. The RTSP negotiation
// never asks for more than 10 ms of audio per packet, which is 480 samples at 48 kHz. This is
// also the distance between the channels of a frame, as the samples are stored per channel.
static constexpr size_t kAudioSlotStride = 480;

// Largest decoded frame the Web Audio slot pool can hold, over all of the possible channels
static constexpr size_t kAudioSlotElements = kAudioSlotStride * MAX_CHANNEL_COUNT;

// Jitter buffer target used by the Web Audio backend when the user has not selected one
static constexpr int kDefaultAudioJitterMs = 100;
static constexpr TimeStamp kDolbyFrameDuration = 32ms;

static std::vector<opus_int16> s_DecodeBuffer;

static DolbySoftwareDecoder s_DolbyDecoder;
static OpusDolbyTranscoder s_OpusDolbyTranscoder;
static std::vector<std::vector<uint8_t>> s_EncodedDolbyPackets;
static int s_OpusDolbyTranscodeErrors = 0;
static std::vector<int16_t> s_DolbyPcm;
static bool s_DolbyDecoderInitialized = false;
static bool s_OpusPcmDecoderInitialized = false;
static bool s_DolbyDecoderInitializationFailed = false;
static int s_DolbyDecodeErrors = 0;

// Audio backend rendering the stream, latched when the audio stream is initialized so that
// the decoding callbacks cannot observe a backend change made while a stream is running
static AudioBackend s_AudioBackend = AudioBackend::Emss;

static emss_audio::AudioInputQueue s_AudioInputQueue;
static emss_audio::RequestToken s_UpmixRequest;
static std::mutex s_AudioControlMutex;
static std::condition_variable s_AudioControlChanged;
// Serialize callback routing with transitions between direct and queued processing.
static std::mutex s_AudioRouteMutex;
static std::mutex s_AudioCoordinatorLifecycleMutex;
static emss_audio::AudioRouteGate s_AudioRouteGate;
static std::mutex s_DirectCallbacksMutex;
static std::condition_variable s_DirectCallbacksChanged;
static pthread_t s_AudioControlThread{0};
static pthread_t s_AudioWorkerThread{0};
static bool s_AudioControlThreadStarted = false;
static bool s_AudioWorkerThreadStarted = false;
static bool s_AudioControlStop = false;
static bool s_AudioCommandPending = false;
static bool s_AudioRequestedEnabled = false;
static std::atomic<bool> s_AudioCoordinatorReady{false};
static std::atomic<bool> s_UpmixPreviousEnabled{false};

static constexpr size_t kAudioMetricHistorySize = 256;
static std::array<std::atomic<uint64_t>, kAudioMetricHistorySize> s_WorkerDurationHistory{};
static std::array<std::atomic<uint64_t>, kAudioMetricHistorySize> s_AppendDurationHistory{};
static std::atomic<uint64_t> s_WorkerDurationSamples{0};
static std::atomic<uint64_t> s_AppendDurationSamples{0};
static std::atomic<uint64_t> s_WorkerMaximumUs{0};
static std::atomic<uint64_t> s_AppendMaximumUs{0};
static std::atomic<uint64_t> s_AppendFailures{0};
static std::atomic<uint64_t> s_AudioCallbackEntries{0};
static std::atomic<uint64_t> s_AudioPacketsReceived{0};
static std::atomic<uint64_t> s_AudioDirectPackets{0};
static std::atomic<uint64_t> s_AudioQueuedPackets{0};
static std::atomic<uint64_t> s_AudioQueueDrops{0};
static std::atomic<uint64_t> s_AudioStaleSessionDrops{0};
static std::atomic<uint64_t> s_AudioNotStartedDrops{0};
static std::atomic<uint64_t> s_AudioDisabledDrops{0};
static std::atomic<uint64_t> s_AudioInvalidPackets{0};
static std::atomic<uint64_t> s_AudioSyncDrops{0};
static std::atomic<uint64_t> s_AudioSessionStateDrops{0};
static std::atomic<uint64_t> s_AudioDecodeFailures{0};
static std::atomic<uint64_t> s_AudioNoOutputFrames{0};

static void* AudioWorkerThreadFunc(void* context);
static void* AudioControlThreadFunc(void* context);
static void StopAudioCoordinator();
static bool StartAudioCoordinator();

static void UpdateMaximum(std::atomic<uint64_t>& maximum, uint64_t value) {
  uint64_t previous = maximum.load(std::memory_order_relaxed);
  while (previous < value &&
         !maximum.compare_exchange_weak(previous, value,
           std::memory_order_relaxed, std::memory_order_relaxed)) {}
}

static void RecordAppendDuration(uint64_t durationUs, bool accepted) {
  const uint64_t index = s_AppendDurationSamples.fetch_add(1, std::memory_order_relaxed);
  s_AppendDurationHistory[index % kAudioMetricHistorySize].store(
    durationUs, std::memory_order_relaxed);
  UpdateMaximum(s_AppendMaximumUs, durationUs);
  if (!accepted) s_AppendFailures.fetch_add(1, std::memory_order_relaxed);
}

static bool AppendAudioPacket(samsung::wasm::ElementaryMediaTrack* track,
  const samsung::wasm::ElementaryMediaPacket& packet) {
  const auto start = std::chrono::steady_clock::now();
  const auto appendResult = track->AppendPacket(packet);
  const bool accepted = static_cast<bool>(appendResult);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  RecordAppendDuration(static_cast<uint64_t>(
    std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()), accepted);
  return accepted;
}


void AudDecSetSurroundUpmixEnabled(bool enabled) {
  if (g_Instance == nullptr || s_AudioBackend != AudioBackend::Emss) {
    return;
  }

  if (g_Instance->IsOpusToDolbyTranscodeEnabled()) {
    s_OpusDolbyTranscoder.SetUpmixEnabled(enabled);
    return;
  }

  if (g_Instance->IsDolbySoftwareDecodeEnabled() ||
      s_DolbyDecoderInitialized || s_OpusPcmDecoderInitialized) {
    s_DolbyDecoder.SetUpmixEnabled(enabled);
  }
}

static TimeStamp s_frameDuration;
static TimeStamp s_pktPts;
static TimeStamp s_estimatedAudioEnd;

static size_t s_samplesPerFrame;
static size_t s_channelCount;
static int s_sampleRate;

static std::chrono::time_point<std::chrono::steady_clock> s_firstAppend;

static bool s_hasFirstFrame = false;
static bool s_AudioSyncEnabled = false;

// Rotating pool of decoded frames for the Web Audio backend. This is statically allocated
// because the scheduler on the main thread reads a slot asynchronously, so the memory must
// stay valid for the lifetime of the application rather than that of a streaming session.
//
// The samples are stored per channel and already scaled to the -1.0 to 1.0 range that the Web
// Audio API expects, so the main thread only has to copy them into an audio buffer. Converting
// them here keeps that work on the audio thread, which is the one thread that Game Mode does
// not load with the video packets that are submitted to the elementary media pipeline.
static float s_AudioSlots[kAudioSlotCount][kAudioSlotElements];
static int s_AudioSlotIndex = 0;

// Interleaved samples of the frame that is being decoded, before it is split per channel
static opus_int16 s_AudioPcm[kAudioSlotElements];

// Index of the next frame handed to the scheduler, which reports the frames that never made
// it to the main thread as gaps in its statistics
static int s_AudioSequence = 0;

// Frames the Opus decoder rejected since the last time it was reported
static int s_AudioDecodeErrors = 0;

static inline TimeStamp FrameDuration(double samplesPerFrame, double sampleRate) {
  // Calculate the duration of a frame based on the number of samples per frame and the sample rate
  return TimeStamp(samplesPerFrame / sampleRate);
}

static bool InitializeDolbySoftwareDecoder(int audioConfiguration,
  const std::string& dolbyChannelLayout, bool audioSyncEnabled) {
  if (s_DolbyDecoderInitialized) {
    return true;
  }
  if (s_DolbyDecoderInitializationFailed || g_Instance == nullptr ||
      s_AudioBackend != AudioBackend::Emss) {
    return false;
  }

  s_channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(audioConfiguration);
  if (!LiIsEac3AudioNegotiated() && s_channelCount == 8) {
    s_channelCount = 6;
  }
  s_sampleRate = 48000;
  s_frameDuration = kDolbyFrameDuration;

  const bool useBackSurround = dolbyChannelLayout != "Normal";
  if (!s_DolbyDecoder.Initialize(
        LiIsEac3AudioNegotiated(), static_cast<int>(s_channelCount), useBackSurround)) {
    s_DolbyDecoderInitializationFailed = true;
    MoonlightInstance::ClLogMessage("Failed to initialize FFmpeg %s software decoder\n",
      LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3");
    return false;
  }

  s_DolbyDecoderInitialized = true;
  s_DolbyPcm.clear();
  s_DolbyDecodeErrors = 0;
  s_estimatedAudioEnd = 0s;
  s_hasFirstFrame = false;
  s_AudioSyncEnabled = audioSyncEnabled;
  MoonlightInstance::ClLogMessage("Initialized FFmpeg %s software decoder (%d output channels, 48 kHz PCM)\n",
    LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3", static_cast<int>(s_channelCount));
  return true;
}

static void DecodeAndAppendPacket(samsung::wasm::ElementaryMediaTrack* track, samsung::wasm::SessionId session_id,
  OpusMSDecoder* decoder, const unsigned char* sampleData, int sampleLength) {
  int decodeLen;
  
  // Decode the incoming audio packet using Opus decoder
  decodeLen = opus_multistream_decode(
    decoder, sampleData, sampleLength,
    s_DecodeBuffer.data(), s_samplesPerFrame, 0
  );

  // Check if audio decoding failed
  if (decodeLen <= 0) {
    // Reset the buffer contents to zero when decoding fails
    s_DecodeBuffer.assign(s_DecodeBuffer.size(), 0);
    return;
  }

  // Calculate desired buffer size in bytes for decoded audio data
  size_t s_desiredBufferSize = sizeof(opus_int16) * decodeLen * s_channelCount;

  // Create an ElementaryMediaPacket and start decoding with the decoded audio data
  samsung::wasm::ElementaryMediaPacket pkt {
    s_pktPts, // presentation timestamp
    s_pktPts, // decoding timestamp
    s_frameDuration, // packet duration
    true, // bool value indicating if packet is a keyframe
    s_desiredBufferSize, // packet size
    s_DecodeBuffer.data(), // pointer to packet payload
    0, 0, 0, 1, // packet of width, height, framerate numerator and framerate denominator
    session_id // session identifier
  };

  // Attempt to append the packet to the audio track for rendering
  if (AppendAudioPacket(track, pkt)) {
    // If successful, update the presentation timestamp for the next packet
    s_pktPts += s_frameDuration;
  } else {
    MoonlightInstance::ClLogMessage("Append audio packet failed\n");
  }

  // Resize decode buffer if it's smaller than the desired size
  if (s_desiredBufferSize > s_DecodeBuffer.size()) {
    s_DecodeBuffer.resize(s_desiredBufferSize);
  }
}

static bool s_LoggedFirstOpusPassthroughPacket = false;

static void AppendOpusPassthroughPacket(samsung::wasm::ElementaryMediaTrack* track,
  samsung::wasm::SessionId session_id, const unsigned char* sampleData, int sampleLength) {
  samsung::wasm::ElementaryMediaPacket pkt {
    s_pktPts,
    s_pktPts,
    s_frameDuration,
    true,
    static_cast<size_t>(sampleLength),
    const_cast<unsigned char*>(sampleData),
    0, 0, 0, 1,
    session_id
  };

  if (AppendAudioPacket(track, pkt)) {
    s_pktPts += s_frameDuration;
    if (!s_LoggedFirstOpusPassthroughPacket) {
      MoonlightInstance::ClLogMessage("Opus passthrough: first compressed packet accepted by EMSS\n");
      s_LoggedFirstOpusPassthroughPacket = true;
    }
  } else {
    MoonlightInstance::ClLogMessage("Opus passthrough: EMSS rejected an audio packet\n");
  }
}

static void DecodeAndScheduleFrame(OpusMSDecoder* decoder, const unsigned char* sampleData, int sampleLength) {
  // Check if the Opus decoder failed to be created for this streaming session
  if (!decoder) {
    return;
  }

  // Decode the incoming audio packet using Opus decoder. The whole slot is offered to the
  // decoder rather than the negotiated frame size, so a packet that carries more audio than
  // the RTSP negotiation announced is still decoded instead of being rejected.
  int decodeLen = opus_multistream_decode(
    decoder, sampleData, sampleLength,
    s_AudioPcm, kAudioSlotStride, 0
  );

  // Check if audio decoding failed
  if (decodeLen <= 0) {
    // Report the rejected packets in batches, as logging every one of them from the audio
    // thread would cost more time than decoding them
    if (++s_AudioDecodeErrors % 100 == 1) {
      MoonlightInstance::ClLogMessage("The Opus decoder rejected %d audio packets, last with error %d\n",
        s_AudioDecodeErrors, decodeLen);
    }
    return;
  }

  // Take the next slot of the pool so the scheduler still has time to read the previous ones
  float* slot = s_AudioSlots[s_AudioSlotIndex];

  // Split the interleaved samples per channel and scale them to the -1.0 to 1.0 range that
  // the Web Audio API expects, so the main thread only has to copy them out of the heap
  for (size_t channel = 0; channel < s_channelCount; channel++) {
    float* output = slot + channel * kAudioSlotStride;
    for (int sample = 0; sample < decodeLen; sample++) {
      output[sample] = s_AudioPcm[sample * s_channelCount + channel] / 32768.0f;
    }
  }

  // Advance to the next slot only once a frame was written, so a failed decode does not
  // consume the protection window that the already scheduled frames rely on
  s_AudioSlotIndex = (s_AudioSlotIndex + 1) % kAudioSlotCount;

  // Number this frame so the scheduler can report the ones that never reached the main thread
  int sequence = s_AudioSequence++;

  // Hand the decoded samples to the audio scheduler running on the main thread. This is
  // asynchronous, so the audio thread is never blocked waiting on the browser event loop.
  MAIN_THREAD_ASYNC_EM_ASM({
    if (typeof window['_audReceiveFrame'] === 'function') {
      window['_audReceiveFrame']($0, $1, $2, $3, $4, $5);
    }
  }, (int)(size_t)slot, decodeLen, (int)s_channelCount, s_sampleRate,
     (int)kAudioSlotStride, sequence);
}

int MoonlightInstance::AudDecInit(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int arFlags) {
  int rc;

  ClLogMessage("MoonlightInstance::AudDecInit\n");

  g_Instance->m_SurroundUpmixEnabled.store(false, std::memory_order_release);
  g_Instance->m_OpusSoftwareDecode.store(false, std::memory_order_release);

  // Latch the audio backend selected for this streaming session
  s_AudioBackend = g_Instance->m_AudioBackend;
  // Reset a queue stopped by the previous session before admitting this
  // session's direct callbacks. The route lock excludes queued callbacks.
  {
    std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
    if (!s_AudioInputQueue.Reset()) {
      ClLogMessage("Unable to reset the EMSS audio input route for this session\n");
      return -1;
    }
    s_AudioRouteGate.DisableQueueRoute();
  }
  // Skip creating the Opus decoder when the audio output is disabled, as every audio packet is discarded
  if (s_AudioBackend == AudioBackend::Disabled) {
    ClLogMessage("Audio output is disabled, so the audio stream will be discarded\n");
    g_Instance->m_StatsLayoutAudioReady.store(true, std::memory_order_release);
    g_Instance->TryPublishPerformanceStatsLayout();
    return 0;
  }

  // Initialize packet timestamp and per-session audio bitrate counters.
  s_pktPts = 0s;
  g_Instance->m_AudioBytesReceived.store(0, std::memory_order_relaxed);
  g_Instance->m_AudioBytesOutput.store(0, std::memory_order_relaxed);

  if (g_Instance->m_OpusToDolbyTranscode.load() &&
      s_AudioBackend == AudioBackend::Emss) {
    const int requestedOutputChannels =
      CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(g_Instance->m_AudioConfig);
    // E-AC-3 is limited to 5.1. Keep the Opus decoder's input channel count
    // independent so an unexpected 7.1 stream can still be decoded and downmixed.
    const int outputChannels = kOpusDolbyTranscodeEac3 && requestedOutputChannels == 8
      ? 6 : requestedOutputChannels;
    s_channelCount = static_cast<size_t>(outputChannels);
    s_sampleRate = 48000;
    s_samplesPerFrame = opusConfig->samplesPerFrame;
    s_frameDuration = FrameDuration(opusConfig->samplesPerFrame, opusConfig->sampleRate);
    if (!s_OpusDolbyTranscoder.Initialize(
          opusConfig, outputChannels,
          g_Instance->m_DolbyChannelLayout != "Normal", kOpusDolbyTranscodeEac3)) {
      ClLogMessage("Failed to initialize FFmpeg Opus-to-%s transcoder (%d channels)\n",
        kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3", outputChannels);
      return -1;
    }
    s_OpusDolbyTranscodeErrors = 0;
    s_estimatedAudioEnd = 0s;
    s_hasFirstFrame = false;
    s_AudioSyncEnabled = g_Instance->m_AudioSyncEnabled;
    const int outputFrameSamples = s_OpusDolbyTranscoder.GetOutputFrameSamples();
    if (outputFrameSamples <= 0) {
      ClLogMessage("FFmpeg %s encoder reported an invalid frame size\n",
        kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3");
      s_OpusDolbyTranscoder.Cleanup();
      return -1;
    }
    const double inputPacketDurationMs =
      1000.0 * opusConfig->samplesPerFrame / opusConfig->sampleRate;
    const double outputFrameDurationMs =
      1000.0 * outputFrameSamples / s_sampleRate;
    ClLogMessage("Initialized FFmpeg Opus decoder (%d input channels) + %s encoder "
      "(%d output channels, 48 kHz); Opus input: %d samples / %.2f ms, "
      "Dolby output: %d samples / %.2f ms\n",
      opusConfig->channelCount, kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3",
      outputChannels, opusConfig->samplesPerFrame, inputPacketDurationMs,
      outputFrameSamples, outputFrameDurationMs);
    g_Instance->m_StatsLayoutAudioReady.store(true, std::memory_order_release);
    g_Instance->TryPublishPerformanceStatsLayout();
    return 0;
  }

  // Native Dolby packets do not use the Opus decoder configuration.
  // Initialize their timing here and let FFmpeg decode only when Samsung reported
  // the negotiated Dolby codec as unsupported.
  if (s_AudioBackend == AudioBackend::Emss &&
      (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated())) {
    s_DolbyDecoderInitialized = false;
    s_DolbyDecoderInitializationFailed = false;
    s_DolbyPcm.clear();
    s_DolbyDecodeErrors = 0;
    s_channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(g_Instance->m_AudioConfig);
    if (!LiIsEac3AudioNegotiated() && s_channelCount == 8) {
      s_channelCount = 6;
    }
    s_sampleRate = 48000;
    s_frameDuration = kDolbyFrameDuration;
    s_estimatedAudioEnd = 0s;
    s_hasFirstFrame = false;
    s_AudioSyncEnabled = g_Instance->m_AudioSyncEnabled;
    ClLogMessage("Initialized native Dolby audio input (%s, %d output channels); FFmpeg decode=%s\n",
      LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3",
      static_cast<int>(s_channelCount),
      g_Instance->m_DolbySoftwareDecode.load() ? "enabled" : "disabled");
    g_Instance->m_StatsLayoutAudioReady.store(true, std::memory_order_release);
    g_Instance->TryPublishPerformanceStatsLayout();
    return 0;
  }

  // Preserve the per-session Dolby decision made before the EMSS track was registered.
  s_DolbyDecoderInitialized = false;
  s_DolbyDecoderInitializationFailed = false;

  // Initialize samples per frame (240 or 480), channels count (2, 6, 8) and sample rate (48000)
  s_samplesPerFrame = opusConfig->samplesPerFrame;
  s_channelCount = opusConfig->channelCount;
  s_sampleRate = opusConfig->sampleRate;

  // Calculate buffer size in bytes for one decoded audio frame
  size_t s_bufferSize = sizeof(opus_int16) * s_samplesPerFrame * s_channelCount;

  // Resize the decode buffer based on the samples per frame and channels count
  s_DecodeBuffer.resize(s_bufferSize);

  // Calculate the frame duration based on the samples per frame (240) and sample rate (48000)
  s_frameDuration = FrameDuration(opusConfig->samplesPerFrame, opusConfig->sampleRate);

  // Process in Moonlight with Opus input now uses FFmpeg directly, so the
  // same decoder can host the surround filter without an intermediate libopus stage.
  s_OpusPcmDecoderInitialized = false;
  if (s_AudioBackend == AudioBackend::Emss &&
      (g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_SOFTWARE" ||
       (g_Instance->m_AudioPlaybackMode == "WMP_MOONLIGHT_PCM" &&
        !g_Instance->m_OpticalOutputEnabled))) {
    const bool useBackSurround = g_Instance->m_DolbyChannelLayout != "Normal";
    if (!s_DolbyDecoder.InitializeOpus(
          opusConfig->sampleRate, static_cast<int>(s_channelCount),
          opusConfig->streams, opusConfig->coupledStreams,
          opusConfig->mapping, useBackSurround)) {
      ClLogMessage("Failed to initialize FFmpeg Opus software decoder (%d channels)\n",
        static_cast<int>(s_channelCount));
      return -1;
    }
    s_OpusPcmDecoderInitialized = true;
    g_Instance->m_OpusSoftwareDecode.store(true, std::memory_order_release);
    s_DolbyPcm.clear();
    s_DolbyDecodeErrors = 0;
    ClLogMessage("Initialized FFmpeg Opus software decoder (%d channels, 48 kHz PCM)\n",
      static_cast<int>(s_channelCount));
  } else {
    g_Instance->m_OpusDecoder = opus_multistream_decoder_create(
      opusConfig->sampleRate, opusConfig->channelCount,
      opusConfig->streams, opusConfig->coupledStreams,
      opusConfig->mapping, &rc
    );
  }

  // Initialize the estimated audio end time
  s_estimatedAudioEnd = 0s;

  // Flag indicating whether this is the first frame of audio to be decoded
  s_hasFirstFrame = false;
  s_LoggedFirstOpusPassthroughPacket = false;

  // Set the audio synchronization flag based on instance configuration
  s_AudioSyncEnabled = g_Instance->m_AudioSyncEnabled;

  // Prepare the audio scheduler when the Web Audio backend is selected
  if (s_AudioBackend == AudioBackend::WebAudio) {
    // Refuse to stream audio that cannot fit in a slot of the pool, as writing a larger
    // frame would corrupt the neighboring slots that are waiting to be scheduled
    if (s_samplesPerFrame > kAudioSlotStride || s_channelCount > MAX_CHANNEL_COUNT) {
      ClLogMessage("Decoded audio frames of %d samples over %d channels are too large for the Web Audio backend!\n",
        (int)s_samplesPerFrame, (int)s_channelCount);
      return -1;
    }

    // Report the audio format the RTSP negotiation settled on, so that a packet duration other
    // than the expected one can be told apart from the scheduler falling behind
    ClLogMessage("Negotiated %d samples per frame over %d channels at %d Hz, which is %.1f ms of audio per packet\n",
      (int)s_samplesPerFrame, (int)s_channelCount, s_sampleRate, s_frameDuration.count() * 1000.0);

    // Start writing decoded frames at the beginning of the slot pool
    s_AudioSlotIndex = 0;
    s_AudioSequence = 0;
    s_AudioDecodeErrors = 0;

    // Select the jitter buffer target requested by the user, or the default one when unset
    int audioJitterMs = g_Instance->m_AudioJitterMs > 0 ? g_Instance->m_AudioJitterMs : kDefaultAudioJitterMs;
    ClLogMessage("Selected the Web Audio backend with a jitter buffer of %d ms\n", audioJitterMs);

    // Publish the jitter buffer target to the audio scheduler in platform/audio.js
    MAIN_THREAD_ASYNC_EM_ASM({
      window['_mlAudioTargetMs'] = $0;
    }, audioJitterMs);
  } else {
    ClLogMessage("Selected the EMSS audio backend\n");
  }

  g_Instance->m_StatsLayoutAudioReady.store(true, std::memory_order_release);
  g_Instance->TryPublishPerformanceStatsLayout();
  return 0;
}

void MoonlightInstance::AudDecCleanup(void) {
  if (g_Instance != nullptr) {
    g_Instance->m_AudioSessionGeneration.fetch_add(2, std::memory_order_acq_rel);
  }
  StopAudioCoordinator();
  s_OpusDolbyTranscoder.Cleanup();
  s_EncodedDolbyPackets.clear();
  s_OpusDolbyTranscodeErrors = 0;
  if (g_Instance != nullptr) {
    g_Instance->m_OpusToDolbyTranscode.store(false);
    g_Instance->m_OpusDolbyTranscodeLatencyMs.store(0.0, std::memory_order_relaxed);
  }
  s_DolbyDecoder.Cleanup();
  s_DolbyPcm.clear();
  s_DolbyDecoderInitialized = false;
  s_OpusPcmDecoderInitialized = false;
  s_DolbyDecoderInitializationFailed = false;
  if (g_Instance != nullptr)
    g_Instance->m_OpusSoftwareDecode.store(false, std::memory_order_release);
  if (g_Instance != nullptr) {
    g_Instance->m_DolbySoftwareDecode.store(false);
  }

  // Stop the audio scheduler so it does not keep playing frames that were decoded
  // before the streaming session ended
  if (s_AudioBackend == AudioBackend::WebAudio) {
    MAIN_THREAD_ASYNC_EM_ASM({
      if (typeof window['stopAudioScheduler'] === 'function') {
        window['stopAudioScheduler']();
      }
    });
  }

  // Clear the decode buffer
  s_DecodeBuffer.clear();

  // Shrink the decode buffer to fit its contents
  s_DecodeBuffer.shrink_to_fit();
}

void MoonlightInstance::AudDecProcessAudioSample(char* sampleData, int sampleLength,
  samsung::wasm::SessionId sessionId) {
  // Count compressed payload bytes for a measured incoming audio bitrate in the stats overlay.
  if (g_Instance != nullptr && sampleLength > 0 &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    g_Instance->m_AudioBytesReceived.fetch_add(static_cast<uint64_t>(sampleLength), std::memory_order_relaxed);
  }

  // Discard the audio packet without decoding it when the audio output is disabled
  if (s_AudioBackend == AudioBackend::Disabled) {
    s_AudioDisabledDrops.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (sampleData == nullptr || sampleLength <= 0) {
    s_AudioInvalidPackets.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // Negotiated AC-3/E-AC-3 frames are either submitted as compressed passthrough
  // or decoded by FFmpeg when the user explicitly selects Software.
  if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
    if (s_AudioBackend != AudioBackend::Emss) {
      s_AudioDisabledDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (!g_Instance->m_AudioStarted) {
      s_AudioNotStartedDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    const char* codecName = LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3";
    const TimeStamp packetPts = s_pktPts;
    s_pktPts += kDolbyFrameDuration;

    if (sampleData == nullptr || sampleLength <= 0) {
      return;
    }

    if (!s_hasFirstFrame) {
      s_firstAppend = std::chrono::steady_clock::now();
      s_hasFirstFrame = true;
    }

    auto now = std::chrono::steady_clock::now();
    TimeStamp ntp = now - s_firstAppend;
    if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
      s_AudioSyncDrops.fetch_add(1, std::memory_order_relaxed);
      ClLogMessage("Dropping %s packet to avoid audio overflow: PTS=%.03f NTP=%.03f\n",
        codecName, packetPts.count(), ntp.count());
      return;
    }

    if (g_Instance->m_DolbySoftwareDecode.load()) {
      if (!InitializeDolbySoftwareDecoder(g_Instance->m_AudioConfig,
            g_Instance->m_DolbyChannelLayout, g_Instance->m_AudioSyncEnabled)) {
        s_AudioDecodeFailures.fetch_add(1, std::memory_order_relaxed);
        return;
      }

      int decodedSamples = 0;
      if (!s_DolbyDecoder.Decode(
            reinterpret_cast<const uint8_t*>(sampleData), sampleLength,
            s_DolbyPcm, decodedSamples)) {
        s_AudioDecodeFailures.fetch_add(1, std::memory_order_relaxed);
        if (++s_DolbyDecodeErrors % 100 == 1) {
          ClLogMessage("FFmpeg rejected %s audio packet (%d consecutive decode errors)\n",
            codecName, s_DolbyDecodeErrors);
        }
        return;
      }

      const TimeStamp decodedDuration = FrameDuration(decodedSamples, s_sampleRate);
      samsung::wasm::ElementaryMediaPacket pcmPacket {
        packetPts,
        packetPts,
        decodedDuration,
        true,
        s_DolbyPcm.size() * sizeof(int16_t),
        reinterpret_cast<unsigned char*>(s_DolbyPcm.data()),
        0, 0, 0, 1,
        sessionId
      };
      if (decodedSamples <= 0 || s_DolbyPcm.empty()) {
        s_AudioNoOutputFrames.fetch_add(1, std::memory_order_relaxed);
        return; // The surround filter may still be filling its DSP window.
      }
      if (!AppendAudioPacket(&g_Instance->m_AudioTrack, pcmPacket)) {
        ClLogMessage("Append FFmpeg-decoded %s PCM packet failed\n", codecName);
        return;
      }
      s_DolbyDecodeErrors = 0;
      s_pktPts = packetPts + decodedDuration;
      s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + decodedDuration;
      return;
    }

    samsung::wasm::ElementaryMediaPacket compressedPacket {
      packetPts,
      packetPts,
      kDolbyFrameDuration,
      true,
      static_cast<size_t>(sampleLength),
      reinterpret_cast<unsigned char*>(sampleData),
      0, 0, 0, 1,
      sessionId
    };
    if (!AppendAudioPacket(&g_Instance->m_AudioTrack, compressedPacket)) {
      ClLogMessage("Append %s audio packet failed\n", codecName);
      return;
    }

    s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + kDolbyFrameDuration;
    return;
  }

  // If native Dolby was not negotiated, keep the Dolby output requirement by
  // decoding incoming Opus and encoding AC-3/E-AC-3 locally with FFmpeg.
  if (g_Instance->m_OpusToDolbyTranscode.load()) {
    if (s_AudioBackend != AudioBackend::Emss) {
      s_AudioDisabledDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (!g_Instance->m_AudioStarted) {
      s_AudioNotStartedDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    if (!s_hasFirstFrame) {
      s_firstAppend = std::chrono::steady_clock::now();
      s_hasFirstFrame = true;
    }
    const auto now = std::chrono::steady_clock::now();
    const TimeStamp ntp = now - s_firstAppend;
    if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
      s_AudioSyncDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    const bool collectPerformanceStats =
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed);
    if (!s_OpusDolbyTranscoder.Transcode(
          reinterpret_cast<const uint8_t*>(sampleData), sampleLength,
          s_EncodedDolbyPackets, collectPerformanceStats)) {
      if (++s_OpusDolbyTranscodeErrors % 100 == 1) {
        ClLogMessage("FFmpeg Opus-to-%s transcoder failed (%d consecutive errors)\n",
          kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3", s_OpusDolbyTranscodeErrors);
      }
      return;
    }
    if (collectPerformanceStats &&
        g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
      g_Instance->m_OpusDolbyTranscodeLatencyMs.store(
        s_OpusDolbyTranscoder.GetAverageProcessingLatencyMs(),
        std::memory_order_relaxed);
    }

    // E-AC-3 frame duration is not the 32 ms used by native AC-3/E-AC-3
    // passthrough. Derive pacing from FFmpeg's actual encoder frame size so
    // EMSS receives timestamps and durations matching the encoded access units.
    const int outputFrameSamples = s_OpusDolbyTranscoder.GetOutputFrameSamples();
    if (outputFrameSamples <= 0) {
      return;
    }
    const TimeStamp encodedFrameDuration = FrameDuration(outputFrameSamples, s_sampleRate);

    // Keep an upmix request pending until FFmpeg has produced at least one Dolby
    // access unit and EMSS has accepted every access unit produced by this call.
    // Transcode() may legitimately buffer decoded samples without producing output.
    bool deliveredEncodedPacket = false;
    for (const auto& encodedPacket : s_EncodedDolbyPackets) {
      if (encodedPacket.empty()) {
        continue;
      }
      const TimeStamp packetPts = s_pktPts;
      samsung::wasm::ElementaryMediaPacket dolbyPacket {
        packetPts,
        packetPts,
        encodedFrameDuration,
        true,
        encodedPacket.size(),
        const_cast<unsigned char*>(encodedPacket.data()),
        0, 0, 0, 1,
        sessionId
      };
      if (!AppendAudioPacket(&g_Instance->m_AudioTrack, dolbyPacket)) {
        ClLogMessage("Append FFmpeg-encoded %s packet failed\n",
          kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3");
        return;
      }
      deliveredEncodedPacket = true;
      if (collectPerformanceStats &&
          g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
        g_Instance->m_AudioBytesOutput.fetch_add(
          static_cast<uint64_t>(encodedPacket.size()), std::memory_order_relaxed);
      }
      s_pktPts += encodedFrameDuration;
      s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + encodedFrameDuration;
      s_OpusDolbyTranscodeErrors = 0;
    }
    if (deliveredEncodedPacket) {
    }
    return;
  }

  if (s_OpusPcmDecoderInitialized) {
    if (!g_Instance->m_AudioStarted) {
      s_AudioNotStartedDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (!s_hasFirstFrame) {
      s_firstAppend = std::chrono::steady_clock::now();
      s_hasFirstFrame = true;
    }
    const auto now = std::chrono::steady_clock::now();
    const TimeStamp ntp = now - s_firstAppend;
    if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
      s_AudioSyncDrops.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    int decodedSamples = 0;
    const TimeStamp packetPts = s_pktPts;
    if (!s_DolbyDecoder.Decode(
          reinterpret_cast<const uint8_t*>(sampleData), sampleLength,
          s_DolbyPcm, decodedSamples)) {
      s_AudioDecodeFailures.fetch_add(1, std::memory_order_relaxed);
      if (++s_DolbyDecodeErrors % 100 == 1)
        ClLogMessage("FFmpeg rejected Opus packet (%d consecutive decode errors)\n",
          s_DolbyDecodeErrors);
      return;
    }
    // The filter may buffer samples until its DSP window is complete. Do not
    // report success until non-empty PCM has actually been accepted by EMSS.
    if (decodedSamples <= 0 || s_DolbyPcm.empty()) {
      s_AudioNoOutputFrames.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    const TimeStamp decodedDuration = FrameDuration(decodedSamples, s_sampleRate);
    samsung::wasm::ElementaryMediaPacket pcmPacket {
      packetPts, packetPts, decodedDuration, true,
      s_DolbyPcm.size() * sizeof(int16_t),
      reinterpret_cast<unsigned char*>(s_DolbyPcm.data()),
      0, 0, 0, 1, sessionId
    };
    if (!AppendAudioPacket(&g_Instance->m_AudioTrack, pcmPacket)) {
      ClLogMessage("Append FFmpeg-decoded Opus PCM packet failed\n");
      return;
    }
    s_DolbyDecodeErrors = 0;
    s_pktPts = packetPts + decodedDuration;
    s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + decodedDuration;
    return;
  }

  // Check if the Web Audio backend is rendering this streaming session
  if (s_AudioBackend == AudioBackend::WebAudio) {
    // Decode the audio packet and schedule it for playback on the main thread
    DecodeAndScheduleFrame(g_Instance->m_OpusDecoder,
      reinterpret_cast<unsigned char*>(sampleData), sampleLength
    );
    return;
  }

  // Check if audio playback has not started
  if (!g_Instance->m_AudioStarted) {
    s_AudioNotStartedDrops.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // Check if this is the first audio frame
  if (!s_hasFirstFrame) {
    // Record the time of the first frame
    s_firstAppend = std::chrono::steady_clock::now();
    // Update the flag to indicate that the first frame has been processed
    s_hasFirstFrame = true;
  }

  // Get the current time and calculate the time elapsed since the first frame
  auto now = std::chrono::steady_clock::now();
  TimeStamp ntp = now - s_firstAppend;

  // Check if audio synchronization is enabled and if packet dropping is necessary to avoid overflow
  if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
    s_AudioSyncDrops.fetch_add(1, std::memory_order_relaxed);
    ClLogMessage("Dropping audio packet to avoid overflow: PTS=%.03f NTP=%.03f\n", s_pktPts.count(), ntp.count());
    return;
  }

  // Submit compressed Opus directly when EMSS accepted the experimental Opus track.
  if (g_Instance->m_OpusPassthrough.load()) {
    AppendOpusPassthroughPacket(&g_Instance->m_AudioTrack,
      sessionId,
      reinterpret_cast<unsigned char*>(sampleData), sampleLength);
  } else {
    // Preserve the existing libopus-to-PCM path as the fallback.
    DecodeAndAppendPacket(&g_Instance->m_AudioTrack,
      sessionId, g_Instance->m_OpusDecoder,
      reinterpret_cast<unsigned char*>(sampleData), sampleLength
    );
  }

  // Update the estimated audio end time to prevent future overflow
  s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + s_frameDuration;
}


void MoonlightInstance::AudDecDecodeAndPlaySample(char* sampleData, int sampleLength) {
  s_AudioCallbackEntries.fetch_add(1, std::memory_order_relaxed);
  if (sampleData != nullptr && sampleLength > 0) {
    s_AudioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
  } else {
    s_AudioInvalidPackets.fetch_add(1, std::memory_order_relaxed);
  }
  if (g_Instance == nullptr) {
    s_AudioDisabledDrops.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  uint64_t generationBefore = 0;
  uint64_t generationAfter = 0;
  samsung::wasm::SessionId sessionId{};
  bool stableSession = false;
  for (int attempt = 0; attempt < 3; ++attempt) {
    generationBefore = g_Instance->GetAudioSessionGeneration();
    if ((generationBefore & 1u) != 0) {
      continue;
    }
    sessionId = g_Instance->GetAudioSessionId();
    generationAfter = g_Instance->GetAudioSessionGeneration();
    if (generationBefore == generationAfter && (generationAfter & 1u) == 0) {
      stableSession = true;
      break;
    }
  }
  if (!stableSession) {
    s_AudioSessionStateDrops.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const double durationMs = s_frameDuration.count() > 0
    ? s_frameDuration.count() * 1000.0
    : kDolbyFrameDuration.count() * 1000.0;
  if (s_AudioBackend != AudioBackend::Emss) {
    MoonlightInstance::AudDecProcessAudioSample(sampleData, sampleLength, sessionId);
    return;
  }

  const uint64_t durationUs = static_cast<uint64_t>(durationMs * 1000.0);
  bool directRoute = s_AudioRouteGate.TryBeginDirect();
  if (!directRoute) {
    std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
    // A drain may have cut back to DIRECT while this callback waited for the
    // route lock. Re-enter the direct gate instead of touching the queue.
    directRoute = s_AudioRouteGate.TryBeginDirect();
    if (!directRoute) {
      const auto submit = s_AudioInputQueue.Submit(
        reinterpret_cast<const uint8_t*>(sampleData), sampleLength,
        durationUs, static_cast<uint64_t>(sessionId), generationAfter);
      if (submit == emss_audio::AudioInputQueue::SubmitResult::Queued) {
        s_AudioQueuedPackets.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      if (submit == emss_audio::AudioInputQueue::SubmitResult::Dropped) {
        s_AudioQueueDrops.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      directRoute = s_AudioRouteGate.TryBeginDirect();
      if (!directRoute) {
        s_AudioQueueDrops.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    }
  }

  if (directRoute) {
    s_AudioDirectPackets.fetch_add(1, std::memory_order_relaxed);
    MoonlightInstance::AudDecProcessAudioSample(sampleData, sampleLength, sessionId);
    {
      std::lock_guard<std::mutex> directLock(s_DirectCallbacksMutex);
      s_AudioRouteGate.EndDirect();
    }
    s_DirectCallbacksChanged.notify_all();
  }
}



static void RecordWorkerDuration(uint64_t durationUs) {
  const uint64_t index = s_WorkerDurationSamples.fetch_add(1, std::memory_order_relaxed);
  s_WorkerDurationHistory[index % kAudioMetricHistorySize].store(
    durationUs, std::memory_order_relaxed);
  UpdateMaximum(s_WorkerMaximumUs, durationUs);
}

static uint64_t GetMetricP99(
  const std::array<std::atomic<uint64_t>, kAudioMetricHistorySize>& history,
  uint64_t totalSamples) {
  const size_t count = static_cast<size_t>(
    std::min<uint64_t>(totalSamples, kAudioMetricHistorySize));
  if (count == 0) return 0;

  std::array<uint64_t, kAudioMetricHistorySize> values{};
  const uint64_t first = totalSamples - count;
  for (size_t i = 0; i < count; ++i) {
    values[i] = history[(first + i) % kAudioMetricHistorySize].load(
      std::memory_order_relaxed);
  }
  std::sort(values.begin(), values.begin() + count);
  const size_t percentileIndex = (count * 99 + 99) / 100 - 1;
  return values[percentileIndex];
}

std::string AudDecGetAudioWorkerStats() {
  if (s_AudioBackend != AudioBackend::Emss) return {};

  const auto queue = s_AudioInputQueue.GetSnapshot();
  const uint64_t workerSamples =
    s_WorkerDurationSamples.load(std::memory_order_relaxed);
  const uint64_t appendSamples =
    s_AppendDurationSamples.load(std::memory_order_relaxed);
  const uint64_t workerP99 = GetMetricP99(s_WorkerDurationHistory, workerSamples);
  const uint64_t appendP99 = GetMetricP99(s_AppendDurationHistory, appendSamples);

  char output[512];
  std::snprintf(output, sizeof(output),
    "coord %d · Q avg/max %.1f/%.1f ms · drop %llu · worker max/p99 %.2f/%.2f ms · "
    "Append max/p99/fail %.2f/%.2f ms/%llu · mutex max %llu us · "
    "cb/rx/direct/queued/drop/stale/notStarted/disabled/invalid/sync/session/decode/noOutput "
    "%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu · "
    "qStop/invalid/capacity/evict/drain/shutdown/startup "
    "%llu/%llu/%llu/%llu/%llu/%llu/%llu",
    s_AudioCoordinatorReady.load(std::memory_order_acquire) ? 1 : 0,
    queue.occupancyAverageUs / 1000.0,
    queue.occupancyMaximumUs / 1000.0,
    static_cast<unsigned long long>(queue.droppedPackets),
    s_WorkerMaximumUs.load(std::memory_order_relaxed) / 1000.0,
    workerP99 / 1000.0,
    s_AppendMaximumUs.load(std::memory_order_relaxed) / 1000.0,
    appendP99 / 1000.0,
    static_cast<unsigned long long>(
      s_AppendFailures.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(queue.maximumMutexWaitUs),
    static_cast<unsigned long long>(s_AudioCallbackEntries.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioPacketsReceived.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioDirectPackets.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioQueuedPackets.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioQueueDrops.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioStaleSessionDrops.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioNotStartedDrops.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioDisabledDrops.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioInvalidPackets.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioSyncDrops.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioSessionStateDrops.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioDecodeFailures.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(s_AudioNoOutputFrames.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(queue.droppedStoppedPackets),
    static_cast<unsigned long long>(queue.droppedInvalidPackets),
    static_cast<unsigned long long>(queue.droppedCapacityPackets),
    static_cast<unsigned long long>(queue.evictedPendingPackets),
    static_cast<unsigned long long>(queue.droppedDrainTimeoutPackets),
    static_cast<unsigned long long>(queue.droppedShutdownPackets),
    static_cast<unsigned long long>(queue.droppedStartupAbortPackets));
  return output;
}

static bool CompleteUpmixRequest(bool success, const char* error,
  bool requireRunning = false) {
  int callbackId;
  bool requested;
  {
    std::lock_guard<std::mutex> lock(s_AudioControlMutex);
    if (requireRunning && s_AudioControlStop) return false;
    callbackId = s_UpmixRequest.Exchange();
    requested = s_AudioRequestedEnabled;
  }
  if (callbackId <= 0) return true;

  if (success && g_Instance != nullptr) {
    g_Instance->SetSurroundUpmixEnabled(requested);
    PostPromiseMessageAsync(callbackId, "resolve", "applied");
  } else {
    AudDecSetSurroundUpmixEnabled(
      s_UpmixPreviousEnabled.load(std::memory_order_acquire));
    PostPromiseMessageAsync(callbackId, "reject",
      error != nullptr ? error : "audio_processing_rejected");
  }
  return true;
}

static void* AudioWorkerThreadFunc(void*) {
  emss_audio::AudioInputQueue::Packet packet;
  while (s_AudioInputQueue.Acquire(packet)) {
    const auto start = std::chrono::steady_clock::now();
    bool stale = true;
    if (g_Instance != nullptr) {
      const uint64_t generation =
        g_Instance->GetAudioSessionGeneration();
      const auto sessionId =
        g_Instance->GetAudioSessionId();
      stale = (generation != packet.generation) ||
        ((generation & 1u) != 0) ||
        (static_cast<uint64_t>(sessionId) != packet.sessionId);
      if (stale) {
        s_AudioStaleSessionDrops.fetch_add(1, std::memory_order_relaxed);
      }
      if (!stale) {
        MoonlightInstance::AudDecProcessAudioSample(reinterpret_cast<char*>(
          const_cast<uint8_t*>(packet.data)), packet.length, sessionId);
      }
    }

    const auto elapsed = std::chrono::steady_clock::now() - start;
    RecordWorkerDuration(static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
    s_AudioInputQueue.Release(packet.slotIndex, stale);
    s_AudioControlChanged.notify_all();
  }
  return nullptr;
}

static bool TryCutAudioRouteToDirect() {
  // Request submission takes locks in this same order. Holding the control
  // mutex across the route cut prevents a reactivation from being accepted
  // after the drain check but before DIRECT becomes visible.
  std::lock_guard<std::mutex> controlLock(s_AudioControlMutex);
  if (s_AudioCommandPending) return false;
  std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
  const bool cut = s_AudioInputQueue.CutToDirect([] {
    AudDecSetSurroundUpmixEnabled(false);
  });
  if (cut) s_AudioRouteGate.DisableQueueRoute();
  return cut;
}

static bool DrainAndDisableWorker() {
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::milliseconds(500);
  bool timedOut = false;

  for (;;) {
    bool stop = false;
    bool commandPending = false;
    bool requested = false;
    {
      std::unique_lock<std::mutex> lock(s_AudioControlMutex);
      const auto wakeAt = timedOut
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(5)
        : std::min(deadline, std::chrono::steady_clock::now() +
            std::chrono::milliseconds(5));
      s_AudioControlChanged.wait_until(lock, wakeAt, [] {
        return s_AudioControlStop || s_AudioCommandPending;
      });
      stop = s_AudioControlStop;
      commandPending = s_AudioCommandPending;
      requested = s_AudioRequestedEnabled;
      if (commandPending) s_AudioCommandPending = false;
    }

    if (stop) return false;
    if (commandPending && requested) {
      if (s_AudioInputQueue.Reactivate()) {
        AudDecSetSurroundUpmixEnabled(true);
        if (!CompleteUpmixRequest(true, nullptr, true)) return false;
        return true;
      }
    }

    const auto snapshot = s_AudioInputQueue.GetSnapshot();
    if (snapshot.route != emss_audio::AudioInputQueue::Route::Draining) {
      return true;
    }

    if (!timedOut && snapshot.pendingPackets == 0 &&
        snapshot.inUsePackets == 0) {
      if (TryCutAudioRouteToDirect()) {
        if (s_AudioWorkerThreadStarted) {
          pthread_join(s_AudioWorkerThread, nullptr);
          s_AudioWorkerThread = 0;
          s_AudioWorkerThreadStarted = false;
        }
        if (!CompleteUpmixRequest(true, nullptr, true)) continue;
        return true;
      }
    }

    if (!timedOut && std::chrono::steady_clock::now() >= deadline) {
      s_AudioInputQueue.ExpireDrainAndDiscardPending();
      timedOut = true;
    }

    if (timedOut) {
      const auto afterDiscard = s_AudioInputQueue.GetSnapshot();
      if (afterDiscard.pendingPackets == 0 && afterDiscard.inUsePackets == 0) {
        if (TryCutAudioRouteToDirect()) {
          if (s_AudioWorkerThreadStarted) {
            pthread_join(s_AudioWorkerThread, nullptr);
            s_AudioWorkerThread = 0;
            s_AudioWorkerThreadStarted = false;
          }
          if (!CompleteUpmixRequest(true, nullptr, true)) return false;
          return true;
        }
      } else if (afterDiscard.pendingPackets == 0 &&
                 afterDiscard.inUsePackets > 0) {
        bool stop = false;
        bool commandPending = false;
        bool requested = false;
        {
          std::lock_guard<std::mutex> lock(s_AudioControlMutex);
          stop = s_AudioControlStop;
          commandPending = s_AudioCommandPending;
          requested = s_AudioRequestedEnabled;
          if (commandPending) s_AudioCommandPending = false;
        }
        if (stop) return false;
        if (s_AudioInputQueue.Reactivate()) {
          if (commandPending && requested) {
            AudDecSetSurroundUpmixEnabled(true);
            if (!CompleteUpmixRequest(true, nullptr, true)) return false;
          } else {
            // The worker still owns a packet after the drain deadline. Keep
            // the processing route active and reject the disable request;
            // never wait indefinitely for an in-use slot before answering.
            if (!CompleteUpmixRequest(false, "audio_processing_rejected")) {
              return false;
            }
          }
          return true;
        }
      }
    }
  }
}

static void* AudioControlThreadFunc(void*) {
  for (;;) {
    bool requested = false;
    {
      std::unique_lock<std::mutex> lock(s_AudioControlMutex);
      s_AudioControlChanged.wait(lock, [] {
        return s_AudioControlStop || s_AudioCommandPending;
      });
      if (s_AudioControlStop) break;
      requested = s_AudioRequestedEnabled;
      s_AudioCommandPending = false;
    }

    const auto route = s_AudioInputQueue.GetRoute();
    if (requested) {
      if (route == emss_audio::AudioInputQueue::Route::Draining) {
        if (s_AudioInputQueue.Reactivate()) {
          AudDecSetSurroundUpmixEnabled(true);
          if (!CompleteUpmixRequest(true, nullptr, true)) continue;
        }
        continue;
      }
      if (route == emss_audio::AudioInputQueue::Route::Active) {
        AudDecSetSurroundUpmixEnabled(true);
        if (!CompleteUpmixRequest(true, nullptr, true)) continue;
        continue;
      }
      if (route != emss_audio::AudioInputQueue::Route::Direct) {
        CompleteUpmixRequest(false, "audio_processing_rejected");
        continue;
      }

      AudDecSetSurroundUpmixEnabled(true);
      {
        std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
        s_AudioInputQueue.SetStarting();
        s_AudioRouteGate.EnableQueueRoute();
      }
      const int workerResult = pthread_create(
        &s_AudioWorkerThread, nullptr, AudioWorkerThreadFunc, nullptr);
      if (workerResult != 0) {
        {
          std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
          s_AudioInputQueue.FailStartingAndReturnToDirect();
          s_AudioRouteGate.DisableQueueRoute();
        }
        AudDecSetSurroundUpmixEnabled(false);
        CompleteUpmixRequest(false, "audio_processing_rejected");
        continue;
      }
      s_AudioWorkerThreadStarted = true;
      const auto directDeadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(500);
      bool directIdle = false;
      {
        std::unique_lock<std::mutex> directLock(s_DirectCallbacksMutex);
        directIdle = s_DirectCallbacksChanged.wait_until(
          directLock, directDeadline, [] {
            return s_AudioRouteGate.DirectInFlight() == 0;
          });
      }
      const auto directWait = directIdle
        ? emss_audio::AudioInputQueue::DirectWaitResult::Idle
        : emss_audio::AudioInputQueue::DirectWaitResult::TimedOut;
      if (directWait != emss_audio::AudioInputQueue::DirectWaitResult::Idle) {
        bool stopping;
        {
          std::lock_guard<std::mutex> lock(s_AudioControlMutex);
          stopping = s_AudioControlStop;
        }
        if (stopping ||
            directWait == emss_audio::AudioInputQueue::DirectWaitResult::Interrupted) {
          s_AudioInputQueue.Stop();
          if (s_AudioWorkerThreadStarted) {
            pthread_join(s_AudioWorkerThread, nullptr);
            s_AudioWorkerThread = 0;
            s_AudioWorkerThreadStarted = false;
          }
          break;
        }

        // A direct callback exceeded the transition budget. Abort startup,
        // discard packets captured during STARTING, and restore the direct
        // route rather than leaving the request and worker stranded.
        {
          std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
          s_AudioInputQueue.FailStartingAndReturnToDirect();
          s_AudioRouteGate.DisableQueueRoute();
        }
        if (s_AudioWorkerThreadStarted) {
          pthread_join(s_AudioWorkerThread, nullptr);
          s_AudioWorkerThread = 0;
          s_AudioWorkerThreadStarted = false;
        }
        AudDecSetSurroundUpmixEnabled(false);
        CompleteUpmixRequest(false, "audio_processing_rejected");
        continue;
      }
      s_AudioInputQueue.Activate();
      if (!CompleteUpmixRequest(true, nullptr, true)) continue;
    } else {
      if (route == emss_audio::AudioInputQueue::Route::Direct) {
        AudDecSetSurroundUpmixEnabled(false);
        if (!CompleteUpmixRequest(true, nullptr, true)) continue;
        continue;
      }
      if (route == emss_audio::AudioInputQueue::Route::Active) {
        s_AudioInputQueue.BeginDraining();
      }
      if (s_AudioInputQueue.GetRoute() ==
          emss_audio::AudioInputQueue::Route::Draining) {
        DrainAndDisableWorker();
      }
    }
  }

  s_AudioInputQueue.Stop();
  if (s_AudioWorkerThreadStarted) {
    pthread_join(s_AudioWorkerThread, nullptr);
    s_AudioWorkerThread = 0;
    s_AudioWorkerThreadStarted = false;
  }
  AudDecSetSurroundUpmixEnabled(false);
  CompleteUpmixRequest(false, "audio_processing_rejected");
  return nullptr;
}

static bool StartAudioCoordinator() {
  if (s_AudioBackend != AudioBackend::Emss || s_AudioControlThreadStarted) return false;
  s_AudioCoordinatorReady.store(false, std::memory_order_release);
  s_WorkerDurationSamples.store(0, std::memory_order_relaxed);
  s_AppendDurationSamples.store(0, std::memory_order_relaxed);
  s_WorkerMaximumUs.store(0, std::memory_order_relaxed);
  s_AppendMaximumUs.store(0, std::memory_order_relaxed);
  s_AppendFailures.store(0, std::memory_order_relaxed);
  s_AudioCallbackEntries.store(0, std::memory_order_relaxed);
  s_AudioPacketsReceived.store(0, std::memory_order_relaxed);
  s_AudioDirectPackets.store(0, std::memory_order_relaxed);
  s_AudioQueuedPackets.store(0, std::memory_order_relaxed);
  s_AudioQueueDrops.store(0, std::memory_order_relaxed);
  s_AudioStaleSessionDrops.store(0, std::memory_order_relaxed);
  s_AudioNotStartedDrops.store(0, std::memory_order_relaxed);
  s_AudioDisabledDrops.store(0, std::memory_order_relaxed);
  s_AudioInvalidPackets.store(0, std::memory_order_relaxed);
  s_AudioSyncDrops.store(0, std::memory_order_relaxed);
  s_AudioSessionStateDrops.store(0, std::memory_order_relaxed);
  s_AudioDecodeFailures.store(0, std::memory_order_relaxed);
  s_AudioNoOutputFrames.store(0, std::memory_order_relaxed);
  for (auto& sample : s_WorkerDurationHistory) sample.store(0, std::memory_order_relaxed);
  for (auto& sample : s_AppendDurationHistory) sample.store(0, std::memory_order_relaxed);
  s_AudioRouteGate.DisableQueueRoute();
  if (!s_AudioInputQueue.Reset()) {
    return false;
  }


  {
    std::lock_guard<std::mutex> lock(s_AudioControlMutex);
    s_AudioControlStop = false;
    s_AudioCommandPending = false;
    s_AudioRequestedEnabled = false;
    s_UpmixRequest.Exchange();
  }
  const int controlResult = pthread_create(
    &s_AudioControlThread, nullptr, AudioControlThreadFunc, nullptr);
  if (controlResult != 0) {
    s_AudioControlThread = 0;
    return false;
  }
  s_AudioControlThreadStarted = true;
  s_AudioCoordinatorReady.store(true, std::memory_order_release);
  return true;
}

static void StopAudioCoordinator() {
  std::lock_guard<std::mutex> lifecycleLock(s_AudioCoordinatorLifecycleMutex);
  s_AudioCoordinatorReady.store(false, std::memory_order_release);
  if (!s_AudioControlThreadStarted) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(s_AudioControlMutex);
    s_AudioControlStop = true;
    s_AudioCommandPending = false;
  }
  {
    // Close the direct gate even if upmix had already been disabled. From this
    // point callbacks are rejected by the stopped queue, not sent into decoder
    // resources that cleanup is about to release.
    std::lock_guard<std::mutex> routeLock(s_AudioRouteMutex);
    s_AudioRouteGate.EnableQueueRoute();
    s_AudioInputQueue.Stop();
  }
  s_AudioControlChanged.notify_all();
  if (!pthread_equal(pthread_self(), s_AudioControlThread)) {
    pthread_join(s_AudioControlThread, nullptr);
    s_AudioControlThread = 0;
    s_AudioControlThreadStarted = false;
    if (g_Instance != nullptr) {
      g_Instance->SetSurroundUpmixEnabled(false);
    }
  }
}

bool AudDecRequestSurroundUpmixEnabled(bool enabled, int callbackId) {
  if (callbackId <= 0 || s_AudioBackend != AudioBackend::Emss) {
    return false;
  }

  // Start the coordinator lazily on the first explicit enable request. Thread
  // creation is non-blocking; this caller never joins or waits for audio work.
  std::unique_lock<std::mutex> lifecycleLock(
    s_AudioCoordinatorLifecycleMutex, std::try_to_lock);
  if (!lifecycleLock.owns_lock()) return false;
  if (!s_AudioCoordinatorReady.load(std::memory_order_acquire)) {
    if (!enabled || !StartAudioCoordinator()) {
      return false;
    }
  }

  int cancelledCallbackId = -1;
  {
    std::lock_guard<std::mutex> lock(s_AudioControlMutex);
    if (s_AudioControlStop ||
        !s_AudioCoordinatorReady.load(std::memory_order_acquire)) {
      return false;
    }
    const int pendingCallbackId = s_UpmixRequest.Load();
    if (pendingCallbackId > 0) {
      if (!s_AudioRequestedEnabled && enabled &&
          s_AudioInputQueue.GetRoute() ==
            emss_audio::AudioInputQueue::Route::Draining) {
        cancelledCallbackId = s_UpmixRequest.Exchange();
      } else {
        return false;
      }
    }

    if (!s_UpmixRequest.Begin(callbackId)) {
      return false;
    }
    s_UpmixPreviousEnabled.store(
      g_Instance != nullptr && g_Instance->IsSurroundUpmixEnabled(),
      std::memory_order_release);
    s_AudioRequestedEnabled = enabled;
    s_AudioCommandPending = true;
  }

  if (cancelledCallbackId > 0) {
    PostPromiseMessageAsync(cancelledCallbackId, "reject", "cancelled");
  }
  s_AudioControlChanged.notify_all();
  return true;
}

bool AudDecIsSurroundUpmixRequestPending() {
  return s_UpmixRequest.Load() > 0;
}

bool AudDecIsAudioCoordinatorReady() {
  return s_AudioCoordinatorReady.load(std::memory_order_acquire);
}

void AudDecCompleteSurroundUpmixRequest(bool success) {
  CompleteUpmixRequest(success,
    success ? nullptr : "audio_processing_rejected");
}

// NOTE: The capabilities are updated before every connection in ConnectionThreadFunc, as the
// Web Audio backend also announces CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION. The value
// below is the one used by the EMSS backend, which is the default audio backend.
AUDIO_RENDERER_CALLBACKS MoonlightInstance::s_ArCallbacks = {
  .init = MoonlightInstance::AudDecInit,
  .cleanup = MoonlightInstance::AudDecCleanup,
  .decodeAndPlaySample = MoonlightInstance::AudDecDecodeAndPlaySample,
  .capabilities = CAPABILITY_DIRECT_SUBMIT,
};
