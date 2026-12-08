#include "nudge_obs_transport.h"

#include <string.h>

static NudgeDiagnostic unavailable(void)
{
    NudgeDiagnostic d;
    memset(&d, 0, sizeof(d));
    d.state = NUDGE_DIAG_UNAVAILABLE;
    d.severity = NUDGE_SEVERITY_NONE;
    return d;
}

void nudge_obs_transport_init(NudgeObsTransport *t,
                              const NudgeObsConfig *config)
{
    if (!t) return;
    memset(t, 0, sizeof(*t));
    nudge_obs_queue_init(&t->queue);
    nudge_obs_init(&t->observer, config);
}

void nudge_obs_transport_set_enabled(NudgeObsTransport *t, bool enabled)
{
    uint32_t was_enabled, epoch;
    if (!t) return;
    if (!enabled) {
        __atomic_store_n(&t->enabled, 0u, __ATOMIC_RELEASE);
        return;
    }

    was_enabled = __atomic_load_n(&t->enabled, __ATOMIC_ACQUIRE);
    if (was_enabled) return;

    epoch = __atomic_load_n(&t->epoch, __ATOMIC_RELAXED) + 1u;
    if (epoch == 0u) epoch = 1u;
    __atomic_store_n(&t->epoch, epoch, __ATOMIC_RELEASE);
    __atomic_store_n(&t->epoch_dropped_baseline,
                     nudge_obs_queue_dropped_total(&t->queue), __ATOMIC_RELEASE);
    __atomic_store_n(&t->enabled, 1u, __ATOMIC_RELEASE);
}

bool nudge_obs_transport_is_enabled(const NudgeObsTransport *t)
{
    return t && __atomic_load_n(&t->enabled, __ATOMIC_ACQUIRE) != 0u;
}

uint32_t nudge_obs_transport_epoch(const NudgeObsTransport *t)
{
    return t ? __atomic_load_n(&t->epoch, __ATOMIC_ACQUIRE) : 0u;
}

bool nudge_obs_transport_publish(NudgeObsTransport *t,
                                 const NudgeObsRecord *record,
                                 uint32_t captured_epoch)
{
    NudgeObsRecord copy;
    if (!t || !record ||
        !__atomic_load_n(&t->enabled, __ATOMIC_ACQUIRE) ||
        captured_epoch == 0u ||
        captured_epoch != __atomic_load_n(&t->epoch, __ATOMIC_ACQUIRE))
        return false;

    copy = *record;
    copy.epoch = captured_epoch;
    copy.seq = ++t->producer_seq;
    return nudge_obs_queue_try_push(&t->queue, &copy);
}

void nudge_obs_transport_consume(NudgeObsTransport *t,
                                 uint64_t now_ms,
                                 NudgeObsTransportSnapshot *snapshot)
{
    NudgeObsRecord record;
    uint32_t epoch, dropped;
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->diagnostic = unavailable();
    if (!t) return;

    if (!__atomic_load_n(&t->enabled, __ATOMIC_ACQUIRE)) {
        nudge_obs_reset(&t->observer);
        t->consumer_epoch_valid = false;
        return;
    }

    epoch = __atomic_load_n(&t->epoch, __ATOMIC_ACQUIRE);
    snapshot->epoch = epoch;
    if (!t->consumer_epoch_valid || t->consumer_epoch != epoch) {
        nudge_obs_reset(&t->observer);
        t->observer.have_epoch = true;
        t->observer.epoch = epoch;
        t->observer.have_dropped_snapshot = true;
        t->observer.dropped_seen = __atomic_load_n(
            &t->epoch_dropped_baseline, __ATOMIC_ACQUIRE);
        t->consumer_epoch = epoch;
        t->consumer_epoch_valid = true;
    }

    while (nudge_obs_queue_try_pop(&t->queue, &record)) {
        if (record.epoch == epoch)
            nudge_obs_push(&t->observer, &record);
    }

    dropped = nudge_obs_queue_dropped_total(&t->queue);
    snapshot->diagnostic = nudge_obs_evaluate(&t->observer, now_ms, dropped);
    snapshot->candidate = t->observer.dbg.candidate;
    snapshot->dropped_records = t->observer.dropped_records;
}
