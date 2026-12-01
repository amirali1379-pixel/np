/*
 * windivert_np_fairness.h
 *
 * ★ Flow Fairness Controller ★
 *
 * مشکل:
 *   بدون fairness، یک flow پرحجم (bulk/دانلود) می‌تونه
 *   کل ظرفیت لینک رو اشغال کنه و gaming رو خفه کنه.
 *
 *   صف فعلی NP per-flow tracking داره ولی scheduling
 *   بین flowها fair نیست.
 *
 * این ماژول:
 *   - هر flow یک weight داره (بر اساس class)
 *   - در tick، نرخ هر flow رو می‌سنجه
 *   - اگه flow داره سهم بیش‌ازحد می‌گیره → throttle
 *   - اگه gaming داره starve می‌شه → boost
 *
 * الگوریتم:
 *   - Deficit Round Robin (DRR) conceptual
 *   - ولی چون ما پکت نگه‌داری نمی‌کنیم، فقط admission می‌کنیم
 *   - هر flow یک سهم (quota) از مجموع داره
 *   - سهم بر اساس weight
 *   - اگه flow از سهمش گذشت → throttle
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_FAIRNESS_H
#define __WINDIVERT_NP_FAIRNESS_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_FAIR_BUCKETS        4096u
#define WDNP_FAIR_PROBE_LIMIT    32u
#define WDNP_FAIR_RATE_WINDOW_MS 1000ULL   /* پنجره‌ی محاسبه‌ی نرخ */
#define WDNP_FAIR_HISTORY        16u       /* rolling window of rates */

/* ============================================================ */
/* Fairness class                                                */
/* ============================================================ */

typedef enum {
    WDNP_FAIR_CLASS_BULK     = 0,   /* وزن پایه 1 */
    WDNP_FAIR_CLASS_STREAM   = 1,   /* وزن 2 */
    WDNP_FAIR_CLASS_BROWSER  = 2,   /* وزن 3 */
    WDNP_FAIR_CLASS_VPN      = 3,   /* وزن 4 */
    WDNP_FAIR_CLASS_VOICE    = 4,   /* وزن 6 */
    WDNP_FAIR_CLASS_GAMING   = 5,   /* وزن 8 */
    WDNP_FAIR_CLASS_REALTIME = 6,   /* وزن 12 */
    WDNP_FAIR_CLASS_UNKNOWN  = 7,   /* وزن 2 */
} WDNP_FAIR_CLASS;

/* ============================================================ */
/* Decision                                                      */
/* ============================================================ */

typedef enum {
    WDNP_FAIR_ALLOW      = 0,   /* بذار بره */
    WDNP_FAIR_THROTTLE   = 1,   /* کم کن — بالای سهم */
    WDNP_FAIR_BOOST      = 2,   /* gaming داره starve می‌شه */
} WDNP_FAIR_DECISION;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    WDNP_FAIR_CLASS Class;
    UINT32          Weight;             /* از کلاس */

    /* ---- sliding window ---- */
    UINT64          WindowStartMs;
    UINT64          PacketsThisWindow;
    UINT64          BytesThisWindow;

    /* ---- rolling rate (pps) ---- */
    UINT32          RateRing[WDNP_FAIR_HISTORY];
    UINT8           RateIdx;
    UINT8           RateCount;

    /* ---- سهم (quota) ---- */
    UINT64          QuotaPps;           /* چند پکت در ثانیه مجاز */
    UINT64          QuotaBps;           /* چند بایت در ثانیه مجاز */

    /* ---- throttle state ---- */
    UINT32          ThrottleCount;
    UINT32          BoostCount;
    UINT64          LastThrottleMs;
    UINT64          LastBoostMs;

    /* ---- آمار ---- */
    UINT64          TotalPackets;
    UINT64          TotalBytes;
    UINT64          TotalThrottled;
    UINT64          TotalBoosted;

    /* ---- fairness score (actual/expected) ---- */
    double          FairnessScore;      /* 1.0 = دقیقاً سهمش */

    UINT64          LastSeenMs;
} WDNP_FAIR_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_FAIRNESS {
    WDNP_CONFIG     *Cfg;

    WDNP_FAIR_FLOW   Flows[WDNP_FAIR_BUCKETS];
    UINT32           Count;

    /* ---- کل ظرفیت تخمینی ---- */
    UINT64           TotalCapacityPps;
    UINT64           TotalCapacityBps;
    UINT64           CapacityLastUpdateMs;

    /* ---- مجموع وزن‌های active flowها ---- */
    UINT64           TotalWeight;

    /* ---- آستانه‌ها ---- */
    UINT32           ThrottleThresholdPct;   /* 150% سهم → throttle */
    UINT32           BoostThresholdPct;      /* 30% سهم → boost */
    UINT32           StarvationMs;           /* اگه gaming > این بدون boost */

    /* ---- counters ---- */
    volatile LONG64  TotalThrottled;
    volatile LONG64  TotalBoosted;
    volatile LONG64  TotalStarvationEvents;

    CRITICAL_SECTION Lock;
} WDNP_FAIRNESS;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpFairnessInit(WDNP_FAIRNESS *fn, WDNP_CONFIG *cfg);
VOID   WdnpFairnessDestroy(WDNP_FAIRNESS *fn);

/*
 * ثبت یک پکت (enqueue یا send).
 *   key        : flow key
 *   packet_len : طول پکت (bytes)
 *   cls_hint   : کلاس پیشنهادی (اگه از adaptive یاد گرفت)
 */
VOID   WdnpFairnessOnPacket(WDNP_FAIRNESS *fn,
                             const WDNP_FLOW_KEY *key,
                             UINT32 packet_len,
                             WDNP_FAIR_CLASS cls_hint);

/*
 * ارزیابی قبل از ارسال.
 *   key       : flow key
 *   now_ms    : زمان فعلی
 *
 * Returns:
 *   WDNP_FAIR_ALLOW / THROTTLE / BOOST
 */
WDNP_FAIR_DECISION WdnpFairnessEvaluate(WDNP_FAIRNESS *fn,
                                         const WDNP_FLOW_KEY *key,
                                         UINT64 now_ms);

/*
 * تنظیم کلاس flow.
 */
VOID   WdnpFairnessSetClass(WDNP_FAIRNESS *fn,
                             const WDNP_FLOW_KEY *key,
                             WDNP_FAIR_CLASS cls);

WDNP_FAIR_CLASS WdnpFairnessGetClass(WDNP_FAIRNESS *fn,
                                      const WDNP_FLOW_KEY *key);

/*
 * تنظیم ظرفیت کل (از Shaper یا BBR).
 */
VOID   WdnpFairnessSetCapacity(WDNP_FAIRNESS *fn,
                                UINT64 capacity_pps,
                                UINT64 capacity_bps);

/* Query */
UINT64 WdnpFairnessGetFlowRate(WDNP_FAIRNESS *fn,
                                const WDNP_FLOW_KEY *key);
double WdnpFairnessGetFlowFairnessScore(WDNP_FAIRNESS *fn,
                                         const WDNP_FLOW_KEY *key);

/* Cleanup */
VOID   WdnpFairnessRemoveFlow(WDNP_FAIRNESS *fn, const WDNP_FLOW_KEY *key);
UINT32 WdnpFairnessCleanupStale(WDNP_FAIRNESS *fn,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms);
								 
/* ★★ Phase 3 — برای Fairness → Shaper chain */
UINT64 WdnpFairnessGetStarvationEvents(WDNP_FAIRNESS *fn);
UINT64 WdnpFairnessGetThrottledCount(WDNP_FAIRNESS *fn);
UINT64 WdnpFairnessGetBoostedCount(WDNP_FAIRNESS *fn);

/* JSON + tick */
char  *WdnpFairnessStatsJson(WDNP_FAIRNESS *fn);
VOID   WdnpFairnessTick(WDNP_FAIRNESS *fn, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_FAIRNESS_H */