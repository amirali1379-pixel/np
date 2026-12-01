/*
 * windivert_np_bbr.h
 *
 * BBR-style congestion control for UDP gaming traffic.
 *
 * Tracks per-flow:
 *   - BtlBw (bottleneck bandwidth, bytes/sec)
 *   - RTprop (min RTT, microseconds)
 *   - State machine (Startup → Drain → ProbeBW ↔ ProbeRTT)
 *
 * Provides:
 *   - PacingRate (bytes/sec) — used by core's token bucket
 *   - Cwnd (packets/bytes)
 *
 * Packet ownership: NONE.
 */

#ifndef __WINDIVERT_NP_BBR_H
#define __WINDIVERT_NP_BBR_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_BBR_BUCKETS        4096u
#define WDNP_BBR_PROBE_LIMIT    32u
#define WDNP_BBR_MIN_RT_US      100ULL          /* 100 µs floor */
#define WDNP_BBR_WIN_BTLBW      10              /* seconds */
#define WDNP_BBR_WIN_RTPROP     10              /* seconds */

typedef enum {
    WDNP_BBR_STARTUP   = 0,
    WDNP_BBR_DRAIN     = 1,
    WDNP_BBR_PROBE_BW  = 2,
    WDNP_BBR_PROBE_RTT = 3,
} WDNP_BBR_STATE;

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* -------- BtlBw tracking -------- */
    UINT64          BtlBwBps;           /* bytes / sec */
    UINT64          LastBtlBwSampleBps;
    UINT64          LastBtlBwUpdateMs;

    /* -------- RTprop tracking -------- */
    UINT64          RtPropUs;           /* microseconds */
    UINT64          LastRtPropUpdateMs;

    /* -------- Delivery rate sampling -------- */
    UINT64          DeliveredBytes;     /* cumulative */
    UINT64          DeliveredTimeUs;    /* cumulative (µs) */
    UINT64          PrevDeliveredBytes;
    UINT64          PrevDeliveredTimeUs;

    /* -------- Output -------- */
    UINT64          PacingRateBps;      /* current */
    UINT32          CwndBytes;
    UINT32          CwndPackets;

    /* -------- State machine -------- */
    WDNP_BBR_STATE  State;
    UINT8           RoundCount;
    UINT64          CycleStartMs;
    UINT64          ProbeRttEndMs;
    UINT8           ProbeBwIdx;

    /* -------- Loss / ECN backoff -------- */
    UINT32          LossBackoffCount;
    UINT32          EcnBackoffCount;
    UINT64          LastBackoffMs;

    UINT64          LastUpdateMs;
} WDNP_BBR_FLOW;

typedef struct WDNP_BBR {
    WDNP_CONFIG     *Cfg;
    WDNP_BBR_FLOW    Entries[WDNP_BBR_BUCKETS];
    UINT32           Count;

    volatile LONG64  TotalAcks;
    volatile LONG64  TotalLossBackoffs;
    volatile LONG64  TotalEcnBackoffs;
    volatile LONG64  StateTransitions;

    CRITICAL_SECTION Lock;
} WDNP_BBR;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpBbrInit(WDNP_BBR *b, WDNP_CONFIG *cfg);
VOID   WdnpBbrDestroy(WDNP_BBR *b);

/*
 * Called for every cumulative ACK.
 *   bytes_delivered: bytes acknowledged by this ACK
 *   rtt_us         : latest RTT sample (µs) if available, 0 to skip
 *   now_ms         : current wall time (ms)
 */
VOID   WdnpBbrOnAck(WDNP_BBR *b,
                     const WDNP_FLOW_KEY *k,
                     UINT32 bytes_delivered,
                     UINT64 rtt_us,
                     UINT64 now_ms);

/* Called on packet loss / RTO. Applies BBR loss backoff. */
VOID   WdnpBbrOnLoss(WDNP_BBR *b,
                      const WDNP_FLOW_KEY *k,
                      UINT64 now_ms);

/* Called on ECN-CE. Applies BBR ECN backoff. */
VOID   WdnpBbrOnEcn(WDNP_BBR *b,
                     const WDNP_FLOW_KEY *k,
                     UINT64 now_ms);

/* Query current pacing rate (bytes/sec). 0 if not yet known. */
UINT64 WdnpBbrGetPacingRate(WDNP_BBR *b, const WDNP_FLOW_KEY *k);

/* Query current congestion window (bytes). 0 if unknown. */
UINT32 WdnpBbrGetCwndBytes(WDNP_BBR *b, const WDNP_FLOW_KEY *k);

/* Query current state (for telemetry). */
WDNP_BBR_STATE WdnpBbrGetState(WDNP_BBR *b, const WDNP_FLOW_KEY *k);

/* Query current RTprop (min RTT, µs). 0 if unknown. */
UINT64 WdnpBbrGetRtPropUs(WDNP_BBR *b, const WDNP_FLOW_KEY *k);

/* Query current BtlBw (bytes/sec). 0 if unknown. */
UINT64 WdnpBbrGetBtlBwBps(WDNP_BBR *b, const WDNP_FLOW_KEY *k);

/* Periodic state machine tick — call from core. */
VOID   WdnpBbrTick(WDNP_BBR *b, UINT64 now_ms);

/* Cleanup */
VOID   WdnpBbrRemoveFlow(WDNP_BBR *b, const WDNP_FLOW_KEY *k);
UINT32 WdnpBbrCleanupStale(WDNP_BBR *b, UINT64 now_ms, UINT64 idle_ms);

/* JSON diagnostics. Caller frees. */
char  *WdnpBbrStatsJson(WDNP_BBR *b);

#ifdef __cplusplus
}
#endif
#endif