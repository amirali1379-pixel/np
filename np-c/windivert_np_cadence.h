/*
 * windivert_np_cadence.h
 *
 * ★ Packet Cadence Analyzer ★
 *
 * تشخیص الگوی زمانی (cadence) پکت‌های بازی.
 *
 * چرا مهمه:
 *   بازی‌ها معمولاً یک tick rate ثابت دارن:
 *     - CS2/Valorant: 64 tick/s → interval ~15.6ms
 *     - Albion Online: 20 tick/s → interval ~50ms
 *     - Minecraft: 20 tick/s → interval ~50ms
 *     - Fortnite: 30 tick/s → interval ~33.3ms
 *   اگه این الگو رو تشخیص بدیم، می‌تونیم:
 *     - بازی رو قطعی تشخیص بدیم (fingerprint تکمیلی)
 *     - jitter واقعی رو از جیتر شبکه جدا کنیم
 *     - پیش‌بینی کنیم پکت بعدی کِی میاد
 *     - pacing رو با tick rate sync کنیم
 *
 * روش تشخیص:
 *   - histogram از inter-packet intervals
 *   - dominant interval = mode
 *   - اگه dominant interval در بازه‌ی tick های بازی باشه
 *     و بقیه نمونه‌ها هم دور همون جمع بشن → cadence detected
 *   - confidence = fraction نمونه‌ها که نزدیک dominant هستند
 *
 * خروجی:
 *   - dominant interval (µs)
 *   - tick rate (Hz)
 *   - confidence (0..100)
 *   - jitter (std dev around dominant)
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_CADENCE_H
#define __WINDIVERT_NP_CADENCE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_CD_BUCKETS          4096u
#define WDNP_CD_PROBE_LIMIT      32u
#define WDNP_CD_HIST_BINS        64u     /* histogram از interval ها */
#define WDNP_CD_SAMPLE_RING      128u    /* rolling window */
#define WDNP_CD_MIN_SAMPLES      20u     /* حداقل نمونه برای تشخیص */
#define WDNP_CD_MIN_CONFIDENCE   60u     /* حداقل confidence برای "detected" */

/* پنجره‌ی interval (µs) — از 5ms تا 200ms */
#define WDNP_CD_INTERVAL_MIN_US  5000u
#define WDNP_CD_INTERVAL_MAX_US  200000u

/* ============================================================ */
/* Tick rate های شناخته‌شده (برای label)                         */
/* ============================================================ */

typedef enum {
    WDNP_CD_RATE_UNKNOWN = 0,
    WDNP_CD_RATE_10HZ    = 10,     /* 100ms */
    WDNP_CD_RATE_20HZ    = 20,     /* 50ms */
    WDNP_CD_RATE_30HZ    = 30,     /* 33.3ms */
    WDNP_CD_RATE_60HZ    = 60,     /* 16.6ms */
    WDNP_CD_RATE_64HZ    = 64,     /* 15.6ms */
    WDNP_CD_RATE_100HZ   = 100,    /* 10ms */
    WDNP_CD_RATE_120HZ   = 120,    /* 8.3ms */
    WDNP_CD_RATE_128HZ   = 128,    /* 7.8ms */
    WDNP_CD_RATE_144HZ   = 144,    /* 6.9ms */
    WDNP_CD_RATE_240HZ   = 240,    /* 4.2ms */
} WDNP_CD_RATE;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ---- rolling window of intervals ---- */
    UINT32          Intervals[WDNP_CD_SAMPLE_RING];
    UINT8           IntIdx;
    UINT8           IntCount;

    /* ---- histogram از interval ها ---- */
    UINT32          Histogram[WDNP_CD_HIST_BINS];
    UINT32          HistogramTotal;

    /* ---- dominant interval ---- */
    UINT32          DominantIntervalUs;
    UINT32          DominantBinIdx;
    UINT32          DominantCount;

    /* ---- tick rate ---- */
    WDNP_CD_RATE    Rate;
    UINT32          RateHz;             /* برای موارد غیراستاندارد */
    UINT8           Confidence;         /* 0..100 */

    /* ---- jitter around dominant ---- */
    UINT32          JitterUs;           /* std dev از نمونه‌های نزدیک dominant */

    /* ---- timing ---- */
    UINT64          LastPacketUs;
    UINT64          LastDetectMs;
    UINT64          LastSeenMs;
    UINT64          FlowStartMs;

    /* ---- آمار ---- */
    UINT64          TotalPackets;
    UINT64          TotalDetections;
    UINT64          TotalRateChanges;

    /* ---- burst detection ---- */
    UINT32          ShortBurstCount;    /* پکت‌های پشت‌سرهم < 1ms */

    /* ★ NEW — Preemptive cadence scheduling state.
     * Predicted next-packet arrival time + accuracy counters.
     * Updated in WdnpCadenceOnPacket (prediction + accuracy check) and
     * WdnpCadenceTick (arming/disarming based on proximity to NextExpectedUs). */
    UINT64          NextExpectedUs;     /* predicted next arrival (µs) */
    BOOL            CurrentlyArmed;     /* TRUE between arm and packet arrival */
    UINT64          PreemptArmed;       /* times we armed for this flow */
    UINT64          PreemptHits;        /* packets arriving within PreemptHitToleranceUs of NextExpectedUs */
    UINT64          PreemptMisses;      /* armed but no packet within PreemptMissTimeoutUs */
} WDNP_CD_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_CADENCE {
    WDNP_CONFIG     *Cfg;

    WDNP_CD_FLOW     Flows[WDNP_CD_BUCKETS];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalDetections;
    volatile LONG64  TotalRateChanges;
    volatile LONG64  TotalDetected60Hz;
    volatile LONG64  TotalDetected64Hz;
    volatile LONG64  TotalDetected20Hz;

    /* ★ NEW — Preemptive scheduling aggregate counters (atomic).
     * Read by stats JSON, incremented from WdnpCadenceOnPacket (per-flow
     * accuracy) and WdnpCadenceTick (arming/misses). */
    volatile LONG64  PreemptArmsTotal;        /* total arm events across all flows */
    volatile LONG64  PreemptHitsTotal;        /* packets arriving within tolerance of prediction */
    volatile LONG64  PreemptMissesTotal;      /* predictions that timed out without a packet */
    volatile LONG64  TimerResolutionBoosts;   /* timeBeginPeriod(1) invocations */

    /* ★ NEW — Process-wide timer resolution state.
     * Protected by Lock (no separate sync — only mutated inside the
     * existing critical section in WdnpCadenceTick). */
    BOOL             TimerResolutionHigh;     /* is timer currently at 1ms? */
    UINT64           TimerHighSinceMs;        /* when we last raised it */

    CRITICAL_SECTION Lock;
} WDNP_CADENCE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpCadenceInit(WDNP_CADENCE *cd, WDNP_CONFIG *cfg);
VOID   WdnpCadenceDestroy(WDNP_CADENCE *cd);

/*
 * روی هر پکت صدا بزن.
 *   key          : flow key
 *   now_ms       : زمان فعلی
 *
 * خودش interval رو حساب می‌کنه، histogram رو آپدیت می‌کنه،
 * و هر N نمونه تشخیص می‌ده.
 */
VOID   WdnpCadenceOnPacket(WDNP_CADENCE *cd,
                            const WDNP_FLOW_KEY *key,
                            UINT64 now_ms);

/*
 * گرفتن dominant interval flow (µs).
 * Returns 0 اگه تشخیص نداده.
 */
UINT32 WdnpCadenceGetIntervalUs(WDNP_CADENCE *cd,
                                 const WDNP_FLOW_KEY *key);

/*
 * گرفتن tick rate flow (Hz).
 * Returns 0 اگه تشخیص نداده.
 */
UINT32 WdnpCadenceGetRateHz(WDNP_CADENCE *cd,
                             const WDNP_FLOW_KEY *key);

/*
 * گرفتن confidence (0..100).
 */
UINT8 WdnpCadenceGetConfidence(WDNP_CADENCE *cd,
                                const WDNP_FLOW_KEY *key);

/*
 * گرفتن jitter (std dev around dominant).
 */
UINT32 WdnpCadenceGetJitterUs(WDNP_CADENCE *cd,
                               const WDNP_FLOW_KEY *key);

/*
 * گرفتن همه‌ی اطلاعات classification.
 */
BOOL   WdnpCadenceGetFull(WDNP_CADENCE *cd,
                           const WDNP_FLOW_KEY *key,
                           UINT32 *out_interval_us,
                           UINT32 *out_rate_hz,
                           UINT8 *out_confidence,
                           UINT32 *out_jitter_us);

/*
 * چک سریع: آیا این flow الگوی tick ثابت داره؟
 */
BOOL   WdnpCadenceIsRegular(WDNP_CADENCE *cd,
                             const WDNP_FLOW_KEY *key);

/* Cleanup */
VOID   WdnpCadenceRemoveFlow(WDNP_CADENCE *cd,
                              const WDNP_FLOW_KEY *key);
UINT32 WdnpCadenceCleanupStale(WDNP_CADENCE *cd,
                                UINT64 now_ms,
                                UINT64 max_idle_ms);

/* JSON + tick */
char  *WdnpCadenceStatsJson(WDNP_CADENCE *cd);
VOID   WdnpCadenceTick(WDNP_CADENCE *cd, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_CADENCE_H */