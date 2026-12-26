#include "local_test_emss.h"

#include "local_test_feeder.h"
#include "audio_route_policy.h"
#include "local_test_emss_lifecycle.h"
#include "dolby_decoder.hpp"
#include "opus_dolby_transcoder.hpp"
#include "moonlight_wasm.hpp"
#include "../moonlight-common-c/src/Limelight.h"
#include "../moonlight-common-c/src/FfmpegOpusMapping.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <functional>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <pthread.h>
#include <emscripten.h>
#include <emscripten/val.h>

#include <h264_stream.h>

#include "samsung/wasm/elementary_audio_track_config.h"
#include "samsung/wasm/elementary_media_packet.h"
#include "samsung/wasm/elementary_media_stream_source.h"
#include "samsung/wasm/elementary_media_stream_source_listener.h"
#include "samsung/wasm/elementary_media_track.h"
#include "samsung/wasm/elementary_media_track_listener.h"
#include "samsung/wasm/elementary_video_track_config.h"
#include "samsung/wasm/emss_version_info.h"
#include "samsung/wasm/operation_result.h"
#include "samsung/html/html_media_element.h"

namespace {

using Source = samsung::wasm::ElementaryMediaStreamSource;
using Track = samsung::wasm::ElementaryMediaTrack;
using OperationResult = samsung::wasm::OperationResult;
using SessionId = samsung::wasm::SessionId;
using Seconds = samsung::wasm::Seconds;

constexpr int kIdle = 0;
constexpr int kStarting = 1;
constexpr int kRunning = 2;
constexpr int kStopping = 3;
constexpr int kFinished = 4;
constexpr int kFailed = 5;
constexpr int kSampleRate = 48000;
constexpr int kSetupTimeoutMs = 10000;

static bool readJsonInteger(const emscripten::val& object, const char* key,
                            int64_t& output) {
    const emscripten::val value = object[key];
    if (value.isUndefined() || value.isNull() || !value.isNumber()) return false;
    const double number = value.as<double>();
    if (!std::isfinite(number) || std::floor(number) != number ||
        number < static_cast<double>(INT64_MIN) ||
        number > static_cast<double>(INT64_MAX)) return false;
    output = static_cast<int64_t>(number);
    return true;
}

static bool readOptionalJsonUint32(const emscripten::val& object,
                                     const char* key, uint32_t& output) {
    const emscripten::val value = object[key];
    if (value.isUndefined() || value.isNull()) {
        output = 0;
        return true;
    }
    if (!value.isNumber()) return false;
    const double number = value.as<double>();
    if (!std::isfinite(number) || std::floor(number) != number ||
        number < 0 || number > static_cast<double>(UINT32_MAX)) return false;
    output = static_cast<uint32_t>(number);
    return true;
}

static bool readJsonHexBytes(const emscripten::val& object, const char* key,
                             std::vector<uint8_t>& output) {
    const emscripten::val value = object[key];
    if (!value.isString()) return false;
    const std::string hex = value.as<std::string>();
    if (hex.empty() || (hex.size() & 1u) != 0) return false;
    output.clear();
    output.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const auto digit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int high = digit(hex[i]);
        const int low = digit(hex[i + 1]);
        if (high < 0 || low < 0) return false;
        output.push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return true;
}

static bool validateOpusHead(const std::vector<uint8_t>& data,
                             uint16_t& preSkipSamples);

static bool buildOpusConfigurationFromHead(
    const std::vector<uint8_t>& head, int samplesPerFrame,
    OPUS_MULTISTREAM_CONFIGURATION& config) {
    uint16_t preSkip = 0;
    if (!validateOpusHead(head, preSkip) || samplesPerFrame <= 0) return false;
    std::memset(&config, 0, sizeof(config));
    config.sampleRate = kSampleRate;
    config.channelCount = head[9];
    config.samplesPerFrame = samplesPerFrame;
    config.streams = head[19];
    config.coupledStreams = head[20];
    return MoonlightRestoreFfmpegOpusMapping(
        head.data() + 21, config.mapping, config.channelCount,
        config.streams + config.coupledStreams) != 0;
}

static DolbyOpusOutputLayout toDolbyOpusOutputLayout(
    samsung::wasm::ChannelLayout layout) {
    switch (layout) {
    case samsung::wasm::ChannelLayout::kStereo:
        return DolbyOpusOutputLayout::Stereo;
    case samsung::wasm::ChannelLayout::kSurround:
        return DolbyOpusOutputLayout::Surround;
    case samsung::wasm::ChannelLayout::k3_1:
        return DolbyOpusOutputLayout::ThreeOne;
    case samsung::wasm::ChannelLayout::k5_1:
        return DolbyOpusOutputLayout::FiveOne;
    case samsung::wasm::ChannelLayout::k5_1Back:
        return DolbyOpusOutputLayout::FiveOneBack;
    case samsung::wasm::ChannelLayout::k7_1:
        return DolbyOpusOutputLayout::SevenOne;
    case samsung::wasm::ChannelLayout::kDiscrete:
        return DolbyOpusOutputLayout::Discrete;
    }
    return DolbyOpusOutputLayout::Discrete;
}

static int64_t samplesToMicroseconds(uint64_t samples) {
    return static_cast<int64_t>((samples * 1000000ULL + 24000ULL) / 48000ULL);
}

static bool validateOpusHead(const std::vector<uint8_t>& data,
                             uint16_t& preSkipSamples) {
    if (data.size() < 19 || std::memcmp(data.data(), "OpusHead", 8) != 0 ||
        data[8] == 0 || data[9] != 6) return false;
    if (data[18] == 0) return false; // Family 0 is defined only for mono/stereo.
    if (data[18] != 1 || data.size() != 21u + data[9]) return false;

    const unsigned streams = data[19];
    const unsigned coupled = data[20];
    const unsigned codedChannels = streams + coupled;
    if (streams == 0 || coupled > streams || codedChannels > 255) return false;
    for (size_t i = 0; i < data[9]; ++i) {
        const unsigned mapping = data[21 + i];
        if (mapping != 255 && mapping >= codedChannels) return false;
    }
    preSkipSamples = static_cast<uint16_t>(data[10] |
        (static_cast<uint16_t>(data[11]) << 8));
    return true;
}

static bool parseIndex(const char* json, const uint8_t* data, size_t dataSize,
                      const char* expectedCodec, ml_local_test_stream stream,
                      std::vector<uint8_t>& ownedData,
                      std::vector<ml_local_test_packet>& packets,
                      std::vector<uint8_t>* codecData = nullptr,
                      uint16_t* opusPreSkipSamples = nullptr) {
    if (!json || !data || dataSize == 0) return false;

    const emscripten::val root =
        emscripten::val::global("JSON").call<emscripten::val>("parse",
                                                              emscripten::val(json));
    if (root.isUndefined() || root.isNull()) return false;

    const emscripten::val codec = root["codec"];
    const emscripten::val unit = root["time_unit"];
    const emscripten::val packetArray = root["packets"];
    if (!codec.isString() || codec.as<std::string>() != expectedCodec ||
        !unit.isString() || unit.as<std::string>() != "microseconds" ||
        !packetArray.isArray()) return false;

    int64_t mediaSize = 0;
    int64_t packetCount = 0;
    if (!readJsonInteger(root, "media_size", mediaSize) ||
        !readJsonInteger(root, "packet_count", packetCount) ||
        mediaSize < 0 || static_cast<uint64_t>(mediaSize) != dataSize ||
        packetCount <= 0 ||
        packetArray["length"].as<int>() != packetCount) return false;

    if (codecData) {
        codecData->clear();
        if (std::strcmp(expectedCodec, "opus") == 0) {
            uint16_t parsedPreSkip = 0;
            int64_t declaredCodecSize = 0;
            int64_t declaredPreSkip = 0;
            const emscripten::val opusHead = root["opus_head"];
            if (!readJsonHexBytes(root, "codec_data_hex", *codecData) ||
                !readJsonInteger(root, "codec_data_size", declaredCodecSize) ||
                !readJsonInteger(opusHead, "pre_skip", declaredPreSkip) ||
                declaredCodecSize < 0 ||
                static_cast<uint64_t>(declaredCodecSize) != codecData->size() ||
                !validateOpusHead(*codecData, parsedPreSkip) ||
                declaredPreSkip != parsedPreSkip) return false;
            if (opusPreSkipSamples) *opusPreSkipSamples = parsedPreSkip;
        } else if (opusPreSkipSamples) {
            *opusPreSkipSamples = 0;
        }
    }

    ownedData.assign(data, data + dataSize);
    packets.clear();
    packets.reserve(static_cast<size_t>(packetCount));
    uint64_t expectedOffset = 0;

    for (int i = 0; i < packetCount; ++i) {
        const emscripten::val entry = packetArray[i];
        int64_t pos = 0, size = 0, pts = 0, dts = 0, duration = 0;
        if (!readJsonInteger(entry, "pos", pos) ||
            !readJsonInteger(entry, "size", size) ||
            !readJsonInteger(entry, "pts_us", pts) ||
            !readJsonInteger(entry, "dts_us", dts) ||
            !readJsonInteger(entry, "duration_us", duration) ||
            pos < 0 || size <= 0 || size > UINT32_MAX || duration <= 0 ||
            static_cast<uint64_t>(pos) != expectedOffset ||
            static_cast<uint64_t>(pos) > dataSize ||
            static_cast<uint64_t>(size) > dataSize - static_cast<size_t>(pos)) {
            return false;
        }

        int keyframe = 0;
        const emscripten::val flags = entry["flags"];
        if (!flags.isUndefined() && !flags.isNull() && flags.isString()) {
            const std::string flagText = flags.as<std::string>();
            keyframe = !flagText.empty() && flagText[0] == 'K';
        }

        uint32_t skipSamples = 0;
        uint32_t discardPaddingSamples = 0;
        if (!readOptionalJsonUint32(entry, "skip_samples", skipSamples) ||
            !readOptionalJsonUint32(entry, "discard_padding_samples",
                                    discardPaddingSamples)) return false;

        ml_local_test_packet packet{};
        packet.stream = stream;
        packet.data = ownedData.data() + static_cast<size_t>(pos);
        packet.size = static_cast<uint32_t>(size);
        packet.pts_us = pts;
        packet.dts_us = dts;
        packet.duration_us = duration;
        packet.keyframe = keyframe;
        packet.skip_samples = skipSamples;
        packet.discard_padding_samples = discardPaddingSamples;
        packets.push_back(packet);
        expectedOffset += static_cast<uint64_t>(size);
    }

    return expectedOffset == dataSize;
}

static bool findStartCode(const uint8_t* data, size_t size, size_t from,
                          size_t& position, size_t& length) {
    for (size_t i = from; i + 3 <= size; ++i) {
        if (data[i] != 0 || data[i + 1] != 0) continue;
        if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1) {
            position = i;
            length = 4;
            return true;
        }
        if (data[i + 2] == 1) {
            position = i;
            length = 3;
            return true;
        }
    }
    return false;
}

struct VideoDescription {
    int width{0};
    int height{0};
    int fps{0};
    std::string mime;
};

static bool parseVideoDescription(const std::vector<uint8_t>& data,
                                  const std::vector<ml_local_test_packet>& packets,
                                  VideoDescription& description) {
    h264_stream_t* parser = h264_new();
    if (!parser) return false;

    bool found = false;
    for (const auto& packet : packets) {
        const uint8_t* bytes = packet.data;
        const size_t length = packet.size;
        size_t searchFrom = 0;
        size_t start = 0, startLength = 0;

        while (findStartCode(bytes, length, searchFrom, start, startLength)) {
            const size_t nalStart = start + startLength;
            size_t nextStart = 0, nextStartLength = 0;
            const bool hasNext = findStartCode(bytes, length, nalStart,
                                               nextStart, nextStartLength);
            size_t nalEnd = hasNext ? nextStart : length;
            while (nalEnd > nalStart && bytes[nalEnd - 1] == 0) --nalEnd;
            if (nalEnd > nalStart && (bytes[nalStart] & 0x1F) == 7) {
                std::vector<uint8_t> nal(bytes + nalStart, bytes + nalEnd);
                if (read_nal_unit(parser, nal.data(), static_cast<int>(nal.size())) >= 0 &&
                    parser->sps) {
                    const sps_t* sps = parser->sps;
                    const int chroma = sps->chroma_format_idc;
                    const int frameFactor = 2 - sps->frame_mbs_only_flag;
                    const int subWidth = (chroma == 1 || chroma == 2) ? 2 : 1;
                    const int subHeight = chroma == 1 ? 2 : 1;
                    const int cropUnitX = chroma == 0 ? 1 : subWidth;
                    const int cropUnitY = chroma == 0 ? frameFactor : subHeight * frameFactor;
                    const int codedWidth = (sps->pic_width_in_mbs_minus1 + 1) * 16;
                    const int codedHeight =
                        frameFactor * (sps->pic_height_in_map_units_minus1 + 1) * 16;
                    const int cropX = sps->frame_cropping_flag
                        ? (sps->frame_crop_left_offset + sps->frame_crop_right_offset) * cropUnitX
                        : 0;
                    const int cropY = sps->frame_cropping_flag
                        ? (sps->frame_crop_top_offset + sps->frame_crop_bottom_offset) * cropUnitY
                        : 0;
                    description.width = codedWidth - cropX;
                    description.height = codedHeight - cropY;

                    char codec[32];
                    std::snprintf(codec, sizeof(codec), "avc1.%02x%02x%02x",
                                  sps->profile_idc,
                                  (sps->constraint_set0_flag << 7) |
                                  (sps->constraint_set1_flag << 6) |
                                  (sps->constraint_set2_flag << 5) |
                                  (sps->constraint_set3_flag << 4) |
                                  (sps->constraint_set4_flag << 3) |
                                  (sps->constraint_set5_flag << 2),
                                  sps->level_idc);
                    description.mime = std::string("video/mp4; codecs=\"") +
                        codec + "\"";
                    found = description.width > 0 && description.height > 0;
                    break;
                }
            }
            if (!hasNext) break;
            searchFrom = nextStart;
        }
        if (found) break;
    }

    h264_free(parser);
    if (!found || packets.empty() || packets[0].duration_us <= 0) return false;
    description.fps = static_cast<int>(
        std::llround(1000000.0 / static_cast<double>(packets[0].duration_us)));
    return description.fps > 0;
}

static bool parseAudioPlaybackMode(const char* value,
                                  ml_audio_playback_mode& mode) {
    if (!value) return false;
    const std::string name(value);
    if (name == "EMSS_OPUS_HARDWARE") mode = ML_AUDIO_MODE_EMSS_OPUS_HARDWARE;
    else if (name == "EMSS_OPUS_HARDWARE_FALLBACK") mode = ML_AUDIO_MODE_EMSS_OPUS_HARDWARE_FALLBACK;
    else if (name == "EMSS_OPUS_TV") mode = ML_AUDIO_MODE_EMSS_OPUS_TV;
    else if (name == "EMSS_OPUS_SOFTWARE") mode = ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE;
    else if (name == "EMSS_DOLBY_HARDWARE") mode = ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE;
    else if (name == "EMSS_DOLBY_HARDWARE_FALLBACK") mode = ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE_FALLBACK;
    else if (name == "EMSS_DOLBY_TV") mode = ML_AUDIO_MODE_EMSS_DOLBY_TV;
    else if (name == "EMSS_DOLBY_SOFTWARE") mode = ML_AUDIO_MODE_EMSS_DOLBY_SOFTWARE;
    else if (name == "WMP_DIRECT") mode = ML_AUDIO_MODE_WMP_DIRECT;
    else if (name == "WMP_MOONLIGHT_PCM") mode = ML_AUDIO_MODE_WMP_MOONLIGHT_PCM;
    else if (name == "WMP_PULSEAUDIO") mode = ML_AUDIO_MODE_WMP_PULSEAUDIO;
    else if (name == "DISABLED") mode = ML_AUDIO_MODE_DISABLED;
    else if (name == "WEBAUDIO") mode = ML_AUDIO_MODE_WEBAUDIO;
    else return false;
    return true;
}

static bool parseChannelLayout(const char* value,
                               samsung::wasm::ChannelLayout& layout,
                               ml_audio_channel_layout& routeLayout) {
    if (!value) return false;
    const std::string name(value);
    if (name == "Stereo") {
        layout = samsung::wasm::ChannelLayout::kStereo;
        routeLayout = ML_AUDIO_LAYOUT_STEREO;
    } else if (name == "Surround") {
        layout = samsung::wasm::ChannelLayout::kSurround;
        routeLayout = ML_AUDIO_LAYOUT_SURROUND;
    } else if (name == "3_1") {
        layout = samsung::wasm::ChannelLayout::k3_1;
        routeLayout = ML_AUDIO_LAYOUT_3_1;
    } else if (name == "Normal") {
        layout = samsung::wasm::ChannelLayout::k5_1;
        routeLayout = ML_AUDIO_LAYOUT_NORMAL;
    } else if (name == "Back") {
        layout = samsung::wasm::ChannelLayout::k5_1Back;
        routeLayout = ML_AUDIO_LAYOUT_BACK;
    } else if (name == "7_1") {
        layout = samsung::wasm::ChannelLayout::k7_1;
        routeLayout = ML_AUDIO_LAYOUT_7_1;
    } else if (name == "Discrete") {
        layout = samsung::wasm::ChannelLayout::kDiscrete;
        routeLayout = ML_AUDIO_LAYOUT_DISCRETE;
    } else return false;
    return true;
}

class LocalEmssTest final : public samsung::wasm::ElementaryMediaStreamSourceListener {
public:
    class TrackEvents final : public samsung::wasm::ElementaryMediaTrackListener {
    public:
        TrackEvents(LocalEmssTest* owner, bool video) : owner_(owner), video_(video) {}
        void OnTrackOpen() override { owner_->setTrackOpen(video_, true); }
        void OnTrackClosed(Track::CloseReason) override { owner_->setTrackOpen(video_, false); }
        void OnSessionIdChanged(SessionId id) override { owner_->setTrackSession(video_, id); }
        void OnAppendError(OperationResult result) override {
            owner_->setAppendError(static_cast<int>(result));
        }
    private:
        LocalEmssTest* owner_;
        bool video_;
    };

    int start(const uint8_t* videoData, size_t videoSize, const char* videoIndex,
              const uint8_t* audioData, size_t audioSize, const char* audioIndex,
              int audioCodec, int audioBackend, int audioChannels,
              int requestedOutputChannels, const char* channelLayoutName, const char* playbackMode,
              int opticalOutputEnabled) {
        if (m_state.load() == kStarting || m_state.load() == kRunning ||
            m_state.load() == kStopping) return -1;
        if (audioBackend != 0) return -2;
        if (audioCodec != 1 && audioCodec != 2) return -3;
        if (audioChannels != 6) return -4;
        if (requestedOutputChannels != 2 && requestedOutputChannels != 6 &&
            requestedOutputChannels != 8) return -4;
        if (!playbackMode || !channelLayoutName) return -5;

        ml_audio_playback_mode requestedMode;
        if (!parseAudioPlaybackMode(playbackMode, requestedMode)) return -22;

        m_workerFinished.store(false);
        m_stopRequested.store(false);
        m_events.reset();
        m_audioCodecData.clear();
        m_opusPreSkipSamples = 0;
        m_convertedAudioData.clear();
        if (g_Instance == nullptr) return -5;
        m_upmixEnabled = g_Instance->IsSurroundUpmixEnabled();
        m_convertedAudioPackets.clear();
        m_audioAddDone = false;
        m_videoAddDone = false;
        m_openDone = false;
        m_playDone = false;
        m_closeDone = false;
        m_openRequested = false;
        m_events.clear_append_error();
        m_error.clear();
        m_workerResult = -1;

        const char* expectedAudioCodec = audioCodec == 1 ? "ac3" : "opus";
        if (!parseIndex(videoIndex, videoData, videoSize, "h264",
                        ML_LOCAL_TEST_VIDEO, m_videoData, m_videoPackets) ||
            !parseIndex(audioIndex, audioData, audioSize, expectedAudioCodec,
                        ML_LOCAL_TEST_AUDIO, m_audioData, m_audioPackets,
                        audioCodec == 2 ? &m_audioCodecData : nullptr,
                        audioCodec == 2 ? &m_opusPreSkipSamples : nullptr)) {
            return -6;
        }
        if (!parseVideoDescription(m_videoData, m_videoPackets, m_videoDescription))
            return -7;

        // EMSS timestamps must share one non-negative timeline. Keep the
        // original A/V offset by subtracting the earliest decode/presentation
        // timestamp across both streams, as the ESPlus path does.
        if (m_videoPackets.empty() || m_audioPackets.empty()) return -20;
        int64_t timestampOriginUs = std::min(
            std::min(m_videoPackets.front().pts_us, m_videoPackets.front().dts_us),
            std::min(m_audioPackets.front().pts_us, m_audioPackets.front().dts_us));
        // Do not assume the first packet carries the minimum PTS: reordered
        // video and container edit lists can place a later packet earlier.
        for (const auto& packet : m_videoPackets) {
            timestampOriginUs = std::min(timestampOriginUs,
                std::min(packet.pts_us, packet.dts_us));
        }
        for (const auto& packet : m_audioPackets) {
            timestampOriginUs = std::min(timestampOriginUs,
                std::min(packet.pts_us, packet.dts_us));
        }
        for (auto& packet : m_videoPackets) {
            if (timestampOriginUs < 0 &&
                (packet.pts_us > INT64_MAX + timestampOriginUs ||
                 packet.dts_us > INT64_MAX + timestampOriginUs))
                return -21;
            packet.pts_us -= timestampOriginUs;
            packet.dts_us -= timestampOriginUs;
        }
        for (auto& packet : m_audioPackets) {
            if (timestampOriginUs < 0 &&
                (packet.pts_us > INT64_MAX + timestampOriginUs ||
                 packet.dts_us > INT64_MAX + timestampOriginUs))
                return -21;
            packet.pts_us -= timestampOriginUs;
            packet.dts_us -= timestampOriginUs;
        }

        const auto version = samsung::wasm::EmssVersionInfo::Create();
        if (!version.has_emss && !version.has_legacy_emss) return -10;

        ml_audio_route_request routeRequest{};
        ml_audio_route_capabilities routeCapabilities{};
        routeRequest.engine = ML_AUDIO_ENGINE_EMSS;
        routeRequest.source = audioCodec == 1
            ? ML_AUDIO_SOURCE_AC3_51 : ML_AUDIO_SOURCE_OPUS_51;
        routeRequest.playback_mode = requestedMode;
        routeRequest.dolby_passthrough_enabled = opticalOutputEnabled != 0;
        routeRequest.channels = audioChannels;
        routeRequest.sample_rate = kSampleRate;
        routeRequest.requested_output_channels = requestedOutputChannels;
        ml_audio_channel_layout routeChannelLayout = ML_AUDIO_LAYOUT_DEFAULT;
        if (!parseChannelLayout(channelLayoutName, m_channelLayout,
                                routeChannelLayout)) return -11;
        routeRequest.channel_layout = routeChannelLayout;
        m_routeChannelLayout = routeChannelLayout;
        routeCapabilities.emss_decoding_mode = version.has_decoding_mode
            ? ML_AUDIO_CAP_AVAILABLE : ML_AUDIO_CAP_UNAVAILABLE;
        routeCapabilities.opus_decoder = ML_AUDIO_CAP_AVAILABLE;
        routeCapabilities.ac3_decoder = ML_AUDIO_CAP_AVAILABLE;
        routeCapabilities.eac3_encoder = ML_AUDIO_CAP_AVAILABLE;
        const ml_audio_route_status routeStatus =
            ml_audio_resolve_route(&routeRequest, &routeCapabilities, &m_audioRoute);
        if (routeStatus != ML_AUDIO_ROUTE_OK) return -23;
        if (m_audioRoute.processing != ML_AUDIO_PROCESS_NONE ||
            (m_audioRoute.output_format != ML_AUDIO_OUTPUT_OPUS &&
             m_audioRoute.output_format != ML_AUDIO_OUTPUT_AC3)) {
            // The resolver's decision is authoritative. Until the matching
            // packet converter is attached to this worker, fail rather than
            // feeding the original compressed packets into a different route.
            return -24;
        }

        m_supportsAsyncAddTrack = version.has_decoding_mode;
        m_audioCodec = audioCodec;
        m_audioChannels = m_audioRoute.output_channels;

        m_audioDecodingMode = m_audioRoute.decoding_mode ==
            ML_AUDIO_DECODING_HARDWARE_FALLBACK
            ? samsung::wasm::DecodingMode::kHardwareWithFallback
            : (m_audioRoute.decoding_mode == ML_AUDIO_DECODING_SOFTWARE
                ? samsung::wasm::DecodingMode::kSoftware
                : samsung::wasm::DecodingMode::kHardware);

        m_media.reset(new samsung::html::HTMLMediaElement("wasm_module"));
        m_source.reset(new Source(Source::LatencyMode::kLow,
                                  Source::RenderingMode::kMediaElement));
        if (!m_source->IsValid()) {
            resetObjectsOnMainThread();
            return -13;
        }
        auto listenerResult = m_source->SetListener(this);
        if (!listenerResult) {
            resetObjectsOnMainThread();
            return -14;
        }
        auto attachResult = m_media->SetSrc(m_source.get());
        if (!attachResult) {
            resetObjectsOnMainThread();
            return -15;
        }

        if (ml_local_test_feeder_init(&m_feeder) != 0) {
            resetObjectsOnMainThread();
            return -16;
        }
        m_feederInitialized.store(true, std::memory_order_release);

        m_state.store(kStarting);
        if (pthread_create(&m_worker, nullptr, workerEntry, this) != 0) {
            m_state.store(kFailed);
            ml_local_test_feeder_destroy(&m_feeder);
            m_feederInitialized.store(false, std::memory_order_release);
            resetObjectsOnMainThread();
            return -17;
        }
        m_workerStarted = true;
        m_polling = true;
        emscripten_async_call(poll, this, 20);
        return 0;
    }

    void stop() {
        const int state = m_state.load();
        if (state != kStarting && state != kRunning && state != kStopping) return;
        m_state.store(kStopping);
        m_stopRequested.store(true);
        if (m_feederInitialized.load(std::memory_order_acquire))
            (void)ml_local_test_feeder_stop(&m_feeder);
        m_changed.notify_all();
    }

    int state() const { return m_state.load(); }

    size_t copyError(char* buffer, size_t capacity) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const size_t length = m_error.size();
        if (buffer && capacity > 0) {
            const size_t copied = std::min(length, capacity - 1);
            if (copied) std::memcpy(buffer, m_error.data(), copied);
            buffer[copied] = 0;
        }
        return length;
    }

    void OnSourceOpen() override {
        m_events.source_opened();
        m_changed.notify_all();
    }
    void OnSourceOpenPending() override {
        m_events.source_not_open();
        m_changed.notify_all();
    }
    void OnSourceClosed() override {
        m_events.source_not_open();
        m_events.source_closed();
        m_changed.notify_all();
    }
    void OnSourceDetached() override {
        m_events.source_not_open();
        m_changed.notify_all();
    }
    void OnSourceEnded() override {
        m_events.source_not_open();
        m_changed.notify_all();
    }

private:
    static void* workerEntry(void* context) {
        static_cast<LocalEmssTest*>(context)->workerLoop();
        return nullptr;
    }

    static void poll(void* context) {
        auto* self = static_cast<LocalEmssTest*>(context);
        if (!self->m_workerFinished.load()) {
            if (self->m_polling) emscripten_async_call(poll, self, 20);
            return;
        }
        // Never detach or destroy an EMSS source while Close is still pending.
        // A timeout leaves the object alive until OnSourceClosed is observed.
        if (self->m_source && self->m_openRequested &&
            !self->m_events.source_is_closed()) {
            self->m_state.store(kStopping);
            if (self->m_polling) emscripten_async_call(poll, self, 20);
            return;
        }

        if (self->m_workerStarted) {
            pthread_join(self->m_worker, nullptr);
            self->m_workerStarted = false;
        }
        self->resetObjectsOnMainThread();
        if (self->m_feederInitialized.load(std::memory_order_acquire)) {
            ml_local_test_feeder_destroy(&self->m_feeder);
            self->m_feederInitialized = false;
        }
        std::vector<uint8_t>().swap(self->m_videoData);
        std::vector<uint8_t>().swap(self->m_audioData);
        std::vector<ml_local_test_packet>().swap(self->m_videoPackets);
        std::vector<ml_local_test_packet>().swap(self->m_audioPackets);
        self->m_state.store(self->m_workerResult == 0 ? kFinished : kFailed);
        self->m_polling = false;
    }

    void resetObjectsOnMainThread() {
        if (m_media) {
            (void)m_media->SetSrc(nullptr);
        }
        m_audioTrack = Track();
        m_videoTrack = Track();
        m_audioListener.reset();
        m_videoListener.reset();
        m_source.reset();
        m_media.reset();
    }

    void setError(const char* message, int code = -1) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_error.empty()) {
            m_error = message ? message : "unknown";
            m_workerResult = code;
        }
        m_changed.notify_all();
    }

    void setTrackOpen(bool video, bool open) {
        if (video) m_events.track_opened(true, open);
        else m_events.track_opened(false, open);
        m_changed.notify_all();
    }

    void setTrackSession(bool video, SessionId id) {
        if (video) {
            m_events.session_changed(true, static_cast<uint64_t>(id));
            m_events.session_ready(true);
        } else {
            m_events.session_changed(false, static_cast<uint64_t>(id));
            m_events.session_ready(false);
        }
        m_changed.notify_all();
    }

    void setAppendError(int result) {
        m_events.append_error(result);
        if (m_feederInitialized.load(std::memory_order_acquire))
            (void)ml_local_test_feeder_stop(&m_feeder);
        m_changed.notify_all();
    }

    bool waitFor(const std::function<bool()>& condition, int timeoutMs) {
        std::unique_lock<std::mutex> lock(m_mutex);
        const bool signaled = m_changed.wait_for(
            lock, std::chrono::milliseconds(timeoutMs),
            [this, &condition] { return m_stopRequested.load() || condition(); });
        return signaled && !m_stopRequested.load() && condition();
    }

    bool prepareAudioRoute() {
        if (m_audioRoute.output_format == ML_AUDIO_OUTPUT_NONE) {
            setError("audio_output_disabled");
            return false;
        }
        if (m_audioRoute.processing == ML_AUDIO_PROCESS_NONE) return true;
        if (m_audioCodec != 2 || m_audioPackets.empty() ||
            m_audioCodecData.empty()) {
            setError("audio_conversion_input_unavailable");
            return false;
        }

        const int64_t frameSamplesNumerator =
            m_audioPackets.front().duration_us * kSampleRate;
        if (frameSamplesNumerator <= 0 ||
            frameSamplesNumerator % 1000000 != 0) {
            setError("opus_frame_duration_invalid");
            return false;
        }

        OPUS_MULTISTREAM_CONFIGURATION opusConfig{};
        const int samplesPerFrame = static_cast<int>(
            frameSamplesNumerator / 1000000);
        if (!buildOpusConfigurationFromHead(
                m_audioCodecData, samplesPerFrame, opusConfig)) {
            setError("opus_configuration_invalid");
            return false;
        }

        struct OutputPacket {
            size_t offset;
            size_t size;
            int64_t ptsUs;
            int64_t durationUs;
        };
        std::vector<OutputPacket> output;
        m_convertedAudioData.clear();
        m_convertedAudioPackets.clear();

        const auto appendOutput = [&](const uint8_t* bytes, size_t size,
                                      int64_t ptsUs, int64_t durationUs) {
            if (!bytes || size == 0 ||
                size > std::numeric_limits<size_t>::max() -
                    m_convertedAudioData.size()) return false;
            const size_t offset = m_convertedAudioData.size();
            m_convertedAudioData.insert(m_convertedAudioData.end(),
                                        bytes, bytes + size);
            output.push_back({offset, size, ptsUs, durationUs});
            return true;
        };

        if (m_audioRoute.processing == ML_AUDIO_PROCESS_OPUS_TO_PCM) {
            const DolbyOpusOutputLayout layout =
                toDolbyOpusOutputLayout(m_channelLayout);
            if (!m_opusPcmDecoder.InitializeOpus(
                    kSampleRate, opusConfig.channelCount,
                    m_audioRoute.output_channels, opusConfig.streams,
                    opusConfig.coupledStreams, opusConfig.mapping,
                    layout, m_opusPreSkipSamples)) {
                setError("opus_pcm_decoder_init_failed");
                return false;
            }
            m_opusPcmDecoder.SetUpmixEnabled(m_upmixEnabled);

            for (size_t i = 0; i < m_audioPackets.size(); ++i) {
                if (m_stopRequested.load()) return false;
                const auto& input = m_audioPackets[i];
                if (input.size > static_cast<size_t>(INT_MAX)) {
                    setError("opus_packet_too_large");
                    return false;
                }
                std::vector<int16_t> pcm;
                int samplesPerChannel = 0;
                if (!m_opusPcmDecoder.Decode(
                        input.data, static_cast<int>(input.size), pcm,
                        samplesPerChannel, input.skip_samples,
                        input.discard_padding_samples)) {
                    setError("opus_pcm_decode_failed",
                             static_cast<int>(i));
                    return false;
                }
                if (samplesPerChannel <= 0) continue;
                const size_t expectedSamples =
                    static_cast<size_t>(samplesPerChannel) *
                    static_cast<size_t>(m_audioRoute.output_channels);
                if (pcm.size() != expectedSamples) {
                    setError("opus_pcm_sample_count_mismatch",
                             static_cast<int>(i));
                    return false;
                }
                const uint64_t trimSamples =
                    static_cast<uint64_t>(input.skip_samples) +
                    (i == 0 ? m_opusPreSkipSamples : 0);
                const int64_t ptsUs = input.pts_us +
                    samplesToMicroseconds(trimSamples);
                const int64_t durationUs =
                    samplesToMicroseconds(static_cast<uint64_t>(samplesPerChannel));
                if (!appendOutput(
                        reinterpret_cast<const uint8_t*>(pcm.data()),
                        pcm.size() * sizeof(int16_t), ptsUs, durationUs)) {
                    setError("opus_pcm_output_allocation_failed");
                    return false;
                }
            }
        } else if (m_audioRoute.processing == ML_AUDIO_PROCESS_OPUS_TO_EAC3) {
            const bool useBackSurround =
                m_routeChannelLayout != ML_AUDIO_LAYOUT_NORMAL;
            if (!m_opusDolbyTranscoder.Initialize(
                    &opusConfig, m_audioRoute.output_channels,
                    useBackSurround, true, m_opusPreSkipSamples)) {
                setError("opus_eac3_transcoder_init_failed");
                return false;
            }
            m_opusDolbyTranscoder.SetUpmixEnabled(m_upmixEnabled);
            const int frameSamples = m_opusDolbyTranscoder.GetOutputFrameSamples();
            if (frameSamples <= 0) {
                setError("eac3_encoder_frame_size_invalid");
                return false;
            }
            const auto& first = m_audioPackets.front();
            const int64_t firstValidPts = first.pts_us +
                samplesToMicroseconds(
                    static_cast<uint64_t>(m_opusPreSkipSamples) +
                    first.skip_samples);
            uint64_t outputFrameIndex = 0;
            for (size_t i = 0; i < m_audioPackets.size(); ++i) {
                if (m_stopRequested.load()) return false;
                const auto& input = m_audioPackets[i];
                if (input.size > static_cast<size_t>(INT_MAX)) {
                    setError("opus_packet_too_large");
                    return false;
                }
                std::vector<std::vector<uint8_t>> encoded;
                if (!m_opusDolbyTranscoder.Transcode(
                        input.data, static_cast<int>(input.size), encoded,
                        input.skip_samples, input.discard_padding_samples)) {
                    setError("opus_eac3_transcode_failed",
                             static_cast<int>(i));
                    return false;
                }
                for (const auto& packet : encoded) {
                    const int64_t ptsUs = firstValidPts +
                        samplesToMicroseconds(outputFrameIndex *
                            static_cast<uint64_t>(frameSamples));
                    const int64_t durationUs =
                        samplesToMicroseconds(static_cast<uint64_t>(frameSamples));
                    if (!appendOutput(packet.data(), packet.size(),
                                      ptsUs, durationUs)) {
                        setError("eac3_output_allocation_failed");
                        return false;
                    }
                    ++outputFrameIndex;
                }
            }
        } else {
            setError("audio_processing_not_supported",
                     static_cast<int>(m_audioRoute.processing));
            return false;
        }

        if (output.empty()) {
            setError("audio_conversion_produced_no_packets");
            return false;
        }
        m_convertedAudioPackets.reserve(output.size());
        for (const auto& descriptor : output) {
            ml_local_test_packet packet{};
            packet.stream = ML_LOCAL_TEST_AUDIO;
            packet.data = m_convertedAudioData.data() + descriptor.offset;
            packet.size = descriptor.size;
            packet.pts_us = descriptor.ptsUs;
            packet.dts_us = descriptor.ptsUs;
            packet.duration_us = descriptor.durationUs;
            packet.keyframe = 0;
            m_convertedAudioPackets.push_back(packet);
        }
        return true;
    }

    bool addAudioTrack() {
        const bool outputAc3 = m_audioRoute.output_format == ML_AUDIO_OUTPUT_AC3;
        const bool outputEac3 = m_audioRoute.output_format == ML_AUDIO_OUTPUT_EAC3;
        const bool outputPcm = m_audioRoute.output_format == ML_AUDIO_OUTPUT_PCM_S16;
        const bool outputOpus = m_audioRoute.output_format == ML_AUDIO_OUTPUT_OPUS;
        const char* mime = outputAc3 ? "audio/mp4; codecs=\"ac-3\""
            : outputEac3 ? "audio/mp4; codecs=\"ec-3\""
            : outputPcm ? "audio/webm; codecs=\"pcm\""
            : outputOpus ? "audio/webm; codecs=\"opus\"" : nullptr;
        if (!mime) {
            setError("audio_output_format_not_supported",
                     static_cast<int>(m_audioRoute.output_format));
            return false;
        }
        const auto sampleFormat = outputAc3
            ? samsung::wasm::SampleFormat::kAc3
            : outputEac3 ? samsung::wasm::SampleFormat::kEac3
            : outputPcm ? samsung::wasm::SampleFormat::kS16
            : samsung::wasm::SampleFormat::kPlanarF32;
        const auto& codecData = outputOpus ? m_audioCodecData : m_emptyCodecData;
        const samsung::wasm::ElementaryAudioTrackConfig config{
            mime, codecData, m_audioDecodingMode, sampleFormat, m_channelLayout, kSampleRate
        };

        if (m_supportsAsyncAddTrack) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_audioAddDone = false;
                m_audioAddResult = static_cast<int>(OperationResult::kInvalidState);
            }
            auto request = m_source->AddTrack(config,
                [this](OperationResult result, Track track) {
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_audioAddResult = static_cast<int>(result);
                        if (result == OperationResult::kSuccess)
                            m_audioTrack = std::move(track);
                        m_audioAddDone = true;
                    }
                    m_changed.notify_all();
                });
            if (!request) {
                setError("audio_add_request_rejected",
                         static_cast<int>(request.operation_result));
                return false;
            }
            if (!waitFor([this] { return m_audioAddDone; }, kSetupTimeoutMs)) {
                setError("audio_add_timeout");
                return false;
            }
            if (m_audioAddResult != static_cast<int>(OperationResult::kSuccess)) {
                setError("audio_add_failed", m_audioAddResult);
                return false;
            }
        } else {
            auto result = m_source->AddTrack(config);
            if (!result) {
                setError("audio_add_failed", static_cast<int>(result.operation_result));
                return false;
            }
            m_audioTrack = std::move(*result);
        }

        m_audioListener.reset(new TrackEvents(this, false));
        auto listenerResult = m_audioTrack.SetListener(m_audioListener.get());
        if (!listenerResult) {
            setError("audio_listener_failed",
                     static_cast<int>(listenerResult.operation_result));
            return false;
        }
        auto session = m_audioTrack.GetSessionId();
        if (!session) {
            setError("audio_session_id_failed", static_cast<int>(session.operation_result));
            return false;
        }
        m_events.session_changed(false, static_cast<uint64_t>(*session));
        m_events.session_ready(false);
        return true;
    }

    bool addVideoTrack() {
        const samsung::wasm::ElementaryVideoTrackConfig config{
            m_videoDescription.mime, {},
            samsung::wasm::DecodingMode::kHardware,
            static_cast<uint32_t>(m_videoDescription.width),
            static_cast<uint32_t>(m_videoDescription.height),
            static_cast<uint32_t>(m_videoDescription.fps), 1
        };

        if (m_supportsAsyncAddTrack) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_videoAddDone = false;
                m_videoAddResult = static_cast<int>(OperationResult::kInvalidState);
            }
            auto request = m_source->AddTrack(config,
                [this](OperationResult result, Track track) {
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_videoAddResult = static_cast<int>(result);
                        if (result == OperationResult::kSuccess)
                            m_videoTrack = std::move(track);
                        m_videoAddDone = true;
                    }
                    m_changed.notify_all();
                });
            if (!request) {
                setError("video_add_request_rejected",
                         static_cast<int>(request.operation_result));
                return false;
            }
            if (!waitFor([this] { return m_videoAddDone; }, kSetupTimeoutMs)) {
                setError("video_add_timeout");
                return false;
            }
            if (m_videoAddResult != static_cast<int>(OperationResult::kSuccess)) {
                setError("video_add_failed", m_videoAddResult);
                return false;
            }
        } else {
            auto result = m_source->AddTrack(config);
            if (!result) {
                setError("video_add_failed", static_cast<int>(result.operation_result));
                return false;
            }
            m_videoTrack = std::move(*result);
        }

        m_videoListener.reset(new TrackEvents(this, true));
        auto listenerResult = m_videoTrack.SetListener(m_videoListener.get());
        if (!listenerResult) {
            setError("video_listener_failed",
                     static_cast<int>(listenerResult.operation_result));
            return false;
        }
        auto session = m_videoTrack.GetSessionId();
        if (!session) {
            setError("video_session_id_failed", static_cast<int>(session.operation_result));
            return false;
        }
        m_events.session_changed(true, static_cast<uint64_t>(*session));
        m_events.session_ready(true);
        return true;
    }

    bool openAndPlay() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_openDone = false;
            m_openResult = static_cast<int>(OperationResult::kInvalidState);
        }
        auto openRequest = m_source->Open([this](OperationResult result) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_openResult = static_cast<int>(result);
                m_openDone = true;
            }
            m_changed.notify_all();
        });
        if (!openRequest) {
            setError("source_open_request_rejected",
                     static_cast<int>(openRequest.operation_result));
            return false;
        }
        m_openRequested = true;
        if (!waitFor([this] {
                return m_openDone &&
                    (m_openResult != static_cast<int>(OperationResult::kSuccess) ||
                     (m_events.source_is_open() && m_events.track_is_open(false) && m_events.track_is_open(true) &&
                      m_events.session_is_ready(false) && m_events.session_is_ready(true)));
            }, kSetupTimeoutMs)) {
            setError("source_or_track_open_timeout");
            return false;
        }
        if (m_openResult != static_cast<int>(OperationResult::kSuccess)) {
            setError("source_open_callback_failed", m_openResult);
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_playDone = false;
            m_playResult = static_cast<int>(OperationResult::kInvalidState);
        }
        auto playRequest = m_media->Play([this](OperationResult result) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_playResult = static_cast<int>(result);
                m_playDone = true;
            }
            m_changed.notify_all();
        });
        if (!playRequest) {
            setError("media_play_request_rejected",
                     static_cast<int>(playRequest.operation_result));
            return false;
        }
        if (!waitFor([this] { return m_playDone; }, 5000)) {
            setError("media_play_timeout");
            return false;
        }
        if (m_playResult != static_cast<int>(OperationResult::kSuccess)) {
            setError("media_play_failed", m_playResult);
            return false;
        }
        return true;
    }

    static int submitPacket(void* opaque, const ml_local_test_packet* packet) {
        auto* self = static_cast<LocalEmssTest*>(opaque);
        if (!packet) return -1;

        if (packet->stream == ML_LOCAL_TEST_VIDEO) {
            samsung::wasm::ElementaryMediaPacket emssPacket{
                Seconds{static_cast<double>(packet->pts_us) / 1000000.0},
                Seconds{static_cast<double>(packet->dts_us) / 1000000.0},
                Seconds{static_cast<double>(packet->duration_us) / 1000000.0},
                packet->keyframe != 0, packet->size,
                const_cast<unsigned char*>(packet->data),
                static_cast<uint32_t>(self->m_videoDescription.width),
                static_cast<uint32_t>(self->m_videoDescription.height),
                static_cast<uint32_t>(self->m_videoDescription.fps), 1,
                static_cast<SessionId>(self->m_events.session_id(true))
            };
            auto result = self->m_videoTrack.AppendPacketAsync(emssPacket);
            return result ? 0 : static_cast<int>(result.operation_result);
        }

        samsung::wasm::ElementaryMediaPacket emssPacket{
            Seconds{static_cast<double>(packet->pts_us) / 1000000.0},
            Seconds{static_cast<double>(packet->dts_us) / 1000000.0},
            Seconds{static_cast<double>(packet->duration_us) / 1000000.0},
            packet->keyframe != 0, packet->size,
            const_cast<unsigned char*>(packet->data),
            0, 0, 0, 1, static_cast<SessionId>(self->m_events.session_id(false))
        };
        auto result = self->m_audioTrack.AppendPacketAsync(emssPacket);
        return result ? 0 : static_cast<int>(result.operation_result);
    }

    bool closeSource() {
        if (!m_source || !m_openRequested || m_events.source_is_closed()) return true;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_closeDone = false;
            m_closeResult = static_cast<int>(OperationResult::kInvalidState);
        }
        auto closeRequest = m_source->Close([this](OperationResult result) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_closeResult = static_cast<int>(result);
                m_closeDone = true;
            }
            m_changed.notify_all();
        });
        if (!closeRequest) {
            if (m_events.source_is_closed()) return true;
            setError("source_close_request_rejected",
                     static_cast<int>(closeRequest.operation_result));
            return false;
        }

        std::unique_lock<std::mutex> lock(m_mutex);
        const bool closed = m_changed.wait_for(
            lock, std::chrono::milliseconds(kSetupTimeoutMs), [this] {
                return m_closeDone &&
                    (m_closeResult != static_cast<int>(OperationResult::kSuccess) ||
                     m_events.source_is_closed());
            });
        if (!closed || m_closeResult != static_cast<int>(OperationResult::kSuccess) ||
            !m_events.source_is_closed()) {
            if (m_error.empty()) {
                m_error = "source_close_failed";
                m_workerResult = m_closeResult;
            }
            return false;
        }
        return true;
    }

    void workerLoop() {
        bool ok = prepareAudioRoute() && addAudioTrack() &&
            addVideoTrack() && openAndPlay();
        if (ok && !m_stopRequested.load()) {
            ml_local_test_feeder_config config{};
            config.video = m_videoPackets.data();
            config.video_count = m_videoPackets.size();
            const auto& audioPackets = m_convertedAudioPackets.empty()
                ? m_audioPackets : m_convertedAudioPackets;
            config.audio = audioPackets.data();
            config.audio_count = audioPackets.size();
            config.submit = submitPacket;
            config.userdata = this;
            if (ml_local_test_feeder_start(&m_feeder, &config) != 0) {
                setError("feeder_start_failed");
                ok = false;
            } else {
                int expectedState = kStarting;
                (void)m_state.compare_exchange_strong(expectedState, kRunning);
                if (ml_local_test_feeder_join(&m_feeder) != 0) {
                    setError("feeder_join_failed");
                    ok = false;
                } else if (m_feeder.result < 0) {
                    setError("packet_append_failed", m_feeder.result);
                    ok = false;
                }
            }
        }

        const bool closed = closeSource();
        if (!closed) ok = false;
        m_opusPcmDecoder.Cleanup();
        m_opusDolbyTranscoder.Cleanup();
        if (m_events.append_error_code() != 0 && m_workerResult == -1) {
            setError("asynchronous_packet_append_failed", m_events.append_error_code());
            ok = false;
        }
        if (closed && (ok || m_stopRequested.load())) m_workerResult = 0;
        else if (m_workerResult == -1) m_workerResult = -18;
        m_workerFinished.store(true);
    }

    std::atomic<int> m_state{kIdle};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_workerFinished{false};
    EmssLifecycleEvents<SessionId> m_events;

    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::string m_error;
    int m_workerResult{-1};
    int m_audioAddResult{-1};
    int m_videoAddResult{-1};
    int m_openResult{-1};
    int m_playResult{-1};
    int m_closeResult{-1};
    bool m_audioAddDone{false};
    bool m_videoAddDone{false};
    bool m_openDone{false};
    bool m_playDone{false};
    bool m_closeDone{false};
    bool m_openRequested{false};

    pthread_t m_worker{};
    bool m_workerStarted{false};
    bool m_polling{false};
    std::atomic<bool> m_feederInitialized{false};
    bool m_supportsAsyncAddTrack{false};

    int m_audioCodec{0};
    int m_audioChannels{0};
    ml_audio_route_result m_audioRoute{};
    uint16_t m_opusPreSkipSamples{0};
    std::vector<uint8_t> m_audioCodecData;
    const std::vector<uint8_t> m_emptyCodecData;
    ml_audio_channel_layout m_routeChannelLayout{ML_AUDIO_LAYOUT_DEFAULT};
    bool m_upmixEnabled{false};
    DolbySoftwareDecoder m_opusPcmDecoder;
    OpusDolbyTranscoder m_opusDolbyTranscoder;
    std::vector<uint8_t> m_convertedAudioData;
    std::vector<ml_local_test_packet> m_convertedAudioPackets;
    samsung::wasm::ChannelLayout m_channelLayout{
        samsung::wasm::ChannelLayout::kStereo};
    samsung::wasm::DecodingMode m_audioDecodingMode{
        samsung::wasm::DecodingMode::kHardware};
    VideoDescription m_videoDescription;

    std::vector<uint8_t> m_videoData;
    std::vector<uint8_t> m_audioData;
    std::vector<ml_local_test_packet> m_videoPackets;
    std::vector<ml_local_test_packet> m_audioPackets;

    std::unique_ptr<samsung::html::HTMLMediaElement> m_media;
    std::unique_ptr<Source> m_source;
    std::unique_ptr<TrackEvents> m_audioListener;
    std::unique_ptr<TrackEvents> m_videoListener;
    Track m_audioTrack;
    Track m_videoTrack;
    ml_local_test_feeder m_feeder{};
};

LocalEmssTest g_localEmssTest;

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE int ml_local_emss_test_start(
    const uint8_t* video_data, size_t video_size, const char* video_index_json,
    const uint8_t* audio_data, size_t audio_size, const char* audio_index_json,
    int audio_codec, int audio_backend, int audio_channels,
    int requested_output_channels, const char* dolby_channel_layout, const char* audio_playback_mode,
    int optical_output_enabled) {
    return g_localEmssTest.start(
        video_data, video_size, video_index_json,
        audio_data, audio_size, audio_index_json,
        audio_codec, audio_backend, audio_channels,
        requested_output_channels, dolby_channel_layout, audio_playback_mode, optical_output_enabled);
}

EMSCRIPTEN_KEEPALIVE void ml_local_emss_test_stop(void) {
    g_localEmssTest.stop();
}

EMSCRIPTEN_KEEPALIVE int ml_local_emss_test_state(void) {
    return g_localEmssTest.state();
}

EMSCRIPTEN_KEEPALIVE size_t ml_local_emss_test_get_error(char* buffer, size_t capacity) {
    return g_localEmssTest.copyError(buffer, capacity);
}

}
