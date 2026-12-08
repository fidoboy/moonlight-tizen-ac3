/*
 * nudge_obs.h - NUDGE diagnostic aggregation and classification.
 *
 * Deterministic, single-consumer module. All timestamps use the same monotonic
 * millisecond clock as NudgeObsRecord.t_mono_ms.
 */
#ifndef NUDGE_OBS_H
#define NUDGE_OBS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NUDGE_OBS_F_VALID          0x01u
#define NUDGE_OBS_F_SATURATED      0x02u
#define NUDGE_OBS_F_SEEK_IN_FLIGHT 0x04u
#define NUDGE_OBS_F_BASELINE_READY 0x08u
#define NUDGE_OBS_F_NUDGE_ACTIVE   0x10u

typedef struct {
    uint32_t seq;
    uint32_t epoch;
    uint64_t t_mono_ms;
    int32_t lead_ms;
    int32_t target_ms;
    int64_t correction_us;
    uint64_t seek_seq;
    unsigned player_gen;
    uint8_t flags;
} NudgeObsRecord;

typedef enum {
    NUDGE_DIAG_UNAVAILABLE,
    NUDGE_DIAG_SETTLING,
    NUDGE_DIAG_OPTIMAL,
    NUDGE_DIAG_ADJUSTING,
    NUDGE_DIAG_PERSISTENT,
    NUDGE_DIAG_UNSTABLE,
    NUDGE_DIAG_DEGRADED,
    NUDGE_DIAG_SATURATED
} NudgeDiagnosticState;

typedef enum {
    NUDGE_SEVERITY_NONE,
    NUDGE_SEVERITY_OK,
    NUDGE_SEVERITY_WARN,
    NUDGE_SEVERITY_ERROR
} NudgeDiagnosticSeverity;

typedef struct {
    NudgeDiagnosticState state;
    NudgeDiagnosticSeverity severity;
    int32_t error_ms;
    int32_t correction_ms;
    uint32_t window_secs;
} NudgeDiagnostic;

typedef struct {
    uint32_t nominal_poll_ms;
    uint32_t max_hold_ms;
    uint32_t stale_ms;
    uint32_t baseline_timeout_ms;
    uint32_t grace_ms;
    uint32_t min_coverage_pct;
    uint32_t window_buckets;
    uint32_t min_good_buckets;
    int32_t tol_ms;
    int32_t crit_ms;
    uint32_t crit_buckets;       /* minimum evidence buckets before Degraded */
    int32_t deadband_ms;
    int32_t osc_p2p_ms;
    uint32_t osc_min_flips;
    uint32_t osc_min_buckets;
    double recover_slope;        /* negative ms/s */
    int32_t recover_abs_ms;
    uint32_t degrade_after_ms;
    uint32_t ok_in_tol_pct;
    uint32_t sat_min_ms;
    uint32_t enter_hold_ms;
    uint32_t exit_hold_ms;
    uint32_t crit_exit_pct;
} NudgeObsConfig;

#define NUDGE_OBS_MAX_WIN 8u

void nudge_obs_config_default(NudgeObsConfig *cfg, uint32_t nominal_poll_ms);

typedef struct {
    uint64_t start_ms;
    uint32_t covered_ms;
    uint32_t settle_ms;
    uint32_t nodata_ms;
    uint32_t lost_ms;
    uint32_t sat_ms;
    int64_t w_err;
    int64_t w_corr;
    bool invalidated;
} NudgeBucket;

typedef enum { NB_GOOD, NB_SETTLE, NB_NODATA } NudgeBucketKind;

typedef struct {
    uint64_t start_ms;
    NudgeBucketKind kind;
    uint32_t covered_ms;
    uint32_t sat_ms;
    int32_t err_mean;
    int32_t corr_mean_ms;
} NudgeClosed;

typedef struct {
    double slope;
    uint32_t in_tol_pct, flips, run_len, sat_total_ms, oot_ms, good;
    int32_t p2p, max_abs_ms;
    NudgeDiagnosticState candidate;
} NudgeObsDebug;

typedef struct {
    NudgeObsConfig cfg;
    bool have_epoch;
    uint32_t epoch;
    bool have_prev;
    NudgeObsRecord prev;
    uint64_t acct_until;
    uint64_t last_rec_ms;
    uint64_t last_valid_ms;
    bool have_valid;
    uint64_t grace_until_ms;
    uint32_t dropped_records;
    uint32_t dropped_seen;
    bool have_dropped_snapshot;
    bool loss_pending;
    bool have_bucket;
    NudgeBucket cur;
    NudgeClosed ring[NUDGE_OBS_MAX_WIN];
    uint32_t ring_n;
    bool baseline_waiting;
    uint64_t baseline_wait_since;
    bool in_oot;
    int32_t oot_ref;
    uint32_t oot_ms;
    NudgeDiagnosticState shown;
    NudgeDiagnosticState candidate;
    int pend_sev;
    uint64_t pend_since;
    uint64_t candidate_since;
    NudgeObsDebug dbg;
} NudgeObs;

void nudge_obs_init(NudgeObs *o, const NudgeObsConfig *cfg);
void nudge_obs_reset(NudgeObs *o);
void nudge_obs_push(NudgeObs *o, const NudgeObsRecord *r);
NudgeDiagnostic nudge_obs_evaluate(NudgeObs *o, uint64_t now_ms,
                                   uint32_t dropped_total);
NudgeDiagnosticSeverity nudge_obs_severity(NudgeDiagnosticState s);

#ifdef __cplusplus
}
#endif
#endif
