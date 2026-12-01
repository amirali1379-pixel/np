/*
 * windivert_np_path_trace.c
 *
 * ★ Path Trace — RX-to-TX Latency Monitor ★
 *
 * هر پکت رو در دو نقطه timestamp می‌کنه:
 *   RX: ابتدای WdnpCoreProcessL3 (وقتی از WinDivert گرفته می‌شه)
 *   TX: انتهای WdnpCoreProcessL3 (قبل از برگشت به caller)
 *
 * تفاوت = تأخیر داخلی Gateway (µs).
 *
 * این با تأخیر شبکه فرق داره — این تأخیر CPU + queue + lock است.
 * اگه این عدد بالا بره، یعنی خود Gateway گلوگاهه.
 *
 * Packet ownership: NONE
 * هیچ پکتی کپی یا نگه‌داری نمی‌شه — فقط timestamp.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_path_trace.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 nppt_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_PT_FLOW *nppt_find(WDNP_PATH_TRACE *pt,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_PT_BUCKETS - 1;
    UINT32 h    = nppt_hash(k, mask);
    UINT32 i;
    WDNP_PT_FLOW *free_slot = NULL;
    WDNP_PT_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_PT_PROBE_LIMIT; i++) {
        WDNP_PT_FLOW *f = &pt->Flows[(h + i) & mask];

        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        /* table full — LRU evict */
        if (!lru) return NULL;
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (pt->Count > 0) pt->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse      = TRUE;
    free_slot->Key        = *k;
    free_slot->MinUs      = 0xFFFFFFFFu;
    free_slot->MaxUs      = 0;
    free_slot->LastSeenMs = WdnpNowMs();
    pt->Count++;
    return free_slot;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpPathTraceInit(WDNP_PATH_TRACE *pt, WDNP_CONFIG *cfg)
{
    if (!pt || !cfg) return FALSE;

    WdnpZero(pt, sizeof(*pt));
    pt->Cfg = cfg;

    if ((WDNP_PT_BUCKETS & (WDNP_PT_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&pt->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "PT init: buckets=%u probe=%u hist_slots=%u\n",
        (unsigned)WDNP_PT_BUCKETS,
        (unsigned)WDNP_PT_PROBE_LIMIT,
        (unsigned)WDNP_PT_HISTOGRAM_SLOTS);

    return TRUE;
}

VOID WdnpPathTraceDestroy(WDNP_PATH_TRACE *pt)
{
    if (!pt) return;
    DeleteCriticalSection(&pt->Lock);
}

/* ============================================================ */
/* Mark RX — فقط timestamp                                    */
/* ============================================================ */

UINT64 WdnpPathTraceMarkRx(WDNP_PATH_TRACE *pt)
{
    /* این تابع بایستی فوق‌العاده سریع باشه — حتی اگه pt==NULL */
    if (!pt) return 0;
    return WdnpNowUs();
}

/* ============================================================ */
/* Mark TX — محاسبه latency + log                            */
/* ============================================================ */

VOID WdnpPathTraceMarkTx(WDNP_PATH_TRACE *pt,
                          UINT64 start_us,
                          const WDNP_FLOW_KEY *key,
                          WDNP_PT_DIRECTION dir)
{
    UINT64  end_us;
    UINT32  delta_us;
    UINT32  hist_slot;
    WDNP_PT_FLOW *f;

    if (!pt || start_us == 0 || !key) return;

    end_us = WdnpNowUs();

    /* اگه زمان برگشته به عقب (باید نادر باشه)، صفر در نظر بگیر */
    if (end_us < start_us) {
        delta_us = 0;
    } else {
        UINT64 d = end_us - start_us;
        /* clamp به 100ms تا histogram منفجر نشه */
        if (d > 100000ULL) d = 100000ULL;
        delta_us = (UINT32)d;
    }

    /* histogram slot: هر slot = 1000µs = 1ms تا slot 63 */
    hist_slot = delta_us / 1000u;
    if (hist_slot >= WDNP_PT_HISTOGRAM_SLOTS)
        hist_slot = WDNP_PT_HISTOGRAM_SLOTS - 1;

    EnterCriticalSection(&pt->Lock);

    /* ---- aggregate global ---- */
    InterlockedIncrement64(&pt->TotalSamples);
    InterlockedAdd64(&pt->TotalSumUs, (LONG64)delta_us);

    pt->GlobalHist[hist_slot]++;

    pt->GlobalLast8[pt->GlobalLast8Idx] = delta_us;
    pt->GlobalLast8Idx = (UINT8)((pt->GlobalLast8Idx + 1) & 7u);
    if (pt->GlobalLast8Count < 8) pt->GlobalLast8Count++;

    /* پکت‌های با تأخیر مشکوک (>50ms) */
    if (delta_us > 50000u) {
        InterlockedIncrement64(&pt->TotalDrops);
    }

    /* ---- per-flow ---- */
    f = nppt_find(pt, key, /*create=*/TRUE);
    if (f) {
        f->Ring[f->RingIdx] = delta_us;
        f->RingIdx = (UINT8)((f->RingIdx + 1) % WDNP_PT_RING_SAMPLES);
        if (f->RingCount < WDNP_PT_RING_SAMPLES) f->RingCount++;

        f->Samples++;
        f->SumUs += delta_us;

        if (delta_us < f->MinUs) f->MinUs = delta_us;
        if (delta_us > f->MaxUs) f->MaxUs = delta_us;

        f->Hist[hist_slot]++;

        if (dir == WDNP_PT_DIR_INBOUND)  f->InboundCount++;
        else                              f->OutboundCount++;

        f->Last8[f->Last8Idx] = delta_us;
        f->Last8Idx = (UINT8)((f->Last8Idx + 1) & 7u);
        if (f->Last8Count < 8) f->Last8Count++;

        f->LastSeenMs = WdnpNowMs();
    }

    LeaveCriticalSection(&pt->Lock);

    /* ---- log فقط در حالت trace یا اگه مشکوک باشه ---- */
    if (delta_us > 50000u) {
        WdxControlLogAt(CC_LOG_INFO,
            "PT SLOW proto=%u %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u "
            "dir=%s latency=%u.%03ums\n",
            key->Protocol,
            (key->SrcIP[0] >> 24) & 0xFF,
            (key->SrcIP[0] >> 16) & 0xFF,
            (key->SrcIP[0] >>  8) & 0xFF,
             key->SrcIP[0]        & 0xFF,
            key->SrcPort,
            (key->DstIP[0] >> 24) & 0xFF,
            (key->DstIP[0] >> 16) & 0xFF,
            (key->DstIP[0] >>  8) & 0xFF,
             key->DstIP[0]        & 0xFF,
            key->DstPort,
            (dir == WDNP_PT_DIR_INBOUND) ? "IN" : "OUT",
            delta_us / 1000u, delta_us % 1000u);
    } else {
        WdxControlLogAt(CC_LOG_TRACE,
            "PT proto=%u sp=%u dp=%u dir=%s latency=%u us\n",
            key->Protocol, key->SrcPort, key->DstPort,
            (dir == WDNP_PT_DIR_INBOUND) ? "IN" : "OUT",
            delta_us);
    }
}

/* ============================================================ */
/* Query per-flow average                                        */
/* ============================================================ */

BOOL WdnpPathTraceGetFlowAvg(WDNP_PATH_TRACE *pt,
                              const WDNP_FLOW_KEY *key,
                              UINT32 *out_avg_us)
{
    WDNP_PT_FLOW *f;
    BOOL ok = FALSE;

    if (!pt || !key) return FALSE;

    EnterCriticalSection(&pt->Lock);
    f = nppt_find(pt, key, FALSE);
    if (f && f->Samples > 0) {
        if (out_avg_us)
            *out_avg_us = (UINT32)(f->SumUs / f->Samples);
        ok = TRUE;
    }
    LeaveCriticalSection(&pt->Lock);
    return ok;
}

/* ============================================================ */
/* Percentiles از histogram سراسری                              */
/* ============================================================ */

static UINT32 nppt_percentile_from_hist(const UINT32 *hist,
                                          UINT64 total,
                                          double pct)
{
    UINT64 target;
    UINT64 accum = 0;
    UINT32 i;

    if (total == 0) return 0;

    target = (UINT64)((double)total * pct);
    if (target == 0) target = 1;

    for (i = 0; i < WDNP_PT_HISTOGRAM_SLOTS; i++) {
        accum += hist[i];
        if (accum >= target) {
            /* slot i یعنی latency در بازه i..i+1 ms → برگردان بالای بازه */
            return (i + 1u) * 1000u;
        }
    }
    return WDNP_PT_HISTOGRAM_SLOTS * 1000u;
}

VOID WdnpPathTraceGetPercentiles(WDNP_PATH_TRACE *pt,
                                  UINT32 *out_p50_us,
                                  UINT32 *out_p95_us,
                                  UINT32 *out_p99_us)
{
    UINT32 local_hist[WDNP_PT_HISTOGRAM_SLOTS];
    UINT64 total;

    if (!pt) return;

    EnterCriticalSection(&pt->Lock);
    WdnpCopy(local_hist, pt->GlobalHist, sizeof(local_hist));
    total = (UINT64)InterlockedCompareExchange64(&pt->TotalSamples, 0, 0);
    LeaveCriticalSection(&pt->Lock);

    if (out_p50_us) *out_p50_us = nppt_percentile_from_hist(local_hist, total, 0.50);
    if (out_p95_us) *out_p95_us = nppt_percentile_from_hist(local_hist, total, 0.95);
    if (out_p99_us) *out_p99_us = nppt_percentile_from_hist(local_hist, total, 0.99);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpPathTraceRemoveFlow(WDNP_PATH_TRACE *pt,
                              const WDNP_FLOW_KEY *key)
{
    WDNP_PT_FLOW *f;

    if (!pt || !key) return;

    EnterCriticalSection(&pt->Lock);
    f = nppt_find(pt, key, FALSE);
    if (f) {
        f->InUse = FALSE;
        if (pt->Count > 0) pt->Count--;
    }
    LeaveCriticalSection(&pt->Lock);
}

UINT32 WdnpPathTraceCleanupStale(WDNP_PATH_TRACE *pt,
                                  UINT64 now_ms,
                                  UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!pt) return 0;

    EnterCriticalSection(&pt->Lock);
    for (i = 0; i < WDNP_PT_BUCKETS; i++) {
        WDNP_PT_FLOW *f = &pt->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (pt->Count > 0) pt->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&pt->Lock);
    return removed;
}

/* ============================================================ */
/* JSON diagnostics                                              */
/* ============================================================ */

char *WdnpPathTraceStatsJson(WDNP_PATH_TRACE *pt)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT64 total;
    UINT64 sum;
    UINT32 p50 = 0, p95 = 0, p99 = 0;
    LONG64 slow;
    UINT32 flows;

    if (!pt) return NULL;

    WdnpPathTraceGetPercentiles(pt, &p50, &p95, &p99);

    EnterCriticalSection(&pt->Lock);
    total = (UINT64)InterlockedCompareExchange64(&pt->TotalSamples, 0, 0);
    sum   = (UINT64)InterlockedCompareExchange64(&pt->TotalSumUs, 0, 0);
    slow  = InterlockedCompareExchange64(&pt->TotalDrops, 0, 0);
    flows = pt->Count;
    LeaveCriticalSection(&pt->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"samples\":%llu,"
        "\"avg_us\":%llu,"
        "\"p50_us\":%u,"
        "\"p95_us\":%u,"
        "\"p99_us\":%u,"
        "\"slow_over_50ms\":%lld,"
        "\"flows_tracked\":%u"
        "}",
        (unsigned long long)total,
        total ? (unsigned long long)(sum / total) : 0ULL,
        (unsigned)p50,
        (unsigned)p95,
        (unsigned)p99,
        (long long)slow,
        (unsigned)flows);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick — periodic dump به log (اگه level کافی باشه)          */
/* ============================================================ */

VOID WdnpPathTraceTick(WDNP_PATH_TRACE *pt, UINT64 now_ms)
{
    static UINT64 last_dump_ms = 0;
    UINT64 total;
    UINT64 sum;
    UINT32 p50 = 0, p95 = 0, p99 = 0;
    LONG64 slow;
    UINT32 flows;
    UINT32 i;
    UINT32 spark[8];
    UINT8  spark_count;
    UINT8  spark_idx;
    char   spark_str[128];
    SIZE_T spark_off = 0;

    if (!pt) return;

    /* هر 5 ثانیه یک خلاصه در log */
    if (last_dump_ms != 0 && (now_ms - last_dump_ms) < 5000ULL)
        return;
    last_dump_ms = now_ms;

    WdnpPathTraceGetPercentiles(pt, &p50, &p95, &p99);

    EnterCriticalSection(&pt->Lock);
    total = (UINT64)InterlockedCompareExchange64(&pt->TotalSamples, 0, 0);
    sum   = (UINT64)InterlockedCompareExchange64(&pt->TotalSumUs, 0, 0);
    slow  = InterlockedCompareExchange64(&pt->TotalDrops, 0, 0);
    flows = pt->Count;

    WdnpCopy(spark, pt->GlobalLast8, sizeof(spark));
    spark_count = pt->GlobalLast8Count;
    spark_idx   = pt->GlobalLast8Idx;
    LeaveCriticalSection(&pt->Lock);

    /* ساخت sparkline: نمونه‌های آخر به ترتیب زمان (قدیم → جدید) */
    spark_str[0] = '\0';
    if (spark_count > 0) {
        UINT8 start = (UINT8)((spark_idx + 8 - spark_count) & 7u);
        for (i = 0; i < spark_count && spark_off < sizeof(spark_str) - 16; i++) {
            UINT8 idx = (UINT8)((start + i) & 7u);
            int written = _snprintf_s(spark_str + spark_off,
                                       sizeof(spark_str) - spark_off,
                                       _TRUNCATE,
                                       "%u%s",
                                       (unsigned)(spark[idx] / 1000u),
                                       (i + 1 < spark_count) ? "," : "");
            if (written < 0) break;
            spark_off += (SIZE_T)written;
        }
    } else {
        _snprintf_s(spark_str, sizeof(spark_str), _TRUNCATE, "-");
    }

    if (total == 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "PT tick: no samples yet (flows=%u)\n",
            (unsigned)flows);
        return;
    }

    WdxControlLogAt(CC_LOG_INFO,
        "PT tick: samples=%llu avg=%llu us p50=%u us p95=%u us p99=%u us "
        "slow>50ms=%lld flows=%u last8_ms=[%s]\n",
        (unsigned long long)total,
        (unsigned long long)(sum / total),
        (unsigned)p50,
        (unsigned)p95,
        (unsigned)p99,
        (long long)slow,
        (unsigned)flows,
        spark_str);
}