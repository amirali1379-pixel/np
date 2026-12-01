/*
 * windivert_np_tcp_infer.c
 *
 * ★ Passive TCP Loss Inference — v2.0 ★
 *
 * الگوریتم تشخیص (به ترتیب اولویت):
 *
 *   1) RETRANSMIT (قطعی):
 *      seq در ring موجود باشد → قطعاً یک retransmit است.
 *
 *   2) FORWARD PROGRESS:
 *      seq == expected → پکت بعدی طبیعی، هیچ طبقه‌بندی نکن.
 *
 *   3) GAP AHEAD:
 *      seq > expected → یک gap در جریان دیتا باز شده. هیچ طبقه‌بندی
 *      نکن (منتظر بمان تا پکت گم‌شده برسد). اگر gap طولانی شد،
 *      expected رو به seq ببر جلو.
 *
 *   4) REORDER (طبقه‌بندی محافظه‌کارانه):
 *      seq < expected ولی نزدیک (فاصله < REORDER_WINDOW)
 *      → احتمالاً reorder.
 *
 *   5) TOO OLD:
 *      seq < expected - REORDER_WINDOW → نادیده بگیر (session قدیمی
 *      یا retransmit بسیار کهنه که از ring افتاده).
 *
 * تفاوت با نسخه قبلی:
 *   - از ExpectedSeq (نه HighestSeq) برای مقایسه استفاده می‌کنیم
 *   - Reorder window ثابت 32 KB بجای 32*payload
 *   - Ring index/count به UINT16 (باگ wrap در 256 رفع شد)
 *   - Gap timeout: اگر 500ms منتظر بودیم، expected رو جلو می‌بریم
 *   - شمارنده‌ی GapCount برای رصد رویدادهای gap
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_tcp_infer.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* TCP flags                                                     */
/* ============================================================ */

#define TCPI_FIN  0x01
#define TCPI_SYN  0x02
#define TCPI_RST  0x04
#define TCPI_PSH  0x08
#define TCPI_ACK  0x10

/* Gap timeout: اگر این مدت منتظر موندیم و gap پر نشد،
 * expected رو به highest جلو می‌بریم. */
#define WDNP_TCPI_GAP_TIMEOUT_MS 500ULL

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 ntpi_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_TCPI_FLOW *ntpi_find(WDNP_TCP_INFER *ti,
                                  const WDNP_FLOW_KEY *k,
                                  BOOL create)
{
    UINT32 mask = WDNP_TCPI_BUCKETS - 1;
    UINT32 h    = ntpi_hash(k, mask);
    UINT32 i;
    WDNP_TCPI_FLOW *free_slot = NULL;
    WDNP_TCPI_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_TCPI_PROBE_LIMIT; i++) {
        WDNP_TCPI_FLOW *f = &ti->Flows[(h + i) & mask];

        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        if (!lru) return NULL;
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (ti->Count > 0) ti->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse       = TRUE;
    free_slot->Key         = *k;
    free_slot->FlowStartMs = WdnpNowMs();
    free_slot->LastSeenMs  = free_slot->FlowStartMs;
    ti->Count++;
    return free_slot;
}

/* آیا seq در ring دیده شده؟ */
static BOOL ntpi_seq_seen(const UINT32 *recent, UINT16 count, UINT32 seq)
{
    UINT16 i;
    for (i = 0; i < count; i++) {
        if (recent[i] == seq) return TRUE;
    }
    return FALSE;
}

/* push seq به ring */
static VOID ntpi_push_seq(UINT32 *recent, UINT16 *idx, UINT16 *count, UINT32 seq)
{
    recent[*idx] = seq;
    *idx = (UINT16)((*idx + 1) % WDNP_TCPI_SEQ_HISTORY);
    if (*count < WDNP_TCPI_SEQ_HISTORY) (*count)++;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpTcpInferInit(WDNP_TCP_INFER *ti, WDNP_CONFIG *cfg)
{
    if (!ti || !cfg) return FALSE;

    WdnpZero(ti, sizeof(*ti));
    ti->Cfg = cfg;

    if ((WDNP_TCPI_BUCKETS & (WDNP_TCPI_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&ti->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "TCPI init: buckets=%u seq_history=%u reorder_window=%u\n",
        (unsigned)WDNP_TCPI_BUCKETS,
        (unsigned)WDNP_TCPI_SEQ_HISTORY,
        (unsigned)WDNP_TCPI_REORDER_WINDOW);

    return TRUE;
}

VOID WdnpTcpInferDestroy(WDNP_TCP_INFER *ti)
{
    if (!ti) return;
    DeleteCriticalSection(&ti->Lock);
}

/* ============================================================ */
/* ★ Core classification per direction                          */
/* ============================================================ */

/*
 * طبقه‌بندی یک پکت TCP در یک جهت.
 *
 * Returns: TRUE اگر retransmit یا reorder تشخیص داده شد.
 */
static VOID ntpi_classify_seq(
    WDNP_TCP_INFER *ti,
    UINT32          seq,
    UINT16          payload_len,
    BOOL            is_syn,
    BOOL            is_fin,
    UINT64          now_ms,
    /* per-direction state */
    UINT32         *highest_seq,
    UINT32         *expected_seq,
    UINT32         *recent_seq,
    UINT16         *recent_idx,
    UINT16         *recent_count,
    UINT32         *retransmit_count,
    UINT32         *reorder_count,
    UINT32         *gap_count,
    UINT64         *last_progress_ms,
    /* output */
    BOOL           *out_is_retransmit,
    BOOL           *out_is_reorder)
{
    BOOL seen;
    UINT32 seq_end;
    INT32  seq_diff;

    *out_is_retransmit = FALSE;
    *out_is_reorder    = FALSE;

    /* فقط data و SYN/FIN به seq classification می‌رن */
    if (payload_len == 0 && !is_syn && !is_fin)
        return;

    /* ★★ SYN و FIN هر کدوم 1 بایت seq مصرف می‌کنن (RFC 793) */
    seq_end = seq + payload_len;
    if (is_syn) seq_end += 1;
    if (is_fin) seq_end += 1;

    /* ---- 1. Retransmit detection (definitive) ---- */
    seen = ntpi_seq_seen(recent_seq, *recent_count, seq);

    if (seen) {
        *out_is_retransmit = TRUE;
        (*retransmit_count)++;
        InterlockedIncrement64(&ti->TotalRetransmits);
        /* پکت تکراری نباید state رو تغییر بده */
        return;
    }

    /* ---- 2. Push to ring (before further checks) ---- */
    ntpi_push_seq(recent_seq, recent_idx, recent_count, seq);

    /* ---- 3. First packet for this direction ---- */
    if (*highest_seq == 0) {
        *highest_seq     = seq_end;
        *expected_seq    = seq_end;
        *last_progress_ms = now_ms;
        return;
    }

    /* ---- 4. Update highest_seq ---- */
    {
        INT32 end_diff = (INT32)(seq_end - *highest_seq);
        if (end_diff > 0) {
            *highest_seq = seq_end;
        }
    }

    /* ---- 5. Classification using ExpectedSeq ---- */
    seq_diff = (INT32)(seq - *expected_seq);

    if (seq_diff == 0) {
        /* Forward progress: این دقیقاً پکت بعدی بود */
        *expected_seq     = seq_end;
        *last_progress_ms = now_ms;
        return;
    }

    if (seq_diff > 0) {
        /* Gap ahead: seq > expected.
         *
         * این یه gap باز کرده. چه خبر؟
         *   - ممکنه natural in-flight packet باشه
         *   - ممکنه loss باشه
         *   - ممکنه reorder باشه
         * نمی‌تونیم بگیم. منتظر بمان.
         *
         * چک: اگر خیلی طول کشیده و هنوز gap بازه، expected رو جلو ببر
         * تا از گیر کردن در state جلوگیری کنیم.
         */
        if (*last_progress_ms != 0 &&
            (now_ms - *last_progress_ms) > WDNP_TCPI_GAP_TIMEOUT_MS) {

            UINT32 gap_size = seq - *expected_seq;
            if (gap_size >= WDNP_TCPI_MIN_GAP) {
                (*gap_count)++;
                InterlockedIncrement64(&ti->TotalGaps);
            }

            /* Assume missing packets are lost, advance expected */
            *expected_seq     = seq_end;
            *last_progress_ms = now_ms;
        }
        return;
    }

    /* seq_diff < 0: seq عقب‌تر از expected.
     *
     * این یعنی پکت با تأخیر رسیده. سه حالت:
     *   a) نزدیک به expected → reorder
     *   b) دور از expected (ولی در ring نیست) → محتملاً retransmit کهنه
     *   c) خیلی دور → session قدیمی
     */

    {
        UINT32 distance = *expected_seq - seq;

        if (distance <= WDNP_TCPI_REORDER_WINDOW) {
            /* ★ Reorder واقعی */
            *out_is_reorder = TRUE;
            (*reorder_count)++;
            InterlockedIncrement64(&ti->TotalReorders);
        }
        /* در غیر این صورت: نادیده بگیر */
    }
}

/* ============================================================ */
/* On Packet                                                     */
/* ============================================================ */

VOID WdnpTcpInferOnPacket(WDNP_TCP_INFER *ti,
                           const WDNP_FLOW_KEY *key,
                           UINT32 seq,
                           UINT32 ack,
                           UINT8  flags,
                           UINT16 payload_len,
                           WDNP_TCPI_DIR dir,
                           UINT64 now_ms)
{
    WDNP_TCPI_FLOW *f;
    BOOL is_syn, is_fin, is_rst, is_ack;
    BOOL is_dup_ack    = FALSE;
    BOOL is_retransmit = FALSE;
    BOOL is_reorder    = FALSE;

    if (!ti || !key) return;
    if (key->Protocol != WDNP_IPPROTO_TCP) return;

    is_syn = (flags & TCPI_SYN) != 0;
    is_fin = (flags & TCPI_FIN) != 0;
    is_rst = (flags & TCPI_RST) != 0;
    is_ack = (flags & TCPI_ACK) != 0;

    EnterCriticalSection(&ti->Lock);

    f = ntpi_find(ti, key, TRUE);
    if (!f) {
        LeaveCriticalSection(&ti->Lock);
        return;
    }

    /* ---- Global stats ---- */
    f->TotalPackets++;
    f->TotalBytes += payload_len;

    if (payload_len > 0)               f->TotalDataPackets++;
    if (is_syn)                        f->TotalSynPackets++;
    if (is_fin)                        f->TotalFinPackets++;
    if (is_rst)                        f->TotalRstPackets++;
    if (payload_len == 0 && is_ack)    f->TotalAckPackets++;

    /* ---- Per-direction classification ---- */
    if (dir == WDNP_TCPI_DIR_C2S) {
        /* Dup ACK detection */
        if (payload_len == 0 && is_ack && !is_syn && !is_fin) {
            if (f->LastAckC2S != 0 && ack == f->LastAckC2S) {
                is_dup_ack = TRUE;
                f->DupAckCountC2S++;
                InterlockedIncrement64(&ti->TotalDupAcks);
            } else if (f->LastAckC2S != ack) {
                f->DupAckCountC2S = 0;
            }
            f->LastAckC2S = ack;
        }

        ntpi_classify_seq(
            ti, seq, payload_len, is_syn, is_fin, now_ms,
            &f->HighestSeqC2S,
            &f->ExpectedSeqC2S,
            f->RecentSeqC2S,
            &f->RecentSeqIdxC2S,
            &f->RecentSeqCountC2S,
            &f->RetransmitCountC2S,
            &f->ReorderCountC2S,
            &f->GapCountC2S,
            &f->LastProgressMsC2S,
            &is_retransmit,
            &is_reorder);

        if (is_ack && ack > f->HighestAckC2S)
            f->HighestAckC2S = ack;

        f->LastSeqC2S = seq;

    } else {
        /* S2C */
        if (payload_len == 0 && is_ack && !is_syn && !is_fin) {
            if (f->LastAckS2C != 0 && ack == f->LastAckS2C) {
                is_dup_ack = TRUE;
                f->DupAckCountS2C++;
                InterlockedIncrement64(&ti->TotalDupAcks);
            } else if (f->LastAckS2C != ack) {
                f->DupAckCountS2C = 0;
            }
            f->LastAckS2C = ack;
        }

        ntpi_classify_seq(
            ti, seq, payload_len, is_syn, is_fin, now_ms,
            &f->HighestSeqS2C,
            &f->ExpectedSeqS2C,
            f->RecentSeqS2C,
            &f->RecentSeqIdxS2C,
            &f->RecentSeqCountS2C,
            &f->RetransmitCountS2C,
            &f->ReorderCountS2C,
            &f->GapCountS2C,
            &f->LastProgressMsS2C,
            &is_retransmit,
            &is_reorder);

        if (is_ack && ack > f->HighestAckS2C)
            f->HighestAckS2C = ack;

        f->LastSeqS2C = seq;
    }

    /* ---- Update per-flow rate estimates ---- */
    if (f->TotalDataPackets > 0) {
        double data_total    = (double)f->TotalDataPackets;
        double retrans_total = (double)(f->RetransmitCountC2S +
                                         f->RetransmitCountS2C);
        double reorder_total = (double)(f->ReorderCountC2S +
                                         f->ReorderCountS2C);

        f->LossRateEstimate       = retrans_total / (data_total + retrans_total + 1.0);
        f->RetransmitRateEstimate = retrans_total / (data_total + 1.0);
        f->ReorderRateEstimate    = reorder_total / (data_total + 1.0);

        if (f->LossRateEstimate       > 1.0) f->LossRateEstimate       = 1.0;
        if (f->RetransmitRateEstimate > 1.0) f->RetransmitRateEstimate = 1.0;
        if (f->ReorderRateEstimate    > 1.0) f->ReorderRateEstimate    = 1.0;
    }

    f->LastSeenMs = now_ms;

    if (is_rst) InterlockedIncrement64(&ti->TotalRst);
    if (is_fin) InterlockedIncrement64(&ti->TotalFin);

    InterlockedIncrement64(&ti->TotalPackets);

    /* ---- Trace logs ---- */
    if (is_retransmit) {
        WdxControlLogAt(CC_LOG_TRACE,
            "TCPI RETX dir=%s seq=%u ack=%u len=%u\n",
            (dir == WDNP_TCPI_DIR_C2S) ? "C2S" : "S2C",
            (unsigned)seq, (unsigned)ack, (unsigned)payload_len);
    }
    if (is_reorder) {
        WdxControlLogAt(CC_LOG_TRACE,
            "TCPI REORDER dir=%s seq=%u exp=%u len=%u\n",
            (dir == WDNP_TCPI_DIR_C2S) ? "C2S" : "S2C",
            (unsigned)seq,
            (unsigned)((dir == WDNP_TCPI_DIR_C2S) ? f->ExpectedSeqC2S : f->ExpectedSeqS2C),
            (unsigned)payload_len);
    }
    if (is_dup_ack &&
        ((dir == WDNP_TCPI_DIR_C2S) ? f->DupAckCountC2S : f->DupAckCountS2C) >= 3) {
        WdxControlLogAt(CC_LOG_TRACE,
            "TCPI 3xDUPACK dir=%s ack=%u count=%u\n",
            (dir == WDNP_TCPI_DIR_C2S) ? "C2S" : "S2C",
            (unsigned)ack,
            (unsigned)((dir == WDNP_TCPI_DIR_C2S) ? f->DupAckCountC2S : f->DupAckCountS2C));
    }

    LeaveCriticalSection(&ti->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

BOOL WdnpTcpInferGetFlowStats(WDNP_TCP_INFER *ti,
                               const WDNP_FLOW_KEY *key,
                               double *out_loss_rate,
                               double *out_reorder_rate,
                               double *out_retransmit_rate)
{
    WDNP_TCPI_FLOW *f;
    BOOL ok = FALSE;

    if (!ti || !key) return FALSE;

    EnterCriticalSection(&ti->Lock);
    f = ntpi_find(ti, key, FALSE);
    if (f) {
        if (out_loss_rate)       *out_loss_rate       = f->LossRateEstimate;
        if (out_reorder_rate)    *out_reorder_rate    = f->ReorderRateEstimate;
        if (out_retransmit_rate) *out_retransmit_rate = f->RetransmitRateEstimate;
        ok = TRUE;
    }
    LeaveCriticalSection(&ti->Lock);
    return ok;
}

double WdnpTcpInferGetGlobalLossRate(WDNP_TCP_INFER *ti)
{
    double v;
    if (!ti) return 0.0;
    EnterCriticalSection(&ti->Lock);
    v = ti->GlobalLossRate;
    LeaveCriticalSection(&ti->Lock);
    return v;
}

double WdnpTcpInferGetGlobalReorderRate(WDNP_TCP_INFER *ti)
{
    double v;
    if (!ti) return 0.0;
    EnterCriticalSection(&ti->Lock);
    v = ti->GlobalReorderRate;
    LeaveCriticalSection(&ti->Lock);
    return v;
}

double WdnpTcpInferGetGlobalRetransmitRate(WDNP_TCP_INFER *ti)
{
    double v;
    if (!ti) return 0.0;
    EnterCriticalSection(&ti->Lock);
    v = ti->GlobalRetransmitRate;
    LeaveCriticalSection(&ti->Lock);
    return v;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpTcpInferRemoveFlow(WDNP_TCP_INFER *ti, const WDNP_FLOW_KEY *key)
{
    WDNP_TCPI_FLOW *f;

    if (!ti || !key) return;

    EnterCriticalSection(&ti->Lock);
    f = ntpi_find(ti, key, FALSE);
    if (f) {
        f->InUse = FALSE;
        if (ti->Count > 0) ti->Count--;
    }
    LeaveCriticalSection(&ti->Lock);
}

UINT32 WdnpTcpInferCleanupStale(WDNP_TCP_INFER *ti,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!ti) return 0;

    EnterCriticalSection(&ti->Lock);
    for (i = 0; i < WDNP_TCPI_BUCKETS; i++) {
        WDNP_TCPI_FLOW *f = &ti->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (ti->Count > 0) ti->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&ti->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpTcpInferStatsJson(WDNP_TCP_INFER *ti)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    double loss, reorder, retransmit;

    if (!ti) return NULL;

    EnterCriticalSection(&ti->Lock);
    flows      = ti->Count;
    loss       = ti->GlobalLossRate;
    reorder    = ti->GlobalReorderRate;
    retransmit = ti->GlobalRetransmitRate;
    LeaveCriticalSection(&ti->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"total_packets\":%lld,"
        "\"total_retransmits\":%lld,"
        "\"total_dup_acks\":%lld,"
        "\"total_reorders\":%lld,"
        "\"total_gaps\":%lld,"
        "\"total_rst\":%lld,"
        "\"total_fin\":%lld,"
        "\"global_loss_rate\":%.5f,"
        "\"global_reorder_rate\":%.5f,"
        "\"global_retransmit_rate\":%.5f"
        "}",
        (unsigned)flows,
        (long long)InterlockedCompareExchange64(&ti->TotalPackets, 0, 0),
        (long long)InterlockedCompareExchange64(&ti->TotalRetransmits, 0, 0),
        (long long)InterlockedCompareExchange64(&ti->TotalDupAcks, 0, 0),
        (long long)InterlockedCompareExchange64(&ti->TotalReorders, 0, 0),
        (long long)InterlockedCompareExchange64(&ti->TotalGaps, 0, 0),
        (long long)InterlockedCompareExchange64(&ti->TotalRst, 0, 0),
        (long long)InterlockedCompareExchange64(&ti->TotalFin, 0, 0),
        loss, reorder, retransmit);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpTcpInferTick(WDNP_TCP_INFER *ti, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 flows;
    UINT64 total_data = 0;
    UINT64 total_retx = 0;
    UINT64 total_reorder = 0;
    UINT64 total_gaps = 0;

    if (!ti) return;

    EnterCriticalSection(&ti->Lock);
    for (i = 0; i < WDNP_TCPI_BUCKETS; i++) {
        WDNP_TCPI_FLOW *f = &ti->Flows[i];
        if (!f->InUse) continue;
        total_data    += f->TotalDataPackets;
        total_retx    += (UINT64)f->RetransmitCountC2S + f->RetransmitCountS2C;
        total_reorder += (UINT64)f->ReorderCountC2S + f->ReorderCountS2C;
        total_gaps    += (UINT64)f->GapCountC2S + f->GapCountS2C;
    }
    flows = ti->Count;

    if (total_data > 0) {
        ti->GlobalRetransmitRate = (double)total_retx / (double)total_data;
        ti->GlobalLossRate       = ti->GlobalRetransmitRate;
        ti->GlobalReorderRate    = (double)total_reorder / (double)total_data;
        if (ti->GlobalLossRate    > 1.0) ti->GlobalLossRate    = 1.0;
        if (ti->GlobalReorderRate > 1.0) ti->GlobalReorderRate = 1.0;
    }
    LeaveCriticalSection(&ti->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 10000ULL)
        return;
    last_log_ms = now_ms;

    if (flows > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "TCPI tick: flows=%u loss=%.3f%% reorder=%.3f%% retx=%.3f%% "
            "data_pkts=%llu retx=%llu gaps=%llu\n",
            (unsigned)flows,
            ti->GlobalLossRate * 100.0,
            ti->GlobalReorderRate * 100.0,
            ti->GlobalRetransmitRate * 100.0,
            (unsigned long long)total_data,
            (unsigned long long)total_retx,
            (unsigned long long)total_gaps);
    }
}