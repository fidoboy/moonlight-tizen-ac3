#include "nudge_obs.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned regression_failures;
#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "REGRESSION CHECK FAILED: %s (%s:%d)\\n", \
                #expr, __FILE__, __LINE__); \
        ++regression_failures; \
    } \
} while (0)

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
    (void)nudge_obs_evaluate(&o, 6000u, 0u);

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


static void test_persistent_does_not_bridge_nodata_bucket(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    c.crit_buckets = 4u;
    nudge_obs_init(&o, &c);

    /* Four OOT buckets are split by an interval with no valid samples. */
    for (t = 0; t <= 5000u; t += 100u) {
        uint32_t bucket = (uint32_t)(t / 1000u);
        NudgeObsRecord r = rec(seq++, t, 40, 0);
        if (bucket == 2u)
            r.flags &= (uint8_t)~NUDGE_OBS_F_VALID;
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate != NUDGE_DIAG_PERSISTENT);
}

static void test_persistent_does_not_bridge_settle_bucket(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    c.crit_buckets = 4u;
    nudge_obs_init(&o, &c);

    for (t = 0; t < 5000u; t += 100u) {
        uint32_t bucket = (uint32_t)(t / 1000u);
        uint8_t flags = bucket == 2u ? NUDGE_OBS_F_SEEK_IN_FLIGHT : 0u;
        NudgeObsRecord r = rec(seq++, t, 40, flags);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate != NUDGE_DIAG_PERSISTENT);
}

static void test_persistent_counts_only_observed_duration(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    c.crit_buckets = 4u;
    c.min_coverage_pct = 50u;
    nudge_obs_init(&o, &c);

    /* Each of five GOOD buckets has 600 ms observed and 400 ms no-data.
     * Actual OOT evidence is 3000 ms, not the 5000 ms assumed per bucket. */
    for (t = 0; t <= 5000u; t += 100u) {
        uint32_t within = (uint32_t)(t % 1000u);
        NudgeObsRecord r = rec(seq++, t, 40, 0);
        if (within >= 600u && t < 5000u)
            r.flags &= (uint8_t)~NUDGE_OBS_F_VALID;
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate != NUDGE_DIAG_PERSISTENT);
}

static void test_persistent_still_triggers_with_continuous_evidence(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    c.crit_buckets = 3u;
    nudge_obs_init(&o, &c);
    feed_constant(&o, 40, 0u, 4000u, &seq, 0);
    (void)nudge_obs_evaluate(&o, 4000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_PERSISTENT);
}

static void test_unstable_does_not_bridge_nodata_bucket(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    const int32_t values[] = {40, -40, 40, -40, 40};
    nudge_obs_init(&o, &c);

    for (t = 0; t < 5000u; t += 100u) {
        uint32_t bucket = (uint32_t)(t / 1000u);
        NudgeObsRecord r = rec(seq++, t, values[bucket], 0);
        if (bucket == 2u)
            r.flags &= (uint8_t)~NUDGE_OBS_F_VALID;
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate != NUDGE_DIAG_UNSTABLE);
}

static void test_unstable_does_not_bridge_settle_bucket(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    const int32_t values[] = {40, -40, 40, -40, 40};
    nudge_obs_init(&o, &c);

    for (t = 0; t < 5000u; t += 100u) {
        uint32_t bucket = (uint32_t)(t / 1000u);
        uint8_t flags = bucket == 2u ? NUDGE_OBS_F_SEEK_IN_FLIGHT : 0u;
        NudgeObsRecord r = rec(seq++, t, values[bucket], flags);
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate != NUDGE_DIAG_UNSTABLE);
}

static void test_unstable_allows_neutral_bucket_between_signs(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    const int32_t values[] = {40, 2, -40, 40, -40};
    unsigned k;
    uint64_t t;
    c.osc_min_buckets = 4u;
    nudge_obs_init(&o, &c);

    for (k = 0; k < 5u; ++k) {
        for (t = (uint64_t)k * 1000u; t <= (uint64_t)(k + 1u) * 1000u; t += 100u) {
            NudgeObsRecord r = rec(seq++, t, values[k], 0);
            nudge_obs_push(&o, &r);
            (void)nudge_obs_evaluate(&o, t, 0u);
        }
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_UNSTABLE);
}

static void test_unstable_still_triggers_with_continuous_oscillation(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    const int32_t values[] = {40, -40, 42, -42, 40};
    unsigned k;
    uint64_t t;
    nudge_obs_init(&o, &c);

    for (k = 0; k < 5u; ++k) {
        for (t = (uint64_t)k * 1000u; t <= (uint64_t)(k + 1u) * 1000u; t += 100u) {
            NudgeObsRecord r = rec(seq++, t, values[k], 0);
            nudge_obs_push(&o, &r);
            (void)nudge_obs_evaluate(&o, t, 0u);
        }
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_UNSTABLE);
}


static void test_seek_requires_post_event_evidence(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    NudgeDiagnostic d;
    c.grace_ms = 500u;
    c.min_good_buckets = 2u;
    nudge_obs_init(&o, &c);

    feed_constant(&o, 40, 0u, 3000u, &seq, 0);
    {
        NudgeObsRecord r = rec(seq++, 3100u, 40, 0);
        r.seek_seq = 1u;
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, 3100u, 0u);
    }
    for (t = 3200u; t <= 4000u; t += 100u) {
        NudgeObsRecord r = rec(seq++, t, 40, 0);
        r.seek_seq = 1u;
        nudge_obs_push(&o, &r);
        d = nudge_obs_evaluate(&o, t, 0u);
    }
    d = nudge_obs_evaluate(&o, 4000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_SETTLING);
    CHECK(d.state == NUDGE_DIAG_SETTLING);
}

static void test_drop_counter_without_open_bucket_invalidates_next_interval(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(1u, 0u, 30, 0);
    NudgeObsRecord b = rec(2u, 1000u, 30, 0);
    NudgeObsRecord d = rec(3u, 1100u, 30, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    nudge_obs_push(&o, &b);
    (void)nudge_obs_evaluate(&o, 1000u, 0u);
    CHECK(!o.have_bucket);
    (void)nudge_obs_evaluate(&o, 1000u, 1u);
    nudge_obs_push(&o, &d);
    CHECK(o.cur.invalidated || o.cur.covered_ms == 0u);
}

static void test_optimal_uses_time_weighted_coverage(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    uint64_t t;
    const int32_t errors[] = {0, 0, 0, 0, 40};
    nudge_obs_init(&o, &c);

    for (t = 0; t <= 5000u; t += 100u) {
        uint32_t bucket = (uint32_t)(t / 1000u);
        uint32_t within = (uint32_t)(t % 1000u);
        NudgeObsRecord r = rec(seq++, t, errors[bucket < 5u ? bucket : 4u], 0);
        if (bucket < 4u && within >= 600u)
            r.flags &= (uint8_t)~NUDGE_OBS_F_VALID;
        nudge_obs_push(&o, &r);
        (void)nudge_obs_evaluate(&o, t, 0u);
    }
    (void)nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate != NUDGE_DIAG_OPTIMAL);
}

static void test_error_exit_hysteresis_retains_old_critical_peak(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    NudgeDiagnostic d;
    c.enter_hold_ms = 0u;
    c.exit_hold_ms = 200u;
    c.crit_exit_pct = 70u;
    nudge_obs_init(&o, &c);
    feed_constant(&o, 80, 0u, 3000u, &seq, 0);
    d = nudge_obs_evaluate(&o, 3000u, 0u);
    CHECK(d.severity == NUDGE_SEVERITY_ERROR);
    feed_constant(&o, 0, 3100u, 5000u, &seq, 0);
    d = nudge_obs_evaluate(&o, 5000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_ADJUSTING ||
          o.dbg.candidate == NUDGE_DIAG_OPTIMAL);
    CHECK(d.severity == NUDGE_SEVERITY_ERROR);
    feed_constant(&o, 0, 5100u, 9000u, &seq, 0);
    d = nudge_obs_evaluate(&o, 9000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_OPTIMAL);
    CHECK(d.severity == NUDGE_SEVERITY_ERROR);
    d = nudge_obs_evaluate(&o, 9100u, 0u);
    CHECK(d.severity == NUDGE_SEVERITY_ERROR);
    d = nudge_obs_evaluate(&o, 9200u, 0u);
    CHECK(d.severity == NUDGE_SEVERITY_OK);
}


static void test_sequence_wraparound_is_contiguous(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(UINT32_MAX, 0u, 20, 0);
    NudgeObsRecord b = rec(0u, 100u, 20, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    nudge_obs_push(&o, &b);
    CHECK(!o.cur.invalidated);
    CHECK(o.cur.covered_ms == 100u);
}

static void test_sequence_gap_across_bucket_boundary_invalidates_both(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(1u, 900u, 20, 0);
    NudgeObsRecord b = rec(3u, 1100u, 20, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    nudge_obs_push(&o, &b);
    CHECK(o.ring_n == 1u);
    CHECK(o.ring[0].kind == NB_NODATA);
    CHECK(o.cur.invalidated);
    CHECK(o.cur.covered_ms == 0u);
}

static void test_duplicate_sequence_invalidates_interval(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(7u, 100u, 20, 0);
    NudgeObsRecord b = rec(7u, 200u, 20, 0);
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    nudge_obs_push(&o, &b);
    CHECK(o.cur.invalidated);
    CHECK(o.cur.covered_ms == 0u);
}


static void test_seek_event_at_bucket_boundary_does_not_create_drop(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    nudge_obs_init(&o, &c);
    feed_constant(&o, 0, 0u, 3900u, &seq, 0);
    {
        NudgeObsRecord r = rec(seq++, 4000u, 0, 0);
        r.seek_seq = 1u;
        nudge_obs_push(&o, &r);
    }
    CHECK(!o.loss_pending);
    CHECK(o.ring_n == 0u);
}


static void test_severity_escalation_obeys_enter_hold(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    uint32_t seq = 1u;
    NudgeDiagnostic d;
    c.enter_hold_ms = 200u;
    c.sat_min_ms = 300u;
    nudge_obs_init(&o, &c);

    feed_constant(&o, 0, 0u, 3000u, &seq, 0);
    d = nudge_obs_evaluate(&o, 3000u, 0u);
    CHECK(d.severity == NUDGE_SEVERITY_OK);

    feed_constant(&o, 35, 3100u, 4000u, &seq, NUDGE_OBS_F_SATURATED);
    d = nudge_obs_evaluate(&o, 4000u, 0u);
    CHECK(o.dbg.candidate == NUDGE_DIAG_SATURATED);
    CHECK(d.severity == NUDGE_SEVERITY_OK);
    d = nudge_obs_evaluate(&o, 4100u, 0u);
    CHECK(d.severity == NUDGE_SEVERITY_OK);
    d = nudge_obs_evaluate(&o, 4200u, 0u);
    CHECK(d.severity == NUDGE_SEVERITY_ERROR);
}

static void test_seek_in_flight_transition_is_not_acceptance_event(void)
{
    NudgeObs o;
    NudgeObsConfig c = config();
    NudgeObsRecord a = rec(1u, 100u, 0, 0);
    NudgeObsRecord b = rec(2u, 200u, 0, 0);
    NudgeObsRecord accepted = rec(3u, 300u, 0, 0);
    c.grace_ms = 1500u;
    nudge_obs_init(&o, &c);
    nudge_obs_push(&o, &a);
    b.flags |= NUDGE_OBS_F_SEEK_IN_FLIGHT;
    nudge_obs_push(&o, &b);
    CHECK(o.grace_until_ms == 0u);
    accepted.seek_seq = 1u;
    accepted.flags &= (uint8_t)~NUDGE_OBS_F_SEEK_IN_FLIGHT;
    nudge_obs_push(&o, &accepted);
    CHECK(o.grace_until_ms == 1800u);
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
    test_persistent_does_not_bridge_nodata_bucket();
    test_persistent_does_not_bridge_settle_bucket();
    test_persistent_counts_only_observed_duration();
    test_persistent_still_triggers_with_continuous_evidence();
    test_unstable_does_not_bridge_nodata_bucket();
    test_unstable_does_not_bridge_settle_bucket();
    test_unstable_allows_neutral_bucket_between_signs();
    test_unstable_still_triggers_with_continuous_oscillation();
    test_seek_requires_post_event_evidence();
    test_drop_counter_without_open_bucket_invalidates_next_interval();
    test_optimal_uses_time_weighted_coverage();
    test_error_exit_hysteresis_retains_old_critical_peak();
    test_sequence_wraparound_is_contiguous();
    test_sequence_gap_across_bucket_boundary_invalidates_both();
    test_duplicate_sequence_invalidates_interval();
    test_seek_event_at_bucket_boundary_does_not_create_drop();
    test_severity_escalation_obeys_enter_hold();
    test_seek_in_flight_transition_is_not_acceptance_event();
    if (regression_failures != 0u) {
        fprintf(stderr, "%u temporal regression check(s) failed\\n",
                regression_failures);
        return 1;
    }
    puts("NUDGE observer tests: OK");
    return 0;
}
