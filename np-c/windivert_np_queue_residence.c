/*
 * windivert_np_queue_residence.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_queue_residence.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npqr_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_QR_FLOW *npqr_find(WDNP_QUEUE_RESIDENCE *qr,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_QR_BUCKETS - 1;
    UINT32 h    = npqr_hash(k, mask);
    UINT32 i;
    WDNP_QR_FLOW *free_slot = NULL;
    WDNP_QR_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_QR_PROBE_LIMIT; i++) {
        WDNP_QR_FLOW *f = &qr->Flows[(h + i) & mask];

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
        if (qr->Count > 0) qr->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse      = TRUE;
    free_slot->Key        = *k;
    free_slot->MinUs      = 0xFFFFFFFFu;
    free_slot->MaxUs      = 0;
    free_slot->LastSeenMs = WdnpNowMs();
    qr->Count++;
    return free_slot;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpQueueResidenceInit(WDNP_QUEUE_RESIDENCE *qr, WDNP_CONFIG *cfg)
{
    if (!qr || !cfg) return FALSE;

    WdnpZero(qr, sizeof(*qr));
    qr->Cfg = cfg;

    if ((WDNP_QR_BUCKETS & (WDNP_QR_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&qr->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "QR init: buckets=%u pending=%u hist_slots=%u\n",
        (unsigned)WDNP_QR_BUCKETS,
        (unsigned)WDNP_QR_MAX_PENDING,
        (unsigned)WDNP_QR_HIST_SLOTS);

    return TRUE;
}

VOID WdnpQueueResidenceDestroy(WDNP_QUEUE_RESIDENCE *qr)
{
    if (!qr) return;
    DeleteCriticalSection(&qr->Lock);
}

/* ============================================================ */
/* On Enqueue                                                    */
/* ============================================================ */

VOID WdnpQueueResidenceOnEnqueue(WDNP_QUEUE_RESIDENCE *qr,
                                  const WDNP_FLOW_KEY *key)
{
    WDNP_QR_FLOW *f;
    UINT64 now_us;

    if (!qr || !key) return;

    now_us = WdnpNowUs();

    EnterCriticalSection(&qr->Lock);

    f = npqr_find(qr, key, /*create=*/TRUE);
    if (f) {
        if (f->Count >= WDNP_QR_MAX_PENDING) {
            /* ring full — قدیمی‌ترین دور انداخته می‌شه */
            f->Head = (UINT16)((f->Head + 1) % WDNP_QR_MAX_PENDING);
            f->Count--;
            InterlockedIncrement64(&qr->TotalOverflow);
        }
        {
            UINT16 idx = (UINT16)((f->Head + f->Count) % WDNP_QR_MAX_PENDING);
            f->EnqueueUs[idx] = now_us;
            f->Count++;
        }
        f->LastSeenMs = WdnpNowMs();
    }

    LeaveCriticalSection(&qr->Lock);

    WdxControlLogAt(CC_LOG_TRACE,
        "QR ENQ proto=%u sp=%u dp=%u pending=%u\n",
        key->Protocol, key->SrcPort, key->DstPort,
        f ? (unsigned)f->Count : 0u);
}

/* ============================================================ */
/* On Dequeue                                                    */
/* ============================================================ */

VOID WdnpQueueResidenceOnDequeue(WDNP_QUEUE_RESIDENCE *qr,
                                  const WDNP_FLOW_KEY *key)
{
    WDNP_QR_FLOW *f;
    UINT64 now_us;
    UINT64 start_us;
    UINT32 delta_us;
    UINT32 hist_slot;

    if (!qr || !key) return;

    now_us = WdnpNowUs();

    EnterCriticalSection(&qr->Lock);

    f = npqr_find(qr, key, /*create=*/FALSE);
    if (!f || f->Count == 0) {
        LeaveCriticalSection(&qr->Lock);
        return;
    }

    /* pop از head */
    start_us = f->EnqueueUs[f->Head];
    f->Head = (UINT16)((f->Head + 1) % WDNP_QR_MAX_PENDING);
    f->Count--;

    /* محاسبه delta */
    if (now_us < start_us) {
        delta_us = 0;
    } else {
        UINT64 d = now_us - start_us;
        if (d > 100000ULL) d = 100000ULL;   /* clamp 100ms */
        delta_us = (UINT32)d;
    }

    hist_slot = delta_us / 1000u;
    if (hist_slot >= WDNP_QR_HIST_SLOTS)
        hist_slot = WDNP_QR_HIST_SLOTS - 1;

    /* per-flow stats */
    f->Ring[f->RingIdx] = delta_us;
    f->RingIdx = (UINT8)((f->RingIdx + 1) % WDNP_QR_RING_SAMPLES);
    if (f->RingCount < WDNP_QR_RING_SAMPLES) f->RingCount++;

    f->Samples++;
    f->SumUs += delta_us;
    if (delta_us < f->MinUs) f->MinUs = delta_us;
    if (delta_us > f->MaxUs) f->MaxUs = delta_us;
    f->Hist[hist_slot]++;
    f->LastSeenMs = WdnpNowMs();

    /* global */
    InterlockedIncrement64(&qr->TotalSamples);
    InterlockedAdd64(&qr->TotalSumUs, (LONG64)delta_us);
    qr->GlobalHist[hist_slot]++;
    if (delta_us > 20000u) {
        InterlockedIncrement64(&qr->TotalSlow);
    }

    LeaveCriticalSection(&qr->Lock);

    if (delta_us > 20000u) {
        WdxControlLogAt(CC_LOG_INFO,
            "QR SLOW proto=%u sp=%u dp=%u residence=%u.%03ums\n",
            key->Protocol, key->SrcPort, key->DstPort,
            delta_us / 1000u, delta_us % 1000u);
    } else {
        WdxControlLogAt(CC_LOG_TRACE,
            "QR DEQ proto=%u sp=%u dp=%u residence=%u us\n",
            key->Protocol, key->SrcPort, key->DstPort,
            delta_us);
    }
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

BOOL WdnpQueueResidenceGetFlowAvg(WDNP_QUEUE_RESIDENCE *qr,
                                   const WDNP_FLOW_KEY *key,
                                   UINT32 *out_avg_us)
{
    WDNP_QR_FLOW *f;
    BOOL ok = FALSE;

    if (!qr || !key) return FALSE;

    EnterCriticalSection(&qr->Lock);
    f = npqr_find(qr, key, FALSE);
    if (f && f->Samples > 0) {
        if (out_avg_us)
            *out_avg_us = (UINT32)(f->SumUs / f->Samples);
        ok = TRUE;
    }
    LeaveCriticalSection(&qr->Lock);
    return ok;
}

static UINT32 npqr_percentile(const UINT32 *hist, UINT64 total, double pct)
{
    UINT64 target;
    UINT64 accum = 0;
    UINT32 i;

    if (total == 0) return 0;
    target = (UINT64)((double)total * pct);
    if (target == 0) target = 1;

    for (i = 0; i < WDNP_QR_HIST_SLOTS; i++) {
        accum += hist[i];
        if (accum >= target) return (i + 1u) * 1000u;
    }
    return WDNP_QR_HIST_SLOTS * 1000u;
}

VOID WdnpQueueResidenceGetPercentiles(WDNP_QUEUE_RESIDENCE *qr,
                                       UINT32 *out_p50_us,
                                       UINT32 *out_p95_us,
                                       UINT32 *out_p99_us)
{
    UINT32 local_hist[WDNP_QR_HIST_SLOTS];
    UINT64 total;

    if (!qr) return;

    EnterCriticalSection(&qr->Lock);
    WdnpCopy(local_hist, qr->GlobalHist, sizeof(local_hist));
    total = (UINT64)InterlockedCompareExchange64(&qr->TotalSamples, 0, 0);
    LeaveCriticalSection(&qr->Lock);

    if (out_p50_us) *out_p50_us = npqr_percentile(local_hist, total, 0.50);
    if (out_p95_us) *out_p95_us = npqr_percentile(local_hist, total, 0.95);
    if (out_p99_us) *out_p99_us = npqr_percentile(local_hist, total, 0.99);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpQueueResidenceRemoveFlow(WDNP_QUEUE_RESIDENCE *qr,
                                   const WDNP_FLOW_KEY *key)
{
    WDNP_QR_FLOW *f;

    if (!qr || !key) return;

    EnterCriticalSection(&qr->Lock);
    f = npqr_find(qr, key, FALSE);
    if (f) {
        f->InUse = FALSE;
        if (qr->Count > 0) qr->Count--;
    }
    LeaveCriticalSection(&qr->Lock);
}

UINT32 WdnpQueueResidenceCleanupStale(WDNP_QUEUE_RESIDENCE *qr,
                                       UINT64 now_ms,
                                       UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!qr) return 0;

    EnterCriticalSection(&qr->Lock);
    for (i = 0; i < WDNP_QR_BUCKETS; i++) {
        WDNP_QR_FLOW *f = &qr->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (qr->Count > 0) qr->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&qr->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpQueueResidenceStatsJson(WDNP_QUEUE_RESIDENCE *qr)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT64 total, sum;
    UINT32 p50 = 0, p95 = 0, p99 = 0;
    LONG64 slow, overflow;
    UINT32 flows;

    if (!qr) return NULL;

    WdnpQueueResidenceGetPercentiles(qr, &p50, &p95, &p99);

    EnterCriticalSection(&qr->Lock);
    total    = (UINT64)InterlockedCompareExchange64(&qr->TotalSamples, 0, 0);
    sum      = (UINT64)InterlockedCompareExchange64(&qr->TotalSumUs, 0, 0);
    slow     = InterlockedCompareExchange64(&qr->TotalSlow, 0, 0);
    overflow = InterlockedCompareExchange64(&qr->TotalOverflow, 0, 0);
    flows    = qr->Count;
    LeaveCriticalSection(&qr->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"samples\":%llu,"
        "\"avg_us\":%llu,"
        "\"p50_us\":%u,"
        "\"p95_us\":%u,"
        "\"p99_us\":%u,"
        "\"slow_over_20ms\":%lld,"
        "\"ring_overflow\":%lld,"
        "\"flows_tracked\":%u"
        "}",
        (unsigned long long)total,
        total ? (unsigned long long)(sum / total) : 0ULL,
        (unsigned)p50, (unsigned)p95, (unsigned)p99,
        (long long)slow, (long long)overflow,
        (unsigned)flows);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpQueueResidenceTick(WDNP_QUEUE_RESIDENCE *qr, UINT64 now_ms)
{
    static UINT64 last_dump_ms = 0;
    UINT64 total, sum;
    UINT32 p50 = 0, p95 = 0, p99 = 0;
    LONG64 slow, overflow;
    UINT32 flows;

    if (!qr) return;

    if (last_dump_ms != 0 && (now_ms - last_dump_ms) < 5000ULL)
        return;
    last_dump_ms = now_ms;

    WdnpQueueResidenceGetPercentiles(qr, &p50, &p95, &p99);

    EnterCriticalSection(&qr->Lock);
    total    = (UINT64)InterlockedCompareExchange64(&qr->TotalSamples, 0, 0);
    sum      = (UINT64)InterlockedCompareExchange64(&qr->TotalSumUs, 0, 0);
    slow     = InterlockedCompareExchange64(&qr->TotalSlow, 0, 0);
    overflow = InterlockedCompareExchange64(&qr->TotalOverflow, 0, 0);
    flows    = qr->Count;
    LeaveCriticalSection(&qr->Lock);

    if (total == 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "QR tick: no samples yet (flows=%u)\n",
            (unsigned)flows);
        return;
    }

    WdxControlLogAt(CC_LOG_INFO,
        "QR tick: samples=%llu avg=%llu us p50=%u us p95=%u us p99=%u us "
        "slow>20ms=%lld overflow=%lld flows=%u\n",
        (unsigned long long)total,
        (unsigned long long)(sum / total),
        (unsigned)p50, (unsigned)p95, (unsigned)p99,
        (long long)slow, (long long)overflow,
        (unsigned)flows);
}