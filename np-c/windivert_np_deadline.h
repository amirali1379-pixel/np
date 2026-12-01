/*
 * windivert_np_deadline.h
 *
 * ★ Deadline-Aware Scheduling ★
 *
 * مشکل:
 *   در صف فعلی (queue.c)، همه‌ی پکت‌ها یکسان دیده می‌شن.
 *   ولی در واقعیت، پکت‌های گیمینگ یک deadline سخت دارن
 *   (مثلاً input باید در <20ms برسه وگرنه بی‌فایده‌ست).
 *
 *   پکت‌هایی که deadline گذشته → دور انداختن بهتر از تأخیر بیشتره.
 *   پکت‌های نزدیک deadline → اولویت بالاتر.
 *
 * این ماژول:
 *   - برای هر flow یک deadline پیش‌فرض می‌ده (بر اساس tier)
 *   - با هر enqueue، deadline_absolute = now + deadline_ms
 *   - priority = f(remaining_time, importance)
 *   - در tick، پکت‌های expired رو علامت می‌زنه
 *   - خروجی برای core: PACING / DROP / NORMAL
 *
 * تفاوت با queue.c:
 *   queue.c: CoDel-style depth-based drop
 *   این: deadline-based priority + expiry
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_DEADLINE_H
#define __WINDIVERT_NP_DEADLINE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_DL_BUCKETS          4096u
#define WDNP_DL_PROBE_LIMIT      32u
#define WDNP_DL_MAX_PENDING      64u

/* ============================================================ */
/* Flow class                                                    */
/* ============================================================ */

typedef enum {
    WDNP_DL_CLASS_UNKNOWN  = 0,
    WDNP_DL_CLASS_BULK     = 1,   /* دانلود، آپلود فایل */
    WDNP_DL_CLASS_STREAM   = 2,   /* ویدیو، بکاپ */
    WDNP_DL_CLASS_VOICE    = 3,   /* VoIP، voice chat */
    WDNP_DL_CLASS_GAMING   = 4,   /* بازی عادی */
    WDNP_DL_CLASS_REALTIME = 5,   /* FPS/competitive — حساس‌ترین */
} WDNP_DL_CLASS;

/* ============================================================ */
/* Action                                                        */
/* ============================================================ */

typedef enum {
    WDNP_DL_ACTION_NORMAL    = 0,
    WDNP_DL_ACTION_EXPEDITE  = 1,   /* اولویت بالا */
    WDNP_DL_ACTION_EXPIRED   = 2,   /* deadline گذشته — بهتره drop بشه */
} WDNP_DL_ACTION;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    WDNP_DL_CLASS   Class;
    UINT16          DeadlineMs;         /* پیش‌فرض برای این flow */

    /* ★★ v2.0: فقط یک deadline در هر لحظه (بدون صف FIFO) */
    UINT64          CurrentDeadlineUs;    /* زمان مطلق انقضا */
    UINT32          CurrentImportance;    /* 0..100 */
    BOOL            HasPending;           /* آیا deadline فعال داریم */

    /* ---- آمار ---- */
    UINT64          TotalEnqueued;
    UINT64          TotalExpired;
    UINT64          TotalExpedited;
    UINT64          TotalNormal;
    UINT64          AvgQueueDelayUs;

    /* ---- dynamic deadline adjustment ---- */
    UINT16          DynamicDeadlineMs;  /* بر اساس load جاری */
    UINT64          LastAdjustMs;

    UINT64          LastSeenMs;
} WDNP_DL_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_DEADLINE {
    WDNP_CONFIG     *Cfg;

    WDNP_DL_FLOW     Flows[WDNP_DL_BUCKETS];
    UINT32           Count;

    /* ---- deadline پیش‌فرض per class ---- */
    UINT16           DeadlineBulkMs;
    UINT16           DeadlineStreamMs;
    UINT16           DeadlineVoiceMs;
    UINT16           DeadlineGamingMs;
    UINT16           DeadlineRealtimeMs;

    /* ---- آستانه‌ها ---- */
    UINT16           ExpireThresholdMs;    /* اگه remaining < این → EXPIRED */
    UINT16           ExpediteThresholdMs;  /* اگه remaining < این → EXPEDITE */

    /* ---- counters ---- */
    volatile LONG64  TotalEnqueued;
    volatile LONG64  TotalExpired;
    volatile LONG64  TotalExpedited;

    CRITICAL_SECTION Lock;
} WDNP_DEADLINE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpDeadlineInit(WDNP_DEADLINE *dl, WDNP_CONFIG *cfg);
VOID   WdnpDeadlineDestroy(WDNP_DEADLINE *dl);

/*
 * ثبت enqueue با importance مشخص.
 *   key        : flow key
 *   importance : 0..100 (بالاتر = مهم‌تر)
 *   tier_hint  : کلاس flow اگه معلومه (WDNP_DL_CLASS_*)
 */
VOID   WdnpDeadlineOnEnqueue(WDNP_DEADLINE *dl,
                              const WDNP_FLOW_KEY *key,
                              UINT32 importance,
                              WDNP_DL_CLASS tier_hint);

/*
 * تصمیم برای یک پکت.
 *   key        : flow key
 *   now_ms     : زمان
 *   out_remaining_ms : چقدر زمان باقیه (µs) — می‌تونه NULL باشه
 *
 * Returns: WDNP_DL_ACTION_*
 */
WDNP_DL_ACTION WdnpDeadlineEvaluate(WDNP_DEADLINE *dl,
                                     const WDNP_FLOW_KEY *key,
                                     UINT64 now_ms,
                                     UINT32 *out_remaining_us);

/*
 * ثبت dequeue (پکت فرستاده شد یا drop شد).
 *   key      : flow key
 *   expired  : TRUE اگه پکت منقضی بود
 */
VOID   WdnpDeadlineOnDequeue(WDNP_DEADLINE *dl,
                              const WDNP_FLOW_KEY *key,
                              BOOL expired);

/*
 * تنظیم دستی کلاس برای flow (وقتی adaptive یاد گرفت).
 */
VOID   WdnpDeadlineSetClass(WDNP_DEADLINE *dl,
                             const WDNP_FLOW_KEY *key,
                             WDNP_DL_CLASS cls);

WDNP_DL_CLASS WdnpDeadlineGetClass(WDNP_DEADLINE *dl,
                                    const WDNP_FLOW_KEY *key);

/* Cleanup */
VOID   WdnpDeadlineRemoveFlow(WDNP_DEADLINE *dl, const WDNP_FLOW_KEY *key);
UINT32 WdnpDeadlineCleanupStale(WDNP_DEADLINE *dl,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms);

/* JSON + tick */
char  *WdnpDeadlineStatsJson(WDNP_DEADLINE *dl);
VOID   WdnpDeadlineTick(WDNP_DEADLINE *dl, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_DEADLINE_H */