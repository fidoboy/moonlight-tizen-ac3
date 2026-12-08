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
    if (o->cur.invalidated || o->cur.lost_ms ||
        o->cur.covered_ms * 100u <
            OBS_BUCKET_MS * o->cfg.min_coverage_pct) {
        c.kind = NB_NODATA;
    } else if (o->cur.settle_ms) {
        c.kind = NB_SETTLE;
    } else if (o->cur.covered_ms) {
        c.kind = NB_GOOD;
        denom = o->cur.covered_ms;
        c.err_mean = clamp_i32(o->cur.w_err / (int64_t)denom);
        c.corr_mean_ms = clamp_i32(o->cur.w_corr / (int64_t)denom / 1000);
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
        } else {
            o->cur.covered_ms += dt;
            o->cur.w_err += (int64_t)err * dt;
            o->cur.w_corr += (int64_t)corr * dt;
            if (saturated) o->cur.sat_ms += dt;
        }
        from = end;
        if (from == boundary) close_bucket(o);
    }
}

static bool record_valid(const NudgeObsRecord *r)
{
    return (r->flags & (NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE |
                        NUDGE_OBS_F_BASELINE_READY)) ==
           (NUDGE_OBS_F_VALID | NUDGE_OBS_F_NUDGE_ACTIVE |
            NUDGE_OBS_F_BASELINE_READY);
}

static void account_to(NudgeObs *o, uint64_t until)
{
    uint64_t from, hold_end, end;
    int category;
    int32_t err, corr;
    bool saturated;
    if (!o->have_prev || until <= o->acct_until) return;
    from = o->acct_until;
    hold_end = o->prev.t_mono_ms + o->cfg.max_hold_ms;
    end = OBS_MIN(until, hold_end);
    if (end > from) {
        if (!(o->prev.flags & NUDGE_OBS_F_NUDGE_ACTIVE) ||
            !(o->prev.flags & NUDGE_OBS_F_VALID)) {
            category = 0;
        } else if (!(o->prev.flags & NUDGE_OBS_F_BASELINE_READY) ||
                   (o->prev.flags & NUDGE_OBS_F_SEEK_IN_FLIGHT) ||
                   from < o->grace_until_ms) {
            category = 1;
        } else {
            category = 2;
        }
        err = o->prev.lead_ms - o->prev.target_ms;
        corr = clamp_i32(o->prev.correction_us);
        saturated = (o->prev.flags & NUDGE_OBS_F_SATURATED) != 0;
        add_segment(o, from, end, category, err, corr, saturated);
    }
    from = end;
    if (from < until) add_segment(o, from, until, 0, 0, 0, false);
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
        event = r->seek_seq != o->prev.seek_seq ||
                r->player_gen != o->prev.player_gen ||
                ((r->flags ^ o->prev.flags) & NUDGE_OBS_F_SEEK_IN_FLIGHT) != 0;
        if (event) {
            o->grace_until_ms = r->t_mono_ms + o->cfg.grace_ms;
            o->in_oot = false;
            o->oot_ms = 0;
        }
        gap = r->seq - o->prev.seq;
        if (gap != 1u) {
            uint64_t until = r->t_mono_ms;
            uint64_t known_end = o->prev.t_mono_ms + o->cfg.max_hold_ms;
            if (known_end > o->acct_until) {
                uint64_t valid_end = OBS_MIN(until, known_end);
                account_to(o, valid_end);
            }
            if (until > o->acct_until) {
                uint64_t lost_from = o->acct_until;
                add_segment(o, lost_from, until, 0, 0, 0, false);
                /* Mark every bucket touched by an unobserved sequence interval. */
                if (o->have_bucket) o->cur.invalidated = true;
                o->acct_until = until;
            }
            ++o->dropped_records;
        } else {
            account_to(o, r->t_mono_ms);
        }
    } else {
        o->acct_until = r->t_mono_ms;
    }

    o->prev = *r;
    o->have_prev = true;
    o->last_rec_ms = r->t_mono_ms;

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

static bool classify_window(NudgeObs *o, uint64_t now, NudgeDiagnosticState *state,
                            int32_t *err_out, int32_t *corr_out, uint32_t *used)
{
    const NudgeClosed *good[NUDGE_OBS_MAX_WIN];
    uint32_t n = collect_good(o, good), i, in_tol = 0, flips = 0;
    int prev_sign = 0, minv = INT32_MAX, maxv = INT32_MIN;
    uint32_t sat = 0, oot = 0, crit_run = 0;
    int64_t sum_err = 0, sum_corr = 0;
    double slope = 0.0;
    bool progress = false;
    if (n < o->cfg.min_good_buckets) return false;

    for (i = 0; i < n; ++i) {
        int32_t e = good[i]->err_mean;
        int32_t a = abs_i32(e);
        int sign = sign_outside(e, o->cfg.deadband_ms);
        sum_err += e;
        sum_corr += good[i]->corr_mean_ms;
        if (a <= o->cfg.tol_ms) ++in_tol;
        if (a > o->cfg.tol_ms) {
            oot += OBS_BUCKET_MS;
            ++crit_run;
            if (a >= o->cfg.crit_ms) ++sat; /* replaced below by critical evidence */
        } else {
            crit_run = 0;
        }
        if (sign && prev_sign && sign != prev_sign) ++flips;
        if (sign) prev_sign = sign;
        if (e < minv) minv = e;
        if (e > maxv) maxv = e;
        sat += good[i]->sat_ms;
    }
    *err_out = clamp_i32(sum_err / (int64_t)n);
    *corr_out = clamp_i32(sum_corr / (int64_t)n);
    *used = n;
    o->dbg.good = n;
    o->dbg.in_tol_pct = (in_tol * 100u) / n;
    o->dbg.flips = flips;
    o->dbg.p2p = maxv - minv;
    o->dbg.sat_total_ms = sat;
    o->dbg.oot_ms = oot;
    o->dbg.run_len = crit_run;

    if (sat >= o->cfg.sat_min_ms && oot) {
        *state = NUDGE_DIAG_SATURATED;
        return true;
    }
    if (n >= o->cfg.osc_min_buckets &&
        flips >= o->cfg.osc_min_flips &&
        o->dbg.p2p >= o->cfg.osc_p2p_ms) {
        *state = NUDGE_DIAG_UNSTABLE;
        return true;
    }

    /* Progress is measured on |error| over the valid-bucket timeline. */
    if (n >= 2u) {
        double first = (double)abs_i32(good[0]->err_mean);
        double last = (double)abs_i32(good[n - 1u]->err_mean);
        double seconds = (double)(good[n - 1u]->start_ms -
                                   good[0]->start_ms) / 1000.0;
        if (seconds > 0.0) slope = (last - first) / seconds;
        progress = (last <= first - (double)o->cfg.recover_abs_ms) ||
                   (slope <= o->cfg.recover_slope);
    }
    o->dbg.slope = slope;

    if (o->dbg.in_tol_pct >= o->cfg.ok_in_tol_pct) {
        *state = NUDGE_DIAG_OPTIMAL;
        o->in_oot = false;
        o->oot_ms = 0;
    } else if (oot) {
        int32_t latest = abs_i32(good[n - 1u]->err_mean);
        if (!o->in_oot) {
            o->in_oot = true;
            o->oot_ref = latest;
            o->oot_ms = 0;
        } else if (progress && latest < o->oot_ref) {
            o->oot_ref = latest;
            o->oot_ms = 0;
        } else {
            uint64_t elapsed = now > good[0]->start_ms ?
                now - good[0]->start_ms : 0;
            o->oot_ms = (uint32_t)OBS_MIN(elapsed, UINT32_MAX);
        }
        if (!progress && o->oot_ms >= o->cfg.degrade_after_ms &&
            n >= o->cfg.crit_buckets) {
            *state = NUDGE_DIAG_DEGRADED;
        } else if (flips == 0u) {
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

    if (dropped_total != o->dropped_seen) {
        uint32_t delta = dropped_total - o->dropped_seen;
        o->dropped_records += delta;
        o->dropped_seen = dropped_total;
        if (o->have_bucket) {
            o->cur.invalidated = true;
            o->cur.lost_ms += o->cfg.nominal_poll_ms;
        }
    }

    if (o->have_prev && now >= o->acct_until) account_to(o, now);

    if (!o->have_prev || now < o->last_rec_ms ||
        now - o->last_rec_ms > o->cfg.stale_ms ||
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
    } else if (!classify_window(o, now, &candidate, &err, &corr, &used)) {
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
