/*
 * nudge_obs.c - deterministic temporal aggregation and NUDGE classification.
 */
#include "nudge_obs.h"

#include <limits.h>
#include <math.h>
#include <string.h>

#define OBS_BUCKET_MS 1000u
#define OBS_MIN(a,b) ((a) < (b) ? (a) : (b))
#define OBS_MAX(a,b) ((a) > (b) ? (a) : (b))

static int32_t clamp_i32(int64_t v)
{
    if (v > INT32_MAX) return INT32_MAX;
    if (v < INT32_MIN) return INT32_MIN;
    return (int32_t)v;
}

static int32_t abs_i32(int32_t v)
{
    return v == INT32_MIN ? INT32_MAX : (v < 0 ? -v : v);
}

static int sign_outside(int32_t v, int32_t deadband)
{
    if (v > deadband) return 1;
    if (v < -deadband) return -1;
    return 0;
}

NudgeDiagnosticSeverity nudge_obs_severity(NudgeDiagnosticState s)
{
    switch (s) {
    case NUDGE_DIAG_UNAVAILABLE:
    case NUDGE_DIAG_SETTLING:
        return NUDGE_SEVERITY_NONE;
    case NUDGE_DIAG_OPTIMAL:
        return NUDGE_SEVERITY_OK;
    case NUDGE_DIAG_ADJUSTING:
    case NUDGE_DIAG_PERSISTENT:
        return NUDGE_SEVERITY_WARN;
    case NUDGE_DIAG_UNSTABLE:
    case NUDGE_DIAG_DEGRADED:
    case NUDGE_DIAG_SATURATED:
        return NUDGE_SEVERITY_ERROR;
    default:
        return NUDGE_SEVERITY_NONE;
    }
}

void nudge_obs_config_default(NudgeObsConfig *c, uint32_t poll)
{
    if (!c) return;
    memset(c, 0, sizeof(*c));
    if (poll < 50u) poll = 150u;
    c->nominal_poll_ms = poll;
    c->max_hold_ms = poll * 2u;
    if (c->max_hold_ms < 200u) c->max_hold_ms = 200u;
    c->stale_ms = poll * 4u;
    if (c->stale_ms < 1000u) c->stale_ms = 1000u;
    c->baseline_timeout_ms = 5000u;
    c->grace_ms = 1500u;
    c->min_coverage_pct = 60u;
    c->window_buckets = 6u;
    c->min_good_buckets = 3u;
    c->tol_ms = 15;
    c->crit_ms = 60;
    c->crit_buckets = 3u;
    c->deadband_ms = 5;
    c->osc_p2p_ms = 30;
    c->osc_min_flips = 2u;
    c->osc_min_buckets = 4u;
    c->recover_slope = -2.0;
    c->recover_abs_ms = 8;
    c->degrade_after_ms = 5000u;
    c->ok_in_tol_pct = 80u;
    c->sat_min_ms = 1000u;
    c->enter_hold_ms = 1000u;
    c->exit_hold_ms = 2000u;
    c->crit_exit_pct = 70u;
}

void nudge_obs_reset(NudgeObs *o)
{
    NudgeObsConfig cfg;
    if (!o) return;
    cfg = o->cfg;
    memset(o, 0, sizeof(*o));
    o->cfg = cfg;
    o->shown = NUDGE_DIAG_UNAVAILABLE;
    o->candidate = NUDGE_DIAG_UNAVAILABLE;
    o->pend_sev = -1;
}

void nudge_obs_init(NudgeObs *o, const NudgeObsConfig *cfg)
{
    NudgeObsConfig defaults;
    if (!o) return;
    nudge_obs_config_default(&defaults, 150u);
    memset(o, 0, sizeof(*o));
    o->cfg = cfg ? *cfg : defaults;
    if (o->cfg.nominal_poll_ms < 1u) o->cfg.nominal_poll_ms = defaults.nominal_poll_ms;
    if (o->cfg.max_hold_ms < 1u) o->cfg.max_hold_ms = o->cfg.nominal_poll_ms * 2u;
    if (o->cfg.stale_ms < 1u) o->cfg.stale_ms = defaults.stale_ms;
    if (o->cfg.window_buckets < 1u) o->cfg.window_buckets = 1u;
    if (o->cfg.window_buckets > NUDGE_OBS_MAX_WIN) o->cfg.window_buckets = NUDGE_OBS_MAX_WIN;
    if (o->cfg.min_good_buckets < 1u) o->cfg.min_good_buckets = 1u;
    if (o->cfg.min_good_buckets > o->cfg.window_buckets)
        o->cfg.min_good_buckets = o->cfg.window_buckets;
    if (o->cfg.min_coverage_pct > 100u) o->cfg.min_coverage_pct = 100u;
    if (o->cfg.ok_in_tol_pct > 100u) o->cfg.ok_in_tol_pct = 100u;
    if (o->cfg.crit_exit_pct > 100u) o->cfg.crit_exit_pct = 100u;
    o->shown = NUDGE_DIAG_UNAVAILABLE;
    o->candidate = NUDGE_DIAG_UNAVAILABLE;
    o->pend_sev = -1;
}

static void start_bucket(NudgeObs *o, uint64_t start)
{
    memset(&o->cur, 0, sizeof(o->cur));
    o->cur.start_ms = start;
    if (o->loss_pending) {
        o->cur.invalidated = true;
        o->loss_pending = false;
    }
    o->have_bucket = true;
}

static void close_bucket(NudgeObs *o)
{
    NudgeClosed c;
    uint32_t denom;
    if (!o->have_bucket) return;
    memset(&c, 0, sizeof(c));
    c.start_ms = o->cur.start_ms;
    c.covered_ms = o->cur.covered_ms;
    c.sat_ms = o->cur.sat_ms;
    if (o->cur.invalidated || o->cur.lost_ms) {
        c.kind = NB_NODATA;
    } else if (o->cur.settle_ms) {
        c.kind = NB_SETTLE;
    } else if (o->cur.covered_ms * 100u <
            OBS_BUCKET_MS * o->cfg.min_coverage_pct) {
        c.kind = NB_NODATA;
    } else if (o->cur.covered_ms) {
        c.kind = NB_GOOD;
        denom = o->cur.covered_ms;
        c.err_mean = clamp_i32(o->cur.w_err / (int64_t)denom);
        c.corr_mean_ms = clamp_i32(o->cur.w_corr / (int64_t)denom);
    } else {
        c.kind = NB_NODATA;
    }
    if (o->ring_n == o->cfg.window_buckets) {
        memmove(&o->ring[0], &o->ring[1],
                (o->ring_n - 1u) * sizeof(o->ring[0]));
        --o->ring_n;
    }
    o->ring[o->ring_n++] = c;
    o->have_bucket = false;
}

static void add_segment(NudgeObs *o, uint64_t from, uint64_t to,
                        int category, int32_t err, int32_t corr,
                        bool saturated)
{
    while (from < to) {
        uint64_t bucket_start = (from / OBS_BUCKET_MS) * OBS_BUCKET_MS;
        uint64_t boundary = bucket_start + OBS_BUCKET_MS;
        uint64_t end = OBS_MIN(to, boundary);
        uint32_t dt = (uint32_t)(end - from);
        if (!o->have_bucket) start_bucket(o, bucket_start);
        if (o->cur.start_ms != bucket_start) {
            close_bucket(o);
            start_bucket(o, bucket_start);
        }
        if (category == 0) {
            o->cur.nodata_ms += dt;
        } else if (category == 1) {
            o->cur.settle_ms += dt;
        } else if (category == 3) {
            o->cur.nodata_ms += dt;
            o->cur.lost_ms += dt;
            o->cur.invalidated = true;
        } else {
            o->cur.covered_ms += dt;
            o->cur.w_err += (int64_t)err * dt;
            o->cur.w_corr += (int64_t)corr * dt;
            if (saturated && abs_i32(err) > o->cfg.tol_ms) o->cur.sat_ms += dt;
        }
        from = end;
        if (from == boundary) close_bucket(o);
    }
}

static void account_to(NudgeObs *o, uint64_t until)
{
    uint64_t from, hold_end, end, valid_end;
    int32_t err, corr;
    bool saturated;
    if (!o->have_prev || until <= o->acct_until) return;
    from = o->acct_until;
    hold_end = o->prev.t_mono_ms + o->cfg.max_hold_ms;
    end = from < hold_end ? OBS_MIN(until, hold_end) : from;
    if (end > from) {
        if (!(o->prev.flags & NUDGE_OBS_F_NUDGE_ACTIVE) ||
            !(o->prev.flags & NUDGE_OBS_F_VALID)) {
            add_segment(o, from, end, 0, 0, 0, false);
        } else if (!(o->prev.flags & NUDGE_OBS_F_BASELINE_READY) ||
                   (o->prev.flags & NUDGE_OBS_F_SEEK_IN_FLIGHT)) {
            add_segment(o, from, end, 1, 0, 0, false);
        } else {
            err = clamp_i32((int64_t)o->prev.lead_ms - o->prev.target_ms);
            corr = clamp_i32(o->prev.correction_us / 1000);
            saturated = (o->prev.flags & NUDGE_OBS_F_SATURATED) != 0;
            valid_end = OBS_MIN(end, o->grace_until_ms);
            if (from < valid_end)
                add_segment(o, from, valid_end, 1, 0, 0, false);
            if (end > valid_end)
                add_segment(o, OBS_MAX(from, valid_end), end, 2,
                            err, corr, saturated);
        }
    }
    if (end < until) add_segment(o, end, until, 0, 0, 0, false);
    o->acct_until = until;
}

void nudge_obs_push(NudgeObs *o, const NudgeObsRecord *r)
{
    bool event;
    uint32_t gap;
    if (!o || !r) return;
    if (!o->have_epoch || r->epoch != o->epoch) {
        if (o->have_epoch && (int32_t)(r->epoch - o->epoch) < 0) return;
        nudge_obs_reset(o);
        o->have_epoch = true;
        o->epoch = r->epoch;
    }
    if (o->have_prev && r->t_mono_ms < o->prev.t_mono_ms) return;
    if (o->have_prev && r->t_mono_ms < o->acct_until) return;

    if (o->have_prev) {
        /* Only an accepted-seek identity or player replacement is an event.
         * SEEK_IN_FLIGHT is transient settling state, not acceptance evidence. */
        event = r->seek_seq != o->prev.seek_seq ||
                r->player_gen != o->prev.player_gen;
        gap = r->seq - o->prev.seq;
        if (gap != 1u) {
            uint64_t until = r->t_mono_ms;
            if (until > o->acct_until) {
                add_segment(o, o->acct_until, until, 3, 0, 0, false);
                o->acct_until = until;
            }
        } else {
            account_to(o, r->t_mono_ms);
        }
        if (event) {
            o->grace_until_ms = r->t_mono_ms + o->cfg.grace_ms;
            o->ring_n = 0u;
            if (o->have_bucket) o->cur.invalidated = true;
            o->in_oot = false;
            o->oot_ms = 0;
        }
    } else {
        o->acct_until = r->t_mono_ms;
    }

    o->prev = *r;
    o->have_prev = true;
    o->last_rec_ms = r->t_mono_ms;
    if ((r->flags & (NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE)) ==
        (NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE)) {
        o->have_valid = true;
        o->last_valid_ms = r->t_mono_ms;
    }

    if ((r->flags & NUDGE_OBS_F_NUDGE_ACTIVE) &&
        (r->flags & NUDGE_OBS_F_VALID) &&
        !(r->flags & NUDGE_OBS_F_BASELINE_READY)) {
        if (!o->baseline_waiting) {
            o->baseline_waiting = true;
            o->baseline_wait_since = r->t_mono_ms;
        }
    } else if (r->flags & NUDGE_OBS_F_BASELINE_READY) {
        o->baseline_waiting = false;
    }
}

static uint32_t collect_good(const NudgeObs *o, const NudgeClosed **out)
{
    uint32_t i, n = 0;
    for (i = 0; i < o->ring_n; ++i)
        if (o->ring[i].kind == NB_GOOD) out[n++] = &o->ring[i];
    return n;
}

static bool classify_window(NudgeObs *o, NudgeDiagnosticState *state,
                            int32_t *err_out, int32_t *corr_out, uint32_t *used)
{
    const NudgeClosed *good[NUDGE_OBS_MAX_WIN];
    uint32_t n = collect_good(o, good), i, in_tol_ms = 0, covered_total_ms = 0, flips = 0;
    int prev_sign = 0, minv = INT32_MAX, maxv = INT32_MIN;
    int persistent_prev_sign = 0, unstable_prev_sign = 0;
    uint32_t sat = 0, oot = 0;
    uint32_t trailing_oot_ms = 0, trailing_crit_run = 0;
    uint32_t persistent_oot_ms = 0, persistent_flips = 0;
    uint32_t unstable_buckets = 0, unstable_flips = 0;
    int32_t trailing_first_abs = 0, trailing_last_abs = 0;
    int32_t unstable_min = INT32_MAX, unstable_max = INT32_MIN;
    uint64_t trailing_start_ms = 0, trailing_last_start_ms = 0;
    bool trailing_oot = false, progress = false;
    double slope = 0.0;
    if (n < o->cfg.min_good_buckets) return false;

    o->dbg.max_abs_ms = 0;
    for (i = 0; i < n; ++i) {
        int32_t e = good[i]->err_mean;
        int32_t a = abs_i32(e);
        if (a > o->dbg.max_abs_ms) o->dbg.max_abs_ms = a;
        int sign = sign_outside(e, o->cfg.deadband_ms);
        covered_total_ms += good[i]->covered_ms;
        if (a <= o->cfg.tol_ms) in_tol_ms += good[i]->covered_ms;
        else oot += good[i]->covered_ms;
        if (sign && prev_sign && sign != prev_sign) ++flips;
        if (sign) prev_sign = sign;
        if (e < minv) minv = e;
        if (e > maxv) maxv = e;
        sat += good[i]->sat_ms;
    }

    /*
     * Build classifier-specific metrics from the newest continuous GOOD run.
     * NODATA and SETTLE buckets reset both runs. Persistent counts only
     * observed OOT milliseconds; Unstable keeps neutral GOOD buckets so
     * significant sign changes across the deadband remain detectable.
     */
    for (i = 0; i < o->ring_n; ++i) {
        const NudgeClosed *b = &o->ring[i];
        int32_t e, sign;
        if (b->kind != NB_GOOD) {
            persistent_oot_ms = 0;
            persistent_flips = 0;
            persistent_prev_sign = 0;
            unstable_buckets = 0;
            unstable_flips = 0;
            unstable_prev_sign = 0;
            unstable_min = INT32_MAX;
            unstable_max = INT32_MIN;
            continue;
        }

        e = b->err_mean;
        if (abs_i32(e) > o->cfg.tol_ms) {
            persistent_oot_ms += b->covered_ms;
            sign = sign_outside(e, o->cfg.deadband_ms);
            if (sign && persistent_prev_sign &&
                sign != persistent_prev_sign)
                ++persistent_flips;
            if (sign) persistent_prev_sign = sign;
        } else {
            persistent_oot_ms = 0;
            persistent_flips = 0;
            persistent_prev_sign = 0;
        }

        ++unstable_buckets;
        if (e < unstable_min) unstable_min = e;
        if (e > unstable_max) unstable_max = e;
        sign = sign_outside(e, o->cfg.deadband_ms);
        if (sign && unstable_prev_sign && sign != unstable_prev_sign)
            ++unstable_flips;
        if (sign) unstable_prev_sign = sign;
    }

    /* Only a contiguous run of fully covered OOT buckets can degrade. */
    for (i = 0; i < o->ring_n; ++i) {
        const NudgeClosed *b = &o->ring[i];
        if (b->kind != NB_GOOD || b->covered_ms != OBS_BUCKET_MS ||
            abs_i32(b->err_mean) <= o->cfg.tol_ms) {
            trailing_oot = false;
            trailing_oot_ms = 0;
            trailing_crit_run = 0;
            continue;
        }
        if (!trailing_oot) {
            trailing_oot = true;
            trailing_oot_ms = 0;
            trailing_crit_run = 0;
            trailing_first_abs = abs_i32(b->err_mean);
            trailing_start_ms = b->start_ms;
        }
        trailing_oot_ms += b->covered_ms;
        trailing_last_abs = abs_i32(b->err_mean);
        trailing_last_start_ms = b->start_ms;
        if (trailing_last_abs >= o->cfg.crit_ms) ++trailing_crit_run;
        else trailing_crit_run = 0;
    }
    /* The overlay reports the newest completed good bucket; classification
     * still uses the entire valid window above. */
    *err_out = good[n - 1u]->err_mean;
    *corr_out = good[n - 1u]->corr_mean_ms;
    *used = n;
    o->dbg.good = n;
    o->dbg.in_tol_pct = covered_total_ms
        ? (in_tol_ms * 100u) / covered_total_ms : 0u;
    o->dbg.flips = flips;
    o->dbg.p2p = clamp_i32((int64_t)maxv - minv);
    o->dbg.sat_total_ms = sat;
    o->dbg.oot_ms = oot;
    o->dbg.run_len = trailing_crit_run;

    /* sat_ms already represents temporal overlap of saturation and OOT error. */
    if (sat >= o->cfg.sat_min_ms) {
        *state = NUDGE_DIAG_SATURATED;
        return true;
    }
    if (unstable_buckets >= o->cfg.osc_min_buckets &&
        unstable_flips >= o->cfg.osc_min_flips &&
        unstable_min != INT32_MAX &&
        (int64_t)unstable_max - unstable_min >= o->cfg.osc_p2p_ms) {
        *state = NUDGE_DIAG_UNSTABLE;
        return true;
    }

    /* Measure recovery only inside the current continuous OOT run. */
    if (trailing_oot && trailing_oot_ms > OBS_BUCKET_MS) {
        double first = (double)trailing_first_abs;
        double last = (double)trailing_last_abs;
        double seconds = (double)(trailing_last_start_ms -
                                   trailing_start_ms) / 1000.0;
        if (seconds > 0.0) slope = (last - first) / seconds;
        progress = (last <= first - (double)o->cfg.recover_abs_ms) ||
                   (slope <= o->cfg.recover_slope);
    }
    o->dbg.slope = slope;

    if (o->dbg.in_tol_pct >= o->cfg.ok_in_tol_pct) {
        *state = NUDGE_DIAG_OPTIMAL;
    } else if (oot) {
        if (!progress && trailing_oot_ms >= o->cfg.degrade_after_ms &&
            trailing_crit_run >= o->cfg.crit_buckets) {
            *state = NUDGE_DIAG_DEGRADED;
        } else if (persistent_flips == 0u &&
                   persistent_oot_ms >=
                       o->cfg.crit_buckets * OBS_BUCKET_MS) {
            *state = NUDGE_DIAG_PERSISTENT;
        } else {
            *state = NUDGE_DIAG_ADJUSTING;
        }
    } else {
        *state = NUDGE_DIAG_ADJUSTING;
    }
    return true;
}

static NudgeDiagnosticState apply_hysteresis(NudgeObs *o,
                                              NudgeDiagnosticState candidate,
                                              uint64_t now)
{
    int old_sev, new_sev;
    if (candidate == NUDGE_DIAG_UNAVAILABLE ||
        candidate == NUDGE_DIAG_SETTLING) {
        o->shown = candidate;
        o->candidate = candidate;
        o->candidate_since = now;
        o->pend_sev = -1;
        return candidate;
    }
    o->candidate = candidate;
    if (o->shown == NUDGE_DIAG_UNAVAILABLE ||
        o->shown == NUDGE_DIAG_SETTLING) {
        o->shown = candidate;
        o->candidate_since = now;
        return candidate;
    }
    old_sev = (int)nudge_obs_severity(o->shown);
    new_sev = (int)nudge_obs_severity(candidate);
    if (old_sev == new_sev) {
        /* Same-severity state changes are immediate. */
        o->shown = candidate;
        o->pend_sev = -1;
        o->candidate_since = now;
        return candidate;
    }
    if (old_sev == NUDGE_SEVERITY_ERROR && new_sev < old_sev &&
        (int64_t)o->dbg.max_abs_ms > ((int64_t)o->cfg.crit_ms * o->cfg.crit_exit_pct) / 100) {
        o->pend_sev = -1;
        return o->shown;
    }
    if (o->pend_sev != new_sev) {
        o->pend_sev = new_sev;
        o->pend_since = now;
        return o->shown;
    }
    if (now - o->pend_since >=
        (new_sev > old_sev ? o->cfg.enter_hold_ms : o->cfg.exit_hold_ms)) {
        o->shown = candidate;
        o->pend_sev = -1;
        o->candidate_since = now;
    }
    return o->shown;
}

NudgeDiagnostic nudge_obs_evaluate(NudgeObs *o, uint64_t now,
                                   uint32_t dropped_total)
{
    NudgeDiagnostic d;
    NudgeDiagnosticState candidate = NUDGE_DIAG_UNAVAILABLE;
    int32_t err = 0, corr = 0;
    uint32_t used = 0;
    memset(&d, 0, sizeof(d));
    d.state = NUDGE_DIAG_UNAVAILABLE;
    d.severity = NUDGE_SEVERITY_NONE;
    if (!o) return d;

    if (!o->have_dropped_snapshot) {
        /* The first value is a baseline, not a loss observed in this epoch. */
        o->dropped_seen = dropped_total;
        o->have_dropped_snapshot = true;
    } else if (dropped_total != o->dropped_seen) {
        uint32_t delta = dropped_total - o->dropped_seen;
        o->dropped_records += delta;
        o->dropped_seen = dropped_total;
        if (o->have_bucket) o->cur.invalidated = true;
        else o->loss_pending = true;
    }

    if (o->have_prev && now >= o->acct_until) account_to(o, now);

    if (!o->have_prev || !o->have_valid || now < o->last_rec_ms ||
        now - o->last_rec_ms > o->cfg.stale_ms ||
        now < o->last_valid_ms || now - o->last_valid_ms > o->cfg.stale_ms ||
        now - o->last_valid_ms >=
            (uint64_t)o->cfg.window_buckets * OBS_BUCKET_MS ||
        !(o->prev.flags & NUDGE_OBS_F_NUDGE_ACTIVE)) {
        candidate = NUDGE_DIAG_UNAVAILABLE;
    } else if (o->baseline_waiting &&
               now - o->baseline_wait_since >= o->cfg.baseline_timeout_ms) {
        candidate = NUDGE_DIAG_UNAVAILABLE;
    } else if (!(o->prev.flags & NUDGE_OBS_F_BASELINE_READY) ||
               !(o->prev.flags & NUDGE_OBS_F_VALID) ||
               (o->prev.flags & NUDGE_OBS_F_SEEK_IN_FLIGHT) ||
               now < o->grace_until_ms ||
               o->ring_n < o->cfg.min_good_buckets) {
        candidate = NUDGE_DIAG_SETTLING;
    } else if (!classify_window(o, &candidate, &err, &corr, &used)) {
        candidate = NUDGE_DIAG_SETTLING;
    }

    d.state = apply_hysteresis(o, candidate, now);
    d.severity = nudge_obs_severity(d.state);
    d.error_ms = err;
    d.correction_ms = corr;
    d.window_secs = used;
    o->dbg.candidate = candidate;
    return d;
}
