/*
 * windivert_np_queue_residence.h
 *
 * ★ Queue Residence Tracker ★
 *
 * اندازه‌گیری زمان ماندن هر پکت در صف داخلی Gateway.
 *
 * تفاوت با PathTrace:
 *   PathTrace      = کل زمان RX → TX (شامل پردازش، lock، log)
 *   QueueResidence = فقط زمان صف (بین enqueue و dequeue)
 *
 * کاربرد:
 *   - تفکیک تأخیر صف از تأخیر پردازش
 *   - ورودی برای Bufferbloat Detector
 *   - تشخیص اینکه آیا صف داخلی داره پر می‌شه
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_QUEUE_RESIDENCE_H
#define __WINDIVERT_NP_QUEUE_RESIDENCE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_QR_BUCKETS          4096u   /* power of two */
#define WDNP_QR_PROBE_LIMIT      32u
#define WDNP_QR_MAX_PENDING      64u     /* ring depth per flow */
#define WDNP_QR_HIST_SLOTS       64u     /* 1ms buckets → 0..63ms */
#define WDNP_QR_RING_SAMPLES     64u     /* rolling window of residence samples */

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* FIFO ring of pending enqueue timestamps (µs) */
    UINT64          EnqueueUs[WDNP_QR_MAX_PENDING];
    UINT16          Head;
    UINT16          Count;

    /* Rolling window of recent residence samples (µs) */
    UINT32          Ring[WDNP_QR_RING_SAMPLES];
    UINT8           RingIdx;
    UINT8           RingCount;

    /* Running stats */
    UINT64          Samples;
    UINT64          SumUs;
    UINT32          MinUs;
    UINT32          MaxUs;

    /* Histogram (1ms buckets) */
    UINT32          Hist[WDNP_QR_HIST_SLOTS];

    UINT64          LastSeenMs;
} WDNP_QR_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_QUEUE_RESIDENCE {
    WDNP_CONFIG     *Cfg;

    WDNP_QR_FLOW     Flows[WDNP_QR_BUCKETS];
    UINT32           Count;

    /* Global aggregates */
    volatile LONG64  TotalSamples;
    volatile LONG64  TotalSumUs;
    volatile LONG64  TotalOverflow;   /* pending ring overflow */
    volatile LONG64  TotalSlow;       /* residence > 20ms */

    UINT32           GlobalHist[WDNP_QR_HIST_SLOTS];

    CRITICAL_SECTION Lock;
} WDNP_QUEUE_RESIDENCE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpQueueResidenceInit(WDNP_QUEUE_RESIDENCE *qr, WDNP_CONFIG *cfg);
VOID   WdnpQueueResidenceDestroy(WDNP_QUEUE_RESIDENCE *qr);

/*
 * در لحظه‌ی enqueue صدا بزن — timestamp فعلی ثبت می‌شه.
 * اگه pending ring پر باشه، قدیمی‌ترین دور انداخته می‌شه و
 * TotalOverflow افزایش پیدا می‌کنه.
 */
VOID   WdnpQueueResidenceOnEnqueue(WDNP_QUEUE_RESIDENCE *qr,
                                    const WDNP_FLOW_KEY *key);

/*
 * در لحظه‌ی dequeue صدا بزن — residence محاسبه و ثبت می‌شه.
 * اگر pending خالی باشه، هیچی ثبت نمی‌شه.
 */
VOID   WdnpQueueResidenceOnDequeue(WDNP_QUEUE_RESIDENCE *qr,
                                    const WDNP_FLOW_KEY *key);

/* Query */
BOOL   WdnpQueueResidenceGetFlowAvg(WDNP_QUEUE_RESIDENCE *qr,
                                     const WDNP_FLOW_KEY *key,
                                     UINT32 *out_avg_us);

VOID   WdnpQueueResidenceGetPercentiles(WDNP_QUEUE_RESIDENCE *qr,
                                         UINT32 *out_p50_us,
                                         UINT32 *out_p95_us,
                                         UINT32 *out_p99_us);

/* Cleanup */
VOID   WdnpQueueResidenceRemoveFlow(WDNP_QUEUE_RESIDENCE *qr,
                                     const WDNP_FLOW_KEY *key);
UINT32 WdnpQueueResidenceCleanupStale(WDNP_QUEUE_RESIDENCE *qr,
                                       UINT64 now_ms,
                                       UINT64 max_idle_ms);

/* JSON + periodic log */
char  *WdnpQueueResidenceStatsJson(WDNP_QUEUE_RESIDENCE *qr);
VOID   WdnpQueueResidenceTick(WDNP_QUEUE_RESIDENCE *qr, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_QUEUE_RESIDENCE_H */