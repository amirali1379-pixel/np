/*
 * windivert_np_ack_tracker.c
 *
 * ★ Gaming-Optimized UDP ACK Tracker ★
 *
 * استراتژی:
 *   - بسته‌های کوچک و پرتکرار → ACK فوری (typical game input)
 *   - Out-of-order → ACK فوری (loss signal)
 *   - Burst detection → ACK فوری (1000Hz mouse, spam)
 *   - Flow tier بندی خودکار: gaming vs bulk
 *   - Adaptive threshold بر اساس RTT واقعی
 *
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_ack_tracker.h"


#define WDNP_ACK_PROBE_LIMIT  32u

/* ============================================================ */
/* Counter table                                                 */
/* ============================================================ */

static UINT32 npack_counter_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_ACK_COUNTER *npack_counter_find(WDNP_ACK_TRACKER *t,
                                             const WDNP_FLOW_KEY *k,
                                             BOOL create)
{
    UINT32 mask = WDNP_ACK_COUNTER_BUCKETS - 1;
    UINT32 h = npack_counter_hash(k, mask);
    UINT32 i;
    WDNP_ACK_COUNTER *free_slot = NULL;

    for (i = 0; i < WDNP_ACK_PROBE_LIMIT; i++) {
        WDNP_ACK_COUNTER *c = &t->Counters[(h + i) & mask];

        if (c->InUse && WdnpKeyEqual(&c->Key, k))
            return c;

        if (!c->InUse && !free_slot)
            free_slot = c;
    }

    if (create && free_slot) {
        free_slot->InUse = TRUE;
        free_slot->Key   = *k;
        free_slot->Count = 0;
        return free_slot;
    }
    return NULL;
}

static VOID npack_counter_clear(WDNP_ACK_TRACKER *t,
                                 const WDNP_FLOW_KEY *k)
{
    WDNP_ACK_COUNTER *c = npack_counter_find(t, k, FALSE);
    if (c) {
        c->InUse = FALSE;
        c->Count = 0;
    }
}

/* ============================================================ */
/* RTT table                                                     */
/* ============================================================ */

static WDNP_ACK_RTT_ENTRY *npack_rtt_find(WDNP_ACK_TRACKER *t,
                                           const WDNP_FLOW_KEY *k,
                                           BOOL create)
{
    UINT32 mask = WDNP_ACK_COUNTER_BUCKETS - 1;
    UINT32 h = npack_counter_hash(k, mask);
    UINT32 i;
    WDNP_ACK_RTT_ENTRY *free_slot = NULL;

    for (i = 0; i < WDNP_ACK_PROBE_LIMIT; i++) {
        WDNP_ACK_RTT_ENTRY *r = &t->Rtt[(h + i) & mask];

        if (r->InUse && WdnpKeyEqual(&r->Key, k))
            return r;

        if (!r->InUse && !free_slot)
            free_slot = r;
    }

    if (create && free_slot) {
        free_slot->InUse        = TRUE;
        free_slot->Key          = *k;
        free_slot->RttMs        = 0.0;
        free_slot->LastUpdateMs = WdnpNowMs();
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* ★ Flow stats — gaming classification                         */
/* ============================================================ */

static WDNP_ACK_FLOW_STATS *npack_stats_find(WDNP_ACK_TRACKER *t,
                                              const WDNP_FLOW_KEY *k,
                                              BOOL create)
{
    UINT32 mask = WDNP_ACK_COUNTER_BUCKETS - 1;
    UINT32 h = npack_counter_hash(k, mask);
    UINT32 i;
    WDNP_ACK_FLOW_STATS *free_slot = NULL;

    for (i = 0; i < WDNP_ACK_PROBE_LIMIT; i++) {
        WDNP_ACK_FLOW_STATS *s = &t->Stats[(h + i) & mask];

        if (s->InUse && WdnpKeyEqual(&s->Key, k))
            return s;

        if (!s->InUse && !free_slot)
            free_slot = s;
    }

    if (create && free_slot) {
        UINT64 now = WdnpNowMs();
        free_slot->Key              = *k;
        free_slot->AvgPacketSize    = 0;
        free_slot->PacketRate       = 0;
        free_slot->BurstCount       = 0;
        free_slot->LastSeqNum       = 0;
        free_slot->GapCount         = 0;
        free_slot->LastPacketTimeMs = now;
        free_slot->FlowStartTimeMs  = now;
        free_slot->Tier             = WDNP_TIER_IDLE;
        _ReadWriteBarrier();
        InterlockedExchange(&free_slot->InUse, 1);
        return free_slot;
    }
    return NULL;
}

/*
 * ★ طبقه‌بندی flow بر اساس الگوی ترافیک
 *
 * Gaming:    بسته کوچک (< 300B) + نرخ بالا (> 40 pps)
 * Realtime:  نرخ خیلی بالا (> 90 pps) — competitive FPS, VoIP
 * Bulk:      بسته بزرگ (> 1000B)
 * Idle:      نه این، نه اون
 */
static VOID npack_classify_flow(WDNP_ACK_FLOW_STATS *s, UINT32 pkt_len)
{
    /* میانگین متحرک ساده */
    if (s->AvgPacketSize == 0)
        s->AvgPacketSize = pkt_len;
    else
        s->AvgPacketSize = (s->AvgPacketSize * 7 + pkt_len) / 8;

    /* نرخ تخمینی */
    UINT64 now = WdnpNowMs();
    UINT64 elapsed = now - s->FlowStartTimeMs;

    if (elapsed >= 1000) {
        /* هر 1 ثانیه نرخ رو حساب کن */
        UINT64 flow_age_s = elapsed / 1000;
        if (flow_age_s > 0) {
            /* نرخ تقریبی: تعداد بسته / ثانیه */
            /* از BurstCount و ... نمیشه دقیق گفت، ولی تقریب می‌زنیم */
            /* در عمل rate رو از counter اصلی می‌گیریم */
        }
        s->FlowStartTimeMs = now;
    }

    /* Tier classification */
    if (s->PacketRate >= WDNP_REALTIME_RATE_MIN &&
        s->AvgPacketSize < WDNP_GAMING_PKT_SIZE_MAX) {
        s->Tier = WDNP_TIER_REALTIME;
    } else if (s->PacketRate >= WDNP_GAMING_RATE_MIN &&
               s->AvgPacketSize < WDNP_GAMING_PKT_SIZE_MAX) {
        s->Tier = WDNP_TIER_GAMING;
    } else if (s->AvgPacketSize >= WDNP_BULK_PKT_SIZE_MIN) {
        s->Tier = WDNP_TIER_BULK;
    } else {
        s->Tier = WDNP_TIER_IDLE;
    }
}

/*
 * ★ آستانه‌ی ACK بر اساس tier
 *
 * Gaming:  آستانه 1 (فوری)
 * Realtime: آستانه 1 (فوری)
 * Bulk:    آستانه base (معمولی)
 * Idle:    آستانه base
 */
static UINT32 npack_gaming_threshold(const WDNP_ACK_FLOW_STATS *s,
                                      UINT32 base)
{
    if (!s || !s->InUse) return base;

    switch (s->Tier) {
    case WDNP_TIER_REALTIME: return 1;
    case WDNP_TIER_GAMING:   return 1;
    case WDNP_TIER_BULK:     return base;
    case WDNP_TIER_IDLE:
    default:                 return base;
    }
}

/* ============================================================ */
/* Pending queue                                                 */
/* ============================================================ */

static VOID npack_pending_push(WDNP_ACK_TRACKER *t,
                               const WDNP_FLOW_KEY *k,
                               UINT64 seq,
                               BOOL forced,
                               BOOL fast_path)
{
    UINT32 idx;

    if (t->PendingCount >= WDNP_MAX_PENDING_ACKS) {
        t->PendingHead = (t->PendingHead + 1) % WDNP_MAX_PENDING_ACKS;
        t->PendingCount--;
    }

    idx = (t->PendingHead + t->PendingCount) % WDNP_MAX_PENDING_ACKS;
    t->Pending[idx].FlowKey     = *k;
    t->Pending[idx].Seq         = seq;
    t->Pending[idx].TimestampMs = WdnpNowMs();
    t->Pending[idx].Forced      = forced;
    t->Pending[idx].FastPath    = fast_path;
    t->PendingCount++;
}

static UINT64 npack_effective_timeout_ms(const WDNP_CONFIG *cfg,
                                         BOOL fast_path)
{
    UINT64 base_ms, tick_ms, timeout_ms;

    base_ms = (UINT64)cfg->AckManager.UdpAckTimeoutMs +
              (UINT64)cfg->AckManager.UdpExtraAckDelay;

    tick_ms = (UINT64)cfg->AckManager.UdpAckTicks * 100ULL;
    if (tick_ms == 0) tick_ms = base_ms ? base_ms : 200ULL;

    timeout_ms = (base_ms < tick_ms) ? base_ms : tick_ms;
    if (timeout_ms == 0) timeout_ms = 200ULL;

    if (fast_path && timeout_ms > 50ULL)
        timeout_ms = 50ULL;

    return timeout_ms;
}

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpAckTrackerInit(WDNP_ACK_TRACKER *t,
                        WDNP_CONFIG *cfg,
                        WDNP_FLOW_TABLE *flows)
{
    if (!t || !cfg) return FALSE;

    WdnpZero(t, sizeof(*t));
    t->Cfg   = cfg;
    t->Flows = flows;

    if ((WDNP_ACK_COUNTER_BUCKETS & (WDNP_ACK_COUNTER_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&t->Lock);
    return TRUE;
}

VOID WdnpAckTrackerDestroy(WDNP_ACK_TRACKER *t)
{
    if (!t) return;
    DeleteCriticalSection(&t->Lock);
}

/* ============================================================ */
/* Threshold                                                     */
/* ============================================================ */

static UINT32 npack_threshold(const WDNP_ACK_TRACKER *t,
                              const WDNP_FLOW_KEY *k)
{
    UINT32 base = t->Cfg->AckManager.UdpAckInterval;
    if (base == 0) base = 1;

    if (t->Cfg->AckManager.UdpUseRttMetric) {
        WDNP_ACK_RTT_ENTRY *r =
            npack_rtt_find((WDNP_ACK_TRACKER *)t, k, FALSE);

        if (r && r->InUse && r->RttMs > 0.0) {
            double scaled = r->RttMs / 50.0;
            if (scaled < 1.0) scaled = 1.0;
            if (scaled > (double)base) scaled = (double)base;
            return (UINT32)scaled;
        }
    }
    return base;
}

/* ============================================================ */
/* ★ On packet received — Gaming-Enhanced                       */
/* ============================================================ */

BOOL WdnpAckOnPacketReceived(WDNP_ACK_TRACKER *t,
                             const WDNP_FLOW_KEY *k,
                             UINT64 seq,
                             UINT32 pkt_len,
                             BOOL is_handshake,
                             UINT64 *out_seq)    
{
    const WDNP_CONFIG *cfg;
    WDNP_ACK_COUNTER *c;
    WDNP_ACK_FLOW_STATS *s;
    UINT32 threshold;
    BOOL fast_path;
    UINT64 now;

    if (!t || !k) return TRUE;

    cfg = t->Cfg;

    /* ─── Immediate-ACK paths (config-based) ─── */
    if (cfg->AckManager.UdpQuickAck ||
        (cfg->AckManager.UdpFastPathConnection && is_handshake) ||
        !cfg->AckManager.UdpDelayedAckEnabled ||
        cfg->AckManager.UdpFastAck) {
        if (out_seq) *out_seq = seq;
        return TRUE;
    }

    now = WdnpNowMs();

    EnterCriticalSection(&t->Lock);

    /* ─── ★ Gaming flow stats ─── */
    s = npack_stats_find(t, k, TRUE);
    if (s) {
        UINT64 since_last = now - s->LastPacketTimeMs;
        //UINT32 pkt_len = 0;   /* placeholder — اگه length داشتیم استفاده می‌کنیم */

        /* Burst detection: اگه بسته‌ها با فاصله کم اومدن */
        if (since_last < WDNP_BURST_GAP_MS) {
            s->BurstCount++;
        } else {
            s->BurstCount = 1;
        }

        /* ★ Burst → ACK فوری */
        if (s->BurstCount >= WDNP_BURST_TRIGGER) {
            InterlockedIncrement64(&t->BurstAcks);
            s->BurstCount = 0;
            s->LastPacketTimeMs = now;
            LeaveCriticalSection(&t->Lock);
            if (out_seq) *out_seq = seq;
            return TRUE;
        }

        /* ★ Sequence gap detection (packet loss signal) */
        if (s->LastSeqNum != 0) {
            UINT32 seq32 = (UINT32)seq;
            UINT32 expected = s->LastSeqNum + 1;
            if (seq32 != expected && seq32 > expected) {
                s->GapCount++;
                if (s->GapCount >= WDNP_GAP_TRIGGER) {
                    InterlockedIncrement64(&t->GapAcks);
                    s->GapCount = 0;
                    s->LastSeqNum = seq32;
                    s->LastPacketTimeMs = now;
                    LeaveCriticalSection(&t->Lock);
                    if (out_seq) *out_seq = seq;
                    return TRUE;
                }
            } else {
                s->GapCount = 0;
            }
        }
        s->LastSeqNum = (UINT32)seq;
        s->LastPacketTimeMs = now;

        npack_classify_flow(s, pkt_len);
    }

    /* ─── Threshold (gaming-aware) ─── */
    threshold = npack_threshold(t, k);
    if (s && s->InUse) {
        UINT32 gaming_thresh = npack_gaming_threshold(s, threshold);
        if (gaming_thresh < threshold) {
            threshold = gaming_thresh;
        }
    }

    c = npack_counter_find(t, k, TRUE);
    if (c) {
        c->Count++;
        if (c->Count >= threshold) {
            c->Count = 0;
            LeaveCriticalSection(&t->Lock);
            if (out_seq) *out_seq = seq;
            return TRUE;
        }
    }

    fast_path = cfg->AckManager.UdpFastAck ||
                cfg->AckManager.UdpFastPathReceive;

    npack_pending_push(t, k, seq, FALSE, fast_path);

    LeaveCriticalSection(&t->Lock);
    return FALSE;
}

/* ============================================================ */
/* Get expired                                                   */
/* ============================================================ */

UINT32 WdnpAckGetExpired(WDNP_ACK_TRACKER *t,
                         WDNP_ACK_ENTRY *out,
                         UINT32 max_out)
{
    UINT64 now_ms;
    UINT32 i;
    UINT32 written = 0;
    UINT32 remaining = 0;
    UINT32 head;

    if (!t || !out || max_out == 0) return 0;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&t->Lock);

    head = t->PendingHead;

    for (i = 0; i < t->PendingCount; i++) {
        UINT32 src = (head + i) % WDNP_MAX_PENDING_ACKS;
        WDNP_ACK_ENTRY *e = &t->Pending[src];
        UINT64 timeout_ms = npack_effective_timeout_ms(t->Cfg, e->FastPath);
        BOOL expired = e->Forced ||
                       (now_ms - e->TimestampMs) >= timeout_ms;

        if (expired && written < max_out) {
            out[written++] = *e;
            npack_counter_clear(t, &e->FlowKey);
        } else {
            UINT32 dst = (head + remaining) % WDNP_MAX_PENDING_ACKS;
            if (src != dst) {
                t->Pending[dst] = *e;
            }
            remaining++;
        }
    }

    t->PendingCount = remaining;

    LeaveCriticalSection(&t->Lock);
    return written;
}

/* ============================================================ */
/* Force / flush                                                 */
/* ============================================================ */

VOID WdnpAckForce(WDNP_ACK_TRACKER *t,
                  const WDNP_FLOW_KEY *k,
                  UINT64 seq)
{
    if (!t || !k) return;

    EnterCriticalSection(&t->Lock);
    npack_pending_push(t, k, seq, TRUE, FALSE);
    LeaveCriticalSection(&t->Lock);
}

UINT32 WdnpAckFlushAll(WDNP_ACK_TRACKER *t,
                       WDNP_ACK_ENTRY *out,
                       UINT32 max_out)
{
    UINT32 n, i;

    if (!t || !out || max_out == 0) return 0;

    EnterCriticalSection(&t->Lock);

    n = t->PendingCount;
    if (n > max_out) n = max_out;

    for (i = 0; i < n; i++) {
        UINT32 idx = (t->PendingHead + i) % WDNP_MAX_PENDING_ACKS;
        out[i] = t->Pending[idx];
        npack_counter_clear(t, &t->Pending[idx].FlowKey);
    }

    t->PendingHead = (t->PendingHead + n) % WDNP_MAX_PENDING_ACKS;
    t->PendingCount -= n;

    LeaveCriticalSection(&t->Lock);
    return n;
}

/* ============================================================ */
/* RTT update                                                    */
/* ============================================================ */

VOID WdnpAckUpdateRtt(WDNP_ACK_TRACKER *t,
                      const WDNP_FLOW_KEY *k,
                      double rtt_ms)
{
    WDNP_ACK_RTT_ENTRY *r;

    if (!t || !k) return;

    EnterCriticalSection(&t->Lock);
    r = npack_rtt_find(t, k, TRUE);
    if (r) {
        r->RttMs        = rtt_ms;
        r->LastUpdateMs = WdnpNowMs();
    }
    LeaveCriticalSection(&t->Lock);
}

/* ============================================================ */
/* Remove / prune                                                */
/* ============================================================ */

VOID WdnpAckRemoveFlow(WDNP_ACK_TRACKER *t,
                       const WDNP_FLOW_KEY *k)
{
    WDNP_ACK_RTT_ENTRY *r;
    WDNP_ACK_FLOW_STATS *s;
    UINT32 i;

    if (!t || !k) return;

    EnterCriticalSection(&t->Lock);

    npack_counter_clear(t, k);

    r = npack_rtt_find(t, k, FALSE);
    if (r) {
        r->InUse = FALSE;
        r->RttMs = 0.0;
    }

    s = npack_stats_find(t, k, FALSE);
    if (s) {
        s->InUse = FALSE;
    }

    for (i = 0; i < t->PendingCount; i++) {
        UINT32 idx = (t->PendingHead + i) % WDNP_MAX_PENDING_ACKS;
        if (WdnpKeyEqual(&t->Pending[idx].FlowKey, k))
            t->Pending[idx].Forced = TRUE;
    }

    LeaveCriticalSection(&t->Lock);
}

UINT32 WdnpAckPrune(WDNP_ACK_TRACKER *t, UINT64 now_ms)
{
    UINT32 i, removed = 0;

    if (!t) return 0;

    EnterCriticalSection(&t->Lock);

    for (i = 0; i < WDNP_ACK_COUNTER_BUCKETS; i++) {
        WDNP_ACK_RTT_ENTRY *r = &t->Rtt[i];
        if (!r->InUse) continue;
        if (now_ms - r->LastUpdateMs > 300000ULL) {
            r->InUse = FALSE;
            removed++;
        }
    }

    for (i = 0; i < WDNP_ACK_COUNTER_BUCKETS; i++) {
        WDNP_ACK_FLOW_STATS *s = &t->Stats[i];
        if (!s->InUse) continue;
        if (now_ms - s->LastPacketTimeMs > 60000ULL) {   /* 1 دقیقه */
            s->InUse = FALSE;
            removed++;
        }
    }

    LeaveCriticalSection(&t->Lock);
    return removed;
}