#define UNICODE
#include <stddef.h>
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "windivert_np_gamebubble.h"
#include "windivert_np_core.h"
#include "windivert_np_rtt.h"
#include "windivert_np_gamebubble_memory_trainer.h"

VOID WdnpCopy(PVOID d, const VOID *src, SIZE_T n) { memcpy(d, src, n); }
UINT32 WdnpBe32(const UINT8 *p) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
}
VOID WdnpRttOnSample(WDNP_RTT_TRACKER *tracker, const WDNP_FLOW_KEY *key,
                     double rtt_ms, UINT64 now_ms) {
    (void)tracker; (void)key; (void)rtt_ms; (void)now_ms;
}
static volatile LONG g_probe_keyhash_calls;
static volatile LONG g_probe_keyequal_calls;
static volatile LONG g_probe_nowms_calls;
static volatile LONG g_probe_diag_lines;
VOID WdnpGbGoldenDiag(UINT32 stage, UINT32 model_logic, UINT32 dir,
                      UINT32 protocol, UINT32 flags, UINT64 now_us,
                      UINT64 cfg_ptr, UINT32 config_size,
                      UINT32 config_gamebubble_offset,
                      UINT32 gamebubble_enabled_offset,
                      UINT32 gamebubble_selector_offset,
                      UINT32 gamebubble_cfg_size,
                      UINT32 gamebubble_struct_size,
                      UINT32 gamebubble_cfg_ptr_offset)
{
    LONG line = InterlockedIncrement(&g_probe_diag_lines);
    if (line <= 16) {
        fprintf(stderr,
            "GBDIAG stage=%u model=%u dir=%u proto=%u flags=0x%08x now=%llu cfg=%p cfgsize=%u cfgGBoff=%u GBenabledOff=%u GBselectorOff=%u GBcfgsize=%u GBstructSize=%u GBcfgPtrOff=%u\n",
            stage, model_logic, dir, protocol, flags,
            (unsigned long long)now_us, (void *)(ULONG_PTR)cfg_ptr,
            config_size, config_gamebubble_offset, gamebubble_enabled_offset,
            gamebubble_selector_offset, gamebubble_cfg_size,
            gamebubble_struct_size, gamebubble_cfg_ptr_offset);
    }
}
VOID WdnpZero(PVOID p, SIZE_T n) { memset(p, 0, n); }
UINT64 WdnpNowMs(VOID) { InterlockedIncrement(&g_probe_nowms_calls); return 1; }
UINT64 WdnpNowUs(VOID) { return 1; }
UINT64 WDNPNowUs(VOID) { return 1; }
UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *key) {
    const unsigned char *p = (const unsigned char *)key;
    InterlockedIncrement(&g_probe_keyhash_calls);
    UINT32 h = 2166136261u;
    SIZE_T i;
    for (i = 0; i < sizeof(*key); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}
BOOL WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b) {
    InterlockedIncrement(&g_probe_keyequal_calls);
    return memcmp(a, b, sizeof(*a)) == 0;
}
BOOL WdnpRttGet(WDNP_RTT_TRACKER *tracker, const WDNP_FLOW_KEY *key,
                WDNP_RTT_ENTRY *out) {
    (void)tracker; (void)key; (void)out;
    return FALSE;
}

static void init_config(WDNP_CONFIG *cfg, UINT32 selector, int disabled_technique)
{
    WDNP_CFG_GAME_BUBBLE *g;
    memset(cfg, 0, sizeof(*cfg));
    g = &cfg->GameBubble;
    g->Enabled = TRUE;
    /* Pattern Memory is Off for this legacy four-Logic golden. */
    g->PatternMemoryInboundMode = 0u;
    g->PatternMemoryOutboundMode = 0u;
    g->PatternMemoryColdArm = FALSE;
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

typedef struct {
    const char *name;
    const UINT64 *times;
    UINT32 count;
} TRACE;

static const UINT64 t_idle[] = {1000000ULL,1016667ULL,1033334ULL,1050001ULL,4050001ULL,4066668ULL,4083335ULL,4100002ULL};
static const UINT64 t_rollback[] = {1000000ULL,1016667ULL,1033334ULL,1020000ULL,1040001ULL,1056668ULL,1073335ULL,1090002ULL};
static const UINT64 t_bursts[] = {1000000ULL,1000500ULL,1001000ULL,1001500ULL,1002000ULL,1020000ULL,1020500ULL,1021000ULL};
static const UINT64 t_change[] = {1000000ULL,1016667ULL,1033334ULL,1050001ULL,1080001ULL,1110001ULL,1140001ULL,1170001ULL};
static const TRACE traces[] = {
    {"idle-gaps",t_idle,8u},{"timestamp-rollback",t_rollback,8u},
    {"bursts",t_bursts,8u},{"change-points",t_change,8u}
};

#ifdef WDNP_GB_TECH_STATE_VERSION
#define NPGB_GOLDEN_FLOW_PREFIX_SIZE offsetof(WDNP_GB_FLOW, Tech)
#else
#define NPGB_GOLDEN_FLOW_PREFIX_SIZE sizeof(WDNP_GB_FLOW)
#endif

static VOID encode_flow_state_hex(const WDNP_GB_FLOW *flow, char *output)
{
    static const char digits[] = "0123456789abcdef";
    const unsigned char *bytes = (const unsigned char *)flow;
    SIZE_T i;
    for (i = 0; i < NPGB_GOLDEN_FLOW_PREFIX_SIZE; ++i) {
        output[i * 2u] = digits[bytes[i] >> 4];
        output[i * 2u + 1u] = digits[bytes[i] & 0x0fu];
    }
    output[NPGB_GOLDEN_FLOW_PREFIX_SIZE * 2u] = '\0';
}

static BOOL flow_tech_state_is_zero(const WDNP_GB_FLOW *flow)
{
#ifdef WDNP_GB_TECH_STATE_VERSION
    const unsigned char *bytes;
    SIZE_T i;
    if (!flow) return FALSE;
    bytes = (const unsigned char *)&flow->Tech;
    for (i = 0; i < sizeof(flow->Tech); ++i) {
        if (bytes[i] != 0u) {
            fprintf(stderr, "TECH_NONZERO offset=%llu value=%u size=%llu\\n",
                (unsigned long long)i, (unsigned)bytes[i],
                (unsigned long long)sizeof(flow->Tech));
            return FALSE;
        }
    }
#else
    (void)flow;
#endif
    return TRUE;
}


static UINT64 double_bits(double value)
{
    UINT64 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}
static UINT64 read_counter(volatile LONG64 *value)
{
    return (UINT64)InterlockedCompareExchange64(value, 0, 0);
}

static BOOL run_case(UINT32 selector, UINT8 direction, const TRACE *trace)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb;
    WDNP_FLOW_KEY key;
    UINT32 i;
    init_config(&cfg, selector, -1);
    memset(&key, 0, sizeof(key));
    key.Protocol = WDNP_IPPROTO_UDP;
    key.Family = 4;
    key.SrcIP[0] = 0x0A000001u;
    key.DstIP[0] = 0x0A000002u;
    key.SrcPort = 40000;
    key.DstPort = 27015;
    gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
    if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
        puts("FAIL init");
        if (gb) HeapFree(GetProcessHeap(), 0, gb);
        return FALSE;
    }
    for (i = 0; i < trace->count; ++i) {
        WDNP_GB_FLOW *flow;
        WDNP_GB_AB_COUNTERS *ab0, *ab1;
        WDNP_GB_AB_COUNTERS zero_ab;
        double forecast;
        UINT64 next, deadline;
        UINT32 confidence;
        UINT64 mae0, mae1;
        char flow_state_hex[NPGB_GOLDEN_FLOW_PREFIX_SIZE * 2u + 1u];
        LONG hash_before, equal_before, now_before;
        hash_before = InterlockedCompareExchange(&g_probe_keyhash_calls, 0, 0);
        equal_before = InterlockedCompareExchange(&g_probe_keyequal_calls, 0, 0);
        now_before = InterlockedCompareExchange(&g_probe_nowms_calls, 0, 0);
        memset(&zero_ab, 0, sizeof(zero_ab));
        WdnpGameBubbleOnPacket(gb, NULL, &key, &key, direction, 100u, trace->times[i]);
        fprintf(stderr, "PROBE call selector_arg=%u actual_selector=%u dir=%u protocol=%u enabled=%u out=%u in=%u now_us=%llu hash_delta=%ld equal_delta=%ld nowms_delta=%ld gb=%p cfg=%p cfgsize=%u cfgGBoff=%u GBenabledOff=%u GBselectorOff=%u GBcfgsize=%u GBstructSize=%u GBcfgPtrOff=%u\n",
            selector, direction == 0u ? cfg.GameBubble.OutboundUseResetBasedModelLogic :
                                       cfg.GameBubble.InboundUseResetBasedModelLogic,
            direction, key.Protocol, (unsigned)gb->Cfg->GameBubble.Enabled,
            (unsigned)gb->Cfg->GameBubble.EnableOutbound,
            (unsigned)gb->Cfg->GameBubble.EnableInbound,
            (unsigned long long)trace->times[i],
            g_probe_keyhash_calls - hash_before,
            g_probe_keyequal_calls - equal_before,
            g_probe_nowms_calls - now_before,
            (void *)gb, (void *)gb->Cfg,
            (unsigned)sizeof(WDNP_CONFIG),
            (unsigned)FIELD_OFFSET(WDNP_CONFIG, GameBubble),
            (unsigned)FIELD_OFFSET(WDNP_CFG_GAME_BUBBLE, Enabled),
            (unsigned)FIELD_OFFSET(WDNP_CFG_GAME_BUBBLE, OutboundUseResetBasedModelLogic),
            (unsigned)sizeof(WDNP_CFG_GAME_BUBBLE),
            (unsigned)sizeof(WDNP_GAMEBUBBLE),
            (unsigned)FIELD_OFFSET(WDNP_GAMEBUBBLE, Cfg));
        flow = find_flow(gb, &key);
        if (!flow) {
            UINT32 slot;
            printf("FAIL missing-flow selector=%u direction=%u trace=%s packet=%u count=%u active=%u enabled=%u outbound=%u inbound=%u keyhash=%u hashcalls=%ld equalcalls=%ld nowmscalls=%ld\n",
                selector, direction, trace->name, i, gb->Count, gb->ActiveCount,
                (unsigned)gb->Cfg->GameBubble.Enabled,
                (unsigned)gb->Cfg->GameBubble.EnableOutbound,
                (unsigned)gb->Cfg->GameBubble.EnableInbound, WdnpKeyHash(&key),
                g_probe_keyhash_calls, g_probe_keyequal_calls, g_probe_nowms_calls);
            for (slot = 0; slot < WDNP_GB_BUCKETS; ++slot) {
                WDNP_GB_FLOW *candidate = &gb->Flows[slot];
                if (candidate->InUse) {
                    printf("DEBUG flow slot=%u equal=%u family=%u protocol=%u srcport=%u dstport=%u hash=%u\n",
                        slot, (unsigned)WdnpKeyEqual(&candidate->Key, &key),
                        candidate->Key.Family, candidate->Key.Protocol,
                        candidate->Key.SrcPort, candidate->Key.DstPort,
                        WdnpKeyHash(&candidate->Key));
                }
            }
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            return FALSE;
        }
        if (direction == 0u) {
            forecast = flow->TxEnsemblePredIntervalUs;
            next = flow->TxNextArrivalUs;
            deadline = flow->TxEligibleDeadlineUs;
            confidence = flow->TxConfidencePct;
            if (selector == 2u) { ab0 = &gb->TxL2AB; ab1 = &zero_ab; }
            else { ab0 = &gb->TxAB[0]; ab1 = &gb->TxAB[1]; }
        } else {
            forecast = flow->RxEnsemblePredIntervalUs;
            next = flow->RxNextArrivalUs;
            deadline = flow->RxEligibleDeadlineUs;
            confidence = flow->RxConfidencePct;
            if (selector == 2u) { ab0 = &gb->RxL2AB; ab1 = &zero_ab; }
            else { ab0 = &gb->RxAB[0]; ab1 = &gb->RxAB[1]; }
        }
        mae0 = double_bits(ab0->FinalForecastMaeEwmaUs);
        mae1 = double_bits(ab1->FinalForecastMaeEwmaUs);
        encode_flow_state_hex(flow, flow_state_hex);
        printf("%u,%u,%s,%u,%016llx,%016llx,%016llx,%u,"
               "%llu,%llu,%llu,%llu,%016llx,%llu,"
               "%llu,%llu,%llu,%llu,%016llx,%llu,%s,%u\n",
            selector, direction, trace->name, i,
            (unsigned long long)double_bits(forecast),
            (unsigned long long)next, (unsigned long long)deadline, confidence,
            (unsigned long long)read_counter(&ab0->PacketsSeen),
            (unsigned long long)read_counter(&ab0->EligibleAtArrival),
            (unsigned long long)read_counter(&ab0->InsideSpinWindow),
            (unsigned long long)read_counter(&ab0->L3FallbackToIncumbent),
            (unsigned long long)mae0,
            (unsigned long long)ab0->FinalForecastMaeSamples,
            (unsigned long long)read_counter(&ab1->PacketsSeen),
            (unsigned long long)read_counter(&ab1->EligibleAtArrival),
            (unsigned long long)read_counter(&ab1->InsideSpinWindow),
            (unsigned long long)read_counter(&ab1->L3FallbackToIncumbent),
            (unsigned long long)mae1,
            (unsigned long long)ab1->FinalForecastMaeSamples,
            flow_state_hex, (unsigned)flow_tech_state_is_zero(flow));
    }
    WdnpGameBubbleDestroy(gb);
    HeapFree(GetProcessHeap(), 0, gb);
    return TRUE;
}

int main(void)
{
    UINT32 selector, direction, trace;
    UINT64 packets = 0u;
    for (selector = 0u; selector <= 3u; ++selector) {
        for (direction = 0u; direction < 2u; ++direction) {
            for (trace = 0u; trace < (UINT32)(sizeof(traces)/sizeof(traces[0])); ++trace) {
                if (!run_case(selector, (UINT8)direction, &traces[trace])) return 1;
                packets += traces[trace].count;
            }
        }
    }
    printf("PASS production golden trace packets=%llu selectors=0,1,2,3 directions=TX,RX traces=4\n",
           (unsigned long long)packets);
    return 0;
}

/* Pattern Memory is disabled in this Logic golden fixture. */
BOOL WdnpGbMemoryTrainerBuildCandidateEx(
    const WCHAR *trace_directory, const WCHAR *candidate_path,
    const WCHAR *merge_database_path,
    const WDNP_GBM_TRAINER_CONFIG *config,
    HANDLE stop_event, const WCHAR *active_trace_path,
    WDNP_GBM_TRAINER_RESULT *result)
{
    (void)trace_directory;
    (void)candidate_path;
    (void)merge_database_path;
    (void)config;
    (void)stop_event;
    (void)active_trace_path;
    if (result) memset(result, 0, sizeof(*result));
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}
