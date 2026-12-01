/*
 * windivert_np_tcp_infer.h
 *
 * ★ Passive TCP Loss Inference — v2.0 ★
 *
 * تخمین loss و retransmission از روی مشاهده‌ی پکت‌های TCP.
 *
 * استنتاج:
 *   - retransmit: seq تکراری در ring
 *   - reorder: seq عقب‌تر از expected ولی نزدیک (local window)
 *   - gap-filling: seq > expected ولی seq قبلاً دیده نشده — نمی‌شماریم
 *   - loss: proxy = retransmit count
 *
 * بهبودهای v2.0:
 *   - RecentSeqIdx/Count به UINT16 (رفع باگ wrap در 256)
 *   - ExpectedSeq جدا از HighestSeq برای تشخیص بهتر gap-filling
 *   - Reorder window کوچک و ثابت (32 KB بجای 32*MSS)
 *   - LastProgressMs برای handle کردن hole timeout
 *   - Track lost_in_gap برای شمارش gap رویدادهای قابل توجه
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_TCP_INFER_H
#define __WINDIVERT_NP_TCP_INFER_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_TCPI_BUCKETS        4096u
#define WDNP_TCPI_PROBE_LIMIT    32u
#define WDNP_TCPI_SEQ_HISTORY    2048u    /* rolling window of seq observations */
#define WDNP_TCPI_DUP_ACK_WINDOW 16u
#define WDNP_TCPI_RING_RATE      64u

/*
 * ★ پنجره‌ی reorder (بایت)
 * پکتی که seq آن در بازه‌ی [expected - WINDOW, expected) باشه، reorder
 * شمرده می‌شه. مقدار بزرگ‌تر = تحمل بیشتر برای reorder واقعی، ولی
 * خطر false positive بالاتر.
 *
 * 32 KB ≈ 22 پکت MSS (1440) — منطقی برای BDP معمول اینترنت.
 */
#define WDNP_TCPI_REORDER_WINDOW 32768u

/*
 * ★ حداقل فاصله (بایت) برای تشخیص gap معنی‌دار.
 * gap کوچک‌تر از این مقدار = natural jitter، شمارش نکن.
 */
#define WDNP_TCPI_MIN_GAP        2880u   /* 2 × MSS */

/* ============================================================ */
/* Direction                                                     */
/* ============================================================ */

typedef enum {
    WDNP_TCPI_DIR_C2S = 0,
    WDNP_TCPI_DIR_S2C = 1,
} WDNP_TCPI_DIR;

/* ============================================================ */
/* Per-flow TCP state                                            */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ============================================================ */
    /* C2S direction state                                          */
    /* ============================================================ */
    UINT32          HighestSeqC2S;      /* بیشترین seq+len دیده‌شده */
    UINT32          ExpectedSeqC2S;     /* seq پیوسته‌ی بعدی */
    UINT32          HighestAckC2S;
    UINT32          LastSeqC2S;
    UINT32          LastAckC2S;
    UINT64          LastProgressMsC2S;  /* آخرین باری که ExpectedSeq پیش رفت */

    /* Ring buffer برای تشخیص retransmit */
    UINT32          RecentSeqC2S[WDNP_TCPI_SEQ_HISTORY];
    UINT16          RecentSeqIdxC2S;    /* ★ FIX: UINT16 بجای UINT8 */
    UINT16          RecentSeqCountC2S;  /* ★ FIX */

    /* شمارنده‌ها */
    UINT32          DupAckCountC2S;
    UINT32          LastDupAckSeqC2S;
    UINT32          RetransmitCountC2S;
    UINT32          ReorderCountC2S;
    UINT32          GapCountC2S;        /* تعداد gap های معنی‌دار */

    /* ============================================================ */
    /* S2C direction state                                          */
    /* ============================================================ */
    UINT32          HighestSeqS2C;
    UINT32          ExpectedSeqS2C;
    UINT32          HighestAckS2C;
    UINT32          LastSeqS2C;
    UINT32          LastAckS2C;
    UINT64          LastProgressMsS2C;

    UINT32          RecentSeqS2C[WDNP_TCPI_SEQ_HISTORY];
    UINT16          RecentSeqIdxS2C;
    UINT16          RecentSeqCountS2C;

    UINT32          DupAckCountS2C;
    UINT32          LastDupAckSeqS2C;
    UINT32          RetransmitCountS2C;
    UINT32          ReorderCountS2C;
    UINT32          GapCountS2C;

    /* ============================================================ */
    /* آمار کل flow                                                 */
    /* ============================================================ */
    UINT64          TotalPackets;
    UINT64          TotalBytes;
    UINT64          TotalDataPackets;
    UINT64          TotalAckPackets;
    UINT64          TotalSynPackets;
    UINT64          TotalFinPackets;
    UINT64          TotalRstPackets;

    /* تخمین نرخ‌ها (0.0 .. 1.0) */
    double          LossRateEstimate;
    double          ReorderRateEstimate;
    double          RetransmitRateEstimate;

    /* state */
    UINT64          LastSeenMs;
    UINT64          FlowStartMs;
    UINT16          Mss;
} WDNP_TCPI_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_TCP_INFER {
    WDNP_CONFIG     *Cfg;

    WDNP_TCPI_FLOW   Flows[WDNP_TCPI_BUCKETS];
    UINT32           Count;

    /* counters */
    volatile LONG64  TotalPackets;
    volatile LONG64  TotalRetransmits;
    volatile LONG64  TotalDupAcks;
    volatile LONG64  TotalReorders;
    volatile LONG64  TotalGaps;
    volatile LONG64  TotalRst;
    volatile LONG64  TotalFin;
    volatile LONG64  TotalLossEvents;

    /* aggregate estimates */
    double           GlobalLossRate;
    double           GlobalReorderRate;
    double           GlobalRetransmitRate;

    CRITICAL_SECTION Lock;
} WDNP_TCP_INFER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpTcpInferInit(WDNP_TCP_INFER *ti, WDNP_CONFIG *cfg);
VOID   WdnpTcpInferDestroy(WDNP_TCP_INFER *ti);

VOID   WdnpTcpInferOnPacket(WDNP_TCP_INFER *ti,
                             const WDNP_FLOW_KEY *key,
                             UINT32 seq,
                             UINT32 ack,
                             UINT8  flags,
                             UINT16 payload_len,
                             WDNP_TCPI_DIR dir,
                             UINT64 now_ms);

BOOL   WdnpTcpInferGetFlowStats(WDNP_TCP_INFER *ti,
                                 const WDNP_FLOW_KEY *key,
                                 double *out_loss_rate,
                                 double *out_reorder_rate,
                                 double *out_retransmit_rate);

double WdnpTcpInferGetGlobalLossRate(WDNP_TCP_INFER *ti);
double WdnpTcpInferGetGlobalReorderRate(WDNP_TCP_INFER *ti);
double WdnpTcpInferGetGlobalRetransmitRate(WDNP_TCP_INFER *ti);

VOID   WdnpTcpInferRemoveFlow(WDNP_TCP_INFER *ti, const WDNP_FLOW_KEY *key);
UINT32 WdnpTcpInferCleanupStale(WDNP_TCP_INFER *ti,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms);

char  *WdnpTcpInferStatsJson(WDNP_TCP_INFER *ti);
VOID   WdnpTcpInferTick(WDNP_TCP_INFER *ti, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif