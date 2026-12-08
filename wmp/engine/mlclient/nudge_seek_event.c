#include "nudge_seek_event.h"

#include <string.h>

void nudge_seek_event_init(NudgeSeekEvent *event)
{
    if (event) memset(event, 0, sizeof(*event));
}

void nudge_seek_event_reset_player(NudgeSeekEvent *event)
{
    if (!event) return;
    event->operation_seq = 0;
    event->attempted = false;
    event->call_pending = false;
    event->seek_in_flight = false;
    event->callback_seen = false;
}

bool nudge_seek_event_begin(NudgeSeekEvent *event, uint64_t *operation_seq)
{
    if (!event || !operation_seq || event->attempted)
        return false;

    event->attempted = true;
    ++event->operation_seq;
    if (event->operation_seq == 0)
        ++event->operation_seq;
    event->call_pending = true;
    event->seek_in_flight = true;
    event->callback_seen = false;
    *operation_seq = event->operation_seq;
    return true;
}

void nudge_seek_event_callback(NudgeSeekEvent *event)
{
    if (!event || !event->seek_in_flight)
        return;

    if (event->call_pending) {
        event->callback_seen = true;
        return;
    }

    /* The native call was already accepted; this is its completion callback. */
    event->seek_in_flight = false;
}

bool nudge_seek_event_resolve(NudgeSeekEvent *event, uint64_t operation_seq,
                              bool accepted)
{
    if (!event || !event->call_pending ||
        operation_seq == 0 || operation_seq != event->operation_seq)
        return false;

    event->call_pending = false;
    if (!accepted) {
        /* A callback observed before a rejected return is not an accepted event. */
        event->seek_in_flight = false;
        event->callback_seen = false;
        return true;
    }

    ++event->accepted_seek_seq;
    if (event->accepted_seek_seq == 0)
        ++event->accepted_seek_seq;

    if (event->callback_seen)
        event->seek_in_flight = false;
    event->callback_seen = false;
    return true;
}

void nudge_seek_event_snapshot(const NudgeSeekEvent *event,
                               NudgeSeekSnapshot *snapshot)
{
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    if (!event) return;
    snapshot->operation_seq = event->operation_seq;
    snapshot->accepted_seek_seq = event->accepted_seek_seq;
    snapshot->seek_in_flight = event->seek_in_flight;
}
