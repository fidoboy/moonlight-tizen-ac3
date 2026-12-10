#include "nudge_obs_queue.h"

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define STRESS_ITEMS 500000u

static NudgeObsRecord make_record(uint32_t seq)
{
    NudgeObsRecord r;
    memset(&r, 0, sizeof(r));
    r.seq = seq;
    r.epoch = 9u;
    r.t_mono_ms = (uint64_t)seq * 10u;
    r.lead_ms = (int32_t)seq;
    r.correction_us = (int64_t)seq * 1000;
    return r;
}

static void test_full_queue_discards_new_record(void)
{
    NudgeObsQueue q;
    NudgeObsRecord in, out;
    uint32_t i;
    nudge_obs_queue_init(&q);
    for (i = 0; i < NUDGE_OBS_QUEUE_CAPACITY; ++i) {
        in = make_record(i);
        assert(nudge_obs_queue_try_push(&q, &in));
    }
    in = make_record(9999u);
    assert(!nudge_obs_queue_try_push(&q, &in));
    assert(nudge_obs_queue_dropped_total(&q) == 1u);
    for (i = 0; i < NUDGE_OBS_QUEUE_CAPACITY; ++i) {
        assert(nudge_obs_queue_try_pop(&q, &out));
        assert(out.seq == i);
    }
    assert(!nudge_obs_queue_try_pop(&q, &out));
}

static void test_index_wraparound(void)
{
    NudgeObsQueue q;
    NudgeObsRecord in, out;
    uint32_t i;
    nudge_obs_queue_init_at(&q, UINT32_MAX - 127u);
    for (i = 0; i < NUDGE_OBS_QUEUE_CAPACITY; ++i) {
        in = make_record(i);
        assert(nudge_obs_queue_try_push(&q, &in));
    }
    for (i = 0; i < NUDGE_OBS_QUEUE_CAPACITY; ++i) {
        assert(nudge_obs_queue_try_pop(&q, &out));
        assert(out.seq == i);
    }
    assert(!nudge_obs_queue_try_pop(&q, &out));
    assert(nudge_obs_queue_dropped_total(&q) == 0u);
}

typedef struct {
    NudgeObsQueue *queue;
    uint32_t count;
} StressArgs;

static void *producer(void *opaque)
{
    StressArgs *a = opaque;
    uint32_t i;
    for (i = 0; i < a->count; ++i) {
        NudgeObsRecord r = make_record(i);
        while (!nudge_obs_queue_try_push(a->queue, &r)) { }
    }
    return NULL;
}

static void *consumer(void *opaque)
{
    StressArgs *a = opaque;
    uint32_t expected = 0;
    while (expected < a->count) {
        NudgeObsRecord r;
        if (!nudge_obs_queue_try_pop(a->queue, &r))
            continue;
        assert(r.seq == expected);
        assert(r.epoch == 9u);
        assert(r.t_mono_ms == (uint64_t)expected * 10u);
        assert(r.lead_ms == (int32_t)expected);
        assert(r.correction_us == (int64_t)expected * 1000);
        ++expected;
    }
    return NULL;
}

static void test_spsc_concurrency(void)
{
    NudgeObsQueue q;
    pthread_t p, c;
    StressArgs args;
    nudge_obs_queue_init(&q);
    args.queue = &q;
    args.count = STRESS_ITEMS;
    assert(pthread_create(&p, NULL, producer, &args) == 0);
    assert(pthread_create(&c, NULL, consumer, &args) == 0);
    assert(pthread_join(p, NULL) == 0);
    assert(pthread_join(c, NULL) == 0);
    /* The deterministic full-queue test above owns drop-count validation. */
    {
        NudgeObsRecord r;
        assert(!nudge_obs_queue_try_pop(&q, &r));
    }
}

int main(void)
{
    test_full_queue_discards_new_record();
    test_index_wraparound();
    test_spsc_concurrency();
    puts("nudge_obs_queue_test: PASS");
    return 0;
}
