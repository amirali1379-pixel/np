/*
 * windivert_np_fingerprint.h
 *
 * ★ Flow Fingerprint ★
 *
 * تشخیص نوع flow بدون process name یا DPI.
 *
 * چون Gateway فقط port + packet می‌بینه، برای تشخیص gaming
 * باید از خود رفتار پکت استفاده کنیم:
 *
 *   - اندازه‌ی پکت (اکثر بازی‌ها <300B، اکثر bulk >1000B)
 *   - نرخ پکت (gaming: 20-120 pps، bulk: 1000+ pps)
 *   - الگوی زمانی (burst های منظم، tick rate)
 *   - نسبت upstream/downstream
 *   - الگوی seq (پیوسته یا پرش‌دار)
 *
 * خروجی: یک score برای هر کلاس + label نهایی.
 * این label به Deadline و Fairness و سایر ماژول‌ها داده می‌شه.
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_FINGERPRINT_H
#define __WINDIVERT_NP_FINGERPRINT_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_FP_BUCKETS          4096u
#define WDNP_FP_PROBE_LIMIT      32u
#define WDNP_FP_SIZE_SAMPLES     64u    /* rolling window of packet sizes */
#define WDNP_FP_INTERVAL_SAMPLES 32u    /* rolling window of inter-packet intervals */
#define WDNP_FP_MIN_SAMPLES      8u     /* حداقل نمونه برای تصمیم */

/* ============================================================ */
/* Flow type                                                     */
/* ============================================================ */

typedef enum {
    WDNP_FP_TYPE_UNKNOWN  = 0,
    WDNP_FP_TYPE_BULK     = 1,   /* دانلود، آپلود فایل */
    WDNP_FP_TYPE_STREAM   = 2,   /* ویدیو، بکاپ */
    WDNP_FP_TYPE_BROWSER  = 3,   /* وب‌گردی */
    WDNP_FP_TYPE_VOICE    = 4,   /* VoIP */
    WDNP_FP_TYPE_GAMING   = 5,   /* بازی عادی */
    WDNP_FP_TYPE_REALTIME = 6,   /* FPS/competitive */
} WDNP_FP_TYPE;

/* ============================================================ */
/* Confidence level                                              */
/* ============================================================ */

typedef enum {
    WDNP_FP_CONF_NONE   = 0,   /* هیچ سرنخی نداریم */
    WDNP_FP_CONF_LOW    = 1,   /* حدس ضعیف */
    WDNP_FP_CONF_MEDIUM = 2,   /* مطمئن نسبی */
    WDNP_FP_CONF_HIGH   = 3,   /* مطمئن */
} WDNP_FP_CONFIDENCE;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ---- rolling window of packet sizes ---- */
    UINT16          SizeRing[WDNP_FP_SIZE_SAMPLES];
    UINT8           SizeIdx;
    UINT8           SizeCount;

    /* ---- rolling window of inter-packet intervals (µs) ---- */
    UINT32          IntervalRing[WDNP_FP_INTERVAL_SAMPLES];
    UINT8           IntervalIdx;
    UINT8           IntervalCount;
    UINT64          LastPacketUs;

    /* ---- direction counters ---- */
    UINT64          PacketsC2S;
    UINT64          PacketsS2C;
    UINT64          BytesC2S;
    UINT64          BytesS2C;

    /* ---- rate estimation ---- */
    UINT64          WindowStartMs;
    UINT32          PacketsThisWindow;
    UINT32          BytesThisWindow;

    /* ---- computed features ---- */
    UINT16          AvgPacketSize;
    UINT16          MinPacketSize;
    UINT16          MaxPacketSize;
    UINT32          AvgIntervalUs;
    UINT32          StdDevIntervalUs;
    UINT32          PacketRatePps;
    double          DirectionRatio;   /* C2S/S2C — gaming ~1، stream ~0.05 */

    /* ---- classification result ---- */
    WDNP_FP_TYPE         Type;
    WDNP_FP_CONFIDENCE   Confidence;

    /* ---- scores per class (0..100) ---- */
    UINT8           ScoreBulk;
    UINT8           ScoreStream;
    UINT8           ScoreBrowser;
    UINT8           ScoreVoice;
    UINT8           ScoreGaming;
    UINT8           ScoreRealtime;

    /* ---- timing ---- */
    UINT64          FlowStartMs;
    UINT64          LastSeenMs;
    UINT64          LastClassifyMs;

    /* ---- last classification was based on N samples ---- */
    UINT32          ClassifySamples;
} WDNP_FP_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_FINGERPRINT {
    WDNP_CONFIG     *Cfg;

    WDNP_FP_FLOW     Flows[WDNP_FP_BUCKETS];
    UINT32           Count;

    /* ---- counters ---- */
    volatile LONG64  TotalClassified;
    volatile LONG64  TotalReclassified;
    volatile LONG64  TotalGamingDetected;
    volatile LONG64  TotalRealtimeDetected;

    CRITICAL_SECTION Lock;
} WDNP_FINGERPRINT;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpFingerprintInit(WDNP_FINGERPRINT *fp, WDNP_CONFIG *cfg);
VOID   WdnpFingerprintDestroy(WDNP_FINGERPRINT *fp);

/*
 * روی هر پکت صدا بزن.
 *   key          : flow key
 *   packet_len   : طول L3 پکت (بایت)
 *   direction    : C2S = 0, S2C = 1
 *   now_ms       : زمان
 *
 * تابع خودش feature استخراج می‌کنه و هر N نمونه classify می‌کنه.
 */
VOID   WdnpFingerprintOnPacket(WDNP_FINGERPRINT *fp,
                                const WDNP_FLOW_KEY *key,
                                UINT32 packet_len,
                                UINT8  direction,
                                UINT64 now_ms);

/*
 * گرفتن classification فعلی flow.
 */
WDNP_FP_TYPE WdnpFingerprintGetType(WDNP_FINGERPRINT *fp,
                                     const WDNP_FLOW_KEY *key);

WDNP_FP_CONFIDENCE WdnpFingerprintGetConfidence(WDNP_FINGERPRINT *fp,
                                                 const WDNP_FLOW_KEY *key);

/* ★ NEW — rate statistics زنده برای decision-making خارج از classification.
 * نرخ از IntervalRing مستقیم حساب می‌شود (به‌روز روی هر پکت).
 * شرط بازگشت TRUE: >= 1 ثانیه از عمر flow، SizeCount >= 8، IntervalCount >= 4.
 */
BOOL   WdnpFingerprintGetRateStats(WDNP_FINGERPRINT *fp,
                                    const WDNP_FLOW_KEY *key,
                                    UINT64 now_ms,
                                    UINT32 *out_rate_pps,
                                    UINT16 *out_avg_size,
                                    UINT32 *out_packets);

/*
 * گرفتن همه‌ی اطلاعات classification.
 *   out_scores: آرایه‌ی 6 عضوی — می‌تونه NULL باشه
 */
BOOL   WdnpFingerprintGetFull(WDNP_FINGERPRINT *fp,
                               const WDNP_FLOW_KEY *key,
                               WDNP_FP_TYPE *out_type,
                               WDNP_FP_CONFIDENCE *out_conf,
                               UINT8 out_scores[6]);

/* Cleanup */
VOID   WdnpFingerprintRemoveFlow(WDNP_FINGERPRINT *fp,
                                  const WDNP_FLOW_KEY *key);
UINT32 WdnpFingerprintCleanupStale(WDNP_FINGERPRINT *fp,
                                    UINT64 now_ms,
                                    UINT64 max_idle_ms);

/* JSON + tick */
char  *WdnpFingerprintStatsJson(WDNP_FINGERPRINT *fp);
VOID   WdnpFingerprintTick(WDNP_FINGERPRINT *fp, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_FINGERPRINT_H */