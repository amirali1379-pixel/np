/*
 * windivert_np_ack_compress.c
 *
 * ★ TCP ACK Compression Detector — implementation ★
 *
 * الگوریتم:
 *   1. برای هر ACK، arrival time (µs) ثبت می‌شه.
 *   2. interval = now - last_ack_time
 *   3. interval رو در ring push می‌کنیم.
 *   4. اگه interval < BURST_WINDOW_US (200µs) → burst_counter++
 *      وگرنه burst_counter = 0
 *   5. اگه burst_counter >= BURST_THRESHOLD (3) → burst داریم.
 *   6. compression_ratio = mean_interval / min_interval_expected
 *
 * تشخیص:
 *   - اگه mean_interval < min_normal_interval (مثلاً 500µs) و
 *     burst_count بالا → compressed
 *   - اگه burst_max_size >= 3 در چند burst متوالی → compressed
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_ack_compress.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npack_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_ACKC_FLOW *npack_find(WDNP_ACK_COMPRESS *ac,
                                   const WDNP_FLOW_KEY *k,
                                   BOOL create)
{
    UINT32 mask = WDNP_ACKC_BUCKETS - 1;
    UINT32 h    = npack_hash(k, mask);
    UINT32 i;
    WDNP_ACKC_FLOW *free_slot = NULL;
    WDNP_ACKC_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_ACKC_PROBE_LIMIT; i++) {
        WDNP_ACKC_FLOW *f = &ac->Flows[(h + i) & mask];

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
        if (ac->Count > 0) ac->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse     = TRUE;
    free_slot->Key       = *k;
    free_slot->MinIntervalUs = 0xFFFFFFFFu;
    free_slot->LastSeenMs    = WdnpNowMs();
    ac->Count++;
    return free_slot;
}

/* میانگین interval از ring */
static UINT32 npack_compute_mean(const UINT32 *ring, UINT8 count)
{
    UINT8 i;
    UINT64 sum = 0;
    if (count == 0) return 0;
    for (i = 0; i < count; i++) sum += ring[i];
    return (UINT32)(sum / count);
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpAckCompressInit(WDNP_ACK_COMPRESS *ac, WDNP_CONFIG *cfg)
{
    if (!ac || !cfg) return FALSE;

    WdnpZero(ac, sizeof(*ac));
    ac->Cfg = cfg;

    if ((WDNP_ACKC_BUCKETS & (WDNP_ACKC_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&ac->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "ACKC init: buckets=%u ring=%u burst_window=%u us burst_threshold=%u\n",
        (unsigned)WDNP_ACKC_BUCKETS,
        (unsigned)WDNP_ACKC_INTERVAL_RING,
        (unsigned)WDNP_ACKC_BURST_WINDOW_US,
        (unsigned)WDNP_ACKC_BURST_THRESHOLD);

    return TRUE;
}

VOID WdnpAckCompressDestroy(WDNP_ACK_COMPRESS *ac)
{
    if (!ac) return;
    DeleteCriticalSection(&ac->Lock);
}

/* ============================================================ */
/* On ACK                                                        */
/* ============================================================ */

BOOL WdnpAckCompressOnAck(WDNP_ACK_COMPRESS *ac,
                          const WDNP_FLOW_KEY *key,
                          UINT32 ack_number,
                          UINT16 payload_len,
                          UINT64 now_ms)
{
    WDNP_ACKC_FLOW *f;
    UINT64 now_us;
    UINT64 interval_us;
    BOOL in_burst = FALSE;

    if (!ac || !key) return FALSE;
    if (key->Protocol != WDNP_IPPROTO_TCP) return FALSE;

    /* فقط pure ACK (payload=0) */
    if (payload_len != 0) return FALSE;

    (VOID)ack_number;

    now_us = WdnpNowUs();

    EnterCriticalSection(&ac->Lock);

    f = npack_find(ac, key, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&ac->Lock);
        return FALSE;
    }

    f->TotalAcks++;
    InterlockedIncrement64(&ac->TotalAcks);

    /* ---- محاسبه‌ی interval ---- */
    if (f->LastAckUs == 0) {
        /* اولین ACK */
        f->LastAckUs = now_us;
        f->LastSeenMs = now_ms;
        LeaveCriticalSection(&ac->Lock);
        return FALSE;
    }

    interval_us = (now_us > f->LastAckUs) ? (now_us - f->LastAckUs) : 0;

    /* clamp به 100ms تا ring منفجر نشه */
    if (interval_us > 100000ULL) interval_us = 100000ULL;

    /* push به interval ring */
    f->IntervalRing[f->IntervalIdx] = (UINT32)interval_us;
    f->IntervalIdx = (UINT8)((f->IntervalIdx + 1) % WDNP_ACKC_INTERVAL_RING);
    if (f->IntervalCount < WDNP_ACKC_INTERVAL_RING) f->IntervalCount++;
    f->TotalIntervals++;

    /* update min/max */
    if (interval_us > 0 && interval_us < f->MinIntervalUs)
        f->MinIntervalUs = (UINT32)interval_us;
    if (interval_us > f->MaxIntervalUs)
        f->MaxIntervalUs = (UINT32)interval_us;

    /* push arrival time */
    f->AckArrivalUs[f->ArrivalIdx] = now_us;
    f->ArrivalIdx = (UINT8)((f->ArrivalIdx + 1) % WDNP_ACKC_INTERVAL_RING);
    if (f->ArrivalCount < WDNP_ACKC_INTERVAL_RING) f->ArrivalCount++;

    f->LastAckUs = now_us;

    /* ---- burst detection ---- */
    if (interval_us < WDNP_ACKC_BURST_WINDOW_US) {
        f->BurstCounter++;

        if (f->BurstCounter == 1) {
            f->BurstStartUs = now_us;
        }

        if (f->BurstCounter >= WDNP_ACKC_BURST_THRESHOLD) {
            in_burst = TRUE;

            /* burst جدید */
            if (f->BurstCounter == WDNP_ACKC_BURST_THRESHOLD) {
                f->TotalBursts++;
                InterlockedIncrement64(&ac->TotalBursts);
                f->LastBurstMs = now_ms;
            }

            /* بزرگ‌ترین burst */
            if (f->BurstCounter > f->BurstMaxSize) {
                f->BurstMaxSize = f->BurstCounter;
            }

            /* شمارش ACKهای فشرده */
            f->TotalCompressedAcks++;
            InterlockedIncrement64(&ac->TotalCompressedAcks);
        }
    } else {
        /* interval نرمال → reset burst */
        f->BurstCounter = 0;
    }

    /* ---- mean interval ---- */
    f->MeanIntervalUs = npack_compute_mean(f->IntervalRing, f->IntervalCount);

    /* ---- compression ratio ---- */
    if (f->TotalIntervals > 0) {
        double ratio = (double)f->TotalCompressedAcks / (double)f->TotalAcks;
        if (ratio > 1.0) ratio = 1.0;
        f->CompressionRatio = ratio;

        /* آستانه: اگه > 15% ACKها فشرده باشن */
        BOOL was_compressed = f->IsCompressed;
        f->IsCompressed = (ratio > 0.15) && (f->BurstMaxSize >= 4);

        if (f->IsCompressed && !was_compressed) {
            InterlockedIncrement64(&ac->TotalCompressedFlows);
            WdxControlLogAt(CC_LOG_INFO,
                "ACKC compressed: proto=%u sp=%u dp=%u ratio=%.3f "
                "mean_interval=%u us burst_max=%u\n",
                key->Protocol, key->SrcPort, key->DstPort,
                ratio,
                (unsigned)f->MeanIntervalUs,
                (unsigned)f->BurstMaxSize);
        }
    }

    f->LastSeenMs = now_ms;

    LeaveCriticalSection(&ac->Lock);

    if (in_burst) {
        WdxControlLogAt(CC_LOG_TRACE,
            "ACKC burst: proto=%u sp=%u dp=%u counter=%u interval=%u us\n",
            key->Protocol, key->SrcPort, key->DstPort,
            f->BurstCounter, (unsigned)interval_us);
    }

    return in_burst;
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

BOOL WdnpAckCompressIsFlowCompressed(WDNP_ACK_COMPRESS *ac,
                                      const WDNP_FLOW_KEY *key)
{
    WDNP_ACKC_FLOW *f;
    BOOL v = FALSE;

    if (!ac || !key) return FALSE;

    EnterCriticalSection(&ac->Lock);
    f = npack_find(ac, key, /*create=*/FALSE);
    if (f) v = f->IsCompressed;
    LeaveCriticalSection(&ac->Lock);
    return v;
}

BOOL WdnpAckCompressGetFlowStats(WDNP_ACK_COMPRESS *ac,
                                  const WDNP_FLOW_KEY *key,
                                  double *out_compression_ratio,
                                  UINT32 *out_mean_interval_us,
                                  UINT32 *out_max_burst)
{
    WDNP_ACKC_FLOW *f;
    BOOL ok = FALSE;

    if (!ac || !key) return FALSE;

    EnterCriticalSection(&ac->Lock);
    f = npack_find(ac, key, /*create=*/FALSE);
    if (f) {
        if (out_compression_ratio)  *out_compression_ratio  = f->CompressionRatio;
        if (out_mean_interval_us)   *out_mean_interval_us   = f->MeanIntervalUs;
        if (out_max_burst)          *out_max_burst          = f->BurstMaxSize;
        ok = TRUE;
    }
    LeaveCriticalSection(&ac->Lock);
    return ok;
}

double WdnpAckCompressGetGlobalRatio(WDNP_ACK_COMPRESS *ac)
{
    double v;
    if (!ac) return 0.0;
    EnterCriticalSection(&ac->Lock);
    v = ac->GlobalCompressionRatio;
    LeaveCriticalSection(&ac->Lock);
    return v;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpAckCompressRemoveFlow(WDNP_ACK_COMPRESS *ac,
                                const WDNP_FLOW_KEY *key)
{
    WDNP_ACKC_FLOW *f;

    if (!ac || !key) return;

    EnterCriticalSection(&ac->Lock);
    f = npack_find(ac, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (ac->Count > 0) ac->Count--;
    }
    LeaveCriticalSection(&ac->Lock);
}

UINT32 WdnpAckCompressCleanupStale(WDNP_ACK_COMPRESS *ac,
                                    UINT64 now_ms,
                                    UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!ac) return 0;

    EnterCriticalSection(&ac->Lock);
    for (i = 0; i < WDNP_ACKC_BUCKETS; i++) {
        WDNP_ACKC_FLOW *f = &ac->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (ac->Count > 0) ac->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&ac->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpAckCompressStatsJson(WDNP_ACK_COMPRESS *ac)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    double ratio;

    if (!ac) return NULL;

    EnterCriticalSection(&ac->Lock);
    flows = ac->Count;
    ratio = ac->GlobalCompressionRatio;
    LeaveCriticalSection(&ac->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"total_acks\":%lld,"
        "\"total_bursts\":%lld,"
        "\"total_compressed_acks\":%lld,"
        "\"compressed_flows\":%lld,"
        "\"global_compression_ratio\":%.4f"
        "}",
        (unsigned)flows,
        (long long)InterlockedCompareExchange64(&ac->TotalAcks, 0, 0),
        (long long)InterlockedCompareExchange64(&ac->TotalBursts, 0, 0),
        (long long)InterlockedCompareExchange64(&ac->TotalCompressedAcks, 0, 0),
        (long long)InterlockedCompareExchange64(&ac->TotalCompressedFlows, 0, 0),
        ratio);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpAckCompressTick(WDNP_ACK_COMPRESS *ac, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT64 total_acks;
    UINT64 total_compressed;
    double ratio = 0.0;
    UINT32 flows;

    if (!ac) return;

    /* recompute global ratio */
    EnterCriticalSection(&ac->Lock);
    total_acks       = (UINT64)InterlockedCompareExchange64(&ac->TotalAcks, 0, 0);
    total_compressed = (UINT64)InterlockedCompareExchange64(&ac->TotalCompressedAcks, 0, 0);
    flows            = ac->Count;

    if (total_acks > 0) {
        ratio = (double)total_compressed / (double)total_acks;
        if (ratio > 1.0) ratio = 1.0;
        ac->GlobalCompressionRatio = ratio;
    }
    LeaveCriticalSection(&ac->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 10000ULL)
        return;
    last_log_ms = now_ms;

    if (flows > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "ACKC tick: flows=%u ratio=%.3f%% bursts=%lld "
            "compressed_flows=%lld\n",
            (unsigned)flows,
            ratio * 100.0,
            (long long)InterlockedCompareExchange64(&ac->TotalBursts, 0, 0),
            (long long)InterlockedCompareExchange64(&ac->TotalCompressedFlows, 0, 0));
    }
}