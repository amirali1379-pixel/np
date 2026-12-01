/*
 * windivert_np_fairness.c
 *
 * ★ Flow Fairness Controller — implementation ★
 *
 * الگوریتم:
 *   1. هر flow وزنش از کلاسش میاد.
 *   2. هر ثانیه (WindowStartMs)، rate محاسبه می‌شه:
 *        rate_pps = packets_this_window
 *        rate_bps = bytes_this_window
 *   3. سهم (quota) هر flow:
 *        quota = capacity × weight / total_weight
 *   4. fairness_score = rate / quota
 *   5. تصمیم:
 *        score > 1.5   → THROTTLE
 *        score < 0.3 (و کلاس gaming) و quota بالا → BOOST
 *        وگرنه ALLOW
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_fairness.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npfa_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static UINT32 npfa_class_weight(WDNP_FAIR_CLASS cls)
{
    switch (cls) {
    case WDNP_FAIR_CLASS_REALTIME: return 12;
    case WDNP_FAIR_CLASS_GAMING:   return 8;
    case WDNP_FAIR_CLASS_VOICE:    return 6;
    case WDNP_FAIR_CLASS_VPN:      return 4;
    case WDNP_FAIR_CLASS_BROWSER:  return 3;
    case WDNP_FAIR_CLASS_STREAM:   return 2;
    case WDNP_FAIR_CLASS_UNKNOWN:  return 2;
    case WDNP_FAIR_CLASS_BULK:     return 1;
    default:                       return 2;
    }
}

static const char *npfa_class_name(WDNP_FAIR_CLASS c)
{
    switch (c) {
    case WDNP_FAIR_CLASS_BULK:     return "bulk";
    case WDNP_FAIR_CLASS_STREAM:   return "stream";
    case WDNP_FAIR_CLASS_BROWSER:  return "browser";
    case WDNP_FAIR_CLASS_VPN:      return "vpn";
    case WDNP_FAIR_CLASS_VOICE:    return "voice";
    case WDNP_FAIR_CLASS_GAMING:   return "gaming";
    case WDNP_FAIR_CLASS_REALTIME: return "realtime";
    default:                       return "unknown";
    }
}

static WDNP_FAIR_FLOW *npfa_find(WDNP_FAIRNESS *fn,
                                  const WDNP_FLOW_KEY *k,
                                  BOOL create)
{
    UINT32 mask = WDNP_FAIR_BUCKETS - 1;
    UINT32 h    = npfa_hash(k, mask);
    UINT32 i;
    WDNP_FAIR_FLOW *free_slot = NULL;
    WDNP_FAIR_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_FAIR_PROBE_LIMIT; i++) {
        WDNP_FAIR_FLOW *f = &fn->Flows[(h + i) & mask];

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
        if (fn->Count > 0) fn->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse       = TRUE;
    free_slot->Key         = *k;
    free_slot->Class       = WDNP_FAIR_CLASS_UNKNOWN;
    free_slot->Weight      = npfa_class_weight(WDNP_FAIR_CLASS_UNKNOWN);
    free_slot->WindowStartMs = WdnpNowMs();
    free_slot->LastSeenMs    = free_slot->WindowStartMs;
    fn->Count++;
    return free_slot;
}

/* آپدیت مجموع وزن‌ها */
static VOID npfa_recalc_total_weight(WDNP_FAIRNESS *fn)
{
    UINT32 i;
    UINT64 total = 0;

    for (i = 0; i < WDNP_FAIR_BUCKETS; i++) {
        WDNP_FAIR_FLOW *f = &fn->Flows[i];
        if (!f->InUse) continue;
        total += f->Weight;
    }
    fn->TotalWeight = total;
}

/* محاسبه‌ی quota per flow */
static VOID npfa_recalc_quotas(WDNP_FAIRNESS *fn)
{
    UINT32 i;
    UINT64 total_w = fn->TotalWeight;
    UINT64 cap_pps = fn->TotalCapacityPps;
    UINT64 cap_bps = fn->TotalCapacityBps;

    if (total_w == 0) return;

    for (i = 0; i < WDNP_FAIR_BUCKETS; i++) {
        WDNP_FAIR_FLOW *f = &fn->Flows[i];
        if (!f->InUse) continue;

        f->QuotaPps = (cap_pps * f->Weight) / total_w;
        f->QuotaBps = (cap_bps * f->Weight) / total_w;

        /* حداقل quota */
        if (f->QuotaPps < 10) f->QuotaPps = 10;
        if (f->QuotaBps < 10000) f->QuotaBps = 10000;
    }
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpFairnessInit(WDNP_FAIRNESS *fn, WDNP_CONFIG *cfg)
{
    if (!fn || !cfg) return FALSE;

    WdnpZero(fn, sizeof(*fn));
    fn->Cfg = cfg;

    if ((WDNP_FAIR_BUCKETS & (WDNP_FAIR_BUCKETS - 1)) != 0)
        return FALSE;

    /* ظرفیت پیش‌فرض — بعداً از Shaper/Bbr آپدیت می‌شه */
    fn->TotalCapacityPps = 100000;         /* 100k pps */
    fn->TotalCapacityBps = 125000000ULL;   /* 1 Gbps */
    fn->CapacityLastUpdateMs = WdnpNowMs();

    fn->TotalWeight = 1;

    fn->ThrottleThresholdPct = 150;
    fn->BoostThresholdPct    = 30;
    fn->StarvationMs         = 2000;

    InitializeCriticalSection(&fn->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "FAIR init: buckets=%u throttle=%u%% boost=%u%% starvation=%ums\n",
        (unsigned)WDNP_FAIR_BUCKETS,
        (unsigned)fn->ThrottleThresholdPct,
        (unsigned)fn->BoostThresholdPct,
        (unsigned)fn->StarvationMs);

    return TRUE;
}

VOID WdnpFairnessDestroy(WDNP_FAIRNESS *fn)
{
    if (!fn) return;
    DeleteCriticalSection(&fn->Lock);
}

/* ============================================================ */
/* Set Capacity                                                  */
/* ============================================================ */

VOID WdnpFairnessSetCapacity(WDNP_FAIRNESS *fn,
                              UINT64 capacity_pps,
                              UINT64 capacity_bps)
{
    if (!fn) return;

    EnterCriticalSection(&fn->Lock);
    if (capacity_pps > 0) fn->TotalCapacityPps = capacity_pps;
    if (capacity_bps > 0) fn->TotalCapacityBps = capacity_bps;
    fn->CapacityLastUpdateMs = WdnpNowMs();
    npfa_recalc_quotas(fn);
    LeaveCriticalSection(&fn->Lock);
}

/* ============================================================ */
/* On Packet                                                     */
/* ============================================================ */

VOID WdnpFairnessOnPacket(WDNP_FAIRNESS *fn,
                           const WDNP_FLOW_KEY *key,
                           UINT32 packet_len,
                           WDNP_FAIR_CLASS cls_hint)
{
    WDNP_FAIR_FLOW *f;
    UINT64 now_ms;

    if (!fn || !key) return;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&fn->Lock);

    f = npfa_find(fn, key, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&fn->Lock);
        return;
    }

    /* اگه کلاس بالاتر از فعلی، آپدیت کن */
    if (cls_hint > f->Class) {
        f->Class  = cls_hint;
        f->Weight = npfa_class_weight(cls_hint);
        npfa_recalc_total_weight(fn);
        npfa_recalc_quotas(fn);
    }

    /* window reset */
    if ((now_ms - f->WindowStartMs) >= WDNP_FAIR_RATE_WINDOW_MS) {
        /* نرخ window قبلی رو به ring push کن */
        UINT32 rate_pps = (UINT32)f->PacketsThisWindow;
        f->RateRing[f->RateIdx] = rate_pps;
        f->RateIdx = (UINT8)((f->RateIdx + 1) % WDNP_FAIR_HISTORY);
        if (f->RateCount < WDNP_FAIR_HISTORY) f->RateCount++;

        /* reset window */
        f->WindowStartMs    = now_ms;
        f->PacketsThisWindow = 0;
        f->BytesThisWindow   = 0;
    }

    f->PacketsThisWindow++;
    f->BytesThisWindow += packet_len;
    f->TotalPackets++;
    f->TotalBytes += packet_len;
    f->LastSeenMs = now_ms;

    LeaveCriticalSection(&fn->Lock);
}

/* ============================================================ */
/* Evaluate                                                      */
/* ============================================================ */

WDNP_FAIR_DECISION WdnpFairnessEvaluate(WDNP_FAIRNESS *fn,
                                         const WDNP_FLOW_KEY *key,
                                         UINT64 now_ms)
{
    WDNP_FAIR_FLOW *f;
    WDNP_FAIR_DECISION dec = WDNP_FAIR_ALLOW;
    UINT32 current_pps;
    double score;

    if (!fn || !key) return WDNP_FAIR_ALLOW;

    EnterCriticalSection(&fn->Lock);

    f = npfa_find(fn, key, /*create=*/FALSE);
    if (!f) {
        LeaveCriticalSection(&fn->Lock);
        return WDNP_FAIR_ALLOW;
    }

    /* نرخ فعلی از window در جریان */
    current_pps = (UINT32)f->PacketsThisWindow;

    /* اگه quota صفره، اجازه بده */
    if (f->QuotaPps == 0) {
        LeaveCriticalSection(&fn->Lock);
        return WDNP_FAIR_ALLOW;
    }

    /* fairness score */
    score = (double)current_pps / (double)f->QuotaPps;
    f->FairnessScore = score;

    /* ---- تصمیم ---- */
    UINT32 throttle_th = fn->ThrottleThresholdPct;
    UINT32 boost_th    = fn->BoostThresholdPct;

    if (score > ((double)throttle_th / 100.0)) {
        /* داره بیش‌ازحد می‌گیره */
        dec = WDNP_FAIR_THROTTLE;
        f->ThrottleCount++;
        f->TotalThrottled++;
        f->LastThrottleMs = now_ms;
        InterlockedIncrement64(&fn->TotalThrottled);
    } else if ((f->Class == WDNP_FAIR_CLASS_GAMING ||
                f->Class == WDNP_FAIR_CLASS_REALTIME) &&
               score < ((double)boost_th / 100.0) &&
               (now_ms - f->LastBoostMs) > fn->StarvationMs) {
        /* gaming داره starve می‌شه */
        dec = WDNP_FAIR_BOOST;
        f->BoostCount++;
        f->TotalBoosted++;
        f->LastBoostMs = now_ms;
        InterlockedIncrement64(&fn->TotalBoosted);
        InterlockedIncrement64(&fn->TotalStarvationEvents);

        WdxControlLogAt(CC_LOG_INFO,
            "FAIR starve detected: class=%s score=%.2f pps=%u quota=%llu\n",
            npfa_class_name(f->Class),
            score,
            (unsigned)current_pps,
            (unsigned long long)f->QuotaPps);
    } else {
        dec = WDNP_FAIR_ALLOW;
    }

    f->LastSeenMs = now_ms;

    LeaveCriticalSection(&fn->Lock);
    return dec;
}

/* ============================================================ */
/* Set/Get Class                                                 */
/* ============================================================ */

VOID WdnpFairnessSetClass(WDNP_FAIRNESS *fn,
                           const WDNP_FLOW_KEY *key,
                           WDNP_FAIR_CLASS cls)
{
    WDNP_FAIR_FLOW *f;

    if (!fn || !key) return;

    EnterCriticalSection(&fn->Lock);
    f = npfa_find(fn, key, /*create=*/TRUE);
    if (f && cls != f->Class) {
        f->Class  = cls;
        f->Weight = npfa_class_weight(cls);
        npfa_recalc_total_weight(fn);
        npfa_recalc_quotas(fn);
    }
    LeaveCriticalSection(&fn->Lock);
}

WDNP_FAIR_CLASS WdnpFairnessGetClass(WDNP_FAIRNESS *fn,
                                      const WDNP_FLOW_KEY *key)
{
    WDNP_FAIR_FLOW *f;
    WDNP_FAIR_CLASS c = WDNP_FAIR_CLASS_UNKNOWN;

    if (!fn || !key) return c;

    EnterCriticalSection(&fn->Lock);
    f = npfa_find(fn, key, /*create=*/FALSE);
    if (f) c = f->Class;
    LeaveCriticalSection(&fn->Lock);
    return c;
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

UINT64 WdnpFairnessGetFlowRate(WDNP_FAIRNESS *fn,
                                const WDNP_FLOW_KEY *key)
{
    WDNP_FAIR_FLOW *f;
    UINT64 rate = 0;

    if (!fn || !key) return 0;

    EnterCriticalSection(&fn->Lock);
    f = npfa_find(fn, key, /*create=*/FALSE);
    if (f) rate = f->PacketsThisWindow;
    LeaveCriticalSection(&fn->Lock);
    return rate;
}

double WdnpFairnessGetFlowFairnessScore(WDNP_FAIRNESS *fn,
                                         const WDNP_FLOW_KEY *key)
{
    WDNP_FAIR_FLOW *f;
    double v = 0.0;

    if (!fn || !key) return 0.0;

    EnterCriticalSection(&fn->Lock);
    f = npfa_find(fn, key, /*create=*/FALSE);
    if (f) v = f->FairnessScore;
    LeaveCriticalSection(&fn->Lock);
    return v;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpFairnessRemoveFlow(WDNP_FAIRNESS *fn, const WDNP_FLOW_KEY *key)
{
    WDNP_FAIR_FLOW *f;

    if (!fn || !key) return;

    EnterCriticalSection(&fn->Lock);
    f = npfa_find(fn, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (fn->Count > 0) fn->Count--;
        npfa_recalc_total_weight(fn);
        npfa_recalc_quotas(fn);
    }
    LeaveCriticalSection(&fn->Lock);
}

UINT32 WdnpFairnessCleanupStale(WDNP_FAIRNESS *fn,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;
    BOOL need_recalc = FALSE;

    if (!fn) return 0;

    EnterCriticalSection(&fn->Lock);
    for (i = 0; i < WDNP_FAIR_BUCKETS; i++) {
        WDNP_FAIR_FLOW *f = &fn->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (fn->Count > 0) fn->Count--;
            removed++;
            need_recalc = TRUE;
        }
    }

    if (need_recalc) {
        npfa_recalc_total_weight(fn);
        npfa_recalc_quotas(fn);
    }
    LeaveCriticalSection(&fn->Lock);
    return removed;
}

/* ============================================================ */
/* ★★ Phase 3 — Query for Shaper chain                          */
/* ============================================================ */

UINT64 WdnpFairnessGetStarvationEvents(WDNP_FAIRNESS *fn)
{
    if (!fn) return 0;
    return (UINT64)InterlockedCompareExchange64(
        &fn->TotalStarvationEvents, 0, 0);
}

UINT64 WdnpFairnessGetThrottledCount(WDNP_FAIRNESS *fn)
{
    if (!fn) return 0;
    return (UINT64)InterlockedCompareExchange64(
        &fn->TotalThrottled, 0, 0);
}

UINT64 WdnpFairnessGetBoostedCount(WDNP_FAIRNESS *fn)
{
    if (!fn) return 0;
    return (UINT64)InterlockedCompareExchange64(
        &fn->TotalBoosted, 0, 0);
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpFairnessStatsJson(WDNP_FAIRNESS *fn)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    UINT64 total_w;
    UINT64 cap_pps, cap_bps;

    if (!fn) return NULL;

    EnterCriticalSection(&fn->Lock);
    flows    = fn->Count;
    total_w  = fn->TotalWeight;
    cap_pps  = fn->TotalCapacityPps;
    cap_bps  = fn->TotalCapacityBps;
    LeaveCriticalSection(&fn->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"total_weight\":%llu,"
        "\"capacity_pps\":%llu,"
        "\"capacity_bps\":%llu,"
        "\"total_throttled\":%lld,"
        "\"total_boosted\":%lld,"
        "\"starvation_events\":%lld,"
        "\"throttle_threshold_pct\":%u,"
        "\"boost_threshold_pct\":%u"
        "}",
        (unsigned)flows,
        (unsigned long long)total_w,
        (unsigned long long)cap_pps,
        (unsigned long long)cap_bps,
        (long long)InterlockedCompareExchange64(&fn->TotalThrottled, 0, 0),
        (long long)InterlockedCompareExchange64(&fn->TotalBoosted, 0, 0),
        (long long)InterlockedCompareExchange64(&fn->TotalStarvationEvents, 0, 0),
        (unsigned)fn->ThrottleThresholdPct,
        (unsigned)fn->BoostThresholdPct);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpFairnessTick(WDNP_FAIRNESS *fn, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    static UINT64 last_recalc_ms = 0;
    UINT32 i;
    UINT32 flows;
    BOOL recalc_needed = FALSE;

    if (!fn) return;

    /* recalc quotas هر 1s */
    if (last_recalc_ms == 0 ||
        (now_ms - last_recalc_ms) >= 1000ULL) {
        last_recalc_ms = now_ms;
        recalc_needed = TRUE;
    }

    EnterCriticalSection(&fn->Lock);

    /* window reset برای flowهایی که duration گذشته */
    for (i = 0; i < WDNP_FAIR_BUCKETS; i++) {
        WDNP_FAIR_FLOW *f = &fn->Flows[i];
        if (!f->InUse) continue;

        if ((now_ms - f->WindowStartMs) >= WDNP_FAIR_RATE_WINDOW_MS) {
            UINT32 rate_pps = (UINT32)f->PacketsThisWindow;
            f->RateRing[f->RateIdx] = rate_pps;
            f->RateIdx = (UINT8)((f->RateIdx + 1) % WDNP_FAIR_HISTORY);
            if (f->RateCount < WDNP_FAIR_HISTORY) f->RateCount++;

            f->WindowStartMs     = now_ms;
            f->PacketsThisWindow = 0;
            f->BytesThisWindow   = 0;
        }
    }

    if (recalc_needed) {
        npfa_recalc_total_weight(fn);
        npfa_recalc_quotas(fn);
    }

    flows = fn->Count;
    LeaveCriticalSection(&fn->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 15000ULL)
        return;
    last_log_ms = now_ms;

    if (flows > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "FAIR tick: flows=%u weight=%llu throttled=%lld boosted=%lld "
            "starvation=%lld\n",
            (unsigned)flows,
            (unsigned long long)fn->TotalWeight,
            (long long)InterlockedCompareExchange64(&fn->TotalThrottled, 0, 0),
            (long long)InterlockedCompareExchange64(&fn->TotalBoosted, 0, 0),
            (long long)InterlockedCompareExchange64(&fn->TotalStarvationEvents, 0, 0));
    }
}