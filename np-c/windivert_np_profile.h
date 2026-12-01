/*
 * windivert_np_profile.h
 *
 * ★ Configuration Profile Selector ★
 *
 * مشکل:
 *   یک config ثابت برای همه‌ی شرایط کار نمی‌کنه.
 *   مسیر پایدار با burst loss فرق داره، با ازدحام سنگین فرق داره.
 *
 * این ماژول:
 *   - چند profile از پیش تعریف شده داره
 *   - هر tick شرایط فعلی رو می‌سنجه
 *   - profile مناسب رو انتخاب می‌کنه
 *   - با hysteresis از نوسان جلوگیری می‌کنه
 *
 * Profileها:
 *   1. STABLE       — مسیر تمیز، بدون loss
 *   2. RANDOM_LOSS  — loss پراکنده
 *   3. BURST_LOSS   — loss خوشه‌ای (congestion)
 *   4. CONGESTED    — ازدحام سنگین، bufferbloat
 *   5. PATH_ISSUE   — تغییر مسیر یا قطعی
 *   6. GAMING_FOCUS — فقط gaming فعال (اولویت بالا)
 *   7. SAFE         — fallback محافظه‌کار
 *
 * ورودی‌ها:
 *   - Congestion Fusion verdict
 *   - Bufferbloat state
 *   - Loss classifier type
 *   - Path anomaly severity
 *
 * خروجی:
 *   - profile فعلی
 *   - پارامترهای تنظیم‌شده (FEC ratio، pacing، queue target، ...)
 *
 * کاربرد:
 *   - Adaptive brain ازش می‌خونه
 *   - SafeRollback در صورت افت، به profile قبلی برمی‌گرده
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_PROFILE_H
#define __WINDIVERT_NP_PROFILE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_PR_MAX_HISTORY      16u

/* Hysteresis: تعداد tick های پایدار قبل از تغییر profile */
#define WDNP_PR_HYSTERESIS_TICKS 6u

/* حداقل زمان در هر profile (ms) */
#define WDNP_PR_MIN_DWELL_MS     15000ULL

/* ============================================================ */
/* Profile type                                                  */
/* ============================================================ */

typedef enum {
    WDNP_PR_PROFILE_UNKNOWN      = 0,
    WDNP_PR_PROFILE_STABLE       = 1,   /* مسیر تمیز */
    WDNP_PR_PROFILE_RANDOM_LOSS  = 2,   /* loss پراکنده */
    WDNP_PR_PROFILE_BURST_LOSS   = 3,   /* loss خوشه‌ای */
    WDNP_PR_PROFILE_CONGESTED    = 4,   /* ازدحام */
    WDNP_PR_PROFILE_PATH_ISSUE   = 5,   /* مسیر مشکل‌دار */
    WDNP_PR_PROFILE_GAMING_FOCUS = 6,   /* فقط gaming */
    WDNP_PR_PROFILE_SAFE         = 7,   /* محافظه‌کار */
} WDNP_PR_PROFILE;

/* ============================================================ */
/* Profile parameters                                            */
/* ============================================================ */

typedef struct {
    /* ---- FEC ---- */
    UINT8   FecRatio;
    BOOL    FecEnabled;

    /* ---- Pacing ---- */
    UINT32  PacingRatePct;       /* درصد BtlBw (50..110) */
    BOOL    PacingEnabled;

    /* ---- Queue ---- */
    UINT16  QueueTargetMs;
    UINT16  MaxQueueDepth;

    /* ---- DSCP ---- */
    UINT8   DscpValue;

    /* ---- Retransmit ---- */
    BOOL    AggressiveRtx;

    /* ---- Bufferbloat handling ---- */
    BOOL    AggressiveAqm;

    /* ---- Shaper ---- */
    UINT8   ShaperMarginPct;     /* 90..100 */

    /* ---- Deadline ---- */
    UINT16  GamingDeadlineMs;
    UINT16  RealtimeDeadlineMs;

    /* ---- Fairness ---- */
    UINT32  GamingWeight;
    UINT32  BulkWeight;

    /* ---- Congestion Control ---- */
    UINT8   BbrAggressiveness;   /* 0=conservative, 100=aggressive */
} WDNP_PR_PARAMS;

/* ============================================================ */
/* Profile metadata                                              */
/* ============================================================ */

typedef struct {
    WDNP_PR_PROFILE Id;
    const char     *Name;
    WDNP_PR_PARAMS  Params;
} WDNP_PR_DEFINITION;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_PROFILE_SELECTOR {
    WDNP_CONFIG     *Cfg;

    /* ---- current profile ---- */
    WDNP_PR_PROFILE  Current;
    WDNP_PR_PARAMS   CurrentParams;

    /* ---- candidate (در حال تثبیت) ---- */
    WDNP_PR_PROFILE  Candidate;
    UINT8            CandidateStability;   /* تعداد tick متوالی */

    /* ---- timing ---- */
    UINT64           LastChangeMs;
    UINT64           LastEvalMs;

    /* ---- history ---- */
    WDNP_PR_PROFILE  History[WDNP_PR_MAX_HISTORY];
    UINT8            HistIdx;
    UINT8            HistCount;

    /* ---- counters ---- */
    volatile LONG64  TotalChanges;
    volatile LONG64  TotalEvals;

    /* ---- enabled ---- */
    BOOL             Enabled;

    CRITICAL_SECTION Lock;
} WDNP_PROFILE_SELECTOR;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpProfileInit(WDNP_PROFILE_SELECTOR *ps, WDNP_CONFIG *cfg);
VOID   WdnpProfileDestroy(WDNP_PROFILE_SELECTOR *ps);

/*
 * ارزیابی شرایط و انتخاب profile مناسب.
 *
 *   cf_verdict     : WDNP_CF_VERDICT از Congestion Fusion (0..4)
 *   cf_score       : 0..100
 *   bb_state       : WDNP_BB_STATE از Bufferbloat (0..3)
 *   loss_type      : WDNP_LC_TYPE از Loss Classifier (0..4)
 *   loss_confidence: 0..100
 *   anomaly_sev    : WDNP_PA_SEVERITY از Path Anomaly (0..3)
 *   gaming_active  : آیا gaming flow داریم؟
 *   now_ms         : زمان
 *
 * تابع تصمیم می‌گیره که آیا profile عوض بشه یا نه.
 */
VOID   WdnpProfileEvaluate(WDNP_PROFILE_SELECTOR *ps,
                            UINT32 cf_verdict,
                            UINT32 cf_score,
                            UINT32 bb_state,
                            UINT32 loss_type,
                            UINT32 loss_confidence,
                            UINT32 anomaly_sev,
                            BOOL   gaming_active,
                            UINT64 now_ms);

/*
 * Query
 */
WDNP_PR_PROFILE WdnpProfileGetCurrent(WDNP_PROFILE_SELECTOR *ps);
const char *WdnpProfileGetCurrentName(WDNP_PROFILE_SELECTOR *ps);

BOOL WdnpProfileGetParams(WDNP_PROFILE_SELECTOR *ps,
                           WDNP_PR_PARAMS *out);

/*
 * گرفتن پارامتر خاص (مثلاً FEC ratio).
 */
UINT8 WdnpProfileGetFecRatio(WDNP_PROFILE_SELECTOR *ps);
UINT16 WdnpProfileGetQueueTargetMs(WDNP_PROFILE_SELECTOR *ps);
UINT32 WdnpProfileGetPacingRatePct(WDNP_PROFILE_SELECTOR *ps);
UINT8 WdnpProfileGetDscp(WDNP_PROFILE_SELECTOR *ps);

/*
 * اجبار به profile خاص (مثلاً از UI).
 * اگه override داشته باشیم، Evaluate نادیده گرفته می‌شه.
 */
VOID   WdnpProfileForce(WDNP_PROFILE_SELECTOR *ps,
                         WDNP_PR_PROFILE profile,
                         UINT64 now_ms);

VOID   WdnpProfileClearForce(WDNP_PROFILE_SELECTOR *ps);

/*
 * Reset — برگرد به STABLE.
 */
VOID   WdnpProfileReset(WDNP_PROFILE_SELECTOR *ps, UINT64 now_ms);

/*
 * Helper: نام profile از ID.
 */
const char *WdnpProfileName(WDNP_PR_PROFILE p);

/* JSON + tick */
char  *WdnpProfileStatsJson(WDNP_PROFILE_SELECTOR *ps);
VOID   WdnpProfileTick(WDNP_PROFILE_SELECTOR *ps, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_PROFILE_H */