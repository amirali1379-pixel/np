/*
 * windivert_np_dedup.h
 *
 * Duplicate + Reorder suppression.
 *
 * برای هر flow، یک ring buffer از آخرین 128 بسته‌ی دریافت‌شده
 * نگه می‌دارد. اگر بسته‌ی تکراری بیاید → drop.
 * اگر out-of-order بیاید ولی در محدوده‌ی اخیر → تشخیص reorder.
 */

#ifndef __WINDIVERT_NP_DEDUP_H
#define __WINDIVERT_NP_DEDUP_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_DEDUP_WINDOW        128u
#define WDNP_DEDUP_MAX_FLOWS     2048u
#define WDNP_DEDUP_TTL_MS        30000ULL

typedef struct {
    UINT64  Seq;
    UINT64  AtMs;
} WDNP_DEDUP_SLOT;

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;
    WDNP_DEDUP_SLOT Slots[WDNP_DEDUP_WINDOW];
    UINT8           Head;
    UINT8           Count;
    UINT64          LastSeenMs;
    UINT64          Duplicates;
    UINT64          Reordered;
    UINT64          HighestSeq;
} WDNP_DEDUP_FLOW;

typedef struct WDNP_DEDUP {
    WDNP_CONFIG      *Cfg;
    WDNP_DEDUP_FLOW   Flows[WDNP_DEDUP_MAX_FLOWS];
    UINT32            Count;
    volatile LONG64   DuplicatesDropped;
    volatile LONG64   ReordersDetected;
    CRITICAL_SECTION  Lock;
} WDNP_DEDUP;

/* API */
BOOL   WdnpDedupInit(WDNP_DEDUP *d, WDNP_CONFIG *cfg);
VOID   WdnpDedupDestroy(WDNP_DEDUP *d);

/*
 * بررسی می‌کند که آیا بسته تکراری است یا نه.
 *   TRUE  = تکراری → باید drop شود
 *   FALSE = جدید → قبول
 */
BOOL   WdnpDedupCheckAndInsert(WDNP_DEDUP *d,
                                const WDNP_FLOW_KEY *k,
                                UINT64 seq,
                                UINT64 now_ms);

VOID   WdnpDedupRemoveFlow(WDNP_DEDUP *d, const WDNP_FLOW_KEY *k);
UINT32 WdnpDedupCleanupStale(WDNP_DEDUP *d, UINT64 now_ms);
char  *WdnpDedupStatsJson(WDNP_DEDUP *d);

#ifdef __cplusplus
}
#endif
#endif