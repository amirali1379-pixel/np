/*
 * windivert_np_path_trace.h
 *
 * ★ Path Trace — RX-to-TX Latency Monitor ★
 *
 * اندازه‌گیری دقیق تأخیر داخل Gateway برای هر پکت:
 *   - زمان ورود به pipeline (RX)
 *   - زمان خروج از pipeline (TX)
 *   - تفکیک per-flow و aggregate
 *   - histogram توزیع latency (برای p50/p95/p99)
 *   - تفکیک direction (inbound / outbound)
 *
 * این ماژول پیش‌نیاز این قابلیت‌ها است:
 *   - Bufferbloat Detector (RTT baseline vs load)
 *   - Queue Residence Tracker (delta تأخیر صف)
 *   - Feature Interaction Detector (اثر هر feature روی latency)
 *   - PerFeatureBenefitScorer (سود واقعی هر feature)
 *
 * Packet ownership: NONE
 * هیچ پکتی نگه‌داری یا کپی نمی‌شود — فقط timestamp و شمارنده.
 */

#ifndef __WINDIVERT_NP_PATH_TRACE_H
#define __WINDIVERT_NP_PATH_TRACE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_PT_BUCKETS          4096u   /* power of two */
#define WDNP_PT_PROBE_LIMIT      32u
#define WDNP_PT_HISTOGRAM_SLOTS  64u     /* 0..63 → 0..63 ms با گام ~1ms */
#define WDNP_PT_RING_SAMPLES     128u    /* rolling window per flow */
#define WDNP_PT_MAX_FLOWS        2048u

/* ============================================================ */
/* Direction                                                     */
/* ============================================================ */

typedef enum {
    WDNP_PT_DIR_INBOUND  = 0,   /* از system-2 به سمت اینترنت */
    WDNP_PT_DIR_OUTBOUND = 1,   /* از اینترنت به سمت system-2 */
} WDNP_PT_DIRECTION;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* Rolling window of recent latency samples (µs) */
    UINT32          Ring[WDNP_PT_RING_SAMPLES];
    UINT8           RingIdx;
    UINT8           RingCount;

    /* Running stats */
    UINT64          Samples;
    UINT64          SumUs;
    UINT32          MinUs;
    UINT32          MaxUs;

    /* Histogram (باکت‌های ۱ms) */
    UINT32          Hist[WDNP_PT_HISTOGRAM_SLOTS];

    /* Per direction counts */
    UINT64          InboundCount;
    UINT64          OutboundCount;

    UINT64          LastSeenMs;

    /* Sparkline values (آخرین 8 نمونه برای log) */
    UINT32          Last8[8];
    UINT8           Last8Count;
    UINT8           Last8Idx;
} WDNP_PT_FLOW;

/* ============================================================ */
/* Aggregate + controller                                        */
/* ============================================================ */

typedef struct WDNP_PATH_TRACE {
    WDNP_CONFIG     *Cfg;

    WDNP_PT_FLOW     Flows[WDNP_PT_BUCKETS];
    UINT32           Count;

    /* Global aggregates */
    volatile LONG64  TotalSamples;
    volatile LONG64  TotalSumUs;
    volatile LONG64  TotalDrops;      /* samples > 100ms (suspicious) */

    /* Histogram global (aggregated across all flows) */
    UINT32           GlobalHist[WDNP_PT_HISTOGRAM_SLOTS];

    /* Sparkline سراسری */
    UINT32           GlobalLast8[8];
    UINT8            GlobalLast8Count;
    UINT8            GlobalLast8Idx;

    CRITICAL_SECTION Lock;
} WDNP_PATH_TRACE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpPathTraceInit(WDNP_PATH_TRACE *pt, WDNP_CONFIG *cfg);
VOID   WdnpPathTraceDestroy(WDNP_PATH_TRACE *pt);

/*
 * در ابتدای pipeline صدا بزن — timestamp فعلی را برمی‌گرداند.
 * خیلی سبک است (فقط QueryPerformanceCounter).
 */
UINT64 WdnpPathTraceMarkRx(WDNP_PATH_TRACE *pt);

/*
 * در انتهای pipeline صدا بزن — latency را محاسبه و ثبت می‌کند.
 *
 *   start_us   : خروجی WdnpPathTraceMarkRx
 *   key        : کلید flow (برای per-flow stats)
 *   dir        : جهت
 *
 * این تابع خودش WdxControlLog را در سطوح مناسب صدا می‌زند.
 */
VOID   WdnpPathTraceMarkTx(WDNP_PATH_TRACE *pt,
                            UINT64 start_us,
                            const WDNP_FLOW_KEY *key,
                            WDNP_PT_DIRECTION dir);

/* Query per-flow latency (میانگین µs) */
BOOL   WdnpPathTraceGetFlowAvg(WDNP_PATH_TRACE *pt,
                                const WDNP_FLOW_KEY *key,
                                UINT32 *out_avg_us);

/* Query percentiles از histogram سراسری */
VOID   WdnpPathTraceGetPercentiles(WDNP_PATH_TRACE *pt,
                                    UINT32 *out_p50_us,
                                    UINT32 *out_p95_us,
                                    UINT32 *out_p99_us);

/* Cleanup */
VOID   WdnpPathTraceRemoveFlow(WDNP_PATH_TRACE *pt,
                                const WDNP_FLOW_KEY *key);
UINT32 WdnpPathTraceCleanupStale(WDNP_PATH_TRACE *pt,
                                  UINT64 now_ms,
                                  UINT64 max_idle_ms);

/* JSON diagnostics */
char  *WdnpPathTraceStatsJson(WDNP_PATH_TRACE *pt);

/* Periodic dump به log (اگر level کافی باشه) */
VOID   WdnpPathTraceTick(WDNP_PATH_TRACE *pt, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_PATH_TRACE_H */