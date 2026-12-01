/*
 * windivert_np_cadence.c
 *
 * ★ Packet Cadence Analyzer — implementation ★
 *
 * الگوریتم:
 *   1. هر interval در histogram push می‌شه.
 *      bin = (interval_us - MIN) / bin_width
 *      bin_width = (MAX - MIN) / BINS
 *
 *   2. dominant_bin = bin با بیشترین count
 *      dominant_interval = bin_center(dominant_bin)
 *
 *   3. confidence = (count_dominant_bin / total) × 100
 *
 *   4. tick_rate = 1e6 / dominant_interval
 *
 *   5. rate label: نزدیک‌ترین tick استاندارد
 *
 *   6. jitter = std dev از نمونه‌هایی که در dominant ± 20% هستند
 *
 * تصمیم "detected":
 *   - confidence >= MIN_CONFIDENCE
 *   - dominant_interval در بازه‌ی معقول (5ms تا 200ms)
 *   - حداقل 20 نمونه
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>          /* timeBeginPeriod / timeEndPeriod */
#include <stdio.h>
#include <math.h>

#include "windivert_np_cadence.h"
#include "config/windivert_control_center.h"

#pragma comment(lib, "winmm.lib")

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npcd_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_CD_FLOW *npcd_find(WDNP_CADENCE *cd,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_CD_BUCKETS - 1;
    UINT32 h    = npcd_hash(k, mask);
    UINT32 i;
    WDNP_CD_FLOW *free_slot = NULL;
    WDNP_CD_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_CD_PROBE_LIMIT; i++) {
        WDNP_CD_FLOW *f = &cd->Flows[(h + i) & mask];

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
        if (cd->Count > 0) cd->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse       = TRUE;
    free_slot->Key         = *k;
    free_slot->FlowStartMs = WdnpNowMs();
    free_slot->LastSeenMs  = free_slot->FlowStartMs;
    cd->Count++;
    return free_slot;
}

/* محاسبه‌ی bin index از interval */
static UINT32 npcd_bin_of(UINT32 interval_us)
{
    UINT32 range = WDNP_CD_INTERVAL_MAX_US - WDNP_CD_INTERVAL_MIN_US;
    if (interval_us < WDNP_CD_INTERVAL_MIN_US) return 0;
    if (interval_us >= WDNP_CD_INTERVAL_MAX_US) return WDNP_CD_HIST_BINS - 1;
    return ((interval_us - WDNP_CD_INTERVAL_MIN_US) * WDNP_CD_HIST_BINS) / range;
}

/* مرکز bin → interval */
static UINT32 npcd_bin_center(UINT32 bin)
{
    UINT32 range = WDNP_CD_INTERVAL_MAX_US - WDNP_CD_INTERVAL_MIN_US;
    return WDNP_CD_INTERVAL_MIN_US + (range * (bin * 2 + 1)) / (WDNP_CD_HIST_BINS * 2);
}

/* tick rate → label استاندارد */
static WDNP_CD_RATE npcd_rate_label(UINT32 rate_hz)
{
    static const UINT32 known[] = {
        10, 20, 30, 60, 64, 100, 120, 128, 144, 240
    };
    static const WDNP_CD_RATE labels[] = {
        WDNP_CD_RATE_10HZ, WDNP_CD_RATE_20HZ, WDNP_CD_RATE_30HZ,
        WDNP_CD_RATE_60HZ, WDNP_CD_RATE_64HZ, WDNP_CD_RATE_100HZ,
        WDNP_CD_RATE_120HZ, WDNP_CD_RATE_128HZ, WDNP_CD_RATE_144HZ,
        WDNP_CD_RATE_240HZ,
    };
    UINT32 i;
    UINT32 best_diff = 0xFFFFFFFFu;
    WDNP_CD_RATE best = WDNP_CD_RATE_UNKNOWN;

    for (i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        UINT32 diff = (known[i] > rate_hz) ? (known[i] - rate_hz)
                                            : (rate_hz - known[i]);
        if (diff < best_diff) {
            best_diff = diff;
            best = labels[i];
        }
    }

    /* فقط اگه نزدیک باشه (تا 15% اختلاف) */
    {
        UINT32 known_val = (UINT32)best;
        UINT32 diff = (known_val > rate_hz) ? (known_val - rate_hz)
                                             : (rate_hz - known_val);
        if (diff > (known_val * 15) / 100) return WDNP_CD_RATE_UNKNOWN;
    }

    return best;
}

/* ============================================================ */
/* Detection                                                     */
/* ============================================================ */

static VOID npcd_detect(WDNP_CD_FLOW *f, UINT64 now_ms)
{
    UINT32 max_count = 0;
    UINT32 max_bin   = 0;
    UINT32 i;
    UINT32 dominant_interval_us;
    UINT8 confidence;
    UINT32 rate_hz;

    if (f->IntCount < WDNP_CD_MIN_SAMPLES) return;

    /* ---- پیدا کردن dominant bin ---- */
    for (i = 0; i < WDNP_CD_HIST_BINS; i++) {
        if (f->Histogram[i] > max_count) {
            max_count = f->Histogram[i];
            max_bin   = i;
        }
    }

    if (max_count == 0) return;

    dominant_interval_us = npcd_bin_center(max_bin);
    if (dominant_interval_us < WDNP_CD_INTERVAL_MIN_US ||
        dominant_interval_us > WDNP_CD_INTERVAL_MAX_US) return;

    /* ---- confidence ---- */
    confidence = (UINT8)(((UINT64)max_count * 100ULL) / f->HistogramTotal);
    if (confidence > 100) confidence = 100;

    /* ---- rate ---- */
    rate_hz = (UINT32)(1000000ULL / dominant_interval_us);

    /* ---- jitter: std dev از نمونه‌های نزدیک dominant (±20%) ---- */
    {
        UINT32 lower = (dominant_interval_us * 80) / 100;
        UINT32 upper = (dominant_interval_us * 120) / 100;
        UINT64 sum = 0;
        UINT64 sum_sq = 0;
        UINT32 count = 0;
        UINT32 j;
        UINT32 avg;

        for (j = 0; j < f->IntCount; j++) {
            UINT32 v = f->Intervals[j];
            if (v >= lower && v <= upper) {
                sum += v;
                sum_sq += (UINT64)v * v;
                count++;
            }
        }

        if (count > 0) {
            double variance;
            avg = (UINT32)(sum / count);
            variance = ((double)sum_sq / count) - ((double)avg * avg);
            if (variance < 0) variance = 0;
            f->JitterUs = (UINT32)sqrt(variance);
        } else {
            f->JitterUs = dominant_interval_us;   /* زیاد */
        }
    }

    /* ---- threshold decision ---- */
    {
        BOOL detected = (confidence >= WDNP_CD_MIN_CONFIDENCE);
        WDNP_CD_RATE old_rate = f->Rate;

        f->DominantIntervalUs = dominant_interval_us;
        f->DominantBinIdx     = max_bin;
        f->DominantCount      = max_count;

        if (detected) {
            f->Confidence = confidence;
            f->Rate       = npcd_rate_label(rate_hz);
            f->RateHz     = rate_hz;

            if (f->Rate != old_rate && old_rate != WDNP_CD_RATE_UNKNOWN) {
                f->TotalRateChanges++;
                InterlockedIncrement64(&f->TotalRateChanges);
                WdxControlLogAt(CC_LOG_INFO,
                    "CD rate change: sp=%u dp=%u %u Hz → %u Hz "
                    "(interval %u µs conf=%u)\n",
                    f->Key.SrcPort, f->Key.DstPort,
                    (unsigned)old_rate, (unsigned)f->Rate,
                    (unsigned)dominant_interval_us,
                    (unsigned)confidence);
            }
        } else {
            f->Confidence = confidence;
            f->Rate       = WDNP_CD_RATE_UNKNOWN;
        }

        f->LastDetectMs = now_ms;
    }

    (VOID)InterlockedIncrement64;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpCadenceInit(WDNP_CADENCE *cd, WDNP_CONFIG *cfg)
{
    if (!cd || !cfg) return FALSE;

    WdnpZero(cd, sizeof(*cd));
    cd->Cfg = cfg;

    if ((WDNP_CD_BUCKETS & (WDNP_CD_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&cd->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "CD init: buckets=%u bins=%u ring=%u min_samples=%u "
        "interval_range=%u..%u µs\n",
        (unsigned)WDNP_CD_BUCKETS,
        (unsigned)WDNP_CD_HIST_BINS,
        (unsigned)WDNP_CD_SAMPLE_RING,
        (unsigned)WDNP_CD_MIN_SAMPLES,
        (unsigned)WDNP_CD_INTERVAL_MIN_US,
        (unsigned)WDNP_CD_INTERVAL_MAX_US);

    return TRUE;
}

VOID WdnpCadenceDestroy(WDNP_CADENCE *cd)
{
    if (!cd) return;
    /* ★ Restore Windows timer resolution if we left it raised.
     * Failing to call timeEndPeriod(1) leaks a system-wide timer boost
     * for the lifetime of the process. */
    if (cd->TimerResolutionHigh) {
        timeEndPeriod(1);
        cd->TimerResolutionHigh = FALSE;
    }
    DeleteCriticalSection(&cd->Lock);
}

/* ============================================================ */
/* On Packet                                                     */
/* ============================================================ */

VOID WdnpCadenceOnPacket(WDNP_CADENCE *cd,
                          const WDNP_FLOW_KEY *key,
                          UINT64 now_ms)
{
    WDNP_CD_FLOW *f;
    UINT64 now_us;
    UINT32 interval_us = 0;

    if (!cd || !key) return;

    now_us = WdnpNowUs();

    EnterCriticalSection(&cd->Lock);

    f = npcd_find(cd, key, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&cd->Lock);
        return;
    }

    f->TotalPackets++;

    /* interval */
    if (f->LastPacketUs != 0 && now_us > f->LastPacketUs) {
        UINT64 delta = now_us - f->LastPacketUs;
        if (delta > 2000000ULL) delta = 2000000ULL;

        interval_us = (UINT32)delta;

        /* فقط بازه‌ی معنی‌دار برای cadence */
        if (interval_us >= WDNP_CD_INTERVAL_MIN_US &&
            interval_us <= WDNP_CD_INTERVAL_MAX_US) {

            /* push به ring */
            f->Intervals[f->IntIdx] = interval_us;
            f->IntIdx = (UINT8)((f->IntIdx + 1) % WDNP_CD_SAMPLE_RING);
            if (f->IntCount < WDNP_CD_SAMPLE_RING) f->IntCount++;

            /* push به histogram */
            {
                UINT32 bin = npcd_bin_of(interval_us);
                f->Histogram[bin]++;
                f->HistogramTotal++;
            }
        }

        /* short burst: < 1ms */
        if (interval_us < 1000u) {
            f->ShortBurstCount++;
        }
    }

    f->LastPacketUs = now_us;
    f->LastSeenMs   = now_ms;

    /* detect هر 16 نمونه یا 2 ثانیه */
    if (f->IntCount >= WDNP_CD_MIN_SAMPLES &&
        (f->LastDetectMs == 0 ||
         (now_ms - f->LastDetectMs) > 2000ULL)) {
        WDNP_CD_RATE old_rate = f->Rate;
        UINT8 old_conf = f->Confidence;

        npcd_detect(f, now_ms);

        if (f->Rate != old_rate && f->Rate != WDNP_CD_RATE_UNKNOWN) {
            f->TotalDetections++;
            InterlockedIncrement64(&cd->TotalDetections);

            if (old_rate != WDNP_CD_RATE_UNKNOWN) {
                InterlockedIncrement64(&cd->TotalRateChanges);
            }

            switch (f->Rate) {
            case WDNP_CD_RATE_20HZ:
                InterlockedIncrement64(&cd->TotalDetected20Hz); break;
            case WDNP_CD_RATE_60HZ:
                InterlockedIncrement64(&cd->TotalDetected60Hz); break;
            case WDNP_CD_RATE_64HZ:
                InterlockedIncrement64(&cd->TotalDetected64Hz); break;
            default: break;
            }

            if (old_rate == WDNP_CD_RATE_UNKNOWN) {
                WdxControlLogAt(CC_LOG_INFO,
                    "CD detected: proto=%u sp=%u dp=%u rate=%u Hz "
                    "interval=%u µs conf=%u jitter=%u µs\n",
                    key->Protocol, key->SrcPort, key->DstPort,
                    (unsigned)f->Rate,
                    (unsigned)f->DominantIntervalUs,
                    (unsigned)f->Confidence,
                    (unsigned)f->JitterUs);
            }
        }
        (VOID)old_conf;
    }

    /* ★ NEW — Preemptive cadence prediction + accuracy tracking.
     * Triggered on every packet for flows with detected cadence.
     *   1. If we had a previous prediction, check actual-vs-expected.
     *   2. Update NextExpectedUs based on current arrival + dominant interval.
     *   3. Disarm CurrentlyArmed (packet arrived, no need to keep timer high
     *      for THIS flow — WdnpCadenceTick will restore default if no other
     *      flow is pending).
     * Measurement only — does not modify the packet or delay it. */
    if (cd->Cfg && cd->Cfg->CadenceCfg.EnablePreemption &&
        f->Confidence >= WDNP_CD_MIN_CONFIDENCE &&
        f->DominantIntervalUs > 0) {

        UINT64 prev_expected = f->NextExpectedUs;
        UINT32 tol_us = cd->Cfg->CadenceCfg.PreemptHitToleranceUs;

        /* Check accuracy of previous prediction (only if it was set) */
        if (prev_expected != 0) {
            INT64 diff = (INT64)now_us - (INT64)prev_expected;
            UINT64 abs_diff = (diff < 0) ? (UINT64)(-diff) : (UINT64)diff;
            if (abs_diff <= tol_us) {
                f->PreemptHits++;
                InterlockedIncrement64(&cd->PreemptHitsTotal);
            } else if (f->CurrentlyArmed) {
                /* Arrived, but not when we expected — counts as a miss
                 * relative to the armed window. */
                f->PreemptMisses++;
                InterlockedIncrement64(&cd->PreemptMissesTotal);
            }
        }

        /* Predict next arrival: now + dominant interval.
         * Uses histogram-derived dominant (more stable than per-packet EWMA).
         * Cross-checks against GameBubble's per-flow RX EWMA when available
         * via WdnpCadenceTick — here we just use the cadence module's own
         * detection. */
        f->NextExpectedUs = now_us + (UINT64)f->DominantIntervalUs;
        f->CurrentlyArmed = FALSE;   /* packet arrived, disarm for this flow */
    }

    LeaveCriticalSection(&cd->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

UINT32 WdnpCadenceGetIntervalUs(WDNP_CADENCE *cd,
                                 const WDNP_FLOW_KEY *key)
{
    WDNP_CD_FLOW *f;
    UINT32 v = 0;

    if (!cd || !key) return 0;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f && f->Confidence >= WDNP_CD_MIN_CONFIDENCE) {
        v = f->DominantIntervalUs;
    }
    LeaveCriticalSection(&cd->Lock);
    return v;
}

UINT32 WdnpCadenceGetRateHz(WDNP_CADENCE *cd,
                             const WDNP_FLOW_KEY *key)
{
    WDNP_CD_FLOW *f;
    UINT32 v = 0;

    if (!cd || !key) return 0;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f && f->Confidence >= WDNP_CD_MIN_CONFIDENCE) {
        v = f->RateHz;
    }
    LeaveCriticalSection(&cd->Lock);
    return v;
}

UINT8 WdnpCadenceGetConfidence(WDNP_CADENCE *cd,
                                const WDNP_FLOW_KEY *key)
{
    WDNP_CD_FLOW *f;
    UINT8 v = 0;

    if (!cd || !key) return 0;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f) v = f->Confidence;
    LeaveCriticalSection(&cd->Lock);
    return v;
}

UINT32 WdnpCadenceGetJitterUs(WDNP_CADENCE *cd,
                               const WDNP_FLOW_KEY *key)
{
    WDNP_CD_FLOW *f;
    UINT32 v = 0;

    if (!cd || !key) return 0;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f) v = f->JitterUs;
    LeaveCriticalSection(&cd->Lock);
    return v;
}

BOOL WdnpCadenceGetFull(WDNP_CADENCE *cd,
                         const WDNP_FLOW_KEY *key,
                         UINT32 *out_interval_us,
                         UINT32 *out_rate_hz,
                         UINT8 *out_confidence,
                         UINT32 *out_jitter_us)
{
    WDNP_CD_FLOW *f;
    BOOL ok = FALSE;

    if (!cd || !key) return FALSE;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f) {
        if (out_interval_us) *out_interval_us = f->DominantIntervalUs;
        if (out_rate_hz)     *out_rate_hz     = f->RateHz;
        if (out_confidence)  *out_confidence  = f->Confidence;
        if (out_jitter_us)   *out_jitter_us   = f->JitterUs;
        ok = TRUE;
    }
    LeaveCriticalSection(&cd->Lock);
    return ok;
}

BOOL WdnpCadenceIsRegular(WDNP_CADENCE *cd,
                           const WDNP_FLOW_KEY *key)
{
    WDNP_CD_FLOW *f;
    BOOL v = FALSE;

    if (!cd || !key) return FALSE;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f &&
        f->Confidence >= WDNP_CD_MIN_CONFIDENCE &&
        f->Rate != WDNP_CD_RATE_UNKNOWN) {
        v = TRUE;
    }
    LeaveCriticalSection(&cd->Lock);
    return v;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpCadenceRemoveFlow(WDNP_CADENCE *cd,
                            const WDNP_FLOW_KEY *key)
{
    WDNP_CD_FLOW *f;

    if (!cd || !key) return;

    EnterCriticalSection(&cd->Lock);
    f = npcd_find(cd, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (cd->Count > 0) cd->Count--;
    }
    LeaveCriticalSection(&cd->Lock);
}

UINT32 WdnpCadenceCleanupStale(WDNP_CADENCE *cd,
                                UINT64 now_ms,
                                UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!cd) return 0;

    EnterCriticalSection(&cd->Lock);
    for (i = 0; i < WDNP_CD_BUCKETS; i++) {
        WDNP_CD_FLOW *f = &cd->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (cd->Count > 0) cd->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&cd->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpCadenceStatsJson(WDNP_CADENCE *cd)
{
    char *buf;
    SIZE_T cap = 2048;
    int n;
    UINT32 flows;
    UINT32 i;
    UINT32 detected = 0;
    UINT32 rate_60 = 0, rate_64 = 0, rate_20 = 0;
    UINT32 armed_flows = 0;
    UINT64 total_per_flow_arms = 0;
    UINT64 total_per_flow_hits = 0;
    UINT64 total_per_flow_misses = 0;
    BOOL   preempt_enabled;
    BOOL   timer_high;

    if (!cd) return NULL;

    preempt_enabled = cd->Cfg && cd->Cfg->CadenceCfg.EnablePreemption;

    EnterCriticalSection(&cd->Lock);
    flows = cd->Count;
    for (i = 0; i < WDNP_CD_BUCKETS; i++) {
        WDNP_CD_FLOW *f = &cd->Flows[i];
        if (!f->InUse) continue;
        if (f->Confidence >= WDNP_CD_MIN_CONFIDENCE &&
            f->Rate != WDNP_CD_RATE_UNKNOWN) {
            detected++;
            if (f->Rate == WDNP_CD_RATE_60HZ) rate_60++;
            if (f->Rate == WDNP_CD_RATE_64HZ) rate_64++;
            if (f->Rate == WDNP_CD_RATE_20HZ) rate_20++;
        }
        /* Aggregate per-flow preemption stats for cross-validation with
         * the atomic totals (they should match exactly). */
        if (preempt_enabled) {
            total_per_flow_arms    += f->PreemptArmed;
            total_per_flow_hits    += f->PreemptHits;
            total_per_flow_misses  += f->PreemptMisses;
            if (f->CurrentlyArmed) armed_flows++;
        }
    }
    timer_high = cd->TimerResolutionHigh;
    LeaveCriticalSection(&cd->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"flows_detected\":%u,"
        "\"rate_20hz_flows\":%u,"
        "\"rate_60hz_flows\":%u,"
        "\"rate_64hz_flows\":%u,"
        "\"total_detections\":%lld,"
        "\"total_rate_changes\":%lld,"
        "\"total_detected_20hz\":%lld,"
        "\"total_detected_60hz\":%lld,"
        "\"total_detected_64hz\":%lld,"
        "\"preemption\":{"
            "\"enabled\":%s,"
            "\"timer_resolution_high\":%s,"
            "\"armed_flows\":%u,"
            "\"total_arms\":%lld,"
            "\"total_hits\":%lld,"
            "\"total_misses\":%lld,"
            "\"timer_resolution_boosts\":%lld,"
            "\"hit_rate_pct\":%.2f"
        "}"
        "}",
        (unsigned)flows,
        (unsigned)detected,
        (unsigned)rate_20,
        (unsigned)rate_60,
        (unsigned)rate_64,
        (long long)InterlockedCompareExchange64(&cd->TotalDetections, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->TotalRateChanges, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->TotalDetected20Hz, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->TotalDetected60Hz, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->TotalDetected64Hz, 0, 0),
        preempt_enabled ? "true" : "false",
        timer_high ? "true" : "false",
        (unsigned)armed_flows,
        (long long)InterlockedCompareExchange64(&cd->PreemptArmsTotal, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->PreemptHitsTotal, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->PreemptMissesTotal, 0, 0),
        (long long)InterlockedCompareExchange64(&cd->TimerResolutionBoosts, 0, 0),
        /* hit_rate = hits / (hits + misses) × 100, defensive against div0 */
        ((double)InterlockedCompareExchange64(&cd->PreemptHitsTotal, 0, 0) /
         (double)(InterlockedCompareExchange64(&cd->PreemptHitsTotal, 0, 0) +
                  InterlockedCompareExchange64(&cd->PreemptMissesTotal, 0, 0) +
                  1ULL)) * 100.0);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    (VOID)total_per_flow_arms;  /* reserved for future per-flow debug */
    (VOID)total_per_flow_hits;
    (VOID)total_per_flow_misses;
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpCadenceTick(WDNP_CADENCE *cd, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 gaming_count = 0;
    UINT32 armed_count = 0;
    BOOL   need_high_res = FALSE;
    UINT64 now_us;
    UINT32 window_us;
    UINT32 miss_timeout_us;
    UINT32 grace_ms;
    BOOL   preempt_enabled;

    if (!cd) return;

    preempt_enabled = cd->Cfg && cd->Cfg->CadenceCfg.EnablePreemption;
    window_us        = preempt_enabled ? cd->Cfg->CadenceCfg.PreemptWindowUs       : 0;
    miss_timeout_us  = preempt_enabled ? cd->Cfg->CadenceCfg.PreemptMissTimeoutUs  : 0;
    grace_ms         = preempt_enabled ? cd->Cfg->CadenceCfg.PreemptGraceMs        : 100;

    now_us = WdnpNowUs();

    /* periodic detect برای flowهایی که مدتی detect نشدن + preemption scan */
    EnterCriticalSection(&cd->Lock);

    for (i = 0; i < WDNP_CD_BUCKETS; i++) {
        WDNP_CD_FLOW *f = &cd->Flows[i];
        if (!f->InUse) continue;

        if (f->IntCount >= WDNP_CD_MIN_SAMPLES &&
            (now_ms - f->LastDetectMs) > 3000ULL) {
            npcd_detect(f, now_ms);
        }

        if (f->Confidence >= WDNP_CD_MIN_CONFIDENCE &&
            f->Rate != WDNP_CD_RATE_UNKNOWN) {
            gaming_count++;

            /* ★ Preemption scan — check if this flow's next packet is due. */
            if (preempt_enabled && f->NextExpectedUs != 0 &&
                f->DominantIntervalUs > 0) {
                INT64 delta = (INT64)f->NextExpectedUs - (INT64)now_us;

                if (delta > 0 && (UINT64)delta <= window_us) {
                    /* Within arm window — packet expected very soon. */
                    need_high_res = TRUE;
                    if (!f->CurrentlyArmed) {
                        f->CurrentlyArmed = TRUE;
                        f->PreemptArmed++;
                        InterlockedIncrement64(&cd->PreemptArmsTotal);
                    }
                    armed_count++;
                } else if (delta < 0 &&
                           (UINT64)(-delta) > miss_timeout_us &&
                           f->CurrentlyArmed) {
                    /* Expected time has passed by more than miss_timeout,
                     * no packet arrived. Mark miss and disarm. */
                    f->PreemptMisses++;
                    InterlockedIncrement64(&cd->PreemptMissesTotal);
                    f->CurrentlyArmed = FALSE;
                }
            }
        }
    }

    /* ★ Manage process-wide Windows timer resolution.
     * timeBeginPeriod is process-global, so we use a single shared state
     * instead of per-flow timer boosts. When ANY detected flow's
     * NextExpectedUs is within PreemptWindowUs, raise to 1ms. When no flow
     * is pending for PreemptGraceMs, restore default.
     *
     * Notes:
     *   - timeBeginPeriod(1) affects all timers in the process, not just ours.
     *   - Slightly increases CPU power consumption (acceptable for gaming relay).
     *   - We call it at most once per state transition, not per tick. */
    if (preempt_enabled) {
        if (need_high_res && !cd->TimerResolutionHigh) {
            timeBeginPeriod(1);
            cd->TimerResolutionHigh = TRUE;
            cd->TimerHighSinceMs    = now_ms;
            InterlockedIncrement64(&cd->TimerResolutionBoosts);
        } else if (!need_high_res && cd->TimerResolutionHigh) {
            if (cd->TimerHighSinceMs == 0 ||
                (now_ms - cd->TimerHighSinceMs) > grace_ms) {
                timeEndPeriod(1);
                cd->TimerResolutionHigh = FALSE;
            }
        }
    }

    LeaveCriticalSection(&cd->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 20000ULL)
        return;
    last_log_ms = now_ms;

    if (gaming_count > 0 || armed_count > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "CD tick: regular_flows=%u armed=%u high_res=%u "
            "total_arms=%lld hits=%lld misses=%lld boosts=%lld\n",
            (unsigned)gaming_count,
            (unsigned)armed_count,
            (unsigned)(cd->TimerResolutionHigh ? 1 : 0),
            (long long)InterlockedCompareExchange64(&cd->PreemptArmsTotal, 0, 0),
            (long long)InterlockedCompareExchange64(&cd->PreemptHitsTotal, 0, 0),
            (long long)InterlockedCompareExchange64(&cd->PreemptMissesTotal, 0, 0),
            (long long)InterlockedCompareExchange64(&cd->TimerResolutionBoosts, 0, 0));
    }
}