#include "nudge_obs.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static NudgeObsConfig config(void)
{
    NudgeObsConfig c;
    nudge_obs_config_default(&c, 100u);
    c.max_hold_ms = 150u;
    c.stale_ms = 1000u;
    c.baseline_timeout_ms = 500u;
    c.grace_ms = 0u;
    c.min_coverage_pct = 50u;
    c.window_buckets = 6u;
    c.min_good_buckets = 2u;
    c.tol_ms = 10;
    c.crit_ms = 60;
    c.crit_buckets = 2u;
    c.deadband_ms = 5;
    c.osc_p2p_ms = 30;
    c.osc_min_flips = 2u;
    c.osc_min_buckets = 4u;
    c.recover_abs_ms = 8;
    c.recover_slope = -2.0;
    c.degrade_after_ms = 3000u;
    c.ok_in_tol_pct = 80u;
    c.sat_min_ms = 500u;
    c.enter_hold_ms = 0u;
    c.exit_hold_ms = 0u;
    c.crit_exit_pct = 70u;
    return c;
}

static NudgeObsRecord rec(uint32_t seq, uint64_t t, int32_t error,
                          uint8_t extra)
{
    NudgeObsRecord r;
    memset(&r, 0, sizeof(r));
    r.seq = seq;
    r.epoch = 1u;
    r.t_mono_ms = t;
    r.lead_ms = 100 + error;
    r.target_ms = 100;
    r.correction_us = 125000;
    r.player_gen = 7u;
    r.flags = NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE |
              NUDGE_OBS_F_BASELINE_READY | extra;
    return r;
}

static void feed_constant(NudgeObs *o, int32_t error, uint64_t from,
                          uint64_t through, uint32_t *seq, uint8_t flags)
{
    uint64_t t;
    for (t = from; t <= through; t += 100u) {
        NudgeObsRecord r = rec((*seq)++, t, error, flags);
        nudge_obs_push(o, &r);
        (void)nudge_obs_evaluate(o, t, 0u);
    }
}

static void test_optimal_and_signed_values(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    nudge_obs_init(&o, &c);
    feed_constant(&o, 5, 0, 2200, &seq, 0);
    d = nudge_obs_evaluate(&o, 2200, 0u);
    assert(d.state == NUDGE_DIAG_OPTIMAL);
    assert(d.severity == NUDGE_SEVERITY_OK);
    assert(d.error_ms == 5);
    assert(d.correction_ms == 125);
    assert(d.window_secs >= 2u);
}

static void test_baseline_and_stale(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord r = rec(1u, 100u, 0, 0);
    NudgeDiagnostic d;
    nudge_obs_init(&o, &c);
    r.flags &= (uint8_t)~NUDGE_OBS_F_BASELINE_READY;
    nudge_obs_push(&o, &r);
    d = nudge_obs_evaluate(&o, 100u, 0u);
    assert(d.state == NUDGE_DIAG_SETTLING);
    d = nudge_obs_evaluate(&o, 600u, 0u);
    assert(d.state == NUDGE_DIAG_UNAVAILABLE);

    nudge_obs_reset(&o);
    r = rec(1u, 100u, 0, 0);
    nudge_obs_push(&o, &r);
    d = nudge_obs_evaluate(&o, 1200u, 0u);
    assert(d.state == NUDGE_DIAG_UNAVAILABLE);
}

static void test_invalid_interval_is_not_carried_forward(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(1u, 0u, 30, 0);
    NudgeObsRecord b = rec(2u, 100u, 30, 0);
    NudgeObsRecord d = rec(3u, 200u, 30, 0);
    nudge_obs_init(&o, &c);
    b.flags &= (uint8_t)~NUDGE_OBS_F_VALID;
    nudge_obs_push(&o, &a);
    nudge_obs_push(&o, &b);
    nudge_obs_push(&o, &d);
    assert(o.cur.covered_ms == 100u);
    assert(o.cur.nodata_ms == 100u);
}

static void test_sequence_gap_invalidates_interval(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(1u, 0u, 30, 0);
    NudgeObsRecord b = rec(3u, 100u, 30, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    nudge_obs_push(&o, &b);
    assert(o.cur.invalidated);
    assert(o.cur.lost_ms == 100u);
    assert(o.cur.covered_ms == 0u);
}

static void test_saturation_requires_error_outside_tolerance(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    nudge_obs_init(&o, &c);
    feed_constant(&o, 35, 0, 2200, &seq, NUDGE_OBS_F_SATURATED);
    d = nudge_obs_evaluate(&o, 2200, 0u);
    assert(d.state == NUDGE_DIAG_SATURATED);

    nudge_obs_reset(&o);
    seq = 1u;
    feed_constant(&o, 3, 0, 2200, &seq, NUDGE_OBS_F_SATURATED);
    d = nudge_obs_evaluate(&o, 2200, 0u);
    assert(d.state == NUDGE_DIAG_OPTIMAL);
}

static void test_unstable_uses_bucket_means(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    int32_t values[] = {40, -40, 42, -42, 40};
    uint64_t t;
    unsigned k;
    nudge_obs_init(&o, &c);
    for (k = 0; k < 5u; ++k) {
        for (t = (uint64_t)k * 1000u; t <= (uint64_t)(k + 1u) * 1000u; t += 100u) {
            NudgeObsRecord r = rec(seq++, t, values[k], 0);
            nudge_obs_push(&o, &r);
            (void)nudge_obs_evaluate(&o, t, 0u);
        }
    }
    d = nudge_obs_evaluate(&o, 5000u, 0u);
    assert(d.state == NUDGE_DIAG_UNSTABLE);
}

static void test_dropped_counter_invalidates_current_bucket(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord r = rec(1u, 0u, 0, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &r);
    (void)nudge_obs_evaluate(&o, 100u, 0u);
    (void)nudge_obs_evaluate(&o, 100u, 2u);
    assert(o.dropped_records == 2u);
    assert(o.cur.invalidated);
}


static void test_initial_drop_snapshot_is_not_new_loss(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord r = rec(1u, 0u, 0, 0);
    nudge_obs_init(&o, &c);
    (void)nudge_obs_evaluate(&o, 0u, 9u);
    assert(o.dropped_records == 0u);
    nudge_obs_push(&o, &r);
    (void)nudge_obs_evaluate(&o, 100u, 9u);
    assert(o.dropped_records == 0u);
    (void)nudge_obs_evaluate(&o, 100u, 10u);
    assert(o.dropped_records == 1u);
}

static void test_epoch_resets_history(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(1u, 0u, 0, 0);
    NudgeObsRecord b = rec(1u, 10u, 0, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    b.epoch = 2u;
    nudge_obs_push(&o, &b);
    assert(o.have_epoch && o.epoch == 2u);
    assert(o.have_prev && o.prev.t_mono_ms == 10u);
    assert(o.ring_n == 0u);
}


static void test_degraded_requires_contiguous_out_of_tolerance_time(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    uint64_t t;
    const int32_t errors[] = {80, 80, 80, 0, 80, 80};

    c.degrade_after_ms = 3000u;
    c.crit_buckets = 2u;
    nudge_obs_init(&o, &c);
    for (t = 0; t < 6000u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, errors[t / 1000u], 0);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    d = nudge_obs_evaluate(&o, 6000u, 0u);

    /* Five bad buckets in the window are not five continuous seconds:
     * the good bucket at 3s breaks the degradation run. */
    assert(o.dbg.candidate == NUDGE_DIAG_PERSISTENT);
    /* Severity hysteresis may still expose the previous ERROR state until
     * the older critical buckets leave the window. */
}

static void test_unavailable_when_valid_samples_leave_diagnostic_window(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    uint64_t t;

    c.window_buckets = 3u;
    c.min_good_buckets = 2u;
    c.stale_ms = 10000u; /* Deliberately longer than the diagnostic window. */
    nudge_obs_init(&o, &c);

    for (t = 0; t <= 2000u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, 0, 0);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    for (t = 2100u; t <= 8000u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, 0, 0);
        r.flags &= (uint8_t)~NUDGE_OBS_F_VALID;
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }

    d = nudge_obs_evaluate(&o, 8000u, 0u);
    assert(d.state == NUDGE_DIAG_UNAVAILABLE);
}


static void test_saturation_uses_interval_overlap_not_bucket_mean(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    uint64_t t;

    c.window_buckets = 3u;
    c.min_good_buckets = 1u;
    c.sat_min_ms = 500u;
    nudge_obs_init(&o, &c);

    /* 600 ms saturated at +30 ms, followed by 400 ms at -40 ms.
     * The bucket mean is +2 ms (inside tolerance), but the overlap of
     * saturation and instantaneous out-of-tolerance error is 600 ms. */
    for (t = 0; t < 600u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, 30, NUDGE_OBS_F_SATURATED);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    for (t = 600u; t < 1000u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, -40, 0);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    {
        NudgeObsRecord r = rec(seq++, 1000u, 0, 0);
        nudge_obs_push(&o, &r);
    }
    d = nudge_obs_evaluate(&o, 1000u, 0u);
    assert(d.state == NUDGE_DIAG_SATURATED);
}


static void test_degraded_still_triggers_after_continuous_critical_run(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeDiagnostic d;
    uint32_t seq = 1u;
    uint64_t t;

    c.degrade_after_ms = 3000u;
    c.crit_buckets = 2u;
    nudge_obs_init(&o, &c);
    for (t = 0; t < 4000u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, 80, 0);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    d = nudge_obs_evaluate(&o, 4000u, 0u);
    assert(o.dbg.candidate == NUDGE_DIAG_DEGRADED);
    assert(d.state == NUDGE_DIAG_DEGRADED);
}

int main(void)
{
    test_optimal_and_signed_values();
    test_baseline_and_stale();
    test_invalid_interval_is_not_carried_forward();
    test_sequence_gap_invalidates_interval();
    test_saturation_requires_error_outside_tolerance();
    test_unstable_uses_bucket_means();
    test_dropped_counter_invalidates_current_bucket();
    test_initial_drop_snapshot_is_not_new_loss();
    test_epoch_resets_history();
    test_degraded_requires_contiguous_out_of_tolerance_time();
    test_unavailable_when_valid_samples_leave_diagnostic_window();
    test_saturation_uses_interval_overlap_not_bucket_mean();
    test_degraded_still_triggers_after_continuous_critical_run();
    puts("NUDGE observer tests: OK");
    return 0;
}
