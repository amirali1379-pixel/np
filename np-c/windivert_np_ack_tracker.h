#ifndef __WINDIVERT_NP_ACK_TRACKER_H
#define __WINDIVERT_NP_ACK_TRACKER_H

#include "windivert_np.h"
#include "windivert_np_config.h"
#include "windivert_np_flow.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_ACK_COUNTER_BUCKETS  4096u

/* ★ Gaming thresholds */
#define WDNP_GAMING_PKT_SIZE_MAX   300
#define WDNP_GAMING_RATE_MIN       40
#define WDNP_REALTIME_RATE_MIN     90
#define WDNP_BULK_PKT_SIZE_MIN     1000
#define WDNP_BURST_GAP_MS          5
#define WDNP_BURST_TRIGGER         4
#define WDNP_GAP_TRIGGER           3

/* ============================================================ */
/* ACK entry                                                     */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   FlowKey;
    UINT64          Seq;
    UINT64          TimestampMs;
    BOOL            Forced;
    BOOL            FastPath;
} WDNP_ACK_ENTRY;

/* ============================================================ */
/* Per-flow ACK counter                                          */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    UINT32          Count;
    BOOL            InUse;
} WDNP_ACK_COUNTER;

/* ============================================================ */
/* ★ RTT entry — نام‌دار شد تا C4133 نگیریم                    */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    double          RttMs;
    UINT64          LastUpdateMs;
    BOOL            InUse;
} WDNP_ACK_RTT_ENTRY;

/* ============================================================ */
/* ★ Flow tier — طبقه‌بندی گیمینگ                               */
/* ============================================================ */

typedef enum {
    WDNP_TIER_IDLE     = 0,
    WDNP_TIER_BULK     = 1,
    WDNP_TIER_GAMING   = 2,
    WDNP_TIER_REALTIME = 3,
} WDNP_FLOW_TIER;

/* ============================================================ */
/* ★ Flow stats — برای طبقه‌بندی خودکار                         */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;

    UINT32          AvgPacketSize;
    UINT32          PacketRate;
    UINT32          BurstCount;
    UINT32          LastSeqNum;
    UINT32          GapCount;

    UINT64          LastPacketTimeMs;
    UINT64          FlowStartTimeMs;

    WDNP_FLOW_TIER  Tier;

    volatile LONG   InUse;
} WDNP_ACK_FLOW_STATS;

/* ============================================================ */
/* ACK tracker                                                   */
/* ============================================================ */

typedef struct WDNP_ACK_TRACKER {
    WDNP_CONFIG        *Cfg;
    WDNP_FLOW_TABLE    *Flows;

    /* Per-flow counters */
    WDNP_ACK_COUNTER    Counters[WDNP_ACK_COUNTER_BUCKETS];

    /* RTT metrics */
    WDNP_ACK_RTT_ENTRY  Rtt[WDNP_ACK_COUNTER_BUCKETS];

    /* ★ Gaming flow stats */
    WDNP_ACK_FLOW_STATS Stats[WDNP_ACK_COUNTER_BUCKETS];

    /* Pending ACK queue */
    WDNP_ACK_ENTRY      Pending[WDNP_MAX_PENDING_ACKS];
    UINT32              PendingHead;
    UINT32              PendingCount;

    CRITICAL_SECTION    Lock;

    /* ★ Gaming stats counters */
    volatile LONG64     GamingFlows;
    volatile LONG64     RealtimeFlows;
    volatile LONG64     BurstAcks;
    volatile LONG64     GapAcks;
} WDNP_ACK_TRACKER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpAckTrackerInit(WDNP_ACK_TRACKER *t,
                          WDNP_CONFIG *cfg,
                          WDNP_FLOW_TABLE *flows);
VOID   WdnpAckTrackerDestroy(WDNP_ACK_TRACKER *t);

/*
 * Called when a data packet arrives.
 *   Returns TRUE  → caller should send an ACK *now* for `seq`.
 *   Returns FALSE → ACK queued for later (or not needed).
 *
 * ★ نسخه‌ی گیمینگ: burst و gap detection به ACK فوری منجر میشه.
 *
 * `pkt_len` برای طبقه‌بندی flow (gaming vs bulk) استفاده میشه.
 * `is_handshake` برای اولین بسته‌ی flow.
 */
BOOL   WdnpAckOnPacketReceived(WDNP_ACK_TRACKER *t,
                               const WDNP_FLOW_KEY *k,
                               UINT64 seq,
                               UINT32 pkt_len,
                               BOOL is_handshake,
                               UINT64 *out_seq);

/*
 * Drain expired ACKs into `out`. Resets per-flow counters for each
 * drained entry. Returns number written.
 */
UINT32 WdnpAckGetExpired(WDNP_ACK_TRACKER *t,
                         WDNP_ACK_ENTRY *out,
                         UINT32 max_out);

/* Force an ACK regardless of counters (e.g. shutdown, flush). */
VOID   WdnpAckForce(WDNP_ACK_TRACKER *t,
                    const WDNP_FLOW_KEY *k,
                    UINT64 seq);

/* Drain everything; called at shutdown. */
UINT32 WdnpAckFlushAll(WDNP_ACK_TRACKER *t,
                       WDNP_ACK_ENTRY *out,
                       UINT32 max_out);

/* Update RTT for a flow. */
VOID   WdnpAckUpdateRtt(WDNP_ACK_TRACKER *t,
                        const WDNP_FLOW_KEY *k,
                        double rtt_ms);

/* Remove all state for a flow. */
VOID   WdnpAckRemoveFlow(WDNP_ACK_TRACKER *t,
                         const WDNP_FLOW_KEY *k);

/* GC: drop RTT / stats entries whose flow no longer exists. */
UINT32 WdnpAckPrune(WDNP_ACK_TRACKER *t, UINT64 now_ms);

/* ============================================================ */
/* ★ Gaming stats query                                          */
/* ============================================================ */

typedef struct {
    UINT64  GamingFlows;
    UINT64  RealtimeFlows;
    UINT64  BurstAcks;
    UINT64  GapAcks;
} WDNP_ACK_GAMING_STATS;

VOID   WdnpAckGetGamingStats(const WDNP_ACK_TRACKER *t,
                             WDNP_ACK_GAMING_STATS *out);

/* ★ Get tier of a specific flow (for debugging / display) */
WDNP_FLOW_TIER WdnpAckGetFlowTier(const WDNP_ACK_TRACKER *t,
                                   const WDNP_FLOW_KEY *k);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_ACK_TRACKER_H */