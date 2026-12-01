/*
 * windivert_np_path_anomaly.h
 *
 * ★ Path Anomaly Detector ★
 *
 * تشخیص تغییر ناگهانی در مسیر شبکه:
 *   - RTT ناگهان بالا می‌ره (path change به مسیر دورتر)
 *   - jitter ناگهان زیاد می‌شه (مسیر ناپایدار)
 *   - loss ناگهان شروع می‌شه (قطعی یا ازدحام مسیر جدید)
 *   - رفتار پکت‌ها تغییر می‌کنه (middlebox جدید)
 *
 * تفاوت با Bufferbloat Detector:
 *   Bufferbloat: RTT با load بالا همبستگی داره (صف پر)
 *   PathAnomaly: RTT بدون تغییر load تغییر می‌کنه (مسیر عوض شده)
 *
 * تفاوت با PathTrace:
 *   PathTrace: latency داخلی Gateway
 *   PathAnomaly: latency شبکه + تغییرات مسیر
 *
 * روش کار:
 *   1. برای هر flow، baseline از RTT/jitter/loss نگه می‌داریم
 *      (میانگین در پنجره‌ی طولانی — 30s)
 *   2. تغییرات ناگهانی رو با Z-score تشخیص می‌دیم
 *   3. اگه Z-score بالا + مدت تغییر >= threshold → anomaly
 *   4. انواع anomaly:
 *      - RTT_JUMP: RTT یک دفعه 2x شد
 *      - JITTER_SPIKE: jitter یک دفعه 3x شد
 *      - LOSS_ONSET: loss از 0 به >1% رفت
 *      - RECOVERY: برگشت به حالت نرمال
 *
 * خروجی برای:
 *   - Adaptive brain (فعال‌کردن حالت محافظه‌کار)
 *   - SafeRollback (اگه anomaly بعد از feature جدید اومد → rollback)
 *   - Alert در control_center.log
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_PATH_ANOMALY_H
#define __WINDIVERT_NP_PATH_ANOMALY_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_PA_BUCKETS          4096u
#define WDNP_PA_PROBE_LIMIT      32u
#define WDNP_PA_BASELINE_SAMPLES 64u    /* پنجره‌ی baseline */
#define WDNP_PA_MIN_SAMPLES      15u    /* حداقل نمونه برای baseline معتبر */

/* Z-score thresholds */
#define WDNP_PA_Z_WARN           2.0    /* هشدار */
#define WDNP_PA_Z_ANOMALY        3.5    /* anomaly تأیید شده */
#define WDNP_PA_Z_CRITICAL       5.0    /* بحرانی */

/* حداقل مدت anomaly (ms) قبل از تأیید */
#define WDNP_PA_MIN_DURATION_MS  1000ULL

/* Cooldown بین anomalyهای تکراری */
#define WDNP_PA_COOLDOWN_MS      5000ULL

/* ============================================================ */
/* Anomaly type                                                  */
/* ============================================================ */

typedef enum {
    WDNP_PA_TYPE_NONE        = 0,
    WDNP_PA_TYPE_RTT_JUMP    = 1,   /* RTT ناگهان رفت بالا */
    WDNP_PA_TYPE_JITTER_SPIKE = 2,  /* jitter ناگهان زیاد شد */
    WDNP_PA_TYPE_LOSS_ONSET  = 3,   /* loss ناگهان شروع شد */
    WDNP_PA_TYPE_RECOVERY    = 4,   /* برگشت به نرمال */
    WDNP_PA_TYPE_MIXED       = 5,   /* چند تا با هم */
} WDNP_PA_TYPE;

/* ============================================================ */
/* Severity                                                      */
/* ============================================================ */

typedef enum {
    WDNP_PA_SEV_NONE     = 0,
    WDNP_PA_SEV_WARN     = 1,   /* Z 2..3.5 */
    WDNP_PA_SEV_ANOMALY  = 2,   /* Z 3.5..5 */
    WDNP_PA_SEV_CRITICAL = 3,   /* Z > 5 */
} WDNP_PA_SEVERITY;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ---- RTT baseline (rolling) ---- */
    UINT32          RttBaseline[WDNP_PA_BASELINE_SAMPLES];
    UINT8           RttIdx;
    UINT8           RttCount;
    UINT32          RttMeanUs;
    UINT32          RttStdDevUs;

    /* ---- jitter baseline ---- */
    UINT32          JitterBaseline[WDNP_PA_BASELINE_SAMPLES];
    UINT8           JitterIdx;
    UINT8           JitterCount;
    UINT32          JitterMeanUs;
    UINT32          JitterStdDevUs;

    /* ---- loss baseline ---- */
    UINT32          LossBaseline[WDNP_PA_BASELINE_SAMPLES];
    UINT8           LossIdx;
    UINT8           LossCount;
    UINT32          LossMeanPct;      /* درصد × 100 */
    UINT32          LossStdDevPct;

    /* ---- آخرین نمونه ---- */
    UINT32          LastRttUs;
    UINT32          LastJitterUs;
    UINT32          LastLossPct100;

    /* ---- Z-scores (آخرین محاسبه) ---- */
    double          RttZScore;
    double          JitterZScore;
    double          LossZScore;

    /* ---- anomaly state ---- */
    WDNP_PA_TYPE     CurrentType;
    WDNP_PA_SEVERITY CurrentSeverity;
    UINT64           AnomalyStartMs;   /* کِی شروع شد */
    UINT64           LastAnomalyMs;    /* آخرین anomaly */
    UINT64           LastRecoveryMs;

    /* ---- آمار ---- */
    UINT32          TotalAnomalies;
    UINT32          TotalRecoveries;
    UINT32          TotalCriticalEvents;

    /* ---- timing ---- */
    UINT64          LastSeenMs;
    UINT64          LastClassifyMs;
    UINT64          FlowStartMs;
} WDNP_PA_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_PATH_ANOMALY {
    WDNP_CONFIG     *Cfg;

    WDNP_PA_FLOW     Flows[WDNP_PA_BUCKETS];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalRttJumps;
    volatile LONG64  TotalJitterSpikes;
    volatile LONG64  TotalLossOnsets;
    volatile LONG64  TotalRecoveries;
    volatile LONG64  TotalCriticalEvents;

    CRITICAL_SECTION Lock;
} WDNP_PATH_ANOMALY;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpPathAnomalyInit(WDNP_PATH_ANOMALY *pa, WDNP_CONFIG *cfg);
VOID   WdnpPathAnomalyDestroy(WDNP_PATH_ANOMALY *pa);

/*
 * ثبت یک RTT sample (از RTT tracker).
 */
VOID   WdnpPathAnomalyOnRtt(WDNP_PATH_ANOMALY *pa,
                             const WDNP_FLOW_KEY *key,
                             UINT32 rtt_us,
                             UINT64 now_ms);

/*
 * ثبت یک jitter sample.
 */
VOID   WdnpPathAnomalyOnJitter(WDNP_PATH_ANOMALY *pa,
                                const WDNP_FLOW_KEY *key,
                                UINT32 jitter_us,
                                UINT64 now_ms);

/*
 * ثبت loss rate (0..100 — به‌صورت درصد × 100 برای دقت).
 */
VOID   WdnpPathAnomalyOnLoss(WDNP_PATH_ANOMALY *pa,
                              const WDNP_FLOW_KEY *key,
                              UINT32 loss_pct100,
                              UINT64 now_ms);

/*
 * Query
 */
WDNP_PA_TYPE WdnpPathAnomalyGetType(WDNP_PATH_ANOMALY *pa,
                                     const WDNP_FLOW_KEY *key);

WDNP_PA_SEVERITY WdnpPathAnomalyGetSeverity(WDNP_PATH_ANOMALY *pa,
                                             const WDNP_FLOW_KEY *key);

BOOL   WdnpPathAnomalyGetFull(WDNP_PATH_ANOMALY *pa,
                               const WDNP_FLOW_KEY *key,
                               WDNP_PA_TYPE *out_type,
                               WDNP_PA_SEVERITY *out_sev,
                               double *out_rtt_z,
                               double *out_jitter_z,
                               double *out_loss_z);

BOOL   WdnpPathAnomalyIsActive(WDNP_PATH_ANOMALY *pa,
                                const WDNP_FLOW_KEY *key);

/* Cleanup */
VOID   WdnpPathAnomalyRemoveFlow(WDNP_PATH_ANOMALY *pa,
                                  const WDNP_FLOW_KEY *key);
UINT32 WdnpPathAnomalyCleanupStale(WDNP_PATH_ANOMALY *pa,
                                    UINT64 now_ms,
                                    UINT64 max_idle_ms);

/* JSON + tick */
char  *WdnpPathAnomalyStatsJson(WDNP_PATH_ANOMALY *pa);
VOID   WdnpPathAnomalyTick(WDNP_PATH_ANOMALY *pa, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_PATH_ANOMALY_H */