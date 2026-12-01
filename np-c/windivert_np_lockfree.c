/*
 * windivert_np_lockfree.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_lockfree.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* SList implementation                                          */
/* ============================================================ */

VOID WdnpSListInit(WDNP_SLIST *sl)
{
    if (!sl) return;
    WdnpZero(sl, sizeof(*sl));
}

/*
 * Push: LIFO با CAS.
 *   new->Next = old_head
 *   CAS(head, new)
 *   اگه موفق شد → done
 *   اگه نه → old_head رو دوباره بخون و تکرار
 */
VOID WdnpSListPush(WDNP_SLIST *sl, WDNP_LF_NODE *node)
{
    LONG64 old_head;
    LONG64 new_head;
    LONG64 fails = 0;

    if (!sl || !node) return;

    node->Magic = WDNP_LF_MAGIC;

    for (;;) {
        old_head = InterlockedCompareExchange64(&sl->Head, 0, 0);
        node->Next = (WDNP_LF_NODE *)(ULONG_PTR)old_head;
        new_head = (LONG64)(ULONG_PTR)node;

        if (InterlockedCompareExchange64(&sl->Head, new_head, old_head)
                == old_head) {
            InterlockedIncrement(&sl->Count);
            InterlockedIncrement64(&sl->TotalPushes);
            if (fails > 0) InterlockedIncrement64(&sl->TotalContention);
            return;
        }
        fails++;
        YieldProcessor();
    }
}

WDNP_LF_NODE *WdnpSListPop(WDNP_SLIST *sl)
{
    LONG64 old_head;
    LONG64 new_head;
    WDNP_LF_NODE *node;
    LONG64 fails = 0;

    if (!sl) return NULL;

    for (;;) {
        old_head = InterlockedCompareExchange64(&sl->Head, 0, 0);
        if (old_head == 0) return NULL;

        node = (WDNP_LF_NODE *)(ULONG_PTR)old_head;
        new_head = (LONG64)(ULONG_PTR)node->Next;

        if (InterlockedCompareExchange64(&sl->Head, new_head, old_head)
                == old_head) {
            InterlockedDecrement(&sl->Count);
            InterlockedIncrement64(&sl->TotalPops);
            if (fails > 0) InterlockedIncrement64(&sl->TotalContention);
            node->Next = NULL;
            return node;
        }
        fails++;
        YieldProcessor();
    }
}

UINT32 WdnpSListPopBatch(WDNP_SLIST *sl,
                          WDNP_LF_NODE **out,
                          UINT32 max_items)
{
    UINT32 n = 0;
    WDNP_LF_NODE *node;

    if (!sl || !out || max_items == 0) return 0;

    while (n < max_items) {
        node = WdnpSListPop(sl);
        if (!node) break;
        out[n++] = node;
    }
    return n;
}

UINT32 WdnpSListGetCount(WDNP_SLIST *sl)
{
    if (!sl) return 0;
    return (UINT32)InterlockedCompareExchange(&sl->Count, 0, 0);
}

/* ============================================================ */
/* Fixed-size freelist                                           */
/* ============================================================ */

BOOL WdnpFreeListInit(WDNP_FREELIST *fl, UINT32 capacity)
{
    UINT32 i;

    if (!fl) return FALSE;
    if (capacity == 0 || capacity > WDNP_FREELIST_MAX)
        capacity = WDNP_FREELIST_MAX;

    WdnpZero(fl, sizeof(*fl));
    fl->Capacity = capacity;

    WdnpSListInit(&fl->Free);
    WdnpSListInit(&fl->InUse);

    /* همه رو به Free push کن */
    for (i = 0; i < capacity; i++) {
        fl->Nodes[i].Next  = NULL;
        fl->Nodes[i].Magic = WDNP_LF_MAGIC;
        WdnpSListPush(&fl->Free, &fl->Nodes[i]);
    }

    WdxControlLogAt(CC_LOG_INFO,
        "LF freelist init: capacity=%u\n", (unsigned)capacity);
    return TRUE;
}

VOID WdnpFreeListDestroy(WDNP_FREELIST *fl)
{
    if (!fl) return;
    WdnpZero(fl, sizeof(*fl));
}

WDNP_LF_NODE *WdnpFreeListAlloc(WDNP_FREELIST *fl)
{
    WDNP_LF_NODE *node;

    if (!fl) return NULL;
    node = WdnpSListPop(&fl->Free);
    if (!node) return NULL;

    /* به InUse push کن */
    WdnpSListPush(&fl->InUse, node);
    return node;
}

VOID WdnpFreeListFree(WDNP_FREELIST *fl, WDNP_LF_NODE *node)
{
    /*
     * نکته: چون ما InUse رو یک SList هست، نمی‌تونیم
     * arbitrary node رو از وسط‌ش حذف کنیم.
     * برای الان فرض می‌کنیم caller خودش پیگیری می‌کنه.
     * فقط به Free push می‌کنیم.
     */
    if (!fl || !node) return;
    WdnpSListPush(&fl->Free, node);
}

UINT32 WdnpFreeListAvailable(WDNP_FREELIST *fl)
{
    if (!fl) return 0;
    return WdnpSListGetCount(&fl->Free);
}

UINT32 WdnpFreeListUsed(WDNP_FREELIST *fl)
{
    if (!fl) return 0;
    return fl->Capacity - WdnpFreeListAvailable(fl);
}