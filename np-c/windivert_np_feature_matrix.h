/*
 * windivert_np_feature_matrix.h
 *
 * ★ Feature Interaction Matrix ★
 *
 * مشکل:
 *   Feature Scorer سود هر feature رو جدا می‌سنجه، ولی
 *   بعضی features با هم تعامل دارن:
 *     - pacing + coalescing → pacing بی‌فایده می‌شه
 *     - FEC + retransmit → پهنای باند هدر می‌ره
 *     - shaper + BBR pacing → double pacing، افت شدید
 *     - dedup + reorder detection → هم‌پوشانی
 *     - ECN + ECN backoff در دو جا → duplicate backoff
 *
 * این ماژول:
 *   - ماتریس pairwise تعامل رو نگه می‌داره
 *   - اگه دو feature با هم بدتر شدن، علامت می‌زنه
 *   - به Feature Scorer و Rollback اطلاع می‌ده
 *
 * روش تشخیص:
 *   - هر feature یک metric داره
 *   - وقتی دو feature هم‌زمان فعالن، delta metric
 *     با حالت تک‌فعال مقایسه می‌شه
 *   - اگه ترکیب بدتر از هر تک بود → negative interaction
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_FEATURE_MATRIX_H
#define __WINDIVERT_NP_FEATURE_MATRIX_H

#include "windivert_np.h"
#include "windivert_np_config.h"
#include "windivert_np_feature_score.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_FM_MAX_FEATURES   WDNP_FS_FEAT_COUNT
#define WDNP_FM_SAMPLES        16u    /* rolling window per pair */

/* آستانه‌ی تعامل منفی */
#define WDNP_FM_NEG_THRESHOLD  -0.15  /* delta relative */
#define WDNP_FM_POS_THRESHOLD   0.15

/* ============================================================ */
/* Interaction type                                              */
/* ============================================================ */

typedef enum {
    WDNP_FM_INTER_UNKNOWN      = 0,   /* ندیدیم */
    WDNP_FM_INTER_NEUTRAL      = 1,   /* بی‌اثر */
    WDNP_FM_INTER_POSITIVE     = 2,   /* ترکیب بهتره */
    WDNP_FM_INTER_NEGATIVE     = 3,   /* ترکیب بدتره — خطرناک */
    WDNP_FM_INTER_REDUNDANT    = 4,   /* هم‌پوشانی — یکی کافیه */
} WDNP_FM_INTER_TYPE;

/* ============================================================ */
/* Pair state                                                    */
/* ============================================================ */

typedef struct {
    BOOL    InUse;
    UINT8   FeatureA;   /* WDNP_FS_FEATURE_ID */
    UINT8   FeatureB;

    /* ---- rolling window از delta metrics با هر دو فعال ---- */
    double  DeltaBoth[WDNP_FM_SAMPLES];
    UINT8   DeltaIdx;
    UINT8   DeltaCount;

    /* ---- میانگین delta با هر تک‌فعال ---- */
    double  AvgDeltaA;
    double  AvgDeltaB;

    /* ---- میانگین delta با هر دو فعال ---- */
    double  AvgDeltaBoth;

    /* ---- تعامل ---- */
    double          InteractionScore;   /* چقدر ترکیب بهتر/بدتر */
    WDNP_FM_INTER_TYPE Type;
    UINT64          LastEvalMs;
    UINT64          LastChangeMs;

    /* ---- آمار ---- */
    UINT64  SamplesBoth;
    UINT64  TotalEvaluations;
} WDNP_FM_PAIR;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_FEATURE_MATRIX {
    WDNP_CONFIG     *Cfg;

    WDNP_FM_PAIR     Pairs[WDNP_FM_MAX_FEATURES * WDNP_FM_MAX_FEATURES / 2];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalEvaluations;
    volatile LONG64  TotalNegativeFound;
    volatile LONG64  TotalRedundantFound;

    BOOL             Enabled;

    CRITICAL_SECTION Lock;
} WDNP_FEATURE_MATRIX;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpFeatureMatrixInit(WDNP_FEATURE_MATRIX *fm, WDNP_CONFIG *cfg);
VOID   WdnpFeatureMatrixDestroy(WDNP_FEATURE_MATRIX *fm);

/*
 * ثبت یک delta با هر دو feature فعال.
 *
 *   id_a         : feature اول
 *   id_b         : feature دوم
 *   delta        : delta metric (مثبت = بهتر)
 *   single_a     : avg delta وقتی فقط A فعاله
 *   single_b     : avg delta وقتی فقط B فعاله
 *   now_ms       : زمان
 */
VOID   WdnpFeatureMatrixRecordPair(WDNP_FEATURE_MATRIX *fm,
                                    WDNP_FS_FEATURE_ID id_a,
                                    WDNP_FS_FEATURE_ID id_b,
                                    double delta,
                                    double single_a,
                                    double single_b,
                                    UINT64 now_ms);

/*
 * ارزیابی همه‌ی pairهای ثبت‌شده.
 * یک بار در tick صدا بزن.
 */
VOID   WdnpFeatureMatrixRecomputeAll(WDNP_FEATURE_MATRIX *fm,
                                       UINT64 now_ms);

/*
 * Query: آیا بین دو feature تعامل منفی داریم؟
 */
WDNP_FM_INTER_TYPE WdnpFeatureMatrixGetPairType(WDNP_FEATURE_MATRIX *fm,
                                                  WDNP_FS_FEATURE_ID id_a,
                                                  WDNP_FS_FEATURE_ID id_b);

double WdnpFeatureMatrixGetInteractionScore(WDNP_FEATURE_MATRIX *fm,
                                              WDNP_FS_FEATURE_ID id_a,
                                              WDNP_FS_FEATURE_ID id_b);

/*
 * گرفتن pairهای منفی (برای اطلاع به Rollback).
 *   out_a[], out_b[]: آرایه‌های خروجی
 * Returns: تعداد
 */
UINT32 WdnpFeatureMatrixGetNegativePairs(WDNP_FEATURE_MATRIX *fm,
                                           UINT8 *out_a,
                                           UINT8 *out_b,
                                           UINT32 max_out);

/*
 * گرفتن pairهای redundant (یکی کافیه).
 */
UINT32 WdnpFeatureMatrixGetRedundantPairs(WDNP_FEATURE_MATRIX *fm,
                                           UINT8 *out_a,
                                           UINT8 *out_b,
                                           UINT32 max_out);

/* JSON + tick */
char  *WdnpFeatureMatrixStatsJson(WDNP_FEATURE_MATRIX *fm);
VOID   WdnpFeatureMatrixTick(WDNP_FEATURE_MATRIX *fm, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_FEATURE_MATRIX_H */