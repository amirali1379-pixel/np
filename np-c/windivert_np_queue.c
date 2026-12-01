/*
 * windivert_np_queue.c
 *
 * Simple CoDel-inspired drop/mark.
 *
 * Since we don't actually buffer packets (we only inspect in-place),
 * we track enqueue/dequeue events and decide per-packet:
 *   - if depth > target * 2 → DROP
 *   - if depth > target     → MARK CE (if UseEcnMarking)
 *   - else                  → OK
 *
 * "Depth" here is the number of packets enqueued but not yet dequeued.
 * Caller must call WdnpQueueDequeue on the send success path.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_queue.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Internal                                                      */
/* ============================================================ */


static UINT32 npq_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_QUEUE_FLOW *npq_find(WDNP_QUEUE *q,
                                  const WDNP_FLOW_KEY *k,
                                  BOOL create)
{
    UINT32 mask = WDNP_QUEUE_BUCKETS - 1;
    UINT32 h    = npq_hash(k, mask);
    UINT32 i;
    WDNP_QUEUE_FLOW *free_slot = NULL;

    for (i = 0; i < WDNP_QUEUE_PROBE_LIMIT; i++) {
        WDNP_QUEUE_FLOW *f = &q->Entries[(h + i) & mask];
        if (f->InUse && WdnpKeyEqual(&f->Key, k)) return f;
        if (!f->InUse && !free_slot) free_slot = f;
    }

    if (create && free_slot) {
        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse      = TRUE;
        free_slot->Key        = *k;
        free_slot->LastSeenMs = WdnpNowMs();
        q->Count++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpQueueInit(WDNP_QUEUE *q, WDNP_CONFIG *cfg)
{
    if (!q || !cfg) return FALSE;
    WdnpZero(q, sizeof(*q));
    q->Cfg = cfg;
    if ((WDNP_QUEUE_BUCKETS & (WDNP_QUEUE_BUCKETS - 1)) != 0) return FALSE;

    /* ★★ Adaptive depth initial */
    q->GlobalDepthLimit = q->Cfg->Queue.MaxQueueDepthPkts
                          ? q->Cfg->Queue.MaxQueueDepthPkts : 64;
    q->GlobalDepthMin   = q->Cfg->Queue.MinQueueDepthPkts
                          ? q->Cfg->Queue.MinQueueDepthPkts : 8;
    q->GlobalDepthMax   = q->Cfg->Queue.MaxQueueDepthPkts
                          ? q->Cfg->Queue.MaxQueueDepthPkts : 64;

    InitializeCriticalSection(&q->Lock);
    return TRUE;
}

VOID WdnpQueueDestroy(WDNP_QUEUE *q)
{
    if (!q) return;
    DeleteCriticalSection(&q->Lock);
}
/* ============================================================ */
/* Enqueue / Dequeue                                             */
/* ============================================================ */

WDNP_QUEUE_ACTION WdnpQueueEnqueue(WDNP_QUEUE *q,
                                    const WDNP_FLOW_KEY *k,
                                    UINT16 target_ms,
                                    UINT64 now_ms)
{
    WDNP_QUEUE_FLOW *f;
    WDNP_QUEUE_ACTION action = WDNP_QUEUE_OK;
    UINT16 target;
    UINT32 depth_limit;

    if (!q || !k) return WDNP_QUEUE_OK;
    if (!q->Cfg->Queue.Enabled) return WDNP_QUEUE_OK;

    target = target_ms ? target_ms : WdnpQueueGetTargetMs(q);
    /* ★★ از Global depth limit به‌جای config ثابت */
    depth_limit = q->GlobalDepthLimit;
    if (depth_limit == 0) {
        depth_limit = q->Cfg->Queue.MaxQueueDepthPkts
                      ? q->Cfg->Queue.MaxQueueDepthPkts : 64;
    }

    EnterCriticalSection(&q->Lock);

    f = npq_find(q, k, TRUE);
    if (!f) { LeaveCriticalSection(&q->Lock); return WDNP_QUEUE_OK; }

    f->DepthPkts++;
    f->EnqueuedPkts++;
    f->LastSeenMs = now_ms;

    /* ★★ اگه DynamicDepthLimit داریم، از اون استفاده کن */
    if (f->DynamicDepthLimit > 0) {
        depth_limit = f->DynamicDepthLimit;
    }

    if (f->DepthPkts > f->PeakDepthPkts) {
        f->PeakDepthPkts = f->DepthPkts;
    }

    InterlockedIncrement64(&q->TotalEnqueued);

    /* --- Decision --- */
    if (f->DepthPkts > depth_limit) {
        action = WDNP_QUEUE_DROP;
        f->DroppedPkts++;
        InterlockedIncrement64(&q->TotalDropped);
    } else if (q->Cfg->Queue.UseEcnMarking && target > 0 &&
               f->DepthPkts > target) {
        action = WDNP_QUEUE_MARK_CE;
        f->MarkedPkts++;
        InterlockedIncrement64(&q->TotalMarked);
    }

    LeaveCriticalSection(&q->Lock);
    return action;
}

VOID WdnpQueueDequeue(WDNP_QUEUE *q, const WDNP_FLOW_KEY *k)
{
    WDNP_QUEUE_FLOW *f;

    if (!q || !k) return;
    if (!q->Cfg->Queue.Enabled) return;

    EnterCriticalSection(&q->Lock);
    f = npq_find(q, k, FALSE);
    if (f) {
        if (f->DepthPkts > 0) f->DepthPkts--;
        f->DequeuedPkts++;
    }
    LeaveCriticalSection(&q->Lock);
}

UINT16 WdnpQueueGetTargetMs(WDNP_QUEUE *q)
{
    if (!q) return 5;
    return (UINT16)(q->Cfg->Queue.TargetDelayMs ? q->Cfg->Queue.TargetDelayMs : 5);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpQueueRemoveFlow(WDNP_QUEUE *q, const WDNP_FLOW_KEY *k)
{
    WDNP_QUEUE_FLOW *f;
    if (!q || !k) return;
    EnterCriticalSection(&q->Lock);
    f = npq_find(q, k, FALSE);
    if (f) { f->InUse = FALSE; if (q->Count > 0) q->Count--; }
    LeaveCriticalSection(&q->Lock);
}

UINT32 WdnpQueueCleanupStale(WDNP_QUEUE *q, UINT64 now_ms, UINT64 idle_ms)
{
    UINT32 i, removed = 0;
    if (!q) return 0;
    EnterCriticalSection(&q->Lock);
    for (i = 0; i < WDNP_QUEUE_BUCKETS; i++) {
        WDNP_QUEUE_FLOW *f = &q->Entries[i];
        if (!f->InUse) continue;
        if ((now_ms - f->LastSeenMs) > idle_ms) {
            f->InUse = FALSE;
            if (q->Count > 0) q->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&q->Lock);
    return removed;
}


/* ============================================================ */
/* ★★ Adaptive Queue Depth                                       */
/* ============================================================ */

VOID WdnpQueueUpdateAdaptiveDepth(WDNP_QUEUE *q,
                                   UINT8 congestion_level,
                                   UINT32 avg_rtt_us,
                                   UINT32 loss_pct100,
                                   UINT64 now_ms)
{
    UINT32 new_limit;
    UINT32 depth_min, depth_max;
    UINT32 old_limit;

    if (!q) return;
    if (!q->Cfg->Queue.Enabled) return;

    /* فرکانس: هر 1 ثانیه حداکثر */
    if (q->Count > 0) {
        /* چک می‌کنیم قبلاً چقدر طول کشیده */
    }

    depth_min = q->GlobalDepthMin;
    depth_max = q->GlobalDepthMax;
    old_limit = q->GlobalDepthLimit;

    /* ★★ محاسبه‌ی limit جدید */
    /* پایه: بین min و max بر اساس congestion */
    {
        UINT32 range = (depth_max > depth_min) ? (depth_max - depth_min) : 0;
        UINT32 congestion_factor;

        if (congestion_level > 100) congestion_level = 100;
        /* congestion بالا → depth پایین */
        congestion_factor = 100 - congestion_level;

        new_limit = depth_min + (range * congestion_factor) / 100;
    }

    /* ★★ penalty برای RTT بالا */
    if (avg_rtt_us > 0) {
        /* RTT > 200ms → depth رو کم کن */
        if (avg_rtt_us > 200000) {
            new_limit = (new_limit * 6) / 10;   /* -40% */
        } else if (avg_rtt_us > 100000) {
            new_limit = (new_limit * 8) / 10;   /* -20% */
        }
    }

    /* ★★ penalty برای loss بالا */
    if (loss_pct100 > 0) {
        /* loss > 5% → depth رو کم کن */
        if (loss_pct100 > 500) {
            new_limit = (new_limit * 6) / 10;
        } else if (loss_pct100 > 100) {
            new_limit = (new_limit * 8) / 10;
        }
    }

    /* clamp */
    if (new_limit < depth_min) new_limit = depth_min;
    if (new_limit > depth_max) new_limit = depth_max;

    /* ★★ هموارسازی — تغییر تدریجی */
    if (old_limit > 0) {
        /* EWMA با alpha=0.3 */
        new_limit = (old_limit * 7 + new_limit * 3) / 10;
    }

    /* ★★ commit */
    if (new_limit != old_limit) {
        EnterCriticalSection(&q->Lock);
        q->GlobalDepthLimit = new_limit;
        InterlockedIncrement64(&q->TotalDepthAdjusts);
        LeaveCriticalSection(&q->Lock);

        WdxControlLogAt(CC_LOG_TRACE,
            "Q adaptive depth: %u → %u (congestion=%u rtt=%u loss=%u.%02u%%)\n",
            (unsigned)old_limit,
            (unsigned)new_limit,
            (unsigned)congestion_level,
            (unsigned)avg_rtt_us,
            (unsigned)(loss_pct100 / 100),
            (unsigned)(loss_pct100 % 100));
    }

    (VOID)now_ms;
}

UINT32 WdnpQueueGetCurrentDepthLimit(WDNP_QUEUE *q)
{
    UINT32 v;
    if (!q) return 64;
    EnterCriticalSection(&q->Lock);
    v = q->GlobalDepthLimit;
    LeaveCriticalSection(&q->Lock);
    return v;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpQueueStatsJson(WDNP_QUEUE *q)
{
    char *buf;
    SIZE_T cap = 512;
    int n;

    if (!q) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&q->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"algorithm\":\"%s\","
        "\"target_ms\":%u,"
        "\"depth_limit\":%u,"
        "\"depth_min\":%u,"
        "\"depth_max\":%u,"
        "\"depth_adjusts\":%lld,"
        "\"flows_tracked\":%u,"
        "\"total_enqueued\":%lld,"
        "\"total_dropped\":%lld,"
        "\"total_marked\":%lld"
        "}",
        q->Cfg->Queue.Enabled ? "true" : "false",
        q->Cfg->Queue.Algorithm[0] ? q->Cfg->Queue.Algorithm : "codel",
        (unsigned)WdnpQueueGetTargetMs(q),
        (unsigned)q->GlobalDepthLimit,
        (unsigned)q->GlobalDepthMin,
        (unsigned)q->GlobalDepthMax,
        (long long)InterlockedCompareExchange64(&q->TotalDepthAdjusts, 0, 0),
        (unsigned)q->Count,
        (long long)InterlockedCompareExchange64(&q->TotalEnqueued, 0, 0),
        (long long)InterlockedCompareExchange64(&q->TotalDropped, 0, 0),
        (long long)InterlockedCompareExchange64(&q->TotalMarked, 0, 0));
    LeaveCriticalSection(&q->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}