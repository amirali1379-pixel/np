/*
 * windivert_np_reliability.c
 *
 * Minimal UDP reliability layer (opt-in via [NP]EnableReliability).
 *
 * Wire format for our ACK packet payload (10 bytes):
 *   [0]      magic 0xAC
 *   [1..8]   ack_seq (big-endian u64)
 *   [9]      SACK block count (0 in this build)
 *
 * Packet ownership: NONE — the engine copies segment payloads into
 * its own heap buffers; callers own the returned buffers.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_reliability.h"
#include "windivert_np_pool.h"

/* ============================================================ */
/* ★★ Forward decls — این توابع قبل از تعریف‌شون استفاده می‌شن    */
/* ============================================================ */

static UINT8 *nprel_alloc(WDNP_RELIABILITY *r, SIZE_T size);
static VOID   nprel_free (WDNP_RELIABILITY *r, UINT8 *p);

/* ============================================================ */
/* Internal helpers                                              */
/* ============================================================ */
static WDNP_REL_FLOW *nprel_find(WDNP_RELIABILITY *r,
                                  const WDNP_FLOW_KEY *k,
                                  BOOL create)
{
    UINT32 i;
    WDNP_REL_FLOW *free_slot = NULL;

    for (i = 0; i < WDNP_REL_MAX_FLOWS; i++) {
        WDNP_REL_FLOW *f = &r->Flows[i];
        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;
        if (!f->InUse && !free_slot)
            free_slot = f;
    }

    if (create && free_slot) {
        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse       = TRUE;
        free_slot->Key         = *k;
        free_slot->LastUpdateMs= WdnpNowMs();
        free_slot->LastAckSeq  = 0;
        free_slot->HasLastAck  = FALSE;
        free_slot->Srtt        = 0.0;
        free_slot->Rttvar      = 0.0;
        free_slot->Rto         = (double)r->Cfg->Retransmission.UdpInitialRto;
        r->FlowCount++;
        return free_slot;
    }
    return NULL;
}

static VOID nprel_reset_flow(WDNP_RELIABILITY *r, WDNP_REL_FLOW *f)
{
    UINT32 i;
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        if (f->Segments[i].InUse && f->Segments[i].Data) {
            nprel_free(r, f->Segments[i].Data);   /* ★★ */
            f->Segments[i].Data = NULL;
        }
        f->Segments[i].InUse = FALSE;
    }
    f->SegmentCount = 0;
}

/*
 * Find the slot with the smallest Seq (oldest). Used for eviction when
 * the segment ring is full. Returns NULL if no segments.
 */
static WDNP_REL_SEGMENT *nprel_oldest(WDNP_REL_FLOW *f)
{
    UINT32 i;
    WDNP_REL_SEGMENT *best = NULL;

    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        WDNP_REL_SEGMENT *s = &f->Segments[i];
        if (!s->InUse) continue;
        if (!best || s->Seq < best->Seq) best = s;
    }
    return best;
}

static WDNP_REL_SEGMENT *nprel_alloc_slot(WDNP_RELIABILITY *r, WDNP_REL_FLOW *f)
{
    UINT32 i;
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        if (!f->Segments[i].InUse)
            return &f->Segments[i];
    }
    /* No free slot — evict the oldest. */
    {
        WDNP_REL_SEGMENT *old = nprel_oldest(f);
        if (!old) return NULL;
        if (old->Data) {
            nprel_free(r, old->Data);
            old->Data = NULL;
        }
        old->InUse = FALSE;
		
		/* ★★ deadline-aware: اگه old منقضی شده، دیگه overwrite نکن */
        /* چون این تابع فقط slot آزاد می‌کنه، اینجا نیازی نیست */
        if (f->SegmentCount > 0) f->SegmentCount--;
        return old;
    }
}

static WDNP_REL_SEGMENT *nprel_find_seq(WDNP_REL_FLOW *f, UINT64 seq)
{
    UINT32 i;
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        WDNP_REL_SEGMENT *s = &f->Segments[i];
        if (s->InUse && s->Seq == seq) return s;
    }
    return NULL;
}

static VOID nprel_update_rto(WDNP_RELIABILITY *r,
                              WDNP_REL_FLOW *f,
                              double rtt_ms)
{
    double new_rto;

    if (f->Srtt == 0.0) {
        f->Srtt   = rtt_ms;
        f->Rttvar = rtt_ms / 2.0;
    } else {
        f->Rttvar = 0.75 * f->Rttvar +
                    0.25 * (f->Srtt - rtt_ms >= 0.0
                            ? (f->Srtt - rtt_ms)
                            : (rtt_ms - f->Srtt));
        f->Srtt   = 0.875 * f->Srtt + 0.125 * rtt_ms;
    }

    new_rto = f->Srtt + 4.0 * f->Rttvar;
    if (r->Cfg->Retransmission.UdpConservativeRto)
        new_rto *= 1.5;

    {
        double rmin = (double)r->Cfg->Retransmission.UdpRtoMin;
        double rmax = (double)r->Cfg->Retransmission.UdpRtoMax;
        if (rmin <= 0.0) rmin = 100.0;
        if (rmax < rmin) rmax = rmin * 10.0;
        if (new_rto < rmin) new_rto = rmin;
        if (new_rto > rmax) new_rto = rmax;
    }
    f->Rto = new_rto;
}


/* ============================================================ */
/* ★★ Pool-aware allocation                                      */
/* ============================================================ */

static UINT8 *nprel_alloc(WDNP_RELIABILITY *r, SIZE_T size)
{
    if (r->Pool) {
        return (UINT8 *)WdnpPoolAlloc((WDNP_POOL_SET *)r->Pool, size, NULL);
    }
    return (UINT8 *)HeapAlloc(GetProcessHeap(), 0, size);
}

static VOID nprel_free(WDNP_RELIABILITY *r, UINT8 *p)
{
    if (!p) return;
    if (r->Pool) {
        WdnpPoolFreeAuto((WDNP_POOL_SET *)r->Pool, p);
    } else {
        HeapFree(GetProcessHeap(), 0, p);
    }
}

VOID WdnpReliabilityFreePayload(WDNP_RELIABILITY *r, UINT8 *payload)
{
    if (!r || !payload) return;
    nprel_free(r, payload);
}

VOID WdnpReliabilitySetPool(WDNP_RELIABILITY *r, void *pool)
{
    if (!r) return;
    EnterCriticalSection(&r->Lock);
    r->Pool = (struct WDNP_POOL_SET *)pool;
    LeaveCriticalSection(&r->Lock);
}


/*
 * ★★ Zero-Copy Hint:
 *
 * در مسیر فعلی، برای هر پکت:
 *   1. از kernel به user copy (توسط WinDivert)
 *   2. nprel_alloc → copy برای reliability
 *   3. اگر retransmit لازم شد → copy دوباره
 *
 * Zero-copy واقعی نیاز به تغییر windivert.c داره که
 * مجاز نیست. ولی می‌تونیم کاری کنیم که copy دوم حذف شه:
 *   - پکت رو در flow table به‌عنوان ring نگه داریم
 *   - فقط به pointer ارجاع بدیم
 *
 * پیاده‌سازی آینده در فاز ۵.
 */

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpReliabilityInit(WDNP_RELIABILITY *r, WDNP_CONFIG *cfg)
{
    if (!r || !cfg) return FALSE;
    WdnpZero(r, sizeof(*r));
    r->Cfg = cfg;
    InitializeCriticalSection(&r->Lock);
    return TRUE;
}

VOID WdnpReliabilityDestroy(WDNP_RELIABILITY *r)
{
    UINT32 i;
    if (!r) return;

    EnterCriticalSection(&r->Lock);
    for (i = 0; i < WDNP_REL_MAX_FLOWS; i++) {
        if (r->Flows[i].InUse) {
            nprel_reset_flow(r, &r->Flows[i]);
            r->Flows[i].InUse = FALSE;
        }
    }
    LeaveCriticalSection(&r->Lock);
    DeleteCriticalSection(&r->Lock);
}

/* ============================================================ */
/* On packet sent                                                */
/* ============================================================ */

VOID WdnpReliabilityOnPacketSent(WDNP_RELIABILITY *r,
                                  const WDNP_FLOW_KEY *k,
                                  UINT64 seq,
                                  const UINT8 *data,
                                  UINT data_len)
{
    WDNP_REL_FLOW *f;
    WDNP_REL_SEGMENT *s;
    UINT8 *copy;

    if (!r || !k || !data || data_len == 0) return;
    if (data_len > 65535u) return;

    copy = nprel_alloc(r, data_len);
    if (!copy) return;
    WdnpCopy(copy, data, data_len);

    EnterCriticalSection(&r->Lock);

    f = nprel_find(r, k, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&r->Lock);
        nprel_free(r, copy);
        return;
    }

    /* If we already have a segment with this seq, overwrite it. */
    s = nprel_find_seq(f, seq);
    if (s) {
        if (s->Data) nprel_free(r, s->Data);
        s->Data = copy;
        s->DataLen = data_len;
        s->FirstSentMs = WdnpNowMs();
        s->LastSentMs  = s->FirstSentMs;
        s->RetransmitCount = 0;
        s->FastRetransmit  = FALSE;
        s->DupAckCount     = 0;
    } else {
        s = nprel_alloc_slot(r, f);
        if (!s) {
            LeaveCriticalSection(&r->Lock);
            nprel_free(r, copy);
            return;
        }
        WdnpZero(s, sizeof(*s));
        s->InUse       = TRUE;
        s->Seq         = seq;
        s->Data        = copy;
        s->DataLen     = data_len;
        s->FirstSentMs = WdnpNowMs();
        s->LastSentMs  = s->FirstSentMs;
        f->SegmentCount++;
    }

    f->LastUpdateMs = WdnpNowMs();

    LeaveCriticalSection(&r->Lock);
}

/* ============================================================ */
/* On ACK received                                               */
/* ============================================================ */

UINT32 WdnpReliabilityOnAckReceived(WDNP_RELIABILITY *r,
                                     const WDNP_FLOW_KEY *k,
                                     UINT64 ack_seq,
                                     const UINT64 *sack_blocks,
                                     UINT32 sack_pair_count,
                                     UINT8 **acked_out,
                                     UINT32 acked_cap,
                                     UINT8 **retransmit_out,
                                     UINT32 retransmit_cap)
{
    WDNP_REL_FLOW *f;
    UINT32 i, acked_n = 0, rexmit_n = 0;
    UINT64 now_ms;

    if (!r || !k) return 0;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&r->Lock);

    f = nprel_find(r, k, /*create=*/FALSE);
    if (!f) {
        LeaveCriticalSection(&r->Lock);
        return 0;
    }

    f->LastUpdateMs = now_ms;

    /* ---- 1. Cumulative ACK: everything with seq <= ack_seq ---- */
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        WDNP_REL_SEGMENT *s = &f->Segments[i];
        if (!s->InUse) continue;

        if (s->Seq <= ack_seq) {
            /* Compute RTT from the most recent cumulative-acked seq. */
            if (s->Seq == ack_seq && s->FirstSentMs != 0) {
                double rtt_ms =
                    (double)(now_ms - s->FirstSentMs);
                nprel_update_rto(r, f, rtt_ms);
            }
            if (acked_n < acked_cap) acked_out[acked_n++] = s->Data;
            else if (s->Data) nprel_free(r, s->Data);
            s->Data = NULL;
            s->InUse = FALSE;
            if (f->SegmentCount > 0) f->SegmentCount--;
        }
    }

    /* ---- 2. SACK blocks ---- */
    if (r->Cfg->PacketUtils.UdpEnableSack &&
        sack_blocks && sack_pair_count > 0) {
        UINT32 b;
        for (b = 0; b < sack_pair_count; b++) {
            UINT64 start = sack_blocks[2 * b + 0];
            UINT64 end   = sack_blocks[2 * b + 1];
            UINT64 s;
            for (s = start; s <= end; s++) {
                WDNP_REL_SEGMENT *seg = nprel_find_seq(f, s);
                if (!seg) continue;
                if (acked_n < acked_cap) acked_out[acked_n++] = seg->Data;
                else if (seg->Data) nprel_free(r, seg->Data);
                seg->Data = NULL;
                seg->InUse = FALSE;
                if (f->SegmentCount > 0) f->SegmentCount--;
            }
        }
    }

    /* ---- 3. Fast retransmit ---- */
    if (r->Cfg->Retransmission.UdpEnableRack) {
        BOOL is_dup = f->HasLastAck && f->LastAckSeq == ack_seq;
        f->LastAckSeq = ack_seq;
        f->HasLastAck = TRUE;

        if (is_dup) {
            /* Look at the smallest un-acked seq. */
            WDNP_REL_SEGMENT *smallest = NULL;
            for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
                WDNP_REL_SEGMENT *s = &f->Segments[i];
                if (!s->InUse) continue;
                if (!smallest || s->Seq < smallest->Seq) smallest = s;
            }
            if (smallest) {
                smallest->DupAckCount++;
                if (smallest->DupAckCount >=
                    r->Cfg->Retransmission.UdpDupAckThreshold &&
                    smallest->RetransmitCount <
                    r->Cfg->Retransmission.UdpMaxDataRetransmits) {

                    /* Retransmit: copy the payload for caller to send. */
                    if (rexmit_n < retransmit_cap && smallest->Data) {
                        UINT8 *cp = nprel_alloc(r, smallest->DataLen);
                        if (cp) {
                            WdnpCopy(cp, smallest->Data, smallest->DataLen);
                            retransmit_out[rexmit_n++] = cp;
                        }
                    }
                    smallest->RetransmitCount++;
                    smallest->LastSentMs = now_ms;
                    smallest->FastRetransmit = TRUE;
                    smallest->DupAckCount = 0;
                }
            }
        }
    }

    /* ---- 4. RTO retransmit — با deadline awareness ---- */
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        WDNP_REL_SEGMENT *s = &f->Segments[i];
        if (!s->InUse) continue;

        double elapsed_ms = (double)(now_ms - s->LastSentMs);
        if (elapsed_ms > f->Rto &&
            s->RetransmitCount <
            r->Cfg->Retransmission.UdpMaxDataRetransmits) {

            /* ★★ Deadline check: اگه RTT باقی‌مانده احتمالاً بیشتر از
             * deadline پکت باشه، retransmit بی‌فایده‌ست */
            {
                double base_rtt_ms = f->Srtt > 0.0 ? f->Srtt : 100.0;
                double age_ms = (double)(now_ms - s->FirstSentMs);

                /* اگه سن پکت > 5x RTT باشه، احتمالاً بی‌فایده‌ست */
                if (age_ms > base_rtt_ms * 5.0) {
                    /* drop بی‌صدا — پکت منقضی شده */
                    if (s->Data) {
                        nprel_free(r, s->Data);
                        s->Data = NULL;
                    }
                    s->InUse = FALSE;
                    if (f->SegmentCount > 0) f->SegmentCount--;
                    continue;
                }
            }

            if (rexmit_n < retransmit_cap && s->Data) {
                UINT8 *cp = nprel_alloc(r, s->DataLen);
                if (cp) {
                    WdnpCopy(cp, s->Data, s->DataLen);
                    retransmit_out[rexmit_n++] = cp;
                }
            }
            s->RetransmitCount++;
            s->LastSentMs = now_ms;
        }
    }

    /* ---- 5. Tail Loss Probe ---- */
    if (r->Cfg->Retransmission.UdpEnableTailLossProbe &&
        rexmit_n == 0) {
        WDNP_REL_SEGMENT *smallest = NULL;
        for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
            WDNP_REL_SEGMENT *seg = &f->Segments[i];
            if (!seg->InUse) continue;
            if (!smallest || seg->Seq < smallest->Seq) smallest = seg;
        }
        if (smallest) {
            double elapsed_ms = (double)(now_ms - smallest->LastSentMs);
            if (elapsed_ms > f->Rto * 0.5 &&
                smallest->RetransmitCount < 2) {
                if (rexmit_n < retransmit_cap && smallest->Data) {
                    UINT8 *cp = nprel_alloc(r, smallest->DataLen);
                    if (cp) {
                        WdnpCopy(cp, smallest->Data, smallest->DataLen);
                        retransmit_out[rexmit_n++] = cp;
                    }
                }
                smallest->RetransmitCount++;
                smallest->LastSentMs = now_ms;
            }
        }
    }

    LeaveCriticalSection(&r->Lock);
    return acked_n + rexmit_n;
}   /* ★★ بستن WdnpReliabilityOnAckReceived */



/* ACK processing variant for the Relay queue contract. It never exposes
 * NP-pool pointers to Relay: acknowledged storage is freed with nprel_free,
 * while retransmit payloads are independent HeapAlloc copies. */
UINT32 WdnpReliabilityOnAckReceivedEx(WDNP_RELIABILITY *r,
                                       const WDNP_FLOW_KEY *k,
                                       UINT64 ack_seq,
                                       const UINT64 *sack_blocks,
                                       UINT32 sack_pair_count,
                                       WDNP_RETX_PACKET *retransmit_out,
                                       UINT32 retransmit_cap,
                                       double *rtt_sample_ms)
{
    WDNP_REL_FLOW *f;
    UINT32 i, n = 0;
    UINT64 now_ms;

    if (rtt_sample_ms) *rtt_sample_ms = 0.0;
    if (!r || !k) return 0;
    now_ms = WdnpNowMs();

    EnterCriticalSection(&r->Lock);
    f = nprel_find(r, k, FALSE);
    if (!f) {
        LeaveCriticalSection(&r->Lock);
        return 0;
    }
    f->LastUpdateMs = now_ms;

    /* Cumulative ACK: free acknowledged data with the allocator that
     * created it, and return a real RTT sample for the matching segment. */
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        WDNP_REL_SEGMENT *seg = &f->Segments[i];
        if (!seg->InUse || seg->Seq > ack_seq) continue;

        /* Karn's rule: an ACK for a retransmitted segment cannot
         * identify which transmission succeeded, so do not sample RTT. */
        if (seg->Seq == ack_seq && seg->RetransmitCount == 0 &&
            seg->FirstSentMs != 0 && now_ms >= seg->FirstSentMs) {
            double sample = (double)(now_ms - seg->FirstSentMs);
            nprel_update_rto(r, f, sample);
            if (rtt_sample_ms && *rtt_sample_ms == 0.0)
                *rtt_sample_ms = sample;
        }

        nprel_free(r, seg->Data);
        seg->Data = NULL;
        seg->InUse = FALSE;
        if (f->SegmentCount > 0) f->SegmentCount--;
    }

    /* SACK blocks use the same ownership-safe release path. */
    if (r->Cfg->PacketUtils.UdpEnableSack && sack_blocks &&
        sack_pair_count > 0) {
        UINT32 b;
        for (b = 0; b < sack_pair_count; b++) {
            UINT64 seq = sack_blocks[2u * b];
            UINT64 end = sack_blocks[2u * b + 1u];
            for (;;) {
                WDNP_REL_SEGMENT *seg = nprel_find_seq(f, seq);
                if (seg) {
                    nprel_free(r, seg->Data);
                    seg->Data = NULL;
                    seg->InUse = FALSE;
                    if (f->SegmentCount > 0) f->SegmentCount--;
                }
                if (seq == end || seq == (UINT64)(~(UINT64)0)) break;
                seq++;
            }
        }
    }

    /* RACK fast retransmit. Do not advance the retry clock unless the
     * complete metadata-bearing copy was successfully produced. */
    if (r->Cfg->Retransmission.UdpEnableRack) {
        BOOL is_dup = f->HasLastAck && f->LastAckSeq == ack_seq;
        f->LastAckSeq = ack_seq;
        f->HasLastAck = TRUE;

        if (is_dup) {
            WDNP_REL_SEGMENT *smallest = NULL;
            for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
                WDNP_REL_SEGMENT *seg = &f->Segments[i];
                if (!seg->InUse) continue;
                if (!smallest || seg->Seq < smallest->Seq) smallest = seg;
            }
            if (smallest) {
                smallest->DupAckCount++;
                if (smallest->DupAckCount >=
                        r->Cfg->Retransmission.UdpDupAckThreshold &&
                    smallest->RetransmitCount <
                        r->Cfg->Retransmission.UdpMaxDataRetransmits &&
                    retransmit_out && n < retransmit_cap &&
                    f->Key.Family == 4 && smallest->Data) {
                    UINT8 *copy = (UINT8 *)HeapAlloc(
                        GetProcessHeap(), 0, smallest->DataLen);
                    if (copy) {
                        WdnpCopy(copy, smallest->Data, smallest->DataLen);
                        WdnpZero(&retransmit_out[n], sizeof(retransmit_out[n]));
                        retransmit_out[n].SrcIP = f->Key.SrcIP[0];
                        retransmit_out[n].SrcPort = f->Key.SrcPort;
                        retransmit_out[n].DstIP = f->Key.DstIP[0];
                        retransmit_out[n].DstPort = f->Key.DstPort;
                        retransmit_out[n].Payload = copy;
                        retransmit_out[n].PayloadLen = smallest->DataLen;
                        retransmit_out[n].OrigSeq = smallest->Seq;
                        n++;
                        smallest->RetransmitCount++;
                        smallest->LastSentMs = now_ms;
                        smallest->FastRetransmit = TRUE;
                        smallest->DupAckCount = 0;
                    }
                }
            }
        }
    }

    /* RTO retransmission. If no output slot or allocation is available,
     * leave the segment's retry state untouched for the next tick. */
    for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
        WDNP_REL_SEGMENT *seg = &f->Segments[i];
        double elapsed_ms, base_rtt_ms, age_ms;
        UINT8 *copy;

        if (!seg->InUse || !seg->Data) continue;
        elapsed_ms = (double)(now_ms - seg->LastSentMs);
        if (elapsed_ms <= f->Rto ||
            seg->RetransmitCount >=
                r->Cfg->Retransmission.UdpMaxDataRetransmits)
            continue;

        base_rtt_ms = f->Srtt > 0.0 ? f->Srtt : 100.0;
        age_ms = (double)(now_ms - seg->FirstSentMs);
        if (age_ms > base_rtt_ms * 5.0) {
            nprel_free(r, seg->Data);
            seg->Data = NULL;
            seg->InUse = FALSE;
            if (f->SegmentCount > 0) f->SegmentCount--;
            continue;
        }

        if (!retransmit_out || n >= retransmit_cap || f->Key.Family != 4)
            continue;
        copy = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, seg->DataLen);
        if (!copy) continue;

        WdnpCopy(copy, seg->Data, seg->DataLen);
        WdnpZero(&retransmit_out[n], sizeof(retransmit_out[n]));
        retransmit_out[n].SrcIP = f->Key.SrcIP[0];
        retransmit_out[n].SrcPort = f->Key.SrcPort;
        retransmit_out[n].DstIP = f->Key.DstIP[0];
        retransmit_out[n].DstPort = f->Key.DstPort;
        retransmit_out[n].Payload = copy;
        retransmit_out[n].PayloadLen = seg->DataLen;
        retransmit_out[n].OrigSeq = seg->Seq;
        n++;
        seg->RetransmitCount++;
        seg->LastSentMs = now_ms;
    }

    /* Tail-loss probe: same transactional output contract as RTO. */
    if (r->Cfg->Retransmission.UdpEnableTailLossProbe && n == 0 &&
        retransmit_out && retransmit_cap > 0 && f->Key.Family == 4) {
        WDNP_REL_SEGMENT *smallest = NULL;
        for (i = 0; i < WDNP_REL_MAX_SEGMENTS; i++) {
            WDNP_REL_SEGMENT *seg = &f->Segments[i];
            if (!seg->InUse || !seg->Data) continue;
            if (!smallest || seg->Seq < smallest->Seq) smallest = seg;
        }
        if (smallest) {
            double elapsed_ms = (double)(now_ms - smallest->LastSentMs);
            if (elapsed_ms > f->Rto * 0.5 && smallest->RetransmitCount < 2) {
                UINT8 *copy = (UINT8 *)HeapAlloc(
                    GetProcessHeap(), 0, smallest->DataLen);
                if (copy) {
                    WdnpCopy(copy, smallest->Data, smallest->DataLen);
                    WdnpZero(&retransmit_out[n], sizeof(retransmit_out[n]));
                    retransmit_out[n].SrcIP = f->Key.SrcIP[0];
                    retransmit_out[n].SrcPort = f->Key.SrcPort;
                    retransmit_out[n].DstIP = f->Key.DstIP[0];
                    retransmit_out[n].DstPort = f->Key.DstPort;
                    retransmit_out[n].Payload = copy;
                    retransmit_out[n].PayloadLen = smallest->DataLen;
                    retransmit_out[n].OrigSeq = smallest->Seq;
                    n++;
                    smallest->RetransmitCount++;
                    smallest->LastSentMs = now_ms;
                }
            }
        }
    }

    LeaveCriticalSection(&r->Lock);
    return n;
}

/* ============================================================ */
/* ACK wire format                                               */
/* ============================================================ */

UINT WdnpReliabilityBuildAck(const WDNP_FLOW_KEY *k,
                              UINT64 ack_seq,
                              UINT8 *out,
                              UINT out_cap)
{
    (VOID)k;
    if (!out || out_cap < 10) return 0;

    out[0] = WDNP_REL_ACK_MAGIC;
    out[1] = (UINT8)(ack_seq >> 56);
    out[2] = (UINT8)(ack_seq >> 48);
    out[3] = (UINT8)(ack_seq >> 40);
    out[4] = (UINT8)(ack_seq >> 32);
    out[5] = (UINT8)(ack_seq >> 24);
    out[6] = (UINT8)(ack_seq >> 16);
    out[7] = (UINT8)(ack_seq >> 8);
    out[8] = (UINT8)(ack_seq);
    out[9] = 0;    /* SACK block count */
    return 10;
}

BOOL WdnpReliabilityParseAck(const UINT8 *payload,
                              UINT len,
                              UINT64 *out_ack_seq)
{
    UINT64 seq;

    if (!payload || len < 10) return FALSE;
    if (payload[0] != WDNP_REL_ACK_MAGIC) return FALSE;

    seq = ((UINT64)payload[1] << 56) |
          ((UINT64)payload[2] << 48) |
          ((UINT64)payload[3] << 40) |
          ((UINT64)payload[4] << 32) |
          ((UINT64)payload[5] << 24) |
          ((UINT64)payload[6] << 16) |
          ((UINT64)payload[7] << 8)  |
          ((UINT64)payload[8]);

    if (out_ack_seq) *out_ack_seq = seq;
    return TRUE;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpReliabilityCleanupFlow(WDNP_RELIABILITY *r,
                                 const WDNP_FLOW_KEY *k)
{
    WDNP_REL_FLOW *f;

    if (!r || !k) return;

    EnterCriticalSection(&r->Lock);
    f = nprel_find(r, k, /*create=*/FALSE);
    if (f) {
        nprel_reset_flow(r, f);
        f->InUse = FALSE;
        if (r->FlowCount > 0) r->FlowCount--;
    }
    LeaveCriticalSection(&r->Lock);
}

/* ============================================================ */
/* Bulk retransmit collection (for tick-driven flushes)          */
/* ============================================================ */

UINT32 WdnpReliabilityCollectRetransmits(WDNP_RELIABILITY *r,
                                          UINT64 now_ms,
                                          UINT8 **out,
                                          UINT32 out_cap)
{
    UINT32 i, j, n = 0;

    if (!r || !out || out_cap == 0) return 0;

    EnterCriticalSection(&r->Lock);

    for (i = 0; i < WDNP_REL_MAX_FLOWS; i++) {
        WDNP_REL_FLOW *f = &r->Flows[i];
        if (!f->InUse) continue;

        for (j = 0; j < WDNP_REL_MAX_SEGMENTS; j++) {
            WDNP_REL_SEGMENT *s = &f->Segments[j];
            if (!s->InUse) continue;

            double elapsed_ms = (double)(now_ms - s->LastSentMs);
            if (elapsed_ms > f->Rto &&
                s->RetransmitCount <
                r->Cfg->Retransmission.UdpMaxDataRetransmits) {

                if (n < out_cap && s->Data) {
                    UINT8 *cp = nprel_alloc(r, s->DataLen);   /* ★★ */
                    if (cp) {
                        WdnpCopy(cp, s->Data, s->DataLen);
                        out[n++] = cp;
                    }
                }
                s->RetransmitCount++;
                s->LastSentMs = now_ms;
            }
        }
    }

    LeaveCriticalSection(&r->Lock);
    return n;
}



/* Return retransmit payloads with their original tuple, sequence and exact
 * length. Copies use HeapAlloc because the public Relay API releases them
 * with HeapFree; the retained reliability segments may use the NP pool. */
UINT32 WdnpReliabilityCollectRetransmitsEx(WDNP_RELIABILITY *r,
                                            UINT64 now_ms,
                                            WDNP_RETX_PACKET *out,
                                            UINT32 out_cap)
{
    UINT32 i, j, n = 0;
    if (!r || !out || out_cap == 0) return 0;

    EnterCriticalSection(&r->Lock);
    for (i = 0; i < WDNP_REL_MAX_FLOWS && n < out_cap; i++) {
        WDNP_REL_FLOW *flow = &r->Flows[i];
        if (!flow->InUse || flow->Key.Family != 4) continue;

        for (j = 0; j < WDNP_REL_MAX_SEGMENTS && n < out_cap; j++) {
            WDNP_REL_SEGMENT *seg = &flow->Segments[j];
            UINT8 *copy;
            if (!seg->InUse || !seg->Data) continue;
            if ((double)(now_ms - seg->LastSentMs) <= flow->Rto ||
                seg->RetransmitCount >=
                    r->Cfg->Retransmission.UdpMaxDataRetransmits)
                continue;

            copy = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, seg->DataLen);
            if (!copy) continue;
            WdnpCopy(copy, seg->Data, seg->DataLen);

            WdnpZero(&out[n], sizeof(out[n]));
            out[n].SrcIP = flow->Key.SrcIP[0];
            out[n].SrcPort = flow->Key.SrcPort;
            out[n].DstIP = flow->Key.DstIP[0];
            out[n].DstPort = flow->Key.DstPort;
            out[n].Payload = copy;
            out[n].PayloadLen = seg->DataLen;
            out[n].OrigSeq = seg->Seq;
            n++;

            seg->RetransmitCount++;
            seg->LastSentMs = now_ms;
        }
    }
    LeaveCriticalSection(&r->Lock);
    return n;
}


/* ============================================================ */
/* ★ XOR-FEC encoder — NEW                                       */
/* ============================================================ */

static WDNP_FEC_STATE   g_fec_state[256];
static CRITICAL_SECTION g_fec_lock;
static BOOL             g_fec_lock_init = FALSE;

VOID WdnpFecOnSend(const WDNP_FLOW_KEY *k,
                    const UINT8 *data, UINT len,
                    UINT32 ratio,
                    UINT8 **parity_out, UINT *parity_len)
{
    UINT i;
    WDNP_FEC_STATE *slot = NULL;

    if (!parity_out || !parity_len) return;
    *parity_out = NULL;
    *parity_len = 0;

    if (ratio == 0 || len == 0 || len > WDNP_FEC_MAX_PAYLOAD) return;

    if (!g_fec_lock_init) {
        InitializeCriticalSection(&g_fec_lock);
        g_fec_lock_init = TRUE;
    }

    EnterCriticalSection(&g_fec_lock);

    /* Find existing slot for this flow */
    for (i = 0; i < 256; i++) {
        if (g_fec_state[i].InUse && WdnpKeyEqual(&g_fec_state[i].Key, k)) {
            slot = &g_fec_state[i];
            break;
        }
    }

    /* Or allocate a new one */
    if (!slot) {
        for (i = 0; i < 256; i++) {
            if (!g_fec_state[i].InUse) {
                slot = &g_fec_state[i];
                slot->InUse = TRUE;
                slot->Key = *k;
                slot->Len = 0;
                slot->Count = 0;
                ZeroMemory(slot->Buffer, sizeof(slot->Buffer));
                break;
            }
        }
    }
    if (!slot) { LeaveCriticalSection(&g_fec_lock); return; }

    /* XOR accumulate */
    UINT copy_len = (len < slot->Len) ? len : slot->Len;
    if (slot->Len == 0) {
        slot->Len = len;
        WdnpCopy(slot->Buffer, data, len);
    } else {
        for (i = 0; i < copy_len; i++) slot->Buffer[i] ^= data[i];
        if (len > slot->Len) {
            for (i = slot->Len; i < len; i++) slot->Buffer[i] = data[i];
            slot->Len = len;
        }
    }
    slot->Count++;

    /* Emit parity when ratio reached */
    if (slot->Count >= ratio) {
        UINT8 *p = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, slot->Len);
        if (p) {
            WdnpCopy(p, slot->Buffer, slot->Len);
            *parity_out = p;
            *parity_len = slot->Len;
        }
        slot->Count = 0;
        slot->Len = 0;
    }

    LeaveCriticalSection(&g_fec_lock);
}

VOID WdnpFecRecover(const WDNP_FLOW_KEY *k,
                     const UINT8 *parity, UINT parity_len,
                     UINT8 *out, UINT *out_len)
{
    /* XOR recovery: given parity (XOR of N packets) and N-1 packets,
     * the missing packet = parity XOR (N-1 known packets).
     * Caller must pass the known packets via `out` buffer cumulatively
     * before calling this function with parity.

     * In this minimal version, we just return parity as-is if out is NULL.
     */
    (void)k;

    if (!parity || !out || !out_len) return;
    if (parity_len > *out_len) {
        *out_len = 0;
        return;
    }
    WdnpCopy(out, parity, parity_len);
    *out_len = parity_len;
}