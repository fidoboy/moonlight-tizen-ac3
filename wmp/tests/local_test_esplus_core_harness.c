/*
 * White-box harness for the production ESPlus local-test callbacks, packet
 * hand-off and teardown. Including the implementation keeps its static
 * lifecycle functions under test; external firmware calls are deterministic
 * mocks and no Samsung player or display is required.
 */
#include "../engine/mlclient/local_test_esplus.c"

#include <assert.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int mock_start_calls;
static int mock_submit_calls;
static int mock_submit_sequence[8];
static uint64_t mock_pts[8];
static uint64_t mock_duration[8];
static wmp_esplus_submit_status_e mock_submit_status = WMP_ESPLUS_SUBMIT_SUCCESS;
static atomic_int mock_teardown_done = ATOMIC_VAR_INIT(0);

wmp_esplus_call_result_t wmp_esplus_adapter_start(wmp_esplus_adapter_t *adapter)
{
    wmp_esplus_call_result_t r = { WMP_ESPLUS_CALL_SUCCESS, 1 };
    (void)adapter;
    ++mock_start_calls;
    return r;
}

wmp_esplus_submit_result_t wmp_esplus_adapter_submit(
    wmp_esplus_adapter_t *adapter, const wmp_esplus_packet_t *packet)
{
    wmp_esplus_submit_result_t r;
    (void)adapter;
    assert(packet != NULL);
    if (mock_submit_status == WMP_ESPLUS_SUBMIT_SUCCESS) {
        assert(mock_submit_calls < 8);
        mock_submit_sequence[mock_submit_calls] = packet->type;
        mock_pts[mock_submit_calls] = packet->pts_ns;
        mock_duration[mock_submit_calls] = packet->duration_ns;
        ++mock_submit_calls;
    }
    r.status = mock_submit_status;
    r.raw_status = mock_submit_status == WMP_ESPLUS_SUBMIT_SUCCESS ? 4 : 3;
    return r;
}

wmp_esplus_call_result_t wmp_esplus_adapter_stop(wmp_esplus_adapter_t *a)
{ wmp_esplus_call_result_t r = { WMP_ESPLUS_CALL_SUCCESS, 1 }; (void)a; return r; }
wmp_esplus_call_result_t wmp_esplus_adapter_close(wmp_esplus_adapter_t *a)
{ wmp_esplus_call_result_t r = { WMP_ESPLUS_CALL_SUCCESS, 1 }; (void)a; return r; }
wmp_esplus_call_result_t wmp_esplus_adapter_destroy(wmp_esplus_adapter_t *a)
{ wmp_esplus_call_result_t r = { WMP_ESPLUS_CALL_SUCCESS, 1 }; (void)a; return r; }
void wmp_esplus_adapter_unbind(wmp_esplus_adapter_t *a) { (void)a; }
void wmp_esplus_close(wmp_esplus_api_t *a) { (void)a; }

int ml_local_test_feeder_stop(ml_local_test_feeder *f) { (void)f; return 0; }
int ml_local_test_feeder_join(ml_local_test_feeder *f) { (void)f; return 0; }
void ml_local_test_feeder_destroy(ml_local_test_feeder *f) { (void)f; }

static void reset_test_state(void)
{
    memset(&g_test.adapter, 0, sizeof(g_test.adapter));
    memset(&g_test.api, 0, sizeof(g_test.api));
    memset(&g_test.ecore, 0, sizeof(g_test.ecore));
    g_test.player = NULL;
    g_test.bound = 0;
    g_test.ready_audio = 0;
    g_test.ready_video = 0;
    g_test.prepare_done = 0;
    g_test.prepare_success = 0;
    g_test.prepared = 1;
    g_test.started = 0;
    g_test.pending_audio_count = 0;
    g_test.timestamp_origin_us = 100;
    g_test.video_submitted = 0;
    g_test.error[0] = '\0';
    atomic_store(&g_test.error_code, 0);
    atomic_store(&g_test.stop_requested, 0);
    atomic_store(&g_test.callbacks_inflight, 0);
    atomic_store(&g_test.generation, 42);
    mock_start_calls = 0;
    mock_submit_calls = 0;
    memset(mock_submit_sequence, 0, sizeof(mock_submit_sequence));
    memset(mock_pts, 0, sizeof(mock_pts));
    memset(mock_duration, 0, sizeof(mock_duration));
    mock_submit_status = WMP_ESPLUS_SUBMIT_SUCCESS;
}

static void test_audio_preroll_waits_for_video_start(void)
{
    static const uint8_t audio_bytes[] = { 0x11, 0x22 };
    static const uint8_t video_bytes[] = { 0x00, 0x00, 0x01, 0x65 };
    ml_local_test_packet audio = {
        ML_LOCAL_TEST_AUDIO, audio_bytes, sizeof(audio_bytes),
        200, 200, 20000, 0, 0, 0
    };
    ml_local_test_packet video = {
        ML_LOCAL_TEST_VIDEO, video_bytes, sizeof(video_bytes),
        150, 150, 40000, 1, 0, 0
    };

    reset_test_state();
    assert(submit_packet(&g_test, &audio) == 0);
    assert(g_test.pending_audio_count == 1);
    assert(mock_start_calls == 0 && mock_submit_calls == 0);

    assert(submit_packet(&g_test, &video) == 0);
    assert(mock_start_calls == 1);
    assert(mock_submit_calls == 2);
    assert(mock_submit_sequence[0] == WMP_ESPLUS_STREAM_AUDIO);
    assert(mock_submit_sequence[1] == WMP_ESPLUS_STREAM_VIDEO);
    assert(mock_pts[0] == 100000);
    assert(mock_pts[1] == 50000);
    assert(mock_duration[0] == 20000000);
    assert(mock_duration[1] == 40000000);
    assert(g_test.started == 1 && g_test.pending_audio_count == 0);
    assert(g_test.video_submitted == 1);
}

static void test_opus_end_trim_duration_reaches_native_packet(void)
{
    static const uint8_t audio_bytes[] = { 0x7f, 0xe0 };
    ml_local_test_packet audio = {
        ML_LOCAL_TEST_AUDIO, audio_bytes, sizeof(audio_bytes),
        200, 200, 1417, 0, 0, 0
    };

    reset_test_state();
    g_test.prepared = 0;
    assert(submit_packet(&g_test, &audio) == 0);
    assert(mock_submit_calls == 1);
    assert(mock_pts[0] == 100000);
    assert(mock_duration[0] == 1417000);
}

static void test_prepare_and_error_callbacks_are_generation_scoped(void)
{
    void *context = (void *)(uintptr_t)42;
    reset_test_state();

    callback_ready(WMP_ESPLUS_STREAM_AUDIO, context);
    callback_ready(WMP_ESPLUS_STREAM_VIDEO, context);
    assert(g_test.ready_audio && g_test.ready_video);

    callback_prepared(true, context);
    assert(g_test.prepare_done && g_test.prepare_success);

    callback_ready(WMP_ESPLUS_STREAM_AUDIO, (void *)(uintptr_t)41);
    assert(g_test.ready_audio);

    callback_error(73, (void *)(uintptr_t)41);
    assert(atomic_load(&g_test.error_code) == 0);

    callback_error(73, context);
    assert(atomic_load(&g_test.error_code) == 73);
    assert(strcmp(g_test.error, "esplus_native_error") == 0);
}

static void test_late_prepare_callback_after_stop_is_ignored(void)
{
    reset_test_state();
    atomic_store(&g_test.stop_requested, 1);
    callback_prepared(true, (void *)(uintptr_t)42);
    assert(g_test.prepare_done == 0);
    assert(g_test.prepare_success == 0);
    assert(atomic_load(&g_test.callbacks_inflight) == 0);
}

static void test_conflict_callback_stops_local_test(void)
{
    reset_test_state();
    callback_conflict((void *)(uintptr_t)42);
    assert(atomic_load(&g_test.error_code) == -1);
    assert(strcmp(g_test.error, "esplus_resource_conflict") == 0);
}

static void *teardown_thread(void *unused)
{
    (void)unused;
    teardown_player(&g_test);
    atomic_store(&mock_teardown_done, 1);
    return NULL;
}

static void test_teardown_waits_for_callback_quiescence(void)
{
    pthread_t thread;
    unsigned original_generation;
    reset_test_state();
    atomic_store(&g_test.callbacks_inflight, 1);
    original_generation = atomic_load(&g_test.generation);
    atomic_store(&mock_teardown_done, 0);

    assert(pthread_create(&thread, NULL, teardown_thread, NULL) == 0);
    while (atomic_load(&g_test.generation) == original_generation) {
        struct timespec pause = { 0, 1000000 };
        nanosleep(&pause, NULL);
    }
    {
        struct timespec pause = { 0, 10000000 };
        nanosleep(&pause, NULL);
    }
    assert(atomic_load(&mock_teardown_done) == 0);
    callback_leave(&g_test);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&mock_teardown_done) == 1);
    assert(atomic_load(&g_test.callbacks_inflight) == 0);
}

static void test_stop_during_startup_wakes_waiters(void)
{
    reset_test_state();
    atomic_store(&g_test.state, LOCAL_ESPLUS_STARTING);
    ml_local_esplus_test_stop();
    assert(atomic_load(&g_test.stop_requested) == 1);
    assert(atomic_load(&g_test.state) == LOCAL_ESPLUS_STOPPING);
}

int main(void)
{
    test_audio_preroll_waits_for_video_start();
    test_opus_end_trim_duration_reaches_native_packet();
    test_prepare_and_error_callbacks_are_generation_scoped();
    test_late_prepare_callback_after_stop_is_ignored();
    test_conflict_callback_stops_local_test();
    test_teardown_waits_for_callback_quiescence();
    test_stop_during_startup_wakes_waiters();
    puts("ESPlus production-core lifecycle harness passed.");
    return 0;
}
