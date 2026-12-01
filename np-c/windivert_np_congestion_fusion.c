/*
 * windivert_np_congestion_fusion.c
 *
 * ★ Congestion Signal Fusion — implementation ★
 *
 * الگوریتم:
 *   1. هر signal خام به [0..1] نرمال می‌شه:
 *        normalized = clamp(raw / threshold, 0, 1)
 *   2. هر signal با وزنش ضرب می‌شه:
 *        contribution = normalized * weight
 *   3. score = weighted_sum / sum_of_weights × 100
 *      ولی با تأکید روی قوی‌ترین سیگنال:
 *        score = max(weighted_avg, max_single × 0.8) × 100
 *      این باعث می‌شه یک سیگنال قوی تنها هم بتونه verdict بالا بده.
 *   4. verdict بر اساس score:
 *        < 20  → NONE
 *        < 40  → MILD
 *        < 60  → MODERATE
 *        < 80  → SEVERE
 *        ≥ 80  → CRITICAL
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_congestion_fusion.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static double npcf_clamp01(double v)
{
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static double npcf_safe_div(double num, double denom)
{
    if (denom <= 0.0) return 0.0;
    return num / denom;
}

static const char *npcf_source_name(UINT32 src)
{
    switch (src) {
    case WDNP_CF_SRC_RTT:               return "rtt";
    case WDNP_CF_SRC_JITTER:            return "jitter";
    case WDNP_CF_SRC_LOSS:              return "loss";
    case WDNP_CF_SRC_ECN:               return "ecn";
    case WDNP_CF_SRC_QUEUE_DEPTH:       return "queue";
    case WDNP_CF_SRC_BUFFERBLOAT:       return "bufferbloat";
    case WDNP_CF_SRC_ACK_COMPRESS:      return "ack_compress";
    case WDNP_CF_SRC_TCP_RETX:          return "tcp_retx";
    case WDNP_CF_SRC_REORDER:           return "reorder";
    case WDNP_CF_SRC_SHAPER_THROTTLE:   return "shaper_throttle";
    default:                            return "unknown";
    }
}

static const char *npcf_verdict_name(WDNP_CF_VERDICT v)
{
    switch (v) {
    case WDNP_CF_VERDICT_NONE:      return "none";
    case WDNP_CF_VERDICT_MILD:      return "mild";
    case WDNP_CF_VERDICT_MODERATE:  return "moderate";
    case WDNP_CF_VERDICT_SEVERE:    return "severe";
    case WDNP_CF_VERDICT_CRITICAL:  return "critical";
    default:                        return "unknown";
    }
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpCongestionFusionInit(WDNP_CONGESTION_FUSION *cf,
                               WDNP_CONFIG *cfg)
{
    if (!cf || !cfg) return FALSE;

    WdnpZero(cf, sizeof(*cf));
    cf->Cfg = cfg;

    /* ---- وزن‌های پیش‌فرض (قابل override توسط config) ---- */
    /* در آینده config می‌تونه اینا رو تغییر بده */
    cf->WeightRtt           = 1.5;   /* RTT مهم‌ترین سیگنال */
    cf->WeightJitter        = 1.0;
    cf->WeightLoss          = 1.8;   /* loss خیلی مهم */
    cf->WeightEcn           = 1.2;
    cf->WeightQueue         = 0.8;
    cf->WeightBufferbloat   = 1.6;
    cf->WeightAckc          = 0.5;
	cf->WeightTcpRetx       = 0.6;
    cf->WeightReorder       = 0.1;
    cf->WeightShaper        = 0.9;

    /* ---- آستانه‌های خام ---- */
    cf->RttHighMs           = 200.0;
    cf->JitterHighMs        = 40.0;
    cf->LossHighPct         = 5.0;
    cf->EcnHighPct          = 10.0;
    cf->QueueHighDepth      = 64.0;
    cf->BufferbloatHigh     = 1.0;   /* severity 0..100 → 1.0=100 */
    cf->AckcHigh            = 0.5;
	cf->TcpRetxHighPct      = 25.0;
    cf->ReorderHighPct      = 3.0;
    cf->ShaperHighPct       = 50.0;

    cf->Verdict             = WDNP_CF_VERDICT_NONE;
    cf->PreviousVerdict     = WDNP_CF_VERDICT_NONE;
    cf->LastUpdateMs        = WdnpNowMs();

    /* مقادیر اولیه‌ی weights در signals */
    {
        UINT32 i;
        cf->Signals[WDNP_CF_SRC_RTT].Weight             = cf->WeightRtt;
        cf->Signals[WDNP_CF_SRC_JITTER].Weight          = cf->WeightJitter;
        cf->Signals[WDNP_CF_SRC_LOSS].Weight            = cf->WeightLoss;
        cf->Signals[WDNP_CF_SRC_ECN].Weight             = cf->WeightEcn;
        cf->Signals[WDNP_CF_SRC_QUEUE_DEPTH].Weight     = cf->WeightQueue;
        cf->Signals[WDNP_CF_SRC_BUFFERBLOAT].Weight     = cf->WeightBufferbloat;
        cf->Signals[WDNP_CF_SRC_ACK_COMPRESS].Weight    = cf->WeightAckc;
        cf->Signals[WDNP_CF_SRC_TCP_RETX].Weight        = cf->WeightTcpRetx;
        cf->Signals[WDNP_CF_SRC_REORDER].Weight         = cf->WeightReorder;
        cf->Signals[WDNP_CF_SRC_SHAPER_THROTTLE].Weight = cf->WeightShaper;
        for (i = 0; i < WDNP_CF_SRC_COUNT; i++) {
            cf->Signals[i].LastUpdateMs = cf->LastUpdateMs;
        }
    }

    InitializeCriticalSection(&cf->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "CF init: rtt_th=%.0f jitter_th=%.0f loss_th=%.2f%% "
        "bb_th=%.2f retx_th=%.2f%%\n",
        cf->RttHighMs, cf->JitterHighMs, cf->LossHighPct,
        cf->BufferbloatHigh, cf->TcpRetxHighPct);

    return TRUE;
}

VOID WdnpCongestionFusionDestroy(WDNP_CONGESTION_FUSION *cf)
{
    if (!cf) return;
    DeleteCriticalSection(&cf->Lock);
}

/* ============================================================ */
/* Update signal                                                 */
/* ============================================================ */

VOID WdnpCongestionFusionUpdate(WDNP_CONGESTION_FUSION *cf,
                                 WDNP_CF_SOURCE src,
                                 double raw_value,
                                 UINT64 now_ms)
{
    WDNP_CF_SIGNAL *sig;
    double threshold = 0.0;
    double normalized;

    if (!cf) return;
    if (src >= WDNP_CF_SRC_COUNT) return;

    EnterCriticalSection(&cf->Lock);

    sig = &cf->Signals[src];
    sig->Raw           = raw_value;
    sig->LastUpdateMs  = now_ms;

    /* انتخاب threshold */
    switch (src) {
    case WDNP_CF_SRC_RTT:              threshold = cf->RttHighMs; break;
    case WDNP_CF_SRC_JITTER:           threshold = cf->JitterHighMs; break;
    case WDNP_CF_SRC_LOSS:             threshold = cf->LossHighPct; break;
    case WDNP_CF_SRC_ECN:              threshold = cf->EcnHighPct; break;
    case WDNP_CF_SRC_QUEUE_DEPTH:      threshold = cf->QueueHighDepth; break;
    case WDNP_CF_SRC_BUFFERBLOAT:      threshold = cf->BufferbloatHigh; break;
    case WDNP_CF_SRC_ACK_COMPRESS:     threshold = cf->AckcHigh; break;
    case WDNP_CF_SRC_TCP_RETX:         threshold = cf->TcpRetxHighPct; break;
    case WDNP_CF_SRC_REORDER:          threshold = cf->ReorderHighPct; break;
    case WDNP_CF_SRC_SHAPER_THROTTLE:  threshold = cf->ShaperHighPct; break;
    default: threshold = 1.0; break;
    }

    if (threshold <= 0.0) threshold = 1.0;

    /* normalization: clamp(raw/threshold, 0..1) */
    normalized = npcf_clamp01(npcf_safe_div(raw_value, threshold));

    sig->Normalized   = normalized;
    sig->Contribution = normalized * sig->Weight;

    InterlockedIncrement64(&cf->TotalUpdates);

    LeaveCriticalSection(&cf->Lock);
}

/* ============================================================ */
/* Recompute score                                               */
/* ============================================================ */

VOID WdnpCongestionFusionRecompute(WDNP_CONGESTION_FUSION *cf,
                                    UINT64 now_ms)
{
    UINT32 i;
    double weighted_sum = 0.0;
    double weight_total = 0.0;
    double max_contribution = 0.0;
    UINT32 max_idx = 0;
    UINT32 active_flags = 0;
    double weighted_avg;
    double score;
    WDNP_CF_VERDICT new_verdict;
    INT8 new_trend = 0;

    if (!cf) return;

    EnterCriticalSection(&cf->Lock);

    /* ---- aggregate ---- */
    for (i = 0; i < WDNP_CF_SRC_COUNT; i++) {
        WDNP_CF_SIGNAL *sig = &cf->Signals[i];

        /* فقط سیگنال‌های تازه (30s) */
        if (sig->LastUpdateMs != 0 &&
            (now_ms - sig->LastUpdateMs) < 30000ULL) {

            weighted_sum += sig->Contribution;
            weight_total += sig->Weight;

            if (sig->Contribution > max_contribution) {
                max_contribution = sig->Contribution;
                max_idx = i;
            }

            /* flag active اگه normalized > 0.2 */
            if (sig->Normalized > 0.2) {
                active_flags |= (1u << i);
            }
        }
    }

    if (weight_total <= 0.0) {
        cf->Score = 0.0;
        cf->Verdict = WDNP_CF_VERDICT_NONE;
        cf->ActiveFlags = 0;
        LeaveCriticalSection(&cf->Lock);
        return;
    }

    weighted_avg = weighted_sum / weight_total;

    /* emphasize قوی‌ترین سیگنال */
    score = weighted_avg;
    {
        /* ★ کاهش از 0.8 به 0.5 — جلوگیری از غلبه یه سیگنال واحد */
        double max_emphasized = max_contribution * 0.5;
        if (max_emphasized > score) score = max_emphasized;
    }
    score *= 100.0;   /* به [0..100] */

    if (score > 100.0) score = 100.0;

    /* ---- verdict ---- */
    if (score < 20.0)      new_verdict = WDNP_CF_VERDICT_NONE;
    else if (score < 40.0) new_verdict = WDNP_CF_VERDICT_MILD;
    else if (score < 60.0) new_verdict = WDNP_CF_VERDICT_MODERATE;
    else if (score < 80.0) new_verdict = WDNP_CF_VERDICT_SEVERE;
    else                   new_verdict = WDNP_CF_VERDICT_CRITICAL;

    /* ---- trend ---- */
    if (cf->HistCount >= 8) {
        UINT8 half = cf->HistCount / 2;
        double first_sum = 0, second_sum = 0;
        UINT8 j;

        for (j = 0; j < half; j++) {
            UINT8 idx = (UINT8)((cf->HistIdx + 32 - cf->HistCount + j) % 32);
            first_sum += cf->ScoreHistory[idx];
        }
        for (j = half; j < cf->HistCount; j++) {
            UINT8 idx = (UINT8)((cf->HistIdx + 32 - cf->HistCount + j) % 32);
            second_sum += cf->ScoreHistory[idx];
        }

        {
            double first_mean  = first_sum / (double)half;
            double second_mean = second_sum / (double)(cf->HistCount - half);
            double delta = (second_mean - first_mean) / (first_mean + 1.0);

            if (delta > 0.10)       new_trend = 1;
            else if (delta < -0.10) new_trend = -1;
        }
    }

    /* push to history */
    cf->ScoreHistory[cf->HistIdx] = score;
    cf->HistIdx = (UINT8)((cf->HistIdx + 1) % 32);
    if (cf->HistCount < 32) cf->HistCount++;

    /* ---- commit ---- */
    cf->Score       = score;
    cf->Verdict     = new_verdict;
    cf->ActiveFlags = active_flags;
    cf->TopSource   = max_idx;
    cf->Trend       = new_trend;
    cf->LastUpdateMs = now_ms;

    /* ---- verdict transition log ---- */
    if (new_verdict != cf->PreviousVerdict) {
        cf->PreviousVerdict = new_verdict;
        cf->LastVerdictChangeMs = now_ms;
        InterlockedIncrement64(&cf->TotalVerdictChanges);

        WdxControlLogAt(CC_LOG_INFO,
            "CF verdict: %s (score=%.1f top=%s flags=0x%x)\n",
            npcf_verdict_name(new_verdict),
            score,
            npcf_source_name(max_idx),
            (unsigned)active_flags);
    }

    LeaveCriticalSection(&cf->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

double WdnpCongestionFusionGetScore(WDNP_CONGESTION_FUSION *cf)
{
    double v;
    if (!cf) return 0.0;
    EnterCriticalSection(&cf->Lock);
    v = cf->Score;
    LeaveCriticalSection(&cf->Lock);
    return v;
}

WDNP_CF_VERDICT WdnpCongestionFusionGetVerdict(WDNP_CONGESTION_FUSION *cf)
{
    WDNP_CF_VERDICT v;
    if (!cf) return WDNP_CF_VERDICT_NONE;
    EnterCriticalSection(&cf->Lock);
    v = cf->Verdict;
    LeaveCriticalSection(&cf->Lock);
    return v;
}

UINT32 WdnpCongestionFusionGetActiveFlags(WDNP_CONGESTION_FUSION *cf)
{
    UINT32 v;
    if (!cf) return 0;
    EnterCriticalSection(&cf->Lock);
    v = cf->ActiveFlags;
    LeaveCriticalSection(&cf->Lock);
    return v;
}

UINT32 WdnpCongestionFusionGetTopSource(WDNP_CONGESTION_FUSION *cf)
{
    UINT32 v;
    if (!cf) return 0;
    EnterCriticalSection(&cf->Lock);
    v = cf->TopSource;
    LeaveCriticalSection(&cf->Lock);
    return v;
}

INT8 WdnpCongestionFusionGetTrend(WDNP_CONGESTION_FUSION *cf)
{
    INT8 v;
    if (!cf) return 0;
    EnterCriticalSection(&cf->Lock);
    v = cf->Trend;
    LeaveCriticalSection(&cf->Lock);
    return v;
}

UINT8 WdnpCongestionFusionGetSeverity(WDNP_CONGESTION_FUSION *cf)
{
    UINT8 v;
    if (!cf) return 0;
    EnterCriticalSection(&cf->Lock);
    v = (cf->Score > 100.0) ? 100 : (UINT8)cf->Score;
    LeaveCriticalSection(&cf->Lock);
    return v;
}

/* ============================================================ */
/* Reset                                                         */
/* ============================================================ */

VOID WdnpCongestionFusionReset(WDNP_CONGESTION_FUSION *cf)
{
    UINT32 i;

    if (!cf) return;

    EnterCriticalSection(&cf->Lock);

    for (i = 0; i < WDNP_CF_SRC_COUNT; i++) {
        cf->Signals[i].Raw          = 0.0;
        cf->Signals[i].Normalized   = 0.0;
        cf->Signals[i].Contribution = 0.0;
        cf->Signals[i].LastUpdateMs = 0;
    }
    cf->Score       = 0.0;
    cf->Verdict     = WDNP_CF_VERDICT_NONE;
    cf->PreviousVerdict = WDNP_CF_VERDICT_NONE;
    cf->ActiveFlags = 0;
    cf->TopSource   = 0;
    cf->Trend       = 0;
    cf->HistIdx     = 0;
    cf->HistCount   = 0;
    WdnpZero(cf->ScoreHistory, sizeof(cf->ScoreHistory));

    LeaveCriticalSection(&cf->Lock);

    WdxControlLogAt(CC_LOG_INFO, "CF reset\n");
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpCongestionFusionStatsJson(WDNP_CONGESTION_FUSION *cf)
{
    char *buf;
    SIZE_T cap = 2048;
    int n;

    if (!cf) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&cf->Lock);

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"score\":%.2f,"
        "\"verdict\":\"%s\","
        "\"trend\":%d,"
        "\"active_flags\":%u,"
        "\"top_source\":\"%s\","
        "\"updates\":%lld,"
        "\"verdict_changes\":%lld,"
        "\"signals\":{"
          "\"rtt\":%.3f,"
          "\"jitter\":%.3f,"
          "\"loss\":%.3f,"
          "\"ecn\":%.3f,"
          "\"queue\":%.3f,"
          "\"bufferbloat\":%.3f,"
          "\"ack_compress\":%.3f,"
          "\"tcp_retx\":%.3f,"
          "\"reorder\":%.3f,"
          "\"shaper\":%.3f"
        "}"
        "}",
        cf->Score,
        npcf_verdict_name(cf->Verdict),
        (int)cf->Trend,
        (unsigned)cf->ActiveFlags,
        npcf_source_name(cf->TopSource),
        (long long)InterlockedCompareExchange64(&cf->TotalUpdates, 0, 0),
        (long long)InterlockedCompareExchange64(&cf->TotalVerdictChanges, 0, 0),
        cf->Signals[WDNP_CF_SRC_RTT].Normalized,
        cf->Signals[WDNP_CF_SRC_JITTER].Normalized,
        cf->Signals[WDNP_CF_SRC_LOSS].Normalized,
        cf->Signals[WDNP_CF_SRC_ECN].Normalized,
        cf->Signals[WDNP_CF_SRC_QUEUE_DEPTH].Normalized,
        cf->Signals[WDNP_CF_SRC_BUFFERBLOAT].Normalized,
        cf->Signals[WDNP_CF_SRC_ACK_COMPRESS].Normalized,
        cf->Signals[WDNP_CF_SRC_TCP_RETX].Normalized,
        cf->Signals[WDNP_CF_SRC_REORDER].Normalized,
        cf->Signals[WDNP_CF_SRC_SHAPER_THROTTLE].Normalized);

    LeaveCriticalSection(&cf->Lock);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpCongestionFusionTick(WDNP_CONGESTION_FUSION *cf, UINT64 now_ms)
{
    static UINT64 last_recompute_ms = 0;
    static UINT64 last_log_ms = 0;

    if (!cf) return;

    /* recompute هر 200ms */
    if (last_recompute_ms == 0 ||
        (now_ms - last_recompute_ms) >= 200ULL) {
        last_recompute_ms = now_ms;
        WdnpCongestionFusionRecompute(cf, now_ms);
    }

    /* log summary هر 10s */
    if (last_log_ms != 0 && (now_ms - last_log_ms) < 10000ULL)
        return;
    last_log_ms = now_ms;

    EnterCriticalSection(&cf->Lock);
    {
        double score = cf->Score;
        WDNP_CF_VERDICT v = cf->Verdict;
        INT8 trend = cf->Trend;
        UINT32 top = cf->TopSource;
        UINT32 flags = cf->ActiveFlags;

        if (v == WDNP_CF_VERDICT_NONE) {
            WdxControlLogAt(CC_LOG_TRACE,
                "CF tick: score=%.1f verdict=none trend=%d\n",
                score, (int)trend);
        } else {
            WdxControlLogAt(CC_LOG_INFO,
                "CF tick: score=%.1f verdict=%s trend=%d top=%s flags=0x%x\n",
                score, npcf_verdict_name(v), (int)trend,
                npcf_source_name(top), (unsigned)flags);
        }
    }
    LeaveCriticalSection(&cf->Lock);
}