/*
 * windivert_np_rollback.h
 *
 * ★ Safe Rollback Controller ★
 *
 * مشکل:
 *   Adaptive brain و Feature Scorer می‌تونن تصمیم بگیرن که
 *   یک پارامتر یا feature رو تغییر بدن. ولی گاهی تغییر بدتر
 *   می‌کنه و باید برگرده.
 *
 * این ماژول:
 *   - snapshot از پارامترهای کلیدی می‌گیره قبل از تغییر
 *   - بعد از تغییر، metricها رو monitor می‌کنه
 *   - اگه metricها بدتر شدن → خودکار rollback
 *   - اگه بهتر شدن → commit
 *
 * انواع rollback:
 *   1. TIME-BASED: بعد از N ثانیه ارزیابی
 *   2. METRIC-BASED: اگه metric از threshold بگذره
 *   3. COMBINED: هر دو
 *
 * کاربرد:
 *   - Adaptive: تغییر FEC ratio → اگه loss بدتر شد، برگرد
 *   - Feature Scorer: تغییر وضعیت feature → اگه benefit منفی، برگرد
 *   - Congestion Fusion: تغییر نرخ shaper → اگه delay زیاد شد، برگرد
 *
 * محدودیت‌ها:
 *   - فقط پارامترهای runtime (نه config دیسک)
 *   - snapshot محدود (چند پارامتر اصلی)
 *   - rollback یک‌طرفه (بعد از rollback، دوباره تلاش نمی‌کنه)
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_ROLLBACK_H
#define __WINDIVERT_NP_ROLLBACK_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_RB_MAX_SLOTS        32u
#define WDNP_RB_HISTORY          8u     /* snapshot history */

/* حداقل زمان قبل از ارزیابی (ms) */
#define WDNP_RB_MIN_EVAL_MS      3000ULL

/* حداکثر زمان ارزیابی (ms) */
#define WDNP_RB_MAX_EVAL_MS      30000ULL

/* ============================================================ */
/* Rollback type                                                 */
/* ============================================================ */

typedef enum {
    WDNP_RB_TYPE_UNKNOWN   = 0,
    WDNP_RB_TYPE_TIME      = 1,   /* فقط بعد از زمان مشخص */
    WDNP_RB_TYPE_METRIC    = 2,   /* فقط با metric بدتر */
    WDNP_RB_TYPE_COMBINED  = 3,   /* هر دو */
} WDNP_RB_TYPE;

/* ============================================================ */
/* Slot state                                                    */
/* ============================================================ */

typedef enum {
    WDNP_RB_STATE_EMPTY       = 0,
    WDNP_RB_STATE_PENDING     = 1,   /* در انتظار ارزیابی */
    WDNP_RB_STATE_COMMITTED   = 2,   /* تصمیم موند */
    WDNP_RB_STATE_ROLLED_BACK = 3,   /* برگشت */
    WDNP_RB_STATE_EXPIRED     = 4,   /* بدون تصمیم — timeout */
} WDNP_RB_STATE;

/* ============================================================ */
/* Snapshot                                                      */
/* ============================================================ */

typedef struct {
    /* ---- پارامترهای قبل از تغییر ---- */
    UINT32  OldFecRatio;
    UINT8   OldAckFrequency;
    UINT8   OldDscpValue;
    UINT16  OldQueueTargetMs;
    UINT32  OldPacingRateBps;
    UINT8   OldShaperCongestionLevel;

    /* ---- metricهای baseline ---- */
    double  BaselineRttUs;
    double  BaselineJitterUs;
    double  BaselineLossPct;
    double  BaselineScore;      /* از congestion fusion */

    /* ---- زمان ---- */
    UINT64  SnapshotMs;
} WDNP_RB_SNAPSHOT;

/* ============================================================ */
/* Slot                                                          */
/* ============================================================ */

typedef struct {
    BOOL                InUse;
    UINT32              SlotId;
    const char         *Reason;   /* چه چیزی رو تغییر دادیم */

    WDNP_RB_TYPE        Type;
    WDNP_RB_STATE       State;

    WDNP_RB_SNAPSHOT    Snapshot;

    /* ---- معیارهای rollback ---- */
    double              RttThresholdUs;    /* اگه RTT از این گذشت → rollback */
    double              JitterThresholdUs;
    double              LossThresholdPct;
    double              ScoreThreshold;    /* از congestion fusion */

    UINT64              EvalDeadlineMs;    /* تا این زمان صبر کن */

    /* ---- نتیجه ---- */
    BOOL                WasBetter;
    BOOL                WasWorse;
    BOOL                WasNeutral;
    double              MetricDelta;       /* تغییر کلی */

    /* ---- callback ---- */
    VOID              (*RestoreFn)(VOID *ctx, const WDNP_RB_SNAPSHOT *snap);
    VOID               *RestoreCtx;

    UINT64              CreatedMs;
    UINT64              DecidedMs;
} WDNP_RB_SLOT;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_ROLLBACK {
    WDNP_CONFIG     *Cfg;

    WDNP_RB_SLOT     Slots[WDNP_RB_MAX_SLOTS];
    UINT32           Count;
    UINT32           NextSlotId;

    /* ---- counters ---- */
    volatile LONG64  TotalSnapshots;
    volatile LONG64  TotalCommitted;
    volatile LONG64  TotalRolledBack;
    volatile LONG64  TotalExpired;

    /* ---- enabled ---- */
    BOOL             Enabled;

    CRITICAL_SECTION Lock;
} WDNP_ROLLBACK;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpRollbackInit(WDNP_ROLLBACK *rb, WDNP_CONFIG *cfg);
VOID   WdnpRollbackDestroy(WDNP_ROLLBACK *rb);

/*
 * ثبت snapshot قبل از تغییر.
 *
 *   reason        : توضیح (مثلاً "fec ratio increase")
 *   type          : نوع rollback
 *   snapshot      : پارامترهای فعلی
 *   restore_fn    : تابعی که در صورت rollback صدا زده می‌شه
 *   restore_ctx   : context برای تابع
 *   eval_time_ms  : چه مدت صبر کنیم (0 = default)
 *
 * Returns: slot_id (0 = error)
 */
UINT32 WdnpRollbackBeginChange(WDNP_ROLLBACK *rb,
                                const char *reason,
                                WDNP_RB_TYPE type,
                                const WDNP_RB_SNAPSHOT *snapshot,
                                VOID (*restore_fn)(VOID *ctx, const WDNP_RB_SNAPSHOT *snap),
                                VOID *restore_ctx,
                                UINT64 eval_time_ms);

/*
 * تنظیم thresholds برای slot.
 * باید قبل از end change صدا زده بشه.
 */
VOID   WdnpRollbackSetThresholds(WDNP_ROLLBACK *rb,
                                  UINT32 slot_id,
                                  double rtt_threshold_us,
                                  double jitter_threshold_us,
                                  double loss_threshold_pct,
                                  double score_threshold);

/*
 * ثبت metric فعلی (هر tick).
 * این تابع تصمیم می‌گیره که آیا commit/rollback بشه.
 */
VOID   WdnpRollbackUpdateMetrics(WDNP_ROLLBACK *rb,
                                  double current_rtt_us,
                                  double current_jitter_us,
                                  double current_loss_pct,
                                  double current_score,
                                  UINT64 now_ms);

/*
 * تصمیم دستی (مثلاً از Feature Scorer).
 *   commit: TRUE = تصمیم موند، FALSE = rollback
 */
VOID   WdnpRollbackDecide(WDNP_ROLLBACK *rb,
                           UINT32 slot_id,
                           BOOL commit,
                           UINT64 now_ms);

/*
 * لغو یک slot بدون rollback.
 */
VOID   WdnpRollbackCancel(WDNP_ROLLBACK *rb, UINT32 slot_id);

/*
 * Query
 */
WDNP_RB_STATE WdnpRollbackGetState(WDNP_ROLLBACK *rb, UINT32 slot_id);
UINT32 WdnpRollbackGetActiveCount(WDNP_ROLLBACK *rb);
UINT32 WdnpRollbackGetRolledBackCount(WDNP_ROLLBACK *rb);

/*
 * Reset — همه‌ی slotهای pending رو لغو کن.
 */
VOID   WdnpRollbackResetAll(WDNP_ROLLBACK *rb);

/* JSON + tick */
char  *WdnpRollbackStatsJson(WDNP_ROLLBACK *rb);
VOID   WdnpRollbackTick(WDNP_ROLLBACK *rb, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_ROLLBACK_H */