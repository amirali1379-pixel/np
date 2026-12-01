/*
 * windivert_np_feature_score.h
 *
 * ★ Per-Feature Benefit Scorer ★
 *
 * مشکل:
 *   NP الان ~۲۰ زیرسیستم داره. بعضی‌هاشون واقعاً کمک می‌کنن،
 *   بعضی‌ها فقط overhead اضافه می‌کنن. بدون اندازه‌گیری،
 *   نمی‌دونیم کدوم feature سود داره و کدوم فقط مصرف CPU.
 *
 * این ماژول:
 *   - هر feature (زیرسیستم NP) رو register می‌کنه
 *   - metric‌های قبل/بعد از فعال‌سازی رو نگه می‌داره
 *   - delta محاسبه می‌کنه
 *   - benefit score می‌ده (0..100)
 *   - تصمیم: KEEP / DISABLE / PROMOTE
 *
 * روش اندازه‌گیری:
 *   - هر feature یک metric اصلی داره
 *     (FEC → loss recovery rate، Shaper → queue delay، ...)
 *   - با toggling یا از روی قبل/بعد زمانی
 *   - EWMA روی delta
 *
 * کاربرد:
 *   - SafeRollback: اگه feature benefit منفی شد، خودکار خاموش کن
 *   - ConfigurationProfileSelector: feature های مفید برای شرایط فعلی
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_FEATURE_SCORE_H
#define __WINDIVERT_NP_FEATURE_SCORE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_FS_MAX_FEATURES     32u
#define WDNP_FS_HISTORY          16u     /* rolling window of deltas */

/* حداقل زمان قبل از تصمیم (ms) */
#define WDNP_FS_MIN_EVAL_TIME_MS 10000ULL

/* آستانه‌ی benefit */
#define WDNP_FS_BENEFIT_PROMOTE  70      /* feature خیلی مفید */
#define WDNP_FS_BENEFIT_KEEP     40      /* مفید، نگه‌دار */
#define WDNP_FS_BENEFIT_WEAK     20      /* ضعیف */
/* زیر 20 → candidate for disable */

/* ============================================================ */
/* Feature ID                                                    */
/* ============================================================ */

typedef enum {
    WDNP_FS_FEAT_FEC          = 0,
    WDNP_FS_FEAT_SHAPER       = 1,
    WDNP_FS_FEAT_BBR          = 2,
    WDNP_FS_FEAT_ECN          = 3,
    WDNP_FS_FEAT_QUEUE        = 4,
    WDNP_FS_FEAT_DEDUP        = 5,
    WDNP_FS_FEAT_DEADLINE     = 6,
    WDNP_FS_FEAT_FAIRNESS     = 7,
    WDNP_FS_FEAT_PACING       = 8,
    WDNP_FS_FEAT_FINGERPRINT  = 9,
    WDNP_FS_FEAT_CADENCE      = 10,
    WDNP_FS_FEAT_LOSS_CLASS   = 11,
    WDNP_FS_FEAT_PATH_ANOMALY = 12,
    WDNP_FS_FEAT_COUNT        = 13,
} WDNP_FS_FEATURE_ID;

/* ============================================================ */
/* Status                                                        */
/* ============================================================ */

typedef enum {
    WDNP_FS_STATUS_UNKNOWN   = 0,
    WDNP_FS_STATUS_KEEP      = 1,   /* benefit >= KEEP threshold */
    WDNP_FS_STATUS_WEAK      = 2,   /* benefit بین WEAK و KEEP */
    WDNP_FS_STATUS_DISABLE   = 3,   /* benefit < WEAK */
    WDNP_FS_STATUS_PROMOTE   = 4,   /* benefit >= PROMOTE */
} WDNP_FS_STATUS;

/* ============================================================ */
/* Per-feature state                                             */
/* ============================================================ */

typedef struct {
    BOOL            InUse;
    WDNP_FS_FEATURE_ID Id;
    const char     *Name;

    /* ---- metric فعلی (ورودی) ---- */
    double          CurrentValue;    /* مثلاً loss rate فعلی */
    UINT64          LastUpdateMs;

    /* ---- baseline (قبل از فعال‌سازی) ---- */
    double          BaselineValue;
    UINT64          BaselineSetMs;
    BOOL            HasBaseline;

    /* ---- delta history ---- */
    double          DeltaHistory[WDNP_FS_HISTORY];
    UINT8           DeltaIdx;
    UINT8           DeltaCount;

    /* ---- benefit ---- */
    double          AvgDelta;        /* میانگین delta (مثبت = بهتر) */
    UINT8           BenefitScore;    /* 0..100 */
    WDNP_FS_STATUS  Status;
    UINT64          StatusChangedMs;

    /* ---- آمار ---- */
    UINT64          SamplesCount;
    UINT64          EnableTimeMs;    /* کِی feature فعال شد */
    UINT64          DisableTimeMs;   /* کِی غیرفعال شد */
    BOOL            CurrentlyEnabled;

    /* ---- decision hints ---- */
    BOOL            RecommendDisable;
    BOOL            RecommendPromote;
} WDNP_FS_ENTRY;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_FEATURE_SCORER {
    WDNP_CONFIG     *Cfg;

    WDNP_FS_ENTRY    Features[WDNP_FS_MAX_FEATURES];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalEvaluations;
    volatile LONG64  TotalStatusChanges;
    volatile LONG64  TotalRecommendations;

    /* ---- global config ---- */
    BOOL             Enabled;
    BOOL             AutoDisableWeak;   /* اگه benefit < WEAK → disable */

    CRITICAL_SECTION Lock;
} WDNP_FEATURE_SCORER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpFeatureScorerInit(WDNP_FEATURE_SCORER *fs, WDNP_CONFIG *cfg);
VOID   WdnpFeatureScorerDestroy(WDNP_FEATURE_SCORER *fs);

/*
 * ثبت یک feature (وقتی NP init شد).
 *   id   : شناسه
 *   name : نام برای log
 *   currently_enabled : آیا الان فعاله
 */
VOID   WdnpFeatureScorerRegister(WDNP_FEATURE_SCORER *fs,
                                  WDNP_FS_FEATURE_ID id,
                                  const char *name,
                                  BOOL currently_enabled);

/*
 * ثبت یک sample metric.
 *   id         : feature
 *   value      : مقدار (metric اصلی feature)
 *                 برای loss-based: loss rate پایین‌تر = بهتر
 *                 برای throughput: بالاتر = بهتر
 *   lower_is_better : اگه TRUE، delta رو معکوس کن
 *   now_ms     : زمان
 */
VOID   WdnpFeatureScorerRecord(WDNP_FEATURE_SCORER *fs,
                                WDNP_FS_FEATURE_ID id,
                                double value,
                                BOOL lower_is_better,
                                UINT64 now_ms);

/*
 * تنظیم baseline (وقتی feature داره toggle می‌شه).
 */
VOID   WdnpFeatureScorerSetBaseline(WDNP_FEATURE_SCORER *fs,
                                     WDNP_FS_FEATURE_ID id,
                                     double baseline_value,
                                     UINT64 now_ms);

/*
 * فعال/غیرفعال کردن feature در tracker.
 */
VOID   WdnpFeatureScorerSetEnabled(WDNP_FEATURE_SCORER *fs,
                                    WDNP_FS_FEATURE_ID id,
                                    BOOL enabled,
                                    UINT64 now_ms);

/*
 * Query
 */
UINT8 WdnpFeatureScorerGetBenefit(WDNP_FEATURE_SCORER *fs,
                                   WDNP_FS_FEATURE_ID id);

WDNP_FS_STATUS WdnpFeatureScorerGetStatus(WDNP_FEATURE_SCORER *fs,
                                           WDNP_FS_FEATURE_ID id);

/*
 * گرفتن همه‌ی featureها با benefit پایین (کاندیدای disable).
 * out_ids: آرایه‌ی خروجی
 * max_out: حداکثر
 * Returns: تعداد پر شده
 */
UINT32 WdnpFeatureScorerGetDisableCandidates(WDNP_FEATURE_SCORER *fs,
                                              WDNP_FS_FEATURE_ID *out_ids,
                                              UINT32 max_out);

/*
 * گرفتن featureهای مفید (کاندیدای promote).
 */
UINT32 WdnpFeatureScorerGetPromoteCandidates(WDNP_FEATURE_SCORER *fs,
                                              WDNP_FS_FEATURE_ID *out_ids,
                                              UINT32 max_out);

/*
 * محاسبه‌ی benefit برای همه (در tick).
 */
VOID   WdnpFeatureScorerRecomputeAll(WDNP_FEATURE_SCORER *fs,
                                      UINT64 now_ms);

/* JSON + tick */
char  *WdnpFeatureScorerStatsJson(WDNP_FEATURE_SCORER *fs);
VOID   WdnpFeatureScorerTick(WDNP_FEATURE_SCORER *fs, UINT64 now_ms);

/* Helper: نام feature از ID */
const char *WdnpFeatureScorerName(WDNP_FS_FEATURE_ID id);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_FEATURE_SCORE_H */