#include "windivert_np_rtt.h"
#include <math.h>

/* ============================================================ */
/* Hashing + Find                                                */
/* ============================================================ */

static UINT32 nprtt_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_RTT_ENTRY *nprtt_find(WDNP_RTT_TRACKER *t,
                                   const WDNP_FLOW_KEY *k,
                                   BOOL create)
{
    UINT32 mask = WDNP_RTT_BUCKETS - 1;
    UINT32 h = nprtt_hash(k, mask);
    UINT32 i;
    WDNP_RTT_ENTRY *free_slot = NULL;

    for (i = 0; i < WDNP_RTT_PROBE_LIMIT; i++) {
        WDNP_RTT_ENTRY *e = &t->Entries[(h + i) & mask];
        if (e->InUse && WdnpKeyEqual(&e->Key, k)) return e;
        if (!e->InUse && !free_slot) free_slot = e;
    }

    if (create && free_slot) {
        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse      = TRUE;
        free_slot->Key        = *k;
        free_slot->MinRttMs   = 999999.0;   /* infinity */
        free_slot->LastUpdateMs = WdnpNowMs();
        t->Count++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpRttInit(WDNP_RTT_TRACKER *t, WDNP_CONFIG *cfg)
{
    if (!t || !cfg) return FALSE;
    WdnpZero(t, sizeof(*t));
    t->Cfg = cfg;
    if ((WDNP_RTT_BUCKETS & (WDNP_RTT_BUCKETS - 1)) != 0) return FALSE;
    InitializeCriticalSection(&t->Lock);
    return TRUE;
}

VOID WdnpRttDestroy(WDNP_RTT_TRACKER *t)
{
    if (!t) return;
    DeleteCriticalSection(&t->Lock);
}

/* ============================================================ */
/* Trend analysis                                                */
/* ============================================================ */

static int8_t nprtt_compute_trend(WDNP_RTT_ENTRY *e)
{
    if (e->HistoryCount < 10) return 0;

    /* میانگین نصف اول vs نصف دوم */
    UINT8 half = e->HistoryCount / 2;
    double first_sum = 0, second_sum = 0;
    UINT8 i;

    for (i = 0; i < half; i++) first_sum += e->History[i];
    for (i = half; i < e->HistoryCount; i++) second_sum += e->History[i];

    double first_mean = first_sum / half;
    double second_mean = second_sum / (e->HistoryCount - half);
    double delta_pct = (second_mean - first_mean) / (first_mean + 0.001);

    if (delta_pct > 0.10)  return +1;   /* degrading >10% */
    if (delta_pct < -0.10) return -1;   /* improving >10% */
    return 0;
}

/* ============================================================ */
/* On Sample — قلb محاسبات                                      */
/* ============================================================ */

VOID WdnpRttOnSample(WDNP_RTT_TRACKER *t,
                      const WDNP_FLOW_KEY *k,
                      double rtt_ms,
                      UINT64 now_ms)
{
    WDNP_RTT_ENTRY *e;
    double spike_threshold;

    if (!t || !k) return;
    if (rtt_ms < 0.0) rtt_ms = 0.0;
    if (rtt_ms > 10000.0) rtt_ms = 10000.0;

    EnterCriticalSection(&t->Lock);

    e = nprtt_find(t, k, TRUE);
    if (!e) { LeaveCriticalSection(&t->Lock); return; }

    /* --- EWMA mean (RFC 6298 style) --- */
    if (e->SampleCount == 0) {
        e->MeanRttMs = rtt_ms;
        e->VarRttMs  = rtt_ms / 2.0;
    } else {
        double err = rtt_ms - e->MeanRttMs;
        /* variance: EWMA of |error| */
        e->VarRttMs = 0.75 * e->VarRttMs + 0.25 * fabs(err);
        /* mean: EWMA 7/8 + 1/8 */
        e->MeanRttMs = 0.875 * e->MeanRttMs + 0.125 * rtt_ms;
    }

    e->JitterMs  = sqrt(e->VarRttMs);
    e->LastRttMs = rtt_ms;

    if (rtt_ms < e->MinRttMs) e->MinRttMs = rtt_ms;
    if (rtt_ms > e->MaxRttMs) e->MaxRttMs = rtt_ms;

    /* --- Spike detection --- */
    spike_threshold = e->MeanRttMs * 3.0;
    if (spike_threshold < 100.0) spike_threshold = 100.0;

    if (rtt_ms > spike_threshold) {
        e->LastSpikeMs   = rtt_ms;
        e->LastSpikeAtMs = now_ms;
        e->SpikeCount++;
        InterlockedIncrement64(&t->AggregateSpikes);
    }

    /* --- Rolling history --- */
    e->History[e->HistoryIdx] = rtt_ms;
    e->HistoryIdx = (e->HistoryIdx + 1) % WDNP_RTT_HISTORY_SIZE;
    if (e->HistoryCount < WDNP_RTT_HISTORY_SIZE) e->HistoryCount++;

    /* --- Trend --- */
    e->Trend = nprtt_compute_trend(e);

    e->LastUpdateMs = now_ms;
    e->SampleCount++;

    /* --- Aggregates (simple EWMA across all flows) --- */
    if (t->AggregateRtt == 0.0) {
        t->AggregateRtt = rtt_ms;
    } else {
        t->AggregateRtt = 0.99 * t->AggregateRtt + 0.01 * rtt_ms;
    }
    t->AggregateJitter = 0.99 * t->AggregateJitter + 0.01 * e->JitterMs;

    LeaveCriticalSection(&t->Lock);
}

VOID WdnpRttOnSent(WDNP_RTT_TRACKER *t, const WDNP_FLOW_KEY *k)
{
    WDNP_RTT_ENTRY *e;
    if (!t || !k) return;

    EnterCriticalSection(&t->Lock);
    e = nprtt_find(t, k, TRUE);
    if (e) {
        e->SentPackets++;
        if (e->SentPackets > 0) {
            e->LossRate = (double)e->LostPackets / (double)e->SentPackets;
        }
    }
    LeaveCriticalSection(&t->Lock);
}

VOID WdnpRttOnLoss(WDNP_RTT_TRACKER *t,
                    const WDNP_FLOW_KEY *k,
                    UINT32 lost_count)
{
    WDNP_RTT_ENTRY *e;
    if (!t || !k || lost_count == 0) return;

    EnterCriticalSection(&t->Lock);
    e = nprtt_find(t, k, TRUE);
    if (e) {
        e->LostPackets += lost_count;
        if (e->SentPackets > 0) {
            e->LossRate = (double)e->LostPackets / (double)e->SentPackets;
        }
        /* aggregate */
        t->AggregateLoss = 0.95 * t->AggregateLoss + 0.05 * e->LossRate;
    }
    LeaveCriticalSection(&t->Lock);
}

VOID WdnpRttOnReorder(WDNP_RTT_TRACKER *t, const WDNP_FLOW_KEY *k)
{
    WDNP_RTT_ENTRY *e;
    if (!t || !k) return;

    EnterCriticalSection(&t->Lock);
    e = nprtt_find(t, k, TRUE);
    if (e) {
        e->ReorderCount++;
        if (e->SentPackets > 0) {
            e->ReorderRate = (double)e->ReorderCount / (double)e->SentPackets;
        }
    }
    LeaveCriticalSection(&t->Lock);
}

BOOL WdnpRttGet(WDNP_RTT_TRACKER *t,
                 const WDNP_FLOW_KEY *k,
                 WDNP_RTT_ENTRY *out)
{
    WDNP_RTT_ENTRY *e;
    BOOL ok = FALSE;
    if (!t || !k || !out) return FALSE;

    EnterCriticalSection(&t->Lock);
    e = nprtt_find(t, k, FALSE);
    if (e) { *out = *e; ok = TRUE; }
    LeaveCriticalSection(&t->Lock);
    return ok;
}

VOID WdnpRttGetAggregate(WDNP_RTT_TRACKER *t,
                          double *out_mean,
                          double *out_jitter,
                          double *out_loss)
{
    if (!t) return;
    EnterCriticalSection(&t->Lock);
    if (out_mean)   *out_mean   = t->AggregateRtt;
    if (out_jitter) *out_jitter = t->AggregateJitter;
    if (out_loss)   *out_loss   = t->AggregateLoss;
    LeaveCriticalSection(&t->Lock);
}

VOID WdnpRttRemoveFlow(WDNP_RTT_TRACKER *t, const WDNP_FLOW_KEY *k)
{
    WDNP_RTT_ENTRY *e;
    if (!t || !k) return;

    EnterCriticalSection(&t->Lock);
    e = nprtt_find(t, k, FALSE);
    if (e) {
        e->InUse = FALSE;
        if (t->Count > 0) t->Count--;
    }
    LeaveCriticalSection(&t->Lock);
}

UINT32 WdnpRttCleanupStale(WDNP_RTT_TRACKER *t,
                            UINT64 now_ms,
                            UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;
    if (!t) return 0;

    EnterCriticalSection(&t->Lock);
    for (i = 0; i < WDNP_RTT_BUCKETS; i++) {
        WDNP_RTT_ENTRY *e = &t->Entries[i];
        if (!e->InUse) continue;
        if ((now_ms - e->LastUpdateMs) > max_idle_ms) {
            e->InUse = FALSE;
            if (t->Count > 0) t->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&t->Lock);
    return removed;
}