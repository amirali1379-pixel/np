/*
 * windivert_np_adaptive.c
 *
 * NP Adaptive Brain — تصمیم‌گیر مرکزی.
 *
 * ورودی‌ها (Input) توسط core از RttTracker پر می‌شوند:
 *   RttMean / RttJitter / LossRate / ActiveFlows / ...
 *
 * خروجی‌ها (Output) توسط core خوانده می‌شوند:
 *   FecRatio / AckFrequency / DscpValue / QueueTargetMs / ...
 *
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_adaptive.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static double npadv_clamp_d(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static UINT8 npadv_clamp_u8(double v, UINT8 lo, UINT8 hi)
{
    if (v < (double)lo) return lo;
    if (v > (double)hi) return hi;
    return (UINT8)(v + 0.5);
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpAdaptiveInit(WDNP_ADAPTIVE *a, WDNP_CONFIG *cfg)
{
    if (!a || !cfg) return FALSE;

    WdnpZero(a, sizeof(*a));
    a->Cfg = cfg;

    /* Load thresholds from config */
    a->Thresholds.RttJitterHighMs = cfg->Adaptive.AdaptiveJitterHighMs > 0.0
        ? cfg->Adaptive.AdaptiveJitterHighMs : 30.0;
    a->Thresholds.RttJitterLowMs  = cfg->Adaptive.AdaptiveJitterLowMs > 0.0
        ? cfg->Adaptive.AdaptiveJitterLowMs  : 5.0;
    a->Thresholds.LossHighPct     = cfg->Adaptive.AdaptiveLossHighPct > 0.0
        ? cfg->Adaptive.AdaptiveLossHighPct  : 5.0;
    a->Thresholds.LossLowPct      = cfg->Adaptive.AdaptiveLossLowPct > 0.0
        ? cfg->Adaptive.AdaptiveLossLowPct   : 0.5;

    a->Thresholds.SpikeThresholdMs =
        (cfg->Adaptive.AdaptiveSpikeMultiplier > 0.0)
        ? (UINT32)(cfg->Adaptive.AdaptiveSpikeMultiplier * 100.0)
        : 300;

    a->Thresholds.SpikeDurationMs = cfg->Adaptive.AdaptiveSpikeDurationMs > 0
        ? cfg->Adaptive.AdaptiveSpikeDurationMs : 500;

    /* Initial output — safe defaults */
    a->Output.Quality         = WDNP_NET_AVERAGE;
    a->Output.Score           = 50;
    a->Output.FecRatio        = (UINT8)(cfg->AdaptiveFec.BaseRatio > 0
                                        ? cfg->AdaptiveFec.BaseRatio : 5);
    a->Output.AckFrequency    = (UINT8)(cfg->Adaptive.AdaptiveAckMinInterval > 0
                                        ? cfg->Adaptive.AdaptiveAckMinInterval : 1);
    a->Output.PacingRateBps   = 0;
    a->Output.CwndBytes       = 0;
    a->Output.QueueTargetMs   = 5;
    a->Output.DscpValue       = (UINT8)cfg->CoreOnly.UdpDefaultDscp;
    a->Output.EcnEnabled      = cfg->Adaptive.AdaptiveEcnReaction ? TRUE : FALSE;
    a->Output.AggressiveMode  = FALSE;
    a->Output.MtuCurrent      = cfg->PacketUtils.UdpMtu;
    a->Output.MssClamp        = cfg->PacketUtils.UdpMss;

    a->LastTickMs = WdnpNowMs();
    a->StartupMs  = a->LastTickMs;
    a->TuningMode = cfg->Adaptive.AdaptiveMode;

    InitializeCriticalSection(&a->Lock);
    return TRUE;
}

VOID WdnpAdaptiveDestroy(WDNP_ADAPTIVE *a)
{
    if (!a) return;
    DeleteCriticalSection(&a->Lock);
}

/* ============================================================ */
/* Per-event metric hooks (called from per-packet path)          */
/* ============================================================ */

VOID WdnpAdaptiveOnRttSample(WDNP_ADAPTIVE *a, double rtt_ms)
{
    if (!a || rtt_ms <= 0.0) return;
    if (rtt_ms > 10000.0) rtt_ms = 10000.0;

    EnterCriticalSection(&a->Lock);
    if (a->Input.RttMean == 0.0) {
        a->Input.RttMean = rtt_ms;
    } else {
        /* alpha = 0.05 → smooth */
        a->Input.RttMean = 0.95 * a->Input.RttMean + 0.05 * rtt_ms;
    }
    a->Input.RttSampleCount++;
    LeaveCriticalSection(&a->Lock);
}

VOID WdnpAdaptiveOnLoss(WDNP_ADAPTIVE *a, UINT32 lost)
{
    if (!a || lost == 0) return;
    EnterCriticalSection(&a->Lock);
    a->Input.LostPackets += lost;
    LeaveCriticalSection(&a->Lock);
}

VOID WdnpAdaptiveOnReorder(WDNP_ADAPTIVE *a)
{
    if (!a) return;
    EnterCriticalSection(&a->Lock);
    a->Input.ReorderedPkts++;
    LeaveCriticalSection(&a->Lock);
}

VOID WdnpAdaptiveOnEcnEcho(WDNP_ADAPTIVE *a)
{
    if (!a) return;
    EnterCriticalSection(&a->Lock);
    a->Input.EcnEchoCount++;
    LeaveCriticalSection(&a->Lock);
}

/* ============================================================ */
/* ★★ Extended — Fusion integration                              */
/* ============================================================ */

VOID WdnpAdaptiveSetFusionInput(WDNP_ADAPTIVE *a,
                                 double score,
                                 UINT32 verdict,
                                 UINT32 active_flags)
{
    if (!a) return;
    EnterCriticalSection(&a->Lock);
    a->Input.FusionAvailable   = TRUE;
    a->Input.FusionScore       = score;
    a->Input.FusionVerdict     = verdict;
    a->Input.FusionActiveFlags = active_flags;
    LeaveCriticalSection(&a->Lock);
}

VOID WdnpAdaptiveSetPreChangeHook(WDNP_ADAPTIVE *a,
                                   VOID (*hook)(VOID *ctx, const char *reason),
                                   VOID *ctx)
{
    if (!a) return;
    EnterCriticalSection(&a->Lock);
    a->PreChangeHook = hook;
    a->PreChangeCtx  = ctx;
    LeaveCriticalSection(&a->Lock);
}


/* ============================================================ */
/* Quality classification                                        */
/* ============================================================ */

static WDNP_NET_QUALITY npadv_classify(const WDNP_ADAPTIVE *a,
                                        double rtt,
                                        double jitter,
                                        double loss_pct)
{
    (void)a;

    /* Tiered ordering from worst to best */
    if (loss_pct > 10.0 || rtt > 300.0) return WDNP_NET_TERRIBLE;
    if (loss_pct > 5.0  || rtt > 200.0) return WDNP_NET_BAD;
    if (loss_pct > 2.0  || rtt > 100.0) return WDNP_NET_AVERAGE;
    if (loss_pct > 0.5  || rtt > 60.0 || jitter > 30.0) return WDNP_NET_GOOD;
    return WDNP_NET_EXCELLENT;
}

static UINT8 npadv_score(WDNP_NET_QUALITY q,
                          double rtt,
                          double jitter,
                          double loss_pct)
{
    int score;

    switch (q) {
    case WDNP_NET_TERRIBLE:  score = 10; break;
    case WDNP_NET_BAD:       score = 30; break;
    case WDNP_NET_AVERAGE:   score = 55; break;
    case WDNP_NET_GOOD:      score = 75; break;
    case WDNP_NET_EXCELLENT: score = 95; break;
    default:                 score = 50; break;
    }

    /* Fine-grained penalties */
    if (rtt > 100.0)    score -= (int)((rtt - 100.0) / 10.0);
    if (jitter > 20.0)  score -= (int)((jitter - 20.0) / 5.0);
    if (loss_pct > 1.0) score -= (int)((loss_pct - 1.0) * 3.0);

    if (score < 0)   score = 0;
    if (score > 100) score = 100;
    return (UINT8)score;
}

/* ============================================================ */
/* Decision logic per section                                    */
/* ============================================================ */

static UINT8 npadv_decide_fec(WDNP_ADAPTIVE *a,
                               WDNP_NET_QUALITY q,
                               UINT8 current)
{
    UINT8 lo = (UINT8)(a->Cfg->AdaptiveFec.MinRatio > 0
                       ? a->Cfg->AdaptiveFec.MinRatio : 1);
    UINT8 hi = (UINT8)(a->Cfg->AdaptiveFec.MaxRatio > 0
                       ? a->Cfg->AdaptiveFec.MaxRatio : 50);
    double inc = a->Cfg->Adaptive.AdaptiveFecIncreaseFactor > 0.0
                 ? a->Cfg->Adaptive.AdaptiveFecIncreaseFactor : 2.0;
    double dec = a->Cfg->Adaptive.AdaptiveFecDecayPerSec > 0.0
                 ? a->Cfg->Adaptive.AdaptiveFecDecayPerSec : 0.9;

    if (lo > hi) { UINT8 t = lo; lo = hi; hi = t; }

    switch (q) {
    case WDNP_NET_EXCELLENT:
        current = npadv_clamp_u8((double)current * dec, lo, hi);
        break;
    case WDNP_NET_GOOD:
        current = npadv_clamp_u8((double)current * 0.95, lo, hi);
        break;
    case WDNP_NET_AVERAGE:
        /* stay put */
        break;
    case WDNP_NET_BAD:
        current = npadv_clamp_u8((double)current * inc, lo, hi);
        break;
    case WDNP_NET_TERRIBLE:
        current = npadv_clamp_u8((double)current * inc * 1.2, lo, hi);
        break;
    }

    if (current < lo) current = lo;
    if (current > hi) current = hi;
    return current;
}

static UINT8 npadv_decide_ack(WDNP_ADAPTIVE *a,
                               WDNP_NET_QUALITY q,
                               UINT8 current)
{
    UINT8 lo = (UINT8)(a->Cfg->Adaptive.AdaptiveAckMinInterval > 0
                       ? a->Cfg->Adaptive.AdaptiveAckMinInterval : 1);
    UINT8 hi = (UINT8)(a->Cfg->Adaptive.AdaptiveAckMaxInterval > 0
                       ? a->Cfg->Adaptive.AdaptiveAckMaxInterval : 8);
    (void)current;

    if (lo > hi) { UINT8 t = lo; lo = hi; hi = t; }

    switch (q) {
    case WDNP_NET_EXCELLENT:
        return hi;
    case WDNP_NET_GOOD:
        return (UINT8)((lo + hi) / 2);
    case WDNP_NET_AVERAGE:
        return lo;
    case WDNP_NET_BAD:
    case WDNP_NET_TERRIBLE:
        return lo;
    default:
        return lo;
    }
}

static UINT8 npadv_decide_dscp(WDNP_ADAPTIVE *a, WDNP_NET_QUALITY q)
{
    switch (q) {
    case WDNP_NET_TERRIBLE:
    case WDNP_NET_BAD:
    case WDNP_NET_AVERAGE:
        return (UINT8)(a->Cfg->Adaptive.AdaptiveDscpInBadNet > 63
                       ? 46 : a->Cfg->Adaptive.AdaptiveDscpInBadNet);
    default:
        return (UINT8)(a->Cfg->Adaptive.AdaptiveDscpInGoodNet > 63
                       ? 0 : a->Cfg->Adaptive.AdaptiveDscpInGoodNet);
    }
}

/* ============================================================ */
/* Tick — main decision loop                                     */
/* ============================================================ */

VOID WdnpAdaptiveTick(WDNP_ADAPTIVE *a, UINT64 now_ms)
{
    UINT64 elapsed;
    UINT32 tick_ms;
    double rtt, jitter, loss, loss_pct;
    WDNP_NET_QUALITY quality;
    UINT8 score;
    UINT8 new_fec, new_ack, new_dscp;
    BOOL aggressive;

    if (!a) return;

    /* Manual mode → do nothing */
    if (a->TuningMode == 1) return;

    tick_ms = a->Cfg->Adaptive.AdaptiveTickMs > 0
              ? a->Cfg->Adaptive.AdaptiveTickMs : 10;

    elapsed = now_ms - a->LastTickMs;
    if (elapsed < tick_ms) return;

    a->LastTickMs = now_ms;

    /* ---- Snapshot Input (under lock) ---- */
    EnterCriticalSection(&a->Lock);
    rtt    = a->Input.RttMean;
    jitter = a->Input.RttJitter;
    loss   = a->Input.LossRate;
    LeaveCriticalSection(&a->Lock);

    /* Warm-up period: don't act during first N seconds */
    if ((now_ms - a->StartupMs) <
        (UINT64)a->Cfg->Adaptive.AdaptiveWarmupSec * 1000ULL) {
        return;
    }

    /* loss_pct could come in 0..1 or 0..100 depending on caller.
     * Normalize: if loss <= 1.0, treat as fraction → percent */
    loss_pct = (loss <= 1.0) ? (loss * 100.0) : loss;

    /* ---- Classify ---- */
    /* ★★ اگه Fusion فعاله، از verdict اون استفاده کن */
    EnterCriticalSection(&a->Lock);
    {
        BOOL have_fusion = a->Input.FusionAvailable;
        UINT32 fv = a->Input.FusionVerdict;
        double fs = a->Input.FusionScore;
        LeaveCriticalSection(&a->Lock);

        if (have_fusion) {
            switch (fv) {
            case 4: quality = WDNP_NET_TERRIBLE; break;
            case 3: quality = WDNP_NET_BAD;      break;
            case 2: quality = WDNP_NET_AVERAGE;  break;
            case 1: quality = WDNP_NET_GOOD;     break;
            default: quality = WDNP_NET_EXCELLENT; break;
            }
            /* score از Fusion، ولی معکوس (score پایین = کیفیت بهتر) */
            score = (UINT8)(100.0 - fs);
            if (fs > 100.0) score = 0;
        } else {
            quality = npadv_classify(a, rtt, jitter, loss_pct);
            score   = npadv_score(quality, rtt, jitter, loss_pct);
        }
    }

    /* ---- Decide ---- */
    new_fec  = npadv_decide_fec(a, quality, a->Output.FecRatio);
    new_ack  = npadv_decide_ack(a, quality, a->Output.AckFrequency);
    new_dscp = npadv_decide_dscp(a, quality);

    aggressive = (score >= (UINT8)(a->Cfg->Adaptive.AdaptiveAggressiveThreshold > 100
                                   ? 90 : a->Cfg->Adaptive.AdaptiveAggressiveThreshold));

    /* ★★ PreChange hook — قبل از تغییرات */
    {
        VOID (*hook)(VOID *ctx, const char *reason) = NULL;
        VOID *hook_ctx = NULL;

        EnterCriticalSection(&a->Lock);
        hook     = a->PreChangeHook;
        hook_ctx = a->PreChangeCtx;
        LeaveCriticalSection(&a->Lock);

        if (hook) {
            /* فقط اگه FEC یا DSCP داره عوض می‌شه */
            if (new_fec != a->Output.FecRatio) {
                hook(hook_ctx, "adaptive_fec_change");
            } else if (new_dscp != a->Output.DscpValue) {
                hook(hook_ctx, "adaptive_dscp_change");
            }
        }
    }

    /* ---- Commit Outputs (under lock) ---- */
    EnterCriticalSection(&a->Lock);

    a->Output.Quality        = quality;
    a->Output.Score          = score;
    a->Output.FecRatio       = new_fec;
    a->Output.AckFrequency   = new_ack;
    a->Output.DscpValue      = new_dscp;
    a->Output.AggressiveMode = aggressive;
    a->Output.EcnEnabled     = a->Cfg->Adaptive.AdaptiveEcnReaction ? TRUE : FALSE;

    /* Queue target: tighter when network is healthy */
    switch (quality) {
    case WDNP_NET_EXCELLENT: a->Output.QueueTargetMs = 3;  break;
    case WDNP_NET_GOOD:      a->Output.QueueTargetMs = 4;  break;
    case WDNP_NET_AVERAGE:   a->Output.QueueTargetMs = 5;  break;
    case WDNP_NET_BAD:       a->Output.QueueTargetMs = 10; break;
    case WDNP_NET_TERRIBLE:  a->Output.QueueTargetMs = 20; break;
    }

    /* MTU/MSS reflect the config at runtime */
    a->Output.MtuCurrent = a->Cfg->PacketUtils.UdpMtu;
    a->Output.MssClamp   = a->Cfg->PacketUtils.UdpMss;

    LeaveCriticalSection(&a->Lock);
}

/* ============================================================ */
/* JSON diagnostics                                              */
/* ============================================================ */

char *WdnpAdaptiveStatsJson(WDNP_ADAPTIVE *a)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;

    if (!a) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&a->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"quality\":%d,"
        "\"score\":%u,"
        "\"fec_ratio\":%u,"
        "\"ack_freq\":%u,"
        "\"dscp\":%u,"
        "\"queue_target_ms\":%u,"
        "\"aggressive\":%s,"
        "\"ecn_enabled\":%s,"
        "\"tuning_mode\":%u,"
        "\"rtt_mean_ms\":%.2f,"
        "\"rtt_jitter_ms\":%.2f,"
        "\"rtt_samples\":%u,"
        "\"loss_rate\":%.4f,"
        "\"lost_packets\":%llu,"
        "\"sent_packets\":%llu,"
        "\"reordered\":%llu,"
        "\"ecn_echo_count\":%llu,"
        "\"active_flows\":%u"
        "}",
        (int)a->Output.Quality,
        (unsigned)a->Output.Score,
        (unsigned)a->Output.FecRatio,
        (unsigned)a->Output.AckFrequency,
        (unsigned)a->Output.DscpValue,
        (unsigned)a->Output.QueueTargetMs,
        a->Output.AggressiveMode ? "true" : "false",
        a->Output.EcnEnabled ? "true" : "false",
        (unsigned)a->TuningMode,
        a->Input.RttMean,
        a->Input.RttJitter,
        (unsigned)a->Input.RttSampleCount,
        a->Input.LossRate,
        (unsigned long long)a->Input.LostPackets,
        (unsigned long long)a->Input.SentPackets,
        (unsigned long long)a->Input.ReorderedPkts,
        (unsigned long long)a->Input.EcnEchoCount,
        (unsigned)a->Input.ActiveFlows);
    LeaveCriticalSection(&a->Lock);

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}