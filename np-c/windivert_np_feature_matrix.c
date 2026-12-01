/*
 * windivert_np_feature_matrix.c
 *
 * ★ Feature Interaction Matrix — implementation ★
 *
 * الگوریتم:
 *   1. برای هر pair (A, B):
 *      - expected = max(delta_A, delta_B)  (بهترین تکی)
 *      - actual   = delta_both
 *      - interaction = (actual - expected) / (|expected| + 0.01)
 *
 *   2. نوع:
 *      - interaction > POS_THRESHOLD → POSITIVE
 *      - interaction < NEG_THRESHOLD → NEGATIVE
 *      - |delta_both| < 0.02 و |delta_a|+|delta_b| > 0.1 → REDUNDANT
 *      - وگرنه NEUTRAL
 *
 *   3. ذخیره در ماتریس upper-triangular
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_feature_matrix.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

/* index در آرایه‌ی pairs — upper triangular */
static UINT32 npfm_pair_index(UINT8 a, UINT8 b)
{
    UINT8 lo, hi;
    if (a == b) return 0xFFFFFFFFu;
    lo = (a < b) ? a : b;
    hi = (a < b) ? b : a;
    /* index = hi*(hi-1)/2 + lo  در ماتریس مثلثی */
    return ((UINT32)hi * (hi - 1)) / 2 + lo;
}

static WDNP_FM_PAIR *npfm_find_pair(WDNP_FEATURE_MATRIX *fm,
                                      UINT8 a, UINT8 b,
                                      BOOL create)
{
    UINT32 idx = npfm_pair_index(a, b);
    UINT32 i;

    if (idx == 0xFFFFFFFFu) return NULL;

    /* جستجو */
    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (p->InUse) {
            UINT32 p_idx = npfm_pair_index(p->FeatureA, p->FeatureB);
            if (p_idx == idx) return p;
        } else if (create) {
            /* اولین slot خالی */
            WdnpZero(p, sizeof(*p));
            p->InUse    = TRUE;
            p->FeatureA = (a < b) ? a : b;
            p->FeatureB = (a < b) ? b : a;
            p->Type     = WDNP_FM_INTER_UNKNOWN;
            fm->Count++;
            return p;
        }
    }

    return NULL;
}

static double npfm_avg(const double *arr, UINT8 count)
{
    UINT8 i;
    double sum = 0;
    if (count == 0) return 0.0;
    for (i = 0; i < count; i++) sum += arr[i];
    return sum / count;
}

static const char *npfm_type_name(WDNP_FM_INTER_TYPE t)
{
    switch (t) {
    case WDNP_FM_INTER_NEUTRAL:   return "neutral";
    case WDNP_FM_INTER_POSITIVE:  return "positive";
    case WDNP_FM_INTER_NEGATIVE:  return "negative";
    case WDNP_FM_INTER_REDUNDANT: return "redundant";
    default:                      return "unknown";
    }
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpFeatureMatrixInit(WDNP_FEATURE_MATRIX *fm, WDNP_CONFIG *cfg)
{
    if (!fm || !cfg) return FALSE;

    WdnpZero(fm, sizeof(*fm));
    fm->Cfg = cfg;
    fm->Enabled = TRUE;

    InitializeCriticalSection(&fm->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "FM init: max_features=%u max_pairs=%u neg_thresh=%.2f "
        "pos_thresh=%.2f\n",
        (unsigned)WDNP_FM_MAX_FEATURES,
        (unsigned)(WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2),
        WDNP_FM_NEG_THRESHOLD,
        WDNP_FM_POS_THRESHOLD);

    return TRUE;
}

VOID WdnpFeatureMatrixDestroy(WDNP_FEATURE_MATRIX *fm)
{
    if (!fm) return;
    DeleteCriticalSection(&fm->Lock);
}

/* ============================================================ */
/* Record pair sample                                            */
/* ============================================================ */

VOID WdnpFeatureMatrixRecordPair(WDNP_FEATURE_MATRIX *fm,
                                  WDNP_FS_FEATURE_ID id_a,
                                  WDNP_FS_FEATURE_ID id_b,
                                  double delta,
                                  double single_a,
                                  double single_b,
                                  UINT64 now_ms)
{
    WDNP_FM_PAIR *pair;

    if (!fm || !fm->Enabled) return;
    if (id_a == id_b) return;
    if (id_a >= WDNP_FM_MAX_FEATURES) return;
    if (id_b >= WDNP_FM_MAX_FEATURES) return;

    EnterCriticalSection(&fm->Lock);

    pair = npfm_find_pair(fm, (UINT8)id_a, (UINT8)id_b, /*create=*/TRUE);
    if (!pair) {
        LeaveCriticalSection(&fm->Lock);
        return;
    }

    /* push delta */
    pair->DeltaBoth[pair->DeltaIdx] = delta;
    pair->DeltaIdx = (UINT8)((pair->DeltaIdx + 1) % WDNP_FM_SAMPLES);
    if (pair->DeltaCount < WDNP_FM_SAMPLES) pair->DeltaCount++;

    pair->SamplesBoth++;

    /* EWMA از delta تک‌ها */
    if (pair->AvgDeltaA == 0.0) {
        pair->AvgDeltaA = single_a;
    } else {
        pair->AvgDeltaA = 0.95 * pair->AvgDeltaA + 0.05 * single_a;
    }
    if (pair->AvgDeltaB == 0.0) {
        pair->AvgDeltaB = single_b;
    } else {
        pair->AvgDeltaB = 0.95 * pair->AvgDeltaB + 0.05 * single_b;
    }

    (VOID)now_ms;

    LeaveCriticalSection(&fm->Lock);
}

/* ============================================================ */
/* Recompute all pairs                                           */
/* ============================================================ */

VOID WdnpFeatureMatrixRecomputeAll(WDNP_FEATURE_MATRIX *fm,
                                     UINT64 now_ms)
{
    UINT32 i;

    if (!fm || !fm->Enabled) return;

    EnterCriticalSection(&fm->Lock);

    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (!p->InUse) continue;
        if (p->DeltaCount < 3) continue;

        /* میانگین delta با هر دو */
        p->AvgDeltaBoth = npfm_avg(p->DeltaBoth, p->DeltaCount);

        /* بهترین تک */
        double best_single = p->AvgDeltaA;
        if (p->AvgDeltaB > best_single) best_single = p->AvgDeltaB;

        /* interaction score */
        double denom = fabs(best_single) + 0.01;
        double interaction = (p->AvgDeltaBoth - best_single) / denom;

        p->InteractionScore = interaction;

        /* نوع */
        WDNP_FM_INTER_TYPE new_type;

        if (interaction > WDNP_FM_POS_THRESHOLD) {
            new_type = WDNP_FM_INTER_POSITIVE;
        } else if (interaction < WDNP_FM_NEG_THRESHOLD) {
            new_type = WDNP_FM_INTER_NEGATIVE;
        } else {
            /* redundant detection:
             * اگه هر تک delta قابل توجه باشه ولی ترکیب تقریباً صفر */
            double single_mag = fabs(p->AvgDeltaA) + fabs(p->AvgDeltaB);
            double both_mag   = fabs(p->AvgDeltaBoth);

            if (single_mag > 0.1 && both_mag < 0.05) {
                new_type = WDNP_FM_INTER_REDUNDANT;
            } else if (fabs(interaction) < 0.05) {
                new_type = WDNP_FM_INTER_NEUTRAL;
            } else {
                new_type = WDNP_FM_INTER_NEUTRAL;
            }
        }

        /* log change */
        if (new_type != p->Type) {
            WdxControlLogAt(CC_LOG_INFO,
                "FM inter: [%s × %s] %s → %s "
                "(delta_a=%.3f delta_b=%.3f delta_both=%.3f score=%.3f)\n",
                WdnpFeatureScorerName((WDNP_FS_FEATURE_ID)p->FeatureA),
                WdnpFeatureScorerName((WDNP_FS_FEATURE_ID)p->FeatureB),
                npfm_type_name(p->Type),
                npfm_type_name(new_type),
                p->AvgDeltaA,
                p->AvgDeltaB,
                p->AvgDeltaBoth,
                interaction);

            if (new_type == WDNP_FM_INTER_NEGATIVE) {
                InterlockedIncrement64(&fm->TotalNegativeFound);
            }
            if (new_type == WDNP_FM_INTER_REDUNDANT) {
                InterlockedIncrement64(&fm->TotalRedundantFound);
            }

            p->Type = new_type;
            p->LastChangeMs = now_ms;
        }

        p->LastEvalMs = now_ms;
        p->TotalEvaluations++;
    }

    InterlockedIncrement64(&fm->TotalEvaluations);

    LeaveCriticalSection(&fm->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_FM_INTER_TYPE WdnpFeatureMatrixGetPairType(WDNP_FEATURE_MATRIX *fm,
                                                  WDNP_FS_FEATURE_ID id_a,
                                                  WDNP_FS_FEATURE_ID id_b)
{
    WDNP_FM_PAIR *p;
    WDNP_FM_INTER_TYPE t = WDNP_FM_INTER_UNKNOWN;

    if (!fm) return t;

    EnterCriticalSection(&fm->Lock);
    p = npfm_find_pair(fm, (UINT8)id_a, (UINT8)id_b, /*create=*/FALSE);
    if (p) t = p->Type;
    LeaveCriticalSection(&fm->Lock);
    return t;
}

double WdnpFeatureMatrixGetInteractionScore(WDNP_FEATURE_MATRIX *fm,
                                              WDNP_FS_FEATURE_ID id_a,
                                              WDNP_FS_FEATURE_ID id_b)
{
    WDNP_FM_PAIR *p;
    double v = 0.0;

    if (!fm) return 0.0;

    EnterCriticalSection(&fm->Lock);
    p = npfm_find_pair(fm, (UINT8)id_a, (UINT8)id_b, /*create=*/FALSE);
    if (p) v = p->InteractionScore;
    LeaveCriticalSection(&fm->Lock);
    return v;
}

UINT32 WdnpFeatureMatrixGetNegativePairs(WDNP_FEATURE_MATRIX *fm,
                                           UINT8 *out_a,
                                           UINT8 *out_b,
                                           UINT32 max_out)
{
    UINT32 i, n = 0;

    if (!fm || !out_a || !out_b || max_out == 0) return 0;

    EnterCriticalSection(&fm->Lock);
    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2 && n < max_out; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (!p->InUse) continue;
        if (p->Type == WDNP_FM_INTER_NEGATIVE) {
            out_a[n] = p->FeatureA;
            out_b[n] = p->FeatureB;
            n++;
        }
    }
    LeaveCriticalSection(&fm->Lock);
    return n;
}

UINT32 WdnpFeatureMatrixGetRedundantPairs(WDNP_FEATURE_MATRIX *fm,
                                           UINT8 *out_a,
                                           UINT8 *out_b,
                                           UINT32 max_out)
{
    UINT32 i, n = 0;

    if (!fm || !out_a || !out_b || max_out == 0) return 0;

    EnterCriticalSection(&fm->Lock);
    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2 && n < max_out; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (!p->InUse) continue;
        if (p->Type == WDNP_FM_INTER_REDUNDANT) {
            out_a[n] = p->FeatureA;
            out_b[n] = p->FeatureB;
            n++;
        }
    }
    LeaveCriticalSection(&fm->Lock);
    return n;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpFeatureMatrixStatsJson(WDNP_FEATURE_MATRIX *fm)
{
    char *buf;
    SIZE_T cap = 2048;
    int n;
    UINT32 i;
    UINT32 written = 0;
    UINT32 pairs_count = 0;
    UINT32 neg = 0, pos = 0, red = 0;

    if (!fm) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&fm->Lock);

    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (!p->InUse) continue;
        pairs_count++;
        switch (p->Type) {
        case WDNP_FM_INTER_NEGATIVE:  neg++; break;
        case WDNP_FM_INTER_POSITIVE:  pos++; break;
        case WDNP_FM_INTER_REDUNDANT: red++; break;
        default: break;
        }
    }

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"pairs_tracked\":%u,"
        "\"negative_pairs\":%u,"
        "\"positive_pairs\":%u,"
        "\"redundant_pairs\":%u,"
        "\"total_evaluations\":%lld,"
        "\"total_negative_found\":%lld,"
        "\"total_redundant_found\":%lld,"
        "\"pairs\":[",
        fm->Enabled ? "true" : "false",
        (unsigned)pairs_count,
        (unsigned)neg, (unsigned)pos, (unsigned)red,
        (long long)InterlockedCompareExchange64(&fm->TotalEvaluations, 0, 0),
        (long long)InterlockedCompareExchange64(&fm->TotalNegativeFound, 0, 0),
        (long long)InterlockedCompareExchange64(&fm->TotalRedundantFound, 0, 0));

    if (n < 0) {
        LeaveCriticalSection(&fm->Lock);
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    written = (UINT32)n;

    /* فقط pairهای غیر neutral رو لیست کن */
    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (!p->InUse) continue;
        if (p->Type == WDNP_FM_INTER_UNKNOWN ||
            p->Type == WDNP_FM_INTER_NEUTRAL) continue;

        int m = _snprintf_s(buf + written, cap - written, _TRUNCATE,
            "%s{"
            "\"a\":\"%s\","
            "\"b\":\"%s\","
            "\"type\":\"%s\","
            "\"score\":%.3f"
            "}",
            (written > 0 && buf[written-1] != '[') ? "," : "",
            WdnpFeatureScorerName((WDNP_FS_FEATURE_ID)p->FeatureA),
            WdnpFeatureScorerName((WDNP_FS_FEATURE_ID)p->FeatureB),
            npfm_type_name(p->Type),
            p->InteractionScore);

        if (m < 0) break;
        written += (UINT32)m;
    }

    {
        int m = _snprintf_s(buf + written, cap - written, _TRUNCATE, "]}");
        if (m > 0) written += (UINT32)m;
    }

    LeaveCriticalSection(&fm->Lock);

    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpFeatureMatrixTick(WDNP_FEATURE_MATRIX *fm, UINT64 now_ms)
{
    static UINT64 last_recompute_ms = 0;
    static UINT64 last_log_ms = 0;
    UINT32 neg_count = 0;
    UINT32 i;

    if (!fm) return;

    /* recompute هر 15s */
    if (last_recompute_ms == 0 ||
        (now_ms - last_recompute_ms) >= 15000ULL) {
        last_recompute_ms = now_ms;
        WdnpFeatureMatrixRecomputeAll(fm, now_ms);
    }

    /* log هر 30s */
    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL)
        return;
    last_log_ms = now_ms;

    EnterCriticalSection(&fm->Lock);
    for (i = 0; i < WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2; i++) {
        WDNP_FM_PAIR *p = &fm->Pairs[i];
        if (!p->InUse) continue;
        if (p->Type == WDNP_FM_INTER_NEGATIVE) neg_count++;
    }
    LeaveCriticalSection(&fm->Lock);

    if (neg_count > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "FM tick: negative_pairs=%u total_neg=%lld total_redundant=%lld\n",
            (unsigned)neg_count,
            (long long)InterlockedCompareExchange64(&fm->TotalNegativeFound, 0, 0),
            (long long)InterlockedCompareExchange64(&fm->TotalRedundantFound, 0, 0));
    }
}