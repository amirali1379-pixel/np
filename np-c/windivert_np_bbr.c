/*
 * windivert_np_bbr.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_bbr.h"

/* ============================================================ */
/* Internal helpers                                              */
/* ============================================================ */

static UINT32 npbbr_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_BBR_FLOW *npbbr_find(WDNP_BBR *b,
                                  const WDNP_FLOW_KEY *k,
                                  BOOL create)
{
    UINT32 mask = WDNP_BBR_BUCKETS - 1;
    UINT32 h    = npbbr_hash(k, mask);
    UINT32 i;
    WDNP_BBR_FLOW *free_slot = NULL;

    for (i = 0; i < WDNP_BBR_PROBE_LIMIT; i++) {
        WDNP_BBR_FLOW *e = &b->Entries[(h + i) & mask];
        if (e->InUse && WdnpKeyEqual(&e->Key, k)) return e;
        if (!e->InUse && !free_slot) free_slot = e;
    }

    if (create && free_slot) {
        UINT64 now = WdnpNowMs();
        UINT64 init_btlbw = ((UINT64)b->Cfg->Bbr.InitialBtlBwKbps) * 125ULL; /* Kbps → Bps */

        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse             = TRUE;
        free_slot->Key               = *k;
        free_slot->BtlBwBps          = init_btlbw ? init_btlbw : 125000ULL;
        free_slot->RtPropUs          = 30000ULL;   /* 30 ms init */
        free_slot->State             = WDNP_BBR_STARTUP;
        free_slot->RoundCount        = 0;
        free_slot->CycleStartMs      = now;
        free_slot->ProbeRttEndMs     = 0;
        free_slot->LastUpdateMs      = now;
        free_slot->LastBtlBwUpdateMs = now;
        free_slot->LastRtPropUpdateMs= now;
        b->Count++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpBbrInit(WDNP_BBR *b, WDNP_CONFIG *cfg)
{
    if (!b || !cfg) return FALSE;
    WdnpZero(b, sizeof(*b));
    b->Cfg = cfg;
    if ((WDNP_BBR_BUCKETS & (WDNP_BBR_BUCKETS - 1)) != 0) return FALSE;
    InitializeCriticalSection(&b->Lock);
    return TRUE;
}

VOID WdnpBbrDestroy(WDNP_BBR *b)
{
    if (!b) return;
    DeleteCriticalSection(&b->Lock);
}

/* ============================================================ */
/* Pacing gain per state                                         */
/* ============================================================ */

static double npbbr_pacing_gain(const WDNP_BBR *b, WDNP_BBR_STATE s)
{
    switch (s) {
    case WDNP_BBR_STARTUP:   return b->Cfg->Bbr.PacingGainStartup  > 0.0 ? b->Cfg->Bbr.PacingGainStartup  : 2.89;
    case WDNP_BBR_DRAIN:     return b->Cfg->Bbr.PacingGainDrain    > 0.0 ? b->Cfg->Bbr.PacingGainDrain    : 0.35;
    case WDNP_BBR_PROBE_BW:  return b->Cfg->Bbr.PacingGainProbeBw  > 0.0 ? b->Cfg->Bbr.PacingGainProbeBw  : 1.25;
    case WDNP_BBR_PROBE_RTT: return b->Cfg->Bbr.PacingGainProbeRtt > 0.0 ? b->Cfg->Bbr.PacingGainProbeRtt : 1.0;
    default:                 return 1.0;
    }
}

static double npbbr_cwnd_gain(const WDNP_BBR *b, WDNP_BBR_STATE s)
{
    switch (s) {
    case WDNP_BBR_STARTUP:   return 2.0;
    case WDNP_BBR_DRAIN:     return 2.0;
    case WDNP_BBR_PROBE_BW:  return b->Cfg->Bbr.CwndGainProbeBw > 0.0 ? b->Cfg->Bbr.CwndGainProbeBw : 2.0;
    case WDNP_BBR_PROBE_RTT: return b->Cfg->Bbr.CwndGainProbeRtt > 0.0 ? b->Cfg->Bbr.CwndGainProbeRtt : 1.0;
    default:                 return 2.0;
    }
}

/* ============================================================ */
/* Update pacing + cwnd from state                               */
/* ============================================================ */

static VOID npbbr_recompute_outputs(WDNP_BBR *b, WDNP_BBR_FLOW *f)
{
    double pg = npbbr_pacing_gain(b, f->State);
    double cg = npbbr_cwnd_gain(b, f->State);
    UINT64 rate, cwnd_bytes;
    UINT64 min_rate = b->Cfg->Bbr.MinPacingRateBps;
    UINT64 max_rate = b->Cfg->Bbr.MaxPacingRateBps;
    UINT32 quantum  = b->Cfg->Bbr.SendQuantumBytes ? b->Cfg->Bbr.SendQuantumBytes : 1500;

    if (max_rate == 0) max_rate = 10000000000ULL;

    /* Pacing rate = BtlBw * pacing_gain */
    rate = (UINT64)((double)f->BtlBwBps * pg);
    if (rate < min_rate) rate = min_rate;
    if (rate > max_rate) rate = max_rate;
    f->PacingRateBps = rate;

    /* Cwnd = BtlBw * RTprop * cwnd_gain */
    cwnd_bytes = (UINT64)((double)f->BtlBwBps * ((double)f->RtPropUs / 1000000.0) * cg);
    if (cwnd_bytes < (UINT64)quantum * b->Cfg->Bbr.MinCwndPackets)
        cwnd_bytes = (UINT64)quantum * b->Cfg->Bbr.MinCwndPackets;
    if (cwnd_bytes > 64ULL * 1024ULL * 1024ULL)
        cwnd_bytes = 64ULL * 1024ULL * 1024ULL;
    f->CwndBytes   = (UINT32)cwnd_bytes;
    f->CwndPackets = (UINT32)(cwnd_bytes / quantum);
}

/* ============================================================ */
/* On ACK — update BtlBw, RTprop, state                          */
/* ============================================================ */

VOID WdnpBbrOnAck(WDNP_BBR *b,
                   const WDNP_FLOW_KEY *k,
                   UINT32 bytes_delivered,
                   UINT64 rtt_us,
                   UINT64 now_ms)
{
    WDNP_BBR_FLOW *f;

    if (!b || !k) return;

    EnterCriticalSection(&b->Lock);

    f = npbbr_find(b, k, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&b->Lock); return; }

    InterlockedIncrement64(&b->TotalAcks);

    /* ---- Sample BtlBw ---- */
    if (bytes_delivered > 0) {
        f->DeliveredBytes += bytes_delivered;
    }

    /* Approx: DeliveredTimeUs grows with wall clock since last sample */
    {
        UINT64 dt_us = (now_ms - f->LastBtlBwUpdateMs) * 1000ULL;
        if (dt_us > 0) {
            f->DeliveredTimeUs += dt_us;
        }
    }

    /* BtlBw = delta_delivered / delta_delivered_time */
    {
        UINT64 d_bytes = f->DeliveredBytes - f->PrevDeliveredBytes;
        UINT64 d_time  = f->DeliveredTimeUs - f->PrevDeliveredTimeUs;

        if (d_time >= 1000ULL && d_bytes > 0) {
            UINT64 sample = (d_bytes * 1000000ULL) / d_time;   /* bytes/sec */
            f->LastBtlBwSampleBps = sample;

            /* BtlBw is a max over a window → simple: take max, decay slowly */
            if (sample > f->BtlBwBps) {
                f->BtlBwBps = sample;
            } else {
                /* slow decay to allow re-convergence (0.99 factor) */
                f->BtlBwBps = (f->BtlBwBps * 99ULL) / 100ULL;
                if (f->BtlBwBps < sample) f->BtlBwBps = sample;
            }

            f->PrevDeliveredBytes  = f->DeliveredBytes;
            f->PrevDeliveredTimeUs = f->DeliveredTimeUs;
            f->LastBtlBwUpdateMs   = now_ms;
        }
    }

    /* ---- Sample RTprop (min RTT over window) ---- */
    if (rtt_us > WDNP_BBR_MIN_RT_US) {
        UINT64 win_us = (UINT64)(b->Cfg->Bbr.RtpropWindowSec ? b->Cfg->Bbr.RtpropWindowSec : 10) * 1000000ULL;
        if (rtt_us < f->RtPropUs || (now_ms - f->LastRtPropUpdateMs) * 1000ULL > win_us) {
            f->RtPropUs = rtt_us;
            f->LastRtPropUpdateMs = now_ms;
        }
    }

    /* ---- State machine ---- */
    switch (f->State) {
    case WDNP_BBR_STARTUP: {
        /* Exit startup when we're no longer growing BtlBw (heuristic:
         * 3 consecutive rounds without new max → Drain). Simplify:
         * exit after 5 seconds. */
        if ((now_ms - f->CycleStartMs) > 5000ULL) {
            f->State = WDNP_BBR_DRAIN;
            f->CycleStartMs = now_ms;
            InterlockedIncrement64(&b->StateTransitions);
        }
        break;
    }
    case WDNP_BBR_DRAIN: {
        /* Drain for one RTprop cycle, then ProbeBW */
        if ((now_ms - f->CycleStartMs) > (f->RtPropUs / 1000ULL) + 50ULL) {
            f->State = WDNP_BBR_PROBE_BW;
            f->CycleStartMs = now_ms;
            f->ProbeBwIdx = 0;
            InterlockedIncrement64(&b->StateTransitions);
        }
        break;
    }
    case WDNP_BBR_PROBE_BW: {
        /* Rotate through pacing gains */
        UINT8 rot_ms = 200;
        if ((now_ms - f->CycleStartMs) > rot_ms) {
            f->ProbeBwIdx = (UINT8)((f->ProbeBwIdx + 1) % 8);
            f->CycleStartMs = now_ms;
        }
        break;
    }
    case WDNP_BBR_PROBE_RTT: {
        if (f->ProbeRttEndMs && now_ms >= f->ProbeRttEndMs) {
            f->State = WDNP_BBR_PROBE_BW;
            f->CycleStartMs = now_ms;
            InterlockedIncrement64(&b->StateTransitions);
        }
        break;
    }
    }

    f->LastUpdateMs = now_ms;

    npbbr_recompute_outputs(b, f);

    LeaveCriticalSection(&b->Lock);
}

/* ============================================================ */
/* On Loss — backoff                                             */
/* ============================================================ */

VOID WdnpBbrOnLoss(WDNP_BBR *b,
                    const WDNP_FLOW_KEY *k,
                    UINT64 now_ms)
{
    WDNP_BBR_FLOW *f;

    if (!b || !k) return;

    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, TRUE);
    if (f) {
        double backoff = 1.0 - ((double)b->Cfg->Bbr.LossBackoffPct / 100.0);
        if (backoff < 0.1) backoff = 0.1;
        if (backoff > 0.95) backoff = 0.95;

        f->BtlBwBps = (UINT64)((double)f->BtlBwBps * backoff);
        if (f->BtlBwBps < 125000ULL) f->BtlBwBps = 125000ULL;

        f->LossBackoffCount++;
        f->LastBackoffMs = now_ms;
        InterlockedIncrement64(&b->TotalLossBackoffs);

        npbbr_recompute_outputs(b, f);
    }
    LeaveCriticalSection(&b->Lock);
}

/* ============================================================ */
/* On ECN — softer backoff                                       */
/* ============================================================ */

VOID WdnpBbrOnEcn(WDNP_BBR *b,
                   const WDNP_FLOW_KEY *k,
                   UINT64 now_ms)
{
    WDNP_BBR_FLOW *f;

    if (!b || !k) return;
    if (!b->Cfg->Bbr.EnableEcnReaction) return;

    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, TRUE);
    if (f) {
        double backoff = 1.0 - ((double)b->Cfg->Bbr.EcnBackoffPct / 100.0);
        if (backoff < 0.1) backoff = 0.1;
        if (backoff > 0.95) backoff = 0.95;

        f->BtlBwBps = (UINT64)((double)f->BtlBwBps * backoff);
        if (f->BtlBwBps < 125000ULL) f->BtlBwBps = 125000ULL;

        f->EcnBackoffCount++;
        f->LastBackoffMs = now_ms;
        InterlockedIncrement64(&b->TotalEcnBackoffs);

        npbbr_recompute_outputs(b, f);
    }
    LeaveCriticalSection(&b->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

UINT64 WdnpBbrGetPacingRate(WDNP_BBR *b, const WDNP_FLOW_KEY *k)
{
    UINT64 rate = 0;
    WDNP_BBR_FLOW *f;

    if (!b || !k) return 0;
    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, FALSE);
    if (f) rate = f->PacingRateBps;
    LeaveCriticalSection(&b->Lock);
    return rate;
}

UINT32 WdnpBbrGetCwndBytes(WDNP_BBR *b, const WDNP_FLOW_KEY *k)
{
    UINT32 cwnd = 0;
    WDNP_BBR_FLOW *f;

    if (!b || !k) return 0;
    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, FALSE);
    if (f) cwnd = f->CwndBytes;
    LeaveCriticalSection(&b->Lock);
    return cwnd;
}

WDNP_BBR_STATE WdnpBbrGetState(WDNP_BBR *b, const WDNP_FLOW_KEY *k)
{
    WDNP_BBR_STATE st = WDNP_BBR_STARTUP;
    WDNP_BBR_FLOW *f;

    if (!b || !k) return st;
    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, FALSE);
    if (f) st = f->State;
    LeaveCriticalSection(&b->Lock);
    return st;
}

UINT64 WdnpBbrGetRtPropUs(WDNP_BBR *b, const WDNP_FLOW_KEY *k)
{
    UINT64 v = 0;
    WDNP_BBR_FLOW *f;
    if (!b || !k) return 0;
    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, FALSE);
    if (f) v = f->RtPropUs;
    LeaveCriticalSection(&b->Lock);
    return v;
}

UINT64 WdnpBbrGetBtlBwBps(WDNP_BBR *b, const WDNP_FLOW_KEY *k)
{
    UINT64 v = 0;
    WDNP_BBR_FLOW *f;
    if (!b || !k) return 0;
    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, FALSE);
    if (f) v = f->BtlBwBps;
    LeaveCriticalSection(&b->Lock);
    return v;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpBbrTick(WDNP_BBR *b, UINT64 now_ms)
{
    UINT32 i;

    if (!b) return;

    EnterCriticalSection(&b->Lock);

    for (i = 0; i < WDNP_BBR_BUCKETS; i++) {
        WDNP_BBR_FLOW *f = &b->Entries[i];
        if (!f->InUse) continue;

        /* Enter ProbeRTT every ProbeRttIntervalMs */
        if (f->State == WDNP_BBR_PROBE_BW &&
            (now_ms - f->LastRtPropUpdateMs) >
                (UINT64)b->Cfg->Bbr.ProbeRttIntervalMs) {
            f->State = WDNP_BBR_PROBE_RTT;
            f->ProbeRttEndMs = now_ms + b->Cfg->Bbr.ProbeRttDurationMs;
            InterlockedIncrement64(&b->StateTransitions);
        }

        /* Exit ProbeRTT if end time passed */
        if (f->State == WDNP_BBR_PROBE_RTT &&
            f->ProbeRttEndMs && now_ms >= f->ProbeRttEndMs) {
            f->State = WDNP_BBR_PROBE_BW;
            f->CycleStartMs = now_ms;
            f->ProbeRttEndMs = 0;
            InterlockedIncrement64(&b->StateTransitions);
        }

        npbbr_recompute_outputs(b, f);
    }

    LeaveCriticalSection(&b->Lock);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpBbrRemoveFlow(WDNP_BBR *b, const WDNP_FLOW_KEY *k)
{
    WDNP_BBR_FLOW *f;
    if (!b || !k) return;
    EnterCriticalSection(&b->Lock);
    f = npbbr_find(b, k, FALSE);
    if (f) { f->InUse = FALSE; if (b->Count > 0) b->Count--; }
    LeaveCriticalSection(&b->Lock);
}

UINT32 WdnpBbrCleanupStale(WDNP_BBR *b, UINT64 now_ms, UINT64 idle_ms)
{
    UINT32 i, removed = 0;
    if (!b) return 0;
    EnterCriticalSection(&b->Lock);
    for (i = 0; i < WDNP_BBR_BUCKETS; i++) {
        WDNP_BBR_FLOW *f = &b->Entries[i];
        if (!f->InUse) continue;
        if ((now_ms - f->LastUpdateMs) > idle_ms) {
            f->InUse = FALSE;
            if (b->Count > 0) b->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&b->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpBbrStatsJson(WDNP_BBR *b)
{
    char *buf;
    SIZE_T cap = 512;
    int n;

    if (!b) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&b->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"mode\":%u,"
        "\"flows_tracked\":%u,"
        "\"total_acks\":%lld,"
        "\"loss_backoffs\":%lld,"
        "\"ecn_backoffs\":%lld,"
        "\"state_transitions\":%lld"
        "}",
        b->Cfg->Bbr.Enabled ? "true" : "false",
        (unsigned)b->Cfg->Bbr.Mode,
        (unsigned)b->Count,
        (long long)InterlockedCompareExchange64(&b->TotalAcks, 0, 0),
        (long long)InterlockedCompareExchange64(&b->TotalLossBackoffs, 0, 0),
        (long long)InterlockedCompareExchange64(&b->TotalEcnBackoffs, 0, 0),
        (long long)InterlockedCompareExchange64(&b->StateTransitions, 0, 0));
    LeaveCriticalSection(&b->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}