/*
 * nudge_seek_event.h - isolated contract for one native catch-up seek.
 *
 * The native seek callback has no operation token. Consequently this tracker
 * deliberately permits one attempt per player generation, matching the
 * engine's existing one-shot catch-up policy. The owner must call every tracker
 * method under one external lock. Release that lock around the native seek
 * function itself; its callback acquires the same lock before recording itself.
 */
#ifndef NUDGE_SEEK_EVENT_H
#define NUDGE_SEEK_EVENT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t operation_seq;
    uint64_t accepted_seek_seq;
    bool attempted;
    bool call_pending;
    bool seek_in_flight;
    bool callback_seen;
} NudgeSeekEvent;

typedef struct {
    uint64_t operation_seq;
    uint64_t accepted_seek_seq;
    bool seek_in_flight;
} NudgeSeekSnapshot;

void nudge_seek_event_init(NudgeSeekEvent *event);
/* Reset per-player one-shot state while preserving accepted-seek identity. */
void nudge_seek_event_reset_player(NudgeSeekEvent *event);

/* Starts the sole attempt. Returns false if already attempted or invalid. */
bool nudge_seek_event_begin(NudgeSeekEvent *event, uint64_t *operation_seq);

/*
 * Records seek_done. During the native call it is provisional; after an
 * accepted return it completes the operation. Calls outside an active
 * operation are ignored.
 */
void nudge_seek_event_callback(NudgeSeekEvent *event);

/*
 * Resolves the native call's normalized acceptance result. Must be called
 * exactly once for a successful begin, after the native seek function returns.
 */
bool nudge_seek_event_resolve(NudgeSeekEvent *event, uint64_t operation_seq,
                              bool accepted);

/* Copy a coherent snapshot while the caller holds the owner's serialization lock. */
void nudge_seek_event_snapshot(const NudgeSeekEvent *event,
                               NudgeSeekSnapshot *snapshot);

#ifdef __cplusplus
}
#endif
#endif
