/*
 * windivert_np_ecn.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_ecn.h"

/* ============================================================ */
/* Internal                                                      */
/* ============================================================ */

static UINT32 npecn_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_ECN_FLOW *npecn_find(WDNP_ECN *e,
                                  const WDNP_FLOW_KEY *k,
                                  BOOL create)
{
    UINT32 mask = WDNP_ECN_BUCKETS - 1;
    UINT32 h    = npecn_hash(k, mask);
    UINT32 i;
    WDNP_ECN_FLOW *free_slot = NULL;

    for (i = 0; i < WDNP_ECN_PROBE_LIMIT; i++) {
        WDNP_ECN_FLOW *f = &e->Entries[(h + i) & mask];
        if (f->InUse && WdnpKeyEqual(&f->Key, k)) return f;
        if (!f->InUse && !free_slot) free_slot = f;
    }

    if (create && free_slot) {
        UINT64 now = WdnpNowMs();
        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse         = TRUE;
        free_slot->Key           = *k;
        free_slot->WindowStartMs = now;
        free_slot->LastSeenMs    = now;
        e->Count++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpEcnInit(WDNP_ECN *e, WDNP_CONFIG *cfg)
{
    if (!e || !cfg) return FALSE;
    WdnpZero(e, sizeof(*e));
    e->Cfg = cfg;
    if ((WDNP_ECN_BUCKETS & (WDNP_ECN_BUCKETS - 1)) != 0) return FALSE;
    InitializeCriticalSection(&e->Lock);
    return TRUE;
}

VOID WdnpEcnDestroy(WDNP_ECN *e)
{
    if (!e) return;
    DeleteCriticalSection(&e->Lock);
}

/* ============================================================ */
/* On Sent                                                       */
/* ============================================================ */

VOID WdnpEcnOnSent(WDNP_ECN *e,
                    const WDNP_FLOW_KEY *k,
                    UINT64 now_ms)
{
    WDNP_ECN_FLOW *f;

    if (!e || !k) return;
    if (!e->Cfg->Ecn.Enabled) return;
    if (!e->Cfg->Ecn.SetEctOnOutgoing) return;

    EnterCriticalSection(&e->Lock);
    f = npecn_find(e, k, TRUE);
    if (f) {
        f->EctSetCount++;
        f->LastSeenMs = now_ms;
        InterlockedIncrement64(&e->TotalEctSet);
    }
    LeaveCriticalSection(&e->Lock);
}

/* ============================================================ */
/* On CE Received                                                */
/* ============================================================ */

BOOL WdnpEcnOnCeReceived(WDNP_ECN *e,
                          const WDNP_FLOW_KEY *k,
                          UINT64 now_ms)
{
    WDNP_ECN_FLOW *f;
    BOOL should_backoff = FALSE;

    if (!e || !k) return FALSE;
    if (!e->Cfg->Ecn.Enabled) return FALSE;
    if (!e->Cfg->Ecn.ReactToCeMarks) return FALSE;

    EnterCriticalSection(&e->Lock);
    f = npecn_find(e, k, TRUE);
    if (f) {
        f->CeMarkCount++;
        f->LastCeMs = now_ms;
        f->LastSeenMs = now_ms;
        InterlockedIncrement64(&e->TotalCeMarks);

        /* Window reset every 1 second */
        if (now_ms - f->WindowStartMs >= 1000ULL) {
            f->WindowCeCount = 0;
            f->WindowStartMs = now_ms;
        }
        f->WindowCeCount++;

        /* Compute rate */
        if (f->EctSetCount > 0) {
            f->CeRatePct = ((double)f->WindowCeCount / (double)f->EctSetCount) * 100.0;
        }

        /* Decide backoff */
        {
            double thresh = e->Cfg->Ecn.EchoThresholdPct > 0.0
                            ? e->Cfg->Ecn.EchoThresholdPct : 5.0;
            UINT32 min_interval = e->Cfg->Ecn.MinBackoffIntervalMs
                                  ? e->Cfg->Ecn.MinBackoffIntervalMs : 100;

            if (f->CeRatePct >= thresh &&
                (now_ms - f->LastBackoffMs) >= min_interval) {
                should_backoff = TRUE;
                f->LastBackoffMs = now_ms;
                InterlockedIncrement64(&e->TotalBackoffs);
            }
        }
    }
    LeaveCriticalSection(&e->Lock);

    return should_backoff;
}

/* ============================================================ */
/* Should Backoff                                                */
/* ============================================================ */

BOOL WdnpEcnShouldBackoff(WDNP_ECN *e,
                           const WDNP_FLOW_KEY *k,
                           UINT64 now_ms)
{
    WDNP_ECN_FLOW *f;
    BOOL result = FALSE;
    UINT32 min_interval;

    if (!e || !k) return FALSE;

    min_interval = e->Cfg->Ecn.MinBackoffIntervalMs
                   ? e->Cfg->Ecn.MinBackoffIntervalMs : 100;

    EnterCriticalSection(&e->Lock);
    f = npecn_find(e, k, FALSE);
    if (f) {
        double thresh = e->Cfg->Ecn.EchoThresholdPct > 0.0
                        ? e->Cfg->Ecn.EchoThresholdPct : 5.0;
        if (f->CeRatePct >= thresh &&
            (now_ms - f->LastBackoffMs) >= min_interval) {
            result = TRUE;
        }
    }
    LeaveCriticalSection(&e->Lock);
    return result;
}

/* ============================================================ */
/* DSCP for ECT marking                                          */
/* ============================================================ */

UINT8 WdnpEcnGetEctDscp(WDNP_ECN *e)
{
    UINT32 v;
    if (!e) return 46;
    v = e->Cfg->Ecn.L4sEnabled ? e->Cfg->Ecn.L4sDscpValue
                                : e->Cfg->Ecn.ClassicEcnDscp;
    if (v > 63) v = 46;
    return (UINT8)v;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpEcnTick(WDNP_ECN *e, UINT64 now_ms)
{
    UINT32 i;

    if (!e) return;

    EnterCriticalSection(&e->Lock);
    for (i = 0; i < WDNP_ECN_BUCKETS; i++) {
        WDNP_ECN_FLOW *f = &e->Entries[i];
        if (!f->InUse) continue;

        /* Reset sliding window every second */
        if (now_ms - f->WindowStartMs >= 1000ULL) {
            f->WindowCeCount = 0;
            f->WindowStartMs = now_ms;
            if (f->EctSetCount > 0) {
                f->CeRatePct = 0.0;
            }
        }

        /* Decay EctSet count so CE rate doesn't stay biased */
        if (f->EctSetCount > 1000000ULL) {
            f->EctSetCount /= 2;
            f->CeMarkCount /= 2;
        }
    }
    LeaveCriticalSection(&e->Lock);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpEcnRemoveFlow(WDNP_ECN *e, const WDNP_FLOW_KEY *k)
{
    WDNP_ECN_FLOW *f;
    if (!e || !k) return;
    EnterCriticalSection(&e->Lock);
    f = npecn_find(e, k, FALSE);
    if (f) { f->InUse = FALSE; if (e->Count > 0) e->Count--; }
    LeaveCriticalSection(&e->Lock);
}

UINT32 WdnpEcnCleanupStale(WDNP_ECN *e, UINT64 now_ms, UINT64 idle_ms)
{
    UINT32 i, removed = 0;
    if (!e) return 0;
    EnterCriticalSection(&e->Lock);
    for (i = 0; i < WDNP_ECN_BUCKETS; i++) {
        WDNP_ECN_FLOW *f = &e->Entries[i];
        if (!f->InUse) continue;
        if ((now_ms - f->LastSeenMs) > idle_ms) {
            f->InUse = FALSE;
            if (e->Count > 0) e->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&e->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpEcnStatsJson(WDNP_ECN *e)
{
    char *buf;
    SIZE_T cap = 512;
    int n;

    if (!e) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&e->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"flows_tracked\":%u,"
        "\"total_ect_set\":%lld,"
        "\"total_ce_marks\":%lld,"
        "\"total_backoffs\":%lld,"
        "\"l4s\":%s"
        "}",
        e->Cfg->Ecn.Enabled ? "true" : "false",
        (unsigned)e->Count,
        (long long)InterlockedCompareExchange64(&e->TotalEctSet, 0, 0),
        (long long)InterlockedCompareExchange64(&e->TotalCeMarks, 0, 0),
        (long long)InterlockedCompareExchange64(&e->TotalBackoffs, 0, 0),
        e->Cfg->Ecn.L4sEnabled ? "true" : "false");
    LeaveCriticalSection(&e->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}