/*
 * windivert_np_cake_cobalt.c
 *
 * COBALT AQM — CAKE's hybrid CoDel + BLUE implementation
 *
 * ★ این قلب CAKE است. بدون COBALT، CAKE فقط یه shaper ساده‌ست.
 *
 * COBALT ترکیبیه از دو الگوریتم:
 *
 *   1. CoDel (Controlled Delay, RFC 8289)
 *      - sojourn time = مدت اقامت پکت در صف
 *      - اگه sojourn > target برای مدت interval → وارد dropping state شو
 *      - در dropping state: هر N پکت یکی drop می‌شه (N = countdown)
 *      - وقتی sojourn < target برای interval → از dropping state خارج شو
 *      - countdown به‌صورت log کاهش پیدا می‌کنه (شروع از 1)
 *
 *   2. BLUE
 *      - queue occupancy رو نگاه می‌کنه (نه sojourn)
 *      - اگه صف پر موند → drop probability (p) رو بالا ببر
 *      - اگه صف خالی شد → p رو پایین ببر
 *      - هر BLUE_TIMER_MS آپدیت می‌شه
 *      - max probability = BLUE_MAX_PROB
 *
 *   ترکیب (COBALT):
 *      - هر کدوم از دو سیگنال (CoDel sojourn یا BLUE prob) می‌تونه drop کنه
 *      - BLUE سریع‌تر واکنش نشون می‌ده به congestion پایدار
 *      - CoDel از drop‌های ناخواسته در spike‌های موقتی جلوگیری می‌کنه
 *      - ECN-capable: اگه پکت ECN-capable باشه، mark می‌کنه (drop نمی‌کنه)
 *
 * منبع:
 *   - Linux sch_cake.c (cobalt_*)
 *   - RFC 8289 (CoDel)
 *   - BLUE: "BLUE: A New Class of Active Queue Management Algorithms" (Wu et al.)
 *
 * Copyright (c) 2024-2025
 * SPDX-License-Identifier: MIT
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include "../include/np/windivert_np_cake_arithmetic.h"

#include "windivert_np_cake.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* SECTION 1: Helpers                                            */
/* ============================================================ */

/*
 * rand31 — یک PRNG ساده (integer-only) که برای log-decay countdown لازمه.
 * از الگوریتم "integer version of Park-Miller" استفاده می‌کنه.
 * محدوده: 1..INT32_MAX - 1
 */
static UINT32 cobalt_rand31(UINT32 *state)
{
    UINT32 v = *state;
    /* Park-Miller: state = state * 16807 % 2147483647 */
    UINT64 prod = (UINT64)v * 16807ULL;
    v = (UINT32)(prod % 2147483647ULL);
    if (v == 0) v = 1;
    *state = v;
    return v;
}

/*
 * next_rnd — timeout بعدی برای drop در حالت dropping.
 * معادل Linux: next_drop_time = now + (interval / count) با log-decay.
 *
 * روش: ابتدا مقدار interval/count رو محاسبه می‌کنیم، بعد با یک random
 * بین (0..1) ضرب می‌کنیم تا تصادفی‌سازی بشه (جلوگیری از synchronization).
 */
static UINT64 cobalt_next_drop_offset(UINT32 count, UINT32 interval_ms,
                                        UINT32 *rng_state)
{
    UINT64 base;
    UINT32 r;

    if (count == 0) count = 1;

    /* اگه count بزرگ شد، توقف log-decay */
    if (count > 0x40000000U) {
        base = (UINT64)interval_ms;
    } else {
        /* معادل Linux: (interval << 4) / count >> 4 — ولی ما ساده‌تر */
        base = (UINT64)interval_ms / count;
    }

    if (base == 0) base = 1;

    /* تصادفی‌سازی در محدوده‌ی [base/2, base] */
    r = cobalt_rand31(rng_state) % 2U;   /* 0 یا 1 */
    if (r == 0) {
        /* نصف کن */
        base = base / 2U;
        if (base == 0) base = 1;
    }

    return base;
}

/* ============================================================ */
/* SECTION 2: Init                                              */
/* ============================================================ */

VOID WdnpCobaltInit(WDNP_CAKE_COBALT *cb,
                     UINT32 target_ms,
                     UINT32 interval_ms)
{
    if (!cb) return;

    ZeroMemory(cb, sizeof(*cb));

    cb->TargetMs      = target_ms   ? target_ms   : WDNP_CAKE_COBALT_TARGET_MS;
    cb->IntervalMs    = interval_ms ? interval_ms : WDNP_CAKE_COBALT_INTERVAL_MS;

    /* CoDel state */
    cb->FirstAboveMs  = 0;
    cb->NextDropMs    = 0;
    cb->DropCount     = 0;
    cb->Dropping      = FALSE;

    /* BLUE state */
    cb->BlueProb          = 0;
    cb->LastBlueUpdateMs  = 0;
    cb->QueueWasFull      = FALSE;

    /* Stats */
    cb->TotalDrops    = 0;
    cb->TotalMarks    = 0;
    cb->DropEpisodes  = 0;
}

/* ============================================================ */
/* SECTION 3: Drop decision (entry point)                       */
/* ============================================================ */

/*
 * WdnpCobaltShouldDrop — اصلی‌ترین تابع
 *
 * ورودی:
 *   cb          : state
 *   now_ms      : زمان فعلی
 *   sojourn_ms  : مدت اقامت پکت در صف (now - enqueue_time)
 *   queue_full  : آیا صف flow به FlowLimit پیکربندی‌شده رسیده؟
 *   ecn_capable : آیا پکت ECN-capable هست؟
 *
 * خروجی:
 *   TRUE  = این پکت باید drop (یا mark) بشه
 *   FALSE = پکت عبور کنه
 *
 * نکته: اگه ecn_capable باشه و دلیل drop از CoDel باشه، به جای drop،
 * mark می‌کنیم. ولی اگه از BLUE بیاد، drop واقعی می‌کنیم (چون BLUE
 * occupancy-based هست و ECN نمی‌تونه جوابگو باشه).
 *
 * پس از تصمیم، WdnpCobaltOnDequeue باید صدا زده بشه (ولی این تابع خودش
 * هم state رو آپدیت می‌کنه برای سادگی).
 */
BOOL WdnpCobaltShouldDrop(WDNP_CAKE_COBALT *cb,
                            UINT64 now_ms,
                            UINT32 sojourn_ms,
                            BOOL queue_full,
                            BOOL ecn_capable,
                            BOOL *out_ecn_mark)
{
    BOOL codel_drop = FALSE;
    BOOL blue_drop = FALSE;
    BOOL above_target;
    UINT32 rng_state = (UINT32)(now_ms ^ (UINT64)cb);

    /* ─────────────────────────────────────────────────────────────
     * Issue 15 — added out_ecn_mark OUT parameter. The caller can
     * tell whether the FALSE return means "pass cleanly" or "pass
     * but mark ECN CE bit". Without this signal the caller passed
     * the packet through verbatim, which defeated the entire point
     * of advertising ECN-capable transport: CE marking is the
     * signal that lets ECN-aware senders back off without a drop,
     * so silently forwarding means the AQM never tells anyone to
     * slow down.
     * ───────────────────────────────────────────────────────────── */
    if (out_ecn_mark) *out_ecn_mark = FALSE;

    if (!cb) return FALSE;

    /* ─── 1. آپدیت BLUE ابتدا ─── */
    WdnpCobaltBlueUpdate(cb, now_ms, queue_full);

    /* ─── 2. CoDel: تشخیص فوق-هدف بودن sojourn ─── */
    above_target = (sojourn_ms > cb->TargetMs);

    if (above_target) {
        /* برای اولین بار بالای هدف */
        if (cb->FirstAboveMs == 0) {
            cb->FirstAboveMs = now_ms;
        }

        /* اگه مدت interval گذشته و هنوز بالای هدف هستیم → drop */
        if (now_ms - cb->FirstAboveMs >= cb->IntervalMs) {
            if (!cb->Dropping) {
                /* ورود به حالت dropping */
                cb->Dropping = TRUE;
                cb->DropCount = 1;
                cb->NextDropMs = now_ms;
                cb->DropEpisodes++;
                codel_drop = TRUE;
            } else if (now_ms >= cb->NextDropMs) {
                /* در حالت dropping — پکت بعدی رو drop کن */
                cb->DropCount++;
                cb->NextDropMs = WdnpCakeSaturatingAddU64(now_ms,
                    cobalt_next_drop_offset(cb->DropCount,
                                              cb->IntervalMs,
                                              &rng_state));
                codel_drop = TRUE;
            }
        }
    } else {
        /* زیر هدف — از حالت dropping خارج شو */
        cb->FirstAboveMs = 0;
        cb->Dropping    = FALSE;
        cb->DropCount   = 0;
    }

    /* ─── 3. BLUE: تشخیص occupancy-based drop ─── */
    if (cb->BlueProb > 0) {
        /* اگه صف پر هست و BlueProb > 0 → احتمال drop */
        if (queue_len > 0) {
            UINT32 r = cobalt_rand31(&rng_state) % WDNP_CAKE_BLUE_MAX_PROB;
            if (r < cb->BlueProb) {
                blue_drop = TRUE;
            }
        }
    }

    /* ─── 4. تصمیم نهایی ─── */
    if (codel_drop || blue_drop) {
        /* اگه ECN-capable و drop از CoDel → mark */
        if (ecn_capable && codel_drop && !blue_drop) {
            cb->TotalMarks++;
            /* ─────────────────────────────────────────────────────────────
             * Issue 15 — set out_ecn_mark=TRUE so the caller actually
             * marks the CE bit on the packet before forwarding. The
             * original comment said "caller marks it" but no caller
             * did so, so ECN-capable packets slipped through without
             * being marked.
             * ───────────────────────────────────────────────────────────── */
            if (out_ecn_mark) *out_ecn_mark = TRUE;
            return FALSE;   /* عبور کنه (با mark) */
        }

        /* drop واقعی */
        cb->TotalDrops++;
        return TRUE;
    }

    return FALSE;
}

/* ============================================================ */
/* SECTION 4: BLUE update                                       */
/* ============================================================ */

/*
 * WdnpCobaltBlueUpdate — آپدیت BLUE state
 *
 * هر BLUE_TIMER_MS صدا زده می‌شه. منطق:
 *   - اگه صف پر موند → BlueProb += p_inc
 *   - اگه صف خالی شد → BlueProb -= p_dec
 *   - clamp به [0, BLUE_MAX_PROB]
 *
 * این یعنی BLUE یه "رنگ" به خودش می‌گیره:
 *   - صف پر برای مدت طولانی → BlueProb بالا → drop بیشتر
 *   - صف خالی → BlueProb پایین → drop کمتر
 */
VOID WdnpCobaltBlueUpdate(WDNP_CAKE_COBALT *cb,
                            UINT64 now_ms,
                            BOOL queue_full)
{
    if (!cb) return;

    /* اولین بار */
    if (cb->LastBlueUpdateMs == 0) {
        cb->LastBlueUpdateMs = now_ms;
        cb->QueueWasFull = queue_full;
        return;
    }

    /* فقط هر BLUE_TIMER_MS آپدیت کن */
    if (now_ms - cb->LastBlueUpdateMs < WDNP_CAKE_BLUE_TIMER_MS) {
        return;
    }

    cb->LastBlueUpdateMs = now_ms;

    if (queue_full) {
        /* صف پر موند → افزایش probability */
        UINT32 new_prob = cb->BlueProb + WDNP_CAKE_BLUE_INCREMENT;
        if (new_prob > WDNP_CAKE_BLUE_MAX_PROB) {
            new_prob = WDNP_CAKE_BLUE_MAX_PROB;
        }
        cb->BlueProb = new_prob;
    } else {
        /* صف خالی شد → کاهش probability */
        if (cb->BlueProb > WDNP_CAKE_BLUE_DECREMENT) {
            cb->BlueProb -= WDNP_CAKE_BLUE_DECREMENT;
        } else {
            cb->BlueProb = 0;
        }
    }

    cb->QueueWasFull = queue_full;
}

/* ============================================================ */
/* SECTION 5: On dequeue (post-drop accounting)                */
/* ============================================================ */

/*
 * WdnpCobaltOnDequeue — بعد از dequeue (یا drop) صدا زده می‌شه.
 *
 * کار اصلی: آپدیت state CoDel بعد از هر پکت.
 *
 * ورودی:
 *   cb            : state
 *   now_ms        : زمان فعلی
 *   sojourn_ms    : sojourn پکتی که الان dequeue شد
 *   was_dropped   : آیا این پکت drop شد؟
 *
 * این تابع فقط state رو آپدیت می‌کنه؛ تصمیم drop توسط WdnpCobaltShouldDrop
 * گرفته شده.
 */
VOID WdnpCobaltOnDequeue(WDNP_CAKE_COBALT *cb,
                          UINT64 now_ms,
                          UINT32 sojourn_ms,
                          BOOL was_dropped)
{
    if (!cb) return;

    /* اگه پکت drop شد، NextDropMs رو برای پکت بعدی تنظیم کن */
    if (was_dropped && cb->Dropping) {
        UINT32 rng_state = (UINT32)(now_ms ^ (UINT64)cb);
        cb->NextDropMs = WdnpCakeSaturatingAddU64(now_ms,
            cobalt_next_drop_offset(cb->DropCount,
                                      cb->IntervalMs,
                                      &rng_state));
    }

    /* اگه sojourn زیر هدف هست و در حالت dropping بودیم، خارج شو */
    if (sojourn_ms < cb->TargetMs && cb->Dropping) {
        cb->FirstAboveMs = 0;
        cb->Dropping    = FALSE;
        cb->DropCount   = 0;
    }
}

/* ============================================================ */
/* SECTION 6: Reset                                             */
/* ============================================================ */

VOID WdnpCobaltReset(WDNP_CAKE_COBALT *cb)
{
    if (!cb) return;
    cb->FirstAboveMs  = 0;
    cb->NextDropMs    = 0;
    cb->DropCount     = 0;
    cb->Dropping      = FALSE;
    cb->BlueProb      = 0;
    cb->LastBlueUpdateMs = 0;
    cb->QueueWasFull  = FALSE;
    /* TotalDrops/TotalMarks رو reset نمی‌کنیم — caller با ResetStats کنترل می‌کنه */
}

/* ============================================================ */
/* SECTION 7: Query / introspection                              */
/* ============================================================ */

BOOL WdnpCobaltIsDropping(const WDNP_CAKE_COBALT *cb)
{
    return cb ? cb->Dropping : FALSE;
}

UINT32 WdnpCobaltGetBlueProb(const WDNP_CAKE_COBALT *cb)
{
    return cb ? cb->BlueProb : 0;
}

UINT64 WdnpCobaltGetTotalDrops(const WDNP_CAKE_COBALT *cb)
{
    return cb ? cb->TotalDrops : 0;
}

UINT64 WdnpCobaltGetTotalMarks(const WDNP_CAKE_COBALT *cb)
{
    return cb ? cb->TotalMarks : 0;
}

UINT32 WdnpCobaltGetDropEpisodes(const WDNP_CAKE_COBALT *cb)
{
    return cb ? cb->DropEpisodes : 0;
}

/* ============================================================ */
/* SECTION 8: Parameter update                                  */
/* ============================================================ */

VOID WdnpCobaltSetTarget(WDNP_CAKE_COBALT *cb, UINT32 target_ms)
{
    if (!cb) return;
    cb->TargetMs = target_ms ? target_ms : WDNP_CAKE_COBALT_TARGET_MS;
    /* reset state چون آستانه عوض شد */
    cb->FirstAboveMs = 0;
    cb->Dropping     = FALSE;
    cb->DropCount    = 0;
}

VOID WdnpCobaltSetInterval(WDNP_CAKE_COBALT *cb, UINT32 interval_ms)
{
    if (!cb) return;
    cb->IntervalMs = interval_ms ? interval_ms : WDNP_CAKE_COBALT_INTERVAL_MS;
    cb->Dropping     = FALSE;
    cb->DropCount    = 0;
    cb->NextDropMs   = 0;
}

/* ============================================================ */
/* SECTION 9: Stats JSON                                         */
/* ============================================================ */

#define COBALT_JSON_CAP  512

char *WdnpCobaltStatsJson(const WDNP_CAKE_COBALT *cb)
{
    char *buf;
    int n;

    if (!cb) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, COBALT_JSON_CAP);
    if (!buf) return NULL;

    n = _snprintf_s(buf, COBALT_JSON_CAP, _TRUNCATE,
        "{"
        "\"target_ms\":%u,"
        "\"interval_ms\":%u,"
        "\"dropping\":%s,"
        "\"drop_count\":%u,"
        "\"first_above_ms\":%llu,"
        "\"next_drop_ms\":%llu,"
        "\"blue_prob\":%u,"
        "\"queue_was_full\":%s,"
        "\"total_drops\":%llu,"
        "\"total_marks\":%llu,"
        "\"drop_episodes\":%u"
        "}",
        cb->TargetMs,
        cb->IntervalMs,
        cb->Dropping ? "true" : "false",
        cb->DropCount,
        (unsigned long long)cb->FirstAboveMs,
        (unsigned long long)cb->NextDropMs,
        cb->BlueProb,
        cb->QueueWasFull ? "true" : "false",
        (unsigned long long)cb->TotalDrops,
        (unsigned long long)cb->TotalMarks,
        cb->DropEpisodes);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* End of windivert_np_cake_cobalt.c                             */
/* ============================================================ */