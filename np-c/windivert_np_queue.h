/*
 * windivert_np_queue.h
 *
 * Per-flow queue with CoDel-style drop/mark decisions.
 *
 * Used to enforce the Adaptive brain's QueueTargetMs output.
 * Packet ownership: NONE (only timestamps + counters).
 */

#ifndef __WINDIVERT_NP_QUEUE_H
#define __WINDIVERT_NP_QUEUE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_QUEUE_BUCKETS      4096u
#define WDNP_QUEUE_PROBE_LIMIT  32u

typedef enum {
    WDNP_QUEUE_OK = 0,      /* forward */
    WDNP_QUEUE_DROP,        /* drop */
    WDNP_QUEUE_MARK_CE,     /* set CE bit and forward */
} WDNP_QUEUE_ACTION;

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* Queue state (in packets, tracked by enqueue time) */
    UINT32          DepthPkts;
    UINT32          PeakDepthPkts;

    /* CoDel state */
    UINT64          FirstAboveTimeMs;   /* when we first exceeded target */
    UINT64          NextDropTimeMs;
    UINT32          DropCount;

    /* Stats */
    UINT64          EnqueuedPkts;
    UINT64          DroppedPkts;
    UINT64          MarkedPkts;
    UINT64          DequeuedPkts;

    /* ★★ Adaptive depth */
    UINT32          DynamicDepthLimit;  /* عمق داینامیک — جای MaxQueueDepthPkts */
    UINT8           CongestionLevel;    /* 0..100 از Fusion */
    UINT64          LastDepthAdjustMs;

    UINT64          LastSeenMs;
} WDNP_QUEUE_FLOW;

typedef struct WDNP_QUEUE {
    WDNP_CONFIG      *Cfg;
    WDNP_QUEUE_FLOW   Entries[WDNP_QUEUE_BUCKETS];
    UINT32            Count;

    volatile LONG64   TotalEnqueued;
    volatile LONG64   TotalDropped;
    volatile LONG64   TotalMarked;
	
    /* ★★ Adaptive depth state */
    UINT32           GlobalDepthLimit;      /* مقدار جاری global */
    UINT32           GlobalDepthMin;        /* حداقل مطلق */
    UINT32           GlobalDepthMax;        /* حداکثر مطلق */
    volatile LONG64  TotalDepthAdjusts;

    CRITICAL_SECTION  Lock;
} WDNP_QUEUE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpQueueInit(WDNP_QUEUE *q, WDNP_CONFIG *cfg);
VOID   WdnpQueueDestroy(WDNP_QUEUE *q);

/* Called for each outgoing packet. */
WDNP_QUEUE_ACTION WdnpQueueEnqueue(WDNP_QUEUE *q,
                                    const WDNP_FLOW_KEY *k,
                                    UINT16 target_ms,
                                    UINT64 now_ms);

/* Called when the queue drains (e.g., on send). */
VOID   WdnpQueueDequeue(WDNP_QUEUE *q, const WDNP_FLOW_KEY *k);

/* Read the effective target (config default if per-flow is missing). */
UINT16 WdnpQueueGetTargetMs(WDNP_QUEUE *q);

VOID   WdnpQueueRemoveFlow(WDNP_QUEUE *q, const WDNP_FLOW_KEY *k);
UINT32 WdnpQueueCleanupStale(WDNP_QUEUE *q, UINT64 now_ms, UINT64 idle_ms);

char  *WdnpQueueStatsJson(WDNP_QUEUE *q);

/*
 * ★★ Adaptive Queue Depth
 *
 * عمق صف رو بر اساس شرایط شبکه تنظیم می‌کنه:
 *   - شبکه تمیز (Fusion low) → عمق بزرگ‌تر (absorb burst)
 *   - ازدحام (Fusion high) → عمق کوچک‌تر (reduce latency)
 *
 *   congestion_level: 0..100 از CongestionFusion
 *   avg_rtt_us      : میانگین RTT (اختیاری — 0 برای نادیده)
 *   loss_pct100     : loss rate × 100
 */
VOID   WdnpQueueUpdateAdaptiveDepth(WDNP_QUEUE *q,
                                     UINT8 congestion_level,
                                     UINT32 avg_rtt_us,
                                     UINT32 loss_pct100,
                                     UINT64 now_ms);

UINT32 WdnpQueueGetCurrentDepthLimit(WDNP_QUEUE *q);

#ifdef __cplusplus
}
#endif
#endif