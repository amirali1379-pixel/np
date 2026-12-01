/*
 * windivert_np_feature_score.c
 *
 * ★ Per-Feature Benefit Scorer — implementation ★
 *
 * الگوریتم:
 *   1. هر feature یک entry داره با:
 *      - baseline (قبل از فعال‌سازی)
 *      - current value (مقدار فعلی metric)
 *      - delta history
 *
 *   2. delta = (baseline - current) اگه lower_is_better
 *              (current - baseline) اگه higher_is_better
 *
 *   3. avg_delta = میانگین delta history
 *
 *   4. benefit_score = sigmoid(avg_delta / scale) × 100
 *      که scale بستگی به metric داره
 *
 *   5. status:
 *        benefit >= 70  → PROMOTE
 *        benefit >= 40  → KEEP
 *        benefit >= 20  → WEAK
 *        benefit < 20   → DISABLE (اگه config اجازه بده)
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_feature_score.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Feature names                                                 */
/* ============================================================ */

const char *WdnpFeatureScorerName(WDNP_FS_FEATURE_ID id)
{
    switch (id) {
    case WDNP_FS_FEAT_FEC:          return "fec";
    case WDNP_FS_FEAT_SHAPER:       return "shaper";
    case WDNP_FS_FEAT_BBR:          return "bbr";
    case WDNP_FS_FEAT_ECN:          return "ecn";
    case WDNP_FS_FEAT_QUEUE:        return "queue";
    case WDNP_FS_FEAT_DEDUP:        return "dedup";
    case WDNP_FS_FEAT_DEADLINE:     return "deadline";
    case WDNP_FS_FEAT_FAIRNESS:     return "fairness";
    case WDNP_FS_FEAT_PACING:       return "pacing";
    case WDNP_FS_FEAT_FINGERPRINT:  return "fingerprint";
    case WDNP_FS_FEAT_CADENCE:      return "cadence";
    case WDNP_FS_FEAT_LOSS_CLASS:   return "loss_class";
    case WDNP_FS_FEAT_PATH_ANOMALY: return "path_anomaly";
    default:                        return "unknown";
    }
}

static const char *npfs_status_name(WDNP_FS_STATUS s)
{
    switch (s) {
    case WDNP_FS_STATUS_KEEP:    return "keep";
    case WDNP_FS_STATUS_WEAK:    return "weak";
    case WDNP_FS_STATUS_DISABLE: return "disable";
    case WDNP_FS_STATUS_PROMOTE: return "promote";
    default:                     return "unknown";
    }
}

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static WDNP_FS_ENTRY *npfs_find(WDNP_FEATURE_SCORER *fs,
                                 WDNP_FS_FEATURE_ID id)
{
    UINT32 i;
    for (i = 0; i < WDNP_FS_MAX_FEATURES; i++) {
        if (fs->Features[i].InUse && fs->Features[i].Id == id)
            return &fs->Features[i];
    }
    return NULL;
}

/* sigmoid mapping: delta → benefit 0..100 */
static UINT8 npfs_benefit_from_delta(double avg_delta, double scale)
{
    double x, sigmoid;
    if (scale <= 0.0) scale = 1.0;
    x = avg_delta / scale;

    sigmoid = 1.0 / (1.0 + exp(-x));

    /* ★★ دو شاخه یکسان بودن — حذف شدن */
    return (UINT8)(sigmoid * 100.0);
}

/* مقیاس پیش‌فرض per feature */
static double npfs_default_scale(WDNP_FS_FEATURE_ID id)
{
    switch (id) {
    case WDNP_FS_FEAT_FEC:
    case WDNP_FS_FEAT_ECN:
    case WDNP_FS_FEAT_LOSS_CLASS:
        return 0.5;      /* loss rate changes: 0.5% = meaningful */
    case WDNP_FS_FEAT_SHAPER:
    case WDNP_FS_FEAT_BBR:
    case WDNP_FS_FEAT_PACING:
        return 20.0;     /* ms changes */
    case WDNP_FS_FEAT_QUEUE:
        return 5.0;      /* queue delay ms */
    case WDNP_FS_FEAT_DEADLINE:
    case WDNP_FS_FEAT_FAIRNESS:
        return 10.0;     /* % changes */
    case WDNP_FS_FEAT_DEDUP:
    case WDNP_FS_FEAT_FINGERPRINT:
    case WDNP_FS_FEAT_CADENCE:
    case WDNP_FS_FEAT_PATH_ANOMALY:
        return 1.0;      /* unitless */
    default:
        return 1.0;
    }
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpFeatureScorerInit(WDNP_FEATURE_SCORER *fs, WDNP_CONFIG *cfg)
{
    if (!fs || !cfg) return FALSE;

    WdnpZero(fs, sizeof(*fs));
    fs->Cfg = cfg;
    fs->Enabled = TRUE;
    fs->AutoDisableWeak = FALSE;   /* default: فقط recommend */

    InitializeCriticalSection(&fs->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "FS init: max_features=%u auto_disable=%s\n",
        (unsigned)WDNP_FS_MAX_FEATURES,
        fs->AutoDisableWeak ? "yes" : "no");

    return TRUE;
}

VOID WdnpFeatureScorerDestroy(WDNP_FEATURE_SCORER *fs)
{
    if (!fs) return;
    DeleteCriticalSection(&fs->Lock);
}

/* ============================================================ */
/* Register                                                     */
/* ============================================================ */

VOID WdnpFeatureScorerRegister(WDNP_FEATURE_SCORER *fs,
                                WDNP_FS_FEATURE_ID id,
                                const char *name,
                                BOOL currently_enabled)
{
    WDNP_FS_ENTRY *e;
    UINT32 i;
    UINT64 now_ms;

    if (!fs) return;
    if (id >= WDNP_FS_FEAT_COUNT) return;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&fs->Lock);

    /* اگه قبلاً register شده، فقط update کن */
    e = npfs_find(fs, id);
    if (e) {
        e->Name             = name ? name : WdnpFeatureScorerName(id);
        e->CurrentlyEnabled = currently_enabled;
        LeaveCriticalSection(&fs->Lock);
        return;
    }

    /* پیدا کردن slot خالی */
    for (i = 0; i < WDNP_FS_MAX_FEATURES; i++) {
        if (!fs->Features[i].InUse) {
            e = &fs->Features[i];
            WdnpZero(e, sizeof(*e));
            e->InUse            = TRUE;
            e->Id               = id;
            e->Name             = name ? name : WdnpFeatureScorerName(id);
            e->CurrentlyEnabled = currently_enabled;
            e->EnableTimeMs     = currently_enabled ? now_ms : 0;
            e->LastUpdateMs     = now_ms;
            e->Status           = WDNP_FS_STATUS_UNKNOWN;
            e->BenefitScore     = 50;   /* neutral */
            fs->Count++;

            WdxControlLogAt(CC_LOG_TRACE,
                "FS register: id=%u name=%s enabled=%d\n",
                (unsigned)id, e->Name, currently_enabled);
            break;
        }
    }

    LeaveCriticalSection(&fs->Lock);
}

/* ============================================================ */
/* Set Baseline                                                  */
/* ============================================================ */

VOID WdnpFeatureScorerSetBaseline(WDNP_FEATURE_SCORER *fs,
                                   WDNP_FS_FEATURE_ID id,
                                   double baseline_value,
                                   UINT64 now_ms)
{
    WDNP_FS_ENTRY *e;

    if (!fs) return;

    EnterCriticalSection(&fs->Lock);
    e = npfs_find(fs, id);
    if (e) {
        e->BaselineValue = baseline_value;
        e->BaselineSetMs = now_ms;
        e->HasBaseline   = TRUE;
        e->LastUpdateMs  = now_ms;
    }
    LeaveCriticalSection(&fs->Lock);
}

/* ============================================================ */
/* Record sample                                                 */
/* ============================================================ */

VOID WdnpFeatureScorerRecord(WDNP_FEATURE_SCORER *fs,
                              WDNP_FS_FEATURE_ID id,
                              double value,
                              BOOL lower_is_better,
                              UINT64 now_ms)
{
    WDNP_FS_ENTRY *e;
    double delta;

    if (!fs || !fs->Enabled) return;

    EnterCriticalSection(&fs->Lock);

    e = npfs_find(fs, id);
    if (!e) {
        LeaveCriticalSection(&fs->Lock);
        return;
    }

    e->CurrentValue = value;
    e->LastUpdateMs = now_ms;
    e->SamplesCount++;

    /* اگه baseline نداریم، این sample رو baseline بذار */
    if (!e->HasBaseline) {
        e->BaselineValue = value;
        e->BaselineSetMs = now_ms;
        e->HasBaseline   = TRUE;
        LeaveCriticalSection(&fs->Lock);
        return;
    }

    /* delta */
    if (lower_is_better) {
        delta = e->BaselineValue - value;   /* کاهش = مثبت */
    } else {
        delta = value - e->BaselineValue;   /* افزایش = مثبت */
    }

    /* push to history */
    e->DeltaHistory[e->DeltaIdx] = delta;
    e->DeltaIdx = (UINT8)((e->DeltaIdx + 1) % WDNP_FS_HISTORY);
    if (e->DeltaCount < WDNP_FS_HISTORY) e->DeltaCount++;

    LeaveCriticalSection(&fs->Lock);
}

/* ============================================================ */
/* Set enabled                                                   */
/* ============================================================ */

VOID WdnpFeatureScorerSetEnabled(WDNP_FEATURE_SCORER *fs,
                                  WDNP_FS_FEATURE_ID id,
                                  BOOL enabled,
                                  UINT64 now_ms)
{
    WDNP_FS_ENTRY *e;

    if (!fs) return;

    EnterCriticalSection(&fs->Lock);
    e = npfs_find(fs, id);
    if (e) {
        if (e->CurrentlyEnabled != enabled) {
            e->CurrentlyEnabled = enabled;
            if (enabled) {
                e->EnableTimeMs = now_ms;
                /* baseline جدید = مقدار فعلی */
                e->BaselineValue = e->CurrentValue;
                e->BaselineSetMs = now_ms;
                e->HasBaseline   = TRUE;
                /* reset delta history */
                e->DeltaIdx   = 0;
                e->DeltaCount = 0;
            } else {
                e->DisableTimeMs = now_ms;
            }

            WdxControlLogAt(CC_LOG_INFO,
                "FS toggle: %s → %s\n",
                e->Name, enabled ? "enabled" : "disabled");
        }
    }
    LeaveCriticalSection(&fs->Lock);
}

/* ============================================================ */
/* Recompute benefit                                             */
/* ============================================================ */

VOID WdnpFeatureScorerRecomputeAll(WDNP_FEATURE_SCORER *fs,
                                    UINT64 now_ms)
{
    UINT32 i;

    if (!fs || !fs->Enabled) return;

    EnterCriticalSection(&fs->Lock);

    for (i = 0; i < WDNP_FS_MAX_FEATURES; i++) {
        WDNP_FS_ENTRY *e = &fs->Features[i];
        if (!e->InUse) continue;

        /* فقط اگه data کافی داریم */
        if (e->DeltaCount < 3) continue;

        /* محاسبه‌ی میانگین delta */
        {
            UINT8 j;
            double sum = 0;
            for (j = 0; j < e->DeltaCount; j++) {
                sum += e->DeltaHistory[j];
            }
            e->AvgDelta = sum / e->DeltaCount;
        }

        /* benefit از sigmoid */
        {
            double scale = npfs_default_scale(e->Id);
            e->BenefitScore = npfs_benefit_from_delta(e->AvgDelta, scale);
        }

        /* status */
        {
            WDNP_FS_STATUS new_status;

            if (e->BenefitScore >= WDNP_FS_BENEFIT_PROMOTE) {
                new_status = WDNP_FS_STATUS_PROMOTE;
            } else if (e->BenefitScore >= WDNP_FS_BENEFIT_KEEP) {
                new_status = WDNP_FS_STATUS_KEEP;
            } else if (e->BenefitScore >= WDNP_FS_BENEFIT_WEAK) {
                new_status = WDNP_FS_STATUS_WEAK;
            } else {
                new_status = WDNP_FS_STATUS_DISABLE;
            }

            if (new_status != e->Status) {
                WdxControlLogAt(CC_LOG_INFO,
                    "FS status: %s %s → %s (benefit=%u avg_delta=%.3f "
                    "samples=%llu)\n",
                    e->Name,
                    npfs_status_name(e->Status),
                    npfs_status_name(new_status),
                    (unsigned)e->BenefitScore,
                    e->AvgDelta,
                    (unsigned long long)e->SamplesCount);

                e->Status = new_status;
                e->StatusChangedMs = now_ms;
                InterlockedIncrement64(&fs->TotalStatusChanges);

                /* recommendation */
                if (new_status == WDNP_FS_STATUS_DISABLE) {
                    e->RecommendDisable = TRUE;
                    e->RecommendPromote = FALSE;
                    InterlockedIncrement64(&fs->TotalRecommendations);
                } else if (new_status == WDNP_FS_STATUS_PROMOTE) {
                    e->RecommendPromote = TRUE;
                    e->RecommendDisable = FALSE;
                } else {
                    e->RecommendDisable = FALSE;
                    e->RecommendPromote = FALSE;
                }
            }
        }
    }

    InterlockedIncrement64(&fs->TotalEvaluations);
    LeaveCriticalSection(&fs->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

UINT8 WdnpFeatureScorerGetBenefit(WDNP_FEATURE_SCORER *fs,
                                   WDNP_FS_FEATURE_ID id)
{
    WDNP_FS_ENTRY *e;
    UINT8 v = 50;

    if (!fs) return 0;

    EnterCriticalSection(&fs->Lock);
    e = npfs_find(fs, id);
    if (e) v = e->BenefitScore;
    LeaveCriticalSection(&fs->Lock);
    return v;
}

WDNP_FS_STATUS WdnpFeatureScorerGetStatus(WDNP_FEATURE_SCORER *fs,
                                           WDNP_FS_FEATURE_ID id)
{
    WDNP_FS_ENTRY *e;
    WDNP_FS_STATUS s = WDNP_FS_STATUS_UNKNOWN;

    if (!fs) return s;

    EnterCriticalSection(&fs->Lock);
    e = npfs_find(fs, id);
    if (e) s = e->Status;
    LeaveCriticalSection(&fs->Lock);
    return s;
}

UINT32 WdnpFeatureScorerGetDisableCandidates(WDNP_FEATURE_SCORER *fs,
                                              WDNP_FS_FEATURE_ID *out_ids,
                                              UINT32 max_out)
{
    UINT32 i, n = 0;

    if (!fs || !out_ids || max_out == 0) return 0;

    EnterCriticalSection(&fs->Lock);
    for (i = 0; i < WDNP_FS_MAX_FEATURES && n < max_out; i++) {
        WDNP_FS_ENTRY *e = &fs->Features[i];
        if (!e->InUse) continue;
        if (e->RecommendDisable && e->CurrentlyEnabled) {
            out_ids[n++] = e->Id;
        }
    }
    LeaveCriticalSection(&fs->Lock);
    return n;
}

UINT32 WdnpFeatureScorerGetPromoteCandidates(WDNP_FEATURE_SCORER *fs,
                                              WDNP_FS_FEATURE_ID *out_ids,
                                              UINT32 max_out)
{
    UINT32 i, n = 0;

    if (!fs || !out_ids || max_out == 0) return 0;

    EnterCriticalSection(&fs->Lock);
    for (i = 0; i < WDNP_FS_MAX_FEATURES && n < max_out; i++) {
        WDNP_FS_ENTRY *e = &fs->Features[i];
        if (!e->InUse) continue;
        if (e->RecommendPromote) {
            out_ids[n++] = e->Id;
        }
    }
    LeaveCriticalSection(&fs->Lock);
    return n;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpFeatureScorerStatsJson(WDNP_FEATURE_SCORER *fs)
{
    char *buf;
    SIZE_T cap = 2048;
    int n;
    UINT32 i;
    UINT32 written = 0;
    UINT32 registered = 0;

    if (!fs) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&fs->Lock);

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"auto_disable_weak\":%s,"
        "\"count\":%u,"
        "\"evaluations\":%lld,"
        "\"status_changes\":%lld,"
        "\"recommendations\":%lld,"
        "\"features\":[",
        fs->Enabled ? "true" : "false",
        fs->AutoDisableWeak ? "true" : "false",
        (unsigned)fs->Count,
        (long long)InterlockedCompareExchange64(&fs->TotalEvaluations, 0, 0),
        (long long)InterlockedCompareExchange64(&fs->TotalStatusChanges, 0, 0),
        (long long)InterlockedCompareExchange64(&fs->TotalRecommendations, 0, 0));

    if (n < 0) { LeaveCriticalSection(&fs->Lock);
                 HeapFree(GetProcessHeap(), 0, buf); return NULL; }

    for (i = 0; i < WDNP_FS_MAX_FEATURES; i++) {
        WDNP_FS_ENTRY *e = &fs->Features[i];
        int m;
        if (!e->InUse) continue;
        registered++;

        m = _snprintf_s(buf + written, cap - written, _TRUNCATE,
            "%s{"
            "\"id\":%u,"
            "\"name\":\"%s\","
            "\"enabled\":%s,"
            "\"benefit\":%u,"
            "\"status\":\"%s\","
            "\"avg_delta\":%.4f,"
            "\"samples\":%llu"
            "}",
            (written > 0) ? "," : "",
            (unsigned)e->Id,
            e->Name ? e->Name : "?",
            e->CurrentlyEnabled ? "true" : "false",
            (unsigned)e->BenefitScore,
            npfs_status_name(e->Status),
            e->AvgDelta,
            (unsigned long long)e->SamplesCount);

        if (m < 0) break;
        written += (UINT32)m;
    }

    {
        int m = _snprintf_s(buf + written, cap - written, _TRUNCATE, "]}");
        if (m > 0) written += (UINT32)m;
    }

    (VOID)registered;
    LeaveCriticalSection(&fs->Lock);

    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpFeatureScorerTick(WDNP_FEATURE_SCORER *fs, UINT64 now_ms)
{
    static UINT64 last_recompute_ms = 0;
    static UINT64 last_log_ms = 0;
    UINT32 weak_count = 0;
    UINT32 disable_count = 0;
    UINT32 promote_count = 0;
    UINT32 i;

    if (!fs) return;

    /* recompute هر 10s */
    if (last_recompute_ms == 0 ||
        (now_ms - last_recompute_ms) >= WDNP_FS_MIN_EVAL_TIME_MS) {
        last_recompute_ms = now_ms;
        WdnpFeatureScorerRecomputeAll(fs, now_ms);
    }

    /* log summary هر 30s */
    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL)
        return;
    last_log_ms = now_ms;

    EnterCriticalSection(&fs->Lock);
    for (i = 0; i < WDNP_FS_MAX_FEATURES; i++) {
        WDNP_FS_ENTRY *e = &fs->Features[i];
        if (!e->InUse) continue;
        switch (e->Status) {
        case WDNP_FS_STATUS_WEAK:    weak_count++; break;
        case WDNP_FS_STATUS_DISABLE: disable_count++; break;
        case WDNP_FS_STATUS_PROMOTE: promote_count++; break;
        default: break;
        }
    }
    LeaveCriticalSection(&fs->Lock);

    if (weak_count > 0 || disable_count > 0 || promote_count > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "FS tick: weak=%u disable_recommended=%u promote=%u "
            "evaluations=%lld\n",
            (unsigned)weak_count,
            (unsigned)disable_count,
            (unsigned)promote_count,
            (long long)InterlockedCompareExchange64(&fs->TotalEvaluations, 0, 0));
    }
}