#include "../local_test_emss_lifecycle.h"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>

using Events = EmssLifecycleEvents<unsigned>;

static void test_async_source_and_track_open_order()
{
    Events events;
    std::mutex mutex;
    std::condition_variable changed;
    bool delivered = false;
    std::thread callbacks([&] {
        events.source_opened();
        events.track_opened(false, true);
        events.session_changed(false, 11);
        events.track_opened(true, true);
        events.session_changed(true, 22);
        {
            std::lock_guard<std::mutex> lock(mutex);
            delivered = true;
        }
        changed.notify_one();
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        assert(changed.wait_for(lock, std::chrono::seconds(1), [&] { return delivered; }));
    }
    callbacks.join();
    assert(events.tracks_ready());
    assert(events.session_id(false) == 11);
    assert(events.session_id(true) == 22);
}

static void test_session_id_changes_are_observed()
{
    Events events;
    events.source_opened();
    events.track_opened(false, true);
    events.track_opened(true, true);
    events.session_changed(false, 7);
    events.session_changed(true, 9);
    assert(events.tracks_ready());
    events.session_changed(true, 10);
    assert(events.session_id(true) == 10);
    assert(events.tracks_ready());
}

static void test_close_callback_is_a_teardown_barrier()
{
    Events events;
    events.source_opened();
    assert(!events.source_is_closed());
    events.source_not_open();
    assert(!events.source_is_open());
    assert(!events.source_is_closed());
    events.source_closed();
    assert(events.source_is_closed());
    assert(!events.source_is_open());
    events.source_opened();
    assert(!events.source_is_closed());
    assert(events.source_is_open());
}

static void test_track_close_and_reopen()
{
    Events events;
    events.track_opened(false, true);
    events.track_opened(true, true);
    assert(events.track_is_open(false) && events.track_is_open(true));
    events.track_opened(true, false);
    assert(events.track_is_open(false) && !events.track_is_open(true));
    events.track_opened(true, true);
    assert(events.track_is_open(true));
}

static void test_async_append_error_is_first_error_and_sticky()
{
    Events events;
    events.append_error(41);
    events.append_error(42);
    assert(events.append_error_code() == 41);
    events.clear_append_error();
    assert(events.append_error_code() == 0);
    events.append_error(-7);
    assert(events.append_error_code() == -7);
}

static void test_callbacks_racing_close()
{
    Events events;
    std::thread source([&] {
        for (unsigned i = 0; i < 10000; ++i) {
            events.source_opened();
            events.source_closed();
        }
    });
    std::thread tracks([&] {
        for (unsigned i = 0; i < 10000; ++i) {
            events.track_opened(false, true);
            events.session_changed(false, i + 1);
            events.track_opened(true, true);
            events.session_changed(true, i + 1);
            events.append_error(static_cast<int>(i + 1));
        }
    });
    source.join();
    tracks.join();
    assert(events.source_is_closed() || events.source_is_open());
    assert(events.session_is_ready(false) && events.session_is_ready(true));
    assert(events.session_id(false) != 0 && events.session_id(true) != 0);
    assert(events.append_error_code() != 0);
}

int main()
{
    test_async_source_and_track_open_order();
    test_session_id_changes_are_observed();
    test_close_callback_is_a_teardown_barrier();
    test_track_close_and_reopen();
    test_async_append_error_is_first_error_and_sticky();
    test_callbacks_racing_close();
    std::cout << "EMSS callback lifecycle mock tests passed.\\n";
    return 0;
}
