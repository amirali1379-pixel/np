/*
 * windivert_np_path_anomaly.c
 *
 * ★ Path Anomaly Detector — implementation ★
 *
 * الگوریتم:
 *   1. برای هر metric (RTT, jitter, loss)، یک rolling window از baseline نگه می‌داریم.
 *   2. mean و std_dev رو از window حساب می‌کنیم.
 *   3. Z-score = (current - mean) / std_dev
 *   4. اگه Z > Z_ANOMALY و duration >= MIN_DURATION → anomaly
 *   5. اگه Z به زیر Z_WARN برگشت → recovery
 *
 * انواع anomaly بر اساس اینکه کدوم metric Z بالاتری داره:
 *   - RTT بالاتر → RTT_JUMP
 *   - Jitter بالاتر → JITTER_SPIKE
 *   - Loss بالاتر → LOSS_ONSET
 *   - چند تا با هم → MIXED
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_path_anomaly.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 nppa_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_PA_FLOW *nppa_find(WDNP_PATH_ANOMALY *pa,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_PA_BUCKETS - 1;
    UINT32 h    = nppa_hash(k, mask);
    UINT32 i;
    WDNP_PA_FLOW *free_slot = NULL;
    WDNP_PA_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_PA_PROBE_LIMIT; i++) {
        WDNP_PA_FLOW *f = &pa->Flows[(h + i) & mask];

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
        if (pa->Count > 0) pa->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse       = TRUE;
    free_slot->Key         = *k;
    free_slot->FlowStartMs = WdnpNowMs();
    free_slot->LastSeenMs  = free_slot->FlowStartMs;
    pa->Count++;
    return free_slot;
}

/* mean + stddev */
static void nppa_stats(const UINT32 *arr, UINT8 count,
                        UINT32 *out_mean, UINT32 *out_stddev)
{
    UINT8 i;
    UINT64 sum = 0;
    UINT64 sum_sq = 0;
    double mean, variance;

    *out_mean = 0;
    *out_stddev = 0;

    if (count == 0) return;

    for (i = 0; i < count; i++) {
        sum += arr[i];
        sum_sq += (UINT64)arr[i] * arr[i];
    }

    mean = (double)sum / count;
    variance = ((double)sum_sq / count) - (mean * mean);
    if (variance < 0) variance = 0;

    *out_mean = (UINT32)mean;
    *out_stddev = (UINT32)sqrt(variance);
}

/* Z-score با محافظت از تقسیم بر صفر */
static double nppa_zscore(UINT32 current, UINT32 mean, UINT32 stddev)
{
    if (stddev < 10) {
        /* stddev بسیار کم — به‌جای Z از نسبت استفاده کن */
        if (mean == 0) return 0.0;
        return ((double)current - (double)mean) / ((double)mean * 0.1);
    }
    return ((double)current - (double)mean) / (double)stddev;
}

static const char *nppa_type_name(WDNP_PA_TYPE t)
{
    switch (t) {
    case WDNP_PA_TYPE_NONE:         return "none";
    case WDNP_PA_TYPE_RTT_JUMP:     return "rtt_jump";
    case WDNP_PA_TYPE_JITTER_SPIKE: return "jitter_spike";
    case WDNP_PA_TYPE_LOSS_ONSET:   return "loss_onset";
    case WDNP_PA_TYPE_RECOVERY:     return "recovery";
    case WDNP_PA_TYPE_MIXED:        return "mixed";
    default:                        return "unknown";
    }
}

/* ============================================================ */
/* Classification                                                */
/* ============================================================ */

static WDNP_PA_SEVERITY nppa_sev_from_z(double z)
{
    if (z >= WDNP_PA_Z_CRITICAL) return WDNP_PA_SEV_CRITICAL;
    if (z >= WDNP_PA_Z_ANOMALY)  return WDNP_PA_SEV_ANOMALY;
    if (z >= WDNP_PA_Z_WARN)     return WDNP_PA_SEV_WARN;
    return WDNP_PA_SEV_NONE;
}

static VOID nppa_classify(WDNP_PATH_ANOMALY *pa, WDNP_PA_FLOW *f, UINT64 now_ms)
{
    double max_z;
    WDNP_PA_TYPE new_type;
    WDNP_PA_SEVERITY new_sev;
    int active_count = 0;

    /* ---- baseline stats ---- */
    nppa_stats(f->RttBaseline, f->RttCount,
                &f->RttMeanUs, &f->RttStdDevUs);
    nppa_stats(f->JitterBaseline, f->JitterCount,
                &f->JitterMeanUs, &f->JitterStdDevUs);
    nppa_stats(f->LossBaseline, f->LossCount,
                &f->LossMeanPct, &f->LossStdDevPct);

    if (f->RttCount < WDNP_PA_MIN_SAMPLES) {
        return;
    }

    /* ---- Z-scores ---- */
    f->RttZScore    = nppa_zscore(f->LastRttUs, f->RttMeanUs, f->RttStdDevUs);
    f->JitterZScore = nppa_zscore(f->LastJitterUs, f->JitterMeanUs, f->JitterStdDevUs);
    f->LossZScore   = nppa_zscore(f->LastLossPct100, f->LossMeanPct, f->LossStdDevPct);

    /* ---- شمارش active signals ---- */
    if (f->RttZScore >= WDNP_PA_Z_WARN)    active_count++;
    if (f->JitterZScore >= WDNP_PA_Z_WARN) active_count++;
    if (f->LossZScore >= WDNP_PA_Z_WARN)   active_count++;

    /* ---- بزرگ‌ترین Z ---- */
    max_z = f->RttZScore;
    new_type = WDNP_PA_TYPE_RTT_JUMP;
    if (f->JitterZScore > max_z) {
        max_z = f->JitterZScore;
        new_type = WDNP_PA_TYPE_JITTER_SPIKE;
    }
    if (f->LossZScore > max_z) {
        max_z = f->LossZScore;
        new_type = WDNP_PA_TYPE_LOSS_ONSET;
    }

    /* ---- severity بر اساس max_z ---- */
    new_sev = nppa_sev_from_z(max_z);

    /* ---- اگه چند تا active هستن → MIXED ---- */
    if (active_count >= 2 && new_sev >= WDNP_PA_SEV_ANOMALY) {
        new_type = WDNP_PA_TYPE_MIXED;
    }

    /* ============================================================ */
    /* ★★ anomaly state transitions + شمارنده‌های سراسری            */
    /* ============================================================ */
    if (new_sev >= WDNP_PA_SEV_ANOMALY) {
        if (f->CurrentSeverity < WDNP_PA_SEV_ANOMALY ||
            f->CurrentType == WDNP_PA_TYPE_NONE) {

            f->AnomalyStartMs = now_ms;
            f->CurrentType    = new_type;
            f->TotalAnomalies++;

            /* ★★ شمارنده‌های سراسری per-type */
            switch (new_type) {
            case WDNP_PA_TYPE_RTT_JUMP:
                InterlockedIncrement64(&pa->TotalRttJumps);
                break;
            case WDNP_PA_TYPE_JITTER_SPIKE:
                InterlockedIncrement64(&pa->TotalJitterSpikes);
                break;
            case WDNP_PA_TYPE_LOSS_ONSET:
                InterlockedIncrement64(&pa->TotalLossOnsets);
                break;
            case WDNP_PA_TYPE_MIXED:
                InterlockedIncrement64(&pa->TotalRttJumps);
                InterlockedIncrement64(&pa->TotalJitterSpikes);
                InterlockedIncrement64(&pa->TotalLossOnsets);
                break;
            default:
                break;
            }

            /* ★★ critical فقط اگه severity بحرانی باشه */
            if (new_sev == WDNP_PA_SEV_CRITICAL) {
                InterlockedIncrement64(&pa->TotalCriticalEvents);
            }
        }
        f->CurrentSeverity = new_sev;

    } else if (f->CurrentSeverity >= WDNP_PA_SEV_ANOMALY &&
               new_sev == WDNP_PA_SEV_NONE &&
               (now_ms - f->LastRecoveryMs) > WDNP_PA_COOLDOWN_MS) {
        /* ---- recovery ---- */
        f->CurrentSeverity = WDNP_PA_SEV_NONE;
        f->CurrentType     = WDNP_PA_TYPE_RECOVERY;
        f->LastRecoveryMs  = now_ms;
        f->TotalRecoveries++;
        InterlockedIncrement64(&pa->TotalRecoveries);

        WdxControlLogAt(CC_LOG_INFO,
            "PA recovery: sp=%u dp=%u after %llums\n",
            f->Key.SrcPort, f->Key.DstPort,
            (unsigned long long)(now_ms - f->AnomalyStartMs));
    } else {
        f->CurrentSeverity = new_sev;
    }

    f->LastClassifyMs = now_ms;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpPathAnomalyInit(WDNP_PATH_ANOMALY *pa, WDNP_CONFIG *cfg)
{
    if (!pa || !cfg) return FALSE;

    WdnpZero(pa, sizeof(*pa));
    pa->Cfg = cfg;

    if ((WDNP_PA_BUCKETS & (WDNP_PA_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&pa->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "PA init: buckets=%u baseline_samples=%u min_samples=%u "
        "z_warn=%.1f z_anomaly=%.1f z_critical=%.1f\n",
        (unsigned)WDNP_PA_BUCKETS,
        (unsigned)WDNP_PA_BASELINE_SAMPLES,
        (unsigned)WDNP_PA_MIN_SAMPLES,
        WDNP_PA_Z_WARN, WDNP_PA_Z_ANOMALY, WDNP_PA_Z_CRITICAL);

    return TRUE;
}

VOID WdnpPathAnomalyDestroy(WDNP_PATH_ANOMALY *pa)
{
    if (!pa) return;
    DeleteCriticalSection(&pa->Lock);
}

/* ============================================================ */
/* On RTT                                                        */
/* ============================================================ */

VOID WdnpPathAnomalyOnRtt(WDNP_PATH_ANOMALY *pa,
                           const WDNP_FLOW_KEY *key,
                           UINT32 rtt_us,
                           UINT64 now_ms)
{
    WDNP_PA_FLOW *f;

    if (!pa || !key || rtt_us == 0) return;

    EnterCriticalSection(&pa->Lock);

    f = nppa_find(pa, key, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&pa->Lock); return; }

    f->LastRttUs  = rtt_us;
    f->LastSeenMs = now_ms;

    f->RttBaseline[f->RttIdx] = rtt_us;
    f->RttIdx = (UINT8)((f->RttIdx + 1) % WDNP_PA_BASELINE_SAMPLES);
    if (f->RttCount < WDNP_PA_BASELINE_SAMPLES) f->RttCount++;

    if (f->LastClassifyMs == 0 ||
        (now_ms - f->LastClassifyMs) > 500ULL) {
        nppa_classify(pa, f, now_ms);
    }

    LeaveCriticalSection(&pa->Lock);
}

/* ============================================================ */
/* On Jitter                                                     */
/* ============================================================ */

VOID WdnpPathAnomalyOnJitter(WDNP_PATH_ANOMALY *pa,
                              const WDNP_FLOW_KEY *key,
                              UINT32 jitter_us,
                              UINT64 now_ms)
{
    WDNP_PA_FLOW *f;

    if (!pa || !key) return;

    EnterCriticalSection(&pa->Lock);

    f = nppa_find(pa, key, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&pa->Lock); return; }

    f->LastJitterUs = jitter_us;
    f->LastSeenMs   = now_ms;

    f->JitterBaseline[f->JitterIdx] = jitter_us;
    f->JitterIdx = (UINT8)((f->JitterIdx + 1) % WDNP_PA_BASELINE_SAMPLES);
    if (f->JitterCount < WDNP_PA_BASELINE_SAMPLES) f->JitterCount++;

    LeaveCriticalSection(&pa->Lock);
}

/* ============================================================ */
/* On Loss                                                       */
/* ============================================================ */

VOID WdnpPathAnomalyOnLoss(WDNP_PATH_ANOMALY *pa,
                            const WDNP_FLOW_KEY *key,
                            UINT32 loss_pct100,
                            UINT64 now_ms)
{
    WDNP_PA_FLOW *f;

    if (!pa || !key) return;

    EnterCriticalSection(&pa->Lock);

    f = nppa_find(pa, key, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&pa->Lock); return; }

    f->LastLossPct100 = loss_pct100;
    f->LastSeenMs     = now_ms;

    f->LossBaseline[f->LossIdx] = loss_pct100;
    f->LossIdx = (UINT8)((f->LossIdx + 1) % WDNP_PA_BASELINE_SAMPLES);
    if (f->LossCount < WDNP_PA_BASELINE_SAMPLES) f->LossCount++;

    LeaveCriticalSection(&pa->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_PA_TYPE WdnpPathAnomalyGetType(WDNP_PATH_ANOMALY *pa,
                                     const WDNP_FLOW_KEY *key)
{
    WDNP_PA_FLOW *f;
    WDNP_PA_TYPE t = WDNP_PA_TYPE_NONE;

    if (!pa || !key) return t;

    EnterCriticalSection(&pa->Lock);
    f = nppa_find(pa, key, /*create=*/FALSE);
    if (f) t = f->CurrentType;
    LeaveCriticalSection(&pa->Lock);
    return t;
}

WDNP_PA_SEVERITY WdnpPathAnomalyGetSeverity(WDNP_PATH_ANOMALY *pa,
                                             const WDNP_FLOW_KEY *key)
{
    WDNP_PA_FLOW *f;
    WDNP_PA_SEVERITY s = WDNP_PA_SEV_NONE;

    if (!pa || !key) return s;

    EnterCriticalSection(&pa->Lock);
    f = nppa_find(pa, key, /*create=*/FALSE);
    if (f) s = f->CurrentSeverity;
    LeaveCriticalSection(&pa->Lock);
    return s;
}

BOOL WdnpPathAnomalyGetFull(WDNP_PATH_ANOMALY *pa,
                             const WDNP_FLOW_KEY *key,
                             WDNP_PA_TYPE *out_type,
                             WDNP_PA_SEVERITY *out_sev,
                             double *out_rtt_z,
                             double *out_jitter_z,
                             double *out_loss_z)
{
    WDNP_PA_FLOW *f;
    BOOL ok = FALSE;

    if (!pa || !key) return FALSE;

    EnterCriticalSection(&pa->Lock);
    f = nppa_find(pa, key, /*create=*/FALSE);
    if (f) {
        if (out_type)     *out_type     = f->CurrentType;
        if (out_sev)      *out_sev      = f->CurrentSeverity;
        if (out_rtt_z)    *out_rtt_z    = f->RttZScore;
        if (out_jitter_z) *out_jitter_z = f->JitterZScore;
        if (out_loss_z)   *out_loss_z   = f->LossZScore;
        ok = TRUE;
    }
    LeaveCriticalSection(&pa->Lock);
    return ok;
}

BOOL WdnpPathAnomalyIsActive(WDNP_PATH_ANOMALY *pa,
                              const WDNP_FLOW_KEY *key)
{
    WDNP_PA_FLOW *f;
    BOOL active = FALSE;

    if (!pa || !key) return FALSE;

    EnterCriticalSection(&pa->Lock);
    f = nppa_find(pa, key, /*create=*/FALSE);
    if (f && f->CurrentSeverity >= WDNP_PA_SEV_ANOMALY) {
        active = TRUE;
    }
    LeaveCriticalSection(&pa->Lock);
    return active;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpPathAnomalyRemoveFlow(WDNP_PATH_ANOMALY *pa,
                                const WDNP_FLOW_KEY *key)
{
    WDNP_PA_FLOW *f;

    if (!pa || !key) return;

    EnterCriticalSection(&pa->Lock);
    f = nppa_find(pa, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (pa->Count > 0) pa->Count--;
    }
    LeaveCriticalSection(&pa->Lock);
}

UINT32 WdnpPathAnomalyCleanupStale(WDNP_PATH_ANOMALY *pa,
                                    UINT64 now_ms,
                                    UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!pa) return 0;

    EnterCriticalSection(&pa->Lock);
    for (i = 0; i < WDNP_PA_BUCKETS; i++) {
        WDNP_PA_FLOW *f = &pa->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (pa->Count > 0) pa->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&pa->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpPathAnomalyStatsJson(WDNP_PATH_ANOMALY *pa)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    UINT32 i;
    UINT32 anomalies = 0, critical = 0;

    if (!pa) return NULL;

    EnterCriticalSection(&pa->Lock);
    flows = pa->Count;
    for (i = 0; i < WDNP_PA_BUCKETS; i++) {
        WDNP_PA_FLOW *f = &pa->Flows[i];
        if (!f->InUse) continue;
        if (f->CurrentSeverity >= WDNP_PA_SEV_ANOMALY) anomalies++;
        if (f->CurrentSeverity == WDNP_PA_SEV_CRITICAL) critical++;
    }
    LeaveCriticalSection(&pa->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"active_anomalies\":%u,"
        "\"critical_anomalies\":%u,"
        "\"total_rtt_jumps\":%lld,"
        "\"total_jitter_spikes\":%lld,"
        "\"total_loss_onsets\":%lld,"
        "\"total_recoveries\":%lld,"
        "\"total_critical\":%lld"
        "}",
        (unsigned)flows,
        (unsigned)anomalies,
        (unsigned)critical,
        (long long)InterlockedCompareExchange64(&pa->TotalRttJumps, 0, 0),
        (long long)InterlockedCompareExchange64(&pa->TotalJitterSpikes, 0, 0),
        (long long)InterlockedCompareExchange64(&pa->TotalLossOnsets, 0, 0),
        (long long)InterlockedCompareExchange64(&pa->TotalRecoveries, 0, 0),
        (long long)InterlockedCompareExchange64(&pa->TotalCriticalEvents, 0, 0));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpPathAnomalyTick(WDNP_PATH_ANOMALY *pa, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 active_count = 0;
    UINT32 critical_count = 0;

    if (!pa) return;

    EnterCriticalSection(&pa->Lock);
    for (i = 0; i < WDNP_PA_BUCKETS; i++) {
        WDNP_PA_FLOW *f = &pa->Flows[i];
        if (!f->InUse) continue;

        if ((now_ms - f->LastClassifyMs) > 1000ULL) {
            nppa_classify(pa, f, now_ms);
        }

        if (f->CurrentSeverity >= WDNP_PA_SEV_ANOMALY) active_count++;
        if (f->CurrentSeverity == WDNP_PA_SEV_CRITICAL) critical_count++;
    }
    LeaveCriticalSection(&pa->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 15000ULL)
        return;
    last_log_ms = now_ms;

    if (active_count > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "PA tick: active=%u critical=%u rtt_jumps=%lld "
            "jitter_spikes=%lld loss_onsets=%lld recoveries=%lld\n",
            (unsigned)active_count,
            (unsigned)critical_count,
            (long long)InterlockedCompareExchange64(&pa->TotalRttJumps, 0, 0),
            (long long)InterlockedCompareExchange64(&pa->TotalJitterSpikes, 0, 0),
            (long long)InterlockedCompareExchange64(&pa->TotalLossOnsets, 0, 0),
            (long long)InterlockedCompareExchange64(&pa->TotalRecoveries, 0, 0));
    }
}