#define UNICODE
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "windivert_np_gamebubble.h"
#include "windivert_np_core.h"
#include "windivert_np_rtt.h"

VOID WdnpZero(PVOID p, SIZE_T n) { memset(p, 0, n); }
UINT64 WdnpNowMs(VOID) { return 1; }
UINT64 WdnpNowUs(VOID) { return 1; }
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

typedef struct {
    UINT64 timestamp_us;
    UINT8 direction;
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
            shadow_forecast = shadow_flow->L2LegacyShadow.TxEnsemblePredIntervalUs;
            actual_next = actual_flow->TxNextArrivalUs;
            shadow_next = shadow_flow->L2LegacyShadow.TxNextArrivalUs;
        } else {
            actual_forecast = actual_flow->RxEnsemblePredIntervalUs;
            shadow_forecast = shadow_flow->L2LegacyShadow.RxEnsemblePredIntervalUs;
            actual_next = actual_flow->RxNextArrivalUs;
            shadow_next = shadow_flow->L2LegacyShadow.RxNextArrivalUs;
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

int main(void)
{
    UINT64 comparisons = 0;
    UINT32 mode, trace;
    const char *trace_names[] = { "idle-gaps", "timestamp-rollback", "bursts", "change-points" };
    const GB_TRACE_EVENT *traces[] = { g_idle_gap, g_rollback, g_bursts, g_change_point };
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
    printf("PASS: production Logic 0 vs independent Logic 2 legacy shadow; comparisons=%llu\n",
        (unsigned long long)comparisons);
    return 0;
}
