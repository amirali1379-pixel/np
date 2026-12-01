/*
 * windivert_np_ack_compress.h
 *
 * ★ TCP ACK Compression Detector ★
 *
 * تشخیص پدیده‌ی ACK Compression:
 *   وقتی چندین ACK به‌جای رسیدن با فاصله‌ی زمانی طبیعی،
 *   به‌صورت دسته‌ای و فشرده می‌رسن.
 *
 * این اتفاق معمولاً وقتی می‌افته که:
 *   - یک روتر میانی در مسیر ACKها رو buffer کرده
 *   - congestion در جهت reverse path
 *   - shaping یا policer ناهمگون
 *
 * تأثیر روی NP:
 *   - RTT estimation رو گمراه می‌کنه (چون ACKهای فشرده باعث
 *     میشن بعضی RTT sampleها غیرواقعی بشن)
 *   - bandwidth estimation در BBR رو منحرف می‌کنه
 *   - pacing رو خراب می‌کنه
 *
 * کاربرد:
 *   - flag کردن flowهایی که ACK compression دارن
 *   - وزن‌دهی متفاوت به RTT sampleها (اختیاری در RTT tracker)
 *   - ورودی برای CongestionSignalFusion
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_ACK_COMPRESS_H
#define __WINDIVERT_NP_ACK_COMPRESS_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_ACKC_BUCKETS         4096u
#define WDNP_ACKC_PROBE_LIMIT     32u
#define WDNP_ACKC_INTERVAL_RING   64u    /* rolling window of ACK intervals (µs) */
#define WDNP_ACKC_BURST_THRESHOLD 3u     /* N ACK در بازه‌ی کوچک = burst */
#define WDNP_ACKC_BURST_WINDOW_US 200u   /* اگر N ACK در این مدت بیاد = burst */

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ---- rolling window of ACK arrival times (µs) ---- */
    UINT64          AckArrivalUs[WDNP_ACKC_INTERVAL_RING];
    UINT8           ArrivalIdx;
    UINT8           ArrivalCount;

    /* ---- rolling window of ACK intervals (µs) ---- */
    UINT32          IntervalRing[WDNP_ACKC_INTERVAL_RING];
    UINT8           IntervalIdx;
    UINT8           IntervalCount;

    /* ---- burst detection ---- */
    UINT64          LastAckUs;
    UINT32          BurstCounter;         /* تعداد ACK در burst فعلی */
    UINT32          BurstMaxSize;         /* بزرگ‌ترین burst دیده‌شده */
    UINT64          BurstStartUs;

    /* ---- آمار کلی ---- */
    UINT64          TotalAcks;
    UINT64          TotalBursts;
    UINT64          TotalCompressedAcks;  /* تعداد ACKهای داخل burst */
    UINT64          TotalIntervals;

    /* ---- تخمین‌ها ---- */
    UINT32          MeanIntervalUs;
    UINT32          MinIntervalUs;
    UINT32          MaxIntervalUs;
    double          CompressionRatio;     /* 0.0 = نرمال، 1.0 = کاملاً فشرده */

    /* ---- state ---- */
    BOOL            IsCompressed;         /* flag فعلی */
    UINT64          LastSeenMs;
    UINT64          LastBurstMs;
} WDNP_ACKC_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_ACK_COMPRESS {
    WDNP_CONFIG     *Cfg;

    WDNP_ACKC_FLOW   Flows[WDNP_ACKC_BUCKETS];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalAcks;
    volatile LONG64  TotalBursts;
    volatile LONG64  TotalCompressedAcks;
    volatile LONG64  TotalCompressedFlows;

    /* ---- aggregate ---- */
    double           GlobalCompressionRatio;

    CRITICAL_SECTION Lock;
} WDNP_ACK_COMPRESS;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpAckCompressInit(WDNP_ACK_COMPRESS *ac, WDNP_CONFIG *cfg);
VOID   WdnpAckCompressDestroy(WDNP_ACK_COMPRESS *ac);

/*
 * روی هر ACK TCP صدا بزن.
 *
 *   key          : flow key (پروتکل TCP)
 *   ack_number   : TCP ack number (host order)
 *   payload_len  : payload length (برای تشخیص pure ACK)
 *   now_ms       : زمان فعلی
 *
 * این تابع خودش arrival time رو ذخیره می‌کنه، interval حساب می‌کنه،
 * و burst / compression رو تشخیص می‌ده.
 *
 * Returns TRUE اگه این ACK بخشی از یک burst فشرده بود.
 */
BOOL   WdnpAckCompressOnAck(WDNP_ACK_COMPRESS *ac,
                             const WDNP_FLOW_KEY *key,
                             UINT32 ack_number,
                             UINT16 payload_len,
                             UINT64 now_ms);

/* Query */
BOOL   WdnpAckCompressIsFlowCompressed(WDNP_ACK_COMPRESS *ac,
                                        const WDNP_FLOW_KEY *key);

BOOL   WdnpAckCompressGetFlowStats(WDNP_ACK_COMPRESS *ac,
                                    const WDNP_FLOW_KEY *key,
                                    double *out_compression_ratio,
                                    UINT32 *out_mean_interval_us,
                                    UINT32 *out_max_burst);

double WdnpAckCompressGetGlobalRatio(WDNP_ACK_COMPRESS *ac);

/* Cleanup */
VOID   WdnpAckCompressRemoveFlow(WDNP_ACK_COMPRESS *ac,
                                  const WDNP_FLOW_KEY *key);
UINT32 WdnpAckCompressCleanupStale(WDNP_ACK_COMPRESS *ac,
                                    UINT64 now_ms,
                                    UINT64 max_idle_ms);

/* JSON + tick */
char  *WdnpAckCompressStatsJson(WDNP_ACK_COMPRESS *ac);
VOID   WdnpAckCompressTick(WDNP_ACK_COMPRESS *ac, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_ACK_COMPRESS_H */