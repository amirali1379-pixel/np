/*
 * windivert_np_coalesce.c
 *
 * Nagle-like packet batching for UDP flows.
 *
 * Opt-in via [NP]EnableCoalescingControl. When active, small non-critical
 * packets are buffered per flow and released once one of two conditions
 * is met:
 *   - age   >= NagleTimeMs
 *   - size  >= MaxBatchBytes
 *
 * The buffer ring is fixed-size (WDNP_COALESCE_MAX_FLOWS); if we run out
 * of slots we evict the least-recently-active buffer.
 *
 * Packet ownership: the engine COPIES every queued payload into its own
 * heap buffer. Batches returned to the caller transfer that ownership.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_coalesce.h"
#include "windivert_np_pool.h"

/* ============================================================ */
/* ★★ Forward decls — این توابع قبل از تعریف‌شون استفاده می‌شن    */
/* ============================================================ */

static UINT8 *npcol_alloc  (WDNP_COALESCE *c, SIZE_T size);
static VOID   npcol_dealloc(WDNP_COALESCE *c, UINT8 *p);

/* ============================================================ */
/* Internal helpers                                              */
/* ============================================================ */

static WDNP_COALESCE_BUFFER *npcol_find(WDNP_COALESCE *c,
                                         const WDNP_FLOW_KEY *k,
                                         BOOL create)
{
    UINT32 i;
    WDNP_COALESCE_BUFFER *free_slot = NULL;
    WDNP_COALESCE_BUFFER *lru = NULL;

    for (i = 0; i < WDNP_COALESCE_MAX_FLOWS; i++) {
        WDNP_COALESCE_BUFFER *b = &c->Buffers[i];

        if (b->InUse && WdnpKeyEqual(&b->Key, k))
            return b;

        if (!b->InUse && !free_slot)
            free_slot = b;

        if (b->InUse && b->Count == 0 &&
            (!lru || b->LastActivityMs < lru->LastActivityMs))
            lru = b;
    }

    if (!create) return NULL;

    if (!free_slot) {
        /* No free slot: evict LRU (only if it's empty — never drop
         * pending data silently). */
        if (!lru) return NULL;
        /* Release any buffered packets. */
        {
            UINT32 j;
            for (j = 0; j < lru->Count; j++) {
                if (lru->Packets[j])
                    npcol_dealloc(c, lru->Packets[j]);
                lru->Packets[j] = NULL;
                lru->Lens[j] = 0;
            }
            lru->Count = 0;
            lru->TotalBytes = 0;
            lru->InUse = FALSE;
        }
        free_slot = lru;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse = TRUE;
    free_slot->Key   = *k;
    free_slot->FirstPacketMs  = WdnpNowMs();
    free_slot->LastActivityMs = free_slot->FirstPacketMs;
    c->BufferCount++;
    return free_slot;
}

static VOID npcol_free_buffer(WDNP_COALESCE *c, WDNP_COALESCE_BUFFER *b)
{
    UINT32 i;
    if (!b) return;
    for (i = 0; i < b->Count; i++) {
        if (b->Packets[i]) {
            npcol_dealloc(c, b->Packets[i]);
            b->Packets[i] = NULL;
        }
        b->Lens[i] = 0;
    }
    b->Count = 0;
    b->TotalBytes = 0;
    b->InUse = FALSE;
}
static VOID npcol_emit(WDNP_COALESCE_BUFFER *b,
                        WDNP_COALESCE_BATCH *out)
{
    UINT32 i;
    out->Key   = b->Key;
    out->Count = b->Count;
    for (i = 0; i < b->Count; i++) {
        out->Packets[i] = b->Packets[i];
        out->Lens[i]    = b->Lens[i];
        b->Packets[i]   = NULL;
        b->Lens[i]      = 0;
    }
    b->Count = 0;
    b->TotalBytes = 0;
    b->InUse = FALSE;
}

/* ============================================================ */
/* ★★ Pool-aware helpers                                         */
/* ============================================================ */

static UINT8 *npcol_alloc(WDNP_COALESCE *c, SIZE_T size)
{
    if (c->Pool) {
        return (UINT8 *)WdnpPoolAlloc((WDNP_POOL_SET *)c->Pool, size, NULL);
    }
    return (UINT8 *)HeapAlloc(GetProcessHeap(), 0, size);
}

static VOID npcol_dealloc(WDNP_COALESCE *c, UINT8 *p)
{
    if (!p) return;
    if (c->Pool) {
        WdnpPoolFreeAuto((WDNP_POOL_SET *)c->Pool, p);
    } else {
        HeapFree(GetProcessHeap(), 0, p);
    }
}

VOID WdnpCoalesceSetPool(WDNP_COALESCE *c, void *pool)
{
    if (!c) return;
    EnterCriticalSection(&c->Lock);
    c->Pool = (struct WDNP_POOL_SET *)pool;
    LeaveCriticalSection(&c->Lock);
}

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpCoalesceInit(WDNP_COALESCE *c, WDNP_CONFIG *cfg)
{
    if (!c || !cfg) return FALSE;

    WdnpZero(c, sizeof(*c));
    c->Cfg = cfg;

    /* Default Nagle time: 20 ms. Disabled if coalescing control is off. */
    c->NagleTimeMs =
        cfg->EnableCoalescingControl ? 20 : 0;

    /* Batch byte cap = send buffer size, but bounded by MAX_BYTES. */
    c->MaxBatchBytes = (SIZE_T)cfg->CoreOnly.UdpSndBufSize;
    if (c->MaxBatchBytes == 0)
        c->MaxBatchBytes = WDNP_COALESCE_MAX_BYTES;
    if (c->MaxBatchBytes > WDNP_COALESCE_MAX_BYTES)
        c->MaxBatchBytes = WDNP_COALESCE_MAX_BYTES;

    InitializeCriticalSection(&c->Lock);
    return TRUE;
}

VOID WdnpCoalesceDestroy(WDNP_COALESCE *c)
{
    UINT32 i;
    if (!c) return;

    EnterCriticalSection(&c->Lock);
    for (i = 0; i < WDNP_COALESCE_MAX_FLOWS; i++) {
        if (c->Buffers[i].InUse)
            npcol_free_buffer(c, &c->Buffers[i]);
    }
    LeaveCriticalSection(&c->Lock);
    DeleteCriticalSection(&c->Lock);
}

/* ============================================================ */
/* Should-send-immediately                                       */
/* ============================================================ */

BOOL WdnpCoalesceShouldSendImmediately(WDNP_COALESCE *c,
                                        const WDNP_FLOW_KEY *k,
                                        SIZE_T payload_len,
                                        BOOL is_critical)
{
    BOOL result = FALSE;

    if (!c) return TRUE;
    if (is_critical) return TRUE;

    /* Disabled → always immediate. */
    if (c->NagleTimeMs == 0) return TRUE;

    /* A payload that alone exceeds the batch cap can never be coalesced. */
    if (payload_len >= c->MaxBatchBytes) return TRUE;

    EnterCriticalSection(&c->Lock);

    {
        WDNP_COALESCE_BUFFER *b = npcol_find(c, k, /*create=*/FALSE);
        if (b && b->Count > 0) {
            /* Existing batch: flush now if either threshold hit. */
            if (b->TotalBytes + payload_len >= c->MaxBatchBytes) {
                result = TRUE;
            } else if ((WdnpNowMs() - b->FirstPacketMs) >=
                       (UINT64)c->NagleTimeMs) {
                result = TRUE;
            }
        }
    }

    LeaveCriticalSection(&c->Lock);
    return result;
}

/* ============================================================ */
/* Queue                                                         */
/* ============================================================ */

BOOL WdnpCoalesceQueuePacket(WDNP_COALESCE *c,
                              const WDNP_FLOW_KEY *k,
                              const UINT8 *payload,
                              UINT payload_len)
{
    WDNP_COALESCE_BUFFER *b;
    UINT8 *copy;

    if (!c || !k || !payload || payload_len == 0) return FALSE;
    if (payload_len > 65535u) return FALSE;

    copy = npcol_alloc(c, payload_len);
    if (!copy) return FALSE;
    WdnpCopy(copy, payload, payload_len);

    EnterCriticalSection(&c->Lock);

    b = npcol_find(c, k, /*create=*/TRUE);
    if (!b) {
        LeaveCriticalSection(&c->Lock);
        npcol_dealloc(c, copy);
        return FALSE;
    }

    if (b->Count >= WDNP_COALESCE_MAX_PACKETS ||
        b->TotalBytes + payload_len > WDNP_COALESCE_MAX_BYTES) {
        /* Buffer full — drop the new packet. The old batch will be
         * flushed on the next tick; the caller can decide to send
         * immediately on the next call. */
        LeaveCriticalSection(&c->Lock);
        npcol_dealloc(c, copy);
        return FALSE;
    }

    if (b->Count == 0)
        b->FirstPacketMs = WdnpNowMs();

    b->Packets[b->Count] = copy;
    b->Lens[b->Count]    = payload_len;
    b->Count++;
    b->TotalBytes += payload_len;
    b->LastActivityMs = WdnpNowMs();

    LeaveCriticalSection(&c->Lock);
    return TRUE;
}

/* ============================================================ */
/* Flush                                                         */
/* ============================================================ */

UINT32 WdnpCoalesceFlushReady(WDNP_COALESCE *c,
                               WDNP_COALESCE_BATCH *out,
                               UINT32 max_out)
{
    UINT32 i, n = 0;
    UINT64 now_ms;

    if (!c || !out || max_out == 0) return 0;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&c->Lock);

    for (i = 0; i < WDNP_COALESCE_MAX_FLOWS && n < max_out; i++) {
        WDNP_COALESCE_BUFFER *b = &c->Buffers[i];
        if (!b->InUse || b->Count == 0) continue;

        {
            BOOL age_ok = ((now_ms - b->FirstPacketMs) >=
                           (UINT64)c->NagleTimeMs);
            BOOL size_ok = (b->TotalBytes >= c->MaxBatchBytes);

            if (age_ok || size_ok) {
                if (c->BufferCount > 0) c->BufferCount--;
                npcol_emit(b, &out[n]);
                n++;
            }
        }
    }

    LeaveCriticalSection(&c->Lock);
    return n;
}

UINT32 WdnpCoalesceFlushAll(WDNP_COALESCE *c,
                             WDNP_COALESCE_BATCH *out,
                             UINT32 max_out)
{
    UINT32 i, n = 0;

    if (!c || !out || max_out == 0) return 0;

    EnterCriticalSection(&c->Lock);

    for (i = 0; i < WDNP_COALESCE_MAX_FLOWS && n < max_out; i++) {
        WDNP_COALESCE_BUFFER *b = &c->Buffers[i];
        if (!b->InUse || b->Count == 0) continue;
        if (c->BufferCount > 0) c->BufferCount--;
        npcol_emit(b, &out[n]);
        n++;
    }

    LeaveCriticalSection(&c->Lock);
    return n;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

/* ★★ حالا pool-aware — قبلاً HeapFree روی حافظه‌ی pool می‌زد */
VOID WdnpCoalesceReleaseBatch(WDNP_COALESCE *c, WDNP_COALESCE_BATCH *b)
{   /* ★★ نقطه‌ویرگول حذف شد */
    UINT32 i;
    if (!b) return;
    for (i = 0; i < b->Count; i++) {
        if (b->Packets[i]) {
            if (c) {
                npcol_dealloc(c, b->Packets[i]);
            } else {
                HeapFree(GetProcessHeap(), 0, b->Packets[i]);
            }
            b->Packets[i] = NULL;
        }
        b->Lens[i] = 0;
    }
    b->Count = 0;
}

VOID WdnpCoalesceRemoveFlow(WDNP_COALESCE *c, const WDNP_FLOW_KEY *k)
{
    WDNP_COALESCE_BUFFER *b;

    if (!c || !k) return;

    EnterCriticalSection(&c->Lock);
    b = npcol_find(c, k, /*create=*/FALSE);
    if (b) {
        npcol_free_buffer(c, b);
        if (c->BufferCount > 0) c->BufferCount--;
    }
    LeaveCriticalSection(&c->Lock);
}