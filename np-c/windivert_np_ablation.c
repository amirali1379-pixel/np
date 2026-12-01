/*
 * windivert_np_ablation.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_ablation.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

const char *WdnpAblationStateName(WDNP_AB_STATE s)
{
    switch (s) {
    case WDNP_AB_STATE_IDLE:       return "idle";
    case WDNP_AB_STATE_ABLATING:   return "ablating";
    case WDNP_AB_STATE_EVALUATING: return "evaluating";
    default:                       return "unknown";
    }
}

static WDNP_AB_CANDIDATE *npab_find(WDNP_ABLATION *ab, WDNP_FS_FEATURE_ID id)
{
    UINT32 i;
    for (i = 0; i < ab->CandidateCount; i++) {
        if (ab->Candidates[i].Id == id) return &ab->Candidates[i];
    }
    return NULL;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpAblationInit(WDNP_ABLATION *ab, WDNP_CONFIG *cfg)
{
    if (!ab || !cfg) return FALSE;
    WdnpZero(ab, sizeof(*ab));
    ab->Cfg = cfg;
    ab->Enabled = cfg->AblationCfg.Enabled;
    ab->State = WDNP_AB_STATE_IDLE;
    ab->StateStartMs = WdnpNowMs();
    InitializeCriticalSection(&ab->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "AB init: interval=%llums ablation=%llums enabled=%d\n",
        (unsigned long long)WDNP_AB_INTERVAL_MS,
        (unsigned long long)WDNP_AB_ABLATION_MS,
        ab->Enabled);

    return TRUE;
}

VOID WdnpAblationDestroy(WDNP_ABLATION *ab)
{
    if (!ab) return;
    DeleteCriticalSection(&ab->Lock);
}

/* ============================================================ */
/* Register candidate                                            */
/* ============================================================ */

VOID WdnpAblationRegisterCandidate(WDNP_ABLATION *ab,
                                    WDNP_FS_FEATURE_ID id,
                                    BOOL can_toggle)
{
    if (!ab) return;
    if (id >= WDNP_FS_FEAT_COUNT) return;
    if (ab->CandidateCount >= WDNP_FS_FEAT_COUNT) return;

    EnterCriticalSection(&ab->Lock);
    ab->Candidates[ab->CandidateCount].Id = id;
    ab->Candidates[ab->CandidateCount].CanToggle = can_toggle;
    ab->Candidates[ab->CandidateCount].TestCount = 0;
    ab->Candidates[ab->CandidateCount].ConfirmedBeneficial = 0;
    ab->Candidates[ab->CandidateCount].ConfirmedHarmful = 0;
    ab->Candidates[ab->CandidateCount].AvgDelta = 0.0;
    ab->CandidateCount++;
    LeaveCriticalSection(&ab->Lock);

    WdxControlLogAt(CC_LOG_TRACE,
        "AB register: %s toggle=%d\n",
        WdnpFeatureScorerName(id), can_toggle);
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

BOOL WdnpAblationTick(WDNP_ABLATION *ab,
                       double current_score,
                       UINT64 now_ms,
                       WDNP_FS_FEATURE_ID *out_feature_to_disable,
                       WDNP_FS_FEATURE_ID *out_feature_to_enable)
{
    UINT64 elapsed;
    WDNP_AB_CANDIDATE *cand;

    if (out_feature_to_disable) *out_feature_to_disable = (WDNP_FS_FEATURE_ID)0xFF;
    if (out_feature_to_enable)  *out_feature_to_enable  = (WDNP_FS_FEATURE_ID)0xFF;

    if (!ab || !ab->Enabled) return FALSE;
    if (ab->CandidateCount == 0) return FALSE;

    elapsed = now_ms - ab->StateStartMs;

    switch (ab->State) {
    case WDNP_AB_STATE_IDLE:
        /* وقت شروع تست جدید؟ */
        if (ab->LastTestStartMs != 0 &&
            (now_ms - ab->LastTestStartMs) < WDNP_AB_INTERVAL_MS) {
            return FALSE;
        }

        /* candidate بعدی */
        EnterCriticalSection(&ab->Lock);
        {
            UINT32 idx = ab->CurrentCandidateIdx;
            UINT32 start_idx = idx;

            /* پیدا کردن candidate که قابل toggle هست */
            do {
                if (ab->Candidates[idx].CanToggle) {
                    cand = &ab->Candidates[idx];
                    break;
                }
                idx = (idx + 1) % ab->CandidateCount;
            } while (idx != start_idx);

            if (!cand || idx == start_idx) {
                LeaveCriticalSection(&ab->Lock);
                return FALSE;
            }

            ab->CurrentCandidateIdx = (idx + 1) % ab->CandidateCount;

            /* ذخیره baseline */
            ab->BaselineScore      = current_score;
            ab->BaselineSamples    = 1;
            ab->AblationScore      = 0.0;
            ab->AblationSamples    = 0;
            ab->CurrentFeatureId   = cand->Id;
            ab->CurrentFeatureOldState = TRUE;   /* فرض که الان روشنه */

            ab->State = WDNP_AB_STATE_ABLATING;
            ab->StateStartMs = now_ms;
            ab->LastTestStartMs = now_ms;

            InterlockedIncrement64(&ab->TotalTests);
            cand->TestCount++;
        }
        LeaveCriticalSection(&ab->Lock);

        if (out_feature_to_disable) {
            *out_feature_to_disable = ab->CurrentFeatureId;
        }

        WdxControlLogAt(CC_LOG_INFO,
            "AB start: feature=%s baseline_score=%.1f\n",
            WdnpFeatureScorerName(ab->CurrentFeatureId),
            ab->BaselineScore);

        return TRUE;

    case WDNP_AB_STATE_ABLATING:
        /* 10s در حالت خاموش */
        if (elapsed < WDNP_AB_ABLATION_MS) return FALSE;

        /* برو به evaluation */
        ab->State = WDNP_AB_STATE_EVALUATING;
        ab->StateStartMs = now_ms;
        return FALSE;

    case WDNP_AB_STATE_EVALUATING:
        /* جمع‌آوری نمونه */
        ab->AblationSamples++;
        ab->AblationScore = (ab->AblationScore * (ab->AblationSamples - 1)
                             + current_score) / ab->AblationSamples;

        /* اگه نمونه کافی داریم */
        if (ab->AblationSamples < WDNP_AB_MIN_SAMPLES) {
            /* بعد از 10s صبر، اگه نمونه کافی نشد، تصمیم بگیر */
            if (elapsed < WDNP_AB_ABLATION_MS * 2) return FALSE;
        }

        /* ★★ تصمیم */
        {
            double delta = ab->BaselineScore - ab->AblationScore;
            /* delta > 0 → با feature بهتر بود */
            /* delta < 0 → با feature بدتر بود */
            /* delta = 0 → بی‌تفاوت */

            BOOL keep_disabled = FALSE;
            BOOL restore_enabled = FALSE;

            /* آستانه: تغییر 5 نمره (از 100) */
            if (delta > 5.0) {
                /* feature مفید بوده — برگردون */
                restore_enabled = TRUE;
            } else if (delta < -5.0) {
                /* feature مضر بوده — خاموش بمونه */
                keep_disabled = TRUE;
            } else {
                /* بی‌تفاوت — برگردون (احتیاط) */
                restore_enabled = TRUE;
            }

            if (restore_enabled) {
                if (out_feature_to_enable) {
                    *out_feature_to_enable = ab->CurrentFeatureId;
                }
                WdxControlLogAt(CC_LOG_INFO,
                    "AB done: feature=%s benefit=%.1f → RESTORE\n",
                    WdnpFeatureScorerName(ab->CurrentFeatureId),
                    delta);
            } else if (keep_disabled) {
                EnterCriticalSection(&ab->Lock);
                cand = npab_find(ab, ab->CurrentFeatureId);
                if (cand) {
                    cand->ConfirmedHarmful++;
                    cand->AvgDelta = (cand->AvgDelta * (cand->TestCount - 1)
                                       + delta) / cand->TestCount;
                }
                LeaveCriticalSection(&ab->Lock);

                InterlockedIncrement64(&ab->TotalConfirmedHarmful);

                WdxControlLogAt(CC_LOG_INFO,
                    "AB done: feature=%s benefit=%.1f → KEEP DISABLED\n",
                    WdnpFeatureScorerName(ab->CurrentFeatureId),
                    delta);
            }

            /* چک successful */
            if (delta > 5.0 || (delta >= -5.0 && delta <= 5.0)) {
                EnterCriticalSection(&ab->Lock);
                cand = npab_find(ab, ab->CurrentFeatureId);
                if (cand) cand->ConfirmedBeneficial++;
                LeaveCriticalSection(&ab->Lock);
                InterlockedIncrement64(&ab->TotalConfirmedBeneficial);
            }
        }

        /* برگرد به idle */
        ab->State = WDNP_AB_STATE_IDLE;
        ab->StateStartMs = now_ms;
        return FALSE;
    }

    return FALSE;
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_AB_STATE WdnpAblationGetState(WDNP_ABLATION *ab)
{
    WDNP_AB_STATE v;
    if (!ab) return WDNP_AB_STATE_IDLE;
    EnterCriticalSection(&ab->Lock);
    v = ab->State;
    LeaveCriticalSection(&ab->Lock);
    return v;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpAblationStatsJson(WDNP_ABLATION *ab)
{
    char *buf;
    SIZE_T cap = 1536;
    int n;
    UINT32 i;

    if (!ab) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&ab->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"state\":\"%s\","
        "\"current_feature\":\"%s\","
        "\"baseline_score\":%.2f,"
        "\"ablation_score\":%.2f,"
        "\"ablation_samples\":%u,"
        "\"candidates\":%u,"
        "\"total_tests\":%lld,"
        "\"beneficial\":%lld,"
        "\"harmful\":%lld"
        "}",
        ab->Enabled ? "true" : "false",
        WdnpAblationStateName(ab->State),
        WdnpFeatureScorerName(ab->CurrentFeatureId),
        ab->BaselineScore,
        ab->AblationScore,
        (unsigned)ab->AblationSamples,
        (unsigned)ab->CandidateCount,
        (long long)InterlockedCompareExchange64(&ab->TotalTests, 0, 0),
        (long long)InterlockedCompareExchange64(&ab->TotalConfirmedBeneficial, 0, 0),
        (long long)InterlockedCompareExchange64(&ab->TotalConfirmedHarmful, 0, 0));
    LeaveCriticalSection(&ab->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}