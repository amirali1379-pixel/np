/*
 * windivert_np_ablation.h
 *
 * ★ Ablation Tester ★
 *
 * مشکل:
 *   Feature Scorer می‌گه هر feature چقدر سود داره،
 *   ولی این بر اساس correlation است، نه causation.
 *   برای causation واقعی باید feature رو خاموش کنی و
 *   ببینی metric بهتر می‌شه یا بدتر.
 *
 * راه‌حل:
 *   - هر 60s، یک feature رو خاموش کن
 *   - 10s صبر کن
 *   - metric (Fusion score) رو با baseline مقایسه کن
 *   - اگه بدتر شد → feature مفیده → روشن کن
 *   - اگه بهتر شد → feature مضر → خاموش بذار
 *   - feature بعدی رو امتحان کن
 *
 * فقط featureهایی که قابل toggle هستن:
 *   FEC، ECN، Shaper، Dedup، Deadline، Fairness
 *
 * ⚠️ فقط در حالت idempotent — featureها باید بتونن
 *   خاموش/روشن بشن بدون restart.
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_ABLATION_H
#define __WINDIVERT_NP_ABLATION_H

#include "windivert_np.h"
#include "windivert_np_config.h"
#include "windivert_np_feature_score.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_AB_INTERVAL_MS      60000ULL   /* هر 60s یک feature */
#define WDNP_AB_ABLATION_MS      10000ULL   /* 10s خاموش */
#define WDNP_AB_MIN_SAMPLES      20u        /* حداقل نمونه */

/* ============================================================ */
/* State                                                         */
/* ============================================================ */

typedef enum {
    WDNP_AB_STATE_IDLE       = 0,
    WDNP_AB_STATE_ABLATING   = 1,   /* feature خاموش شده */
    WDNP_AB_STATE_EVALUATING = 2,   /* در حال ارزیابی */
} WDNP_AB_STATE;

typedef struct {
    WDNP_FS_FEATURE_ID Id;
    BOOL               CanToggle;      /* آیا قابل خاموش/روشن هست */

    /* ---- آمار ---- */
    UINT32             TestCount;
    UINT32             ConfirmedBeneficial;  /* روشن بمونه */
    UINT32             ConfirmedHarmful;     /* خاموش بمونه */
    double             AvgDelta;             /* میانگین اثر */
} WDNP_AB_CANDIDATE;

typedef struct WDNP_ABLATION {
    WDNP_CONFIG     *Cfg;

    /* ---- candidates ---- */
    WDNP_AB_CANDIDATE Candidates[WDNP_FS_FEAT_COUNT];
    UINT32            CandidateCount;
    UINT32            CurrentCandidateIdx;   /* 0..count-1 */

    /* ---- state ---- */
    WDNP_AB_STATE     State;
    UINT64            StateStartMs;
    UINT64            LastTestStartMs;

    /* ---- baseline capture ---- */
    double            BaselineScore;
    double            AblationScore;
    UINT32            AblationSamples;
    UINT32            BaselineSamples;

    /* ---- current toggle ---- */
    WDNP_FS_FEATURE_ID CurrentFeatureId;
    BOOL               CurrentFeatureOldState;

    /* ---- counters ---- */
    volatile LONG64   TotalTests;
    volatile LONG64   TotalConfirmedBeneficial;
    volatile LONG64   TotalConfirmedHarmful;

    /* ---- enabled ---- */
    BOOL              Enabled;

    CRITICAL_SECTION  Lock;
} WDNP_ABLATION;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpAblationInit(WDNP_ABLATION *ab, WDNP_CONFIG *cfg);
VOID   WdnpAblationDestroy(WDNP_ABLATION *ab);

/*
 * ثبت یک candidate (در init صدا زده می‌شه).
 *   id         : feature
 *   can_toggle : آیا قابل toggle هست
 */
VOID   WdnpAblationRegisterCandidate(WDNP_ABLATION *ab,
                                      WDNP_FS_FEATURE_ID id,
                                      BOOL can_toggle);

/*
 * در tick صدا بزن.
 *   current_score : Fusion score فعلی (0..100)
 *   now_ms        : زمان
 *   out_feature_to_disable : اگه feature باید خاموش بشه، ID رو برمی‌گردونه
 *   out_feature_to_enable  : اگه feature باید روشن بشه، ID رو برمی‌گردونه
 *
 * Returns: TRUE اگه toggle لازمه
 */
BOOL   WdnpAblationTick(WDNP_ABLATION *ab,
                         double current_score,
                         UINT64 now_ms,
                         WDNP_FS_FEATURE_ID *out_feature_to_disable,
                         WDNP_FS_FEATURE_ID *out_feature_to_enable);

/* Query */
const char *WdnpAblationStateName(WDNP_AB_STATE s);
WDNP_AB_STATE WdnpAblationGetState(WDNP_ABLATION *ab);

char  *WdnpAblationStatsJson(WDNP_ABLATION *ab);

#ifdef __cplusplus
}
#endif
#endif