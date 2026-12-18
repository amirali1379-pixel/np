/*
 * windivert_np_cake_drr.c
 *
 * DRR++ و Deficit-mode Shaper — دو تکنیک اصلی CAKE برای fairness و shaping
 *
 * این فایل دو ماژول مستقل پیاده‌سازی می‌کنه:
 *
 *   ─────────────────────────────────────────────────────────────────
 *   بخش اول: DRR++ (Deficit Round Robin++)
 *   ─────────────────────────────────────────────────────────────────
 *
 *   DRR ساده: هر flow یه quantum داره. هر round، deficit += quantum.
 *   اگه deficit >= pkt_len → serve، deficit -= pkt_len.
 *   اگه deficit < pkt_len → skip به flow بعدی.
 *
 *   مشکل DRR ساده: یه flow با حجم کم (مثلاً gaming با ۳ پکت) باید صبر
 *   کنه تا flowهای bulk (مثلاً دانلود با ۱۰۰ پکت) round شون بشن. این
 *   یعنی latency بالا برای flowهای حساس.
 *
 *   راه‌حل DRR++:
 *     1. Sparse flow boosting:
 *        flow با کمتر از SPARSE_THRESHOLD پکت → quantum × ۲
 *        این یعنی gaming/voice با quantum دو برابر سریع‌تر serve می‌شه.
 *
 *     2. Bulk penalization:
 *        flow با صف عمیق (مثلاً > 64 پکت) → quantum / ۲
 *        این یعنی دانلود بزرگ‌تر نمی‌تونه بقیه رو قفل کنه.
 *
 *     3. Sparse detection: flows با PacketsQueued < SPARSE_THRESHOLD
 *        و RoundsSinceActive == 0 (تازه active شده) → sparse.
 *
 *     4. deficit clamp: deficit نباید از MAX_DEFICIT بیشتر بشه
 *        (جلوگیری از overflow و starvation معکوس).
 *
 *   ─────────────────────────────────────────────────────────────────
 *   بخش دوم: Deficit-mode Shaper (به جای Token Bucket)
 *   ─────────────────────────────────────────────────────────────────
 *
 *   مشکل Token Bucket: اندازه bucket دستی تنظیم می‌شه. اگه بزرگ باشه،
 *   burst بزرگ اولیه صف رو پر می‌کنه و latency بالا می‌ره. اگه کوچک
 *   باشه، throughput افت می‌کنه.
 *
 *   راه‌حل Deficit-mode:
 *     1. time_per_byte = 1e9 / bandwidth_bps (nanoseconds per byte)
 *     2. transmit_time = packet_bytes × time_per_byte
 *     3. next_tx_time = max(now, next_tx_time) + transmit_time
 *     4. اگه now < next_tx_time → پکت باید صبر کنه (deficit mode)
 *     5. اگه now >= next_tx_time → پکت فوراً ارسال می‌شه (quiescent)
 *
 *   مزایا:
 *     - burst فقط به hardware latency بستگی داره (نه به bucket size)
 *     - sub-millisecond burst ممکنه
 *     - throughput نزدیک به 100% link rate
 *     - بدون نیاز به tuning دستی
 *
 *   پیاده‌سازی با fixed-point:
 *     time_per_byte رو به صورت 16.16 fixed-point ذخیره می‌کنیم.
 *     محاسبه: transmit_time_ns = pkt_len × time_per_byte (shift 16)
 *     این یعنی به جای division، shift داریم (خیلی سریع‌تر).
 *
 *   منبع: Linux sch_cake.c (cake_handle_diffserv, cake_dequeue)
 *          CakeTechnical (bufferbloat.net)
 *
 * Copyright (c) 2024-2025
 * SPDX-License-Identifier: MIT
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_cake.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/*                                                              */
/*   بخش اول: DRR++ (Deficit Round Robin++)                    */
/*                                                              */
/* ============================================================ */

/* ============================================================ */
/* SECTION 1: Flow DRR init                                    */
/* ============================================================ */

/*
 * WdnpDrrFlowInit — مقداردهی اولیه DRR state یه flow.
 *
 *   d       : state
 *   quantum : base quantum (معمولاً MTU = 1514)
 */
VOID WdnpDrrFlowInit(WDNP_CAKE_DRR_FLOW *d, UINT32 quantum)
{
    if (!d) return;
    ZeroMemory(d, sizeof(*d));
    d->Deficit           = 0;
    d->Quantum           = quantum ? quantum : WDNP_CAKE_DEFAULT_FLOW_QUANTUM;
    d->PacketsQueued     = 0;
    d->SparseBoostActive = FALSE;
    d->RoundsSinceActive = 0;
}

/* ============================================================ */
/* SECTION 2: Sparse / Bulk detection                           */
/* ============================================================ */

/*
 * WdnpDrrFlowIsSparse — آیا این flow sparse هست؟
 *
 *   sparse = PacketsQueued < SPARSE_THRESHOLD (معمولاً ۸)
 *
 *   flowهای sparse معمولاً gaming/voice هستن که پکت‌های کمی دارن ولی
 *   حساس به latency هستن. اینا quantum bonus می‌گیرن.
 */
BOOL WdnpDrrFlowIsSparse(const WDNP_CAKE_DRR_FLOW *d)
{
    if (!d) return FALSE;
    return d->PacketsQueued < WDNP_CAKE_SPARSE_THRESHOLD;
}

/*
 * WdnpDrrFlowEffectiveQuantum — quantum مؤثر (با در نظر گرفتن sparse/bulk)
 *
 *   sparse flow → quantum × SPARSE_BONUS (معمولاً × ۲)
 *   bulk flow   → quantum / ۲ (تقریباً)
 *   normal flow → quantum
 *
 *   نکته: bulk detection در WdnpDrrFlowServed انجام می‌شه (وقتی پکت
 *   serve شد، PacketsQueued آپدیت می‌شه و اگه زیاد باشه، penalize می‌شه).
 *   برای سادگی، bulk رو فقط اگه PacketsQueued > 64 در نظر می‌گیریم.
 */
/* WDNP_CAKE_BULK_THRESHOLD is now in windivert_np_cake.h */

UINT32 WdnpDrrFlowEffectiveQuantum(const WDNP_CAKE_DRR_FLOW *d)
{
    UINT32 q;

    if (!d) return WDNP_CAKE_DEFAULT_FLOW_QUANTUM;

    q = d->Quantum ? d->Quantum : WDNP_CAKE_DEFAULT_FLOW_QUANTUM;

    /* sparse boost */
    if (WdnpDrrFlowIsSparse(d)) {
        q = q * WDNP_CAKE_SPARSE_BONUS;
    }

    /* bulk penalization */
    if (d->PacketsQueued > WDNP_CAKE_BULK_THRESHOLD) {
        q = q / 2u;
        if (q < WDNP_CAKE_MIN_QUANTUM) q = WDNP_CAKE_MIN_QUANTUM;
    }

    /* clamp */
    if (q < WDNP_CAKE_MIN_QUANTUM) q = WDNP_CAKE_MIN_QUANTUM;
    if (q > WDNP_CAKE_MAX_QUANTUM) q = WDNP_CAKE_MAX_QUANTUM;

    return q;
}

/* ============================================================ */
/* SECTION 3: Quantum add (per round)                          */
/* ============================================================ */

/*
 * WdnpDrrFlowAddQuantum — اضافه کردن quantum به deficit هر round.
 *
 *   این تابع در شروع هر dequeue round برای هر flow صدا زده می‌شه.
 *   مقدار quantum اضافه‌شده بسته به sparse/bulk بودن flow متفاوته.
 *
 *   نکته مهم: deficit رو clamp می‌کنم تا از MAX_DEFICIT بیشتر نشه.
 *   اگه flow خیلی مدت idle باشه، deficit نباید بی‌نهایت بشه.
 */
VOID WdnpDrrFlowAddQuantum(WDNP_CAKE_DRR_FLOW *d)
{
    UINT32 q;
    INT64 new_deficit;

    if (!d) return;

    q = WdnpDrrFlowEffectiveQuantum(d);
    new_deficit = d->Deficit + (INT64)q;

    /* clamp به MAX_DEFICIT — جلوگیری از starvation معکوس */
    if (new_deficit > (INT64)WDNP_CAKE_MAX_DEFICIT) {
        new_deficit = (INT64)WDNP_CAKE_MAX_DEFICIT;
    }

    d->Deficit = new_deficit;
    d->SparseBoostActive = WdnpDrrFlowIsSparse(d);
}

/* ============================================================ */
/* SECTION 4: Serve decision                                   */
/* ============================================================ */

/*
 * WdnpDrrFlowCanServe — آیا این flow می‌تونه این پکت رو serve کنه؟
 *
 *   اگه Deficit >= pkt_len → بله
 *   وگرنه → نه (skip به flow بعدی)
 *
 *   نکته: اگه Deficit منفی بشه (پکت بزرگ از quantum بزرگ‌تر)، بازم
 *   در round بعدی امتحان می‌شه. این طبیعیه.
 */
BOOL WdnpDrrFlowCanServe(WDNP_CAKE_DRR_FLOW *d, UINT32 pkt_len)
{
    if (!d || pkt_len == 0) return FALSE;
    return d->Deficit >= (INT64)pkt_len;
}

/* ============================================================ */
/* SECTION 5: Serve commit                                     */
/* ============================================================ */

/*
 * WdnpDrrFlowServed — بعد از serve کردن یه پکت صدا زده می‌شه.
 *
 *   کارها:
 *     1. Deficit -= pkt_len (هزینه پکت)
 *     2. PacketsQueued-- (اگه > 0)
 *     3. RoundsSinceActive = 0 (تازه active شده)
 *
 *   نکته: Deficit می‌تونه منفی بشه اگه پکت بزرگ‌تر از quantum باشه.
 *   این OK هست — در round بعدی با quantum جدید جبران می‌شه.
 */
VOID WdnpDrrFlowServed(WDNP_CAKE_DRR_FLOW *d, UINT32 pkt_len)
{
    if (!d) return;

    d->Deficit -= (INT64)pkt_len;

    if (d->PacketsQueued > 0) {
        d->PacketsQueued--;
    }

    d->RoundsSinceActive = 0;
}

/* ============================================================ */
/* SECTION 6: Round tick (per-flow)                            */
/* ============================================================ */

/*
 * WdnpDrrFlowOnRound — در پایان هر round صدا زده می‌شه.
 *
 *   اگه flow در این round serve نشده، RoundsSinceActive++ می‌کنیم.
 *   اگه flow خیلی مدت inactive باشه، deficit رو reset می‌کنیم
 *   (جلوگیری از buildup).
 *
 *   این تابع برای همه‌ی flows در پایان هر dequeue pass صدا زده می‌شه.
 */
VOID WdnpDrrFlowOnRound(WDNP_CAKE_DRR_FLOW *d, BOOL was_served)
{
    if (!d) return;

    if (!was_served) {
        d->RoundsSinceActive++;
        /* اگه 8 round inactive بود، deficit رو reset کن */
        if (d->RoundsSinceActive >= 8 && d->Deficit > 0) {
            d->Deficit = 0;
        }
    }
}

/* ============================================================ */
/* SECTION 7: Host DRR                                         */
/* ============================================================ */

/*
 * Host DRR مثل Flow DRR ولی برای host buckets.
 * هر host یه quantum داره و بین flows داخلش DRR می‌زنه.
 */

VOID WdnpDrrHostInit(WDNP_CAKE_DRR_HOST *d, UINT32 quantum)
{
    if (!d) return;
    ZeroMemory(d, sizeof(*d));
    d->Deficit = 0;
    d->Quantum = quantum ? quantum : WDNP_CAKE_DEFAULT_HOST_QUANTUM;
    d->Demoted = FALSE;
    d->BytesThisInterval = 0;
    d->LastIntervalMs = 0;
}

VOID WdnpDrrHostAddQuantum(WDNP_CAKE_DRR_HOST *d)
{
    INT64 new_deficit;
    if (!d) return;
    new_deficit = d->Deficit + (INT64)d->Quantum;
    if (new_deficit > (INT64)WDNP_CAKE_MAX_DEFICIT) {
        new_deficit = (INT64)WDNP_CAKE_MAX_DEFICIT;
    }
    d->Deficit = new_deficit;
}

BOOL WdnpDrrHostCanServe(WDNP_CAKE_DRR_HOST *d, UINT32 pkt_len)
{
    if (!d) return FALSE;
    return d->Deficit >= (INT64)pkt_len;
}

VOID WdnpDrrHostServed(WDNP_CAKE_DRR_HOST *d, UINT32 pkt_len)
{
    if (!d) return;
    d->Deficit -= (INT64)pkt_len;
}

/* ============================================================ */
/* SECTION 8: Tin DRR (soft admission control)                */
/* ============================================================ */

/*
 * Tin DRR با soft admission control:
 *
 *   هر tin یه BandwidthThresholdPct داره (مثلاً Voice=25 یعنی 1/4 link).
 *   در هر interval، BytesThisInterval رو track می‌کنیم.
 *   اگه BytesThisInterval > (bandwidth × threshold / 100):
 *     → Demoted = TRUE
 *     → EffectiveWeight = Weight / 4 (priority کاهش پیدا می‌کنه)
 *   وگرنه:
 *     → Demoted = FALSE
 *     → EffectiveWeight = Weight
 *
 *   این یعنی یه tin نمی‌تونه بیش از threshold رو اشغال کنه بدون اینکه
 *   priority اش پایین بیاد. این "soft admission" هست (نه hard limit).
 */

VOID WdnpDrrTinInit(WDNP_CAKE_DRR_TIN *d, UINT32 weight, UINT32 threshold_pct)
{
    if (!d) return;
    ZeroMemory(d, sizeof(*d));
    d->Deficit = 0;
    d->Quantum = WDNP_CAKE_DEFAULT_HOST_QUANTUM;
    d->Weight = weight ? weight : 16;
    d->EffectiveWeight = d->Weight;
    d->Demoted = FALSE;
    d->BytesThisInterval = 0;
    d->LastIntervalMs = 0;
    d->BandwidthThresholdPct = threshold_pct ? threshold_pct : 100;
}

VOID WdnpDrrTinAddQuantum(WDNP_CAKE_DRR_TIN *d)
{
    INT64 new_deficit;
    if (!d) return;
    new_deficit = d->Deficit + (INT64)d->Quantum * (INT64)d->EffectiveWeight / 16;
    if (new_deficit > (INT64)WDNP_CAKE_MAX_DEFICIT) {
        new_deficit = (INT64)WDNP_CAKE_MAX_DEFICIT;
    }
    d->Deficit = new_deficit;
}

BOOL WdnpDrrTinCanServe(WDNP_CAKE_DRR_TIN *d, UINT32 pkt_len)
{
    if (!d) return FALSE;
    return d->Deficit >= (INT64)pkt_len;
}

VOID WdnpDrrTinServed(WDNP_CAKE_DRR_TIN *d, UINT32 pkt_len)
{
    if (!d) return;
    d->Deficit -= (INT64)pkt_len;
    d->BytesThisInterval += pkt_len;
}

/*
 * WdnpDrrTinCheckAdmission — بررسی soft admission در پایان interval.
 *
 *   bandwidth_bps : ظرفیت فعلی لینک
 *   interval_ms   : طول interval (معمولاً 100ms)
 *
 *   اگه BytesThisInterval > threshold → demote
 *   وگرنه → promote (اگه قبلاً demote شده بود)
 */
VOID WdnpDrrTinCheckAdmission(WDNP_CAKE_DRR_TIN *d,
                                UINT64 bandwidth_bps,
                                UINT64 now_ms,
                                UINT32 interval_ms)
{
    UINT64 interval_bytes;
    UINT64 threshold_bytes;

    if (!d) return;

    /* interval elapsed? */
    if (now_ms - d->LastIntervalMs < interval_ms) return;

    /* threshold_bytes = bandwidth × interval × threshold% / (8 × 1000 × 100) */
    interval_bytes = (bandwidth_bps * interval_ms) / (8ULL * 1000ULL);
    threshold_bytes = (interval_bytes * d->BandwidthThresholdPct) / 100ULL;

    if (d->BytesThisInterval > threshold_bytes && threshold_bytes > 0) {
        /* exceeded threshold → demote */
        if (!d->Demoted) {
            d->Demoted = TRUE;
            d->EffectiveWeight = d->Weight / 4;
            if (d->EffectiveWeight == 0) d->EffectiveWeight = 1;
        }
    } else {
        /* under threshold → promote back */
        if (d->Demoted) {
            d->Demoted = FALSE;
            d->EffectiveWeight = d->Weight;
        }
    }

    /* reset for next interval */
    d->BytesThisInterval = 0;
    d->LastIntervalMs = now_ms;
}

/* ============================================================ */
/*                                                              */
/*   بخش دوم: Deficit-mode Shaper                              */
/*                                                              */
/* ============================================================ */

/* ============================================================ */
/* SECTION 9: Shaper init                                       */
/* ============================================================ */

/*
 * WdnpShaperModeInit — مقداردهی deficit-mode shaper.
 *
 *   time_per_byte = 1e9 / bandwidth_bps (ns per byte)
 *   ذخیره به صورت 16.16 fixed-point برای محاسبات سریع.
 *
 *   نکته: اگه bandwidth = 0 → unlimited (time_per_byte = 0)
 */
VOID WdnpShaperModeInit(WDNP_CAKE_SHAPER *s, UINT64 bandwidth_bps)
{
    if (!s) return;
    ZeroMemory(s, sizeof(*s));

    if (bandwidth_bps == 0) {
        /* unlimited — هیچ شeping لازم نیست */
        s->TimePerByteNs = 0;
        s->InDeficit = FALSE;
    } else {
        /* time_per_byte = 1e9 / (bandwidth / 8) = 8e9 / bandwidth */
        /* به صورت 16.16 fixed-point: (8e9 << 16) / bandwidth */
        UINT64 numerator = (8ULL * 1000000000ULL) << WDNP_CAKE_TIME_PER_BYTE_SHIFT;
        s->TimePerByteNs = numerator / bandwidth_bps;
    }

    s->NextTxTimeNs = 0;
    s->LastTxTimeNs = 0;
    s->InDeficit = FALSE;
    s->TotalBytesShaped = 0;
    s->TotalPaceEvents = 0;
}

/* ============================================================ */
/* SECTION 10: Update bandwidth                                */
/* ============================================================ */

VOID WdnpShaperModeSetBandwidth(WDNP_CAKE_SHAPER *s, UINT64 bandwidth_bps)
{
    if (!s) return;

    if (bandwidth_bps == 0) {
        s->TimePerByteNs = 0;
        s->InDeficit = FALSE;
        return;
    }

    {
        UINT64 numerator = (8ULL * 1000000000ULL) << WDNP_CAKE_TIME_PER_BYTE_SHIFT;
        s->TimePerByteNs = numerator / bandwidth_bps;
    }

    /* reset deficit state چون bandwidth عوض شد */
    s->InDeficit = FALSE;
    s->NextTxTimeNs = 0;
}

/* ============================================================ */
/* SECTION 11: Compute pace delay                              */
/* ============================================================ */

/*
 * WdnpShaperModeComputePace — محاسبه‌ی تأخیر لازم برای یه پکت.
 *
 *   ورودی:
 *     s       : shaper state
 *     pkt_len : اندازه‌ی پکت (bytes)
 *     now_ns  : زمان فعلی (nanoseconds)
 *
 *   خروجی:
 *     0      → پکت فوراً ارسال شه (quiescent)
 *     > 0    → پکت باید wait_us میکروثانیه صبر کنه
 *
 *   الگوریتم:
 *     transmit_time = pkt_len × time_per_byte (fixed-point)
 *     اگه now >= next_tx_time:
 *       → quiescent → next_tx = now + transmit_time → return 0
 *     وگرنه:
 *       → deficit mode → wait = next_tx - now → return wait
 *
 *   نکته: time_per_byte در 16.16 fixed-point هست، پس transmit_time
 *   هم fixed-point محاسبه می‌شه و بعد shift می‌خوره.
 */
static UINT64 cake_sat_add_u64(UINT64 a, UINT64 b)
{
    return (UINT64_MAX - a < b) ? UINT64_MAX : a + b;
}

UINT32 WdnpShaperModeComputePaceEx(WDNP_CAKE_SHAPER *s,
                                     UINT32 pkt_len,
                                     UINT64 now_ns,
                                     UINT64 *out_deadline_ns)
{
    UINT64 transmit_time_ns;
    UINT64 next_tx;

    if (out_deadline_ns) *out_deadline_ns = now_ns;
    if (!s || s->TimePerByteNs == 0) {
        return 0;   /* unlimited — no pacing */
    }

    /* Configured rates are user-controlled. Saturate before multiplying:
     * a very small non-zero bandwidth can otherwise wrap the 64-bit product
     * and turn a huge pacing interval into an immediate send. */
    if (pkt_len != 0 &&
        s->TimePerByteNs > UINT64_MAX / (UINT64)pkt_len) {
        transmit_time_ns = UINT64_MAX >> WDNP_CAKE_TIME_PER_BYTE_SHIFT;
    } else {
        transmit_time_ns = ((UINT64)pkt_len * s->TimePerByteNs)
                            >> WDNP_CAKE_TIME_PER_BYTE_SHIFT;
    }

    if (transmit_time_ns == 0) transmit_time_ns = 1;

    /* اگه first time یا quiescent */
    if (s->NextTxTimeNs == 0 || now_ns >= s->NextTxTimeNs) {
        /* پکت می‌تونه فوراً بره */
        s->NextTxTimeNs = cake_sat_add_u64(now_ns, transmit_time_ns);
        s->InDeficit = TRUE;
        s->LastTxTimeNs = now_ns;
        return 0;
    }

    /* Deficit mode: the worker needs an absolute deadline, not a delay
     * that it would incorrectly add after every earlier packet in a batch. */
    next_tx = s->NextTxTimeNs;
    if (out_deadline_ns) *out_deadline_ns = next_tx;

    /* محاسبه‌ی wait در میکروثانیه */
    {
        UINT64 wait_ns;
        UINT32 wait_us;

        if (next_tx <= now_ns) return 0;
        wait_ns = next_tx - now_ns;

        /* clamp به 100ms (جلوگیری از stall طولانی) */
        if (wait_ns > 100000000ULL) wait_ns = 100000000ULL;

        wait_us = (UINT32)(wait_ns / 1000ULL);

        /* آپدیت next_tx_time برای پکت بعدی */
        s->NextTxTimeNs = cake_sat_add_u64(next_tx, transmit_time_ns);
        s->InDeficit = TRUE;
        s->TotalPaceEvents++;
        s->TotalBytesShaped += pkt_len;

        return wait_us;
    }
}

/* Compatibility wrapper for existing callers that only need a relative delay. */
UINT32 WdnpShaperModeComputePace(WDNP_CAKE_SHAPER *s,
                                 UINT32 pkt_len, UINT64 now_ns)
{
    return WdnpShaperModeComputePaceEx(s, pkt_len, now_ns, NULL);
}

/* ============================================================ */
/* SECTION 12: Commit TX                                       */
/* ============================================================ */

/*
 * WdnpShaperModeCommitTx — بعد از ارسال موفق پکت صدا زده می‌شه.
 *
 *   این تابع فقط state رو آپدیت می‌کنه. اگه caller پکت رو drop کرد،
 *   نباید این تابع رو صدا بزنه.
 */
VOID WdnpShaperModeCommitTx(WDNP_CAKE_SHAPER *s,
                              UINT32 pkt_len,
                              UINT64 now_ns)
{
    if (!s) return;
    s->LastTxTimeNs = now_ns;
    /* NextTxTimeNs در ComputePace آپدیت شده */
}

/* ============================================================ */
/* SECTION 13: Reset / drain                                   */
/* ============================================================ */

/*
 * WdnpShaperModeReset — ریست shaper (مثلاً بعد از تغییر bandwidth).
 */
VOID WdnpShaperModeReset(WDNP_CAKE_SHAPER *s)
{
    if (!s) return;
    s->NextTxTimeNs = 0;
    s->LastTxTimeNs = 0;
    s->InDeficit = FALSE;
}

/*
 * WdnpShaperModeDrain — وقتی صف خالی شد، shaper رو به quiescent برگردون.
 *
 *   اگه صف خالی باشه و InDeficit = TRUE، باید چک کنیم آیا next_tx_time
 *   گذشته یا نه. اگه گذشته، به quiescent برمی‌گردیم.
 */
VOID WdnpShaperModeDrain(WDNP_CAKE_SHAPER *s, UINT64 now_ns)
{
    if (!s) return;
    if (s->InDeficit && now_ns >= s->NextTxTimeNs) {
        s->InDeficit = FALSE;
        s->NextTxTimeNs = 0;
    }
}

/* ============================================================ */
/* SECTION 14: Query                                            */
/* ============================================================ */

BOOL WdnpShaperModeIsInDeficit(const WDNP_CAKE_SHAPER *s)
{
    return s ? s->InDeficit : FALSE;
}

UINT64 WdnpShaperModeGetTimePerByte(const WDNP_CAKE_SHAPER *s)
{
    return s ? s->TimePerByteNs : 0;
}

UINT64 WdnpShaperModeGetNextTxTime(const WDNP_CAKE_SHAPER *s)
{
    return s ? s->NextTxTimeNs : 0;
}

UINT64 WdnpShaperModeGetTotalBytes(const WDNP_CAKE_SHAPER *s)
{
    return s ? s->TotalBytesShaped : 0;
}

UINT64 WdnpShaperModeGetTotalPaceEvents(const WDNP_CAKE_SHAPER *s)
{
    return s ? s->TotalPaceEvents : 0;
}

/* ============================================================ */
/* SECTION 15: JSON                                              */
/* ============================================================ */

#define DRR_JSON_CAP  640

char *WdnpDrrStatsJson(const WDNP_CAKE_DRR_FLOW *d)
{
    char *buf;
    int n;

    if (!d) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, DRR_JSON_CAP);
    if (!buf) return NULL;

    n = _snprintf_s(buf, DRR_JSON_CAP, _TRUNCATE,
        "{"
        "\"deficit\":%lld,"
        "\"quantum\":%u,"
        "\"packets_queued\":%u,"
        "\"sparse_boost\":%s,"
        "\"rounds_since_active\":%llu,"
        "\"effective_quantum\":%u"
        "}",
        (long long)d->Deficit,
        d->Quantum,
        d->PacketsQueued,
        d->SparseBoostActive ? "true" : "false",
        (unsigned long long)d->RoundsSinceActive,
        WdnpDrrFlowEffectiveQuantum(d));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

char *WdnpShaperModeStatsJson(const WDNP_CAKE_SHAPER *s)
{
    char *buf;
    int n;

    if (!s) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, DRR_JSON_CAP);
    if (!buf) return NULL;

    n = _snprintf_s(buf, DRR_JSON_CAP, _TRUNCATE,
        "{"
        "\"time_per_byte_ns\":%llu,"
        "\"next_tx_time_ns\":%llu,"
        "\"last_tx_time_ns\":%llu,"
        "\"in_deficit\":%s,"
        "\"total_bytes_shaped\":%llu,"
        "\"total_pace_events\":%llu"
        "}",
        (unsigned long long)s->TimePerByteNs,
        (unsigned long long)s->NextTxTimeNs,
        (unsigned long long)s->LastTxTimeNs,
        s->InDeficit ? "true" : "false",
        (unsigned long long)s->TotalBytesShaped,
        (unsigned long long)s->TotalPaceEvents);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* End of windivert_np_cake_drr.c                                */
/* ============================================================ */
