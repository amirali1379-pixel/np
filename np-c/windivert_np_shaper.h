/*
 * windivert_np_shaper.h
 *
 * ★ Bottleneck-Aware Egress Shaper + CAKE Coordinator ★
 *
 * این فایل نقش orchestrator رو بازی می‌کنه:
 *   - BBR (BtlBw estimate) ← از windivert_np_bbr.c
 *   - Bufferbloat detector ← از windivert_np_bufferbloat.c
 *   - CAKE (queue management) ← از windivert_np_cake.c
 *
 * Shaper خودش هیچ پکتی رو drop یا delay نمی‌کنه. فقط سیگنال‌ها رو
 * بین ماژول‌ها رد و بدل می‌کنه:
 *
 *   BBR → Shaper → CAKE (BandwidthBps, RtpropUs)
 *   Bufferbloat → Shaper → CAKE (Severity)
 *   CAKE → Shaper → caller (pace_us, drop decision)
 *
 * ★ اصل طلایی عدم تداخل با QoS Engine:
 *   Shaper + CAKE قبل از QoS Engine اجرا می‌شن.
 *   QoS Engine (WqeProcessBridge) بعد از ما کار می‌کنه و قوانین خودش
 *   رو اعمال می‌کنه. ما هیچ اطلاعاتی به QoS نمی‌فرستیم.
 *
 * Pipeline:
 *   [WinDivertRecv] → MT → NP (Shaper+CAKE) → Relay → QoS → [WinDivertSend]
 *
 * Copyright (c) 2024-2025
 * SPDX-License-Identifier: MIT
 */

#ifndef __WINDIVERT_NP_SHAPER_H
#define __WINDIVERT_NP_SHAPER_H

#include "windivert_np.h"
#include "windivert_np_config.h"
#include "windivert_np_cake.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_SHAPER_BUCKETS       4096u
#define WDNP_SHAPER_PROBE_LIMIT   32u
#define WDNP_SHAPER_HISTORY       16u     /* for smoothing */

/* Coordinator tick interval */
#define WDNP_SHAPER_COORD_TICK_MS  100u   /* 100ms coordination */

/* ============================================================ */
/* Per-flow shaper state (legacy BBR-based, kept for compat)    */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ─── نرخ نهایی ─── */
    UINT64          RateBps;
    UINT64          TargetRateBps;

    /* ─── ورودی‌ها (کش شده) ─── */
    UINT64          BtlBwBps;
    UINT64          RtPropUs;
    UINT64          CapacityBps;

    /* ─── Smoothing ─── */
    UINT64          RateHistory[WDNP_SHAPER_HISTORY];
    UINT8           HistIdx;
    UINT8           HistCount;

    /* ─── Token bucket مجازی (legacy) ─── */
    UINT64          Tokens;
    UINT64          LastRefillUs;

    /* ─── آمار ─── */
    UINT64          PacketsSent;
    UINT64          BytesSent;
    UINT64          PacketsThrottled;
    UINT64          PacketsDropped;
    UINT64          LastSeenMs;

    /* ─── وضعیت ─── */
    UINT8           CongestionLevel;
    BOOL            InRecovery;
} WDNP_SHAPER_FLOW;

/* ============================================================ */
/* Coordinator state                                            */
/* ============================================================ */

typedef struct WDNP_SHAPER {
    WDNP_CONFIG     *Cfg;

    /* ─── Per-flow legacy state (BBR-based) ─── */
    WDNP_SHAPER_FLOW Flows[WDNP_SHAPER_BUCKETS];
    UINT32           Count;

    /* ─── ظرفیت لینک (global) ─── */
    UINT64           CapacityBps;
    UINT64           CapacityMinBps;
    UINT64           CapacityMaxBps;
    UINT64           CapacityLastUpdateMs;

    /* ─── تنظیمات runtime ─── */
    UINT8            SafetyMarginPct;
    BOOL             Enabled;

    /* ─── Counters ─── */
    volatile LONG64  TotalThrottled;
    volatile LONG64  TotalDropped;
    volatile LONG64  TotalRateChanges;

    /* ─── ★ CAKE handle (new!) ─── */
    WDNP_CAKE        *Cake;

    /* ─── ★ Coordination state ─── */
    UINT64           LastCoordMs;       /* last coordination tick */
    UINT8            LastBufferbloatSeverity;
    UINT64           LastBbrBtlBwBps;

    CRITICAL_SECTION Lock;
} WDNP_SHAPER;

/* ============================================================ */
/* API                                                          */
/* ============================================================ */

/* ─── Lifecycle ─── */
BOOL   WdnpShaperInit(WDNP_SHAPER *s, WDNP_CONFIG *cfg);
VOID   WdnpShaperDestroy(WDNP_SHAPER *s);

/* ─── CAKE integration (new!) ─── */

/*
 * WdnpShaperAttachCake — وصل کردن CAKE به shaper.
 *
 *   بعد از این، shaper به‌جای token bucket قدیم، از CAKE استفاده می‌کنه.
 *   اگه cake = NULL، به legacy token bucket برمی‌گرده.
 */
VOID   WdnpShaperAttachCake(WDNP_SHAPER *s, WDNP_CAKE *cake);

/*
 * WdnpShaperProcess — پردازش پکت از طریق CAKE.
 *
 *   این تابع جایگزین WdnpShaperRequestSend شده. به‌جای token bucket،
 *   پکت رو به CAKE enqueue می‌کنه.
 *
 *   ورودی:
 *     s       : shaper state
 *     key     : flow key
 *     pkt     : packet buffer (caller-owned)
 *     pkt_len : packet length
 *     now_ms  : current time
 *
 *   خروجی:
 *     WDNP_CAKE_RC_OK    = enqueue شد
 *     WDNP_CAKE_RC_DROP  = باید drop بشه
 *     WDNP_CAKE_RC_ACK   = ACK فیلتر شد
 *     WDNP_CAKE_RC_FULL  = ظرفیت پر
 *     WDNP_CAKE_RC_PASS  = عبور (CAKE غیرفعال)
 */
INT    WdnpShaperProcess(WDNP_SHAPER *s,
                           const WDNP_FLOW_KEY *key,
                           UINT8 *pkt, UINT32 pkt_len,
                           UINT64 now_ms);

/*
 * WdnpShaperDequeue — گرفتن پکت بعدی از CAKE.
 *
 *   Returns:
 *     0 = success (pkt داده شد)
 *     1 = empty یا dropped
 */
INT    WdnpShaperDequeue(WDNP_SHAPER *s,
                           UINT8 **out_pkt, UINT32 *out_len,
                           UINT32 *out_flow_hash,
                           UINT32 *out_pace_us,
                           UINT64 now_ms);

/*
 * WdnpShaperCoordinate — هماهنگ‌سازی بین BBR, Bufferbloat, CAKE.
 *
 *   این تابع هر 100ms صدا زده می‌شه و:
 *     1. BBR BtlBw رو از BBR module می‌خونه و به CAKE می‌ده
 *     2. Bufferbloat severity رو از Bufferbloat module می‌خونه و به CAKE می‌ده
 *     3. اگه autorate فعال باشه، تخمین ظرفیت رو آپدیت می‌کنه
 */
VOID   WdnpShaperCoordinate(WDNP_SHAPER *s,
                              UINT64 bbr_btl_bw_bps,
                              UINT8 bufferbloat_severity,
                              UINT64 now_ms);

/* ─── Legacy API (kept for backward compat, but deprecated) ─── */

VOID   WdnpShaperSetCapacity(WDNP_SHAPER *s, UINT64 capacity_bps);
UINT64 WdnpShaperGetCapacityBps(WDNP_SHAPER *s);

VOID   WdnpShaperUpdateFromBbr(WDNP_SHAPER *s,
                                const WDNP_FLOW_KEY *key,
                                UINT64 btl_bw_bps,
                                UINT64 rtprop_us);

VOID   WdnpShaperOnCongestion(WDNP_SHAPER *s,
                               const WDNP_FLOW_KEY *key,
                               UINT8 level);

BOOL   WdnpShaperRequestSend(WDNP_SHAPER *s,
                              const WDNP_FLOW_KEY *key,
                              UINT32 packet_bytes,
                              UINT32 *out_wait_us);

UINT32 WdnpShaperComputeDelayUs(WDNP_SHAPER *s,
                                 const WDNP_FLOW_KEY *key,
                                 UINT32 packet_bytes);

UINT64 WdnpShaperGetRateBps(WDNP_SHAPER *s, const WDNP_FLOW_KEY *key);

VOID   WdnpShaperRemoveFlow(WDNP_SHAPER *s, const WDNP_FLOW_KEY *key);
UINT32 WdnpShaperCleanupStale(WDNP_SHAPER *s,
                               UINT64 now_ms,
                               UINT64 max_idle_ms);

/* ─── Tick ─── */
VOID   WdnpShaperTick(WDNP_SHAPER *s, UINT64 now_ms);

/* ─── JSON ─── */
char  *WdnpShaperStatsJson(WDNP_SHAPER *s);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_SHAPER_H */
