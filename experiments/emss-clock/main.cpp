#include <emscripten.h>
#include <samsung/html/html_media_element.h>
#include <samsung/wasm/elementary_media_stream_source.h>
#include <samsung/wasm/elementary_media_stream_source_listener.h>
#include <samsung/wasm/elementary_media_packet.h>
#include <samsung/wasm/elementary_video_track_config.h>
#include <samsung/wasm/elementary_audio_track_config.h>
#include <samsung/wasm/elementary_media_track.h>
#include <samsung/wasm/emss_version_info.h>
#include <samsung/wasm/operation_result.h>
#include <chrono>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <algorithm>
#include <limits>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;
using Seconds = samsung::wasm::Seconds;
using Source = samsung::wasm::ElementaryMediaStreamSource;
using OperationResult = samsung::wasm::OperationResult;

namespace {
const char* trackTypeName(samsung::wasm::ElementaryMediaTrack::TrackType type) {
    using TrackType = samsung::wasm::ElementaryMediaTrack::TrackType;
    switch (type) {
        case TrackType::kAudio: return "kAudio";
        case TrackType::kVideo: return "kVideo";
        case TrackType::kUnknown: return "kUnknown";
        default: return "kUnknownValue";
    }
}

const char* operationResultName(OperationResult result) {
    switch (result) {
        case OperationResult::kSuccess: return "kSuccess";
        case OperationResult::kInvalidObject: return "kInvalidObject";
        case OperationResult::kInvalidArgument: return "kInvalidArgument";
        case OperationResult::kInvalidState: return "kInvalidState";
        case OperationResult::kListenerAlreadySet: return "kListenerAlreadySet";
        case OperationResult::kNoSuchListener: return "kNoSuchListener";
        case OperationResult::kNotAllowedOnCurrentThread: return "kNotAllowedOnCurrentThread";
        case OperationResult::kNotSupported: return "kNotSupported";
        case OperationResult::kAlreadyDestroyed: return "kAlreadyDestroyed";
        case OperationResult::kAlreadyInProgress: return "kAlreadyInProgress";
        case OperationResult::kCloseInProgress: return "kCloseInProgress";
        case OperationResult::kNotAllowedInCurrentMode: return "kNotAllowedInCurrentMode";
        case OperationResult::kNoTracksAttached: return "kNoTracksAttached";
        case OperationResult::kOpenInProgress: return "kOpenInProgress";
        case OperationResult::kPlaybackStateChangeInProgress: return "kPlaybackStateChangeInProgress";
        case OperationResult::kSourceMustBeClosed: return "kSourceMustBeClosed";
        case OperationResult::kSourceNotAttached: return "kSourceNotAttached";
        case OperationResult::kTimestampsExceedDuration: return "kTimestampsExceedDuration";
        default: return "kUnknownOperationResult";
    }
}

const char* readyStateName(Source::ReadyState state) {
    switch (state) {
        case Source::ReadyState::kDetached: return "kDetached";
        case Source::ReadyState::kClosed: return "kClosed";
        case Source::ReadyState::kOpenPending: return "kOpenPending";
        case Source::ReadyState::kOpen: return "kOpen";
        case Source::ReadyState::kEnded: return "kEnded";
        default: return "kUnknownReadyState";
    }
}

const char* mediaReadyStateName(samsung::html::HTMLMediaElement::ReadyState state) {
    switch (state) {
        case samsung::html::HTMLMediaElement::ReadyState::kHaveNothing: return "kHaveNothing";
        case samsung::html::HTMLMediaElement::ReadyState::kHaveMetadata: return "kHaveMetadata";
        case samsung::html::HTMLMediaElement::ReadyState::kHaveCurrentData: return "kHaveCurrentData";
        case samsung::html::HTMLMediaElement::ReadyState::kHaveFutureData: return "kHaveFutureData";
        case samsung::html::HTMLMediaElement::ReadyState::kHaveEnoughData: return "kHaveEnoughData";
        default: return "kUnknownMediaReadyState";
    }
}


constexpr int kSampleRate = 48000;
constexpr int kAudioFrames = 960;
constexpr size_t kAudioPacketCount = 500;
constexpr int64_t kVideoTimeScale = 60000;
constexpr int64_t kAudioPacketDurationTicks = 1200;
constexpr int64_t kAudioDurationUs = 20000;
constexpr int kVideoWidth = 1920;
constexpr int kVideoHeight = 1080;
constexpr int kVideoFps = 60;

struct VideoPacket {
    uint64_t offset;
    uint32_t size;
    int64_t pts;
    int64_t dts;
    int64_t duration;
    bool keyframe;
};

struct Step {
    bool video;
    size_t index;
    int64_t ptsTicks;
    int64_t scheduleUs;
};

int64_t ticksToUs(int64_t ticks) {
    return static_cast<int64_t>(std::llround(
        static_cast<double>(ticks) * 1000000.0 / kVideoTimeScale));
}

int64_t ticksToMsCeil(int64_t microseconds) {
    return (microseconds + 999) / 1000;
}

class Diagnostic final : public samsung::wasm::ElementaryMediaStreamSourceListener {
public:
    samsung::html::HTMLMediaElement media{"wasm_module"};
    std::unique_ptr<Source> source;
    samsung::wasm::ElementaryMediaTrack videoTrack;
    samsung::wasm::ElementaryMediaTrack audioTrack;
    std::vector<uint8_t> videoSample;
    std::vector<VideoPacket> videoPackets;
    std::vector<int16_t> pcm;
    std::vector<Step> steps;
    int64_t scenarioStartLocalUs = 0;
    Clock::time_point epoch{};
    std::atomic<bool> initialized{false};
    std::atomic<bool> sourceOpen{false};
    std::atomic<bool> sourceClosed{false};
    std::atomic<bool> sourceOpenPending{false};
    std::atomic<bool> setupStarted{false};
    std::atomic<bool> running{false};
    std::atomic<bool> trackStateSnapshotLogged{false};
    bool initStarted = false;
    bool supportsAsyncAddTrack = false;
    pthread_t videoThread{};
    std::mutex stateMutex;
    std::condition_variable stateChanged;
    std::mutex trackMutex;
    std::condition_variable trackAdded;
    bool trackAddCompleted = false;
    int trackAddResult = static_cast<int>(OperationResult::kInvalidState);
    size_t nextStep = 0;
    int sequence = 0;
    bool polling = false;
    std::atomic<bool> restartInProgress{false};
    std::atomic<bool> closingOldSource{false};
    std::atomic<bool> restartAttachReady{false};
    std::atomic<bool> closeCallbackCompleted{false};
    std::atomic<int> pendingScenario{0};
    uint64_t scenarioGeneration = 0;
    pthread_t restartThread{};

    struct ScenarioCallback {
        Diagnostic* self;
        uint64_t generation;
    };

    void logCallbackState(const char* eventName) {
        emit(std::string("event,") + eventName);
        if (source) logSourceState((std::string("callback_") + eventName).c_str());
        logMediaState((std::string("callback_") + eventName).c_str());
    }

    void OnSourceDetached() override {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            sourceOpen = false;
            sourceClosed = false;
        }
        logCallbackState("source_detached");
        stateChanged.notify_all();
    }
    void OnSourceOpen() override {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            sourceOpen = true;
            sourceOpenPending = false;
        }
        logCallbackState("source_open");
        stateChanged.notify_all();
        if (!polling) {
            polling = true;
            emscripten_async_call(poll, this, 20);
        }
    }
    void OnSourceOpenPending() override {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            sourceOpenPending = true;
        }
        logCallbackState("source_open_pending");
        stateChanged.notify_all();
    }
    void OnSourceClosed() override {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            sourceOpen = false;
            sourceClosed = true;
        }
        logCallbackState("source_closed");
        stateChanged.notify_all();
        if (!closingOldSource.load())
            emscripten_async_call(beginTrackSetup, this, 0);
    }
    void OnSourceEnded() override {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            sourceOpen = false;
        }
        logCallbackState("source_ended");
        stateChanged.notify_all();
    }

    void emit(const std::string& line) {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    }

    void logSourceState(const char* stage) {
        auto result = source->GetReadyState();
        if (result) {
            char line[192];
            std::snprintf(line, sizeof(line), "source_state,%s,%s,%d,0",
                stage, readyStateName(*result), static_cast<int>(*result));
            emit(line);
        } else {
            char line[192];
            std::snprintf(line, sizeof(line), "source_state,%s,error,%d,%d",
                stage, static_cast<int>(result.operation_result),
                static_cast<int>(result.operation_result));
            emit(line);
        }
    }

    void logMediaState(const char* stage) {
        char line[256];
        const bool valid = media.IsValid();
        const bool hasSrc = media.HasSrc();
        auto ready = media.GetReadyState();
        std::snprintf(line, sizeof(line), "media_state,%s,valid=%d,has_src=%d,ready=%s,ready_value=%d",
            stage, valid ? 1 : 0, hasSrc ? 1 : 0,
            ready ? mediaReadyStateName(*ready) : "error",
            ready ? static_cast<int>(*ready) : static_cast<int>(ready.operation_result));
        emit(line);

        auto srcResult = media.GetSrc();
        if (srcResult) {
            emit(std::string("media_src,") + stage + ",success," + *srcResult);
        } else {
            emit(std::string("media_src,") + stage + ",error," +
                 std::to_string(static_cast<int>(srcResult.operation_result)));
        }
    }

    static void logAssociationAfterTick(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        self->logMediaState("after_event_loop_tick");
        self->logSourceState("after_event_loop_tick");
    }

    static void beginTrackSetup(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        if (!self->sourceClosed.load() || self->setupStarted.exchange(true)) return;
        self->emit("setup,source_closed_confirmed");
        const int threadResult = pthread_create(&self->videoThread, nullptr, registerVideoTrack, self);
        if (threadResult != 0) {
            self->emit("error,pthread_create," + std::to_string(threadResult));
            return;
        }
        self->emit("thread,track_registration_worker_started");
    }

    static void* registerVideoTrack(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        pthread_detach(pthread_self());
        const samsung::wasm::ElementaryAudioTrackConfig audioConfig{
            "audio/webm; codecs=\"pcm\"", {},
            samsung::wasm::DecodingMode::kHardware,
            samsung::wasm::SampleFormat::kS16,
            samsung::wasm::ChannelLayout::kStereo, kSampleRate
        };
        self->emit("track,audio_registration_begin,worker");
        if (self->supportsAsyncAddTrack) {
            {
                std::lock_guard<std::mutex> lock(self->trackMutex);
                self->trackAddCompleted = false;
                self->trackAddResult = static_cast<int>(OperationResult::kInvalidState);
            }
            auto request = self->source->AddTrack(
                audioConfig,
                [self](OperationResult result, samsung::wasm::ElementaryMediaTrack track) {
                    {
                        std::lock_guard<std::mutex> lock(self->trackMutex);
                        self->trackAddResult = static_cast<int>(result);
                        if (result == OperationResult::kSuccess)
                            self->audioTrack = std::move(track);
                        self->trackAddCompleted = true;
                    }
                    self->trackAdded.notify_all();
                    self->emit(std::string("audio_add_callback,") +
                        operationResultName(result) + "," +
                        std::to_string(static_cast<int>(result)));
                }
            );
            if (!request) {
                self->emit(std::string("error,audio_add_track_request,") +
                    operationResultName(request.operation_result) + "," +
                    std::to_string(static_cast<int>(request.operation_result)));
                return nullptr;
            }
            std::unique_lock<std::mutex> lock(self->trackMutex);
            if (!self->trackAdded.wait_for(lock, std::chrono::seconds(5),
                    [self] { return self->trackAddCompleted; })) {
                self->emit("error,audio_add_track_timeout");
                return nullptr;
            }
            if (self->trackAddResult != static_cast<int>(OperationResult::kSuccess)) {
                self->emit("error,audio_add_track," + std::to_string(self->trackAddResult));
                return nullptr;
            }
        } else {
            auto result = self->source->AddTrack(audioConfig);
            if (!result) {
                self->emit(std::string("error,audio_add_track,") +
                    operationResultName(result.operation_result) + "," +
                    std::to_string(static_cast<int>(result.operation_result)));
                return nullptr;
            }
            self->audioTrack = std::move(*result);
        }
        self->emit("track,audio_added,worker");

        const samsung::wasm::ElementaryVideoTrackConfig videoConfig{
            "video/mp4; codecs=\"avc1.64002a\"", {},
            samsung::wasm::DecodingMode::kHardware,
            kVideoWidth, kVideoHeight, kVideoFps, 1
        };
        self->emit("track,video_registration_begin,worker");
        if (self->supportsAsyncAddTrack) {
            {
                std::lock_guard<std::mutex> lock(self->trackMutex);
                self->trackAddCompleted = false;
                self->trackAddResult = static_cast<int>(OperationResult::kInvalidState);
            }
            auto request = self->source->AddTrack(
                videoConfig,
                [self](OperationResult result, samsung::wasm::ElementaryMediaTrack track) {
                    {
                        std::lock_guard<std::mutex> lock(self->trackMutex);
                        self->trackAddResult = static_cast<int>(result);
                        if (result == OperationResult::kSuccess)
                            self->videoTrack = std::move(track);
                        self->trackAddCompleted = true;
                    }
                    self->trackAdded.notify_all();
                    self->emit(std::string("video_add_callback,") +
                        operationResultName(result) + "," +
                        std::to_string(static_cast<int>(result)));
                }
            );
            if (!request) {
                self->emit(std::string("error,video_add_track_request,") +
                    operationResultName(request.operation_result) + "," +
                    std::to_string(static_cast<int>(request.operation_result)));
                return nullptr;
            }
            std::unique_lock<std::mutex> lock(self->trackMutex);
            if (!self->trackAdded.wait_for(lock, std::chrono::seconds(5),
                    [self] { return self->trackAddCompleted; })) {
                self->emit("error,video_add_track_timeout");
                return nullptr;
            }
            if (self->trackAddResult != static_cast<int>(OperationResult::kSuccess)) {
                self->emit("error,video_add_track," + std::to_string(self->trackAddResult));
                return nullptr;
            }
        } else {
            auto result = self->source->AddTrack(videoConfig);
            if (!result) {
                self->emit(std::string("error,video_add_track,") +
                    operationResultName(result.operation_result) + "," +
                    std::to_string(static_cast<int>(result.operation_result)));
                return nullptr;
            }
            self->videoTrack = std::move(*result);
        }
        self->emit("track,video_added,worker");

        self->emit("source_open,request");
        self->source->Open([](OperationResult result) {
            std::printf("source_open_callback,%d\n", static_cast<int>(result));
            std::fflush(stdout);
        });
        {
            std::unique_lock<std::mutex> lock(self->stateMutex);
            if (!self->stateChanged.wait_for(lock, std::chrono::seconds(5), [self] {
                    return self->sourceOpenPending.load() || self->sourceOpen.load();
                })) {
                self->emit("error,source_open_timeout");
                return nullptr;
            }
        }
        {
            std::unique_lock<std::mutex> lock(self->stateMutex);
            if (!self->stateChanged.wait_for(lock, std::chrono::seconds(5), [self] {
                    return self->sourceOpen.load();
                })) {
                self->emit("error,source_open_timeout");
                return nullptr;
            }
        }
        self->emit("media_play,request");
        self->media.Play([](OperationResult result) {
            std::printf("play_callback,%d\n", static_cast<int>(result));
            std::fflush(stdout);
        });
        self->initialized = true;
        self->emit("pipeline,tracks_registered_source_open_play_requested");
        return nullptr;
    }

    int64_t localUs() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - epoch).count();
    }

    double currentTime(bool& ok) {
        auto result = media.GetCurrentTime();
        ok = static_cast<bool>(result);
        return ok ? (*result).count() : -1.0;
    }

    static void poll(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        bool ok = false;
        const double value = self->currentTime(ok);
        char line[160];
        std::snprintf(line, sizeof(line), "sample,%lld,%.6f,%d",
            static_cast<long long>(self->localUs()), value, ok ? 1 : 0);
        self->emit(line);
        if (self->restartAttachReady.exchange(false))
            attachRestartedSource(self);
        if (self->initialized.load() && self->sourceOpen.load() &&
            self->pendingScenario > 0)
            startPendingScenario(self);
        if (self->polling) emscripten_async_call(poll, self, 20);
    }

    static void scheduleRunNext(Diagnostic* self, int delayMs) {
        auto* callback = new ScenarioCallback{self, self->scenarioGeneration};
        emscripten_async_call(runNext, callback, delayMs);
    }

    static void runNext(void* context) {
        std::unique_ptr<ScenarioCallback> callback(
            static_cast<ScenarioCallback*>(context));
        auto* self = callback->self;
        if (callback->generation != self->scenarioGeneration || !self->running)
            return;
        if (self->nextStep >= self->steps.size()) {
            bool ok = false;
            const double finalTime = self->currentTime(ok);
            self->emit("scenario_end," + std::to_string(self->scenarioId) + "," +
                       (ok ? std::to_string(finalTime) : "error"));
            self->running = false;
            return;
        }
        const Step step = self->steps[self->nextStep++];
        if (step.video) self->appendVideo(step.index);
        else self->appendAudio(step.index, step.ptsTicks);

        if (self->nextStep < self->steps.size()) {
            const int64_t elapsedUs = self->localUs() - self->scenarioStartLocalUs;
            const int64_t remainingUs =
                self->steps[self->nextStep].scheduleUs - elapsedUs;
            const int delayMs = static_cast<int>(
                std::max<int64_t>(0, ticksToMsCeil(remainingUs)));
            scheduleRunNext(self, delayMs);
        } else {
            scheduleRunNext(self, 0);
        }
    }

    int scenarioId = 0;

    bool init() {
        if (initStarted) return true;
        std::ifstream input("/test-video-1080p-5994.h264", std::ios::binary);
        if (!input) { emit("error,missing_real_h264_fixture"); return false; }
        videoSample.assign(std::istreambuf_iterator<char>(input), {});
        if (videoSample.empty()) { emit("error,empty_real_h264_fixture"); return false; }

        std::ifstream manifest("/video_manifest.csv");
        if (!manifest) { emit("error,missing_video_manifest"); return false; }
        std::string line;
        uint64_t expectedOffset = 0;
        while (std::getline(manifest, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (line.compare(0, 6, "index,") == 0) continue;
            std::stringstream row(line);
            std::string field;
            std::vector<std::string> fields;
            while (std::getline(row, field, ',')) fields.push_back(field);
            if (fields.size() != 7) {
                emit("error,invalid_video_manifest_columns," + std::to_string(videoPackets.size()));
                return false;
            }
            try {
                const size_t index = static_cast<size_t>(std::stoull(fields[0]));
                VideoPacket packet{
                    static_cast<uint64_t>(std::stoull(fields[1])),
                    static_cast<uint32_t>(std::stoul(fields[2])),
                    std::stoll(fields[3]),
                    std::stoll(fields[4]),
                    std::stoll(fields[5]),
                    std::stoi(fields[6]) != 0
                };
                if (index != videoPackets.size() || packet.offset != expectedOffset ||
                    packet.size == 0 || packet.duration <= 0 ||
                    packet.offset + packet.size > videoSample.size() ||
                    packet.pts < 0 || packet.dts < 0) {
                    emit("error,invalid_video_manifest_packet," + std::to_string(index));
                    return false;
                }
                expectedOffset += packet.size;
                videoPackets.push_back(packet);
            } catch (...) {
                emit("error,invalid_video_manifest_value," + std::to_string(videoPackets.size()));
                return false;
            }
        }
        if (videoPackets.size() != 600 || expectedOffset != videoSample.size()) {
            emit("error,video_manifest_fixture_mismatch,packets=" +
                 std::to_string(videoPackets.size()) + ",bytes=" +
                 std::to_string(expectedOffset) + ",fixture_bytes=" +
                 std::to_string(videoSample.size()));
            return false;
        }
        size_t keyframeCount = 0;
        for (const auto& packet : videoPackets) if (packet.keyframe) ++keyframeCount;
        if (keyframeCount != 10) {
            emit("error,unexpected_video_keyframe_count," + std::to_string(keyframeCount));
            return false;
        }
        emit("video_fixture,packets=600,bytes=" + std::to_string(videoSample.size()) +
             ",keyframes=" + std::to_string(keyframeCount) +
             ",resolution=1920x1080,fps=59.94,timebase=1/60000");

        pcm.resize(kAudioFrames * kAudioPacketCount * 2);
        for (size_t frame = 0; frame < kAudioFrames * kAudioPacketCount; ++frame) {
            const double phase = 2.0 * 3.141592653589793 * 440.0 *
                static_cast<double>(frame) / kSampleRate;
            const int16_t sample = static_cast<int16_t>(std::sin(phase) * 5000.0);
            pcm[frame * 2] = sample;
            pcm[frame * 2 + 1] = sample;
        }

        const auto version = samsung::wasm::EmssVersionInfo::Create();
        supportsAsyncAddTrack = version.has_decoding_mode;
        emit(std::string("capabilities,emss=") + (version.has_emss ? "1" : "0") +
             ",legacy_emss=" + (version.has_legacy_emss ? "1" : "0") +
             ",decoding_mode=" + (version.has_decoding_mode ? "1" : "0") +
             ",ultra_low=" + (version.has_ultra_low_latency ? "1" : "0"));
        if (!version.has_emss && !version.has_legacy_emss) {
            emit("error,emss_not_supported");
            return false;
        }

        source = std::make_unique<Source>(Source::LatencyMode::kLow, Source::RenderingMode::kMediaElement);
        emit(std::string("source_valid,") + (source->IsValid() ? "1" : "0"));
        auto listenerResult = source->SetListener(this);
        emit(std::string("set_listener,") +
             operationResultName(listenerResult.operation_result) + "," +
             std::to_string(static_cast<int>(listenerResult.operation_result)));
        logMediaState("before_set_src");
        logSourceState("before_set_src");

        auto setSrcResult = media.SetSrc(source.get());
        emit(std::string("set_src,") +
             operationResultName(setSrcResult.operation_result) + "," +
             std::to_string(static_cast<int>(setSrcResult.operation_result)));
        if (!setSrcResult) return false;
        initStarted = true;
        logMediaState("immediately_after_set_src");
        logSourceState("immediately_after_set_src");
        emscripten_async_call(logAssociationAfterTick, this, 0);

        epoch = Clock::now();
        emit(std::string("track_registration_mode,") +
            (supportsAsyncAddTrack ? "asynchronous_api_level_3" : "synchronous_fallback"));
        emit("setup,waiting_for_source_closed");
        return true;
    }

    void logSample(const char* track, int64_t ptsUs, int64_t durationUs,
                   int appendResult, double before, bool beforeOk,
                   double after, bool afterOk, int64_t localBefore, int64_t localAfter) {
        char line[512];
        std::snprintf(line, sizeof(line),
            "append,%d,%s,%lld,%lld,%lld,%d,%.6f,%d,%.6f,%d,%lld",
            sequence++, track, static_cast<long long>(localBefore),
            static_cast<long long>(ptsUs), static_cast<long long>(durationUs),
            appendResult, before, beforeOk ? 1 : 0, after, afterOk ? 1 : 0,
            static_cast<long long>(localAfter));
        emit(line);
    }

    void logTrackState(const char* name, const samsung::wasm::ElementaryMediaTrack& track) {
        const bool valid = track.IsValid();
        const auto type = track.GetType();
        const auto open = track.IsOpen();
        const bool openQuerySucceeded = open.operation_result == OperationResult::kSuccess;

        std::string line = std::string("track_state,") + name +
            ",valid=" + (valid ? "1" : "0") +
            ",type=" + trackTypeName(type) +
            ",is_open_result=" + operationResultName(open.operation_result) +
            "(" + std::to_string(static_cast<int>(open.operation_result)) + ")" +
            ",is_open=" + (openQuerySucceeded ? (open.value ? "1" : "0") : "unavailable");
        emit(line);
    }

    void logTrackStateSnapshotOnce() {
        bool expected = false;
        if (!trackStateSnapshotLogged.compare_exchange_strong(expected, true))
            return;

        logTrackState("audio", audioTrack);
        logTrackState("video", videoTrack);
    }

    void appendVideo(size_t packetIndex) {
        if (packetIndex >= videoPackets.size()) {
            emit("error,video_packet_index_out_of_range," + std::to_string(packetIndex));
            return;
        }
        logTrackStateSnapshotOnce();
        const VideoPacket& sourcePacket = videoPackets[packetIndex];
        const int64_t ptsUs = ticksToUs(sourcePacket.pts);
        const int64_t durationUs = ticksToUs(sourcePacket.duration);
        bool beforeOk = false, afterOk = false;
        const double before = currentTime(beforeOk);
        const int64_t localBefore = localUs();
        samsung::wasm::ElementaryMediaPacket packet{
            Seconds{static_cast<double>(sourcePacket.pts) / kVideoTimeScale},
            Seconds{static_cast<double>(sourcePacket.dts) / kVideoTimeScale},
            Seconds{static_cast<double>(sourcePacket.duration) / kVideoTimeScale},
            sourcePacket.keyframe, sourcePacket.size,
            videoSample.data() + sourcePacket.offset,
            kVideoWidth, kVideoHeight, kVideoFps, 1,
            samsung::wasm::kIgnoreSessionId
        };
        auto result = videoTrack.AppendPacketAsync(packet);
        const double after = currentTime(afterOk);
        logSample("video", ptsUs, durationUs,
                  result ? 0 : static_cast<int>(result.operation_result),
                  before, beforeOk, after, afterOk, localBefore, localUs());
    }

    void appendAudio(size_t packetIndex, int64_t ptsTicks) {
        logTrackStateSnapshotOnce();
        const int64_t ptsUs = ticksToUs(ptsTicks);
        bool beforeOk = false, afterOk = false;
        const double before = currentTime(beforeOk);
        const int64_t localBefore = localUs();
        samsung::wasm::ElementaryMediaPacket packet{
            Seconds{static_cast<double>(ptsTicks) / kVideoTimeScale},
            Seconds{static_cast<double>(ptsTicks) / kVideoTimeScale},
            Seconds{static_cast<double>(kAudioPacketDurationTicks) / kVideoTimeScale},
            true, kAudioFrames * 2 * sizeof(int16_t),
            reinterpret_cast<unsigned char*>(pcm.data() +
                packetIndex * kAudioFrames * 2),
            0, 0, 0, 1, samsung::wasm::kIgnoreSessionId
        };
        auto result = audioTrack.AppendPacketAsync(packet);
        const double after = currentTime(afterOk);
        logSample("audio", ptsUs, kAudioDurationUs,
                  result ? 0 : static_cast<int>(result.operation_result),
                  before, beforeOk, after, afterOk, localBefore, localUs());
    }

    static void startPendingScenario(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        if (self->pendingScenario <= 0) return;
        const int id = self->pendingScenario;
        self->pendingScenario = 0;
        self->restartInProgress = false;
        self->startScenario(id);
    }

    static void attachRestartedSource(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        self->sourceOpen = false;
        self->sourceClosed = false;
        self->sourceOpenPending = false;
        self->setupStarted = false;
        self->initialized = false;
        self->trackStateSnapshotLogged = false;
        self->closeCallbackCompleted = false;

        self->source = std::make_unique<Source>(
            Source::LatencyMode::kLow, Source::RenderingMode::kMediaElement);
        if (!self->source->IsValid()) {
            self->emit("error,restart_source_invalid");
            self->restartInProgress = false;
            self->pendingScenario = 0;
            return;
        }
        auto listenerResult = self->source->SetListener(self);
        if (!listenerResult) {
            self->emit("error,restart_set_listener," +
                std::to_string(static_cast<int>(listenerResult.operation_result)));
            self->restartInProgress = false;
            self->pendingScenario = 0;
            return;
        }
        auto setSrcResult = self->media.SetSrc(self->source.get());
        if (!setSrcResult) {
            self->emit("error,restart_set_src," +
                std::to_string(static_cast<int>(setSrcResult.operation_result)));
            self->restartInProgress = false;
            self->pendingScenario = 0;
            return;
        }
        self->emit("scenario_source_attached");
    }

    static void* closeSourceForRestart(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        pthread_detach(pthread_self());
        self->emit("scenario_source_close_requested");
        self->source->Close([self](OperationResult result) {
            {
                std::lock_guard<std::mutex> lock(self->stateMutex);
                self->closeCallbackCompleted = true;
            }
            self->emit("scenario_source_close_callback," +
                std::to_string(static_cast<int>(result)));
            self->stateChanged.notify_all();
        });

        {
            std::unique_lock<std::mutex> lock(self->stateMutex);
            if (!self->stateChanged.wait_for(lock, std::chrono::seconds(5), [self] {
                    return self->sourceClosed.load() &&
                        self->closeCallbackCompleted.load();
                })) {
                self->emit("error,scenario_source_close_timeout");
                self->restartInProgress = false;
                self->pendingScenario = 0;
                return nullptr;
            }
        }

        auto detachResult = self->media.SetSrc(nullptr);
        if (!detachResult) {
            self->emit("error,scenario_media_detach," +
                std::to_string(static_cast<int>(detachResult.operation_result)));
            self->restartInProgress = false;
            self->pendingScenario = 0;
            return nullptr;
        }
        self->audioTrack = samsung::wasm::ElementaryMediaTrack();
        self->videoTrack = samsung::wasm::ElementaryMediaTrack();
        self->source.reset();
        self->closingOldSource = false;
        self->emit("scenario_old_source_destroyed");
        self->restartAttachReady = true;
        return nullptr;
    }

    void runScenario(int id) {
        if (id < 1 || id > 3) {
            emit("error,unknown_scenario");
            return;
        }
        if (!initStarted && !init()) {
            emit("scenario_rejected," + std::to_string(id) + ",initialization_failed");
            return;
        }

        pendingScenario = id;
        if (!initialized.load() || !sourceOpen.load()) {
            emit("scenario_waiting_for_initial_pipeline," + std::to_string(id));
            return;
        }

        if (restartInProgress.exchange(true)) {
            emit("scenario_pending_replaced," + std::to_string(id));
            return;
        }

        running = false;
        ++scenarioGeneration;
        steps.clear();
        sourceClosed = false;
        closeCallbackCompleted = false;
        restartAttachReady = false;
        closingOldSource = true;

        const int threadResult = pthread_create(
            &restartThread, nullptr, closeSourceForRestart, this);
        if (threadResult != 0) {
            emit("error,scenario_restart_thread," + std::to_string(threadResult));
            restartInProgress = false;
            closingOldSource = false;
            pendingScenario = 0;
        }
    }

    void startScenario(int id) {
        if (!initialized.load() || !sourceOpen.load()) {
            emit("scenario_rejected," + std::to_string(id) + ",fresh_source_not_open");
            return;
        }
        running = true;
        scenarioId = id;
        sequence = 0;
        steps.clear();

        if (id == 1) {
            size_t videoIndex = 0;
            size_t audioIndex = 0;
            while (videoIndex < videoPackets.size() || audioIndex < kAudioPacketCount) {
                const int64_t videoPts = videoIndex < videoPackets.size()
                    ? videoPackets[videoIndex].pts : std::numeric_limits<int64_t>::max();
                const int64_t audioPts = audioIndex < kAudioPacketCount
                    ? static_cast<int64_t>(audioIndex) * kAudioPacketDurationTicks
                    : INT64_MAX;
                if (videoPts <= audioPts) {
                    steps.push_back({true, videoIndex, videoPts, ticksToUs(videoPts)});
                    ++videoIndex;
                } else {
                    steps.push_back({false, audioIndex, audioPts, ticksToUs(audioPts)});
                    ++audioIndex;
                }
            }
        } else if (id == 2) {
            int64_t scheduleUs = 0;
            for (size_t i = 0; i < 6; ++i) {
                const auto& packet = videoPackets[i];
                steps.push_back({true, i, packet.pts, scheduleUs});
                scheduleUs += ticksToUs(packet.duration);
            }
            for (size_t i = 0; i < 3; ++i) {
                const int64_t pts = static_cast<int64_t>(i) * kAudioPacketDurationTicks;
                steps.push_back({false, i, pts, scheduleUs});
                scheduleUs += kAudioDurationUs;
            }
        } else if (id == 3) {
            int64_t scheduleUs = 0;
            for (size_t i = 0; i < 3; ++i) {
                const int64_t pts = static_cast<int64_t>(i) * kAudioPacketDurationTicks;
                steps.push_back({false, i, pts, scheduleUs});
                scheduleUs += kAudioDurationUs;
            }
            for (size_t i = 0; i < 6; ++i) {
                const auto& packet = videoPackets[i];
                steps.push_back({true, i, packet.pts, scheduleUs});
                scheduleUs += ticksToUs(packet.duration);
            }
        } else {
            running = false;
            emit("error,unknown_scenario");
            return;
        }
        nextStep = 0;
        scenarioStartLocalUs = localUs();
        emit("scenario_start," + std::to_string(id) + ",steps=" +
             std::to_string(steps.size()) +
             (id == 1 ? ",mode=full_real_time_interleave" :
              (id == 2 ? ",mode=video_then_audio" : ",mode=audio_then_video")));
        scheduleRunNext(this, 0);
    }
};

Diagnostic g_diag;
}

extern "C" {
EMSCRIPTEN_KEEPALIVE int diagInit() { return g_diag.init() ? 0 : -1; }
EMSCRIPTEN_KEEPALIVE void diagRunScenario(int scenario) {
    g_diag.emit("scenario_request," + std::to_string(scenario));
    g_diag.runScenario(scenario);
}
}

int main() {
    g_diag.epoch = Clock::now();
    return 0;
}
