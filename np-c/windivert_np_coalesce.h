#ifndef __WINDIVERT_NP_COALESCE_H
#define __WINDIVERT_NP_COALESCE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_COALESCE_MAX_FLOWS    2048u
#define WDNP_COALESCE_MAX_PACKETS  64u
#define WDNP_COALESCE_MAX_BYTES    (256u * 1024u)   /* per-flow cap */

/* ============================================================ */
/* Per-flow buffer                                               */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    UINT8          *Packets[WDNP_COALESCE_MAX_PACKETS];
    UINT            Lens   [WDNP_COALESCE_MAX_PACKETS];
    UINT            Count;

    SIZE_T          TotalBytes;
    UINT64          FirstPacketMs;
    UINT64          LastActivityMs;
} WDNP_COALESCE_BUFFER;

/* ============================================================ */
/* Batch (returned to caller)                                    */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    UINT8          *Packets[WDNP_COALESCE_MAX_PACKETS];
    UINT            Lens   [WDNP_COALESCE_MAX_PACKETS];
    UINT            Count;
} WDNP_COALESCE_BATCH;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_COALESCE {
    WDNP_CONFIG             *Cfg;
    UINT16                   NagleTimeMs;       /* 0 = disabled */
    SIZE_T                   MaxBatchBytes;
    WDNP_COALESCE_BUFFER     Buffers[WDNP_COALESCE_MAX_FLOWS];
    UINT32                   BufferCount;

    /* ★★ Pool for packet buffers (اختیاری — NULL = heap) */
    struct WDNP_POOL_SET    *Pool;

    CRITICAL_SECTION         Lock;
} WDNP_COALESCE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpCoalesceInit(WDNP_COALESCE *c, WDNP_CONFIG *cfg);
VOID   WdnpCoalesceDestroy(WDNP_COALESCE *c);

/*
 * Returns TRUE if the packet must go out now (caller sends it).
 * Returns FALSE if the caller should hand it to WdnpCoalesceQueuePacket()
 * and let the tick flush it later.
 *
 * `is_critical` bypasses coalescing entirely.
 */
BOOL   WdnpCoalesceShouldSendImmediately(WDNP_COALESCE *c,
                                          const WDNP_FLOW_KEY *k,
                                          SIZE_T payload_len,
                                          BOOL is_critical);

/*
 * Buffer a packet for the next batch. Copies `payload`.
 * Returns TRUE on success.
 */
BOOL   WdnpCoalesceQueuePacket(WDNP_COALESCE *c,
                                const WDNP_FLOW_KEY *k,
                                const UINT8 *payload,
                                UINT payload_len);

/*
 * Drain every buffer that has reached its age OR size threshold.
 * Returns the number of batches written into `out` (capacity `max_out`).
 * Each batch's packets are heap-allocated; caller frees each
 * `b->Packets[i]` and does NOT free the batch itself (it's caller-owned).
 */
UINT32 WdnpCoalesceFlushReady(WDNP_COALESCE *c,
                               WDNP_COALESCE_BATCH *out,
                               UINT32 max_out);

/*
 * Drain everything. Used at shutdown.
 */
UINT32 WdnpCoalesceFlushAll(WDNP_COALESCE *c,
                             WDNP_COALESCE_BATCH *out,
                             UINT32 max_out);

/* Free every packet in a batch (but not the batch struct). */
VOID   WdnpCoalesceReleaseBatch(WDNP_COALESCE *c, WDNP_COALESCE_BATCH *b);

/* Remove all state for a flow (also frees any queued packets). */
VOID   WdnpCoalesceRemoveFlow(WDNP_COALESCE *c, const WDNP_FLOW_KEY *k);

/* ★★ Extended — Pool integration */
VOID   WdnpCoalesceSetPool(WDNP_COALESCE *c, void *pool);

#ifdef __cplusplus
}
#endif
#endif