/*
 * windivert_np_lockfree.h
 *
 * ★ Lock-Free SList helpers ★
 *
 * جایگزین CriticalSection برای صف‌های producer-consumer.
 *
 * چرا:
 *   - CRITICAL_SECTION در مسیر hot (هر پکت) گرونه
 *   - با 500k pps روی چند thread، contention شدید می‌شه
 *   - SList در Windows lock-free با CAS هست
 *
 * کاربرد در NP:
 *   - Pending ACK queue (ack_tracker.c)
 *   - Coalesce batches (آینده)
 *
 * ⚠️ محدودیت: ABA problem در تئوری هست ولی برای workload
 *    فعلی NP (بدون memory free در hot path) مشکلی نیست.
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_LOCKFREE_H
#define __WINDIVERT_NP_LOCKFREE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Node base                                                     */
/* ============================================================ */

typedef struct WDNP_LF_NODE {
    struct WDNP_LF_NODE *Next;
    UINT32               Magic;   /* for validation */
} WDNP_LF_NODE;

#define WDNP_LF_MAGIC  0x1FA5C0DEu

/* ============================================================ */
/* SList — lock-free LIFO                                        */
/* ============================================================ */

typedef struct {
    volatile LONG64       Head;         /* pointer stored as LONG64 */
    volatile LONG         Count;
    volatile LONG64       TotalPushes;
    volatile LONG64       TotalPops;
    volatile LONG64       TotalContention;
} WDNP_SLIST;

VOID   WdnpSListInit(WDNP_SLIST *sl);

/*
 * Push node (LIFO). Node->Next ignored — set internally.
 */
VOID   WdnpSListPush(WDNP_SLIST *sl, WDNP_LF_NODE *node);

/*
 * Pop one node. Returns NULL if empty.
 */
WDNP_LF_NODE *WdnpSListPop(WDNP_SLIST *sl);

/*
 * Pop up to max items into out[].
 * Returns count written.
 */
UINT32 WdnpSListPopBatch(WDNP_SLIST *sl,
                          WDNP_LF_NODE **out,
                          UINT32 max_items);

UINT32 WdnpSListGetCount(WDNP_SLIST *sl);

/* ============================================================ */
/* Fixed-size freelist                                           */
/* ============================================================ */

#define WDNP_FREELIST_MAX  512u

typedef struct {
    WDNP_LF_NODE     Nodes[WDNP_FREELIST_MAX];
    WDNP_SLIST       Free;
    WDNP_SLIST       InUse;
    UINT32           Capacity;
} WDNP_FREELIST;

BOOL   WdnpFreeListInit(WDNP_FREELIST *fl, UINT32 capacity);
VOID   WdnpFreeListDestroy(WDNP_FREELIST *fl);

/* Allocate one node — lock-free. NULL if exhausted. */
WDNP_LF_NODE *WdnpFreeListAlloc(WDNP_FREELIST *fl);

/* Return node to freelist — lock-free. */
VOID   WdnpFreeListFree(WDNP_FREELIST *fl, WDNP_LF_NODE *node);

UINT32 WdnpFreeListAvailable(WDNP_FREELIST *fl);
UINT32 WdnpFreeListUsed(WDNP_FREELIST *fl);

#ifdef __cplusplus
}
#endif
#endif