#define _POSIX_C_SOURCE 200809L
#include "local_test_feeder.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    pthread_t caller;
    pthread_t submitter;
    int submitted;
    int video;
    int audio;
    uint32_t audio_skip_samples;
    uint32_t audio_discard_padding_samples;
    int wrong_thread;
    int finished;
    int finish_result;
    int submit_result;
    int attempt_self_join;
    int self_join_result;
    ml_local_test_feeder *feeder;
    int order[8];
} test_state;

static int submit_packet(void *opaque, const ml_local_test_packet *packet)
{
    test_state *state = (test_state *)opaque;
    if (state->submitted++ == 0) state->submitter = pthread_self();
    if (pthread_equal(pthread_self(), state->caller)) state->wrong_thread = 1;
    if (packet->stream == ML_LOCAL_TEST_VIDEO) state->video++;
    if (packet->stream == ML_LOCAL_TEST_AUDIO) state->audio++;
    if (packet->stream == ML_LOCAL_TEST_AUDIO) {
        if (packet->skip_samples) state->audio_skip_samples = packet->skip_samples;
        if (packet->discard_padding_samples)
            state->audio_discard_padding_samples = packet->discard_padding_samples;
    }
    state->order[state->submitted - 1] = (int)packet->stream;
    if (state->attempt_self_join) {
        state->attempt_self_join = 0;
        state->self_join_result = ml_local_test_feeder_join(state->feeder);
    }
    return state->submit_result;
}

static void finished(void *opaque, int result)
{
    test_state *state = (test_state *)opaque;
    state->finished++;
    state->finish_result = result;
}

static void sleep_ms(long ms)
{
    struct timespec delay = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&delay, NULL);
}

static void test_start_feed_join_and_thread_isolation(void)
{
    static const uint8_t v0[] = {1}, v1[] = {2}, a0[] = {3}, a1[] = {4};
    ml_local_test_packet video[] = {
        { ML_LOCAL_TEST_VIDEO, v0, sizeof(v0), 0, 0, 40000, 1, 0, 0 },
        { ML_LOCAL_TEST_VIDEO, v1, sizeof(v1), 40000, 40000, 40000, 0, 0, 0 }
    };
    ml_local_test_packet audio[] = {
        { ML_LOCAL_TEST_AUDIO, a0, sizeof(a0), 0, 0, 20000, 0, 120, 0 },
        { ML_LOCAL_TEST_AUDIO, a1, sizeof(a1), 20000, 20000, 20000, 0, 0, 172 }
    };
    ml_local_test_feeder feeder;
    test_state state;
    ml_local_test_feeder_config config;

    memset(&state, 0, sizeof(state));
    state.caller = pthread_self();
    memset(&config, 0, sizeof(config));
    config.video = video;
    config.video_count = 2;
    config.audio = audio;
    config.audio_count = 2;
    config.submit = submit_packet;
    config.finished = finished;
    config.userdata = &state;

    assert(ml_local_test_feeder_init(&feeder) == 0);
    assert(ml_local_test_feeder_start(&feeder, &config) == 0);
    assert(ml_local_test_feeder_join(&feeder) == 0);
    assert(ml_local_test_feeder_get_state(&feeder) == ML_LOCAL_TEST_FEEDER_FINISHED);
    assert(state.submitted == 4 && state.video == 2 && state.audio == 2);
    assert(!state.wrong_thread);
    assert(video[0].keyframe == 1 && video[1].keyframe == 0);
    assert(state.audio_skip_samples == 120);
    assert(state.audio_discard_padding_samples == 172);
    assert(state.order[0] == ML_LOCAL_TEST_VIDEO);
    assert(state.order[1] == ML_LOCAL_TEST_AUDIO);
    assert(state.order[2] == ML_LOCAL_TEST_AUDIO);
    assert(state.order[3] == ML_LOCAL_TEST_VIDEO);
    assert(state.finished == 1 && state.finish_result == 0);
    ml_local_test_feeder_destroy(&feeder);
}

static void test_stop_interrupts_future_deadline(void)
{
    static const uint8_t v[] = {1};
    ml_local_test_packet video[] = {
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 0, 0, 40000, 1, 0, 0 },
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 5000000, 5000000, 40000, 0, 0, 0 }
    };
    ml_local_test_feeder feeder;
    test_state state;
    ml_local_test_feeder_config config;

    memset(&state, 0, sizeof(state));
    state.caller = pthread_self();
    memset(&config, 0, sizeof(config));
    config.video = video;
    config.video_count = 2;
    config.submit = submit_packet;
    config.finished = finished;
    config.userdata = &state;

    assert(ml_local_test_feeder_init(&feeder) == 0);
    assert(ml_local_test_feeder_start(&feeder, &config) == 0);
    sleep_ms(20);
    assert(ml_local_test_feeder_stop(&feeder) == 0);
    assert(ml_local_test_feeder_join(&feeder) == 0);
    assert(state.submitted == 1);
    assert(state.finished == 1 && state.finish_result == 1);
    ml_local_test_feeder_destroy(&feeder);
}

static void test_submit_failure_propagates(void)
{
    static const uint8_t v[] = {1};
    ml_local_test_packet video[] = {
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 0, 0, 40000, 1, 0, 0 },
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 40000, 40000, 40000, 0, 0, 0 }
    };
    ml_local_test_feeder feeder;
    test_state state;
    ml_local_test_feeder_config config;

    memset(&state, 0, sizeof(state));
    state.caller = pthread_self();
    state.submit_result = 1;
    memset(&config, 0, sizeof(config));
    config.video = video;
    config.video_count = 2;
    config.submit = submit_packet;
    config.finished = finished;
    config.userdata = &state;

    assert(ml_local_test_feeder_init(&feeder) == 0);
    assert(ml_local_test_feeder_start(&feeder, &config) == 0);
    assert(ml_local_test_feeder_join(&feeder) == 0);
    assert(state.submitted == 1);
    assert(state.finished == 1 && state.finish_result == -4);
    ml_local_test_feeder_destroy(&feeder);
}

static void test_callback_cannot_self_join(void)
{
    static const uint8_t v[] = {1};
    ml_local_test_packet video[] = {
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 0, 0, 40000, 1, 0, 0 }
    };
    ml_local_test_feeder feeder;
    test_state state;
    ml_local_test_feeder_config config;

    memset(&state, 0, sizeof(state));
    state.caller = pthread_self();
    state.attempt_self_join = 1;
    state.feeder = &feeder;
    memset(&config, 0, sizeof(config));
    config.video = video;
    config.video_count = 1;
    config.submit = submit_packet;
    config.finished = finished;
    config.userdata = &state;

    assert(ml_local_test_feeder_init(&feeder) == 0);
    assert(ml_local_test_feeder_start(&feeder, &config) == 0);
    assert(ml_local_test_feeder_join(&feeder) == 0);
    assert(state.submitted == 1);
    assert(state.self_join_result == -1);
    assert(state.finished == 1 && state.finish_result == 0);
    ml_local_test_feeder_destroy(&feeder);
}

static void test_rejects_non_monotonic_input(void)
{
    static const uint8_t v[] = {1};
    ml_local_test_packet video[] = {
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 100, 100, 40, 1, 0, 0 },
        { ML_LOCAL_TEST_VIDEO, v, sizeof(v), 50, 50, 40, 0, 0, 0 }
    };
    ml_local_test_feeder feeder;
    ml_local_test_feeder_config config;
    memset(&config, 0, sizeof(config));
    config.video = video;
    config.video_count = 2;
    config.submit = submit_packet;
    assert(ml_local_test_feeder_init(&feeder) == 0);
    assert(ml_local_test_feeder_start(&feeder, &config) == -1);
    ml_local_test_feeder_destroy(&feeder);
}

int main(void)
{
    test_start_feed_join_and_thread_isolation();
    test_stop_interrupts_future_deadline();
    test_submit_failure_propagates();
    test_callback_cannot_self_join();
    test_rejects_non_monotonic_input();
    puts("Local media feeder lifecycle tests passed.");
    return 0;
}
