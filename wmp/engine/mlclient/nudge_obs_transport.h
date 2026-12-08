/*
 * nudge_obs_transport.h - session-epoch transport between sampler and stats
 * consumer. One producer publishes; one consumer drains/evaluates.
 */
#ifndef NUDGE_OBS_TRANSPORT_H
#define NUDGE_OBS_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>
#include "nudge_obs.h"
#include "nudge_obs_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    NudgeObsQueue queue;
    NudgeObs observer;
    uint32_t epoch;
    uint32_t enabled;
    uint32_t epoch_dropped_baseline;
    uint32_t producer_seq;
    uint32_t consumer_epoch;
    bool consumer_epoch_valid;
} NudgeObsTransport;

typedef struct {
    NudgeDiagnostic diagnostic;
    NudgeDiagnosticState candidate;
    uint32_t epoch;
    uint32_t dropped_records;
} NudgeObsTransportSnapshot;

void nudge_obs_transport_init(NudgeObsTransport *transport,
                              const NudgeObsConfig *config);
/* A false->true transition creates a new epoch; repeated enable is idempotent. */
void nudge_obs_transport_set_enabled(NudgeObsTransport *transport, bool enabled);
bool nudge_obs_transport_is_enabled(const NudgeObsTransport *transport);
uint32_t nudge_obs_transport_epoch(const NudgeObsTransport *transport);

/*
 * The producer supplies the epoch captured with its sample under the engine
 * state lock. Stale samples from a retired enable epoch are rejected.
 * Sequence advances for every accepted publication attempt, including drops.
 */
bool nudge_obs_transport_publish(NudgeObsTransport *transport,
                                 const NudgeObsRecord *record,
                                 uint32_t captured_epoch);

/* Single-consumer API. Drains all pending records before evaluating once. */
void nudge_obs_transport_consume(NudgeObsTransport *transport,
                                 uint64_t now_ms,
                                 NudgeObsTransportSnapshot *snapshot);

#ifdef __cplusplus
}
#endif
#endif
