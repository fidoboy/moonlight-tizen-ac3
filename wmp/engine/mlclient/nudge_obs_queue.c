#include "nudge_obs_queue.h"

#include <string.h>

#if (NUDGE_OBS_QUEUE_CAPACITY == 0u) || \
    ((NUDGE_OBS_QUEUE_CAPACITY & NUDGE_OBS_QUEUE_MASK) != 0u)
#error "NUDGE_OBS_QUEUE_CAPACITY must be a power of two"
#endif

void nudge_obs_queue_init_at(NudgeObsQueue *queue, uint32_t initial_pos)
{
    if (!queue) return;
    memset(queue, 0, sizeof(*queue));
    __atomic_store_n(&queue->write_pos, initial_pos, __ATOMIC_RELAXED);
    __atomic_store_n(&queue->read_pos, initial_pos, __ATOMIC_RELAXED);
}

void nudge_obs_queue_init(NudgeObsQueue *queue)
{
    nudge_obs_queue_init_at(queue, 0u);
}

bool nudge_obs_queue_try_push(NudgeObsQueue *queue,
                              const NudgeObsRecord *record)
{
    uint32_t write_pos, read_pos;

    if (!queue || !record) return false;

    write_pos = __atomic_load_n(&queue->write_pos, __ATOMIC_RELAXED);
    read_pos = __atomic_load_n(&queue->read_pos, __ATOMIC_ACQUIRE);
    if ((uint32_t)(write_pos - read_pos) >= NUDGE_OBS_QUEUE_CAPACITY) {
        (void)__atomic_fetch_add(&queue->dropped_total, 1u, __ATOMIC_RELAXED);
        return false;
    }

    queue->records[write_pos & NUDGE_OBS_QUEUE_MASK] = *record;
    __atomic_store_n(&queue->write_pos, write_pos + 1u, __ATOMIC_RELEASE);
    return true;
}

bool nudge_obs_queue_try_pop(NudgeObsQueue *queue, NudgeObsRecord *record)
{
    uint32_t read_pos, write_pos;

    if (!queue || !record) return false;

    read_pos = __atomic_load_n(&queue->read_pos, __ATOMIC_RELAXED);
    write_pos = __atomic_load_n(&queue->write_pos, __ATOMIC_ACQUIRE);
    if (read_pos == write_pos)
        return false;

    *record = queue->records[read_pos & NUDGE_OBS_QUEUE_MASK];
    __atomic_store_n(&queue->read_pos, read_pos + 1u, __ATOMIC_RELEASE);
    return true;
}

uint32_t nudge_obs_queue_dropped_total(const NudgeObsQueue *queue)
{
    return queue ? __atomic_load_n(&queue->dropped_total, __ATOMIC_ACQUIRE) : 0u;
}
