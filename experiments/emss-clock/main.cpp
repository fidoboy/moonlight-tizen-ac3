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
constexpr double kVideoDuration = 1.0 / 30.0;
constexpr double kAudioDuration = 0.020;
constexpr double kAppendIntervalMs = 30.0;

struct Step { bool video; int64_t ptsUs; };

class Diagnostic final : public samsung::wasm::ElementaryMediaStreamSourceListener {
public:
    samsung::html::HTMLMediaElement media{"wasm_module"};
    std::unique_ptr<Source> source;
    samsung::wasm::ElementaryMediaTrack videoTrack;
    samsung::wasm::ElementaryMediaTrack audioTrack;
    std::vector<uint8_t> videoSample;
    std::vector<int16_t> pcm;
    std::vector<Step> steps;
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
            "video/mp4; codecs=\"avc1.42E01E\"", {},
            samsung::wasm::DecodingMode::kHardware, 64, 64, 30, 1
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
        self->emit("media_play,request");
        self->media.Play([](OperationResult result) {
            std::printf("play_callback,%d\n", static_cast<int>(result));
            std::fflush(stdout);
        });
        self->initialized = true;
        self->emit("pipeline,tracks_registered_open_requested_play_requested");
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
        if (self->polling) emscripten_async_call(poll, self, 20);
    }

    static void runNext(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        if (!self->running) return;
        if (self->nextStep >= self->steps.size()) {
            bool ok = false;
            const double finalTime = self->currentTime(ok);
            self->emit("scenario_end," + std::to_string(self->scenarioId) + "," +
                       (ok ? std::to_string(finalTime) : "error"));
            self->running = false;
            return;
        }
        const Step step = self->steps[self->nextStep++];
        if (step.video) self->appendVideo(step.ptsUs);
        else self->appendAudio(step.ptsUs);
        emscripten_async_call(runNext, self, static_cast<int>(kAppendIntervalMs));
    }

    int scenarioId = 0;

    bool init() {
        if (initStarted) return true;
        std::ifstream input("/sample.h264", std::ios::binary);
        if (!input) { emit("error,missing_sample_h264"); return false; }
        videoSample.assign(std::istreambuf_iterator<char>(input), {});
        if (videoSample.empty()) { emit("error,empty_sample_h264"); return false; }

        pcm.resize(kAudioFrames * 2);
        for (int i = 0; i < kAudioFrames; ++i) {
            const double phase = 2.0 * 3.141592653589793 * 440.0 * i / kSampleRate;
            const int16_t sample = static_cast<int16_t>(std::sin(phase) * 5000.0);
            pcm[i * 2] = sample;
            pcm[i * 2 + 1] = sample;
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

    void appendVideo(int64_t ptsUs) {
        logTrackStateSnapshotOnce();
        bool beforeOk = false, afterOk = false;
        const double before = currentTime(beforeOk);
        const int64_t localBefore = localUs();
        samsung::wasm::ElementaryMediaPacket packet{
            Seconds{static_cast<double>(ptsUs) / 1000000.0},
            Seconds{static_cast<double>(ptsUs) / 1000000.0},
            Seconds{kVideoDuration}, true, videoSample.size(), videoSample.data(),
            64, 64, 30, 1, samsung::wasm::kIgnoreSessionId
        };
        auto result = videoTrack.AppendPacketAsync(packet);
        const double after = currentTime(afterOk);
        logSample("video", ptsUs, 33333, result ? 0 : static_cast<int>(result.operation_result),
                  before, beforeOk, after, afterOk, localBefore, localUs());
    }

    void appendAudio(int64_t ptsUs) {
        logTrackStateSnapshotOnce();
        bool beforeOk = false, afterOk = false;
        const double before = currentTime(beforeOk);
        const int64_t localBefore = localUs();
        samsung::wasm::ElementaryMediaPacket packet{
            Seconds{static_cast<double>(ptsUs) / 1000000.0},
            Seconds{static_cast<double>(ptsUs) / 1000000.0},
            Seconds{kAudioDuration}, true, pcm.size() * sizeof(int16_t),
            reinterpret_cast<unsigned char*>(pcm.data()),
            0, 0, 0, 1, samsung::wasm::kIgnoreSessionId
        };
        auto result = audioTrack.AppendPacketAsync(packet);
        const double after = currentTime(afterOk);
        logSample("audio", ptsUs, 20000, result ? 0 : static_cast<int>(result.operation_result),
                  before, beforeOk, after, afterOk, localBefore, localUs());
    }

    void runScenario(int id) {
        if (!initialized.load() && !init()) {
            emit("scenario_rejected," + std::to_string(id) + ",initialization_failed");
            return;
        }
        if (!sourceOpen.load()) {
            emit("scenario_rejected," + std::to_string(id) + ",source_not_open");
            emit("error,source_not_open_yet");
            return;
        }
        if (running) {
            emit("scenario_rejected," + std::to_string(id) + ",another_scenario_running");
            emit("error,scenario_already_running");
            return;
        }
        running = true;
        scenarioId = id;
        sequence = 0;
        steps.clear();
        if (id == 1) {
            steps = {{true,0},{false,0},{false,20000},{true,33333},{false,40000},{true,66666}};
        } else if (id == 2) {
            steps = {{true,100000},{true,116000},{false,80000},{true,133000},{false,100000},{false,120000}};
        } else if (id == 3) {
            steps = {{false,0},{true,0},{true,33333},{false,20000},{false,40000},{true,66666}};
        } else {
            running = false;
            emit("error,unknown_scenario");
            return;
        }
        nextStep = 0;
        emit("scenario_start," + std::to_string(id) + ",steps=" + std::to_string(steps.size()));
        emscripten_async_call(runNext, this, 0);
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
