/*
 * windivert_np_shaper.c
 *
 * ★ Bottleneck-Aware Egress Shaper + CAKE Coordinator ★
 *
 * این فایل orchestrator هست:
 *   - BBR → CAKE (bandwidth)
 *   - Bufferbloat → CAKE (severity)
 *   - CAKE → caller (packet decisions)
 *
 * شِیپر خودش هیچ پکتی رو drop نمی‌کنه. فقط سیگنال‌ها رو منتقل می‌کنه.
 * ★ legacy token bucket حذف شد — فقط CAKE.
 *
 * Copyright (c) 2024-2025
 * SPDX-License-Identifier: MIT
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_shaper.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* SECTION 1: Legacy helpers (فقط برای flow tracking)           */
/* ============================================================ */

static UINT32 npsh_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_SHAPER_FLOW *npsh_find(WDNP_SHAPER *s,
                                    const WDNP_FLOW_KEY *k,
                                    BOOL create)
{
    UINT32 mask = WDNP_SHAPER_BUCKETS - 1;
    UINT32 h    = npsh_hash(k, mask);
    UINT32 i;
    WDNP_SHAPER_FLOW *free_slot = NULL;
    WDNP_SHAPER_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_SHAPER_PROBE_LIMIT; i++) {
        WDNP_SHAPER_FLOW *f = &s->Flows[(h + i) & mask];

        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        if (!lru) return NULL;
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (s->Count > 0) s->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse = TRUE;
    free_slot->Key   = *k;
    free_slot->LastSeenMs = WdnpNowMs();

    s->Count++;
    return free_slot;
}

/* ============================================================ */
/* SECTION 2: Init / Destroy                                    */
/* ============================================================ */

BOOL WdnpShaperInit(WDNP_SHAPER *s, WDNP_CONFIG *cfg)
{
    if (!s || !cfg) return FALSE;

    WdnpZero(s, sizeof(*s));
    s->Cfg = cfg;

    if ((WDNP_SHAPER_BUCKETS & (WDNP_SHAPER_BUCKETS - 1)) != 0)
        return FALSE;

    s->Enabled          = TRUE;
    s->SafetyMarginPct  = 95;
    s->CapacityBps      = 0;
    s->CapacityMinBps   = 1000000ULL;
    s->CapacityMaxBps   = 100000000000ULL;
    s->CapacityLastUpdateMs = WdnpNowMs();

    /* ★ CAKE handle — NULL initially, attached by caller */
    s->Cake             = NULL;
    s->LastCoordMs      = 0;
    s->LastBufferbloatSeverity = 0;
    s->LastBbrBtlBwBps  = 0;

    InitializeCriticalSection(&s->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "SH init: buckets=%u safety_margin=%u%% cake=%s\n",
        (unsigned)WDNP_SHAPER_BUCKETS,
        (unsigned)s->SafetyMarginPct,
        s->Cake ? "attached" : "will-attach-later");

    return TRUE;
}

VOID WdnpShaperDestroy(WDNP_SHAPER *s)
{
    if (!s) return;

    /* CAKE رو destroy نمی‌کنیم — caller مالک اونه */
    EnterCriticalSection(&s->Lock);
    s->Cake = NULL;
    LeaveCriticalSection(&s->Lock);

    DeleteCriticalSection(&s->Lock);
}

/* ============================================================ */
/* SECTION 3: CAKE integration                                  */
/* ============================================================ */

VOID WdnpShaperAttachCake(WDNP_SHAPER *s, WDNP_CAKE *cake)
{
    if (!s) return;

    EnterCriticalSection(&s->Lock);
    s->Cake = cake;
    LeaveCriticalSection(&s->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "SH attach CAKE: %s\n", cake ? "success" : "detached (NULL)");
}

/*
 * WdnpShaperProcess — پردازش پکت از طریق CAKE.
 *
 *   اگه CAKE وصل باشه → به CAKE می‌ده
 *   وگرنه → PASS (هیچ shaping نکن)
 */
INT WdnpShaperProcess(WDNP_SHAPER *s,
                       const WDNP_FLOW_KEY *key,
                       UINT8 *pkt, UINT32 pkt_len,
                       UINT64 now_ms)
{
    WDNP_CAKE *cake;

    if (!s || !key || !pkt || pkt_len == 0) {
        return WDNP_CAKE_RC_PASS;
    }

    /* snapshot با قفل — جلوگیری از race با AttachCake(NULL) */
    EnterCriticalSection(&s->Lock);
    cake = s->Cake;
    LeaveCriticalSection(&s->Lock);

    if (!cake) {
        return WDNP_CAKE_RC_PASS;   /* CAKE وصل نیست — عبور */
    }

    {
        INT rc = WdnpCakeProcess(cake, key, pkt, pkt_len, now_ms);

        switch (rc) {
        case WDNP_CAKE_RC_DROP:
        case WDNP_CAKE_RC_FULL:
            InterlockedIncrement64(&s->TotalDropped);
            return rc;
        default:
            return rc;
        }
    }
}

/*
 * WdnpShaperDequeue — گرفتن پکت بعدی از CAKE.
 *
 *   Returns:
 *     0 = success (pkt داده شد — caller مالک PktData است)
 *     1 = empty یا drop شده در dequeue
 */
INT WdnpShaperDequeue(WDNP_SHAPER *s,
                       UINT8 **out_pkt, UINT32 *out_len,
                       UINT32 *out_flow_hash,
                       UINT32 *out_pace_us,
                       UINT64 now_ms)
{
    WDNP_CAKE *cake;

    if (!s || !out_pkt) return 1;

    EnterCriticalSection(&s->Lock);
    cake = s->Cake;
    LeaveCriticalSection(&s->Lock);

    if (!cake) return 1;

    return WdnpCakeDequeue(cake, out_pkt, out_len,
                             out_flow_hash, out_pace_us, now_ms);
}

/* ============================================================ */
/* SECTION 4: Coordinator (BBR + Bufferbloat → CAKE)            */
/* ============================================================ */

/*
 * WdnpShaperCoordinate — هماهنگ‌سازی بین ماژول‌ها.
 *
 *   هر 100ms صدا زده می‌شه:
 *     BBR BtlBw → CAKE (bandwidth update)
 *     Bufferbloat severity → CAKE (drop probability)
 *     CAKE tick
 *
 *   ★ اصل طلایی: هیچ تصمیم bandwidth اینجا گرفته نمیشه —
 *     CAKE خودش با COBALT + bufferbloat تصمیم می‌گیره.
 */
VOID WdnpShaperCoordinate(WDNP_SHAPER *s,
                            UINT64 bbr_btl_bw_bps,
                            UINT8 bufferbloat_severity,
                            UINT64 now_ms)
{
    WDNP_CAKE *cake;

    if (!s) return;
    if (now_ms - s->LastCoordMs < WDNP_SHAPER_COORD_TICK_MS) return;
    s->LastCoordMs = now_ms;

    EnterCriticalSection(&s->Lock);
    cake = s->Cake;
    LeaveCriticalSection(&s->Lock);

    if (!cake) return;

    /* ─── 1. BBR → CAKE: bandwidth update (فقط اگر معتبر و متفاوت) ─── */
    if (bbr_btl_bw_bps > 0 && bbr_btl_bw_bps != s->LastBbrBtlBwBps) {
        WdnpCakeSetBbrBtlBw(cake, bbr_btl_bw_bps);
        s->LastBbrBtlBwBps = bbr_btl_bw_bps;
    }

    /* ─── 2. Bufferbloat → CAKE: severity update ─── */
    if (bufferbloat_severity != s->LastBufferbloatSeverity) {
        WdnpCakeSetBufferbloatSeverity(cake, bufferbloat_severity);
        s->LastBufferbloatSeverity = bufferbloat_severity;
    }

    /* ─── 3. CAKE tick ─── */
    WdnpCakeTick(cake, now_ms);
}

/* ============================================================ */
/* SECTION 5: Capacity API (فقط informational)                  */
/* ============================================================ */

VOID WdnpShaperSetCapacity(WDNP_SHAPER *s, UINT64 capacity_bps)
{
    if (!s) return;

    if (capacity_bps < s->CapacityMinBps) capacity_bps = s->CapacityMinBps;
    if (capacity_bps > s->CapacityMaxBps) capacity_bps = s->CapacityMaxBps;

    EnterCriticalSection(&s->Lock);

    if (s->CapacityBps == 0 ||
        capacity_bps > s->CapacityBps * 11ULL / 10ULL ||
        capacity_bps < s->CapacityBps * 9ULL / 10ULL) {

        WdxControlLogAt(CC_LOG_INFO,
            "SH capacity set: %llu -> %llu bps\n",
            (unsigned long long)s->CapacityBps,
            (unsigned long long)capacity_bps);

        s->CapacityBps = capacity_bps;
        s->CapacityLastUpdateMs = WdnpNowMs();

        /* ★ اگه CAKE وصل شده، bandwidth رو هم آپدیت کن */
        if (s->Cake) {
            UINT64 target_bw = (capacity_bps * (UINT64)s->SafetyMarginPct) / 100ULL;
            WdnpCakeSetBandwidth(s->Cake, target_bw);
        }
    }

    LeaveCriticalSection(&s->Lock);
}

UINT64 WdnpShaperGetCapacityBps(WDNP_SHAPER *s)
{
    UINT64 v;
    if (!s) return 0;
    EnterCriticalSection(&s->Lock);
    v = s->CapacityBps;
    LeaveCriticalSection(&s->Lock);
    return v;
}

/* ============================================================ */
/* SECTION 6: BBR / Congestion signals                          */
/* ============================================================ */

/*
 * WdnpShaperUpdateFromBbr — آپدیت capacity از BBR.
 *
 *   ★ فقط capacity update — هیچ تصمیم per-flow گرفته نمیشه.
 */
VOID WdnpShaperUpdateFromBbr(WDNP_SHAPER *s,
                              const WDNP_FLOW_KEY *key,
                              UINT64 btl_bw_bps,
                              UINT64 rtprop_us)
{
    (VOID)key;
    (VOID)rtprop_us;

    if (!s || btl_bw_bps == 0) return;

    EnterCriticalSection(&s->Lock);
    if (btl_bw_bps > s->CapacityBps) {
        s->CapacityBps = btl_bw_bps;
        s->CapacityLastUpdateMs = WdnpNowMs();
    }
    LeaveCriticalSection(&s->Lock);
}

/*
 * WdnpShaperOnCongestion — forward severity به CAKE.
 *
 *   ★ فقط severity — هیچ per-flow تصمیمی گرفته نمیشه.
 */
VOID WdnpShaperOnCongestion(WDNP_SHAPER *s,
                             const WDNP_FLOW_KEY *key,
                             UINT8 level)
{
    WDNP_CAKE *cake;
    (VOID)key;

    if (!s) return;

    EnterCriticalSection(&s->Lock);
    cake = s->Cake;
    LeaveCriticalSection(&s->Lock);

    if (cake) {
        WdnpCakeSetBufferbloatSeverity(cake, level > 100 ? 100 : level);
    }
}

/* ============================================================ */
/* SECTION 7: Legacy API (deprecated, kept for compat)          */
/* ============================================================ */

/*
 * WdnpShaperRequestSend — legacy token bucket.
 *
 *   ★ همیشه allow — چون شِیپر اصلی CAKE است.
 *   این تابع فقط برای backward compat با core قدیمی است.
 */
BOOL WdnpShaperRequestSend(WDNP_SHAPER *s,
                            const WDNP_FLOW_KEY *key,
                            UINT32 packet_bytes,
                            UINT32 *out_wait_us)
{
    (VOID)s; (VOID)key; (VOID)packet_bytes;
    if (out_wait_us) *out_wait_us = 0;
    return TRUE;
}

UINT32 WdnpShaperComputeDelayUs(WDNP_SHAPER *s,
                                 const WDNP_FLOW_KEY *key,
                                 UINT32 packet_bytes)
{
    (VOID)s; (VOID)key; (VOID)packet_bytes;
    return 0;
}

UINT64 WdnpShaperGetRateBps(WDNP_SHAPER *s, const WDNP_FLOW_KEY *key)
{
    (VOID)s; (VOID)key;
    return 0;
}

/* ============================================================ */
/* SECTION 8: Flow management                                   */
/* ============================================================ */

VOID WdnpShaperRemoveFlow(WDNP_SHAPER *s, const WDNP_FLOW_KEY *key)
{
    WDNP_SHAPER_FLOW *f;

    if (!s || !key) return;

    EnterCriticalSection(&s->Lock);
    f = npsh_find(s, key, FALSE);
    if (f) {
        f->InUse = FALSE;
        if (s->Count > 0) s->Count--;
    }
    LeaveCriticalSection(&s->Lock);
}

UINT32 WdnpShaperCleanupStale(WDNP_SHAPER *s,
                               UINT64 now_ms,
                               UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!s) return 0;

    EnterCriticalSection(&s->Lock);
    for (i = 0; i < WDNP_SHAPER_BUCKETS; i++) {
        WDNP_SHAPER_FLOW *f = &s->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (s->Count > 0) s->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&s->Lock);
    return removed;
}

/* ============================================================ */
/* SECTION 9: Tick                                              */
/* ============================================================ */

VOID WdnpShaperTick(WDNP_SHAPER *s, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT64 cap;
    UINT32 flows;

    if (!s) return;

    /* ★ CAKE tick */
    EnterCriticalSection(&s->Lock);
    if (s->Cake) {
        WdnpCakeTick(s->Cake, now_ms);
    }
    cap   = s->CapacityBps;
    flows = s->Count;
    LeaveCriticalSection(&s->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 10000ULL)
        return;
    last_log_ms = now_ms;

    WdxControlLogAt(CC_LOG_INFO,
        "SH tick: capacity=%llu bps margin=%u%% flows=%u throttled=%lld dropped=%lld cake=%s\n",
        (unsigned long long)cap,
        (unsigned)s->SafetyMarginPct,
        (unsigned)flows,
        (long long)InterlockedCompareExchange64(&s->TotalThrottled, 0, 0),
        (long long)InterlockedCompareExchange64(&s->TotalDropped, 0, 0),
        s->Cake ? "yes" : "no");
}

/* ============================================================ */
/* SECTION 10: JSON                                             */
/* ============================================================ */

char *WdnpShaperStatsJson(WDNP_SHAPER *s)
{
    char *buf;
    SIZE_T cap = 2048;
    int n;
    UINT32 flows;
    UINT64 cap_bps;
    UINT8 margin;

    if (!s) return NULL;

    EnterCriticalSection(&s->Lock);
    flows    = s->Count;
    cap_bps  = s->CapacityBps;
    margin   = s->SafetyMarginPct;
    LeaveCriticalSection(&s->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    /* ★ اگه CAKE وصل شده، stats کامل CAKE رو هم اضافه کن */
    if (s->Cake) {
        char *cake_json = WdnpCakeStatsJson(s->Cake);
        if (cake_json) {
            n = _snprintf_s(buf, cap, _TRUNCATE,
                "{"
                "\"enabled\":%s,"
                "\"capacity_bps\":%llu,"
                "\"safety_margin_pct\":%u,"
                "\"flows_tracked\":%u,"
                "\"total_throttled\":%lld,"
                "\"total_dropped\":%lld,"
                "\"total_rate_changes\":%lld,"
                "\"cake_attached\":true,"
                "\"cake_stats\":%s"
                "}",
                s->Enabled ? "true" : "false",
                (unsigned long long)cap_bps,
                (unsigned)margin,
                (unsigned)flows,
                (long long)InterlockedCompareExchange64(&s->TotalThrottled, 0, 0),
                (long long)InterlockedCompareExchange64(&s->TotalDropped, 0, 0),
                (long long)InterlockedCompareExchange64(&s->TotalRateChanges, 0, 0),
                cake_json);
            HeapFree(GetProcessHeap(), 0, cake_json);
        } else {
            n = _snprintf_s(buf, cap, _TRUNCATE,
                "{"
                "\"enabled\":%s,"
                "\"capacity_bps\":%llu,"
                "\"safety_margin_pct\":%u,"
                "\"flows_tracked\":%u,"
                "\"total_throttled\":%lld,"
                "\"total_dropped\":%lld,"
                "\"total_rate_changes\":%lld,"
                "\"cake_attached\":true"
                "}",
                s->Enabled ? "true" : "false",
                (unsigned long long)cap_bps,
                (unsigned)margin,
                (unsigned)flows,
                (long long)InterlockedCompareExchange64(&s->TotalThrottled, 0, 0),
                (long long)InterlockedCompareExchange64(&s->TotalDropped, 0, 0),
                (long long)InterlockedCompareExchange64(&s->TotalRateChanges, 0, 0));
        }
    } else {
        n = _snprintf_s(buf, cap, _TRUNCATE,
            "{"
            "\"enabled\":%s,"
            "\"capacity_bps\":%llu,"
            "\"safety_margin_pct\":%u,"
            "\"flows_tracked\":%u,"
            "\"total_throttled\":%lld,"
            "\"total_dropped\":%lld,"
            "\"total_rate_changes\":%lld,"
            "\"cake_attached\":false"
            "}",
            s->Enabled ? "true" : "false",
            (unsigned long long)cap_bps,
            (unsigned)margin,
            (unsigned)flows,
            (long long)InterlockedCompareExchange64(&s->TotalThrottled, 0, 0),
            (long long)InterlockedCompareExchange64(&s->TotalDropped, 0, 0),
            (long long)InterlockedCompareExchange64(&s->TotalRateChanges, 0, 0));
    }

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* End of windivert_np_shaper.c                                  */
/* ============================================================ */