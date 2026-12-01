/*
 * windivert_np_rtt.h
 *
 * RTT tracking پیشرفته با:
 *   - میانگین، واریانس، انحراف معیار (jitter)
 *   - Min/Max RTT (BBR-style)
 *   - Spike detection
 *   - Rolling window (60 sample)
 *   - Trend analysis (بهبود یا بدتر شدن)
 */

#ifndef __WINDIVERT_NP_RTT_H
#define __WINDIVERT_NP_RTT_H

#include <stdint.h>

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_RTT_HISTORY_SIZE     60
#define WDNP_RTT_BUCKETS          4096u
#define WDNP_RTT_PROBE_LIMIT      32u

typedef struct {
    WDNP_FLOW_KEY Key;
    BOOL          InUse;

    /* Current state */
    double        LastRttMs;
    double        MeanRttMs;      /* EWMA: 7/8 old + 1/8 new */
    double        VarRttMs;       /* RFC 6298 variance */
    double        JitterMs;       /* sqrt(Var) */
    double        MinRttMs;       /* for BBR */
    double        MaxRttMs;

    /* Spikes */
    double        LastSpikeMs;
    UINT64        LastSpikeAtMs;
    UINT32        SpikeCount;

    /* Trend (-1 = improving, 0 = stable, +1 = degrading) */
    INT8          Trend;

    /* Rolling history for analysis */
    double        History[WDNP_RTT_HISTORY_SIZE];
    UINT8         HistoryIdx;
    UINT8         HistoryCount;

    UINT64        LastUpdateMs;
    UINT64        SampleCount;

    /* Loss tracking */
    UINT64        LostPackets;
    UINT64        SentPackets;
    double        LossRate;

    /* Reorder tracking */
    UINT64        ReorderCount;
    double        ReorderRate;
} WDNP_RTT_ENTRY;

typedef struct WDNP_RTT_TRACKER {
    WDNP_CONFIG      *Cfg;
    WDNP_RTT_ENTRY    Entries[WDNP_RTT_BUCKETS];
    UINT32            Count;

    /* Aggregated (across all flows) */
    double            AggregateRtt;
    double            AggregateJitter;
    double            AggregateLoss;
    UINT64            AggregateSpikes;

    CRITICAL_SECTION  Lock;
} WDNP_RTT_TRACKER;

/* API */
BOOL   WdnpRttInit(WDNP_RTT_TRACKER *t, WDNP_CONFIG *cfg);
VOID   WdnpRttDestroy(WDNP_RTT_TRACKER *t);

/* Update sample — called per ACK */
VOID   WdnpRttOnSample(WDNP_RTT_TRACKER *t,
                        const WDNP_FLOW_KEY *k,
                        double rtt_ms,
                        UINT64 now_ms);

/* Loss/reorder tracking */
VOID   WdnpRttOnLoss(WDNP_RTT_TRACKER *t,
                      const WDNP_FLOW_KEY *k,
                      UINT32 lost_count);
VOID   WdnpRttOnReorder(WDNP_RTT_TRACKER *t,
                         const WDNP_FLOW_KEY *k);
VOID   WdnpRttOnSent(WDNP_RTT_TRACKER *t,
                      const WDNP_FLOW_KEY *k);

/* Read — برای adaptive brain */
BOOL   WdnpRttGet(WDNP_RTT_TRACKER *t,
                   const WDNP_FLOW_KEY *k,
                   WDNP_RTT_ENTRY *out);

/* Aggregate for brain input */
VOID   WdnpRttGetAggregate(WDNP_RTT_TRACKER *t,
                            double *out_mean,
                            double *out_jitter,
                            double *out_loss);

/* Cleanup */
VOID   WdnpRttRemoveFlow(WDNP_RTT_TRACKER *t, const WDNP_FLOW_KEY *k);
UINT32 WdnpRttCleanupStale(WDNP_RTT_TRACKER *t,
                            UINT64 now_ms,
                            UINT64 max_idle_ms);

#ifdef __cplusplus
}
#endif
#endif