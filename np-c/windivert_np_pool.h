/*
 * windivert_np_pool.h
 *
 * ★ Memory Pool Allocator ★
 *
 * مشکل:
 *   HeapAlloc/HeapFree در مسیر hot (هر پکت) بسیار گرونه.
 *   Reliability و Coalesce از HeapAlloc استفاده می‌کنن.
 *   تحت بار سنگین، heap contention شدید می‌شه.
 *
 * راه‌حل:
 *   - pool pre-allocated از بلوک‌های ثابت
 *   - lock-free free-list با Interlocked SList
 *   - سه pool:
 *       1. small  (256 B)   → metadata, headers
 *       2. medium (1600 B)  → packet payloads
 *       3. large  (16 KB)   → batch buffers
 *
 * مزایا:
 *   - تخصیص O(1) بدون lock
 *   - بدون fragmentation
 *   - cache-friendly (locality بهتر)
 *
 * معایب:
 *   - محدودیت اندازه (باید اندازه‌ی بلوک مناسب باشه)
 *   - startup cost (pre-alloc)
 *
 * Packet ownership: NONE (فقط allocator)
 */

#ifndef __WINDIVERT_NP_POOL_H
#define __WINDIVERT_NP_POOL_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_POOL_SMALL_SIZE    256u
#define WDNP_POOL_SMALL_COUNT   4096u

#define WDNP_POOL_MED_SIZE      1600u
#define WDNP_POOL_MED_COUNT     2048u

#define WDNP_POOL_LARGE_SIZE    16384u
#define WDNP_POOL_LARGE_COUNT   256u

/* ============================================================ */
/* Pool type                                                     */
/* ============================================================ */

typedef enum {
    WDNP_POOL_SMALL  = 0,
    WDNP_POOL_MEDIUM = 1,
    WDNP_POOL_LARGE  = 2,
    WDNP_POOL_COUNT  = 3,
} WDNP_POOL_TYPE;

/* ============================================================ */
/* Block header                                                  */
/* ============================================================ */

typedef struct WDNP_POOL_BLOCK {
    struct WDNP_POOL_BLOCK *Next;
    UINT32                   PoolId;
    UINT32                   Magic;
} WDNP_POOL_BLOCK;

#define WDNP_POOL_MAGIC  0xDEADBEEFu

/* ============================================================ */
/* Single pool                                                   */
/* ============================================================ */

typedef struct {
    SIZE_T           BlockSize;
    UINT32           Capacity;
    volatile LONG    InUse;
    volatile LONG64  TotalAllocs;
    volatile LONG64  TotalFrees;
    volatile LONG64  TotalPeakInUse;
    volatile LONG64  TotalMisses;
    WDNP_POOL_BLOCK *FreeHead;
    PVOID            RawMemory;
} WDNP_POOL;

/* ============================================================ */
/* Pool set                                                      */
/* ============================================================ */

typedef struct WDNP_POOL_SET {
    WDNP_POOL        Pools[WDNP_POOL_COUNT];
    BOOL             Initialized;
    CRITICAL_SECTION Lock;
} WDNP_POOL_SET;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpPoolInit(WDNP_POOL_SET *ps);
VOID   WdnpPoolDestroy(WDNP_POOL_SET *ps);

/*
 * تخصیص یک بلوک.
 *   ps       : pool set
 *   size     : اندازه‌ی درخواستی
 *   out_pool : اگه non-NULL، pool ای که انتخاب شده رو برمی‌گردونه
 *
 * Returns:
 *   PVOID در صورت موفقیت
 *   NULL در صورت شکست
 */
PVOID  WdnpPoolAlloc(WDNP_POOL_SET *ps, SIZE_T size, WDNP_POOL_TYPE *out_pool);

/*
 * آزادسازی بلوک.
 */
VOID   WdnpPoolFree(WDNP_POOL_SET *ps, PVOID ptr, WDNP_POOL_TYPE pool);

/*
 * آزادسازی خودکار — خودش تشخیص می‌ده که از pool اومده یا از heap.
 * امن‌ترین راه برای استفاده.
 */
VOID   WdnpPoolFreeAuto(WDNP_POOL_SET *ps, PVOID ptr);

/* ============================================================ */
/* Stats                                                         */
/* ============================================================ */

typedef struct {
    UINT32  SmallInUse;
    UINT32  SmallCapacity;
    UINT32  MediumInUse;
    UINT32  MediumCapacity;
    UINT32  LargeInUse;
    UINT32  LargeCapacity;
    UINT64  TotalAllocs;
    UINT64  TotalFrees;
    UINT64  TotalMisses;
    UINT64  TotalPeakSmall;
    UINT64  TotalPeakMedium;
    UINT64  TotalPeakLarge;
} WDNP_POOL_STATS;

VOID   WdnpPoolGetStats(WDNP_POOL_SET *ps, WDNP_POOL_STATS *out);
VOID   WdnpPoolResetStats(WDNP_POOL_SET *ps);

/*
 * Helper: بهترین pool برای یک اندازه.
 */
WDNP_POOL_TYPE WdnpPoolChoose(SIZE_T size);

/* JSON + tick */
char  *WdnpPoolStatsJson(WDNP_POOL_SET *ps);
VOID   WdnpPoolTick(WDNP_POOL_SET *ps, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_POOL_H */