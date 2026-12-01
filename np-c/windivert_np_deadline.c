/*
 * windivert_np_deadline.c
 *
 * ★ Deadline-Aware Scheduling — implementation ★
 *
 * الگوریتم:
 *   1. هر flow یک کلاس داره (بر اساس tier_hint یا default)
 *   2. deadline_ms از کلاس گرفته می‌شه
 *   3. با هر enqueue: absolute_deadline_us = now_us + deadline_ms*1000
 *   4. در evaluate:
 *        remaining_us = absolute_deadline_us - now_us
 *        if remaining <= 0                          → EXPIRED
 *        else if remaining <= expire_threshold_ms   → EXPEDITE
 *        else                                       → NORMAL
 *   5. در tick، اگه flow پر بود و pressure داشت،
 *      deadline رو کمی کوتاه‌تر می‌کنه (dynamic)
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_deadline.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npdl_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static const char *npdl_class_name(WDNP_DL_CLASS c)
{
    switch (c) {
    case WDNP_DL_CLASS_BULK:     return "bulk";
    case WDNP_DL_CLASS_STREAM:   return "stream";
    case WDNP_DL_CLASS_VOICE:    return "voice";
    case WDNP_DL_CLASS_GAMING:   return "gaming";
    case WDNP_DL_CLASS_REALTIME: return "realtime";
    default:                     return "unknown";
    }
}

static UINT16 npdl_class_deadline(WDNP_DEADLINE *dl, WDNP_DL_CLASS c)
{
    switch (c) {
    case WDNP_DL_CLASS_REALTIME: return dl->DeadlineRealtimeMs;
    case WDNP_DL_CLASS_GAMING:   return dl->DeadlineGamingMs;
    case WDNP_DL_CLASS_VOICE:    return dl->DeadlineVoiceMs;
    case WDNP_DL_CLASS_STREAM:   return dl->DeadlineStreamMs;
    case WDNP_DL_CLASS_BULK:     return dl->DeadlineBulkMs;
    default:                     return dl->DeadlineGamingMs;
    }
}

static WDNP_DL_FLOW *npdl_find(WDNP_DEADLINE *dl,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_DL_BUCKETS - 1;
    UINT32 h    = npdl_hash(k, mask);
    UINT32 i;
    WDNP_DL_FLOW *free_slot = NULL;
    WDNP_DL_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_DL_PROBE_LIMIT; i++) {
        WDNP_DL_FLOW *f = &dl->Flows[(h + i) & mask];

        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        if (!lru) return NULL;
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (dl->Count > 0) dl->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse = TRUE;
    free_slot->Key   = *k;
    free_slot->Class = WDNP_DL_CLASS_UNKNOWN;
    free_slot->DeadlineMs = dl->DeadlineGamingMs;   /* default */
    free_slot->LastAdjustMs = WdnpNowMs();
    free_slot->LastSeenMs   = free_slot->LastAdjustMs;
    dl->Count++;
    return free_slot;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpDeadlineInit(WDNP_DEADLINE *dl, WDNP_CONFIG *cfg)
{
    if (!dl || !cfg) return FALSE;

    WdnpZero(dl, sizeof(*dl));
    dl->Cfg = cfg;

    if ((WDNP_DL_BUCKETS & (WDNP_DL_BUCKETS - 1)) != 0)
        return FALSE;

    /* ---- deadline پیش‌فرض per class ---- */
    dl->DeadlineBulkMs     = 1000;   /* فایل — اصلاً حساس نیست */
    dl->DeadlineStreamMs   = 200;    /* ویدیو */
    dl->DeadlineVoiceMs    = 60;     /* voice */
    dl->DeadlineGamingMs   = 40;     /* بازی معمولی */
    dl->DeadlineRealtimeMs = 20;     /* FPS/competitive */

    /* ---- آستانه‌ها ---- */
    dl->ExpireThresholdMs   = 2;     /* زیر 2ms → دیگه بی‌فایده */
    dl->ExpediteThresholdMs = 8;     /* زیر 8ms → expedite */

    InitializeCriticalSection(&dl->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "DL init: bulk=%ums stream=%ums voice=%ums gaming=%ums realtime=%ums "
        "expire=%ums expedite=%ums\n",
        (unsigned)dl->DeadlineBulkMs,
        (unsigned)dl->DeadlineStreamMs,
        (unsigned)dl->DeadlineVoiceMs,
        (unsigned)dl->DeadlineGamingMs,
        (unsigned)dl->DeadlineRealtimeMs,
        (unsigned)dl->ExpireThresholdMs,
        (unsigned)dl->ExpediteThresholdMs);

    return TRUE;
}

VOID WdnpDeadlineDestroy(WDNP_DEADLINE *dl)
{
    if (!dl) return;
    DeleteCriticalSection(&dl->Lock);
}

/* ============================================================ */
/* On Enqueue  (v2.0 — packet enters pipeline)                   */
/* ============================================================ */

VOID WdnpDeadlineOnEnqueue(WDNP_DEADLINE *dl,
                            const WDNP_FLOW_KEY *key,
                            UINT32 importance,
                            WDNP_DL_CLASS tier_hint)
{
    WDNP_DL_FLOW *f;
    UINT16 d_ms;

    if (!dl || !key) return;

    /* اگه caller کلاس نداده، پیش‌فرض gaming */
    if (tier_hint == WDNP_DL_CLASS_UNKNOWN)
        tier_hint = WDNP_DL_CLASS_GAMING;

    if (importance > 100) importance = 100;

    EnterCriticalSection(&dl->Lock);

    f = npdl_find(dl, key, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&dl->Lock);
        return;
    }

    /* اگه کلاس عوض شده، deadline پایه رو دوباره ست کن */
    if (f->Class != tier_hint) {
        f->Class      = tier_hint;
        f->DeadlineMs = npdl_class_deadline(dl, tier_hint);
    }

    d_ms = (f->DynamicDeadlineMs > 0) ? f->DynamicDeadlineMs : f->DeadlineMs;

    /* ★★ v2.0: پکت وارد pipeline شد — deadline مطلقش رو ثبت کن */
    f->HasPending        = TRUE;
    f->CurrentDeadlineUs = WdnpNowUs() + ((UINT64)d_ms * 1000ULL);
    f->CurrentImportance = importance;
    f->LastSeenMs        = WdnpNowMs();

    f->TotalEnqueued++;
    LeaveCriticalSection(&dl->Lock);

    InterlockedIncrement64(&dl->TotalEnqueued);
}

/* ============================================================ */
/* Evaluate  (v2.0 — single-packet pipeline)                     */
/* ============================================================ */

WDNP_DL_ACTION WdnpDeadlineEvaluate(WDNP_DEADLINE *dl,
                                     const WDNP_FLOW_KEY *key,
                                     UINT64 now_ms,
                                     UINT32 *out_remaining_us)
{
    WDNP_DL_FLOW *f;
    WDNP_DL_ACTION action = WDNP_DL_ACTION_NORMAL;
    UINT64 now_us;
    UINT64 remaining_us;
    UINT32 remaining_ms;

    if (out_remaining_us) *out_remaining_us = 0;
    if (!dl || !key) return WDNP_DL_ACTION_NORMAL;

    now_us = WdnpNowUs();

    EnterCriticalSection(&dl->Lock);

    f = npdl_find(dl, key, /*create=*/FALSE);
    if (!f || !f->HasPending) {
        LeaveCriticalSection(&dl->Lock);
        return WDNP_DL_ACTION_NORMAL;
    }

    /* ★★ v2.0: چک کن deadline پکت فعلی چقدر مونده */
    if (f->CurrentDeadlineUs <= now_us) {
        remaining_us = 0;
        action = WDNP_DL_ACTION_EXPIRED;
    } else {
        remaining_us = f->CurrentDeadlineUs - now_us;
        remaining_ms = (UINT32)(remaining_us / 1000ULL);

        if (remaining_ms <= dl->ExpireThresholdMs) {
            action = WDNP_DL_ACTION_EXPIRED;
        } else if (remaining_ms <= dl->ExpediteThresholdMs) {
            action = WDNP_DL_ACTION_EXPEDITE;
        } else {
            action = WDNP_DL_ACTION_NORMAL;
        }
    }

    if (out_remaining_us) *out_remaining_us = (UINT32)remaining_us;

    f->LastSeenMs = now_ms;

    LeaveCriticalSection(&dl->Lock);

    (VOID)now_ms;
    return action;
}

/* ============================================================ */
/* On Dequeue                                                    */
/* ============================================================ */

VOID WdnpDeadlineOnDequeue(WDNP_DEADLINE *dl,
                            const WDNP_FLOW_KEY *key,
                            BOOL expired)
{
    WDNP_DL_FLOW *f;
    UINT64 now_us;
    UINT64 queue_delay_us = 0;

    if (!dl || !key) return;

    now_us = WdnpNowUs();

    EnterCriticalSection(&dl->Lock);

    f = npdl_find(dl, key, /*create=*/FALSE);
    if (!f || !f->HasPending) {
        LeaveCriticalSection(&dl->Lock);
        return;
    }

    /* ★★ v2.0: تأخیر تقریبی = deadline - now + پنجره‌ی اصلی */
    {
        UINT16 d_ms = f->DynamicDeadlineMs > 0
                      ? f->DynamicDeadlineMs
                      : f->DeadlineMs;
        UINT64 origin_us = f->CurrentDeadlineUs - ((UINT64)d_ms * 1000ULL);

        if (now_us > origin_us) {
            queue_delay_us = now_us - origin_us;
        }
    }

    /* EWMA queue delay */
    if (f->AvgQueueDelayUs == 0) {
        f->AvgQueueDelayUs = queue_delay_us;
    } else {
        f->AvgQueueDelayUs = (f->AvgQueueDelayUs * 7 + queue_delay_us) / 8;
    }

    /* ★★ v2.0: پکت از pipeline خارج شد — پاک کن */
    f->HasPending = FALSE;

    if (expired) {
        f->TotalExpired++;
        InterlockedIncrement64(&dl->TotalExpired);
    }

    f->LastSeenMs = WdnpNowMs();

    LeaveCriticalSection(&dl->Lock);
}

/* ============================================================ */
/* Set/Get Class                                                 */
/* ============================================================ */

VOID WdnpDeadlineSetClass(WDNP_DEADLINE *dl,
                           const WDNP_FLOW_KEY *key,
                           WDNP_DL_CLASS cls)
{
    WDNP_DL_FLOW *f;

    if (!dl || !key) return;

    EnterCriticalSection(&dl->Lock);
    f = npdl_find(dl, key, /*create=*/TRUE);
    if (f) {
        f->Class      = cls;
        f->DeadlineMs = npdl_class_deadline(dl, cls);
        f->LastSeenMs = WdnpNowMs();
    }
    LeaveCriticalSection(&dl->Lock);
}

WDNP_DL_CLASS WdnpDeadlineGetClass(WDNP_DEADLINE *dl,
                                    const WDNP_FLOW_KEY *key)
{
    WDNP_DL_FLOW *f;
    WDNP_DL_CLASS c = WDNP_DL_CLASS_UNKNOWN;

    if (!dl || !key) return c;

    EnterCriticalSection(&dl->Lock);
    f = npdl_find(dl, key, /*create=*/FALSE);
    if (f) c = f->Class;
    LeaveCriticalSection(&dl->Lock);
    return c;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpDeadlineRemoveFlow(WDNP_DEADLINE *dl, const WDNP_FLOW_KEY *key)
{
    WDNP_DL_FLOW *f;

    if (!dl || !key) return;

    EnterCriticalSection(&dl->Lock);
    f = npdl_find(dl, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (dl->Count > 0) dl->Count--;
    }
    LeaveCriticalSection(&dl->Lock);
}

UINT32 WdnpDeadlineCleanupStale(WDNP_DEADLINE *dl,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!dl) return 0;

    EnterCriticalSection(&dl->Lock);
    for (i = 0; i < WDNP_DL_BUCKETS; i++) {
        WDNP_DL_FLOW *f = &dl->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (dl->Count > 0) dl->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&dl->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpDeadlineStatsJson(WDNP_DEADLINE *dl)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;

    if (!dl) return NULL;

    EnterCriticalSection(&dl->Lock);
    flows = dl->Count;
    LeaveCriticalSection(&dl->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"total_enqueued\":%lld,"
        "\"total_expired\":%lld,"
        "\"total_expedited\":%lld,"
        "\"deadlines_ms\":{"
          "\"bulk\":%u,"
          "\"stream\":%u,"
          "\"voice\":%u,"
          "\"gaming\":%u,"
          "\"realtime\":%u"
        "},"
        "\"expire_threshold_ms\":%u,"
        "\"expedite_threshold_ms\":%u"
        "}",
        (unsigned)flows,
        (long long)InterlockedCompareExchange64(&dl->TotalEnqueued, 0, 0),
        (long long)InterlockedCompareExchange64(&dl->TotalExpired, 0, 0),
        (long long)InterlockedCompareExchange64(&dl->TotalExpedited, 0, 0),
        (unsigned)dl->DeadlineBulkMs,
        (unsigned)dl->DeadlineStreamMs,
        (unsigned)dl->DeadlineVoiceMs,
        (unsigned)dl->DeadlineGamingMs,
        (unsigned)dl->DeadlineRealtimeMs,
        (unsigned)dl->ExpireThresholdMs,
        (unsigned)dl->ExpediteThresholdMs);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpDeadlineTick(WDNP_DEADLINE *dl, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 flows;
    UINT64 total_expired;

    if (!dl) return;

    /* dynamic deadline adjustment بر اساس فشار */
    EnterCriticalSection(&dl->Lock);
    for (i = 0; i < WDNP_DL_BUCKETS; i++) {
        WDNP_DL_FLOW *f = &dl->Flows[i];
        if (!f->InUse) continue;

        /* ★★ v2.0: هیچ صفی نداریم — چک فشار بر اساس تأخیر میانگین */
        if (f->HasPending && f->AvgQueueDelayUs > 20000ULL) {
            if ((now_ms - f->LastAdjustMs) > 2000ULL) {
                UINT16 cur = f->DynamicDeadlineMs > 0
                             ? f->DynamicDeadlineMs
                             : f->DeadlineMs;
                UINT16 new_d = (UINT16)((cur * 8) / 10);   /* -20% */
                UINT16 min_d = 5;
                if (new_d < min_d) new_d = min_d;
                f->DynamicDeadlineMs = new_d;
                f->LastAdjustMs = now_ms;
            }
        } else if (f->AvgQueueDelayUs < 5000ULL) {
            /* صف خلوت — برگرد به deadline عادی */
            if (f->DynamicDeadlineMs > 0 &&
                (now_ms - f->LastAdjustMs) > 5000ULL) {
                f->DynamicDeadlineMs = 0;
                f->LastAdjustMs = now_ms;
            }
        }
    }
    flows = dl->Count;
    total_expired = (UINT64)InterlockedCompareExchange64(&dl->TotalExpired, 0, 0);
    LeaveCriticalSection(&dl->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 15000ULL)
        return;
    last_log_ms = now_ms;

    if (flows > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "DL tick: flows=%u enqueued=%lld expired=%lld expedited=%lld\n",
            (unsigned)flows,
            (long long)InterlockedCompareExchange64(&dl->TotalEnqueued, 0, 0),
            (long long)total_expired,
            (long long)InterlockedCompareExchange64(&dl->TotalExpedited, 0, 0));
    }
}