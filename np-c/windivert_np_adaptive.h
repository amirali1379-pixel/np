/*
 * windivert_np_adaptive.h
 *
 * NP Adaptive Brain — تصمیم‌گیر مرکزی.
 *
 * هر 10ms اجرا می‌شود، از تمام زیرسیستم‌ها متریک می‌گیرد،
 * و پارامترهای runtime را به‌صورت پویا تنظیم می‌کند.
 *
 * هیچ بسته‌ای مصرف نمی‌کند — فقط تصمیم می‌گیرد.
 */

#ifndef __WINDIVERT_NP_ADAPTIVE_H
#define __WINDIVERT_NP_ADAPTIVE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Network Quality Score — 0 (بد) تا 100 (عالی)                 */
/* ============================================================ */

typedef enum {
    WDNP_NET_TERRIBLE = 0,    /* loss > 10% یا rtt > 300ms */
    WDNP_NET_BAD      = 1,    /* loss > 5% یا rtt > 200ms */
    WDNP_NET_AVERAGE  = 2,    /* loss > 2% یا rtt > 100ms */
    WDNP_NET_GOOD     = 3,    /* loss > 0.5% یا rtt > 60ms */
    WDNP_NET_EXCELLENT= 4,    /* همه چیز تمیز */
} WDNP_NET_QUALITY;

/* ============================================================ */
/* Brain — هسته مرکزی                                           */
/* ============================================================ */

typedef struct WDNP_ADAPTIVE {
    WDNP_CONFIG        *Cfg;

    /* ورودی‌ها — هر tick از زیرسیستم‌ها پر می‌شود */
    struct {
        double  RttMean;          /* میانگین RTT (ms) */
        double  RttJitter;        /* انحراف معیار RTT */
        double  RttLastSpike;     /* آخرین spike (ms) */
        UINT32  RttSampleCount;

        double  LossRate;         /* 0.0 .. 1.0 */
        double  LossRate1m;       /* میانگین 1 دقیقه */
        UINT64  LostPackets;
        UINT64  SentPackets;

        double  ReorderRate;
        UINT64  DuplicatePkts;
        UINT64  ReorderedPkts;

        double  EcnMarkRate;      /* نسبت بسته‌های ECN-marked */
        UINT64  EcnEchoCount;

        UINT32  ActiveFlows;
        UINT32  RealtimeFlows;
        UINT32  GamingFlows;

        UINT32  BtlBwBps;         /* bottleneck bandwidth (BBR) */
        UINT32  RtPropMs;         /* min RTT دیده‌شده */

        /* ★★ Extended: Fusion inputs */
        BOOL    FusionAvailable;
        double  FusionScore;       /* 0..100 */
        UINT32  FusionVerdict;     /* 0..4 */
        UINT32  FusionActiveFlags; /* bitmask */
    } Input;

    /* خروجی‌ها — تصمیمات runtime */
    struct {
        WDNP_NET_QUALITY Quality;
        UINT8            Score;          /* 0..100 */

        UINT8            FecRatio;       /* پویا: 0..50 */
        UINT8            AckFrequency;   /* هر چند بسته یک ACK */

        UINT32           PacingRateBps;
        UINT32           CwndBytes;
        UINT32           QueueTargetMs;  /* CoDel target */

        UINT8            DscpValue;      /* پویا: 0..63 */
        BOOL             EcnEnabled;
        BOOL             AggressiveMode; /* وقتی network عالیه */

        UINT16           MtuCurrent;
        UINT16           MssClamp;
    } Output;

    /* State */
    UINT64          LastTickMs;
    UINT64          StartupMs;
    UINT32          TuningMode;      /* 0=auto, 1=manual, 2=competitive */

    /* تصمیم‌گیری - آستانه‌ها از config */
    struct {
        double  RttJitterHighMs;
        double  RttJitterLowMs;
        double  LossHighPct;
        double  LossLowPct;
        UINT32  SpikeThresholdMs;
        UINT32  SpikeDurationMs;
    } Thresholds;

    /* ★★ Rollback hook — قبل از تغییرات اصلی */
    VOID   (*PreChangeHook)(VOID *ctx, const char *reason);
    VOID    *PreChangeCtx;

    CRITICAL_SECTION Lock;
} WDNP_ADAPTIVE;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL WdnpAdaptiveInit(WDNP_ADAPTIVE *a, WDNP_CONFIG *cfg);
VOID WdnpAdaptiveDestroy(WDNP_ADAPTIVE *a);

/*
 * ورودی‌ها را از زیرسیستم‌ها می‌گیرد و تصمیم می‌گیرد.
 * هر 10ms از tick فراخوانی می‌شود.
 */
VOID WdnpAdaptiveTick(WDNP_ADAPTIVE *a, UINT64 now_ms);

/*
 * از per-packet path صدا زده می‌شود — متریک‌های آنی.
 */
VOID WdnpAdaptiveOnRttSample(WDNP_ADAPTIVE *a, double rtt_ms);
VOID WdnpAdaptiveOnLoss(WDNP_ADAPTIVE *a, UINT32 lost);
VOID WdnpAdaptiveOnReorder(WDNP_ADAPTIVE *a);
VOID WdnpAdaptiveOnEcnEcho(WDNP_ADAPTIVE *a);


/* ★★ Extended — Fusion integration */
VOID WdnpAdaptiveSetFusionInput(WDNP_ADAPTIVE *a,
                                 double score,
                                 UINT32 verdict,
                                 UINT32 active_flags);

/* ★★ Extended — PreChange hook (برای Rollback) */
VOID WdnpAdaptiveSetPreChangeHook(WDNP_ADAPTIVE *a,
                                   VOID (*hook)(VOID *ctx, const char *reason),
                                   VOID *ctx);

/* برای دسترسی سریع از core */
static __inline WDNP_NET_QUALITY
WdnpAdaptiveQuality(const WDNP_ADAPTIVE *a)
{
    return a ? a->Output.Quality : WDNP_NET_AVERAGE;
}

static __inline UINT8
WdnpAdaptiveFecRatio(const WDNP_ADAPTIVE *a)
{
    return a ? a->Output.FecRatio : 0;
}

/* JSON برای نمایش */
char *WdnpAdaptiveStatsJson(WDNP_ADAPTIVE *a);

#ifdef __cplusplus
}
#endif
#endif