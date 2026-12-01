/*
 * windivert_np_bufferbloat.c
 *
 * ★ Bufferbloat Detector — implementation ★
 *
 * الگوریتم:
 *   1. هر RTT sample → push به baseline ring
 *   2. baseline = percentile 10 از ring (نه min مطلق، برای مقاومت به noise)
 *   3. excess = current_rtt - baseline
 *   4. push (rtt, load, time) به history ring
 *   5. هر tick:
 *      - correlation = Pearson(load, rtt_excess) روی history
 *      - اگه excess > threshold و correlation > 0.5 → CONFIRMED
 *      - اگه excess > threshold و correlation < 0.2 → PATH_ISSUE
 *      - وگرنه بر اساس excess سطح‌بندی: CLEAN / SUSPECT
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_bufferbloat.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

/* percentile 10 از یک آرایه‌ی کوچک — ساده و سریع */
static UINT32 npbb_p10(const UINT32 *arr, UINT8 n)
{
    UINT32 sorted[WDNP_BB_BASELINE_SAMPLES];
    UINT8 i, j;

    if (n == 0) return 0;
    if (n == 1) return arr[0];

    /* copy */
    for (i = 0; i < n; i++) sorted[i] = arr[i];

    /* insertion sort — n <= 64، سریع */
    for (i = 1; i < n; i++) {
        UINT32 key = sorted[i];
        j = i;
        while (j > 0 && sorted[j - 1] > key) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = key;
    }
    return sorted[n / 10];
}

/* محاسبه‌ی Pearson correlation بین load و rtt_excess */
static double npbb_pearson(const WDNP_BUFFERBLOAT *bb, UINT32 baseline_us)
{
    UINT8 n = bb->HistoryCount;
    UINT8 i;
    double sum_x = 0.0, sum_y = 0.0;
    double sum_xy = 0.0, sum_x2 = 0.0, sum_y2 = 0.0;
    double mean_x, mean_y;
    double num, den_x, den_y;
    double corr;

    if (n < 8) return 0.0;

    for (i = 0; i < n; i++) {
        double x = (double)bb->History[i].LoadPps;
        double y = (double)bb->History[i].RttUs;
        if (y < (double)baseline_us) y = (double)baseline_us;
        y -= (double)baseline_us;   /* excess */

        sum_x  += x;
        sum_y  += y;
        sum_xy += x * y;
        sum_x2 += x * x;
        sum_y2 += y * y;
    }

    mean_x = sum_x / (double)n;
    mean_y = sum_y / (double)n;

    num   = sum_xy - (double)n * mean_x * mean_y;
    den_x = sum_x2 - (double)n * mean_x * mean_x;
    den_y = sum_y2 - (double)n * mean_y * mean_y;

    if (den_x <= 0.0 || den_y <= 0.0) return 0.0;

    corr = num / sqrt(den_x * den_y);
    if (corr >  1.0) corr =  1.0;
    if (corr < -1.0) corr = -1.0;
    return corr;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpBufferbloatInit(WDNP_BUFFERBLOAT *bb, WDNP_CONFIG *cfg)
{
    if (!bb || !cfg) return FALSE;

    WdnpZero(bb, sizeof(*bb));
    bb->Cfg = cfg;

    bb->State               = WDNP_BB_CLEAN;
    bb->PreviousState       = WDNP_BB_CLEAN;
    bb->BaselineMinUs       = 0xFFFFFFFFu;
    bb->BaselineLastUpdateMs = WdnpNowMs();

    InitializeCriticalSection(&bb->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "BB init: baseline_ring=%u history=%u\n",
        (unsigned)WDNP_BB_BASELINE_SAMPLES,
        (unsigned)WDNP_BB_HISTORY_SLOTS);

    return TRUE;
}

VOID WdnpBufferbloatDestroy(WDNP_BUFFERBLOAT *bb)
{
    if (!bb) return;
    DeleteCriticalSection(&bb->Lock);
}

/* ============================================================ */
/* On Sample                                                     */
/* ============================================================ */

VOID WdnpBufferbloatOnSample(WDNP_BUFFERBLOAT *bb,
                              UINT32 rtt_us,
                              UINT32 load_pps,
                              UINT32 load_bps,
                              UINT64 now_ms)
{
    UINT32 baseline_us;

    if (!bb) return;
    if (rtt_us == 0) return;

    EnterCriticalSection(&bb->Lock);

    /* 1. push به baseline ring */
    bb->BaselineRing[bb->BaselineIdx] = rtt_us;
    bb->BaselineIdx = (UINT8)((bb->BaselineIdx + 1) % WDNP_BB_BASELINE_SAMPLES);
    if (bb->BaselineCount < WDNP_BB_BASELINE_SAMPLES) bb->BaselineCount++;

    /* min مطلق */
    if (rtt_us < bb->BaselineMinUs) {
        bb->BaselineMinUs = rtt_us;
        bb->BaselineLastUpdateMs = now_ms;
    }

    /* baseline = p10 از ring */
    baseline_us = npbb_p10(bb->BaselineRing, bb->BaselineCount);
    if (baseline_us == 0) baseline_us = rtt_us;

    /* 2. ذخیره در history */
    bb->History[bb->HistoryIdx].RttUs   = rtt_us;
    bb->History[bb->HistoryIdx].LoadPps = load_pps;
    bb->History[bb->HistoryIdx].LoadBps = load_bps;
    bb->History[bb->HistoryIdx].AtMs    = now_ms;
    bb->HistoryIdx = (UINT8)((bb->HistoryIdx + 1) % WDNP_BB_HISTORY_SLOTS);
    if (bb->HistoryCount < WDNP_BB_HISTORY_SLOTS) bb->HistoryCount++;

    /* 3. current state values */
    bb->RttCurrentUs = rtt_us;
    bb->LoadPps      = load_pps;
    bb->LoadBps      = load_bps;
    bb->RttExcessUs  = (rtt_us > baseline_us) ? (rtt_us - baseline_us) : 0;

    InterlockedIncrement64(&bb->TotalSamples);

    LeaveCriticalSection(&bb->Lock);
}

/* ============================================================ */
/* State recompute (called from Tick)                            */
/* ============================================================ */

static VOID npbb_recompute_state(WDNP_BUFFERBLOAT *bb, UINT64 now_ms)
{
    UINT32 baseline_us;
    UINT32 excess_us;
    double corr;
    WDNP_BB_STATE new_state;
    UINT8 new_severity;
    double excess_ratio;

    baseline_us = npbb_p10(bb->BaselineRing, bb->BaselineCount);
    if (baseline_us == 0) return;

    excess_us = (bb->RttCurrentUs > baseline_us)
                ? (bb->RttCurrentUs - baseline_us)
                : 0;

    /* نسبت excess به baseline — برای نرمال‌سازی */
    excess_ratio = (double)excess_us / (double)baseline_us;

    /* correlation بین load و excess */
    corr = npbb_pearson(bb, baseline_us);

    /* تصمیم‌گیری */
    if (excess_ratio < 0.20) {
        /* excess کم — clean یا suspect */
        if (excess_ratio < 0.05) {
            new_state = WDNP_BB_CLEAN;
            new_severity = 0;
        } else {
            new_state = WDNP_BB_SUSPECT;
            new_severity = (UINT8)(excess_ratio * 200.0);
            if (new_severity > 40) new_severity = 40;
        }
    } else {
        /* excess بالا — bufferbloat یا path issue */
        if (corr > 0.5) {
            new_state = WDNP_BB_CONFIRMED;
            /* شدت = ترکیب excess + corr */
            double s = excess_ratio * 60.0 + corr * 40.0;
            if (s > 100.0) s = 100.0;
            new_severity = (UINT8)s;
        } else if (corr < 0.2) {
            new_state = WDNP_BB_PATH_ISSUE;
            double s = excess_ratio * 100.0;
            if (s > 100.0) s = 100.0;
            new_severity = (UINT8)s;
        } else {
            new_state = WDNP_BB_SUSPECT;
            new_severity = (UINT8)(excess_ratio * 100.0);
            if (new_severity > 60) new_severity = 60;
        }
    }

    if (new_severity > 100) new_severity = 100;

    /* ثبت state transition */
    if (new_state != bb->State) {
        bb->PreviousState   = bb->State;
        bb->State           = new_state;
        bb->LastTransitionMs = now_ms;

        switch (new_state) {
        case WDNP_BB_CONFIRMED:
            InterlockedIncrement64(&bb->TotalBbEvents);
            WdxControlLogAt(CC_LOG_INFO,
                "BB CONFIRMED: baseline=%u us current=%u us excess=%u us "
                "corr=%.2f severity=%u load=%u pps\n",
                (unsigned)baseline_us,
                (unsigned)bb->RttCurrentUs,
                (unsigned)excess_us,
                corr,
                (unsigned)new_severity,
                (unsigned)bb->LoadPps);
            break;
        case WDNP_BB_PATH_ISSUE:
            InterlockedIncrement64(&bb->TotalPathIssues);
            WdxControlLogAt(CC_LOG_INFO,
                "BB PATH_ISSUE: baseline=%u us current=%u us excess=%u us "
                "corr=%.2f severity=%u\n",
                (unsigned)baseline_us,
                (unsigned)bb->RttCurrentUs,
                (unsigned)excess_us,
                corr,
                (unsigned)new_severity);
            break;
        case WDNP_BB_CLEAN:
            if (bb->PreviousState == WDNP_BB_CONFIRMED ||
                bb->PreviousState == WDNP_BB_PATH_ISSUE) {
                InterlockedIncrement64(&bb->TotalCleanTransitions);
                WdxControlLogAt(CC_LOG_INFO,
                    "BB CLEAN: baseline=%u us current=%u us (recovered)\n",
                    (unsigned)baseline_us,
                    (unsigned)bb->RttCurrentUs);
            }
            break;
        case WDNP_BB_SUSPECT:
            WdxControlLogAt(CC_LOG_TRACE,
                "BB SUSPECT: excess=%u us corr=%.2f severity=%u\n",
                (unsigned)excess_us, corr, (unsigned)new_severity);
            break;
        }
    } else {
        /* فقط severity رو آپدیت کن */
        bb->State = new_state;
    }

    bb->RttExcessUs  = excess_us;
    bb->Severity     = new_severity;
    bb->Correlation  = corr;
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_BB_STATE WdnpBufferbloatGetState(WDNP_BUFFERBLOAT *bb)
{
    WDNP_BB_STATE s;
    if (!bb) return WDNP_BB_CLEAN;
    EnterCriticalSection(&bb->Lock);
    s = bb->State;
    LeaveCriticalSection(&bb->Lock);
    return s;
}

UINT8 WdnpBufferbloatGetSeverity(WDNP_BUFFERBLOAT *bb)
{
    UINT8 s;
    if (!bb) return 0;
    EnterCriticalSection(&bb->Lock);
    s = bb->Severity;
    LeaveCriticalSection(&bb->Lock);
    return s;
}

UINT32 WdnpBufferbloatGetBaselineUs(WDNP_BUFFERBLOAT *bb)
{
    UINT32 v;
    if (!bb) return 0;
    EnterCriticalSection(&bb->Lock);
    v = npbb_p10(bb->BaselineRing, bb->BaselineCount);
    LeaveCriticalSection(&bb->Lock);
    return v;
}

UINT32 WdnpBufferbloatGetExcessUs(WDNP_BUFFERBLOAT *bb)
{
    UINT32 v;
    if (!bb) return 0;
    EnterCriticalSection(&bb->Lock);
    v = bb->RttExcessUs;
    LeaveCriticalSection(&bb->Lock);
    return v;
}

double WdnpBufferbloatGetCorrelation(WDNP_BUFFERBLOAT *bb)
{
    double c;
    if (!bb) return 0.0;
    EnterCriticalSection(&bb->Lock);
    c = bb->Correlation;
    LeaveCriticalSection(&bb->Lock);
    return c;
}

/* ============================================================ */
/* Reset                                                         */
/* ============================================================ */

VOID WdnpBufferbloatResetBaseline(WDNP_BUFFERBLOAT *bb)
{
    if (!bb) return;

    EnterCriticalSection(&bb->Lock);
    WdnpZero(bb->BaselineRing, sizeof(bb->BaselineRing));
    bb->BaselineIdx    = 0;
    bb->BaselineCount  = 0;
    bb->BaselineMinUs  = 0xFFFFFFFFu;
    bb->BaselineLastUpdateMs = WdnpNowMs();
    bb->State          = WDNP_BB_CLEAN;
    bb->PreviousState  = WDNP_BB_CLEAN;
    bb->Severity       = 0;
    bb->RttExcessUs    = 0;
    bb->Correlation    = 0.0;
    LeaveCriticalSection(&bb->Lock);

    WdxControlLogAt(CC_LOG_INFO, "BB baseline reset\n");
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

static const char *npbb_state_name(WDNP_BB_STATE s)
{
    switch (s) {
    case WDNP_BB_CLEAN:      return "clean";
    case WDNP_BB_SUSPECT:    return "suspect";
    case WDNP_BB_CONFIRMED:  return "confirmed";
    case WDNP_BB_PATH_ISSUE: return "path_issue";
    default:                 return "unknown";
    }
}

char *WdnpBufferbloatStatsJson(WDNP_BUFFERBLOAT *bb)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 baseline_us;

    if (!bb) return NULL;

    EnterCriticalSection(&bb->Lock);
    baseline_us = npbb_p10(bb->BaselineRing, bb->BaselineCount);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) {
        LeaveCriticalSection(&bb->Lock);
        return NULL;
    }

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"state\":\"%s\","
        "\"severity\":%u,"
        "\"baseline_us\":%u,"
        "\"current_us\":%u,"
        "\"excess_us\":%u,"
        "\"correlation\":%.3f,"
        "\"load_pps\":%u,"
        "\"load_bps\":%u,"
        "\"samples\":%lld,"
        "\"bb_events\":%lld,"
        "\"path_issues\":%lld,"
        "\"clean_transitions\":%lld"
        "}",
        npbb_state_name(bb->State),
        (unsigned)bb->Severity,
        (unsigned)baseline_us,
        (unsigned)bb->RttCurrentUs,
        (unsigned)bb->RttExcessUs,
        bb->Correlation,
        (unsigned)bb->LoadPps,
        (unsigned)bb->LoadBps,
        (long long)InterlockedCompareExchange64(&bb->TotalSamples, 0, 0),
        (long long)InterlockedCompareExchange64(&bb->TotalBbEvents, 0, 0),
        (long long)InterlockedCompareExchange64(&bb->TotalPathIssues, 0, 0),
        (long long)InterlockedCompareExchange64(&bb->TotalCleanTransitions, 0, 0));

    LeaveCriticalSection(&bb->Lock);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpBufferbloatTick(WDNP_BUFFERBLOAT *bb, UINT64 now_ms)
{
    static UINT64 last_recompute_ms = 0;
    static UINT64 last_log_ms = 0;

    if (!bb) return;

    /* recompute هر 500ms */
    if (last_recompute_ms == 0 ||
        (now_ms - last_recompute_ms) >= 500ULL) {
        last_recompute_ms = now_ms;

        EnterCriticalSection(&bb->Lock);
        npbb_recompute_state(bb, now_ms);
        LeaveCriticalSection(&bb->Lock);
    }

    /* log summary هر 10s (فقط اگه state چیز جالبی باشه) */
    if (last_log_ms != 0 && (now_ms - last_log_ms) < 10000ULL)
        return;
    last_log_ms = now_ms;

    EnterCriticalSection(&bb->Lock);
    {
        WDNP_BB_STATE s = bb->State;
        UINT32 baseline_us = npbb_p10(bb->BaselineRing, bb->BaselineCount);
        UINT32 excess = bb->RttExcessUs;
        double corr = bb->Correlation;
        UINT32 pps = bb->LoadPps;
        UINT8 sev = bb->Severity;
        LeaveCriticalSection(&bb->Lock);

        if (s == WDNP_BB_CLEAN) {
            WdxControlLogAt(CC_LOG_TRACE,
                "BB tick: state=clean baseline=%u us load=%u pps\n",
                (unsigned)baseline_us, (unsigned)pps);
        } else {
            WdxControlLogAt(CC_LOG_INFO,
                "BB tick: state=%s severity=%u baseline=%u us excess=%u us "
                "corr=%.2f load=%u pps\n",
                npbb_state_name(s), (unsigned)sev,
                (unsigned)baseline_us, (unsigned)excess,
                corr, (unsigned)pps);
        }
    }
}