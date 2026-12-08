/*
 * nudge_obs_queue.h - bounded single-producer/single-consumer record queue.
 *
 * Exactly one producer calls try_push and exactly one consumer calls try_pop.
 * Initialize before either thread starts. Do not reset while either is active.
 */
#ifndef NUDGE_OBS_QUEUE_H
#define NUDGE_OBS_QUEUE_H

#include <stdbool.h>
#include <stdint.h>
#include "nudge_obs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NUDGE_OBS_QUEUE_CAPACITY 256u
#define NUDGE_OBS_QUEUE_MASK (NUDGE_OBS_QUEUE_CAPACITY - 1u)

typedef struct {
    NudgeObsRecord records[NUDGE_OBS_QUEUE_CAPACITY];
    uint32_t write_pos;
    uint32_t read_pos;
    uint32_t dropped_total;
} NudgeObsQueue;

/* init_at is useful for deterministic wraparound tests; call only while quiescent. */
void nudge_obs_queue_init(NudgeObsQueue *queue);
void nudge_obs_queue_init_at(NudgeObsQueue *queue, uint32_t initial_pos);

/* False means full; the incoming record is discarded, never an older record. */
bool nudge_obs_queue_try_push(NudgeObsQueue *queue,
                              const NudgeObsRecord *record);
bool nudge_obs_queue_try_pop(NudgeObsQueue *queue, NudgeObsRecord *record);

/* Monotonic modulo-2^32 count of producer-side full-queue drops. */
uint32_t nudge_obs_queue_dropped_total(const NudgeObsQueue *queue);

#ifdef __cplusplus
}
#endif
#endif
