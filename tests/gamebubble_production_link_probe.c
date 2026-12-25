#define UNICODE
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "windivert_np_gamebubble.h"
#include "windivert_np_core.h"
#include "windivert_np_rtt.h"

UINT64 WdnpGameBubbleTestL2DispatchCount(VOID);

BOOL WdnpGameBubbleTestLegacyShadowStep(const WDNP_CFG_GAME_BUBBLE *, const WDNP_FLOW_KEY *, UINT8, UINT64, WDNP_GB_L2_LEGACY_STATE *, double *);
BOOL WdnpGameBubbleTestL2EffectiveConfig(const WDNP_CFG_GAME_BUBBLE *, WDNP_CFG_GAME_BUBBLE *);
BOOL WdnpGameBubbleTestL2UnionResetDirection(BOOL outbound);

VOID WdnpCopy(PVOID d, const VOID *s, SIZE_T n) { memcpy(d, s, n); }
UINT32 WdnpBe32(const UINT8 *p) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
}
VOID WdnpRttOnSample(WDNP_RTT_TRACKER *tracker, const WDNP_FLOW_KEY *key,
                     double rtt_ms, UINT64 now_ms) {
    (void)tracker; (void)key; (void)rtt_ms; (void)now_ms;
}
VOID WdnpZero(PVOID p, SIZE_T n) { memset(p, 0, n); }
/* Virtual clock shared by the production-linked deterministic replay. */
UINT64 WdnpGameBubbleReplayNowUs = 1;
UINT64 WdnpNowMs(VOID) {
    return WdnpGameBubbleReplayNowUs == 1u ? 1u :
           WdnpGameBubbleReplayNowUs / 1000ULL;
}
UINT64 WdnpNowUs(VOID) { return WdnpGameBubbleReplayNowUs; }
UINT64 WDNPNowUs(VOID) { return WdnpGameBubbleReplayNowUs; }
UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *key) {
    const unsigned char *p = (const unsigned char *)key;
    UINT32 h = 2166136261u;
    SIZE_T i;
    for (i = 0; i < sizeof(*key); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}
BOOL WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b) {
    return memcmp(a, b, sizeof(*a)) == 0;
}
BOOL WdnpRttGet(WDNP_RTT_TRACKER *tracker, const WDNP_FLOW_KEY *key,
                WDNP_RTT_ENTRY *out) {
    (void)tracker; (void)key; (void)out;
    return FALSE;
}
/* Shared configurable port ranges are disabled in this isolated fixture;
 * the production hard-coded Gaming-port predicate still classifies 27015. */
BOOL WinDivertNpConfigIsGamePort(UINT16 port) {
    (void)port;
    return FALSE;
}
/* The replay links the production Gaming-port predicate from flow.c.
 * Flow initialization's unrelated DSCP lookup is inert in this test. */
UINT8 WinDivertNpConfigDscpForPort(const WDNP_CONFIG *cfg, UINT16 port)
{
    (void)cfg;
    (void)port;
    return 0u;
}

typedef struct {
    UINT64 timestamp_us;
    UINT8 direction;
    UINT32 packet_len;
} GB_TRACE_EVENT;

static const GB_TRACE_EVENT g_idle_gap[] = {
    {1000000ULL,0},{1000000ULL,1},{1016667ULL,0},{1016667ULL,1},
    {1033334ULL,0},{1033334ULL,1},{1050001ULL,0},{1050001ULL,1},
    {4050001ULL,0},{4050001ULL,1},{4066668ULL,0},{4066668ULL,1},
    {4083335ULL,0},{4083335ULL,1},{4100002ULL,0},{4100002ULL,1}
};
static const GB_TRACE_EVENT g_rollback[] = {
    {1000000ULL,0},{1000000ULL,1},{1016667ULL,0},{1016667ULL,1},
    {1033334ULL,0},{1033334ULL,1},{1020000ULL,0},{1020000ULL,1},
    {1040001ULL,0},{1040001ULL,1},{1056668ULL,0},{1056668ULL,1},
    {1073335ULL,0},{1073335ULL,1},{1090002ULL,0},{1090002ULL,1}
};
static const GB_TRACE_EVENT g_bursts[] = {
    {1000000ULL,0},{1000000ULL,1},{1000500ULL,0},{1000500ULL,1},
    {1001000ULL,0},{1001000ULL,1},{1001500ULL,0},{1001500ULL,1},
    {1002000ULL,0},{1002000ULL,1},{1020000ULL,0},{1020000ULL,1},
    {1020500ULL,0},{1020500ULL,1},{1021000ULL,0},{1021000ULL,1}
};
static const GB_TRACE_EVENT g_change_point[] = {
    {1000000ULL,0},{1000000ULL,1},{1016667ULL,0},{1016667ULL,1},
    {1033334ULL,0},{1033334ULL,1},{1050001ULL,0},{1050001ULL,1},
    {1080001ULL,0},{1080001ULL,1},{1110001ULL,0},{1110001ULL,1},
    {1140001ULL,0},{1140001ULL,1},{1170001ULL,0},{1170001ULL,1}
};

static const GB_TRACE_EVENT g_l2_noisy[] = {
    {1000000ULL,0},{1000000ULL,1},{1012000ULL,0},{1012000ULL,1},
    {1030000ULL,0},{1030000ULL,1},{1042000ULL,0},{1042000ULL,1},
    {1067000ULL,0},{1067000ULL,1},{1080000ULL,0},{1080000ULL,1},
    {1102000ULL,0},{1102000ULL,1},{1116000ULL,0},{1116000ULL,1}
};
static const GB_TRACE_EVENT g_l2_stable[] = {
    {1000000ULL,0},{1000000ULL,1},{1016500ULL,0},{1016500ULL,1},
    {1033300ULL,0},{1033300ULL,1},{1050000ULL,0},{1050000ULL,1},
    {1066800ULL,0},{1066800ULL,1},{1083400ULL,0},{1083400ULL,1},
    {1100100ULL,0},{1100100ULL,1},{1116700ULL,0},{1116700ULL,1}
};
static const GB_TRACE_EVENT g_l2_random[] = {
    {1000000ULL,0},{1000000ULL,1},{1009000ULL,0},{1009000ULL,1},
    {1034000ULL,0},{1034000ULL,1},{1046000ULL,0},{1046000ULL,1},
    {1065000ULL,0},{1065000ULL,1},{1075000ULL,0},{1075000ULL,1},
    {1098000ULL,0},{1098000ULL,1},{1112000ULL,0},{1112000ULL,1}
};

static const char *g_technique_names[] = {
    "bayesian", "phase-pll", "long-timescale", "robust-mad",
    "best-of", "adaptive-model-selection", "lag-pattern", "ar2",
    "stable-tick", "prediction-calibration", "change-point",
    "prediction-error-recovery"
};

static void init_config(WDNP_CONFIG *cfg, UINT32 selector, int disabled_technique)
{
    WDNP_CFG_GAME_BUBBLE *g;
    memset(cfg, 0, sizeof(*cfg));
    g = &cfg->GameBubble;
    g->Enabled = TRUE;
    g->EnableInbound = TRUE;
    g->EnableOutbound = TRUE;
    g->EnablePredictiveTimer = TRUE;
    g->EnablePredictiveTimerWasSet = TRUE;
    g->EnableInboundSpinPollWasSet = TRUE;
    g->EnableOutboundSpinPollWasSet = TRUE;
    g->InboundUseResetBasedModelLogic = selector;
    g->OutboundUseResetBasedModelLogic = selector;

    g->EnableExecutionState = FALSE;
    g->EnableVirtualLock = FALSE;
    g->EnableNtTimerResolution = FALSE;
    g->EnableSpinPollApi = FALSE;
    g->EnableAdaptiveWindow = FALSE;
    g->EnableInboundSpinPoll = FALSE;
    g->EnableOutboundSpinPoll = FALSE;
    g->EnableConfidenceLead = FALSE;
    g->EnableHighRttCompensation = FALSE;
    g->EnableRttAdaptiveLead = FALSE;
    g->EnableJitterWindow = FALSE;
    g->EnableLagCorrelation = FALSE;
    g->EnableInboundTailErrorLead = FALSE;
    g->EnableOutboundTailErrorLead = FALSE;

    g->MinIntervalUs = 500;
    g->MaxIntervalUs = 2000000;
    g->PredictionMinIntervalUs = 500;
    g->PredictionMaxIntervalUs = 2000000;
    g->OutboundPredictionMinIntervalUs = 500;
    g->OutboundPredictionMaxIntervalUs = 2000000;
    g->InboundPredictionMinIntervalUs = 500;
    g->InboundPredictionMaxIntervalUs = 2000000;
    g->OutboundPreemptWindowUs = 4000;
    g->InboundPreemptWindowUs = 4000;
    g->OutboundAdaptiveWindowMinUs = 1000;
    g->OutboundAdaptiveWindowMaxUs = 20000;
    g->InboundAdaptiveWindowMinUs = 1000;
    g->InboundAdaptiveWindowMaxUs = 20000;
    g->IdleResetMs = 2000;
    g->OutboundIdleResetMs = 2000;
    g->InboundIdleResetMs = 2000;
    g->PreemptMissTimeoutUs = 10000;
    g->OutboundPreemptMissTimeoutUs = 10000;
    g->InboundPreemptMissTimeoutUs = 10000;

    g->IntervalEwmaAlphaPermille = 125;
    g->JitterEwmaAlphaPermille = 125;
    g->VarianceEwmaAlphaPermille = 125;
    g->PredictionErrorEwmaAlphaPermille = 200;
    g->ArmJitterEwmaAlphaPermille = 100;
    g->OutboundPredictionAlphaPermille = 125;
    g->InboundPredictionAlphaPermille = 125;
    g->OutboundTrendBetaPermille = 125;
    g->InboundTrendBetaPermille = 125;
    g->OutboundVarianceEwmaAlphaPermille = 125;
    g->InboundVarianceEwmaAlphaPermille = 125;
    g->OutboundPredictionErrorEwmaAlphaPermille = 200;
    g->InboundPredictionErrorEwmaAlphaPermille = 200;
    g->OutboundFastEwmaAlphaFloorPermille = 500;
    g->InboundFastEwmaAlphaFloorPermille = 500;
    g->FastEwmaAlphaFloorPermille = 500;

    g->BurstIntervalThresholdUs = 2000;
    g->OutboundBurstIntervalThresholdUs = 2000;
    g->InboundBurstIntervalThresholdUs = 2000;
    g->BurstMinConsecutiveIntervals = 2;
    g->OutboundBurstMinConsecutiveIntervals = 2;
    g->InboundBurstMinConsecutiveIntervals = 2;
    g->PredictionErrorMinSamples = 2;
    g->OutboundPredictionErrorMinSamples = 2;
    g->InboundPredictionErrorMinSamples = 2;
    g->ConfidenceMinSamples = 3;
    g->OutboundConfidenceMinSamples = 3;
    g->InboundConfidenceMinSamples = 3;
    g->ConfidenceMinPredictionErrors = 2;
    g->OutboundConfidenceMinPredictionErrors = 2;
    g->InboundConfidenceMinPredictionErrors = 2;

    g->EnablePredictionCalibration = TRUE;
    g->OutboundEnablePredictionCalibration = TRUE;
    g->InboundEnablePredictionCalibration = TRUE;
    g->CalibrationMinSamples = 2;
    g->OutboundCalibrationMinSamples = 2;
    g->InboundCalibrationMinSamples = 2;
    g->CalibrationToleranceFloorUs = 500;
    g->OutboundCalibrationToleranceFloorUs = 500;
    g->InboundCalibrationToleranceFloorUs = 500;
    g->CalibrationTolerancePermille = 150;
    g->OutboundCalibrationTolerancePermille = 150;
    g->InboundCalibrationTolerancePermille = 150;
    g->CalibrationEwmaAlphaPermille = 200;
    g->OutboundCalibrationEwmaAlphaPermille = 200;
    g->InboundCalibrationEwmaAlphaPermille = 200;

    g->EnableChangePointDetection = TRUE;
    g->OutboundEnableChangePointDetection = TRUE;
    g->InboundEnableChangePointDetection = TRUE;
    g->ChangePointMinConsecutiveSamples = 2;
    g->OutboundChangePointMinConsecutiveSamples = 2;
    g->InboundChangePointMinConsecutiveSamples = 2;
    g->ChangePointRelativeThresholdPermille = 250;
    g->OutboundChangePointRelativeThresholdPermille = 250;
    g->InboundChangePointRelativeThresholdPermille = 250;
    g->ChangePointSigmaMultiplierPermille = 3000;
    g->OutboundChangePointSigmaMultiplierPermille = 3000;
    g->InboundChangePointSigmaMultiplierPermille = 3000;
    g->ChangePointAbsoluteThresholdUs = 1000;
    g->OutboundChangePointAbsoluteThresholdUs = 1000;
    g->InboundChangePointAbsoluteThresholdUs = 1000;

    g->EnableBayesianEnsemble = TRUE;
    g->BayesianMinSamples = 3;
    g->EnablePhaseLockedPrediction = TRUE;
    g->PhasePllFrequencyAlphaPermille = 50;
    g->PhasePllPhaseAlphaPermille = 200;
    g->PhasePllMaxCorrectionUs = 2000;
    g->PhasePllMinSamples = 3;
    g->EnableLongTimescalePrediction = TRUE;
    g->LongTimescaleAlphaPermille = 25;
    g->LongTimescaleMinSamples = 3;
    g->LongTimescaleMaxWeightPermille = 250;
    g->MaxModelSharePermille = 1000;
    g->EnableRobustStatistics = TRUE;
    g->RobustStatisticsWindowSamples = 9;
    g->RobustOutlierMadMultiplierPermille = 3500;
    g->EnableBestOfEnsemble = TRUE;
    g->EnableAdaptiveModelSelection = TRUE;
    g->ModelSelectionMinSamples = 3;
    g->ModelSelectionMinImprovementPermille = 100;
    g->ModelSelectionHysteresisSamples = 2;
    g->EnableLagPatternCorrelation = TRUE;
    g->LagPatternMinPairs = 3;
    g->LagPatternMaxPairSkewUs = 5000;
    g->LagPatternMinAbsCorrelationPermille = 200;
    g->LagPatternErrorAlphaPermille = 200;
    g->LagPatternMaxWeightPermille = 250;
    g->LagPatternMinErrorImprovementPermille = 50;
    g->EnableAr2Prediction = TRUE;
    g->Ar2AlphaPermille = 950;
    g->Ar2MinSamples = 4;
    g->Ar2MinErrorSamples = 3;
    g->Ar2MaxWeightPermille = 250;
    g->Ar2MinErrorImprovementPermille = 50;
    g->EnableStableTickFallback = TRUE;
    g->EnablePredictionErrorRecovery = TRUE;
    g->RecoveryWarmupSamples = 3;
    g->RecoveryErrorThresholdUs = 2000;
    g->RecoveryErrorTolerancePermille = 200;
    g->RecoveryMaxConfidencePermille = 500;

    if (disabled_technique >= 0) {
        switch (disabled_technique) {
        case 0: g->EnableBayesianEnsemble = FALSE; break;
        case 1: g->EnablePhaseLockedPrediction = FALSE; break;
        case 2: g->EnableLongTimescalePrediction = FALSE; break;
        case 3: g->EnableRobustStatistics = FALSE; break;
        case 4: g->EnableBestOfEnsemble = FALSE; break;
        case 5: g->EnableAdaptiveModelSelection = FALSE; break;
        case 6: g->EnableLagPatternCorrelation = FALSE; break;
        case 7: g->EnableAr2Prediction = FALSE; break;
        case 8: g->EnableStableTickFallback = FALSE; break;
        case 9:
            g->EnablePredictionCalibration = FALSE;
            g->OutboundEnablePredictionCalibration = FALSE;
            g->InboundEnablePredictionCalibration = FALSE;
            break;
        case 10:
            g->EnableChangePointDetection = FALSE;
            g->OutboundEnableChangePointDetection = FALSE;
            g->InboundEnableChangePointDetection = FALSE;
            break;
        case 11: g->EnablePredictionErrorRecovery = FALSE; break;
        default: break;
        }
    }
}

static WDNP_GB_FLOW *find_flow(WDNP_GAMEBUBBLE *gb, const WDNP_FLOW_KEY *key)
{
    UINT32 i;
    for (i = 0; i < WDNP_GB_BUCKETS; ++i) {
        if (gb->Flows[i].InUse && WdnpKeyEqual(&gb->Flows[i].Key, key))
            return &gb->Flows[i];
    }
    return NULL;
}

static BOOL run_trace(const char *mode, const char *trace_name,
    const GB_TRACE_EVENT *events, UINT32 event_count, int disabled_technique,
    UINT64 *comparison_count)
{
    WDNP_CONFIG cfg0, cfg2;
    WDNP_GAMEBUBBLE *gb0, *gb2;
    WDNP_FLOW_KEY key;
    UINT32 i;
    WDNP_GB_L2_LEGACY_STATE raw_shadow;
    memset(&raw_shadow, 0, sizeof(raw_shadow));

    memset(&key, 0, sizeof(key));
    key.Protocol = WDNP_IPPROTO_UDP;
    key.Family = 4;
    key.SrcIP[0] = 0x0A000001u;
    key.DstIP[0] = 0x0A000002u;
    key.SrcPort = 40000;
    key.DstPort = 27015;

    init_config(&cfg0, 0u, disabled_technique);
    init_config(&cfg2, 2u, disabled_technique);
    gb0 = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb0));
    gb2 = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb2));
    if (!gb0 || !gb2) {
        printf("FAIL allocation mode=%s trace=%s\n", mode, trace_name);
        if (gb0) HeapFree(GetProcessHeap(), 0, gb0);
        if (gb2) HeapFree(GetProcessHeap(), 0, gb2);
        return FALSE;
    }
    if (!WdnpGameBubbleInit(gb0, &cfg0) || !WdnpGameBubbleInit(gb2, &cfg2)) {
        printf("FAIL init mode=%s trace=%s\n", mode, trace_name);
        HeapFree(GetProcessHeap(), 0, gb0);
        HeapFree(GetProcessHeap(), 0, gb2);
        return FALSE;
    }

    for (i = 0; i < event_count; ++i) {
        WDNP_GB_FLOW *actual_flow;
        WDNP_GB_FLOW *shadow_flow;
        double actual_forecast, shadow_forecast;
        UINT64 actual_next, shadow_next;
        UINT64 actual_bits, shadow_bits;

        WdnpGameBubbleOnPacket(gb0, NULL, &key, &key, events[i].direction, 100u, events[i].timestamp_us);
        WdnpGameBubbleOnPacket(gb2, NULL, &key, &key, events[i].direction, 100u, events[i].timestamp_us);
        if (!WdnpGameBubbleTestLegacyShadowStep(&cfg2.GameBubble, &key,
                events[i].direction, events[i].timestamp_us, &raw_shadow, &shadow_forecast)) {
            printf("FAIL raw-config legacy shadow step mode=%s trace=%s packet=%u\n", mode, trace_name, i);
            WdnpGameBubbleDestroy(gb0);
            WdnpGameBubbleDestroy(gb2);
            HeapFree(GetProcessHeap(), 0, gb0);
            HeapFree(GetProcessHeap(), 0, gb2);
            return FALSE;
        }
        actual_flow = find_flow(gb0, &key);
        shadow_flow = find_flow(gb2, &key);
        if (!actual_flow || !shadow_flow) {
            printf("FAIL missing-flow mode=%s trace=%s packet=%u\n", mode, trace_name, i);
            WdnpGameBubbleDestroy(gb0);
            WdnpGameBubbleDestroy(gb2);
            HeapFree(GetProcessHeap(), 0, gb0);
            HeapFree(GetProcessHeap(), 0, gb2);
            return FALSE;
        }

        if (events[i].direction == 0) {
            actual_forecast = actual_flow->TxEnsemblePredIntervalUs;
            actual_next = actual_flow->TxNextArrivalUs;
            shadow_next = raw_shadow.TxNextArrivalUs;
        } else {
            actual_forecast = actual_flow->RxEnsemblePredIntervalUs;
            actual_next = actual_flow->RxNextArrivalUs;
            shadow_next = raw_shadow.RxNextArrivalUs;
        }
        memcpy(&actual_bits, &actual_forecast, sizeof(actual_bits));
        memcpy(&shadow_bits, &shadow_forecast, sizeof(shadow_bits));
        if (actual_bits != shadow_bits || actual_next != shadow_next) {
            printf("FAIL first-divergence mode=%s trace=%s direction=%s packet=%u ts=%llu forecast_bits=%016llx/%016llx next=%llu/%llu\n",
                mode, trace_name, events[i].direction == 0 ? "TX" : "RX", i,
                (unsigned long long)events[i].timestamp_us,
                (unsigned long long)actual_bits, (unsigned long long)shadow_bits,
                (unsigned long long)actual_next, (unsigned long long)shadow_next);
            WdnpGameBubbleDestroy(gb0);
            WdnpGameBubbleDestroy(gb2);
            HeapFree(GetProcessHeap(), 0, gb0);
            HeapFree(GetProcessHeap(), 0, gb2);
            return FALSE;
        }
        (*comparison_count)++;
    }

    printf("PASS production-differential mode=%s trace=%s packets=%u TX/RX bitwise\n",
        mode, trace_name, event_count);
    WdnpGameBubbleDestroy(gb0);
    WdnpGameBubbleDestroy(gb2);
    HeapFree(GetProcessHeap(), 0, gb0);
    HeapFree(GetProcessHeap(), 0, gb2);
    return TRUE;
}

static VOID set_l2_shared_toggles(WDNP_CFG_GAME_BUBBLE *g, BOOL enabled)
{
    g->EnableLongTimescalePrediction=enabled;
    g->EnablePhaseLockedPrediction=enabled;
    g->EnableBayesianEnsemble=enabled;
    g->EnableBestOfEnsemble=enabled;
    g->EnableAr2Prediction=enabled;
    g->EnableLagPatternCorrelation=enabled;
    g->EnableRobustStatistics=enabled;
    g->EnableAdaptiveModelSelection=enabled;
    g->InboundEnablePredictionCalibration=enabled;
    g->OutboundEnablePredictionCalibration=enabled;
    g->InboundEnableChangePointDetection=enabled;
    g->OutboundEnableChangePointDetection=enabled;
    g->EnableWilsonConfidenceCalibration=enabled;
    /* Recovery and stable-tick fallback are shared scheduling features,
     * not L2 predictor toggles; keep them out of the force-enable check. */
}

static BOOL run_l2_shared_scheduling_toggle_preservation(void)
{
    WDNP_CFG_GAME_BUBBLE src, effective;
    memset(&src, 0, sizeof(src));
    src.L2TechniqueDisableMask = 0u;
    src.EnableBayesianEnsemble = FALSE;
    src.EnablePredictionErrorRecovery = FALSE;
    src.EnableStableTickFallback = FALSE;
    if (!WdnpGameBubbleTestL2EffectiveConfig(&src, &effective) ||
        !effective.EnableBayesianEnsemble ||
        effective.EnablePredictionErrorRecovery ||
        effective.EnableStableTickFallback) {
        printf("FAIL Logic2 effective config did not preserve OFF scheduling toggles\n");
        return FALSE;
    }

    src.EnablePredictionErrorRecovery = TRUE;
    src.EnableStableTickFallback = TRUE;
    if (!WdnpGameBubbleTestL2EffectiveConfig(&src, &effective) ||
        !effective.EnableBayesianEnsemble ||
        !effective.EnablePredictionErrorRecovery ||
        !effective.EnableStableTickFallback) {
        printf("FAIL Logic2 effective config did not preserve ON scheduling toggles\n");
        return FALSE;
    }
    puts("PASS Logic2 predictor force-enable is independent; recovery/stable-tick retain caller config");
    return TRUE;
}

static BOOL run_l2_force_enable_check(const char *name,
    const GB_TRACE_EVENT *events, UINT32 count)
{
    WDNP_CONFIG off_cfg, on_cfg;
    WDNP_GAMEBUBBLE *off_gb, *on_gb;
    WDNP_FLOW_KEY key;
    UINT32 i;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&off_cfg,2u,-1);
    init_config(&on_cfg,2u,-1);
    off_cfg.GameBubble.L3DeadlineSigmaKPermille=180u;
    off_cfg.GameBubble.L3DeadlineCvReferencePermille=88u;
    on_cfg.GameBubble.L3DeadlineSigmaKPermille=180u;
    on_cfg.GameBubble.L3DeadlineCvReferencePermille=88u;
    set_l2_shared_toggles(&off_cfg.GameBubble,FALSE);
    set_l2_shared_toggles(&on_cfg.GameBubble,TRUE);
    off_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*off_gb));
    on_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*on_gb));
    if(!off_gb||!on_gb||!WdnpGameBubbleInit(off_gb,&off_cfg)||!WdnpGameBubbleInit(on_gb,&on_cfg)) {
        if(off_gb)HeapFree(GetProcessHeap(),0,off_gb);
        if(on_gb)HeapFree(GetProcessHeap(),0,on_gb);
        printf("FAIL Logic2 force-enable init scenario=%s\n",name);
        return FALSE;
    }
    for(i=0u;i<count;i++) {
        WDNP_GB_FLOW *off_flow, *on_flow;
        WDNP_GB_FLOW off_copy, on_copy;
        WdnpGameBubbleOnPacket(off_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(on_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        off_flow=find_flow(off_gb,&key);
        on_flow=find_flow(on_gb,&key);
        if(off_flow && on_flow) {
            off_copy=*off_flow; on_copy=*on_flow;
            /* The selector-0 shadow deliberately follows the original shared
             * config. Compare Logic 2 production state, not that independent mirror. */
            memset(&off_copy.L2LegacyShadow,0,sizeof(off_copy.L2LegacyShadow));
            memset(&on_copy.L2LegacyShadow,0,sizeof(on_copy.L2LegacyShadow));
        }
        if(!off_flow||!on_flow||memcmp(&off_copy,&on_copy,sizeof(off_copy))!=0) {
            printf("FAIL Logic2 forced toggles diverged scenario=%s packet=%u\n",name,i);
            WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(on_gb);
            HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,on_gb);
            return FALSE;
        }
    }
    printf("PASS Logic2 D7 force-enable ignores shared Enable* toggles scenario=%s packets=%u\n",name,count);
    WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(on_gb);
    HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,on_gb);
    return TRUE;
}


/* The legacy candidate participates in the published Logic 2 mixture, while
 * shared Enable* toggles remain irrelevant to Logic 2's effective config. */
static BOOL run_l2_voting_toggle_check(const char *name,
    const GB_TRACE_EVENT *events, UINT32 count)
{
    WDNP_CONFIG off_cfg, on_cfg;
    WDNP_GAMEBUBBLE *off_gb, *on_gb;
    WDNP_FLOW_KEY key;
    UINT32 i;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&off_cfg,2u,-1); init_config(&on_cfg,2u,-1);
    set_l2_shared_toggles(&off_cfg.GameBubble,FALSE);
    set_l2_shared_toggles(&on_cfg.GameBubble,TRUE);
    off_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*off_gb));
    on_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*on_gb));
    if(!off_gb||!on_gb||!WdnpGameBubbleInit(off_gb,&off_cfg)||!WdnpGameBubbleInit(on_gb,&on_cfg)) {
        if(off_gb)HeapFree(GetProcessHeap(),0,off_gb);
        if(on_gb)HeapFree(GetProcessHeap(),0,on_gb);
        printf("FAIL Logic2 legacy-voting toggle init scenario=%s\n",name);
        return FALSE;
    }
    for(i=0u;i<count;i++) {
        WDNP_GB_FLOW *a,*b;
        UINT64 a_tx_bits,b_tx_bits,a_rx_bits,b_rx_bits;
        WdnpGameBubbleOnPacket(off_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(on_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        a=find_flow(off_gb,&key); b=find_flow(on_gb,&key);
        if(!a||!b) goto fail_l2_toggle;
        memcpy(&a_tx_bits,&a->TxEnsemblePredIntervalUs,sizeof(a_tx_bits));
        memcpy(&b_tx_bits,&b->TxEnsemblePredIntervalUs,sizeof(b_tx_bits));
        memcpy(&a_rx_bits,&a->RxEnsemblePredIntervalUs,sizeof(a_rx_bits));
        memcpy(&b_rx_bits,&b->RxEnsemblePredIntervalUs,sizeof(b_rx_bits));
        if(a_tx_bits!=b_tx_bits || a_rx_bits!=b_rx_bits ||
           a->TxNextArrivalUs!=b->TxNextArrivalUs ||
           a->RxNextArrivalUs!=b->RxNextArrivalUs ||
           a->TxEligibleDeadlineUs!=b->TxEligibleDeadlineUs ||
           a->RxEligibleDeadlineUs!=b->RxEligibleDeadlineUs)
            goto fail_l2_toggle;
    }
    {
        WDNP_GB_FLOW *a=find_flow(off_gb,&key);
        if(!a || a->TxL2ExpertSamples[8]==0u || a->RxL2ExpertSamples[8]==0u) {
            printf("FAIL Logic2 legacy expert did not vote scenario=%s\n",name);
            WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(on_gb);
            HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,on_gb);
            return FALSE;
        }
    }
    printf("PASS Logic2 published output is Enable*-invariant with legacy expert voting scenario=%s packets=%u\n",name,count);
    WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(on_gb);
    HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,on_gb);
    return TRUE;
fail_l2_toggle:
    printf("FAIL Logic2 legacy-voting output changed with shared Enable* toggles scenario=%s packet=%u\n",name,i);
    WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(on_gb);
    HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,on_gb);
    return FALSE;
}

/* Selector 0 and the Logic 2 wired shadow must be bit-identical when the
 * selector-0 config equals Logic 2's all-techniques-on effective config. */
static BOOL run_l2_effective_shadow_differential(const char *name,
    const GB_TRACE_EVENT *events, UINT32 count)
{
    WDNP_CONFIG cfg0,cfg2;
    WDNP_GAMEBUBBLE *gb0,*gb2;
    WDNP_FLOW_KEY key;
    UINT32 i;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&cfg0,0u,-1); init_config(&cfg2,2u,-1);
    set_l2_shared_toggles(&cfg0.GameBubble,TRUE);
    set_l2_shared_toggles(&cfg2.GameBubble,FALSE);
    gb0=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb0));
    gb2=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb2));
    if(!gb0||!gb2||!WdnpGameBubbleInit(gb0,&cfg0)||!WdnpGameBubbleInit(gb2,&cfg2)) {
        if(gb0)HeapFree(GetProcessHeap(),0,gb0);
        if(gb2)HeapFree(GetProcessHeap(),0,gb2);
        printf("FAIL Logic2 effective-shadow init scenario=%s\n",name);
        return FALSE;
    }
    for(i=0u;i<count;i++) {
        WDNP_GB_FLOW *real0,*wired2;
        double a,b; UINT64 abits,bbits,anext,bnext;
        WdnpGameBubbleOnPacket(gb0,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(gb2,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        real0=find_flow(gb0,&key); wired2=find_flow(gb2,&key);
        if(!real0||!wired2) goto fail_l2_effective;
        if(events[i].direction==0u) {
            a=real0->TxEnsemblePredIntervalUs;
            b=wired2->L2LegacyShadow.TxEnsemblePredIntervalUs;
            anext=real0->TxNextArrivalUs; bnext=wired2->L2LegacyShadow.TxNextArrivalUs;
        } else {
            a=real0->RxEnsemblePredIntervalUs;
            b=wired2->L2LegacyShadow.RxEnsemblePredIntervalUs;
            anext=real0->RxNextArrivalUs; bnext=wired2->L2LegacyShadow.RxNextArrivalUs;
        }
        memcpy(&abits,&a,sizeof(abits)); memcpy(&bbits,&b,sizeof(bbits));
        if(abits!=bbits || anext!=bnext) goto fail_l2_effective;
    }
    printf("PASS Logic2 wired legacy shadow equals selector 0 under all-techniques-on effective config scenario=%s packets=%u\n",name,count);
    WdnpGameBubbleDestroy(gb0); WdnpGameBubbleDestroy(gb2);
    HeapFree(GetProcessHeap(),0,gb0); HeapFree(GetProcessHeap(),0,gb2);
    return TRUE;
fail_l2_effective:
    printf("FAIL Logic2 effective-config selector-0/shadow mismatch scenario=%s packet=%u\n",name,i);
    WdnpGameBubbleDestroy(gb0); WdnpGameBubbleDestroy(gb2);
    HeapFree(GetProcessHeap(),0,gb0); HeapFree(GetProcessHeap(),0,gb2);
    return FALSE;
}

static BOOL run_l2_per_packet_cost(void)
{
    const UINT32 packets=40000u;
    WDNP_CONFIG cfg1,cfg2;
    WDNP_GAMEBUBBLE *gb1,*gb2;
    WDNP_FLOW_KEY key;
    LARGE_INTEGER frequency,start,end;
    double ns1,ns2;
    UINT32 i;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&cfg1,1u,-1); init_config(&cfg2,2u,-1);
    gb1=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb1));
    gb2=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb2));
    if(!gb1||!gb2||!WdnpGameBubbleInit(gb1,&cfg1)||!WdnpGameBubbleInit(gb2,&cfg2)) {
        if(gb1)HeapFree(GetProcessHeap(),0,gb1);
        if(gb2)HeapFree(GetProcessHeap(),0,gb2);
        printf("FAIL Logic2 per-packet cost benchmark init\n");
        return FALSE;
    }
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for(i=0u;i<packets;i++)
        WdnpGameBubbleOnPacket(gb1,NULL,&key,&key,(UINT8)(i&1u),100u,
            1000000ULL+(UINT64)(i/2u)*16667ULL);
    QueryPerformanceCounter(&end);
    ns1=(double)(end.QuadPart-start.QuadPart)*1.0e9/
        ((double)frequency.QuadPart*(double)packets);
    QueryPerformanceCounter(&start);
    for(i=0u;i<packets;i++)
        WdnpGameBubbleOnPacket(gb2,NULL,&key,&key,(UINT8)(i&1u),100u,
            1000000ULL+(UINT64)(i/2u)*16667ULL);
    QueryPerformanceCounter(&end);
    ns2=(double)(end.QuadPart-start.QuadPart)*1.0e9/
        ((double)frequency.QuadPart*(double)packets);
    printf("L2-19-EXPERT-COST packets=%u L1_ns_per_packet=%.1f L2_ns_per_packet=%.1f delta_ns=%.1f overhead_pct=%.2f\n",
        packets,ns1,ns2,ns2-ns1,ns1>0.0?100.0*(ns2-ns1)/ns1:0.0);
    WdnpGameBubbleDestroy(gb1); WdnpGameBubbleDestroy(gb2);
    HeapFree(GetProcessHeap(),0,gb1); HeapFree(GetProcessHeap(),0,gb2);
    return TRUE;
}

static BOOL run_l2_sigma_mask_check(const GB_TRACE_EVENT *events, UINT32 count)
{
    WDNP_CONFIG on_cfg, off_cfg, custom_cfg;
    WDNP_GAMEBUBBLE *on_gb, *off_gb, *custom_gb;
    WDNP_FLOW_KEY key;
    UINT32 i, shifted_on=0u, shifted_off=0u, shifted_custom=0u;
    UINT64 default_shift_sum=0u, custom_shift_sum=0u;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&on_cfg,2u,-1); init_config(&off_cfg,2u,-1);
    init_config(&custom_cfg,2u,-1);
    /* K=0 exercises the L2-only default 180/88; explicit K=360 must survive. */
    on_cfg.GameBubble.L3DeadlineCvReferencePermille=88u;
    off_cfg.GameBubble.L3DeadlineCvReferencePermille=88u;
    custom_cfg.GameBubble.L3DeadlineSigmaKPermille=360u;
    custom_cfg.GameBubble.L3DeadlineCvReferencePermille=88u;
    off_cfg.GameBubble.L2TechniqueDisableMask=WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT;
    on_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*on_gb));
    off_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*off_gb));
    custom_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*custom_gb));
    if(!on_gb||!off_gb||!custom_gb||
       !WdnpGameBubbleInit(on_gb,&on_cfg)||!WdnpGameBubbleInit(off_gb,&off_cfg)||
       !WdnpGameBubbleInit(custom_gb,&custom_cfg)) {
        if(on_gb)HeapFree(GetProcessHeap(),0,on_gb);
        if(off_gb)HeapFree(GetProcessHeap(),0,off_gb);
        if(custom_gb)HeapFree(GetProcessHeap(),0,custom_gb);
        printf("FAIL Logic2 sigma-mask init\n");
        return FALSE;
    }
    for(i=0u;i<count;i++) {
        WDNP_GB_FLOW *a,*b,*c;
        WdnpGameBubbleOnPacket(on_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(off_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(custom_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        a=find_flow(on_gb,&key); b=find_flow(off_gb,&key); c=find_flow(custom_gb,&key);
        if(!a||!b||!c ||
           memcmp(&a->TxEnsemblePredIntervalUs,&b->TxEnsemblePredIntervalUs,sizeof(double))!=0 ||
           memcmp(&a->RxEnsemblePredIntervalUs,&b->RxEnsemblePredIntervalUs,sizeof(double))!=0 ||
           memcmp(&a->TxEnsemblePredIntervalUs,&c->TxEnsemblePredIntervalUs,sizeof(double))!=0 ||
           memcmp(&a->RxEnsemblePredIntervalUs,&c->RxEnsemblePredIntervalUs,sizeof(double))!=0 ||
           a->TxNextArrivalUs!=b->TxNextArrivalUs || a->RxNextArrivalUs!=b->RxNextArrivalUs ||
           a->TxNextArrivalUs!=c->TxNextArrivalUs || a->RxNextArrivalUs!=c->RxNextArrivalUs) {
            printf("FAIL Logic2 sigma mask changed forecast scenario=stable-jitter packet=%u\n",i);
            WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(custom_gb);
            HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,custom_gb);
            return FALSE;
        }
        if(a->TxEligibleDeadlineUs!=0u && a->TxNextArrivalUs!=0u && a->TxEligibleDeadlineUs<a->TxNextArrivalUs) {
            shifted_on++; default_shift_sum+=a->TxNextArrivalUs-a->TxEligibleDeadlineUs;
        }
        if(a->RxEligibleDeadlineUs!=0u && a->RxNextArrivalUs!=0u && a->RxEligibleDeadlineUs<a->RxNextArrivalUs) {
            shifted_on++; default_shift_sum+=a->RxNextArrivalUs-a->RxEligibleDeadlineUs;
        }
        if(b->TxEligibleDeadlineUs!=0u && b->TxNextArrivalUs!=0u && b->TxEligibleDeadlineUs<b->TxNextArrivalUs) shifted_off++;
        if(b->RxEligibleDeadlineUs!=0u && b->RxNextArrivalUs!=0u && b->RxEligibleDeadlineUs<b->RxNextArrivalUs) shifted_off++;
        if(c->TxEligibleDeadlineUs!=0u && c->TxNextArrivalUs!=0u && c->TxEligibleDeadlineUs<c->TxNextArrivalUs) {
            shifted_custom++; custom_shift_sum+=c->TxNextArrivalUs-c->TxEligibleDeadlineUs;
        }
        if(c->RxEligibleDeadlineUs!=0u && c->RxNextArrivalUs!=0u && c->RxEligibleDeadlineUs<c->RxNextArrivalUs) {
            shifted_custom++; custom_shift_sum+=c->RxNextArrivalUs-c->RxEligibleDeadlineUs;
        }
    }
    WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb); WdnpGameBubbleDestroy(custom_gb);
    HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb); HeapFree(GetProcessHeap(),0,custom_gb);
    if(shifted_on==0u || shifted_off!=0u || shifted_custom==0u ||
       custom_shift_sum<=default_shift_sum) {
        printf("FAIL Logic2 sigma default/custom/disabled shifts=%u/%llu/%u/%llu\n",
            shifted_on,(unsigned long long)default_shift_sum,
            shifted_custom,(unsigned long long)custom_shift_sum);
        return FALSE;
    }
    printf("PASS Logic2 sigma defaults K=180 CV=88; explicit K=360 preserved; shifted=%u/%llu custom=%u/%llu disabled=%u\n",
        shifted_on,(unsigned long long)default_shift_sum,
        shifted_custom,(unsigned long long)custom_shift_sum,shifted_off);
    return TRUE;
}

typedef struct {
    double mae[2], coverage[2], no_deadline[2], early[2], late[2];
} L2_METRICS;

static BOOL run_l2_metrics(const char *name,
    const GB_TRACE_EVENT *events, UINT32 count, UINT32 disable_mask,
    L2_METRICS *metrics, BOOL print_output)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb;
    WDNP_FLOW_KEY key;
    double mae_sum[2] = {0.0,0.0};
    UINT32 mae_samples[2] = {0u,0u};
    UINT32 packets[2] = {0u,0u}, no_deadline[2] = {0u,0u};
    UINT32 covered[2] = {0u,0u}, early[2] = {0u,0u}, late[2] = {0u,0u};
    UINT32 sigma_shifted[2] = {0u,0u};
    UINT32 i, d;

    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&cfg,2u,-1);
    cfg.GameBubble.L3DeadlineSigmaKPermille=180u;
    cfg.GameBubble.L3DeadlineCvReferencePermille=88u;
    cfg.GameBubble.L2TechniqueDisableMask=disable_mask;
    cfg.GameBubble.EnableLongTimescalePrediction=FALSE;
    cfg.GameBubble.EnablePhaseLockedPrediction=FALSE;
    cfg.GameBubble.EnableBayesianEnsemble=FALSE;
    cfg.GameBubble.EnableBestOfEnsemble=FALSE;
    cfg.GameBubble.EnableAr2Prediction=FALSE;
    cfg.GameBubble.EnableLagPatternCorrelation=FALSE;
    cfg.GameBubble.EnableRobustStatistics=FALSE;
    cfg.GameBubble.EnableAdaptiveModelSelection=FALSE;
    cfg.GameBubble.OutboundSpinLeadUs=500u;
    cfg.GameBubble.InboundSpinLeadUs=500u;
    cfg.GameBubble.OutboundPreemptMissTimeoutUs=10000u;
    cfg.GameBubble.InboundPreemptMissTimeoutUs=10000u;
    cfg.GameBubble.OutboundMinConfidencePct=0u;
    cfg.GameBubble.InboundMinConfidencePct=0u;
    gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb));
    if(!gb || !WdnpGameBubbleInit(gb,&cfg)) {
        if(gb)HeapFree(GetProcessHeap(),0,gb);
        printf("FAIL Logic2 production replay init scenario=%s\n",name);
        return FALSE;
    }
    for(i=0u;i<count;i++) {
        WDNP_GB_FLOW *flow=find_flow(gb,&key);
        d=(UINT32)events[i].direction;
        if(flow) {
            UINT64 previous=d==0u?flow->TxLastArrivalUs:flow->RxLastArrivalUs;
            UINT64 deadline=d==0u?flow->TxEligibleDeadlineUs:flow->RxEligibleDeadlineUs;
            double forecast=d==0u?flow->TxEnsemblePredIntervalUs:flow->RxEnsemblePredIntervalUs;
            if(previous!=0u && events[i].timestamp_us>previous) {
                UINT64 actual=events[i].timestamp_us-previous;
                UINT64 lead=d==0u?cfg.GameBubble.OutboundSpinLeadUs:cfg.GameBubble.InboundSpinLeadUs;
                UINT64 timeout=d==0u?cfg.GameBubble.OutboundPreemptMissTimeoutUs:cfg.GameBubble.InboundPreemptMissTimeoutUs;
                packets[d]++;
                if(forecast==forecast && forecast>0.0 && forecast<1.0e300) {
                    mae_sum[d]+=fabs((double)actual-forecast);
                    mae_samples[d]++;
                }
                if(deadline==0u) no_deadline[d]++;
                else {
                    UINT64 lower=deadline>lead?deadline-lead:0u;
                    UINT64 upper=deadline+timeout;
                    if(events[i].timestamp_us>=lower && events[i].timestamp_us<=upper) covered[d]++;
                    else if(events[i].timestamp_us<lower) early[d]++;
                    else late[d]++;
                }
            }
        }
        WdnpGameBubbleOnPacket(gb,NULL,&key,&key,events[i].direction,
            events[i].packet_len?events[i].packet_len:100u,events[i].timestamp_us);
        flow=find_flow(gb,&key);
        if(flow) {
            UINT64 eligible=d==0u?flow->TxEligibleDeadlineUs:flow->RxEligibleDeadlineUs;
            UINT64 next=d==0u?flow->TxNextArrivalUs:flow->RxNextArrivalUs;
            if(eligible!=0u && next!=0u && eligible<next) sigma_shifted[d]++;
        }
    }
    {
        WDNP_GB_FLOW *final_flow=find_flow(gb,&key);
        if(!final_flow ||
           (((disable_mask & WDNP_GB_L2_DISABLE_CYCLE)==0u) &&
            (final_flow->TxL2Cycle.observations==0u || final_flow->RxL2Cycle.observations==0u)) ||
           (((disable_mask & WDNP_GB_L2_DISABLE_MAD_CANDIDATES)==0u) &&
            (final_flow->TxL2Mad.HoltSamples==0u || final_flow->RxL2Mad.HoltSamples==0u))) {
            printf("FAIL Logic2 enabled Cycle/MAD candidate did not learn scenario=%s mask=%u\n",name,disable_mask);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(),0,gb);
            return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N1_GRID)==0u &&
           (final_flow->TxL2GridCount<4u || final_flow->RxL2GridCount<4u ||
            (strcmp(name,"idle-to-burst")!=0 &&
             (final_flow->TxL2ExpertSamples[15]==0u || final_flow->RxL2ExpertSamples[15]==0u)))) {
            printf("FAIL Logic2 bit16 absolute grid did not train scenario=%s\n",name);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N1_GRID)!=0u &&
           (final_flow->TxL2GridCount!=0u || final_flow->RxL2GridCount!=0u ||
            final_flow->TxL2ExpertSamples[15]!=0u || final_flow->RxL2ExpertSamples[15]!=0u)) {
            printf("FAIL Logic2 bit16 disabled but grid expert voted scenario=%s\n",name);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH)==0u &&
           strcmp(name,"packet-length")==0 &&
           ((final_flow->TxL2LengthCenterSamples[0]!=0u)+(final_flow->TxL2LengthCenterSamples[1]!=0u)+
            (final_flow->TxL2LengthCenterSamples[2]!=0u)+(final_flow->TxL2LengthCenterSamples[3]!=0u)<2u ||
            (final_flow->RxL2LengthCenterSamples[0]!=0u)+(final_flow->RxL2LengthCenterSamples[1]!=0u)+
            (final_flow->RxL2LengthCenterSamples[2]!=0u)+(final_flow->RxL2LengthCenterSamples[3]!=0u)<2u)) {
            printf("FAIL Logic2 bit17 did not separate packet-length buckets\\n");
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH)==0u &&
           (final_flow->TxL2ExpertSamples[16]==0u || final_flow->RxL2ExpertSamples[16]==0u)) {
            printf("FAIL Logic2 bit17 packet-length expert did not train scenario=%s\n",name);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH)!=0u &&
           (final_flow->TxL2ExpertSamples[16]!=0u || final_flow->RxL2ExpertSamples[16]!=0u)) {
            printf("FAIL Logic2 bit17 disabled but packet-length expert voted scenario=%s\n",name);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE)==0u &&
           strcmp(name,"multi-mode")==0) {
            UINT32 tx_modes=(final_flow->TxL2ModeSamples[0]!=0u)+(final_flow->TxL2ModeSamples[1]!=0u)+
                (final_flow->TxL2ModeSamples[2]!=0u)+(final_flow->TxL2ModeSamples[3]!=0u);
            UINT32 rx_modes=(final_flow->RxL2ModeSamples[0]!=0u)+(final_flow->RxL2ModeSamples[1]!=0u)+
                (final_flow->RxL2ModeSamples[2]!=0u)+(final_flow->RxL2ModeSamples[3]!=0u);
            if(tx_modes<3u||rx_modes<3u||final_flow->TxL2ExpertSamples[17]==0u||
               final_flow->RxL2ExpertSamples[17]==0u) {
                printf("FAIL Logic2 bit18 multi-mode fixture modes/experts OUT=%u/%u IN=%u/%u\n",
                    tx_modes,final_flow->TxL2ExpertSamples[17],rx_modes,final_flow->RxL2ExpertSamples[17]);
                WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
            }
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE)!=0u &&
           (final_flow->TxL2ExpertSamples[17]!=0u || final_flow->RxL2ExpertSamples[17]!=0u)) {
            printf("FAIL Logic2 bit18 disabled but multi-mode expert voted scenario=%s\n",name);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N4_REVERSE_LAG)==0u &&
           strcmp(name,"reverse-lag")==0 &&
           (final_flow->TxL2ExpertSamples[18]==0u || final_flow->RxL2ExpertSamples[18]!=0u)) {
            printf("FAIL Logic2 bit19 reverse-lag directionality TX/RX samples=%u/%u\n",
                final_flow->TxL2ExpertSamples[18],final_flow->RxL2ExpertSamples[18]);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N4_REVERSE_LAG)!=0u &&
           (final_flow->TxL2ExpertSamples[18]!=0u || final_flow->RxL2ExpertSamples[18]!=0u)) {
            printf("FAIL Logic2 bit19 disabled but reverse-lag expert voted\n");
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_BIAS_CORRECTION)!=0u) {
            UINT32 tx_bias=0u,rx_bias=0u,j;
            for(j=0u;j<4u;j++) {
                tx_bias+=final_flow->TxL2BiasSamples[j];
                rx_bias+=final_flow->RxL2BiasSamples[j];
            }
            if(tx_bias!=0u||rx_bias!=0u) {
                printf("FAIL Logic2 bit11 disabled but bias learner updated OUT/IN=%u/%u\\n",tx_bias,rx_bias);
                WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
            }
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH)!=0u) {
            UINT32 tx_length=0u,rx_length=0u,j;
            for(j=0u;j<4u;j++) {
                tx_length+=final_flow->TxL2LengthCenterSamples[j];
                rx_length+=final_flow->RxL2LengthCenterSamples[j];
            }
            if(tx_length!=0u||rx_length!=0u) {
                printf("FAIL Logic2 bit17 disabled but packet-length learner updated OUT/IN=%u/%u\\n",tx_length,rx_length);
                WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
            }
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE)!=0u) {
            UINT32 tx_modes=0u,rx_modes=0u,j;
            for(j=0u;j<4u;j++) {
                tx_modes+=final_flow->TxL2ModeSamples[j];
                rx_modes+=final_flow->RxL2ModeSamples[j];
            }
            if(tx_modes!=0u||rx_modes!=0u) {
                printf("FAIL Logic2 bit18 disabled but mode learner updated OUT/IN=%u/%u\\n",tx_modes,rx_modes);
                WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
            }
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N4_REVERSE_LAG)!=0u &&
           final_flow->TxL2ReverseLagSamples!=0u) {
            printf("FAIL Logic2 bit19 disabled but reverse-lag learner updated samples=%u\\n",
                final_flow->TxL2ReverseLagSamples);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if((disable_mask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE)!=0u) {
            UINT32 tx_n5=0u,rx_n5=0u,j;
            for(j=0u;j<4u;j++) {
                tx_n5+=final_flow->TxL2EmpiricalResidualCount[j];
                rx_n5+=final_flow->RxL2EmpiricalResidualCount[j];
                if(final_flow->TxL2EmpiricalOffsetUs[j]!=0.0 ||
                   final_flow->RxL2EmpiricalOffsetUs[j]!=0.0) {
                    printf("FAIL Logic2 bit20 disabled but empirical offset remained\\n");
                    WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
                }
            }
            if(tx_n5!=0u||rx_n5!=0u) {
                printf("FAIL Logic2 bit20 disabled but residual learner updated OUT/IN=%u/%u\\n",tx_n5,rx_n5);
                WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
            }
        }
        if(print_output)
            printf("PASS Logic2 enabled Cycle/MAD candidates active scenario=%s mask=%u\n",name,disable_mask);
    }
    if((disable_mask & WDNP_GB_L2_DISABLE_BIAS_CORRECTION)==0u) {
        WDNP_GB_FLOW *final_flow=find_flow(gb,&key);
        UINT32 tx_bias_n=final_flow->TxL2BiasSamples[0]+final_flow->TxL2BiasSamples[1]+
            final_flow->TxL2BiasSamples[2]+final_flow->TxL2BiasSamples[3];
        UINT32 rx_bias_n=final_flow->RxL2BiasSamples[0]+final_flow->RxL2BiasSamples[1]+
            final_flow->RxL2BiasSamples[2]+final_flow->RxL2BiasSamples[3];
        if(tx_bias_n==0u||rx_bias_n==0u) {
            printf("FAIL Logic2 bit11 signed-bias did not learn scenario=%s OUT/IN=%u/%u\n",name,tx_bias_n,rx_bias_n);
            WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb); return FALSE;
        }
        if(print_output)printf("PASS Logic2 bit11 signed-bias active scenario=%s OUT/IN=%u/%u\n",name,tx_bias_n,rx_bias_n);
    }
    for(d=0u;d<2u;d++) {
        double denom=packets[d]?(double)packets[d]:1.0;
        double mae=mae_samples[d]?mae_sum[d]/(double)mae_samples[d]:0.0;
        double coverage=100.0*(double)covered[d]/denom;
        double no_deadline_pct=100.0*(double)no_deadline[d]/denom;
        double early_pct=100.0*(double)early[d]/denom;
        double late_pct=100.0*(double)late[d]/denom;
        if(metrics) {
            metrics->mae[d]=mae;
            metrics->coverage[d]=coverage;
            metrics->no_deadline[d]=no_deadline_pct;
            metrics->early[d]=early_pct;
            metrics->late[d]=late_pct;
        }
        if(print_output)
            printf("L2-PRODUCTION %s %s packets=%u MAE=%.2f coverage=%.2f%% no_deadline=%.2f%% early=%.2f%% late=%.2f%% sigma_shifted=%u\n",
                d==0u?"OUT":"IN",name,packets[d],mae,coverage,no_deadline_pct,
                early_pct,late_pct,sigma_shifted[d]);
    }
    WdnpGameBubbleDestroy(gb);
    HeapFree(GetProcessHeap(),0,gb);
    return TRUE;
}


static BOOL run_l2_ablation_scenario(const char *name,
    const GB_TRACE_EVENT *events, UINT32 count)
{
    static const UINT32 bits[]={0u,1u,2u,3u,4u,5u,6u,7u,8u,9u,10u,11u,12u,13u,14u,15u,16u,17u,18u,19u,20u};
    L2_METRICS baseline,current;
    UINT32 i;
    if(!run_l2_metrics(name,events,count,0u,&baseline,FALSE))return FALSE;
    for(i=0u;i<(UINT32)(sizeof(bits)/sizeof(bits[0]));i++) {
        UINT32 bit=bits[i];
        if(!run_l2_metrics(name,events,count,(UINT32)(1u<<bit),&current,FALSE))
            return FALSE;
        printf("L2-ABLATION scenario=%s bit=%u OUT dMAE=%+.2f dCoverage=%+.2f dEarly=%+.2f dLate=%+.2f IN dMAE=%+.2f dCoverage=%+.2f dEarly=%+.2f dLate=%+.2f\n",
            name,bit,
            current.mae[0]-baseline.mae[0],
            current.coverage[0]-baseline.coverage[0],
            current.early[0]-baseline.early[0],
            current.late[0]-baseline.late[0],
            current.mae[1]-baseline.mae[1],
            current.coverage[1]-baseline.coverage[1],
            current.early[1]-baseline.early[1],
            current.late[1]-baseline.late[1]);
    }
    return TRUE;
}

static BOOL run_l2_idle_warm_start_and_postgap_check(void)
{
    GB_TRACE_EVENT events[48];
    UINT32 count=0u,i;
    UINT64 timestamp=1000000ULL;
    WDNP_CONFIG on_cfg,off_cfg;
    WDNP_GAMEBUBBLE *on_gb=NULL,*off_gb=NULL;
    WDNP_FLOW_KEY key;
    WDNP_GB_FLOW *on_flow,*off_flow;
    L2_METRICS baseline,no_bias,no_warm,no_postgap;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;

    /* Eleven qualified stable intervals, one long idle gap, then a stable
     * return. Both directions receive the same absolute-arrival fixture. */
    for(i=0u;i<12u;i++) {
        events[count].timestamp_us=timestamp; events[count++].direction=0u;
        events[count].timestamp_us=timestamp; events[count++].direction=1u;
        timestamp+=16667ULL;
    }
    timestamp+=3000000ULL;
    for(i=0u;i<12u;i++) {
        events[count].timestamp_us=timestamp; events[count++].direction=0u;
        events[count].timestamp_us=timestamp; events[count++].direction=1u;
        timestamp+=16667ULL;
    }

    init_config(&on_cfg,2u,-1);
    init_config(&off_cfg,2u,-1);
    on_cfg.GameBubble.L2TechniqueDisableMask=0u;
    off_cfg.GameBubble.L2TechniqueDisableMask=
        WDNP_GB_L2_DISABLE_IDLE_WARM_START|WDNP_GB_L2_DISABLE_POST_GAP_HOLT;
    on_cfg.GameBubble.OutboundMinConfidencePct=0u;
    on_cfg.GameBubble.InboundMinConfidencePct=0u;
    off_cfg.GameBubble.OutboundMinConfidencePct=0u;
    off_cfg.GameBubble.InboundMinConfidencePct=0u;
    on_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*on_gb));
    off_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*off_gb));
    if(!on_gb||!off_gb||!WdnpGameBubbleInit(on_gb,&on_cfg)||!WdnpGameBubbleInit(off_gb,&off_cfg)) {
        printf("FAIL Logic2 historical-capability init\\n");
        if(on_gb){WdnpGameBubbleDestroy(on_gb);HeapFree(GetProcessHeap(),0,on_gb);}
        if(off_gb){WdnpGameBubbleDestroy(off_gb);HeapFree(GetProcessHeap(),0,off_gb);}
        return FALSE;
    }
    for(i=0u;i<count;i++) {
        WdnpGameBubbleOnPacket(on_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(off_gb,NULL,&key,&key,events[i].direction,100u,events[i].timestamp_us);
    }
    on_flow=find_flow(on_gb,&key); off_flow=find_flow(off_gb,&key);
    if(!on_flow||!off_flow||
       on_flow->TxL2IdleWarmStartUsed==0u||on_flow->RxL2IdleWarmStartUsed==0u||
       on_flow->TxL2IdleFastAdaptUsed==0u||on_flow->RxL2IdleFastAdaptUsed==0u||
       on_flow->TxL2ExpertSamples[14]==0u||on_flow->RxL2ExpertSamples[14]==0u||
       off_flow->TxL2IdleWarmStartUsed!=0u||off_flow->RxL2IdleWarmStartUsed!=0u||
       off_flow->TxL2IdleFastAdaptUsed!=0u||off_flow->RxL2IdleFastAdaptUsed!=0u||
       off_flow->TxL2IdleCadenceSamples!=0u||off_flow->RxL2IdleCadenceSamples!=0u||
       off_flow->TxL2GapSamples!=0u||off_flow->RxL2GapSamples!=0u||
       off_flow->TxL2ExpertSamples[14]!=0u||off_flow->RxL2ExpertSamples[14]!=0u) {
        printf("FAIL Logic2 bits12/13 activation OUT warm/fast/post=%u/%u/%u IN=%u/%u/%u\n",
            on_flow?on_flow->TxL2IdleWarmStartUsed:0u,
            on_flow?on_flow->TxL2IdleFastAdaptUsed:0u,
            on_flow?on_flow->TxL2ExpertSamples[14]:0u,
            on_flow?on_flow->RxL2IdleWarmStartUsed:0u,
            on_flow?on_flow->RxL2IdleFastAdaptUsed:0u,
            on_flow?on_flow->RxL2ExpertSamples[14]:0u);
        WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb);
        HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb);
        return FALSE;
    }
    printf("PASS Logic2 bits12/13 isolated activation OUT warm/fast/post=%u/%u/%u IN=%u/%u/%u\n",
        on_flow->TxL2IdleWarmStartUsed,on_flow->TxL2IdleFastAdaptUsed,on_flow->TxL2ExpertSamples[14],
        on_flow->RxL2IdleWarmStartUsed,on_flow->RxL2IdleFastAdaptUsed,on_flow->RxL2ExpertSamples[14]);
    WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb);
    HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb);

    if(!run_l2_metrics("idle-warm-long-gap",events,count,0u,&baseline,FALSE)||
       !run_l2_metrics("idle-warm-long-gap",events,count,WDNP_GB_L2_DISABLE_BIAS_CORRECTION,&no_bias,FALSE)||
       !run_l2_metrics("idle-warm-long-gap",events,count,WDNP_GB_L2_DISABLE_IDLE_WARM_START,&no_warm,FALSE)||
       !run_l2_metrics("idle-warm-long-gap",events,count,WDNP_GB_L2_DISABLE_POST_GAP_HOLT,&no_postgap,FALSE))
        return FALSE;
    for(i=0u;i<2u;i++) {
        printf("L2-ABLATION scenario=idle-warm-long-gap bit=11 %s dMAE=%+.2f dCoverage=%+.2f dEarly=%+.2f dLate=%+.2f\n",
            i==0u?"OUT":"IN",no_bias.mae[i]-baseline.mae[i],
            no_bias.coverage[i]-baseline.coverage[i],no_bias.early[i]-baseline.early[i],
            no_bias.late[i]-baseline.late[i]);
        printf("L2-ABLATION scenario=idle-warm-long-gap bit=12 %s dMAE=%+.2f dCoverage=%+.2f dEarly=%+.2f dLate=%+.2f\n",
            i==0u?"OUT":"IN",no_warm.mae[i]-baseline.mae[i],
            no_warm.coverage[i]-baseline.coverage[i],no_warm.early[i]-baseline.early[i],
            no_warm.late[i]-baseline.late[i]);
        printf("L2-ABLATION scenario=idle-warm-long-gap bit=13 %s dMAE=%+.2f dCoverage=%+.2f dEarly=%+.2f dLate=%+.2f\n",
            i==0u?"OUT":"IN",no_postgap.mae[i]-baseline.mae[i],
            no_postgap.coverage[i]-baseline.coverage[i],no_postgap.early[i]-baseline.early[i],
            no_postgap.late[i]-baseline.late[i]);
    }
    return TRUE;
}

static BOOL run_l2_packet_length_check(void)
{
    GB_TRACE_EVENT events[64];
    UINT32 count=0u,i;
    UINT64 timestamp=1000000ULL;
    for(i=0u;i<32u;i++) {
        UINT32 packet_len=(i&1u)?1200u:64u;
        if(i!=0u)timestamp+=(packet_len==64u)?10000ULL:40000ULL;
        events[count].timestamp_us=timestamp; events[count].direction=0u;
        events[count++].packet_len=packet_len;
        events[count].timestamp_us=timestamp; events[count].direction=1u;
        events[count++].packet_len=packet_len;
    }
    return run_l2_ablation_scenario("packet-length",events,count);
}

static BOOL run_l2_multi_mode_check(void)
{
    GB_TRACE_EVENT events[80];
    static const UINT64 intervals[4]={10000ULL,20000ULL,40000ULL,20000ULL};
    UINT32 count=0u,i;
    UINT64 timestamp=1000000ULL;
    for(i=0u;i<40u;i++) {
        if(i!=0u)timestamp+=intervals[(i-1u)&3u];
        events[count].timestamp_us=timestamp; events[count].direction=0u; events[count++].packet_len=100u;
        events[count].timestamp_us=timestamp; events[count].direction=1u; events[count++].packet_len=100u;
    }
    return run_l2_ablation_scenario("multi-mode",events,count);
}

static BOOL run_l2_reverse_lag_check(void)
{
    GB_TRACE_EVENT events[32];
    UINT32 count=0u,i;
    UINT64 timestamp=1000000ULL;
    for(i=0u;i<16u;i++) {
        events[count].timestamp_us=timestamp; events[count].direction=1u; events[count++].packet_len=100u;
        events[count].timestamp_us=timestamp+5000ULL; events[count].direction=0u; events[count++].packet_len=100u;
        timestamp+=20000ULL;
    }
    return run_l2_ablation_scenario("reverse-lag",events,count);
}


static BOOL run_l2_confidence_gate_bypass_check(void)
{
    WDNP_CONFIG bypass_cfg, gated_cfg;
    WDNP_GAMEBUBBLE *bypass_gb=NULL,*gated_gb=NULL;
    WDNP_FLOW_KEY key;
    WDNP_GB_FLOW *a,*b;
    UINT32 i;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    init_config(&bypass_cfg,2u,-1); init_config(&gated_cfg,2u,-1);
    bypass_cfg.GameBubble.L2TechniqueDisableMask=
        WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT |
        WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE;
    gated_cfg.GameBubble.L2TechniqueDisableMask=
        bypass_cfg.GameBubble.L2TechniqueDisableMask |
        WDNP_GB_L2_DISABLE_GATE_BYPASS;
    bypass_cfg.GameBubble.OutboundConfidenceMinSamples=0xFFFFFFFFu;
    bypass_cfg.GameBubble.InboundConfidenceMinSamples=0xFFFFFFFFu;
    gated_cfg.GameBubble.OutboundConfidenceMinSamples=0xFFFFFFFFu;
    gated_cfg.GameBubble.InboundConfidenceMinSamples=0xFFFFFFFFu;
    bypass_cfg.GameBubble.OutboundMinConfidencePct=100u;
    bypass_cfg.GameBubble.InboundMinConfidencePct=100u;
    gated_cfg.GameBubble.OutboundMinConfidencePct=100u;
    gated_cfg.GameBubble.InboundMinConfidencePct=100u;
    bypass_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*bypass_gb));
    gated_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gated_gb));
    if(!bypass_gb||!gated_gb||
       !WdnpGameBubbleInit(bypass_gb,&bypass_cfg)||
       !WdnpGameBubbleInit(gated_gb,&gated_cfg)) {
        if(bypass_gb){WdnpGameBubbleDestroy(bypass_gb);HeapFree(GetProcessHeap(),0,bypass_gb);}
        if(gated_gb){WdnpGameBubbleDestroy(gated_gb);HeapFree(GetProcessHeap(),0,gated_gb);}
        puts("FAIL Logic2 confidence gate bypass init");
        return FALSE;
    }
    for(i=0u;i<(UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0]));i++) {
        WdnpGameBubbleOnPacket(bypass_gb,NULL,&key,&key,g_l2_stable[i].direction,100u,g_l2_stable[i].timestamp_us);
        WdnpGameBubbleOnPacket(gated_gb,NULL,&key,&key,g_l2_stable[i].direction,100u,g_l2_stable[i].timestamp_us);
    }
    a=find_flow(bypass_gb,&key); b=find_flow(gated_gb,&key);
    if(!a||!b||a->TxNextArrivalUs==0u||a->RxNextArrivalUs==0u||
       a->TxConfidencePct!=0u||a->RxConfidencePct!=0u||
       a->TxEligibleDeadlineUs!=a->TxNextArrivalUs||
       a->RxEligibleDeadlineUs!=a->RxNextArrivalUs||
       b->TxEligibleDeadlineUs!=0u||b->RxEligibleDeadlineUs!=0u) {
        printf("FAIL Logic2 gate bypass TX next/deadline/conf=%llu/%llu/%u RX=%llu/%llu/%u gated=%llu/%llu\n",
            (unsigned long long)(a?a->TxNextArrivalUs:0u),
            (unsigned long long)(a?a->TxEligibleDeadlineUs:0u),a?a->TxConfidencePct:0u,
            (unsigned long long)(a?a->RxNextArrivalUs:0u),
            (unsigned long long)(a?a->RxEligibleDeadlineUs:0u),a?a->RxConfidencePct:0u,
            (unsigned long long)(b?b->TxEligibleDeadlineUs:0u),
            (unsigned long long)(b?b->RxEligibleDeadlineUs:0u));
        WdnpGameBubbleDestroy(bypass_gb); WdnpGameBubbleDestroy(gated_gb);
        HeapFree(GetProcessHeap(),0,bypass_gb); HeapFree(GetProcessHeap(),0,gated_gb);
        return FALSE;
    }
    printf("PASS Logic2 bit21 default bypass ON / bit21 set restores confidence gate; TX=%llu RX=%llu gated=0/0\n",
        (unsigned long long)a->TxEligibleDeadlineUs,
        (unsigned long long)a->RxEligibleDeadlineUs);
    WdnpGameBubbleDestroy(bypass_gb); WdnpGameBubbleDestroy(gated_gb);
    HeapFree(GetProcessHeap(),0,bypass_gb); HeapFree(GetProcessHeap(),0,gated_gb);
    return TRUE;
}


typedef struct {
    UINT32 total, eligible, warmup, missing_next, invalid_forecast, out_of_bounds;
    UINT32 confidence_gate, direction_disabled, timer_disabled, other;
} L2_DEADLINE_REASONS;

static VOID l2_count_deadline_reason(
    const WDNP_CFG_GAME_BUBBLE *gc, const WDNP_GB_FLOW *flow,
    UINT8 direction, L2_DEADLINE_REASONS *r)
{
    BOOL outbound=(direction==0u);
    UINT64 next,last,deadline;
    UINT32 samples,confidence,min_confidence;
    double forecast;
    UINT32 min_interval,max_interval;
    if(!gc||!r)return;
    r->total++;
    if(!gc->EnablePredictiveTimer){r->timer_disabled++;return;}
    if((outbound&&!gc->EnableOutbound)||(!outbound&&!gc->EnableInbound)){
        r->direction_disabled++;return;
    }
    if(!flow){r->warmup++;return;}
    if(outbound){
        next=flow->TxNextArrivalUs;last=flow->TxLastArrivalUs;
        deadline=flow->TxEligibleDeadlineUs;samples=flow->TxSamples;
        confidence=flow->TxConfidencePct;forecast=flow->TxEnsemblePredIntervalUs;
        min_confidence=gc->OutboundMinConfidencePct;
        min_interval=gc->OutboundPredictionMinIntervalUs;
        max_interval=gc->OutboundPredictionMaxIntervalUs;
    }else{
        next=flow->RxNextArrivalUs;last=flow->RxLastArrivalUs;
        deadline=flow->RxEligibleDeadlineUs;samples=flow->RxSamples;
        confidence=flow->RxConfidencePct;forecast=flow->RxEnsemblePredIntervalUs;
        min_confidence=gc->InboundMinConfidencePct;
        min_interval=gc->InboundPredictionMinIntervalUs;
        max_interval=gc->InboundPredictionMaxIntervalUs;
    }
    if(next==0u){
        if(last==0u||samples<2u)r->warmup++;
        else r->missing_next++;
        return;
    }
    if(!isfinite(forecast)||forecast<=0.0){r->invalid_forecast++;return;}
    if(forecast<(double)min_interval||forecast>(double)max_interval){
        r->out_of_bounds++;return;
    }
    if(deadline!=0u){r->eligible++;return;}
    if((gc->L2TechniqueDisableMask&WDNP_GB_L2_DISABLE_GATE_BYPASS)!=0u&&
       (confidence==0u||confidence<min_confidence)){
        r->confidence_gate++;return;
    }
    r->other++;
}

static VOID l2_print_deadline_reasons(
    const char *scenario,const char *arm,const char *direction,
    const L2_DEADLINE_REASONS *r)
{
    printf("L2-DEADLINE-REASONS scenario=%s arm=%s dir=%s total=%u eligible=%u confidence_gate=%u warmup=%u missing_next=%u invalid=%u out_of_bounds=%u direction_disabled=%u timer_disabled=%u other=%u\n",
        scenario,arm,direction,r->total,r->eligible,r->confidence_gate,
        r->warmup,r->missing_next,r->invalid_forecast,r->out_of_bounds,
        r->direction_disabled,r->timer_disabled,r->other);
}

static BOOL run_l2_deadline_reason_arm(
    const char *scenario,const GB_TRACE_EVENT *events,UINT32 count,
    BOOL bypass,BOOL confidence_stress,
    L2_DEADLINE_REASONS reasons[2])
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb=NULL;
    WDNP_FLOW_KEY key;
    UINT32 i,d;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP;key.Family=4;
    key.SrcIP[0]=0x0A000001u;key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000;key.DstPort=27015;
    init_config(&cfg,2u,-1);
    cfg.GameBubble.L2TechniqueDisableMask=
        bypass?0u:WDNP_GB_L2_DISABLE_GATE_BYPASS;
    if(confidence_stress){
        cfg.GameBubble.OutboundConfidenceMinSamples=0xFFFFFFFFu;
        cfg.GameBubble.InboundConfidenceMinSamples=0xFFFFFFFFu;
        cfg.GameBubble.OutboundMinConfidencePct=100u;
        cfg.GameBubble.InboundMinConfidencePct=100u;
    }
    memset(reasons,0,sizeof(L2_DEADLINE_REASONS)*2u);
    gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb));
    if(!gb||!WdnpGameBubbleInit(gb,&cfg)){
        if(gb){WdnpGameBubbleDestroy(gb);HeapFree(GetProcessHeap(),0,gb);}
        printf("FAIL Logic2 deadline-reason init scenario=%s bypass=%u stress=%u\n",
            scenario,bypass,confidence_stress);
        return FALSE;
    }
    for(i=0u;i<count;i++){
        WDNP_GB_FLOW *flow=find_flow(gb,&key);
        d=(UINT32)events[i].direction;
        l2_count_deadline_reason(&cfg.GameBubble,flow,events[i].direction,&reasons[d]);
        WdnpGameBubbleOnPacket(gb,NULL,&key,&key,events[i].direction,
            events[i].packet_len?events[i].packet_len:100u,events[i].timestamp_us);
    }
    for(d=0u;d<2u;d++)
        l2_print_deadline_reasons(scenario,
            bypass?(confidence_stress?"bypass-stress":"bypass-default"):
                   (confidence_stress?"gated-stress":"gated-default"),
            d==0u?"TX":"RX",&reasons[d]);
    WdnpGameBubbleDestroy(gb);HeapFree(GetProcessHeap(),0,gb);
    return TRUE;
}

static BOOL run_l2_deadline_reason_control(
    const char *scenario,const GB_TRACE_EVENT *events,UINT32 count,
    BOOL disable_timer,BOOL disable_outbound,
    L2_DEADLINE_REASONS reasons[2])
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb=NULL;
    WDNP_FLOW_KEY key;
    UINT32 i,d;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP;key.Family=4;
    key.SrcIP[0]=0x0A000001u;key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000;key.DstPort=27015;
    init_config(&cfg,2u,-1);
    cfg.GameBubble.EnablePredictiveTimer=disable_timer?FALSE:TRUE;
    cfg.GameBubble.EnableOutbound=disable_outbound?FALSE:TRUE;
    memset(reasons,0,sizeof(L2_DEADLINE_REASONS)*2u);
    gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb));
    if(!gb||!WdnpGameBubbleInit(gb,&cfg)){
        if(gb){WdnpGameBubbleDestroy(gb);HeapFree(GetProcessHeap(),0,gb);}
        printf("FAIL Logic2 deadline-reason control init scenario=%s\n",scenario);
        return FALSE;
    }
    for(i=0u;i<count;i++){
        WDNP_GB_FLOW *flow=find_flow(gb,&key);
        d=(UINT32)events[i].direction;
        l2_count_deadline_reason(&cfg.GameBubble,flow,events[i].direction,&reasons[d]);
        WdnpGameBubbleOnPacket(gb,NULL,&key,&key,events[i].direction,
            events[i].packet_len?events[i].packet_len:100u,events[i].timestamp_us);
    }
    for(d=0u;d<2u;d++)
        l2_print_deadline_reasons(scenario,disable_timer?"timer-off":"outbound-off",
            d==0u?"TX":"RX",&reasons[d]);
    WdnpGameBubbleDestroy(gb);HeapFree(GetProcessHeap(),0,gb);
    return TRUE;
}

static BOOL run_l2_deadline_reason_replay(void)
{
    L2_DEADLINE_REASONS bypass[2],gated[2],control[2];
    const GB_TRACE_EVENT *traces[]={g_idle_gap,g_rollback,g_bursts,
        g_change_point,g_l2_noisy,g_l2_stable,g_l2_random};
    const UINT32 counts[]={
        (UINT32)(sizeof(g_idle_gap)/sizeof(g_idle_gap[0])),
        (UINT32)(sizeof(g_rollback)/sizeof(g_rollback[0])),
        (UINT32)(sizeof(g_bursts)/sizeof(g_bursts[0])),
        (UINT32)(sizeof(g_change_point)/sizeof(g_change_point[0])),
        (UINT32)(sizeof(g_l2_noisy)/sizeof(g_l2_noisy[0])),
        (UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0])),
        (UINT32)(sizeof(g_l2_random)/sizeof(g_l2_random[0]))};
    const char *names[]={"idle-gaps","timestamp-rollback","bursts",
        "change-points","noisy","stable-jitter","random-jitter"};
    UINT32 i,d;
    for(i=0u;i<7u;i++){
        if(!run_l2_deadline_reason_arm(names[i],traces[i],counts[i],TRUE,FALSE,bypass)||
           !run_l2_deadline_reason_arm(names[i],traces[i],counts[i],FALSE,FALSE,gated))
            return FALSE;
        for(d=0u;d<2u;d++){
            if(bypass[d].total!=gated[d].total||
               bypass[d].confidence_gate!=0u||gated[d].confidence_gate==0u||
               bypass[d].eligible==0u||
               (bypass[d].eligible+bypass[d].warmup+bypass[d].missing_next+
                bypass[d].invalid_forecast+bypass[d].out_of_bounds+
                bypass[d].direction_disabled+bypass[d].timer_disabled+
                bypass[d].other)!=bypass[d].total||
               (gated[d].eligible+gated[d].warmup+gated[d].missing_next+
                gated[d].invalid_forecast+gated[d].out_of_bounds+
                gated[d].direction_disabled+gated[d].timer_disabled+
                gated[d].confidence_gate+gated[d].other)!=gated[d].total){
                printf("FAIL Logic2 default deadline-reason accounting scenario=%s dir=%s\\n",
                    names[i],d==0u?"TX":"RX");
                return FALSE;
            }
        }
        if(!run_l2_deadline_reason_arm(names[i],traces[i],counts[i],TRUE,TRUE,bypass)||
           !run_l2_deadline_reason_arm(names[i],traces[i],counts[i],FALSE,TRUE,gated))
            return FALSE;
        for(d=0u;d<2u;d++){
            if(bypass[d].total!=gated[d].total||
               bypass[d].confidence_gate!=0u||gated[d].confidence_gate==0u||
               bypass[d].eligible==0u||
               (bypass[d].eligible+bypass[d].warmup+bypass[d].missing_next+
                bypass[d].invalid_forecast+bypass[d].out_of_bounds+
                bypass[d].direction_disabled+bypass[d].timer_disabled+
                bypass[d].other)!=bypass[d].total||
               (gated[d].eligible+gated[d].warmup+gated[d].missing_next+
                gated[d].invalid_forecast+gated[d].out_of_bounds+
                gated[d].direction_disabled+gated[d].timer_disabled+
                gated[d].confidence_gate+gated[d].other)!=gated[d].total){
                printf("FAIL Logic2 stress deadline-reason accounting scenario=%s dir=%s\\n",
                    names[i],d==0u?"TX":"RX");
                return FALSE;
            }
        }
    }
    if(!run_l2_deadline_reason_control("guard-controls",g_l2_stable,
            (UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0])),FALSE,TRUE,control)||
       control[0].direction_disabled==0u||
       !run_l2_deadline_reason_control("guard-controls",g_l2_stable,
            (UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0])),TRUE,FALSE,control)||
       control[0].timer_disabled==0u||control[1].timer_disabled==0u){
        puts("FAIL Logic2 genuine direction/timer guard accounting");
        return FALSE;
    }
    puts("PASS Logic2 deadline-reason replay: bypass removes only confidence suppression; warm-up, invalid/bounds, direction and timer reasons remain distinct");
    return TRUE;
}

static BOOL run_l2_n5_sigma_composition_check(void)
{
    enum { ARM_NONE=0, ARM_N5_ONLY=1, ARM_SIGMA_ONLY=2, ARM_BOTH=3, ARM_COUNT=4 };
    const char *arm_names[ARM_COUNT]={"neither","N5-only","sigma-only","N5+sigma"};
    WDNP_CONFIG cfg[ARM_COUNT];
    WDNP_GAMEBUBBLE *gb[ARM_COUNT]={NULL,NULL,NULL,NULL};
    WDNP_FLOW_KEY key;
    GB_TRACE_EVENT events[100];
    UINT32 count=0u,i,arm;
    UINT64 timestamp=1000000ULL;
    WDNP_GB_FLOW *flow[ARM_COUNT];
    UINT64 tx_deadline[ARM_COUNT],rx_deadline[ARM_COUNT];
    UINT64 tx_next[ARM_COUNT],rx_next[ARM_COUNT];
    UINT64 tx_n5,rx_n5,tx_sigma,rx_sigma,tx_both,rx_both;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    for(i=0u;i<50u;i++) {
        if(i!=0u)timestamp+=(i<15u)?30000ULL:((i<35u)?5000ULL:30000ULL);
        events[count].timestamp_us=timestamp; events[count].direction=0u; events[count++].packet_len=100u;
        events[count].timestamp_us=timestamp; events[count].direction=1u; events[count++].packet_len=100u;
    }
    for(arm=0u;arm<ARM_COUNT;arm++) {
        init_config(&cfg[arm],2u,-1);
        cfg[arm].GameBubble.OutboundMinConfidencePct=0u;
        cfg[arm].GameBubble.InboundMinConfidencePct=0u;
        cfg[arm].GameBubble.L3DeadlineSigmaKPermille=180u;
        cfg[arm].GameBubble.L3DeadlineCvReferencePermille=88u;
        if(arm==ARM_NONE)
            cfg[arm].GameBubble.L2TechniqueDisableMask=
                WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE |
                WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT;
        else if(arm==ARM_N5_ONLY)
            cfg[arm].GameBubble.L2TechniqueDisableMask=
                WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT;
        else if(arm==ARM_SIGMA_ONLY)
            cfg[arm].GameBubble.L2TechniqueDisableMask=
                WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE;
        else cfg[arm].GameBubble.L2TechniqueDisableMask=0u;
        gb[arm]=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb[arm]));
        if(!gb[arm]||!WdnpGameBubbleInit(gb[arm],&cfg[arm])) {
            printf("FAIL Logic2 N5/Sigma arm init=%s\n",arm_names[arm]);
            for(i=0u;i<ARM_COUNT;i++)if(gb[i]){WdnpGameBubbleDestroy(gb[i]);HeapFree(GetProcessHeap(),0,gb[i]);}
            return FALSE;
        }
    }
    for(i=0u;i<count;i++)
        for(arm=0u;arm<ARM_COUNT;arm++)
            WdnpGameBubbleOnPacket(gb[arm],NULL,&key,&key,events[i].direction,events[i].packet_len,events[i].timestamp_us);
    for(arm=0u;arm<ARM_COUNT;arm++) {
        flow[arm]=find_flow(gb[arm],&key);
        if(!flow[arm]) {
            printf("FAIL Logic2 N5/Sigma missing flow arm=%s\n",arm_names[arm]);
            for(i=0u;i<ARM_COUNT;i++){WdnpGameBubbleDestroy(gb[i]);HeapFree(GetProcessHeap(),0,gb[i]);}
            return FALSE;
        }
        tx_deadline[arm]=flow[arm]->TxEligibleDeadlineUs;
        rx_deadline[arm]=flow[arm]->RxEligibleDeadlineUs;
        tx_next[arm]=flow[arm]->TxNextArrivalUs;
        rx_next[arm]=flow[arm]->RxNextArrivalUs;
        if(tx_next[arm]==0u||rx_next[arm]==0u||
           memcmp(&flow[arm]->TxEnsemblePredIntervalUs,&flow[0]->TxEnsemblePredIntervalUs,sizeof(double))!=0||
           memcmp(&flow[arm]->RxEnsemblePredIntervalUs,&flow[0]->RxEnsemblePredIntervalUs,sizeof(double))!=0||
           tx_next[arm]!=tx_next[0]||rx_next[arm]!=rx_next[0]) {
            printf("FAIL Logic2 N5/Sigma changed forecast/NextArrivalUs arm=%s\n",arm_names[arm]);
            for(i=0u;i<ARM_COUNT;i++){WdnpGameBubbleDestroy(gb[i]);HeapFree(GetProcessHeap(),0,gb[i]);}
            return FALSE;
        }
    }
    tx_n5=tx_deadline[0]-tx_deadline[1];
    rx_n5=rx_deadline[0]-rx_deadline[1];
    tx_sigma=tx_deadline[0]-tx_deadline[2];
    rx_sigma=rx_deadline[0]-rx_deadline[2];
    tx_both=tx_deadline[0]-tx_deadline[3];
    rx_both=rx_deadline[0]-rx_deadline[3];
    printf("L2-N5-SIGMA TX base=%llu N5=%llu sigma=%llu both=%llu shifts N5=%llu sigma=%llu both=%llu sum=%llu\n",
        (unsigned long long)tx_deadline[0],(unsigned long long)tx_deadline[1],
        (unsigned long long)tx_deadline[2],(unsigned long long)tx_deadline[3],
        (unsigned long long)tx_n5,(unsigned long long)tx_sigma,
        (unsigned long long)tx_both,(unsigned long long)(tx_n5+tx_sigma));
    printf("L2-N5-SIGMA RX base=%llu N5=%llu sigma=%llu both=%llu shifts N5=%llu sigma=%llu both=%llu sum=%llu\\n",
        (unsigned long long)rx_deadline[0],(unsigned long long)rx_deadline[1],
        (unsigned long long)rx_deadline[2],(unsigned long long)rx_deadline[3],
        (unsigned long long)rx_n5,(unsigned long long)rx_sigma,
        (unsigned long long)rx_both,(unsigned long long)(rx_n5+rx_sigma));
    printf("L2-N5-SIGMA active-regime offsets TX regime=%u offset=%.3f RX regime=%u offset=%.3f\n",
        flow[1]->TxL2Regime,flow[1]->TxL2EmpiricalOffsetUs[flow[1]->TxL2Regime<4u?flow[1]->TxL2Regime:0u],
        flow[1]->RxL2Regime,flow[1]->RxL2EmpiricalOffsetUs[flow[1]->RxL2Regime<4u?flow[1]->RxL2Regime:0u]);
    /* Trace-specific observed directional N5 effect: positive TX offset, no RX offset. */
    /* This trace learns a positive N5 deadline offset for TX, but not RX.
     * Sigma is active in both directions. Do not manufacture an RX N5 delta. */
    if(tx_deadline[0]==0u||rx_deadline[0]==0u||
       tx_n5==0u||tx_sigma==0u||rx_sigma==0u||rx_n5!=0u||
       tx_deadline[3]>=tx_deadline[1]||tx_deadline[3]>=tx_deadline[2]||
       rx_deadline[3]!=rx_deadline[2]||
       (tx_both+2u<tx_n5+tx_sigma)||(tx_both>tx_n5+tx_sigma+2u)) {
        puts("FAIL Logic2 N5/Sigma composition: expected TX N5+Sigma accumulation and RX Sigma-only on this trace");
        for(i=0u;i<ARM_COUNT;i++){WdnpGameBubbleDestroy(gb[i]);HeapFree(GetProcessHeap(),0,gb[i]);}
        return FALSE;
    }
    puts("PASS Logic2 N5 then Sigma: TX shifts accumulate; RX has no positive N5 offset and Sigma alone shifts; forecast/NextArrivalUs unchanged");
    for(i=0u;i<ARM_COUNT;i++){WdnpGameBubbleDestroy(gb[i]);HeapFree(GetProcessHeap(),0,gb[i]);}
    return TRUE;
}

static BOOL run_l2_empirical_quantile_check(void)
{
    GB_TRACE_EVENT events[100];
    UINT32 count=0u,i,shifted_on=0u,shifted_off=0u;
    UINT64 timestamp=1000000ULL;
    WDNP_CONFIG on_cfg,off_cfg;
    WDNP_GAMEBUBBLE *on_gb=NULL,*off_gb=NULL;
    WDNP_FLOW_KEY key;
    WDNP_GB_FLOW *a,*b;
    L2_METRICS baseline,no_n5;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    for(i=0u;i<50u;i++) {
        if(i!=0u)timestamp+=(i<15u)?30000ULL:((i<35u)?5000ULL:30000ULL);
        events[count].timestamp_us=timestamp; events[count].direction=0u; events[count++].packet_len=100u;
        events[count].timestamp_us=timestamp; events[count].direction=1u; events[count++].packet_len=100u;
    }
    init_config(&on_cfg,2u,-1); init_config(&off_cfg,2u,-1);
    on_cfg.GameBubble.OutboundMinConfidencePct=0u; on_cfg.GameBubble.InboundMinConfidencePct=0u;
    off_cfg.GameBubble.OutboundMinConfidencePct=0u; off_cfg.GameBubble.InboundMinConfidencePct=0u;
    /* Isolate N5 from the now-default sigma shift (bit 15). */
    on_cfg.GameBubble.L2TechniqueDisableMask=WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT;
    off_cfg.GameBubble.L2TechniqueDisableMask=
        WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE |
        WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT;
    on_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*on_gb));
    off_gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*off_gb));
    if(!on_gb||!off_gb||!WdnpGameBubbleInit(on_gb,&on_cfg)||!WdnpGameBubbleInit(off_gb,&off_cfg)) {
        if(on_gb){WdnpGameBubbleDestroy(on_gb);HeapFree(GetProcessHeap(),0,on_gb);}
        if(off_gb){WdnpGameBubbleDestroy(off_gb);HeapFree(GetProcessHeap(),0,off_gb);}
        printf("FAIL Logic2 N5 init\n"); return FALSE;
    }
    for(i=0u;i<count;i++) {
        WdnpGameBubbleOnPacket(on_gb,NULL,&key,&key,events[i].direction,events[i].packet_len,events[i].timestamp_us);
        WdnpGameBubbleOnPacket(off_gb,NULL,&key,&key,events[i].direction,events[i].packet_len,events[i].timestamp_us);
        a=find_flow(on_gb,&key); b=find_flow(off_gb,&key);
        if(!a||!b||
           memcmp(&a->TxEnsemblePredIntervalUs,&b->TxEnsemblePredIntervalUs,sizeof(double))!=0||
           memcmp(&a->RxEnsemblePredIntervalUs,&b->RxEnsemblePredIntervalUs,sizeof(double))!=0||
           a->TxNextArrivalUs!=b->TxNextArrivalUs||a->RxNextArrivalUs!=b->RxNextArrivalUs) {
            printf("FAIL Logic2 bit20 changed forecast or NextArrivalUs packet=%u\n",i);
            WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb);
            HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb);
            return FALSE;
        }
        if(a->TxEligibleDeadlineUs!=0u&&a->TxNextArrivalUs!=0u&&a->TxEligibleDeadlineUs<a->TxNextArrivalUs)shifted_on++;
        if(a->RxEligibleDeadlineUs!=0u&&a->RxNextArrivalUs!=0u&&a->RxEligibleDeadlineUs<a->RxNextArrivalUs)shifted_on++;
        if(b->TxEligibleDeadlineUs!=0u&&b->TxNextArrivalUs!=0u&&b->TxEligibleDeadlineUs<b->TxNextArrivalUs)shifted_off++;
        if(b->RxEligibleDeadlineUs!=0u&&b->RxNextArrivalUs!=0u&&b->RxEligibleDeadlineUs<b->RxNextArrivalUs)shifted_off++;
    }
    a=find_flow(on_gb,&key);
    if(shifted_on==0u||shifted_off!=0u||!a||
       (a->TxL2EmpiricalOffsetUs[0]==0.0&&a->TxL2EmpiricalOffsetUs[1]==0.0&&
        a->TxL2EmpiricalOffsetUs[2]==0.0&&a->TxL2EmpiricalOffsetUs[3]==0.0)||
       (a->RxL2EmpiricalOffsetUs[0]==0.0&&a->RxL2EmpiricalOffsetUs[1]==0.0&&
        a->RxL2EmpiricalOffsetUs[2]==0.0&&a->RxL2EmpiricalOffsetUs[3]==0.0)) {
        printf("FAIL Logic2 bit20 empirical deadline shift on/off=%u/%u\n",shifted_on,shifted_off);
        WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb);
        HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb);
        return FALSE;
    }
    WdnpGameBubbleDestroy(on_gb); WdnpGameBubbleDestroy(off_gb);
    HeapFree(GetProcessHeap(),0,on_gb); HeapFree(GetProcessHeap(),0,off_gb);
    printf("PASS Logic2 bit20 empirical quantile shifts only eligible deadline; shifted=%u disabled=%u\n",
        shifted_on,shifted_off);
    if(!run_l2_metrics("empirical-quantile",events,count,0u,&baseline,FALSE)||
       !run_l2_metrics("empirical-quantile",events,count,WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE,&no_n5,FALSE))
        return FALSE;
    for(i=0u;i<2u;i++)
        printf("L2-ABLATION scenario=empirical-quantile bit=20 %s dMAE=%+.2f dCoverage=%+.2f dEarly=%+.2f dLate=%+.2f\n",
            i==0u?"OUT":"IN",no_n5.mae[i]-baseline.mae[i],
            no_n5.coverage[i]-baseline.coverage[i],no_n5.early[i]-baseline.early[i],
            no_n5.late[i]-baseline.late[i]);
    return TRUE;
}

static BOOL run_l2_ablation_suite(void)
{
    if(!run_l2_ablation_scenario("noisy",g_l2_noisy,(UINT32)(sizeof(g_l2_noisy)/sizeof(g_l2_noisy[0]))) ||
       !run_l2_ablation_scenario("idle-to-burst",g_idle_gap,(UINT32)(sizeof(g_idle_gap)/sizeof(g_idle_gap[0]))) ||
       !run_l2_ablation_scenario("burst-entry-exit",g_bursts,(UINT32)(sizeof(g_bursts)/sizeof(g_bursts[0]))) ||
       !run_l2_ablation_scenario("stable-jitter",g_l2_stable,(UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0]))) ||
       !run_l2_ablation_scenario("random-jitter",g_l2_random,(UINT32)(sizeof(g_l2_random)/sizeof(g_l2_random[0]))))
        return FALSE;
    printf("L2-ABLATION bit=11 signed-forecast-bias WIRED; short fixture remains below 8-sample activation floor\n");
    printf("L2-ABLATION bit=12 idle-warm-start-fast-adapt WIRED; dedicated long-gap trace below\n");
    printf("L2-ABLATION bit=13 post-gap-holt-warm-candidate WIRED; dedicated long-gap trace below\n");
    printf("L2-ABLATION bit=16 N1-absolute-arrival-grid WIRED and individually ablated\n");
    printf("L2-ABLATION bit=17 N2-packet-length-cadence WIRED and individually ablated\n");
    printf("L2-ABLATION bit=18 N3-multi-mode-interval WIRED; dedicated multi-mode fixture below\n");
    printf("L2-ABLATION bit=19 N4-reverse-lag WIRED; dedicated reply-driven fixture below\n");
    printf("L2-ABLATION bit=20 N5-empirical-quantile-deadline WIRED; dedicated deadline-only test below\n");
    return TRUE;
}

/* Logic 2 Best-of must remain available when Long and/or PLL are
 * independently disabled. This checks the production TX and RX paths. */
static BOOL run_l2_best_of_independence_check(void)
{
    static const UINT32 masks[] = {
        WDNP_GB_L2_DISABLE_LONG_TIMESCALE,
        WDNP_GB_L2_DISABLE_PHASE_PLL,
        WDNP_GB_L2_DISABLE_LONG_TIMESCALE | WDNP_GB_L2_DISABLE_PHASE_PLL,
        WDNP_GB_L2_DISABLE_BEST_OF
    };
    static const char *names[] = {
        "long-off", "pll-off", "long-and-pll-off", "best-of-off"
    };
    UINT32 c, i;
    for (c = 0u; c < (UINT32)(sizeof(masks) / sizeof(masks[0])); ++c) {
        WDNP_CONFIG cfg;
        WDNP_GAMEBUBBLE *gb;
        WDNP_FLOW_KEY key;
        WDNP_GB_FLOW *flow;
        UINT64 timestamp = 1000000ULL;
        init_config(&cfg, 2u, -1);
        cfg.GameBubble.L2TechniqueDisableMask = masks[c];
        cfg.GameBubble.BayesianMinSamples = 4u;
        cfg.GameBubble.LongTimescaleMinSamples = 4u;
        cfg.GameBubble.PhasePllMinSamples = 4u;
        cfg.GameBubble.OutboundMinConfidencePct = 0u;
        cfg.GameBubble.InboundMinConfidencePct = 0u;
        memset(&key, 0, sizeof(key));
        key.Protocol = WDNP_IPPROTO_UDP;
        key.Family = 4;
        key.SrcIP[0] = 0x0A000001u;
        key.DstIP[0] = 0x0A000002u;
        key.SrcPort = 40000;
        key.DstPort = 27015;
        gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
        if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
            if (gb) HeapFree(GetProcessHeap(), 0, gb);
            printf("FAIL Logic2 Best-of init case=%s\n", names[c]);
            return FALSE;
        }
        for (i = 0u; i < 64u; ++i) {
            WdnpGameBubbleOnPacket(gb, NULL, &key, &key, 0u, 100u, timestamp);
            WdnpGameBubbleOnPacket(gb, NULL, &key, &key, 1u, 100u, timestamp);
            timestamp += 16667ULL;
        }
        flow = find_flow(gb, &key);
        if (!flow) {
            printf("FAIL Logic2 Best-of missing flow case=%s\n", names[c]);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            return FALSE;
        }
        if (c == 3u) {
            if (flow->TxL2BestOfPredIntervalUs != 0.0 ||
                flow->RxL2BestOfPredIntervalUs != 0.0) {
                printf("FAIL Logic2 Best-of disable bit ignored TX/RX=%f/%f\n",
                    flow->TxL2BestOfPredIntervalUs, flow->RxL2BestOfPredIntervalUs);
                WdnpGameBubbleDestroy(gb);
                HeapFree(GetProcessHeap(), 0, gb);
                return FALSE;
            }
        } else if (!(flow->TxL2BestOfPredIntervalUs > 0.0) ||
                   !(flow->TxL2BestOfPredIntervalUs <=
                       (double)cfg.GameBubble.OutboundPredictionMaxIntervalUs) ||
                   !(flow->RxL2BestOfPredIntervalUs > 0.0) ||
                   !(flow->RxL2BestOfPredIntervalUs <=
                       (double)cfg.GameBubble.InboundPredictionMaxIntervalUs)) {
            printf("FAIL Logic2 Best-of unavailable case=%s TX/RX=%f/%f\n",
                names[c], flow->TxL2BestOfPredIntervalUs, flow->RxL2BestOfPredIntervalUs);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            return FALSE;
        }
        printf("PASS Logic2 Best-of independent case=%s TX=%s RX=%s\n",
            names[c], flow->TxL2BestOfPredIntervalUs > 0.0 ? "active" : "off",
            flow->RxL2BestOfPredIntervalUs > 0.0 ? "active" : "off");
        WdnpGameBubbleDestroy(gb);
        HeapFree(GetProcessHeap(), 0, gb);
    }
    return TRUE;
}

/* Logic 2 inherits the trained-flow idle-gap rule even if the old
 * deadline has not exceeded the configured grace window. The same event
 * resets AR(2) and activates the L2 idle warm-start for both directions. */
static BOOL run_l2_deadline_grace_idle_check(void)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb;
    WDNP_FLOW_KEY key;
    WDNP_GB_FLOW *flow;
    UINT64 timestamp=1000000ULL;
    UINT32 i;
    init_config(&cfg,2u,-1);
    cfg.GameBubble.OutboundIdleResetMs=2000u;
    cfg.GameBubble.InboundIdleResetMs=2000u;
    cfg.GameBubble.OutboundPredictionErrorMinSamples=8u;
    cfg.GameBubble.InboundPredictionErrorMinSamples=8u;
    cfg.GameBubble.OutboundMinConfidencePct=0u;
    cfg.GameBubble.InboundMinConfidencePct=0u;
    memset(&key,0,sizeof(key));
    key.Protocol=WDNP_IPPROTO_UDP; key.Family=4;
    key.SrcIP[0]=0x0A000001u; key.DstIP[0]=0x0A000002u;
    key.SrcPort=40000; key.DstPort=27015;
    gb=(WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*gb));
    if(!gb||!WdnpGameBubbleInit(gb,&cfg)) {
        if(gb)HeapFree(GetProcessHeap(),0,gb);
        printf("FAIL Logic2 grace-idle init\n");
        return FALSE;
    }
    for(i=0u;i<12u;i++) {
        WdnpGameBubbleOnPacket(gb,NULL,&key,&key,0u,100u,timestamp);
        WdnpGameBubbleOnPacket(gb,NULL,&key,&key,1u,100u,timestamp);
        timestamp+=1900000ULL;
    }
    flow=find_flow(gb,&key);
    if(!flow||flow->TxNextArrivalUs==0u||flow->RxNextArrivalUs==0u) {
        printf("FAIL Logic2 grace-idle missing prior forecasts\n");
        WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb);
        return FALSE;
    }
    timestamp+=200000ULL;
    /* Ensure the ordinary IsIdleGap predicate would not classify this
     * 2.1s interval: the old forecast is no more than 2s behind arrival. */
    if((timestamp>flow->TxNextArrivalUs &&
        timestamp-flow->TxNextArrivalUs>2000000ULL) ||
       (timestamp>flow->RxNextArrivalUs &&
        timestamp-flow->RxNextArrivalUs>2000000ULL)) {
        printf("FAIL Logic2 grace-idle fixture exceeds deadline grace TX/RX=%llu/%llu\n",
            (unsigned long long)(timestamp>flow->TxNextArrivalUs?timestamp-flow->TxNextArrivalUs:0u),
            (unsigned long long)(timestamp>flow->RxNextArrivalUs?timestamp-flow->RxNextArrivalUs:0u));
        WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb);
        return FALSE;
    }
    WdnpGameBubbleOnPacket(gb,NULL,&key,&key,0u,100u,timestamp);
    WdnpGameBubbleOnPacket(gb,NULL,&key,&key,1u,100u,timestamp);
    if(flow->TxL2IdleWarmStartUsed==0u||flow->RxL2IdleWarmStartUsed==0u||
       flow->TxL2GapSamples==0u||flow->RxL2GapSamples==0u||
       flow->TxAr2Samples!=0u||flow->RxAr2Samples!=0u) {
        printf("FAIL Logic2 grace-idle OUT warm/gap/AR2=%u/%u/%u IN=%u/%u/%u\n",
            flow->TxL2IdleWarmStartUsed,flow->TxL2GapSamples,flow->TxAr2Samples,
            flow->RxL2IdleWarmStartUsed,flow->RxL2GapSamples,flow->RxAr2Samples);
        WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb);
        return FALSE;
    }
    printf("PASS Logic2 deadline-grace idle OUT warm/gap/AR2=%u/%u/%u IN=%u/%u/%u\n",
        flow->TxL2IdleWarmStartUsed,flow->TxL2GapSamples,flow->TxAr2Samples,
        flow->RxL2IdleWarmStartUsed,flow->RxL2GapSamples,flow->RxAr2Samples);
    WdnpGameBubbleDestroy(gb); HeapFree(GetProcessHeap(),0,gb);
    return TRUE;
}

static BOOL run_l2_direction_reset_isolation(void)
{
    if (!WdnpGameBubbleTestL2UnionResetDirection(TRUE)) {
        puts("FAIL Logic2 OUT reset did not clear only OUT union state");
        return FALSE;
    }
    if (!WdnpGameBubbleTestL2UnionResetDirection(FALSE)) {
        puts("FAIL Logic2 IN reset did not clear only IN union state");
        return FALSE;
    }
    puts("PASS Logic2 direction reset clears its Legacy shadow and all L2 experts without cross-direction state loss");
    return TRUE;
}


static BOOL run_l2_stats_json_check(void)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb;
    char *json;
    init_config(&cfg, 2u, -1);
    gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
    if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
        if (gb) HeapFree(GetProcessHeap(), 0, gb);
        puts("FAIL Logic2 stats JSON initialization");
        return FALSE;
    }
    json = WdnpGameBubbleStatsJson(gb);
    if (!json || !strstr(json, "\"logic2_ab_counters\"") ||
        json[0] != '{' || json[strlen(json) - 1] != '}') {
        puts("FAIL Logic2 dedicated stats JSON suffix");
        if (json) HeapFree(GetProcessHeap(), 0, json);
        WdnpGameBubbleDestroy(gb);
        HeapFree(GetProcessHeap(), 0, gb);
        return FALSE;
    }
    puts("PASS Logic2 stats use separate JSON telemetry suffix");
    HeapFree(GetProcessHeap(), 0, json);
    WdnpGameBubbleDestroy(gb);
    HeapFree(GetProcessHeap(), 0, gb);
    return TRUE;
}

typedef struct {
    volatile LONG64 TotalUs;
    volatile LONG64 MaxUs;
    volatile LONG64 Calls;
    LARGE_INTEGER Frequency;
} GB_CAPTURE_METRICS;

typedef struct {
    WDNP_GAMEBUBBLE *gb;
    WDNP_FLOW_KEY key;
    UINT64 timestamp_us;
    HANDLE start_event;
    GB_CAPTURE_METRICS *metrics;
} GB_CAPTURE_THREAD_ARG;

typedef struct {
    WDNP_GAMEBUBBLE *gb;
    HANDLE start_event;
} GB_CAPTURE_AUX_ARG;

static DWORD WINAPI gb_capture_reader_thread(LPVOID context)
{
    GB_CAPTURE_THREAD_ARG *arg = (GB_CAPTURE_THREAD_ARG *)context;
    LARGE_INTEGER before, after;
    UINT64 elapsed_us;
    LONG64 old_max;
    WaitForSingleObject(arg->start_event, INFINITE);
    QueryPerformanceCounter(&before);
    WdnpGameBubbleOnCapturePacket(arg->gb, NULL, &arg->key, &arg->key,
                                  0u, NULL, 0u, 100u, arg->timestamp_us, TRUE);
    QueryPerformanceCounter(&after);
    elapsed_us = (UINT64)(after.QuadPart - before.QuadPart) * 1000000ULL /
                 (UINT64)arg->metrics->Frequency.QuadPart;
    InterlockedAdd64(&arg->metrics->TotalUs, (LONG64)elapsed_us);
    InterlockedIncrement64(&arg->metrics->Calls);
    old_max = InterlockedCompareExchange64(&arg->metrics->MaxUs, 0, 0);
    while (elapsed_us > (UINT64)old_max) {
        LONG64 seen = InterlockedCompareExchange64(&arg->metrics->MaxUs,
                                                    (LONG64)elapsed_us, old_max);
        if (seen == old_max) break;
        old_max = seen;
    }
    return 0;
}

/* Exercise production capture with concurrent readers, Tick and the lock-free
 * spin-deadline reader; capture call latency includes lock wait + update time. */
static DWORD WINAPI gb_capture_tick_thread(LPVOID context)
{
    GB_CAPTURE_AUX_ARG *arg = (GB_CAPTURE_AUX_ARG *)context;
    UINT32 i;
    WaitForSingleObject(arg->start_event, INFINITE);
    for (i = 0u; i < 128u; ++i)
        WdnpGameBubbleTick(arg->gb, (UINT64)i + 1ULL);
    return 0;
}

static DWORD WINAPI gb_capture_spin_reader_thread(LPVOID context)
{
    GB_CAPTURE_AUX_ARG *arg = (GB_CAPTURE_AUX_ARG *)context;
    UINT32 i;
    WaitForSingleObject(arg->start_event, INFINITE);
    for (i = 0u; i < 250000u; ++i)
        (VOID)InterlockedCompareExchange64(
            (volatile LONG64 *)&arg->gb->EarliestNextArrivalUs, 0, 0);
    return 0;
}

static BOOL run_capture_timestamp_multireader_idle_reset(void)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb = NULL;
    WDNP_FLOW_KEY key;
    WDNP_GB_FLOW *flow;
    HANDLE start_event = NULL;
    HANDLE threads[8] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL };
    GB_CAPTURE_THREAD_ARG args[6];
    GB_CAPTURE_AUX_ARG aux;
    GB_CAPTURE_METRICS metrics;
    static const UINT32 order[6] = { 3u, 1u, 6u, 2u, 5u, 4u };
    UINT64 timestamp = 1000000ULL, expected_latest;
    UINT32 i, created = 0u;
    BOOL ok = FALSE;

    memset(&metrics, 0, sizeof(metrics));
    if (!QueryPerformanceFrequency(&metrics.Frequency) || metrics.Frequency.QuadPart <= 0)
        return FALSE;
    init_config(&cfg, 3u, -1);
    cfg.GameBubble.OutboundIdleResetMs = 2000u;
    memset(&key, 0, sizeof(key));
    key.Protocol = WDNP_IPPROTO_UDP;
    key.Family = 4u;
    key.SrcIP[0] = 0x0A000001u;
    key.DstIP[0] = 0x0A000002u;
    key.SrcPort = 40000u;
    key.DstPort = 27015u;

    gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
    if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
        puts("FAIL capture multireader init");
        goto cleanup;
    }
    for (i = 0u; i < 8u; ++i) {
        WdnpGameBubbleOnCapturePacket(gb, NULL, &key, &key, 0u, NULL, 0u, 100u,
                                      timestamp, TRUE);
        timestamp += 16667ULL;
    }

    start_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!start_event) {
        puts("FAIL capture multireader start event");
        goto cleanup;
    }
    aux.gb = gb;
    aux.start_event = start_event;
    expected_latest = timestamp + 6ULL * 16667ULL;
    for (i = 0u; i < 6u; ++i) {
        args[i].gb = gb;
        args[i].key = key;
        args[i].timestamp_us = timestamp + (UINT64)order[i] * 16667ULL;
        args[i].start_event = start_event;
        args[i].metrics = &metrics;
        threads[i] = CreateThread(NULL, 0, gb_capture_reader_thread, &args[i], 0, NULL);
        if (!threads[i]) {
            puts("FAIL capture multireader thread creation");
            goto release_threads;
        }
        created++;
    }
    threads[6] = CreateThread(NULL, 0, gb_capture_tick_thread, &aux, 0, NULL);
    if (!threads[6]) goto release_threads;
    created++;
    threads[7] = CreateThread(NULL, 0, gb_capture_spin_reader_thread, &aux, 0, NULL);
    if (!threads[7]) goto release_threads;
    created++;

release_threads:
    SetEvent(start_event);
    if (created != 0u)
        WaitForMultipleObjects(created, threads, TRUE, INFINITE);
    for (i = 0u; i < created; ++i) {
        CloseHandle(threads[i]);
        threads[i] = NULL;
    }
    if (created != 8u)
        goto cleanup;

    flow = find_flow(gb, &key);
    if (!flow || flow->TxLastArrivalUs != expected_latest ||
        !WdnpGameBubbleWasCaptureObserved(gb, &key, 0u, expected_latest) ||
        !WdnpGameBubbleWasCaptureObserved(gb, &key, 0u, expected_latest - 1ULL)) {
        puts("FAIL capture multireader accepted timestamp did not remain monotonic");
        goto cleanup;
    }

    if (metrics.Calls != 6 || metrics.Frequency.QuadPart <= 0) {
        puts("FAIL capture lock measurement counters");
        goto cleanup;
    }
    printf("capture callback latency with Tick/spin: readers=%lld tick_calls=128 spin_reads=250000 avg=%.3f us max=%lld us\n",
           metrics.Calls, (double)metrics.TotalUs / (double)metrics.Calls, metrics.MaxUs);

    timestamp = expected_latest + 5000000ULL;
    WdnpGameBubbleOnCapturePacket(gb, NULL, &key, &key, 0u, NULL, 0u, 100u,
                                  timestamp, TRUE);
    flow = find_flow(gb, &key);
    if (!flow || flow->TxLastArrivalUs != timestamp ||
        flow->TxL3WarmStartPending == 0u) {
        puts("FAIL capture idle gap did not preserve Logic 3 idle warm-start behavior");
        goto cleanup;
    }
    puts("PASS production capture wrapper: concurrent readers monotonic; stale duplicates skipped; idle reset/warm-start retained");
    ok = TRUE;

cleanup:
    for (i = 0u; i < 8u; ++i) {
        if (threads[i]) CloseHandle(threads[i]);
    }
    if (start_event) CloseHandle(start_event);
    if (gb) {
        WdnpGameBubbleDestroy(gb);
        HeapFree(GetProcessHeap(), 0, gb);
    }
    return ok;
}

#ifndef WDNP_GB_REPLAY_ALL
int main(void)
{
    UINT64 l2_dispatch_before = WdnpGameBubbleTestL2DispatchCount();
    UINT64 comparisons = 0;
    UINT32 mode, trace;
    const char *trace_names[] = { "idle-gaps", "timestamp-rollback", "bursts", "change-points" };
    const GB_TRACE_EVENT *traces[] = { g_idle_gap, g_rollback, g_bursts, g_change_point };
    if (!run_capture_timestamp_multireader_idle_reset()) return 1;
    const UINT32 trace_counts[] = {
        (UINT32)(sizeof(g_idle_gap) / sizeof(g_idle_gap[0])),
        (UINT32)(sizeof(g_rollback) / sizeof(g_rollback[0])),
        (UINT32)(sizeof(g_bursts) / sizeof(g_bursts[0])),
        (UINT32)(sizeof(g_change_point) / sizeof(g_change_point[0]))
    };

    for (mode = 0; mode <= (UINT32)(sizeof(g_technique_names) / sizeof(g_technique_names[0])); ++mode) {
        int disabled = mode == 0 ? -1 : (int)mode - 1;
        const char *mode_name = mode == 0 ? "all-on" : g_technique_names[disabled];
        for (trace = 0; trace < 4; ++trace) {
            if (!run_trace(mode_name, trace_names[trace], traces[trace], trace_counts[trace],
                    disabled, &comparisons))
                return 1;
        }
    }
    if (!run_l2_force_enable_check("noisy",g_l2_noisy,(UINT32)(sizeof(g_l2_noisy)/sizeof(g_l2_noisy[0]))) ||
        !run_l2_force_enable_check("idle-to-burst",g_idle_gap,(UINT32)(sizeof(g_idle_gap)/sizeof(g_idle_gap[0]))) ||
        !run_l2_force_enable_check("burst-entry-exit",g_bursts,(UINT32)(sizeof(g_bursts)/sizeof(g_bursts[0]))) ||
        !run_l2_force_enable_check("stable-jitter",g_l2_stable,(UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0]))) ||
        !run_l2_force_enable_check("random-jitter",g_l2_random,(UINT32)(sizeof(g_l2_random)/sizeof(g_l2_random[0]))))
        return 1;
    if (!run_l2_shared_scheduling_toggle_preservation()) return 1;
    if (!run_l2_direction_reset_isolation()) return 1;
    if (!run_l2_best_of_independence_check()) return 1;
    if (!run_l2_deadline_grace_idle_check()) return 1;
    if (!run_l2_voting_toggle_check("noisy",g_l2_noisy,(UINT32)(sizeof(g_l2_noisy)/sizeof(g_l2_noisy[0]))) ||
        !run_l2_voting_toggle_check("stable-jitter",g_l2_stable,(UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0]))))
        return 1;
    if (!run_l2_effective_shadow_differential("idle-gaps",g_idle_gap,(UINT32)(sizeof(g_idle_gap)/sizeof(g_idle_gap[0]))) ||
        !run_l2_effective_shadow_differential("timestamp-rollback",g_rollback,(UINT32)(sizeof(g_rollback)/sizeof(g_rollback[0]))) ||
        !run_l2_effective_shadow_differential("bursts",g_bursts,(UINT32)(sizeof(g_bursts)/sizeof(g_bursts[0]))) ||
        !run_l2_effective_shadow_differential("change-points",g_change_point,(UINT32)(sizeof(g_change_point)/sizeof(g_change_point[0]))))
        return 1;
    if (!run_l2_per_packet_cost()) return 1;
    if (!run_l2_sigma_mask_check(g_l2_stable,(UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0])))) return 1;
    if (!run_l2_confidence_gate_bypass_check()) return 1;
    if (!run_l2_n5_sigma_composition_check()) return 1;
    if (!run_l2_deadline_reason_replay()) return 1;
    if (!run_l2_metrics("noisy",g_l2_noisy,(UINT32)(sizeof(g_l2_noisy)/sizeof(g_l2_noisy[0])),0u,NULL,TRUE) ||
        !run_l2_metrics("idle-to-burst",g_idle_gap,(UINT32)(sizeof(g_idle_gap)/sizeof(g_idle_gap[0])),0u,NULL,TRUE) ||
        !run_l2_metrics("burst-entry-exit",g_bursts,(UINT32)(sizeof(g_bursts)/sizeof(g_bursts[0])),0u,NULL,TRUE) ||
        !run_l2_metrics("stable-jitter",g_l2_stable,(UINT32)(sizeof(g_l2_stable)/sizeof(g_l2_stable[0])),0u,NULL,TRUE) ||
        !run_l2_metrics("random-jitter",g_l2_random,(UINT32)(sizeof(g_l2_random)/sizeof(g_l2_random[0])),0u,NULL,TRUE))
        return 1;
    if (!run_l2_ablation_suite()) return 1;
    if (!run_l2_idle_warm_start_and_postgap_check()) return 1;
    if (!run_l2_packet_length_check()) return 1;
    if (!run_l2_multi_mode_check()) return 1;
    if (!run_l2_reverse_lag_check()) return 1;
    if (!run_l2_empirical_quantile_check()) return 1;
    if (!run_l2_stats_json_check()) return 1;
    if (WdnpGameBubbleTestL2DispatchCount() <= l2_dispatch_before) {
        puts("FAIL Logic2 selector did not enter dedicated production dispatcher");
        return 1;
    }
    puts("PASS Logic2 selector 2 reaches dedicated production dispatcher");
    printf("PASS: raw-config Logic 0 vs independent legacy shadow; comparisons=%llu\n",
        (unsigned long long)comparisons);
    return 0;
}

#endif /* !WDNP_GB_REPLAY_ALL */

/* Replay-only entry point over the existing test defaults; production
 * predictor logic remains linked from dll/np/windivert_np_gamebubble.c. */
VOID WdnpGameBubbleReplayInitConfig(WDNP_CONFIG *cfg,
                                    UINT32 inbound_logic,
                                    UINT32 outbound_logic)
{
    if (!cfg) return;
    init_config(cfg, outbound_logic, -1);
    cfg->GameBubble.InboundUseResetBasedModelLogic = inbound_logic;
    cfg->GameBubble.OutboundUseResetBasedModelLogic = outbound_logic;
}
