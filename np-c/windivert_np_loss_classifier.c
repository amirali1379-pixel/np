/*
 * windivert_np_loss_classifier.c
 *
 * ★ Burst Loss Classifier — implementation ★
 *
 * الگوریتم:
 *   1. هر پکت با seq میاد:
 *        gap = seq - expected_seq
 *        اگه gap > 0:
 *          - این یک loss event هست
 *          - اگه current_gap_length > 0 → ادامه‌ی burst قبلی
 *            وگرنه → شروع gap جدید
 *          - current_gap_length += gap
 *        اگه gap == 0 → normal
 *        اگه gap < 0 → duplicate/retransmit → ignore
 *
 *   2. وقتی یه پکت نرمال اومد بعد از gap:
 *      - gap تموم شد
 *      - push gap_length به burst history
 *      - push فاصله‌ی از gap قبلی به gap history
 *
 *   3. classification بر اساس:
 *        - avg_burst < BURST_THRESHOLD و gap_stddev بالا → RANDOM
 *        - avg_burst >= BURST_THRESHOLD → BURST
 *        - gap_stddev کم → PERIODIC
 *        - timeout flag اخیر → TIMEOUT
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_loss_classifier.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 nplc_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_LC_FLOW *nplc_find(WDNP_LOSS_CLASSIFIER *lc,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_LC_BUCKETS - 1;
    UINT32 h    = nplc_hash(k, mask);
    UINT32 i;
    WDNP_LC_FLOW *free_slot = NULL;
    WDNP_LC_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_LC_PROBE_LIMIT; i++) {
        WDNP_LC_FLOW *f = &lc->Flows[(h + i) & mask];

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
        if (lc->Count > 0) lc->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse       = TRUE;
    free_slot->Key         = *k;
    free_slot->FlowStartMs = WdnpNowMs();
    free_slot->LastSeenMs  = free_slot->FlowStartMs;
    free_slot->WindowStartMs = free_slot->FlowStartMs;
    lc->Count++;
    return free_slot;
}

/* میانگین */
static UINT32 nplc_avg(const UINT32 *arr, UINT8 count)
{
    UINT8 i;
    UINT64 sum = 0;
    if (count == 0) return 0;
    for (i = 0; i < count; i++) sum += arr[i];
    return (UINT32)(sum / count);
}

/* انحراف معیار */
static UINT32 nplc_stddev(const UINT32 *arr, UINT8 count, UINT32 avg)
{
    UINT8 i;
    double sum_sq = 0;
    double variance;
    if (count == 0) return 0;
    for (i = 0; i < count; i++) {
        double d = (double)arr[i] - (double)avg;
        sum_sq += d * d;
    }
    variance = sum_sq / count;
    return (UINT32)sqrt(variance);
}

/* ============================================================ */
/* Classification                                                */
/* ============================================================ */

static VOID nplc_classify(WDNP_LOSS_CLASSIFIER *lc, WDNP_LC_FLOW *f, UINT64 now_ms)
{
    UINT32 avg_gap, avg_burst, stddev_gap, stddev_burst;
    UINT32 max_burst = 0;
    UINT8 i;
    WDNP_LC_TYPE new_type;
    UINT8 new_conf;

    if (f->GapCount < WDNP_LC_MIN_SAMPLES && f->BurstCount < 3) {
        return;
    }

    /* ---- آمار burst ---- */
    avg_burst = nplc_avg(f->BurstHistory, f->BurstCount);
    stddev_burst = nplc_stddev(f->BurstHistory, f->BurstCount, avg_burst);

    for (i = 0; i < f->BurstCount; i++) {
        if (f->BurstHistory[i] > max_burst)
            max_burst = f->BurstHistory[i];
    }

    /* ---- آمار gap (فاصله بین lossها) ---- */
    avg_gap = nplc_avg(f->GapHistory, f->GapCount);
    stddev_gap = nplc_stddev(f->GapHistory, f->GapCount, avg_gap);

    /* ---- تعیین نوع ---- */
    if (f->BurstCount == 0 && f->TotalLosses == 0) {
        new_type = WDNP_LC_TYPE_NONE;
        new_conf = 0;
    } else if (f->TotalTimeouts > 0 &&
               (now_ms - f->LastLossMs) > 5000ULL) {
        /* gap بزرگ داشتیم */
        new_type = WDNP_LC_TYPE_TIMEOUT;
        new_conf = 70;
    } else if (avg_burst >= WDNP_LC_BURST_THRESHOLD) {
        /* burst loss */
        new_type = WDNP_LC_TYPE_BURST;
        if (avg_burst >= 8) new_conf = 95;
        else if (avg_burst >= 5) new_conf = 85;
        else new_conf = 70;
    } else if (f->GapCount >= 4 &&
               avg_gap > 0 &&
               stddev_gap < (avg_gap / 4)) {
        /* فاصله‌ها منظم → periodic */
        new_type = WDNP_LC_TYPE_PERIODIC;
        new_conf = 75;
    } else if (avg_burst <= 2 && f->GapCount >= 8) {
        /* loss پراکنده */
        new_type = WDNP_LC_TYPE_RANDOM;
        new_conf = 65;
    } else {
        new_type = WDNP_LC_TYPE_RANDOM;
        new_conf = 40;
    }

    /* ذخیره */
    if (new_type != f->Type) {
        WdxControlLogAt(CC_LOG_INFO,
            "LC type change: sp=%u dp=%u %u → %u "
            "(avg_burst=%u avg_gap=%u conf=%u)\n",
            f->Key.SrcPort, f->Key.DstPort,
            (unsigned)f->Type, (unsigned)new_type,
            (unsigned)avg_burst, (unsigned)avg_gap,
            (unsigned)new_conf);

        switch (new_type) {
        case WDNP_LC_TYPE_RANDOM:
            InterlockedIncrement64(&lc->TotalClassifiedRandom); break;
        case WDNP_LC_TYPE_BURST:
            InterlockedIncrement64(&lc->TotalClassifiedBurst); break;
        case WDNP_LC_TYPE_PERIODIC:
            InterlockedIncrement64(&lc->TotalClassifiedPeriodic); break;
        case WDNP_LC_TYPE_TIMEOUT:
            InterlockedIncrement64(&lc->TotalClassifiedTimeout); break;
        default: break;
        }
    }

    f->Type             = new_type;
    f->Confidence       = new_conf;
    f->AvgGapPackets    = avg_gap;
    f->AvgBurstLength   = avg_burst;
    f->MaxBurstLength   = max_burst;
    f->LastClassifyMs   = now_ms;

    (VOID)stddev_burst;
    (VOID)stddev_gap;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpLossClassifierInit(WDNP_LOSS_CLASSIFIER *lc, WDNP_CONFIG *cfg)
{
    if (!lc || !cfg) return FALSE;

    WdnpZero(lc, sizeof(*lc));
    lc->Cfg = cfg;

    if ((WDNP_LC_BUCKETS & (WDNP_LC_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&lc->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "LC init: buckets=%u gap_hist=%u burst_hist=%u "
        "burst_threshold=%u\n",
        (unsigned)WDNP_LC_BUCKETS,
        (unsigned)WDNP_LC_GAP_HISTORY,
        (unsigned)WDNP_LC_BURST_HISTORY,
        (unsigned)WDNP_LC_BURST_THRESHOLD);

    return TRUE;
}

VOID WdnpLossClassifierDestroy(WDNP_LOSS_CLASSIFIER *lc)
{
    if (!lc) return;
    DeleteCriticalSection(&lc->Lock);
}

/* ============================================================ */
/* On Seq                                                        */
/* ============================================================ */

VOID WdnpLossClassifierOnSeq(WDNP_LOSS_CLASSIFIER *lc,
                              const WDNP_FLOW_KEY *key,
                              UINT32 seq,
                              UINT64 now_ms)
{
    WDNP_LC_FLOW *f;
    UINT32 expected;
    INT32 gap;

    if (!lc || !key) return;

    EnterCriticalSection(&lc->Lock);

    f = nplc_find(lc, key, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&lc->Lock);
        return;
    }

    f->TotalPackets++;
    f->LastSeenMs = now_ms;

    /* window rate */
    if ((now_ms - f->WindowStartMs) >= 1000ULL) {
        f->WindowStartMs     = now_ms;
        f->PacketsThisWindow = 0;
        f->LossThisWindow    = 0;
    }
    f->PacketsThisWindow++;

    /* اولین پکت — baseline */
    if (!f->HasBaseline) {
        f->ExpectedSeq = seq + 1;
        f->HighestSeq  = seq;
        f->HasBaseline = TRUE;
        LeaveCriticalSection(&lc->Lock);
        return;
    }

    expected = f->ExpectedSeq;

    /* محاسبه‌ی gap — با wrap-around handling */
    gap = (INT32)(seq - expected);

    if (gap == 0) {
        /* normal — gap قبلی تموم شد */
        if (f->CurrentGapLength > 0) {
            /* ثبت burst */
            f->BurstHistory[f->BurstIdx] = f->CurrentGapLength;
            f->BurstIdx = (UINT8)((f->BurstIdx + 1) % WDNP_LC_BURST_HISTORY);
            if (f->BurstCount < WDNP_LC_BURST_HISTORY) f->BurstCount++;

            f->TotalBursts++;
            InterlockedIncrement64(&lc->TotalBurstEvents);

            /* ثبت gap از loss قبلی */
            if (f->LastLossMs > 0) {
                UINT32 gap_packets = f->CurrentGapStart - f->HighestSeq;
                if (gap_packets > 0 && gap_packets < 100000) {
                    f->GapHistory[f->GapIdx] = gap_packets;
                    f->GapIdx = (UINT8)((f->GapIdx + 1) % WDNP_LC_GAP_HISTORY);
                    if (f->GapCount < WDNP_LC_GAP_HISTORY) f->GapCount++;
                }
            }

            f->CurrentGapLength = 0;
        }

        f->ExpectedSeq = seq + 1;
        if (seq > f->HighestSeq) f->HighestSeq = seq;

    } else if (gap > 0) {
        /* loss detected */
        UINT32 gap_u = (UINT32)gap;
        if (gap_u > 100000u) gap_u = 100000u;

        if (f->CurrentGapLength == 0) {
            f->CurrentGapStart  = expected;
            f->CurrentGapStartMs = now_ms;
        }

        f->CurrentGapLength += gap_u;
        f->ExpectedSeq = seq + 1;

        f->TotalLosses++;
        f->LossThisWindow++;
        f->LastLossMs = now_ms;

        InterlockedIncrement64(&lc->TotalLossEvents);

        /* تشخیص timeout: gap بزرگ */
        if (gap_u > 100) {
            f->TotalTimeouts++;
            InterlockedIncrement64(&lc->TotalTimeoutEvents);
        }

        /* آپدیت highest */
        if (seq > f->HighestSeq) f->HighestSeq = seq;

    } else {
        /* gap < 0 → duplicate یا retransmit */
        /* نادیده بگیر ولی expected رو دست نزن */
    }

    /* loss rate */
    if (f->PacketsThisWindow > 0) {
        f->LossRate = (double)f->LossThisWindow / (double)f->PacketsThisWindow;
        if (f->LossRate > 1.0) f->LossRate = 1.0;
    }

    /* classify هر 5s یا اگه داده‌ی کافی داریم */
    if (f->LastClassifyMs == 0 ||
        (now_ms - f->LastClassifyMs) > 5000ULL) {
        nplc_classify(lc, f, now_ms);
    }

    LeaveCriticalSection(&lc->Lock);
}

/* ============================================================ */
/* On Timeout                                                    */
/* ============================================================ */

VOID WdnpLossClassifierOnTimeout(WDNP_LOSS_CLASSIFIER *lc,
                                  const WDNP_FLOW_KEY *key,
                                  UINT64 now_ms)
{
    WDNP_LC_FLOW *f;

    if (!lc || !key) return;

    EnterCriticalSection(&lc->Lock);

    f = nplc_find(lc, key, /*create=*/TRUE);
    if (f) {
        f->TotalTimeouts++;
        f->LastLossMs = now_ms;
        f->LastSeenMs = now_ms;
        InterlockedIncrement64(&lc->TotalTimeoutEvents);
        nplc_classify(lc, f, now_ms);
    }
    LeaveCriticalSection(&lc->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_LC_TYPE WdnpLossClassifierGetType(WDNP_LOSS_CLASSIFIER *lc,
                                        const WDNP_FLOW_KEY *key)
{
    WDNP_LC_FLOW *f;
    WDNP_LC_TYPE t = WDNP_LC_TYPE_NONE;

    if (!lc || !key) return t;

    EnterCriticalSection(&lc->Lock);
    f = nplc_find(lc, key, /*create=*/FALSE);
    if (f) t = f->Type;
    LeaveCriticalSection(&lc->Lock);
    return t;
}

UINT8 WdnpLossClassifierGetConfidence(WDNP_LOSS_CLASSIFIER *lc,
                                       const WDNP_FLOW_KEY *key)
{
    WDNP_LC_FLOW *f;
    UINT8 v = 0;

    if (!lc || !key) return 0;

    EnterCriticalSection(&lc->Lock);
    f = nplc_find(lc, key, /*create=*/FALSE);
    if (f) v = f->Confidence;
    LeaveCriticalSection(&lc->Lock);
    return v;
}

BOOL WdnpLossClassifierGetFull(WDNP_LOSS_CLASSIFIER *lc,
                                const WDNP_FLOW_KEY *key,
                                WDNP_LC_TYPE *out_type,
                                UINT8 *out_confidence,
                                UINT32 *out_avg_gap,
                                UINT32 *out_avg_burst,
                                double *out_loss_rate)
{
    WDNP_LC_FLOW *f;
    BOOL ok = FALSE;

    if (!lc || !key) return FALSE;

    EnterCriticalSection(&lc->Lock);
    f = nplc_find(lc, key, /*create=*/FALSE);
    if (f) {
        if (out_type)       *out_type       = f->Type;
        if (out_confidence) *out_confidence = f->Confidence;
        if (out_avg_gap)    *out_avg_gap    = f->AvgGapPackets;
        if (out_avg_burst)  *out_avg_burst  = f->AvgBurstLength;
        if (out_loss_rate)  *out_loss_rate  = f->LossRate;
        ok = TRUE;
    }
    LeaveCriticalSection(&lc->Lock);
    return ok;
}

double WdnpLossClassifierGetLossRate(WDNP_LOSS_CLASSIFIER *lc,
                                      const WDNP_FLOW_KEY *key)
{
    WDNP_LC_FLOW *f;
    double v = 0.0;

    if (!lc || !key) return 0.0;

    EnterCriticalSection(&lc->Lock);
    f = nplc_find(lc, key, /*create=*/FALSE);
    if (f) v = f->LossRate;
    LeaveCriticalSection(&lc->Lock);
    return v;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpLossClassifierRemoveFlow(WDNP_LOSS_CLASSIFIER *lc,
                                   const WDNP_FLOW_KEY *key)
{
    WDNP_LC_FLOW *f;

    if (!lc || !key) return;

    EnterCriticalSection(&lc->Lock);
    f = nplc_find(lc, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (lc->Count > 0) lc->Count--;
    }
    LeaveCriticalSection(&lc->Lock);
}

UINT32 WdnpLossClassifierCleanupStale(WDNP_LOSS_CLASSIFIER *lc,
                                       UINT64 now_ms,
                                       UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!lc) return 0;

    EnterCriticalSection(&lc->Lock);
    for (i = 0; i < WDNP_LC_BUCKETS; i++) {
        WDNP_LC_FLOW *f = &lc->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (lc->Count > 0) lc->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&lc->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

static const char *nplc_type_name(WDNP_LC_TYPE t)
{
    switch (t) {
    case WDNP_LC_TYPE_NONE:     return "none";
    case WDNP_LC_TYPE_RANDOM:   return "random";
    case WDNP_LC_TYPE_BURST:    return "burst";
    case WDNP_LC_TYPE_PERIODIC: return "periodic";
    case WDNP_LC_TYPE_TIMEOUT:  return "timeout";
    default:                    return "unknown";
    }
}

char *WdnpLossClassifierStatsJson(WDNP_LOSS_CLASSIFIER *lc)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    UINT32 i;
    UINT32 random_c = 0, burst_c = 0, periodic_c = 0, timeout_c = 0;

    if (!lc) return NULL;

    EnterCriticalSection(&lc->Lock);
    flows = lc->Count;
    for (i = 0; i < WDNP_LC_BUCKETS; i++) {
        WDNP_LC_FLOW *f = &lc->Flows[i];
        if (!f->InUse) continue;
        switch (f->Type) {
        case WDNP_LC_TYPE_RANDOM:   random_c++; break;
        case WDNP_LC_TYPE_BURST:    burst_c++; break;
        case WDNP_LC_TYPE_PERIODIC: periodic_c++; break;
        case WDNP_LC_TYPE_TIMEOUT:  timeout_c++; break;
        default: break;
        }
    }
    LeaveCriticalSection(&lc->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"flows_random\":%u,"
        "\"flows_burst\":%u,"
        "\"flows_periodic\":%u,"
        "\"flows_timeout\":%u,"
        "\"total_loss_events\":%lld,"
        "\"total_burst_events\":%lld,"
        "\"total_timeout_events\":%lld,"
        "\"classified_random\":%lld,"
        "\"classified_burst\":%lld,"
        "\"classified_periodic\":%lld,"
        "\"classified_timeout\":%lld"
        "}",
        (unsigned)flows,
        (unsigned)random_c,
        (unsigned)burst_c,
        (unsigned)periodic_c,
        (unsigned)timeout_c,
        (long long)InterlockedCompareExchange64(&lc->TotalLossEvents, 0, 0),
        (long long)InterlockedCompareExchange64(&lc->TotalBurstEvents, 0, 0),
        (long long)InterlockedCompareExchange64(&lc->TotalTimeoutEvents, 0, 0),
        (long long)InterlockedCompareExchange64(&lc->TotalClassifiedRandom, 0, 0),
        (long long)InterlockedCompareExchange64(&lc->TotalClassifiedBurst, 0, 0),
        (long long)InterlockedCompareExchange64(&lc->TotalClassifiedPeriodic, 0, 0),
        (long long)InterlockedCompareExchange64(&lc->TotalClassifiedTimeout, 0, 0));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpLossClassifierTick(WDNP_LOSS_CLASSIFIER *lc, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 burst_flows = 0;

    if (!lc) return;

    EnterCriticalSection(&lc->Lock);
    for (i = 0; i < WDNP_LC_BUCKETS; i++) {
        WDNP_LC_FLOW *f = &lc->Flows[i];
        if (!f->InUse) continue;

        /* periodic re-classify */
        if ((now_ms - f->LastClassifyMs) > 10000ULL) {
            nplc_classify(lc, f, now_ms);
        }

        if (f->Type == WDNP_LC_TYPE_BURST) burst_flows++;
    }
    LeaveCriticalSection(&lc->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 20000ULL)
        return;
    last_log_ms = now_ms;

    if (burst_flows > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "LC tick: burst_flows=%u total_bursts=%lld total_timeouts=%lld\n",
            (unsigned)burst_flows,
            (long long)InterlockedCompareExchange64(&lc->TotalBurstEvents, 0, 0),
            (long long)InterlockedCompareExchange64(&lc->TotalTimeoutEvents, 0, 0));
    }
}