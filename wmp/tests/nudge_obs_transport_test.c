#include "nudge_obs_transport.h"
#include "nudge_seek_event.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static NudgeObsRecord sample(uint64_t time_ms)
{
    NudgeObsRecord r;
    memset(&r, 0, sizeof(r));
    r.t_mono_ms = time_ms;
    r.lead_ms = 100;
    r.target_ms = 100;
    r.flags = NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE |
              NUDGE_OBS_F_BASELINE_READY;
    r.player_gen = 1u;
    return r;
}

static void test_enable_epoch_and_disabled_publication(void)
{
    NudgeObsTransport t;
    NudgeObsTransportSnapshot s;
    NudgeObsRecord r = sample(100u);
    uint32_t epoch;
    nudge_obs_transport_init(&t, NULL);
    assert(!nudge_obs_transport_is_enabled(&t));
    assert(!nudge_obs_transport_publish(&t, &r, 0u));
    nudge_obs_transport_set_enabled(&t, true);
    epoch = nudge_obs_transport_epoch(&t);
    assert(epoch != 0u);
    nudge_obs_transport_set_enabled(&t, true);
    assert(nudge_obs_transport_epoch(&t) == epoch);
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 100u, &s);
    assert(s.epoch == epoch);
    assert(s.diagnostic.state == NUDGE_DIAG_SETTLING);
    nudge_obs_transport_set_enabled(&t, false);
    assert(!nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 200u, &s);
    assert(s.diagnostic.state == NUDGE_DIAG_UNAVAILABLE);
    nudge_obs_transport_set_enabled(&t, true);
    assert(nudge_obs_transport_epoch(&t) != epoch);
}

static void test_stale_epoch_is_discarded(void)
{
    NudgeObsTransport t;
    NudgeObsTransportSnapshot s;
    NudgeObsRecord r = sample(100u);
    uint32_t old_epoch, new_epoch;
    nudge_obs_transport_init(&t, NULL);
    nudge_obs_transport_set_enabled(&t, true);
    old_epoch = nudge_obs_transport_epoch(&t);
    assert(nudge_obs_transport_publish(&t, &r, old_epoch));
    nudge_obs_transport_set_enabled(&t, false);
    nudge_obs_transport_set_enabled(&t, true);
    new_epoch = nudge_obs_transport_epoch(&t);
    assert(new_epoch != old_epoch);
    nudge_obs_transport_consume(&t, 200u, &s);
    assert(s.epoch == new_epoch);
    assert(s.diagnostic.state == NUDGE_DIAG_UNAVAILABLE);
    assert(!t.observer.have_prev);
}

static void test_seek_and_player_generation_events(void)
{
    NudgeObsTransport t;
    NudgeObsTransportSnapshot s;
    NudgeObsRecord r = sample(100u);
    uint32_t epoch;
    nudge_obs_transport_init(&t, NULL);
    nudge_obs_transport_set_enabled(&t, true);
    epoch = nudge_obs_transport_epoch(&t);
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 100u, &s);
    assert(t.observer.grace_until_ms == 0u);

    /* IN_FLIGHT alone changes settling evidence, not accepted-seek identity. */
    r.t_mono_ms = 200u;
    r.flags |= NUDGE_OBS_F_SEEK_IN_FLIGHT;
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 200u, &s);
    assert(t.observer.grace_until_ms == 0u);

    /* Accepted sequence advances only after the native API accepts. */
    r.t_mono_ms = 300u;
    r.flags &= (uint8_t)~NUDGE_OBS_F_SEEK_IN_FLIGHT;
    r.seek_seq = 1u;
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 300u, &s);
    assert(t.observer.grace_until_ms == 1800u);

    r.t_mono_ms = 400u;
    r.player_gen = 2u;
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 400u, &s);
    assert(t.observer.grace_until_ms == 1900u);
}

static void test_epoch_detects_drops_while_old_queue_is_full(void)
{
    NudgeObsTransport t;
    NudgeObsTransportSnapshot s;
    NudgeObsRecord r = sample(100u);
    uint32_t old_epoch, new_epoch, i;

    nudge_obs_transport_init(&t, NULL);
    nudge_obs_transport_set_enabled(&t, true);
    old_epoch = nudge_obs_transport_epoch(&t);
    for (i = 0; i < NUDGE_OBS_QUEUE_CAPACITY; ++i) {
        r.t_mono_ms = 100u + (uint64_t)i * 10u;
        assert(nudge_obs_transport_publish(&t, &r, old_epoch));
    }
    assert(!nudge_obs_transport_publish(&t, &r, old_epoch));
    assert(nudge_obs_queue_dropped_total(&t.queue) == 1u);

    nudge_obs_transport_set_enabled(&t, false);
    nudge_obs_transport_set_enabled(&t, true);
    new_epoch = nudge_obs_transport_epoch(&t);
    assert(new_epoch != old_epoch);

    /* Old-epoch records still occupy the ring, so this new-epoch record drops. */
    r.t_mono_ms += 10u;
    assert(!nudge_obs_transport_publish(&t, &r, new_epoch));
    nudge_obs_transport_consume(&t, r.t_mono_ms, &s);
    assert(s.epoch == new_epoch);
    assert(s.dropped_records == 1u);

    /* Once the old epoch is drained, the next record starts an invalid interval. */
    r.t_mono_ms += 10u;
    assert(nudge_obs_transport_publish(&t, &r, new_epoch));
    nudge_obs_transport_consume(&t, r.t_mono_ms, &s);
    assert(t.observer.have_prev);
    assert(t.observer.dropped_records == 1u);
    assert(t.observer.loss_pending || t.observer.cur.invalidated);
}

static void test_seek_tracker_to_observer_integration(void)
{
    NudgeObsTransport t;
    NudgeObsTransportSnapshot s;
    NudgeSeekEvent seek;
    NudgeSeekSnapshot seek_state;
    NudgeObsRecord r = sample(100u);
    uint32_t epoch;
    uint64_t operation = 0;

    nudge_obs_transport_init(&t, NULL);
    nudge_obs_transport_set_enabled(&t, true);
    epoch = nudge_obs_transport_epoch(&t);
    nudge_seek_event_init(&seek);
    assert(nudge_seek_event_begin(&seek, &operation));

    nudge_seek_event_snapshot(&seek, &seek_state);
    r.t_mono_ms = 100u;
    r.flags |= NUDGE_OBS_F_SEEK_IN_FLIGHT;
    r.seek_seq = seek_state.accepted_seek_seq;
    assert(nudge_obs_transport_publish(&t, &r, epoch));

    /* Native callback fires synchronously before the API return is resolved. */
    nudge_seek_event_callback(&seek);
    assert(nudge_seek_event_resolve(&seek, operation, true));
    nudge_seek_event_snapshot(&seek, &seek_state);
    assert(seek_state.accepted_seek_seq == 1u);
    assert(!seek_state.seek_in_flight);

    r.t_mono_ms = 200u;
    r.flags &= (uint8_t)~NUDGE_OBS_F_SEEK_IN_FLIGHT;
    r.seek_seq = seek_state.accepted_seek_seq;
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 200u, &s);
    assert(t.observer.grace_until_ms == 1700u);
}

static void test_full_queue_reports_loss_and_recovers_sequence(void)
{
    NudgeObsTransport t;
    NudgeObsTransportSnapshot s;
    NudgeObsRecord r = sample(100u);
    uint32_t epoch, i;
    nudge_obs_transport_init(&t, NULL);
    nudge_obs_transport_set_enabled(&t, true);
    epoch = nudge_obs_transport_epoch(&t);
    /* Establish observer epoch and drop-counter baseline before inducing loss. */
    r.t_mono_ms = 90u;
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, 90u, &s);
    for (i = 0; i < NUDGE_OBS_QUEUE_CAPACITY; ++i) {
        r.t_mono_ms = 100u + (uint64_t)i * 10u;
        assert(nudge_obs_transport_publish(&t, &r, epoch));
    }
    r.t_mono_ms += 10u;
    assert(!nudge_obs_transport_publish(&t, &r, epoch));
    assert(nudge_obs_queue_dropped_total(&t.queue) == 1u);
    nudge_obs_transport_consume(&t, r.t_mono_ms, &s);
    assert(t.observer.have_prev);
    r.t_mono_ms += 10u;
    assert(nudge_obs_transport_publish(&t, &r, epoch));
    nudge_obs_transport_consume(&t, r.t_mono_ms, &s);
    assert(s.dropped_records == 1u);
}

int main(void)
{
    test_enable_epoch_and_disabled_publication();
    test_stale_epoch_is_discarded();
    test_seek_and_player_generation_events();
    test_full_queue_reports_loss_and_recovers_sequence();
    test_epoch_detects_drops_while_old_queue_is_full();
    test_seek_tracker_to_observer_integration();
    puts("nudge_obs_transport_test: PASS");
    return 0;
}
