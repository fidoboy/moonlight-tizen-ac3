#ifndef LOCAL_TEST_EMSS_LIFECYCLE_H
#define LOCAL_TEST_EMSS_LIFECYCLE_H

#include <atomic>
#include <cstdint>

/*
 * SDK-independent state updated by the real EMSS source/track listeners.
 * Keeping callback state here lets the harness inject the same events as the
 * Samsung listeners without substituting a Moonlight streaming session.
 */
template <typename SessionId>
class EmssLifecycleEvents {
public:
    void reset() {
        source_open_.store(false, std::memory_order_release);
        source_closed_.store(false, std::memory_order_release);
        audio_open_.store(false, std::memory_order_release);
        video_open_.store(false, std::memory_order_release);
        audio_session_ready_.store(false, std::memory_order_release);
        video_session_ready_.store(false, std::memory_order_release);
        audio_session_.store(0, std::memory_order_release);
        video_session_.store(0, std::memory_order_release);
        append_error_.store(0, std::memory_order_release);
    }
    void source_opened() {
        source_closed_.store(false, std::memory_order_release);
        source_open_.store(true, std::memory_order_release);
    }
    void source_not_open() {
        source_open_.store(false, std::memory_order_release);
    }
    void source_closed() {
        source_open_.store(false, std::memory_order_release);
        source_closed_.store(true, std::memory_order_release);
    }
    void track_opened(bool video, bool open) {
        (video ? video_open_ : audio_open_).store(open, std::memory_order_release);
    }
    void session_changed(bool video, uint64_t id) {
        (video ? video_session_ : audio_session_).store(id, std::memory_order_release);
        (video ? video_session_ready_ : audio_session_ready_).store(
            true, std::memory_order_release);
    }
    void session_ready(bool video) {
        (video ? video_session_ready_ : audio_session_ready_).store(
            true, std::memory_order_release);
    }
    void append_error(int code) {
        int expected = 0;
        append_error_.compare_exchange_strong(expected, code,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }
    void clear_append_error() { append_error_.store(0, std::memory_order_release); }

    bool source_is_open() const { return source_open_.load(std::memory_order_acquire); }
    bool source_is_closed() const { return source_closed_.load(std::memory_order_acquire); }
    bool track_is_open(bool video) const {
        return (video ? video_open_ : audio_open_).load(std::memory_order_acquire);
    }
    bool session_is_ready(bool video) const {
        return (video ? video_session_ready_ : audio_session_ready_).load(
            std::memory_order_acquire);
    }
    uint64_t session_id(bool video) const {
        return (video ? video_session_ : audio_session_).load(std::memory_order_acquire);
    }
    int append_error_code() const {
        return append_error_.load(std::memory_order_acquire);
    }
    bool tracks_ready() const {
        return source_is_open() && track_is_open(false) && track_is_open(true) &&
            session_is_ready(false) && session_is_ready(true);
    }

private:
    std::atomic<bool> source_open_{false};
    std::atomic<bool> source_closed_{false};
    std::atomic<bool> audio_open_{false};
    std::atomic<bool> video_open_{false};
    std::atomic<bool> audio_session_ready_{false};
    std::atomic<bool> video_session_ready_{false};
    std::atomic<uint64_t> audio_session_{0};
    std::atomic<uint64_t> video_session_{0};
    std::atomic<int> append_error_{0};
};

#endif
