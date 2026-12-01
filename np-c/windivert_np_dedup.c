/*
 * windivert_np_dedup.c
 *
 * Duplicate + Reorder suppression.
 *
 * برای هر flow، یک ring buffer از آخرین N بسته (پیش‌فرض 128) نگه
 * می‌دارد. اگر بسته تکراری بیاید → drop. اگر out-of-order بیاید
 * و seq بزرگ‌تر از HighestSeq نباشد → reorder شناسایی می‌شود.
 *
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_dedup.h"

/* ============================================================ */
/* Internal find / create / evict                                */
/* ============================================================ */

static WDNP_DEDUP_FLOW *npdedup_find(WDNP_DEDUP *d,
                                      const WDNP_FLOW_KEY *k,
                                      BOOL create)
{
    UINT32 i;
    WDNP_DEDUP_FLOW *free_slot = NULL;
    WDNP_DEDUP_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_DEDUP_MAX_FLOWS; i++) {
        WDNP_DEDUP_FLOW *f = &d->Flows[i];

        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        if (!lru) return NULL;   /* table completely full */
        /* Evict LRU slot */
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (d->Count > 0) d->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse      = TRUE;
    free_slot->Key        = *k;
    free_slot->Head       = 0;
    free_slot->Count      = 0;
    free_slot->LastSeenMs = WdnpNowMs();
    d->Count++;
    return free_slot;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpDedupInit(WDNP_DEDUP *d, WDNP_CONFIG *cfg)
{
    if (!d || !cfg) return FALSE;
    WdnpZero(d, sizeof(*d));
    d->Cfg = cfg;
    InitializeCriticalSection(&d->Lock);
    return TRUE;
}

VOID WdnpDedupDestroy(WDNP_DEDUP *d)
{
    if (!d) return;
    DeleteCriticalSection(&d->Lock);
}

/* ============================================================ */
/* Check and Insert                                              */
/* ============================================================ */

BOOL WdnpDedupCheckAndInsert(WDNP_DEDUP *d,
                              const WDNP_FLOW_KEY *k,
                              UINT64 seq,
                              UINT64 now_ms)
{
    WDNP_DEDUP_FLOW *f;
    BOOL is_dup = FALSE;
    UINT8 i;
    UINT8 window;

    if (!d || !k) return FALSE;

    /* Feature gate */
    if (!d->Cfg->Deduplication.Enabled)       return FALSE;
    if (!d->Cfg->Deduplication.DropDuplicates) return FALSE;

    /* Window size — clamp to compile-time capacity */
    window = (UINT8)(d->Cfg->Deduplication.WindowSize);
    if (window == 0 || window > WDNP_DEDUP_WINDOW)
        window = WDNP_DEDUP_WINDOW;

    EnterCriticalSection(&d->Lock);

    f = npdedup_find(d, k, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&d->Lock);
        return FALSE;
    }

    f->LastSeenMs = now_ms;

    /* --- Duplicate check: scan ring buffer --- */
    for (i = 0; i < f->Count; i++) {
        UINT8 idx = (UINT8)((f->Head + WDNP_DEDUP_WINDOW - 1 - i)
                            % WDNP_DEDUP_WINDOW);
        if (f->Slots[idx].Seq == seq) {
            is_dup = TRUE;
            f->Duplicates++;
            InterlockedIncrement64(&d->DuplicatesDropped);
            break;
        }
    }

    if (!is_dup) {
        /* --- Reorder detection ---
         * Only if highest seen so far is beyond this seq.
         * Guard against wrap: only consider "older" if clearly less. */
        if (f->HighestSeq != 0 && seq + 1 < f->HighestSeq) {
            f->Reordered++;
            InterlockedIncrement64(&d->ReordersDetected);
        }
        if (seq > f->HighestSeq) f->HighestSeq = seq;

        /* --- Insert into ring --- */
        f->Slots[f->Head].Seq  = seq;
        f->Slots[f->Head].AtMs = now_ms;
        f->Head = (UINT8)((f->Head + 1) % WDNP_DEDUP_WINDOW);
        if (f->Count < WDNP_DEDUP_WINDOW) f->Count++;
    }

    LeaveCriticalSection(&d->Lock);
    return is_dup;
}

/* ============================================================ */
/* Remove / Cleanup                                              */
/* ============================================================ */

VOID WdnpDedupRemoveFlow(WDNP_DEDUP *d, const WDNP_FLOW_KEY *k)
{
    WDNP_DEDUP_FLOW *f;

    if (!d || !k) return;

    EnterCriticalSection(&d->Lock);
    f = npdedup_find(d, k, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (d->Count > 0) d->Count--;
    }
    LeaveCriticalSection(&d->Lock);
}

UINT32 WdnpDedupCleanupStale(WDNP_DEDUP *d, UINT64 now_ms)
{
    UINT32 i, removed = 0;
    UINT64 ttl;

    if (!d) return 0;

    ttl = d->Cfg->Deduplication.TTLMs
          ? d->Cfg->Deduplication.TTLMs
          : WDNP_DEDUP_TTL_MS;

    EnterCriticalSection(&d->Lock);
    for (i = 0; i < WDNP_DEDUP_MAX_FLOWS; i++) {
        WDNP_DEDUP_FLOW *f = &d->Flows[i];
        if (!f->InUse) continue;
        if ((now_ms - f->LastSeenMs) > ttl) {
            f->InUse = FALSE;
            if (d->Count > 0) d->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&d->Lock);
    return removed;
}

/* ============================================================ */
/* JSON diagnostics                                              */
/* ============================================================ */

char *WdnpDedupStatsJson(WDNP_DEDUP *d)
{
    char *buf;
    SIZE_T cap = 512;
    int n;
    LONG64 dups, reorders;
    UINT32 flows;

    if (!d) return NULL;

    EnterCriticalSection(&d->Lock);
    dups     = InterlockedCompareExchange64(&d->DuplicatesDropped, 0, 0);
    reorders = InterlockedCompareExchange64(&d->ReordersDetected, 0, 0);
    flows    = d->Count;
    LeaveCriticalSection(&d->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"track_reorders\":%s,"
        "\"window_size\":%u,"
        "\"duplicates_dropped\":%lld,"
        "\"reorders_detected\":%lld,"
        "\"active_flows\":%u"
        "}",
        d->Cfg->Deduplication.Enabled ? "true" : "false",
        d->Cfg->Deduplication.TrackReorders ? "true" : "false",
        (unsigned)d->Cfg->Deduplication.WindowSize,
        (long long)dups,
        (long long)reorders,
        (unsigned)flows);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}