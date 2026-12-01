/*
 * windivert_np_congestion_fusion.h
 *
 * ★ Congestion Signal Fusion ★
 *
 * مشکل:
 *   هر زیرسیستم NP یه سیگنال متفاوت از ازدحام می‌ده:
 *     - RTT tracker: RTT بالا
 *     - RTT tracker: jitter بالا
 *     - BBR: BtlBw افت کرده
 *     - ECN: CE marks می‌رسه
 *     - TCP infer: retransmits
 *     - ACK compress: ACK compression
 *     - Bufferbloat: excess RTT
 *     - Queue: depth بالا
 *     - Loss classifier: loss burst
 *
 *   اگه Adaptive brain به هر کدوم جدا واکنش بده، تصمیم‌های متناقض
 *   می‌گیره. Congestion Fusion همه رو در یک سیگنال واحد ترکیب می‌کنه.
 *
 * روش fusion:
 *   - هر سیگنال نرمال‌شده به [0..1]
 *   - وزن‌دار (weight از config)
 *   - ترکیب: max + weighted sum (نه میانگین ساده)
 *   - خروجی: single score [0..100] + reason flags
 *
 * کاربرد:
 *   - ورودی Adaptive brain (به‌جای چند ورودی جدا)
 *   - ورودی Shaper برای تنظیم نرخ
 *   - ورودی Rollback برای تشخیص اینکه feature جدید بد کرده
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_CONGESTION_FUSION_H
#define __WINDIVERT_NP_CONGESTION_FUSION_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Signal sources                                                */
/* ============================================================ */

typedef enum {
    WDNP_CF_SRC_RTT          = 0,
    WDNP_CF_SRC_JITTER       = 1,
    WDNP_CF_SRC_LOSS         = 2,
    WDNP_CF_SRC_ECN          = 3,
    WDNP_CF_SRC_QUEUE_DEPTH  = 4,
    WDNP_CF_SRC_BUFFERBLOAT  = 5,
    WDNP_CF_SRC_ACK_COMPRESS = 6,
    WDNP_CF_SRC_TCP_RETX     = 7,
    WDNP_CF_SRC_REORDER      = 8,
    WDNP_CF_SRC_SHAPER_THROTTLE = 9,
    WDNP_CF_SRC_COUNT        = 10,
} WDNP_CF_SOURCE;

/* ============================================================ */
/* Fusion state                                                  */
/* ============================================================ */

typedef struct {
    double   Raw;              /* مقدار خام ورودی (یکای native) */
    double   Normalized;       /* [0..1] نرمال‌شده */
    double   Weight;           /* وزن از config */
    double   Contribution;     /* Normalized × Weight */
    UINT64   LastUpdateMs;
} WDNP_CF_SIGNAL;

/* ============================================================ */
/* Verdict                                                       */
/* ============================================================ */

typedef enum {
    WDNP_CF_VERDICT_NONE       = 0,
    WDNP_CF_VERDICT_MILD       = 1,   /* congestion خفیف */
    WDNP_CF_VERDICT_MODERATE   = 2,
    WDNP_CF_VERDICT_SEVERE     = 3,
    WDNP_CF_VERDICT_CRITICAL   = 4,
} WDNP_CF_VERDICT;

/* flags — کدوم منابع دارند signal می‌دن */
#define WDNP_CF_FLAG_RTT_ACTIVE        (1u << 0)
#define WDNP_CF_FLAG_JITTER_ACTIVE     (1u << 1)
#define WDNP_CF_FLAG_LOSS_ACTIVE       (1u << 2)
#define WDNP_CF_FLAG_ECN_ACTIVE        (1u << 3)
#define WDNP_CF_FLAG_QUEUE_ACTIVE      (1u << 4)
#define WDNP_CF_FLAG_BUFFERBLOAT_ACTIVE (1u << 5)
#define WDNP_CF_FLAG_ACKC_ACTIVE       (1u << 6)
#define WDNP_CF_FLAG_TCPRETX_ACTIVE    (1u << 7)
#define WDNP_CF_FLAG_REORDER_ACTIVE    (1u << 8)
#define WDNP_CF_FLAG_SHAPER_ACTIVE     (1u << 9)

/* ============================================================ */
/* Fusion controller                                             */
/* ============================================================ */

typedef struct WDNP_CONGESTION_FUSION {
    WDNP_CONFIG     *Cfg;

    /* ---- signals ---- */
    WDNP_CF_SIGNAL   Signals[WDNP_CF_SRC_COUNT];

    /* ---- وزن‌ها (از config) ---- */
    double           WeightRtt;
    double           WeightJitter;
    double           WeightLoss;
    double           WeightEcn;
    double           WeightQueue;
    double           WeightBufferbloat;
    double           WeightAckc;
    double           WeightTcpRetx;
    double           WeightReorder;
    double           WeightShaper;

    /* ---- آستانه‌های خام (raw) ---- */
    double           RttHighMs;
    double           JitterHighMs;
    double           LossHighPct;
    double           EcnHighPct;
    double           QueueHighDepth;
    double           BufferbloatHigh;
    double           AckcHigh;
    double           TcpRetxHighPct;
    double           ReorderHighPct;
    double           ShaperHighPct;

    /* ---- نتیجه‌ی fusion ---- */
    double           Score;             /* 0..100 */
    WDNP_CF_VERDICT  Verdict;
    UINT32           ActiveFlags;       /* bitmask از WDNP_CF_FLAG_* */
    UINT32           TopSource;         /* WDNP_CF_SOURCE که بیشترین contribution داره */

    /* ---- history for trend ---- */
    double           ScoreHistory[32];
    UINT8            HistIdx;
    UINT8            HistCount;
    INT8             Trend;             /* -1 improving, 0 stable, +1 worsening */

    /* ---- counters ---- */
    volatile LONG64  TotalUpdates;
    volatile LONG64  TotalVerdictChanges;

    /* ---- last update ---- */
    UINT64           LastUpdateMs;
    UINT64           LastVerdictChangeMs;
    WDNP_CF_VERDICT  PreviousVerdict;

    CRITICAL_SECTION Lock;
} WDNP_CONGESTION_FUSION;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpCongestionFusionInit(WDNP_CONGESTION_FUSION *cf,
                                 WDNP_CONFIG *cfg);
VOID   WdnpCongestionFusionDestroy(WDNP_CONGESTION_FUSION *cf);

/*
 * ثبت یک سیگنال خام.
 *
 *   src        : منبع
 *   raw_value  : مقدار خام (ms، درصد، تعداد، ...)
 *   now_ms     : زمان
 *
 * تابع خودش normalizes و weight اعمال می‌کنه.
 */
VOID   WdnpCongestionFusionUpdate(WDNP_CONGESTION_FUSION *cf,
                                   WDNP_CF_SOURCE src,
                                   double raw_value,
                                   UINT64 now_ms);

/*
 * recompute score از سیگنال‌های فعلی.
 * یک بار در tick صدا بزن.
 */
VOID   WdnpCongestionFusionRecompute(WDNP_CONGESTION_FUSION *cf,
                                      UINT64 now_ms);

/*
 * Query
 */
double           WdnpCongestionFusionGetScore(WDNP_CONGESTION_FUSION *cf);
WDNP_CF_VERDICT  WdnpCongestionFusionGetVerdict(WDNP_CONGESTION_FUSION *cf);
UINT32           WdnpCongestionFusionGetActiveFlags(WDNP_CONGESTION_FUSION *cf);
UINT32           WdnpCongestionFusionGetTopSource(WDNP_CONGESTION_FUSION *cf);
INT8             WdnpCongestionFusionGetTrend(WDNP_CONGESTION_FUSION *cf);

/*
 * Helper: severity کل [0..100] که به Shaper داده می‌شه.
 */
UINT8  WdnpCongestionFusionGetSeverity(WDNP_CONGESTION_FUSION *cf);

/* Reset (بعد از تغییر مسیر یا تونل) */
VOID   WdnpCongestionFusionReset(WDNP_CONGESTION_FUSION *cf);

/* JSON + tick */
char  *WdnpCongestionFusionStatsJson(WDNP_CONGESTION_FUSION *cf);
VOID   WdnpCongestionFusionTick(WDNP_CONGESTION_FUSION *cf, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_CONGESTION_FUSION_H */