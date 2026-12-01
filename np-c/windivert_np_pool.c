/*
 * windivert_np_pool.c
 *
 * ★ Memory Pool Allocator — implementation ★
 *
 * نکات:
 *   - تمام حافظه در init تخصیص داده می‌شه (VirtualAlloc)
 *   - free-list با InterlockedCompareExchangePointer کار می‌کنه
 *   - هر بلوک header با magic number داره
 *   - در free، magic چک می‌شه
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_pool.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static SIZE_T nppool_block_total_size(SIZE_T payload_size)
{
    SIZE_T aligned = (payload_size + 15u) & ~((SIZE_T)15u);
    return aligned + sizeof(WDNP_POOL_BLOCK);
}

static PVOID nppool_payload_of(WDNP_POOL_BLOCK *b)
{
    return (PVOID)((UINT8 *)b + sizeof(WDNP_POOL_BLOCK));
}

static WDNP_POOL_BLOCK *nppool_block_of(PVOID payload)
{
    return (WDNP_POOL_BLOCK *)((UINT8 *)payload - sizeof(WDNP_POOL_BLOCK));
}

/* ============================================================ */
/* Single pool init                                              */
/* ============================================================ */

static BOOL nppool_init_one(WDNP_POOL *p, SIZE_T payload_size, UINT32 count)
{
    SIZE_T total_block = nppool_block_total_size(payload_size);
    SIZE_T total_mem = total_block * count;
    UINT32 i;

    WdnpZero(p, sizeof(*p));
    p->BlockSize = payload_size;
    p->Capacity  = count;

    p->RawMemory = VirtualAlloc(NULL, total_mem,
                                 MEM_COMMIT | MEM_RESERVE,
                                 PAGE_READWRITE);
    if (!p->RawMemory) {
        WdxControlLogAt(CC_LOG_ERROR,
            "POOL: VirtualAlloc failed block=%u count=%u size=%llu\n",
            (unsigned)payload_size, (unsigned)count,
            (unsigned long long)total_mem);
        return FALSE;
    }

    p->FreeHead = NULL;
    for (i = 0; i < count; i++) {
        UINT8 *base = (UINT8 *)p->RawMemory + (i * total_block);
        WDNP_POOL_BLOCK *b = (WDNP_POOL_BLOCK *)base;
        b->PoolId = 0;
        b->Magic  = WDNP_POOL_MAGIC;
        b->Next   = p->FreeHead;
        p->FreeHead = b;
    }

    return TRUE;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpPoolInit(WDNP_POOL_SET *ps)
{
    if (!ps) return FALSE;

    WdnpZero(ps, sizeof(*ps));
    InitializeCriticalSection(&ps->Lock);

    if (!nppool_init_one(&ps->Pools[WDNP_POOL_SMALL],
                          WDNP_POOL_SMALL_SIZE, WDNP_POOL_SMALL_COUNT)) {
        DeleteCriticalSection(&ps->Lock);
        return FALSE;
    }
    if (!nppool_init_one(&ps->Pools[WDNP_POOL_MEDIUM],
                          WDNP_POOL_MED_SIZE, WDNP_POOL_MED_COUNT)) {
        VirtualFree(ps->Pools[WDNP_POOL_SMALL].RawMemory, 0, MEM_RELEASE);
        DeleteCriticalSection(&ps->Lock);
        return FALSE;
    }
    if (!nppool_init_one(&ps->Pools[WDNP_POOL_LARGE],
                          WDNP_POOL_LARGE_SIZE, WDNP_POOL_LARGE_COUNT)) {
        VirtualFree(ps->Pools[WDNP_POOL_SMALL].RawMemory, 0, MEM_RELEASE);
        VirtualFree(ps->Pools[WDNP_POOL_MEDIUM].RawMemory, 0, MEM_RELEASE);
        DeleteCriticalSection(&ps->Lock);
        return FALSE;
    }

    ps->Initialized = TRUE;

    WdxControlLogAt(CC_LOG_INFO,
        "POOL init: small=%u x %uB, medium=%u x %uB, large=%u x %uB\n",
        (unsigned)WDNP_POOL_SMALL_COUNT, (unsigned)WDNP_POOL_SMALL_SIZE,
        (unsigned)WDNP_POOL_MED_COUNT,   (unsigned)WDNP_POOL_MED_SIZE,
        (unsigned)WDNP_POOL_LARGE_COUNT, (unsigned)WDNP_POOL_LARGE_SIZE);

    return TRUE;
}

VOID WdnpPoolDestroy(WDNP_POOL_SET *ps)
{
    UINT32 i;

    if (!ps || !ps->Initialized) return;

    for (i = 0; i < WDNP_POOL_COUNT; i++) {
        if (ps->Pools[i].RawMemory) {
            VirtualFree(ps->Pools[i].RawMemory, 0, MEM_RELEASE);
            ps->Pools[i].RawMemory = NULL;
        }
    }

    DeleteCriticalSection(&ps->Lock);
    ps->Initialized = FALSE;
}

/* ============================================================ */
/* Choose pool                                                   */
/* ============================================================ */

WDNP_POOL_TYPE WdnpPoolChoose(SIZE_T size)
{
    if (size <= WDNP_POOL_SMALL_SIZE) return WDNP_POOL_SMALL;
    if (size <= WDNP_POOL_MED_SIZE)   return WDNP_POOL_MEDIUM;
    return WDNP_POOL_LARGE;
}

/* ============================================================ */
/* Alloc                                                         */
/* ============================================================ */

PVOID WdnpPoolAlloc(WDNP_POOL_SET *ps, SIZE_T size, WDNP_POOL_TYPE *out_pool)
{
    WDNP_POOL_TYPE type;
    WDNP_POOL *pool;
    WDNP_POOL_BLOCK *head;
    WDNP_POOL_BLOCK *next;
    LONG in_use;

    if (!ps || !ps->Initialized) return NULL;
    if (size == 0) return NULL;

    if (size > WDNP_POOL_LARGE_SIZE) {
        /* fallback به HeapAlloc برای اندازه‌های خیلی بزرگ */
        if (out_pool) *out_pool = (WDNP_POOL_TYPE)0xFFFFFFFFu;
        return HeapAlloc(GetProcessHeap(), 0, size);
    }

    type = WdnpPoolChoose(size);
    pool = &ps->Pools[type];

    /* lock-free pop */
    for (;;) {
        head = pool->FreeHead;
        if (!head) {
            InterlockedIncrement64(&pool->TotalMisses);
            return NULL;
        }
        next = head->Next;
        if (InterlockedCompareExchangePointer((PVOID volatile *)&pool->FreeHead,
                                                next, head) == head) {
            break;
        }
    }

    head->Next   = NULL;
    head->PoolId = (UINT32)type;
    head->Magic  = WDNP_POOL_MAGIC;

    in_use = InterlockedIncrement(&pool->InUse);
    InterlockedIncrement64(&pool->TotalAllocs);

    /* peak tracking */
    {
        LONG64 peak = InterlockedCompareExchange64(&pool->TotalPeakInUse, 0, 0);
        if ((LONG64)in_use > peak) {
            InterlockedExchange64(&pool->TotalPeakInUse, (LONG64)in_use);
        }
    }

    if (out_pool) *out_pool = type;

    return nppool_payload_of(head);
}

/* ============================================================ */
/* Free                                                          */
/* ============================================================ */

VOID WdnpPoolFree(WDNP_POOL_SET *ps, PVOID ptr, WDNP_POOL_TYPE pool_type)
{
    WDNP_POOL_BLOCK *b;
    WDNP_POOL *pool;

    if (!ps || !ptr) return;

    /* اگه از HeapAlloc اومده (بزرگ‌تر از LARGE) */
    if ((UINT32)pool_type == 0xFFFFFFFFu || pool_type >= WDNP_POOL_COUNT) {
        HeapFree(GetProcessHeap(), 0, ptr);
        return;
    }

    b = nppool_block_of(ptr);

    if (b->Magic != WDNP_POOL_MAGIC) {
        WdxControlLogAt(CC_LOG_ERROR,
            "POOL: bad magic on free ptr=%p magic=0x%x\n",
            ptr, (unsigned)b->Magic);
        return;
    }

    /* تشخیص pool اگه اشتباه داده شده */
    if (b->PoolId != (UINT32)pool_type) {
        pool_type = (WDNP_POOL_TYPE)b->PoolId;
        if (pool_type >= WDNP_POOL_COUNT) {
            WdxControlLogAt(CC_LOG_ERROR,
                "POOL: invalid pool id %u for ptr=%p\n",
                (unsigned)b->PoolId, ptr);
            return;
        }
    }

    pool = &ps->Pools[pool_type];

    /* lock-free push */
    for (;;) {
        WDNP_POOL_BLOCK *old_head = pool->FreeHead;
        b->Next = old_head;
        if (InterlockedCompareExchangePointer((PVOID volatile *)&pool->FreeHead,
                                                b, old_head) == old_head) {
            break;
        }
    }

    InterlockedDecrement(&pool->InUse);
    InterlockedIncrement64(&pool->TotalFrees);
}

VOID WdnpPoolFreeAuto(WDNP_POOL_SET *ps, PVOID ptr)
{
    WDNP_POOL_BLOCK *b;
    WDNP_POOL *pool;
    WDNP_POOL_TYPE pool_type;

    if (!ps || !ptr) return;

    b = nppool_block_of(ptr);

    /* اگه magic match نکرد → از heap اومده */
    if (b->Magic != WDNP_POOL_MAGIC ||
        b->PoolId >= WDNP_POOL_COUNT) {
        HeapFree(GetProcessHeap(), 0, ptr);
        return;
    }

    pool_type = (WDNP_POOL_TYPE)b->PoolId;
    pool = &ps->Pools[pool_type];

    for (;;) {
        WDNP_POOL_BLOCK *old_head = pool->FreeHead;
        b->Next = old_head;
        if (InterlockedCompareExchangePointer((PVOID volatile *)&pool->FreeHead,
                                                b, old_head) == old_head) {
            break;
        }
    }

    InterlockedDecrement(&pool->InUse);
    InterlockedIncrement64(&pool->TotalFrees);
}


/* ============================================================ */
/* Stats                                                         */
/* ============================================================ */

VOID WdnpPoolGetStats(WDNP_POOL_SET *ps, WDNP_POOL_STATS *out)
{
    if (!ps || !out) return;

    WdnpZero(out, sizeof(*out));

    out->SmallInUse    = (UINT32)InterlockedCompareExchange(&ps->Pools[WDNP_POOL_SMALL].InUse, 0, 0);
    out->SmallCapacity = ps->Pools[WDNP_POOL_SMALL].Capacity;
    out->MediumInUse   = (UINT32)InterlockedCompareExchange(&ps->Pools[WDNP_POOL_MEDIUM].InUse, 0, 0);
    out->MediumCapacity= ps->Pools[WDNP_POOL_MEDIUM].Capacity;
    out->LargeInUse    = (UINT32)InterlockedCompareExchange(&ps->Pools[WDNP_POOL_LARGE].InUse, 0, 0);
    out->LargeCapacity = ps->Pools[WDNP_POOL_LARGE].Capacity;

    out->TotalAllocs =
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_SMALL].TotalAllocs, 0, 0) +
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_MEDIUM].TotalAllocs, 0, 0) +
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_LARGE].TotalAllocs, 0, 0);

    out->TotalFrees =
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_SMALL].TotalFrees, 0, 0) +
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_MEDIUM].TotalFrees, 0, 0) +
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_LARGE].TotalFrees, 0, 0);

    out->TotalMisses =
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_SMALL].TotalMisses, 0, 0) +
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_MEDIUM].TotalMisses, 0, 0) +
        (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_LARGE].TotalMisses, 0, 0);

    out->TotalPeakSmall  = (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_SMALL].TotalPeakInUse, 0, 0);
    out->TotalPeakMedium = (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_MEDIUM].TotalPeakInUse, 0, 0);
    out->TotalPeakLarge  = (UINT64)InterlockedCompareExchange64(&ps->Pools[WDNP_POOL_LARGE].TotalPeakInUse, 0, 0);
}

VOID WdnpPoolResetStats(WDNP_POOL_SET *ps)
{
    UINT32 i;

    if (!ps) return;

    for (i = 0; i < WDNP_POOL_COUNT; i++) {
        InterlockedExchange64(&ps->Pools[i].TotalAllocs, 0);
        InterlockedExchange64(&ps->Pools[i].TotalFrees, 0);
        InterlockedExchange64(&ps->Pools[i].TotalMisses, 0);
        InterlockedExchange64(&ps->Pools[i].TotalPeakInUse, 0);
    }
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpPoolStatsJson(WDNP_POOL_SET *ps)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    WDNP_POOL_STATS st;

    if (!ps) return NULL;

    WdnpPoolGetStats(ps, &st);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"initialized\":%s,"
        "\"small\":{\"in_use\":%u,\"capacity\":%u,\"peak\":%llu},"
        "\"medium\":{\"in_use\":%u,\"capacity\":%u,\"peak\":%llu},"
        "\"large\":{\"in_use\":%u,\"capacity\":%u,\"peak\":%llu},"
        "\"total_allocs\":%llu,"
        "\"total_frees\":%llu,"
        "\"total_misses\":%llu"
        "}",
        ps->Initialized ? "true" : "false",
        (unsigned)st.SmallInUse, (unsigned)st.SmallCapacity,
        (unsigned long long)st.TotalPeakSmall,
        (unsigned)st.MediumInUse, (unsigned)st.MediumCapacity,
        (unsigned long long)st.TotalPeakMedium,
        (unsigned)st.LargeInUse, (unsigned)st.LargeCapacity,
        (unsigned long long)st.TotalPeakLarge,
        (unsigned long long)st.TotalAllocs,
        (unsigned long long)st.TotalFrees,
        (unsigned long long)st.TotalMisses);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpPoolTick(WDNP_POOL_SET *ps, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    WDNP_POOL_STATS st;

    if (!ps || !ps->Initialized) return;

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL)
        return;
    last_log_ms = now_ms;

    WdnpPoolGetStats(ps, &st);

    if (st.SmallInUse > 0 || st.MediumInUse > 0 || st.LargeInUse > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "POOL tick: S=%u/%u M=%u/%u L=%u/%u "
            "allocs=%llu frees=%llu misses=%llu\n",
            (unsigned)st.SmallInUse, (unsigned)st.SmallCapacity,
            (unsigned)st.MediumInUse, (unsigned)st.MediumCapacity,
            (unsigned)st.LargeInUse, (unsigned)st.LargeCapacity,
            (unsigned long long)st.TotalAllocs,
            (unsigned long long)st.TotalFrees,
            (unsigned long long)st.TotalMisses);
    }
}