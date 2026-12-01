/*
 * windivert_np_loss_classifier.h
 *
 * ★ Burst Loss Classifier ★
 *
 * تشخیص نوع loss از روی الگوی پکت‌های گم‌شده.
 *
 * انواع loss:
 *   1. RANDOM   — loss پراکنده، هر چند صد پکت یکی
 *                علت: نویز، bit error
 *                راه‌حل: FEC سبک
 *
 *   2. BURST    — چندین پکت پشت‌سرهم گم می‌شن
 *                علت: congestion، صف پر
 *                راه‌حل: pacing، congestion control
 *
 *   3. PERIODIC — loss در بازه‌های منظم
 *                علت: شاید token bucket policer
 *                راه‌حل: pacing هم‌سو با policer
 *
 *   4. TIMEOUT  — یک پکت گم شد و بقیه timeout خوردن
 *                علت: path change، outage
 *                راه‌حل: retransmit aggressive
 *
 *   5. NONE     — شبکه تمیزه
 *
 * روش تشخیص:
 *   - از seq numbers در flowها (TCP یا UDP با شماره‌گذاری خودمون)
 *   - فاصله‌ی بین lossها → histogram
 *   - طول burst (چند پکت پشت‌سرهم)
 *
 * ورودی: seq number
 *   برای TCP: TCP seq
 *   برای UDP: seq داخلی از reliability (اگه فعاله)
 *   یا: gap detection ساده روی هر seq که میاد
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_LOSS_CLASSIFIER_H
#define __WINDIVERT_NP_LOSS_CLASSIFIER_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_LC_BUCKETS          4096u
#define WDNP_LC_PROBE_LIMIT      32u
#define WDNP_LC_GAP_HISTORY      64u     /* rolling window of gap intervals */
#define WDNP_LC_BURST_HISTORY    32u     /* rolling window of burst lengths */
#define WDNP_LC_MIN_SAMPLES      10u     /* حداقل نمونه برای تصمیم */
#define WDNP_LC_BURST_THRESHOLD  3u      /* ≥ 3 پکت پشت‌سرهم = burst */

/* ============================================================ */
/* Loss type                                                     */
/* ============================================================ */

typedef enum {
    WDNP_LC_TYPE_NONE     = 0,   /* loss ندیدیم */
    WDNP_LC_TYPE_RANDOM   = 1,   /* loss پراکنده */
    WDNP_LC_TYPE_BURST    = 2,   /* loss خوشه‌ای */
    WDNP_LC_TYPE_PERIODIC = 3,   /* loss دوره‌ای */
    WDNP_LC_TYPE_TIMEOUT  = 4,   /* timeout — gap بزرگ */
} WDNP_LC_TYPE;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ---- seq tracking ---- */
    UINT32          ExpectedSeq;         /* seq بعدی که انتظار داریم */
    UINT32          HighestSeq;
    BOOL            HasBaseline;

    /* ---- gap tracking ---- */
    UINT32          CurrentGapStart;     /* seq شروع gap فعلی */
    UINT32          CurrentGapLength;    /* طول gap فعلی */
    UINT32          CurrentGapStartMs;

    /* ---- gap history (inter-loss intervals در تعداد پکت) ---- */
    UINT32          GapHistory[WDNP_LC_GAP_HISTORY];
    UINT8           GapIdx;
    UINT8           GapCount;

    /* ---- burst history (طول هر burst) ---- */
    UINT32          BurstHistory[WDNP_LC_BURST_HISTORY];
    UINT8           BurstIdx;
    UINT8           BurstCount;

    /* ---- classification ---- */
    WDNP_LC_TYPE    Type;
    UINT8           Confidence;          /* 0..100 */
    UINT32          AvgGapPackets;       /* میانگین فاصله‌ی بین lossها */
    UINT32          AvgBurstLength;      /* میانگین طول burst */
    UINT32          MaxBurstLength;

    /* ---- rate estimates ---- */
    UINT64          WindowStartMs;
    UINT32          PacketsThisWindow;
    UINT32          LossThisWindow;
    double          LossRate;            /* 0.0 .. 1.0 */

    /* ---- آمار کل ---- */
    UINT64          TotalPackets;
    UINT64          TotalLosses;
    UINT64          TotalBursts;
    UINT64          TotalTimeouts;

    /* ---- timing ---- */
    UINT64          LastSeenMs;
    UINT64          LastClassifyMs;
    UINT64          LastLossMs;
    UINT64          FlowStartMs;
} WDNP_LC_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_LOSS_CLASSIFIER {
    WDNP_CONFIG     *Cfg;

    WDNP_LC_FLOW     Flows[WDNP_LC_BUCKETS];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalLossEvents;
    volatile LONG64  TotalBurstEvents;
    volatile LONG64  TotalTimeoutEvents;
    volatile LONG64  TotalClassifiedRandom;
    volatile LONG64  TotalClassifiedBurst;
    volatile LONG64  TotalClassifiedPeriodic;
    volatile LONG64  TotalClassifiedTimeout;

    CRITICAL_SECTION Lock;
} WDNP_LOSS_CLASSIFIER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpLossClassifierInit(WDNP_LOSS_CLASSIFIER *lc, WDNP_CONFIG *cfg);
VOID   WdnpLossClassifierDestroy(WDNP_LOSS_CLASSIFIER *lc);

/*
 * روی هر پکت (با seq) صدا بزن.
 *   key          : flow key
 *   seq          : seq number (host order) — برای TCP یا UDP
 *   now_ms       : زمان فعلی
 *
 * تشخیص gap:
 *   اگه seq > expected → gap داریم (loss)
 *   اگه seq == expected → normal
 *   اگه seq < expected → retransmit یا duplicate (نادیده بگیر)
 */
VOID   WdnpLossClassifierOnSeq(WDNP_LOSS_CLASSIFIER *lc,
                                const WDNP_FLOW_KEY *key,
                                UINT32 seq,
                                UINT64 now_ms);

/*
 * ثبت timeout صریح (مثلاً از reliability).
 * این زمانی صدا زده می‌شه که retransmit رخ داده.
 */
VOID   WdnpLossClassifierOnTimeout(WDNP_LOSS_CLASSIFIER *lc,
                                    const WDNP_FLOW_KEY *key,
                                    UINT64 now_ms);

/*
 * Query classification.
 */
WDNP_LC_TYPE WdnpLossClassifierGetType(WDNP_LOSS_CLASSIFIER *lc,
                                        const WDNP_FLOW_KEY *key);

UINT8 WdnpLossClassifierGetConfidence(WDNP_LOSS_CLASSIFIER *lc,
                                       const WDNP_FLOW_KEY *key);

BOOL   WdnpLossClassifierGetFull(WDNP_LOSS_CLASSIFIER *lc,
                                  const WDNP_FLOW_KEY *key,
                                  WDNP_LC_TYPE *out_type,
                                  UINT8 *out_confidence,
                                  UINT32 *out_avg_gap,
                                  UINT32 *out_avg_burst,
                                  double *out_loss_rate);

double WdnpLossClassifierGetLossRate(WDNP_LOSS_CLASSIFIER *lc,
                                      const WDNP_FLOW_KEY *key);

/* Cleanup */
VOID   WdnpLossClassifierRemoveFlow(WDNP_LOSS_CLASSIFIER *lc,
                                     const WDNP_FLOW_KEY *key);
UINT32 WdnpLossClassifierCleanupStale(WDNP_LOSS_CLASSIFIER *lc,
                                       UINT64 now_ms,
                                       UINT64 max_idle_ms);

/* JSON + tick */
char  *WdnpLossClassifierStatsJson(WDNP_LOSS_CLASSIFIER *lc);
VOID   WdnpLossClassifierTick(WDNP_LOSS_CLASSIFIER *lc, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_LOSS_CLASSIFIER_H */