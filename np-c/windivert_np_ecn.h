/*
 * windivert_np_ecn.h
 *
 * ECN (Explicit Congestion Notification) reaction engine.
 *
 * - Marks outgoing packets as ECT(0) / ECT(1)
 * - Tracks CE marks received per flow
 * - Decides when backoff should be applied
 *
 * Packet ownership: NONE.
 */

#ifndef __WINDIVERT_NP_ECN_H
#define __WINDIVERT_NP_ECN_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_ECN_BUCKETS      4096u
#define WDNP_ECN_PROBE_LIMIT  32u

/* IP TOS byte ECN bits */
#define WDNP_ECN_BITS_NOT_ECT  0x00
#define WDNP_ECN_BITS_ECT1     0x01
#define WDNP_ECN_BITS_ECT0     0x02
#define WDNP_ECN_BITS_CE       0x03

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    UINT64          EctSetCount;
    UINT64          CeMarkCount;
    UINT64          LastCeMs;
    UINT64          LastBackoffMs;

    /* Sliding window: CE marks in last second */
    UINT32          WindowCeCount;
    UINT64          WindowStartMs;
    double          CeRatePct;

    UINT64          LastSeenMs;
} WDNP_ECN_FLOW;

typedef struct WDNP_ECN {
    WDNP_CONFIG     *Cfg;
    WDNP_ECN_FLOW    Entries[WDNP_ECN_BUCKETS];
    UINT32           Count;

    volatile LONG64  TotalEctSet;
    volatile LONG64  TotalCeMarks;
    volatile LONG64  TotalBackoffs;

    CRITICAL_SECTION Lock;
} WDNP_ECN;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpEcnInit(WDNP_ECN *e, WDNP_CONFIG *cfg);
VOID   WdnpEcnDestroy(WDNP_ECN *e);

/*
 * Called when a packet is sent. Tracks ECT marking.
 * (Actual marking of the TOS bits is done in core.)
 */
VOID   WdnpEcnOnSent(WDNP_ECN *e,
                      const WDNP_FLOW_KEY *k,
                      UINT64 now_ms);

/*
 * Called when a CE-marked packet is received.
 * Returns TRUE if backoff should be applied now.
 */
BOOL   WdnpEcnOnCeReceived(WDNP_ECN *e,
                            const WDNP_FLOW_KEY *k,
                            UINT64 now_ms);

/* Should backoff be applied right now for this flow? */
BOOL   WdnpEcnShouldBackoff(WDNP_ECN *e,
                             const WDNP_FLOW_KEY *k,
                             UINT64 now_ms);

/* Read the DSCP value to use for ECT marking (from config). */
UINT8  WdnpEcnGetEctDscp(WDNP_ECN *e);

/* Periodic tick for window reset. */
VOID   WdnpEcnTick(WDNP_ECN *e, UINT64 now_ms);

/* Cleanup */
VOID   WdnpEcnRemoveFlow(WDNP_ECN *e, const WDNP_FLOW_KEY *k);
UINT32 WdnpEcnCleanupStale(WDNP_ECN *e, UINT64 now_ms, UINT64 idle_ms);

/* JSON diagnostics. */
char  *WdnpEcnStatsJson(WDNP_ECN *e);

#ifdef __cplusplus
}
#endif
#endif