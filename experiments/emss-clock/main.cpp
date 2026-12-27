#include <emscripten.h>
#include <samsung/html/html_media_element.h>
#include <samsung/wasm/elementary_media_stream_source.h>
#include <samsung/wasm/elementary_media_stream_source_listener.h>
#include <samsung/wasm/elementary_media_packet.h>
#include <samsung/wasm/elementary_video_track_config.h>
#include <samsung/wasm/elementary_audio_track_config.h>
#include <samsung/wasm/elementary_media_track.h>
#include <samsung/wasm/elementary_media_track_listener.h>
#include <samsung/wasm/emss_version_info.h>
#include <samsung/wasm/operation_result.h>
#include <chrono>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
using SessionId = samsung::wasm::SessionId;

namespace {
constexpr int kSampleRate = 48000;
constexpr int kAudioFrames = 960;
constexpr size_t kAudioPacketCount = 500;
constexpr int64_t kVideoTimeScale = 60000;
constexpr int64_t kAudioPacketDurationTicks = 1200;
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

const char* operationResultName(OperationResult result) {
    switch (result) {
        case OperationResult::kSuccess: return "kSuccess";
        case OperationResult::kInvalidObject: return "kInvalidObject";
        case OperationResult::kInvalidArgument: return "kInvalidArgument";
        case OperationResult::kInvalidState: return "kInvalidState";
        case OperationResult::kNotAllowedOnCurrentThread: return "kNotAllowedOnCurrentThread";
        case OperationResult::kNotSupported: return "kNotSupported";
        case OperationResult::kAlreadyInProgress: return "kAlreadyInProgress";
        case OperationResult::kCloseInProgress: return "kCloseInProgress";
        case OperationResult::kSourceMustBeClosed: return "kSourceMustBeClosed";
        case OperationResult::kSourceNotAttached: return "kSourceNotAttached";
        default: return "unknown";
    }
}

class Diagnostic final : public samsung::wasm::ElementaryMediaStreamSourceListener {
public:
    class TrackEvents final : public samsung::wasm::ElementaryMediaTrackListener {
    public:
        TrackEvents(Diagnostic* owner, bool isVideo, uint64_t generation);
        void OnTrackOpen() override;
        void OnTrackClosed(samsung::wasm::ElementaryMediaTrack::CloseReason) override;
        void OnSessionIdChanged(SessionId sessionId) override;
        void OnAppendError(OperationResult result) override;
    private:
        Diagnostic* owner_;
        bool isVideo_;
        uint64_t generation_;
    };

    samsung::html::HTMLMediaElement media{"wasm_module"};
    std::unique_ptr<Source> source;
    samsung::wasm::ElementaryMediaTrack videoTrack;
    samsung::wasm::ElementaryMediaTrack audioTrack;
    std::vector<std::unique_ptr<TrackEvents>> trackListeners;
    std::atomic<uint64_t> trackGeneration{0};

    std::vector<uint8_t> videoSample;
    std::vector<VideoPacket> videoPackets;
    std::vector<int16_t> pcm;
    std::vector<Step> steps;

    std::atomic<bool> sourceOpen{false};
    std::atomic<bool> sourceClosed{false};
    std::atomic<bool> sourceOpenPending{false};
    std::atomic<bool> audioOpen{false};
    std::atomic<bool> videoOpen{false};
    std::atomic<bool> audioSessionReady{false};
    std::atomic<bool> videoSessionReady{false};
    std::atomic<SessionId> audioSession{0};
    std::atomic<SessionId> videoSession{0};
    std::atomic<bool> initialized{false};
    std::atomic<bool> restartNeedsDetach{false};
    std::atomic<bool> replacementAttached{false};
    std::atomic<bool> restartInProgress{false};
    std::atomic<bool> scenarioHasRun{false};
    std::atomic<bool> scenarioStartPending{false};
    std::atomic<bool> scenarioCompletePending{false};
    std::atomic<bool> scenarioDeliveryEndPending{false};
    std::atomic<bool> scenarioCancelledPending{false};
    std::atomic<bool> fixtureReadyPending{false};
    std::atomic<uint64_t> fixtureBytes{0};
    std::atomic<int> completedScenarioId{0};
    std::atomic<int> startedScenarioId{0};
    std::atomic<int> startedScenarioMode{0};
    std::atomic<int> startedScenarioAlgorithm{0};
    std::atomic<int> completedAudioDrops{0};
    std::atomic<int> activeScenarioId{0};
    std::atomic<int> activeSourceMode{0};
    bool supportsUltraLowLatency = false;
    std::atomic<int> selectedLatencyMode{0};
    std::atomic<int> startedScenarioSteps{0};
    std::atomic<int64_t> startedScenarioStartLocalUs{0};
    std::atomic<int64_t> completedDeliveryEndLocalUs{0};
    std::atomic<int> completedAppendCount{0};
    std::atomic<int> completedAppendErrors{0};
    std::atomic<int> completedFirstAppendError{0};
    std::atomic<int64_t> completedMeanLatenessUs{0};
    std::atomic<int64_t> completedMaxLatenessUs{0};
    std::atomic<int> completedAudioAppendCallCount{0};
    std::atomic<int64_t> completedAudioAppendCallMeanUs{0};
    std::atomic<int64_t> completedAudioAppendCallMaxUs{0};
    std::atomic<int64_t> completedAudioAppendCallP95Us{0};
    std::atomic<int64_t> completedAudioAppendCallP99Us{0};
    std::atomic<int64_t> completedMeanAbsIntervalErrorUs{0};
    std::atomic<int64_t> completedRmsIntervalErrorUs{0};
    std::atomic<int64_t> completedMaxAbsIntervalErrorUs{0};
    std::atomic<int64_t> completedP95AbsIntervalErrorUs{0};
    std::atomic<int64_t> completedP99AbsIntervalErrorUs{0};
    std::atomic<int> appendCallbackErrors{0};
    std::atomic<int> lastAppendCallbackError{0};

    std::mutex stateMutex;
    std::condition_variable stateChanged;
    std::mutex trackMutex;
    std::condition_variable trackAdded;
    bool trackAddCompleted = false;
    int trackAddResult = static_cast<int>(OperationResult::kInvalidState);

    bool supportsAsyncAddTrack = false;
    bool initStarted = false;
    bool polling = false;
    std::atomic<bool> shutdown{false};
    std::atomic<bool> restartRequested{false};
    int pendingScenario = 0;
    int pendingScenarioAlgorithm = 0;
    bool sourceOpenCallbackDone = false;
    int sourceOpenCallbackResult = static_cast<int>(OperationResult::kInvalidState);
    bool playCallbackDone = false;
    int playCallbackResult = static_cast<int>(OperationResult::kInvalidState);
    bool closeCallbackDone = false;
    int closeCallbackResult = static_cast<int>(OperationResult::kInvalidState);
    std::string workerError;
    pthread_t workerThread{};
    Clock::time_point epoch{};
    int64_t lastClockSampleUs = 0;

    void emit(const std::string& line) {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    }

    int64_t localUs() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now() - epoch).count();
    }

    void setWorkerError(const std::string& message) {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (workerError.empty()) workerError = message;
        }
        stateChanged.notify_all();
    }

    void setTrackOpen(bool isVideo, bool open, uint64_t generation) {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (generation != trackGeneration.load()) return;
            if (isVideo) {
                videoOpen.store(open);
                if (!open) videoSessionReady.store(false);
            } else {
                audioOpen.store(open);
                if (!open) audioSessionReady.store(false);
            }
        }
        stateChanged.notify_all();
    }

    void setTrackSession(bool isVideo, SessionId sessionId, uint64_t generation) {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (generation != trackGeneration.load()) return;
            if (isVideo) {
                videoSession.store(sessionId);
                videoSessionReady.store(true);
            } else {
                audioSession.store(sessionId);
                audioSessionReady.store(true);
            }
        }
        stateChanged.notify_all();
    }

    void OnSourceDetached() override {
        sourceOpen.store(false);
        sourceClosed.store(false);
        stateChanged.notify_all();
    }

    void OnSourceOpen() override {
        sourceOpen.store(true);
        sourceClosed.store(false);
        sourceOpenPending.store(false);
        stateChanged.notify_all();
        if (!polling) {
            polling = true;
            emscripten_async_call(poll, this, 20);
        }
    }

    void OnSourceOpenPending() override {
        sourceOpenPending.store(true);
        sourceOpen.store(false);
        stateChanged.notify_all();
    }

    void OnSourceClosed() override {
        sourceOpen.store(false);
        sourceOpenPending.store(false);
        sourceClosed.store(true);
        stateChanged.notify_all();
    }

    void OnSourceEnded() override {
        sourceOpen.store(false);
        stateChanged.notify_all();
    }

    static void poll(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        bool sampleClockNow = false;

        if (self->restartNeedsDetach.exchange(false)) {
            auto detachResult = self->media.SetSrc(nullptr);
            if (!detachResult) {
                self->emit(std::string("error,scenario_media_detach,") +
                    operationResultName(detachResult.operation_result) + "," +
                    std::to_string(static_cast<int>(detachResult.operation_result)));
                self->restartInProgress.store(false);
                self->polling = false;
                return;
            }

            self->source.reset();
            self->sourceOpen.store(false);
            self->sourceClosed.store(false);
            self->sourceOpenPending.store(false);
            self->audioOpen.store(false);
            self->videoOpen.store(false);
            self->audioSessionReady.store(false);
            self->videoSessionReady.store(false);
            self->replacementAttached.store(false);

            self->source = std::make_unique<Source>(
                self->selectedLatencyMode.load() == 1 ? Source::LatencyMode::kUltraLow : Source::LatencyMode::kLow,
                Source::RenderingMode::kMediaElement);
            self->activeSourceMode.store(self->selectedLatencyMode.load());
            self->activeScenarioId.store(0);
            if (!self->source->IsValid()) {
                self->emit("error,restart_source_invalid");
                self->restartInProgress.store(false);
                self->polling = false;
                return;
            }

            auto listenerResult = self->source->SetListener(self);
            if (!listenerResult) {
                self->emit(std::string("error,restart_set_listener,") +
                    std::to_string(static_cast<int>(listenerResult.operation_result)));
                self->restartInProgress.store(false);
                self->polling = false;
                return;
            }

            auto setSrcResult = self->media.SetSrc(self->source.get());
            if (!setSrcResult) {
                self->emit(std::string("error,restart_set_src,") +
                    std::to_string(static_cast<int>(setSrcResult.operation_result)));
                self->restartInProgress.store(false);
                self->polling = false;
                return;
            }

            self->replacementAttached.store(true);
            self->stateChanged.notify_all();
            self->emit("source,replacement_attached");
        }

        std::string error;
        {
            std::lock_guard<std::mutex> lock(self->stateMutex);
            error.swap(self->workerError);
        }
        if (!error.empty()) self->emit("worker_error," + error);

        if (self->fixtureReadyPending.exchange(false)) {
            self->emit("video_fixture,packets=600,bytes=" +
                std::to_string(self->fixtureBytes.load()) +
                ",keyframes=10,resolution=1920x1080,fps=59.94,timebase=1/60000");
        }

        if (self->scenarioStartPending.exchange(false)) {
            const int id = self->startedScenarioId.load();
            const char* jitter = id == 1 ? "0" : (id == 2 ? "8" : (id == 3 ? "16" : "24"));
            const char* mode = self->startedScenarioMode.load() == 1 ? "kUltraLow" : "kLow";
            const char* algorithm = self->startedScenarioAlgorithm.load() == 1 ? "moonlight_reference" : "shared_scheduler";
            self->emit("scenario_start," + std::to_string(id) +
                ",algorithm=" + algorithm + ",mode=" + mode + ",steps=" + std::to_string(self->startedScenarioSteps.load()) +
                ",delivery_rate=1x,jitter_pattern=sinusoidal,jitter_amplitude_ms=" + jitter +
                ",jitter_cycles=40,jitter_period_us=249833,sample_interval_ms=10,poll_interval_ms=5" +
                ",pts_policy=" + (self->startedScenarioAlgorithm.load() == 1
                    ? "independent_nominal_video_and_pcm_audio" : "source_pts_common_schedule") +
                ",epoch_policy=" + (self->startedScenarioAlgorithm.load() == 1 ? "independent_per_track" : "shared") +
                ",frame_pacing=" + (self->startedScenarioAlgorithm.load() == 1 ? "enabled" : "not_applicable") +
                ",audio_sync=" + (self->startedScenarioAlgorithm.load() == 1 ? "enabled" : "not_applicable") +
                ",start_local_us=" + std::to_string(self->startedScenarioStartLocalUs.load()) +
                ",post_observation_ms=5000");
        }

        if (self->scenarioDeliveryEndPending.exchange(false)) {
            self->emit("scenario_append_submission_end," +
                std::to_string(self->completedScenarioId.load()) +
                ",local_us=" + std::to_string(self->completedDeliveryEndLocalUs.load()));
        }

        if (self->scenarioCancelledPending.exchange(false)) {
            self->emit("scenario_cancelled," +
                std::to_string(self->completedScenarioId.load()) +
                ",appended=" + std::to_string(self->completedAppendCount.load()) +
                ",errors=" + std::to_string(self->completedAppendErrors.load()));
        }

        if (self->scenarioCompletePending.exchange(false)) {
            sampleClockNow = true;
            self->emit("scenario_end," +
                std::to_string(self->completedScenarioId.load()));
            self->emit("append_summary," +
                std::to_string(self->completedScenarioId.load()) +
                ",accepted=" + std::to_string(self->completedAppendCount.load()) +
                ",errors=" + std::to_string(self->completedAppendErrors.load()) +
                ",first_error=" + std::to_string(self->completedFirstAppendError.load()) +
                ",mean_delivery_lateness_us=" + std::to_string(self->completedMeanLatenessUs.load()) +
                ",max_delivery_lateness_us=" + std::to_string(self->completedMaxLatenessUs.load()) +
                ",mean_abs_schedule_interval_error_us=" + std::to_string(self->completedMeanAbsIntervalErrorUs.load()) +
                ",rms_schedule_interval_error_us=" + std::to_string(self->completedRmsIntervalErrorUs.load()) +
                ",max_abs_schedule_interval_error_us=" + std::to_string(self->completedMaxAbsIntervalErrorUs.load()) +
                ",p95_abs_schedule_interval_error_us=" + std::to_string(self->completedP95AbsIntervalErrorUs.load()) +
                ",p99_abs_schedule_interval_error_us=" + std::to_string(self->completedP99AbsIntervalErrorUs.load()) +
                ",audio_overflow_drops=" + std::to_string(self->completedAudioDrops.load()) +
                ",audio_append_call_count=" + std::to_string(self->completedAudioAppendCallCount.load()) +
                ",audio_append_call_mean_us=" + std::to_string(self->completedAudioAppendCallMeanUs.load()) +
                ",audio_append_call_max_us=" + std::to_string(self->completedAudioAppendCallMaxUs.load()) +
                ",audio_append_call_p95_us=" + std::to_string(self->completedAudioAppendCallP95Us.load()) +
                ",audio_append_call_p99_us=" + std::to_string(self->completedAudioAppendCallP99Us.load()) +
                ",append_api=" + (self->startedScenarioAlgorithm.load() == 1 ? "sync" : "async") +
                ",interval_metrics=" + (self->startedScenarioAlgorithm.load() == 1
                    ? "per_track_absolute_interval_error_distribution" : "merged") +
                ",callback_errors_observed_total=" + std::to_string(self->appendCallbackErrors.load()) +
                ",last_callback_error_observed=" + std::to_string(self->lastAppendCallbackError.load()));
        }

        if (self->initialized.load()) {
            const int64_t nowUs = self->localUs();
            if (sampleClockNow || nowUs - self->lastClockSampleUs >= 10000) {
                self->lastClockSampleUs = nowUs;
                auto result = self->media.GetCurrentTime();
                const bool ok = static_cast<bool>(result);
                char line[160];
                const char* mode = self->activeSourceMode.load() == 1 ? "kUltraLow" : "kLow";
                std::snprintf(line, sizeof(line), "sample,%s,%d,%lld,%.6f,%d",
                    mode, self->activeScenarioId.load(),
                    static_cast<long long>(nowUs),
                    ok ? (*result).count() : -1.0, ok ? 1 : 0);
                self->emit(line);
            }
        }

        if (self->polling) emscripten_async_call(poll, self, 5);
    }

    bool addAudioTrack() {
        const samsung::wasm::ElementaryAudioTrackConfig config{
            "audio/webm; codecs=\"pcm\"", {},
            samsung::wasm::DecodingMode::kHardware,
            samsung::wasm::SampleFormat::kS16,
            samsung::wasm::ChannelLayout::kStereo, kSampleRate
        };

        if (supportsAsyncAddTrack) {
            {
                std::lock_guard<std::mutex> lock(trackMutex);
                trackAddCompleted = false;
                trackAddResult = static_cast<int>(OperationResult::kInvalidState);
            }
            auto request = source->AddTrack(config,
                [this](OperationResult result, samsung::wasm::ElementaryMediaTrack track) {
                    {
                        std::lock_guard<std::mutex> lock(trackMutex);
                        trackAddResult = static_cast<int>(result);
                        if (result == OperationResult::kSuccess)
                            audioTrack = std::move(track);
                        trackAddCompleted = true;
                    }
                    trackAdded.notify_all();
                });
            if (!request) {
                setWorkerError(std::string("audio_add_request_") +
                    operationResultName(request.operation_result));
                return false;
            }
            std::unique_lock<std::mutex> lock(trackMutex);
            if (!trackAdded.wait_for(lock, std::chrono::seconds(5),
                    [this] { return trackAddCompleted; })) {
                setWorkerError("audio_add_timeout");
                return false;
            }
            if (trackAddResult != static_cast<int>(OperationResult::kSuccess)) {
                setWorkerError("audio_add_result_" + std::to_string(trackAddResult));
                return false;
            }
        } else {
            auto result = source->AddTrack(config);
            if (!result) {
                setWorkerError(std::string("audio_add_") +
                    operationResultName(result.operation_result));
                return false;
            }
            audioTrack = std::move(*result);
        }

        trackListeners.emplace_back(new TrackEvents(
            this, false, trackGeneration.load()));
        auto listenerResult = audioTrack.SetListener(trackListeners.back().get());
        if (!listenerResult) {
            setWorkerError("audio_track_listener_" +
                std::to_string(static_cast<int>(listenerResult.operation_result)));
            return false;
        }
        auto session = audioTrack.GetSessionId();
        if (!session) {
            setWorkerError("audio_initial_session_" +
                std::to_string(static_cast<int>(session.operation_result)));
            return false;
        }
        setTrackSession(false, *session, trackGeneration.load());
        return true;
    }

    bool addVideoTrack() {
        const samsung::wasm::ElementaryVideoTrackConfig config{
            "video/mp4; codecs=\"avc1.64002a\"", {},
            samsung::wasm::DecodingMode::kHardware,
            kVideoWidth, kVideoHeight, kVideoFps, 1
        };

        if (supportsAsyncAddTrack) {
            {
                std::lock_guard<std::mutex> lock(trackMutex);
                trackAddCompleted = false;
                trackAddResult = static_cast<int>(OperationResult::kInvalidState);
            }
            auto request = source->AddTrack(config,
                [this](OperationResult result, samsung::wasm::ElementaryMediaTrack track) {
                    {
                        std::lock_guard<std::mutex> lock(trackMutex);
                        trackAddResult = static_cast<int>(result);
                        if (result == OperationResult::kSuccess)
                            videoTrack = std::move(track);
                        trackAddCompleted = true;
                    }
                    trackAdded.notify_all();
                });
            if (!request) {
                setWorkerError(std::string("video_add_request_") +
                    operationResultName(request.operation_result));
                return false;
            }
            std::unique_lock<std::mutex> lock(trackMutex);
            if (!trackAdded.wait_for(lock, std::chrono::seconds(5),
                    [this] { return trackAddCompleted; })) {
                setWorkerError("video_add_timeout");
                return false;
            }
            if (trackAddResult != static_cast<int>(OperationResult::kSuccess)) {
                setWorkerError("video_add_result_" + std::to_string(trackAddResult));
                return false;
            }
        } else {
            auto result = source->AddTrack(config);
            if (!result) {
                setWorkerError(std::string("video_add_") +
                    operationResultName(result.operation_result));
                return false;
            }
            videoTrack = std::move(*result);
        }

        trackListeners.emplace_back(new TrackEvents(
            this, true, trackGeneration.load()));
        auto listenerResult = videoTrack.SetListener(trackListeners.back().get());
        if (!listenerResult) {
            setWorkerError("video_track_listener_" +
                std::to_string(static_cast<int>(listenerResult.operation_result)));
            return false;
        }
        auto session = videoTrack.GetSessionId();
        if (!session) {
            setWorkerError("video_initial_session_" +
                std::to_string(static_cast<int>(session.operation_result)));
            return false;
        }
        setTrackSession(true, *session, trackGeneration.load());
        return true;
    }

    bool registerTracksAndOpen() {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            trackGeneration.fetch_add(1);
            audioOpen.store(false);
            videoOpen.store(false);
            audioSessionReady.store(false);
            videoSessionReady.store(false);
            sourceOpenCallbackDone = false;
        }

        if (!addAudioTrack() || !addVideoTrack()) return false;

        auto openRequest = source->Open([this](OperationResult result) {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                sourceOpenCallbackResult = static_cast<int>(result);
                sourceOpenCallbackDone = true;
            }
            stateChanged.notify_all();
        });
        if (!openRequest) {
            setWorkerError(std::string("source_open_request_") +
                operationResultName(openRequest.operation_result));
            return false;
        }

        bool openTimedOut = false;
        int openCallbackResult = static_cast<int>(OperationResult::kInvalidState);
        {
            std::unique_lock<std::mutex> lock(stateMutex);
            const bool signaled = stateChanged.wait_for(lock, std::chrono::seconds(10), [this] {
                return shutdown ||
                    (sourceOpenCallbackDone &&
                        sourceOpenCallbackResult != static_cast<int>(OperationResult::kSuccess)) ||
                    (sourceOpenCallbackDone &&
                        sourceOpenCallbackResult == static_cast<int>(OperationResult::kSuccess) &&
                        sourceOpen.load() && audioOpen.load() &&
                        videoOpen.load() && audioSessionReady.load() &&
                        videoSessionReady.load());
            });
            openTimedOut = !signaled;
            if (shutdown) return false;
            openCallbackResult = sourceOpenCallbackResult;
        }
        if (openTimedOut) {
            setWorkerError("source_or_track_open_timeout");
            return false;
        }
        if (openCallbackResult != static_cast<int>(OperationResult::kSuccess)) {
            setWorkerError("source_open_callback_" + std::to_string(openCallbackResult));
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(stateMutex);
            playCallbackDone = false;
        }
        auto playRequest = media.Play([this](OperationResult result) {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                playCallbackResult = static_cast<int>(result);
                playCallbackDone = true;
            }
            stateChanged.notify_all();
        });
        if (!playRequest) {
            setWorkerError(std::string("media_play_request_") +
                operationResultName(playRequest.operation_result));
            return false;
        }

        bool playTimedOut = false;
        int completedPlayResult = static_cast<int>(OperationResult::kInvalidState);
        {
            std::unique_lock<std::mutex> lock(stateMutex);
            playTimedOut = !stateChanged.wait_for(lock, std::chrono::seconds(5), [this] {
                return shutdown || playCallbackDone;
            });
            if (shutdown) return false;
            completedPlayResult = playCallbackResult;
        }
        if (playTimedOut) {
            setWorkerError("media_play_callback_timeout");
            return false;
        }
        if (completedPlayResult != static_cast<int>(OperationResult::kSuccess)) {
            setWorkerError("media_play_callback_" + std::to_string(completedPlayResult));
            return false;
        }

        initialized.store(true);
        restartInProgress.store(false);
        return true;
    }

    bool closeForRestart() {
        const bool sourceAlreadyClosed = sourceClosed.load();
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            closeCallbackDone = sourceAlreadyClosed;
            closeCallbackResult = static_cast<int>(OperationResult::kSuccess);
        }
        if (!sourceAlreadyClosed) {
            sourceClosed.store(false);
            auto closeRequest = source->Close([this](OperationResult result) {
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    closeCallbackResult = static_cast<int>(result);
                    closeCallbackDone = true;
                }
                stateChanged.notify_all();
            });
            if (!closeRequest) {
                setWorkerError(std::string("source_close_request_") +
                    operationResultName(closeRequest.operation_result));
                std::lock_guard<std::mutex> lock(stateMutex);
                pendingScenario = 0;
                return false;
            }
        }

        bool closeTimedOut = false;
        int completedCloseResult = static_cast<int>(OperationResult::kInvalidState);
        {
            std::unique_lock<std::mutex> lock(stateMutex);
            closeTimedOut = !stateChanged.wait_for(lock, std::chrono::seconds(10), [this] {
                return shutdown || (sourceClosed.load() && closeCallbackDone);
            });
            if (shutdown) return false;
            completedCloseResult = closeCallbackResult;
        }
        if (closeTimedOut) {
            setWorkerError("source_close_timeout");
            std::lock_guard<std::mutex> lock(stateMutex);
            pendingScenario = 0;
            return false;
        }
        if (completedCloseResult != static_cast<int>(OperationResult::kSuccess)) {
            setWorkerError("source_close_callback_" + std::to_string(completedCloseResult));
            std::lock_guard<std::mutex> lock(stateMutex);
            pendingScenario = 0;
            return false;
        }

        audioTrack = samsung::wasm::ElementaryMediaTrack();
        videoTrack = samsung::wasm::ElementaryMediaTrack();
        audioOpen.store(false);
        videoOpen.store(false);
        audioSessionReady.store(false);
        videoSessionReady.store(false);
        initialized.store(false);
        replacementAttached.store(false);
        restartNeedsDetach.store(true);
        stateChanged.notify_all();
        return true;
    }

    bool buildScenario(int id) {
        if (id < 1 || id > 4) return false;

        steps.clear();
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

        // Keep the average delivery rate at 1x while applying a smooth,
        // zero-mean sinusoidal phase offset to wall-clock deadlines. Use 40
        // complete cycles across the exact first-to-last packet PTS span, so
        // the offset is zero at both endpoints. Media timestamps are untouched.
        const int64_t amplitudeUs = id == 1 ? 0 : (id == 2 ? 8000 : (id == 3 ? 16000 : 24000));
        constexpr double kPi = 3.14159265358979323846;
        constexpr int kJitterCycles = 40;
        const int64_t timelineDurationUs = steps.back().scheduleUs;
        int64_t previousDeadlineUs = -1;
        for (auto& step : steps) {
            const int64_t nominalScheduleUs = step.scheduleUs;
            const double phase = 2.0 * kPi *
                static_cast<double>(kJitterCycles) *
                static_cast<double>(nominalScheduleUs) /
                static_cast<double>(timelineDurationUs);
            const int64_t offsetUs = static_cast<int64_t>(std::llround(
                static_cast<double>(amplitudeUs) * std::sin(phase)));
            step.scheduleUs = nominalScheduleUs + offsetUs;
            if (step.scheduleUs < previousDeadlineUs) return false;
            previousDeadlineUs = step.scheduleUs;
        }
        return true;
    }

    void appendVideo(size_t packetIndex, int& accepted, int& errors, int& firstError) {
        if (packetIndex >= videoPackets.size()) {
            ++errors;
            if (!firstError) firstError = -1;
            return;
        }
        const VideoPacket& sourcePacket = videoPackets[packetIndex];
        samsung::wasm::ElementaryMediaPacket packet{
            Seconds{static_cast<double>(sourcePacket.pts) / kVideoTimeScale},
            Seconds{static_cast<double>(sourcePacket.dts) / kVideoTimeScale},
            Seconds{static_cast<double>(sourcePacket.duration) / kVideoTimeScale},
            sourcePacket.keyframe, sourcePacket.size,
            videoSample.data() + sourcePacket.offset,
            kVideoWidth, kVideoHeight, kVideoFps, 1,
            videoSession.load()
        };
        auto result = videoTrack.AppendPacketAsync(packet);
        if (result) ++accepted;
        else {
            ++errors;
            if (!firstError) firstError = static_cast<int>(result.operation_result);
        }
    }

    void appendAudio(size_t packetIndex, int64_t ptsTicks,
                     int& accepted, int& errors, int& firstError) {
        if (packetIndex >= kAudioPacketCount) {
            ++errors;
            if (!firstError) firstError = -1;
            return;
        }
        samsung::wasm::ElementaryMediaPacket packet{
            Seconds{static_cast<double>(ptsTicks) / kVideoTimeScale},
            Seconds{static_cast<double>(ptsTicks) / kVideoTimeScale},
            Seconds{static_cast<double>(kAudioPacketDurationTicks) / kVideoTimeScale},
            true, kAudioFrames * 2 * sizeof(int16_t),
            reinterpret_cast<unsigned char*>(pcm.data() +
                packetIndex * kAudioFrames * 2),
            0, 0, 0, 1,
            audioSession.load()
        };
        auto result = audioTrack.AppendPacketAsync(packet);
        if (result) ++accepted;
        else {
            ++errors;
            if (!firstError) firstError = static_cast<int>(result.operation_result);
        }
    }

    void executeMoonlightScenario(int id) {
        // Reproduce the current EMSS submission policy with independent video
        // and audio callback threads. Fixture arrival times are deterministic;
        // the two tracks deliberately retain independent first-append epochs.
        int accepted = 0;
        int errors = 0;
        int firstError = 0;
        int audioDrops = 0;
        int64_t totalLatenessUs = 0;
        int64_t maxLatenessUs = 0;
        int latenessSamples = 0;
        std::vector<int64_t> absoluteIntervalErrorsUs;
        std::vector<int64_t> audioAppendCallDurationsUs;
        audioAppendCallDurationsUs.reserve(kAudioPacketCount);
        std::mutex statsMutex;
        std::atomic<bool> cancelled{false};
        const Clock::time_point availabilityEpoch = Clock::now();
        startedScenarioId.store(id);
        startedScenarioMode.store(selectedLatencyMode.load());
        startedScenarioAlgorithm.store(1);
        activeScenarioId.store(id);
        startedScenarioSteps.store(static_cast<int>(steps.size()));
        startedScenarioStartLocalUs.store(localUs());
        scenarioStartPending.store(true);
        scenarioHasRun.store(true);

        const auto recordDelivery = [&](int64_t lateness, int64_t intervalError) {
            std::lock_guard<std::mutex> lock(statsMutex);
            totalLatenessUs += lateness;
            maxLatenessUs = std::max(maxLatenessUs, lateness);
            ++latenessSamples;
            if (intervalError >= 0) absoluteIntervalErrorsUs.push_back(intervalError);
        };
        const auto recordError = [&](int result) {
            std::lock_guard<std::mutex> lock(statsMutex);
            ++errors;
            if (!firstError) firstError = result;
        };
        const auto isCancelled = [&]() {
            return shutdown || restartRequested || !sourceOpen.load() ||
                !audioOpen.load() || !videoOpen.load();
        };
        const auto waitForAvailability = [&](int64_t scheduleUs) {
            const Clock::time_point deadline =
                availabilityEpoch + std::chrono::microseconds(scheduleUs);
            std::unique_lock<std::mutex> lock(stateMutex);
            stateChanged.wait_until(lock, deadline, [&]() {
                return isCancelled();
            });
            return !isCancelled();
        };

        std::thread videoProducer([&]() {
            Clock::time_point firstAppend{};
            Seconds packetPts{0.0};
            const Seconds frameDuration{1.0 / kVideoFps};
            Seconds lastSec{0.0};
            Seconds ptsDiff{0.0};
            bool hasFirstFrame = false;
            bool hasPreviousDelivery = false;
            Clock::time_point previousDeliveryTime{};
            int64_t previousDeadlineUs = 0;
            for (const Step& step : steps) {
                if (!step.video) continue;
                if (!waitForAvailability(step.scheduleUs)) { cancelled.store(true); return; }
                auto now = Clock::now();
                if (!hasFirstFrame) {
                    firstAppend = now;
                    hasFirstFrame = true;
                }
                Seconds fromStart = std::chrono::duration_cast<Seconds>(now - firstAppend);
                // Moonlight's 0.5 ms frame margin and final 1 ms spin window.
                while (packetPts > fromStart - ptsDiff +
                        std::chrono::microseconds(500)) {
                    const auto waitTime = packetPts -
                        (fromStart - ptsDiff + std::chrono::microseconds(500));
                    if (waitTime > std::chrono::milliseconds(1)) {
                        std::this_thread::sleep_for(std::chrono::duration_cast<std::chrono::microseconds>(
                            waitTime - std::chrono::milliseconds(1)));
                    }
                    now = Clock::now();
                    fromStart = std::chrono::duration_cast<Seconds>(now - firstAppend);
                    if (isCancelled()) { cancelled.store(true); return; }
                }
                if (fromStart > lastSec + std::chrono::seconds(1)) {
                    lastSec += std::chrono::seconds(1);
                    ptsDiff = fromStart - packetPts;
                }
                const int64_t lateness = std::max<int64_t>(0,
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        now - (availabilityEpoch + std::chrono::microseconds(step.scheduleUs))).count());
                const VideoPacket& sourcePacket = videoPackets[step.index];
                const double generatedPts = packetPts.count();
                samsung::wasm::ElementaryMediaPacket packet{
                    Seconds{generatedPts}, Seconds{generatedPts}, Seconds{1.0 / kVideoFps},
                    sourcePacket.keyframe, sourcePacket.size,
                    videoSample.data() + sourcePacket.offset,
                    kVideoWidth, kVideoHeight, kVideoFps, 1, videoSession.load()
                };
                if (videoTrack.AppendPacket(packet)) {
                    const auto delivered = now;
                    int64_t intervalError = -1;
                    if (hasPreviousDelivery) {
                        const int64_t actualIntervalUs =
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                delivered - previousDeliveryTime).count();
                        const int64_t scheduledIntervalUs = step.scheduleUs - previousDeadlineUs;
                        intervalError = std::llabs(actualIntervalUs - scheduledIntervalUs);
                    }
                    {
                        std::lock_guard<std::mutex> lock(statsMutex);
                        ++accepted;
                        packetPts += frameDuration;
                    }
                    recordDelivery(lateness, intervalError);
                    previousDeliveryTime = delivered;
                    previousDeadlineUs = step.scheduleUs;
                    hasPreviousDelivery = true;
                } else {
                    recordError(-2);
                }
            }
        });

        std::thread audioProducer([&]() {
            Clock::time_point firstAppend{};
            bool hasFirstFrame = false;
            int64_t packetPtsTicks = 0;
            int64_t estimatedAudioEndUs = 0;
            bool hasPreviousDelivery = false;
            Clock::time_point previousDeliveryTime{};
            int64_t previousDeadlineUs = 0;
            constexpr int64_t audioDurationUs = 20000;
            constexpr int64_t audioBufferMarginUs = 100000;
            for (const Step& step : steps) {
                if (step.video) continue;
                if (!waitForAvailability(step.scheduleUs)) { cancelled.store(true); return; }
                const auto now = Clock::now();
                if (!hasFirstFrame) {
                    firstAppend = now;
                    hasFirstFrame = true;
                }
                const int64_t elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    now - firstAppend).count();
                // The fixture is 20 ms PCM, so model Moonlight's PCM
                // submission branch: overflow drops do not consume PTS;
                // PTS and estimated end advance only after AppendPacket succeeds.
                const int64_t thisPtsTicks = packetPtsTicks;
                if (elapsedUs + audioBufferMarginUs < estimatedAudioEndUs) {
                    std::lock_guard<std::mutex> lock(statsMutex);
                    ++audioDrops;
                    continue;
                }
                samsung::wasm::ElementaryMediaPacket packet{
                    Seconds{static_cast<double>(thisPtsTicks) / kVideoTimeScale},
                    Seconds{static_cast<double>(thisPtsTicks) / kVideoTimeScale},
                    Seconds{0.020}, true,
                    kAudioFrames * 2 * sizeof(int16_t),
                    reinterpret_cast<unsigned char*>(pcm.data() +
                        step.index * kAudioFrames * 2),
                    0, 0, 0, 1, audioSession.load()
                };
                const auto appendCallStart = Clock::now();
                const auto appendResult = audioTrack.AppendPacket(packet);
                const bool appendSucceeded = static_cast<bool>(appendResult);
                const int64_t appendCallDurationUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    Clock::now() - appendCallStart).count();
                audioAppendCallDurationsUs.push_back(appendCallDurationUs);
                if (appendSucceeded) {
                    {
                        std::lock_guard<std::mutex> lock(statsMutex);
                        ++accepted;
                        packetPtsTicks += kAudioPacketDurationTicks;
                        estimatedAudioEndUs =
                            std::max(estimatedAudioEndUs, elapsedUs) + audioDurationUs;
                    }
                    const auto delivered = now;
                    int64_t intervalError = -1;
                    if (hasPreviousDelivery) {
                        const int64_t actualIntervalUs =
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                delivered - previousDeliveryTime).count();
                        const int64_t scheduledIntervalUs = step.scheduleUs - previousDeadlineUs;
                        intervalError = std::llabs(actualIntervalUs - scheduledIntervalUs);
                    }
                    const int64_t lateness = std::max<int64_t>(0,
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            delivered - (availabilityEpoch + std::chrono::microseconds(step.scheduleUs))).count());
                    recordDelivery(lateness, intervalError);
                    previousDeliveryTime = delivered;
                    previousDeadlineUs = step.scheduleUs;
                    hasPreviousDelivery = true;
                } else {
                    recordError(-3);
                }
            }
        });

        videoProducer.join();
        audioProducer.join();
        std::sort(audioAppendCallDurationsUs.begin(), audioAppendCallDurationsUs.end());
        int64_t audioAppendCallSumUs = 0;
        for (const int64_t durationUs : audioAppendCallDurationsUs)
            audioAppendCallSumUs += durationUs;
        const size_t audioAppendCallCount = audioAppendCallDurationsUs.size();
        const auto audioAppendPercentile = [&audioAppendCallDurationsUs, audioAppendCallCount](double p) -> int64_t {
            if (audioAppendCallCount == 0) return 0;
            const size_t index = static_cast<size_t>(
                std::ceil(p * static_cast<double>(audioAppendCallCount))) - 1;
            return audioAppendCallDurationsUs[std::min(index, audioAppendCallCount - 1)];
        };
        {
            std::lock_guard<std::mutex> lock(statsMutex);
            completedAudioAppendCallCount.store(static_cast<int>(audioAppendCallCount));
            completedAudioAppendCallMeanUs.store(audioAppendCallCount
                ? audioAppendCallSumUs / static_cast<int64_t>(audioAppendCallCount) : 0);
            completedAudioAppendCallMaxUs.store(audioAppendCallCount
                ? audioAppendCallDurationsUs.back() : 0);
            completedAudioAppendCallP95Us.store(audioAppendPercentile(0.95));
            completedAudioAppendCallP99Us.store(audioAppendPercentile(0.99));
            completedScenarioId.store(id);
            completedAppendCount.store(accepted);
            completedAppendErrors.store(errors);
            completedFirstAppendError.store(firstError);
            completedAudioDrops.store(audioDrops);
            completedMeanLatenessUs.store(latenessSamples
                ? totalLatenessUs / latenessSamples : 0);
            completedMaxLatenessUs.store(maxLatenessUs);
            std::sort(absoluteIntervalErrorsUs.begin(), absoluteIntervalErrorsUs.end());
            const size_t intervalCount = absoluteIntervalErrorsUs.size();
            int64_t intervalSumUs = 0;
            long double intervalSquareSum = 0.0L;
            for (const int64_t errorUs : absoluteIntervalErrorsUs) {
                intervalSumUs += errorUs;
                intervalSquareSum += static_cast<long double>(errorUs) * errorUs;
            }
            const auto percentile = [&](double p) -> int64_t {
                if (intervalCount == 0) return 0;
                const size_t index = static_cast<size_t>(
                    std::ceil(p * static_cast<double>(intervalCount))) - 1;
                return absoluteIntervalErrorsUs[std::min(index, intervalCount - 1)];
            };
            completedMeanAbsIntervalErrorUs.store(intervalCount
                ? intervalSumUs / static_cast<int64_t>(intervalCount) : 0);
            completedRmsIntervalErrorUs.store(intervalCount
                ? static_cast<int64_t>(std::llround(std::sqrt(
                    intervalSquareSum / static_cast<long double>(intervalCount)))) : 0);
            completedMaxAbsIntervalErrorUs.store(intervalCount
                ? absoluteIntervalErrorsUs.back() : 0);
            completedP95AbsIntervalErrorUs.store(percentile(0.95));
            completedP99AbsIntervalErrorUs.store(percentile(0.99));
        }

        if (!cancelled.load() && !isCancelled()) {
            completedDeliveryEndLocalUs.store(localUs());
            scenarioDeliveryEndPending.store(true);
            const Clock::time_point observationEnd =
                Clock::now() + std::chrono::seconds(5);
            std::unique_lock<std::mutex> lock(stateMutex);
            stateChanged.wait_until(lock, observationEnd, [&]() {
                return isCancelled();
            });
            if (isCancelled()) cancelled.store(true);
        }
        if (cancelled.load()) scenarioCancelledPending.store(true);
        else scenarioCompletePending.store(true);
    }

    void executeScenario(int id, int algorithm) {
        if (!buildScenario(id)) {
            setWorkerError("unknown_scenario_" + std::to_string(id));
            return;
        }
        completedAudioAppendCallCount.store(0);
        completedAudioAppendCallMeanUs.store(0);
        completedAudioAppendCallMaxUs.store(0);
        completedAudioAppendCallP95Us.store(0);
        completedAudioAppendCallP99Us.store(0);
        if (algorithm == 1) {
            executeMoonlightScenario(id);
            return;
        }

        int accepted = 0;
        int errors = 0;
        int firstError = 0;
        int64_t totalDeliveryLatenessUs = 0;
        int64_t maxDeliveryLatenessUs = 0;
        int deliveryTimingSamples = 0;
        std::vector<int64_t> scheduleIntervalErrorsUs;
        scheduleIntervalErrorsUs.reserve(steps.size() > 0 ? steps.size() - 1 : 0);
        Clock::time_point previousDeliveryTime{};
        int64_t previousDeadlineUs = 0;
        startedScenarioId.store(id);
        startedScenarioMode.store(selectedLatencyMode.load());
        startedScenarioAlgorithm.store(0);
        completedAudioDrops.store(0);
        activeScenarioId.store(id);
        startedScenarioSteps.store(static_cast<int>(steps.size()));
        const Clock::time_point start = Clock::now();
        startedScenarioStartLocalUs.store(localUs());
        scenarioStartPending.store(true);
        scenarioHasRun.store(true);

        bool cancelled = false;
        for (size_t stepIndex = 0; stepIndex < steps.size(); ++stepIndex) {
            const Step& step = steps[stepIndex];
            const Clock::time_point deadline = start +
                std::chrono::microseconds(step.scheduleUs);
            {
                std::unique_lock<std::mutex> lock(stateMutex);
                stateChanged.wait_until(lock, deadline, [this] {
                    return shutdown || restartRequested || !sourceOpen.load() ||
                        !audioOpen.load() || !videoOpen.load();
                });
                if (shutdown || restartRequested || !sourceOpen.load() ||
                    !audioOpen.load() || !videoOpen.load()) {
                    cancelled = true;
                }
            }
            if (cancelled) break;

            const auto actualDeliveryTime = Clock::now();
            const int64_t latenessUs = std::max<int64_t>(0,
                std::chrono::duration_cast<std::chrono::microseconds>(
                    actualDeliveryTime - deadline).count());
            totalDeliveryLatenessUs += latenessUs;
            maxDeliveryLatenessUs = std::max(maxDeliveryLatenessUs, latenessUs);
            if (deliveryTimingSamples > 0) {
                const int64_t actualIntervalUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        actualDeliveryTime - previousDeliveryTime).count();
                const int64_t scheduledIntervalUs = step.scheduleUs - previousDeadlineUs;
                scheduleIntervalErrorsUs.push_back(actualIntervalUs - scheduledIntervalUs);
            }
            previousDeliveryTime = actualDeliveryTime;
            previousDeadlineUs = step.scheduleUs;
            ++deliveryTimingSamples;

            if (step.video)
                appendVideo(step.index, accepted, errors, firstError);
            else
                appendAudio(step.index, step.ptsTicks, accepted, errors, firstError);
        }

        completedScenarioId.store(id);
        completedAppendCount.store(accepted);
        completedAppendErrors.store(errors);
        completedFirstAppendError.store(firstError);
        completedMeanLatenessUs.store(deliveryTimingSamples
            ? totalDeliveryLatenessUs / deliveryTimingSamples : 0);
        completedMaxLatenessUs.store(maxDeliveryLatenessUs);

        int64_t intervalAbsSumUs = 0;
        long double intervalSquareSum = 0.0L;
        std::vector<int64_t> absoluteIntervalErrorsUs;
        absoluteIntervalErrorsUs.reserve(scheduleIntervalErrorsUs.size());
        for (const int64_t errorUs : scheduleIntervalErrorsUs) {
            const int64_t absoluteErrorUs = std::llabs(errorUs);
            intervalAbsSumUs += absoluteErrorUs;
            intervalSquareSum += static_cast<long double>(errorUs) * errorUs;
            absoluteIntervalErrorsUs.push_back(absoluteErrorUs);
        }
        std::sort(absoluteIntervalErrorsUs.begin(), absoluteIntervalErrorsUs.end());
        const size_t intervalCount = absoluteIntervalErrorsUs.size();
        const auto percentile = [&absoluteIntervalErrorsUs, intervalCount](double p) -> int64_t {
            if (intervalCount == 0) return 0;
            const size_t index = static_cast<size_t>(
                std::ceil(p * static_cast<double>(intervalCount))) - 1;
            return absoluteIntervalErrorsUs[std::min(index, intervalCount - 1)];
        };
        completedMeanAbsIntervalErrorUs.store(intervalCount
            ? intervalAbsSumUs / static_cast<int64_t>(intervalCount) : 0);
        completedRmsIntervalErrorUs.store(intervalCount
            ? static_cast<int64_t>(std::llround(std::sqrt(
                intervalSquareSum / static_cast<long double>(intervalCount)))) : 0);
        completedMaxAbsIntervalErrorUs.store(intervalCount
            ? absoluteIntervalErrorsUs.back() : 0);
        completedP95AbsIntervalErrorUs.store(percentile(0.95));
        completedP99AbsIntervalErrorUs.store(percentile(0.99));

        if (!cancelled) {
            // Mark the end of packet submission, then observe the media clock for
            // a fixed five-second wall-clock interval without appending more data.
            completedDeliveryEndLocalUs.store(localUs());
            scenarioDeliveryEndPending.store(true);
            const Clock::time_point observationEnd =
                Clock::now() + std::chrono::seconds(5);
            std::unique_lock<std::mutex> lock(stateMutex);
            stateChanged.wait_until(lock, observationEnd, [this] {
                return shutdown || restartRequested || !sourceOpen.load() ||
                    !audioOpen.load() || !videoOpen.load();
            });
            if (shutdown || restartRequested || !sourceOpen.load() ||
                !audioOpen.load() || !videoOpen.load()) {
                cancelled = true;
            }
        }

        if (cancelled) scenarioCancelledPending.store(true);
        else scenarioCompletePending.store(true);
    }

    static void* workerEntry(void* context) {
        auto* self = static_cast<Diagnostic*>(context);
        pthread_detach(pthread_self());
        self->workerLoop();
        return nullptr;
    }

    void workerLoop() {
        if (!loadFixtures()) return;
        bool tracksConfigured = false;

        while (true) {
            {
                std::unique_lock<std::mutex> lock(stateMutex);
                stateChanged.wait(lock, [this, &tracksConfigured] {
                    return shutdown ||
                        (restartRequested && tracksConfigured) ||
                        (!tracksConfigured && sourceClosed.load() &&
                            replacementAttached.load()) ||
                        (tracksConfigured && initialized.load() &&
                            pendingScenario > 0 && !restartRequested);
                });
                if (shutdown) return;
            }

            bool doRestart = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                if (restartRequested && tracksConfigured) {
                    restartRequested = false;
                    doRestart = true;
                }
            }

            if (doRestart) {
                if (!closeForRestart()) {
                    restartInProgress.store(false);
                    continue;
                }
                tracksConfigured = false;
                continue;
            }

            if (!tracksConfigured && sourceClosed.load() &&
                replacementAttached.load()) {
                if (!registerTracksAndOpen()) {
                    initialized.store(false);
                    replacementAttached.store(false);
                    restartInProgress.store(false);
                    continue;
                }
                tracksConfigured = true;
                continue;
            }

            int scenario = 0;
            int algorithm = 0;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                if (tracksConfigured && initialized.load() && pendingScenario > 0 &&
                    !restartRequested) {
                    scenario = pendingScenario;
                    algorithm = pendingScenarioAlgorithm;
                    pendingScenario = 0;
                }
            }
            if (scenario > 0) executeScenario(scenario, algorithm);
        }
    }

    bool loadFixtures() {
        std::ifstream input("/test-video-1080p-5994.h264", std::ios::binary);
        if (!input) { setWorkerError("missing_real_h264_fixture"); return false; }
        videoSample.assign(std::istreambuf_iterator<char>(input), {});
        if (videoSample.empty()) { setWorkerError("empty_real_h264_fixture"); return false; }

        std::ifstream manifest("/video_manifest.csv");
        if (!manifest) { setWorkerError("missing_video_manifest"); return false; }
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
                setWorkerError("invalid_video_manifest_columns_" + std::to_string(videoPackets.size()));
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
                    setWorkerError("invalid_video_manifest_packet_" + std::to_string(index));
                    return false;
                }
                expectedOffset += packet.size;
                videoPackets.push_back(packet);
            } catch (...) {
                setWorkerError("invalid_video_manifest_value_" + std::to_string(videoPackets.size()));
                return false;
            }
        }
        if (videoPackets.size() != 600 || expectedOffset != videoSample.size()) {
            setWorkerError("video_manifest_fixture_mismatch_packets_" +
                std::to_string(videoPackets.size()) + "_bytes_" +
                std::to_string(expectedOffset) + "_fixture_bytes_" +
                std::to_string(videoSample.size()));
            return false;
        }
        size_t keyframeCount = 0;
        for (const auto& packet : videoPackets) if (packet.keyframe) ++keyframeCount;
        if (keyframeCount != 10) {
            setWorkerError("unexpected_video_keyframe_count_" + std::to_string(keyframeCount));
            return false;
        }

        pcm.resize(kAudioFrames * kAudioPacketCount * 2);
        for (size_t frame = 0; frame < kAudioFrames * kAudioPacketCount; ++frame) {
            const double phase = 2.0 * 3.141592653589793 * 440.0 *
                static_cast<double>(frame) / kSampleRate;
            const int16_t sample = static_cast<int16_t>(std::sin(phase) * 5000.0);
            pcm[frame * 2] = sample;
            pcm[frame * 2 + 1] = sample;
        }

        fixtureBytes.store(videoSample.size());
        fixtureReadyPending.store(true);
        return true;
    }

    bool init() {
        if (initStarted) return true;

        const auto version = samsung::wasm::EmssVersionInfo::Create();
        supportsAsyncAddTrack = version.has_decoding_mode;
        supportsUltraLowLatency = version.has_ultra_low_latency;
        emit(std::string("capabilities,emss=") + (version.has_emss ? "1" : "0") +
             ",legacy_emss=" + (version.has_legacy_emss ? "1" : "0") +
             ",decoding_mode=" + (version.has_decoding_mode ? "1" : "0") +
             ",ultra_low=" + (version.has_ultra_low_latency ? "1" : "0"));
        if (!version.has_emss && !version.has_legacy_emss) {
            emit("error,emss_not_supported");
            return false;
        }
        if (selectedLatencyMode.load() == 1 && !supportsUltraLowLatency) {
            emit("error,ultra_low_latency_not_supported");
            return false;
        }

        source = std::make_unique<Source>(
            selectedLatencyMode.load() == 1 ? Source::LatencyMode::kUltraLow : Source::LatencyMode::kLow,
            Source::RenderingMode::kMediaElement);
        activeSourceMode.store(selectedLatencyMode.load());
        if (!source->IsValid()) {
            emit("error,source_invalid");
            return false;
        }
        auto listenerResult = source->SetListener(this);
        if (!listenerResult) {
            emit("error,set_listener," +
                std::to_string(static_cast<int>(listenerResult.operation_result)));
            return false;
        }

        auto setSrcResult = media.SetSrc(source.get());
        if (!setSrcResult) {
            emit("error,set_src," +
                std::to_string(static_cast<int>(setSrcResult.operation_result)));
            return false;
        }

        epoch = Clock::now();
        initStarted = true;
        replacementAttached.store(true);
        const int threadResult = pthread_create(
            &workerThread, nullptr, workerEntry, this);
        if (threadResult != 0) {
            emit("error,pthread_create," + std::to_string(threadResult));
            initStarted = false;
            return false;
        }

        polling = true;
        emscripten_async_call(poll, this, 20);
        emit("architecture,main_control_worker_av_sender,session_ids=enabled");
        emit("setup,waiting_for_source_closed");
        return true;
    }

    void runScenario(int mode, int id, int algorithm) {
        if (mode < 0 || mode > 1 || id < 1 || id > 4 || algorithm < 0 || algorithm > 1) {
            emit("error,unknown_mode_or_scenario");
            return;
        }
        selectedLatencyMode.store(mode);
        if (!initStarted && !init()) {
            emit("scenario_rejected," + std::to_string(id) + ",initialization_failed");
            return;
        }
        if (mode == 1 && !supportsUltraLowLatency) {
            emit("scenario_rejected," + std::to_string(id) + ",mode=kUltraLow,reason=not_supported");
            return;
        }

        {
            std::lock_guard<std::mutex> lock(stateMutex);
            pendingScenario = id;
            pendingScenarioAlgorithm = algorithm;
            const bool sourceModeChange = activeSourceMode.load() != mode;
            if ((scenarioHasRun.load() || sourceModeChange) &&
                !restartInProgress.exchange(true)) {
                initialized.store(false);
                restartRequested = true;
            }
        }
        stateChanged.notify_all();
        emit(std::string("scenario_request,") + (mode == 1 ? "kUltraLow," : "kLow,") + std::to_string(id) + ",algorithm=" + (algorithm == 1 ? "moonlight_reference" : "shared_scheduler"));
    }
};

Diagnostic::TrackEvents::TrackEvents(
    Diagnostic* owner, bool isVideo, uint64_t generation)
    : owner_(owner), isVideo_(isVideo), generation_(generation) {}

void Diagnostic::TrackEvents::OnTrackOpen() {
    owner_->setTrackOpen(isVideo_, true, generation_);
}

void Diagnostic::TrackEvents::OnTrackClosed(
    samsung::wasm::ElementaryMediaTrack::CloseReason) {
    owner_->setTrackOpen(isVideo_, false, generation_);
}

void Diagnostic::TrackEvents::OnSessionIdChanged(SessionId sessionId) {
    owner_->setTrackSession(isVideo_, sessionId, generation_);
}

void Diagnostic::TrackEvents::OnAppendError(OperationResult result) {
    if (generation_ != owner_->trackGeneration.load()) return;
    owner_->appendCallbackErrors.fetch_add(1);
    owner_->lastAppendCallbackError.store(static_cast<int>(result));
}

Diagnostic g_diag;
}

extern "C" {
EMSCRIPTEN_KEEPALIVE int diagInit() { return g_diag.init() ? 0 : -1; }
EMSCRIPTEN_KEEPALIVE void diagRunScenario(int mode, int scenario, int algorithm) {
    g_diag.runScenario(mode, scenario, algorithm);
}
}

int main() {
    return 0;
}
