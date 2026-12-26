#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "windivert_np_core.h"
#include "windivert_np_gamebubble.h"

BOOL WdnpGameBubbleTestEvictionDeadlineCache(
    WDNP_GAMEBUBBLE *gb, const WDNP_FLOW_KEY *outside_key,
    const WDNP_FLOW_KEY *collision_keys, UINT32 collision_count,
    const WDNP_FLOW_KEY *new_key);
BOOL WdnpGameBubbleTestUpdateN3SpinCache(
    WDNP_GAMEBUBBLE *gb, BOOL outbound, UINT64 old_minimum, UINT32 flow_index);
#include "windivert_np_config.h"
#include "gbtr_replay_io.h"

extern UINT64 WdnpGameBubbleReplayNowUs;
VOID WdnpGameBubbleReplayInitConfig(WDNP_CONFIG *cfg,
                                    UINT32 inbound_logic,
                                    UINT32 outbound_logic);

typedef struct CFG_FIELD {
    const char *name;
    size_t offset;
} CFG_FIELD;

typedef struct GBTR_SPIN_METRICS {
    UINT64 TotalPollActiveUs;
    UINT64 PrearrivalCoverageUs;
    UINT64 ForecastCoverageUs;
    UINT64 PacketIntervals;
    UINT64 CoveredPacketIntervals;
    UINT64 ForecastIntervals;
    UINT64 ForecastCoveredIntervals;
} GBTR_SPIN_METRICS;

#define PROFILE_FIELD(member) { #member, offsetof(WDNP_CFG_GAME_BUBBLE, member) }
static const CFG_FIELD g_profile_fields[] = {
    PROFILE_FIELD(PatternMemoryTrainingIntervalSeconds),
    PROFILE_FIELD(Enabled),
    PROFILE_FIELD(IntervalEwmaAlphaPermille),
    PROFILE_FIELD(JitterEwmaAlphaPermille),
    PROFILE_FIELD(IdleResetMs),
    PROFILE_FIELD(MinIntervalUs),
    PROFILE_FIELD(MaxIntervalUs),
    PROFILE_FIELD(EnablePredictiveTimer),
    PROFILE_FIELD(PreemptWindowUs),
    PROFILE_FIELD(PreemptMissTimeoutUs),
    PROFILE_FIELD(PreemptGraceMs),
    PROFILE_FIELD(MinConfidencePct),
    PROFILE_FIELD(EnableExecutionState),
    PROFILE_FIELD(EnableAdaptiveWindow),
    PROFILE_FIELD(EnableInbound),
    PROFILE_FIELD(EnableOutbound),
    PROFILE_FIELD(InboundInfluencePercent),
    PROFILE_FIELD(OutboundInfluencePercent),
    PROFILE_FIELD(InboundPreemptWindowUs),
    PROFILE_FIELD(OutboundPreemptWindowUs),
    PROFILE_FIELD(InboundAdaptiveWindowMinUs),
    PROFILE_FIELD(InboundAdaptiveWindowMaxUs),
    PROFILE_FIELD(InboundAdaptiveAdjustIntervalMs),
    PROFILE_FIELD(InboundAdaptiveTargetHitRatePct),
    PROFILE_FIELD(InboundAdaptiveMinObservations),
    PROFILE_FIELD(InboundAdaptiveIncreasePct),
    PROFILE_FIELD(InboundAdaptiveDecreasePct),
    PROFILE_FIELD(InboundAdaptiveDecreaseMarginPct),
    PROFILE_FIELD(OutboundAdaptiveWindowMinUs),
    PROFILE_FIELD(OutboundAdaptiveWindowMaxUs),
    PROFILE_FIELD(OutboundAdaptiveAdjustIntervalMs),
    PROFILE_FIELD(OutboundAdaptiveTargetHitRatePct),
    PROFILE_FIELD(OutboundAdaptiveMinObservations),
    PROFILE_FIELD(OutboundAdaptiveIncreasePct),
    PROFILE_FIELD(OutboundAdaptiveDecreasePct),
    PROFILE_FIELD(OutboundAdaptiveDecreaseMarginPct),
    PROFILE_FIELD(AdaptiveWindowMinUs),
    PROFILE_FIELD(AdaptiveWindowMaxUs),
    PROFILE_FIELD(AdaptiveAdjustIntervalMs),
    PROFILE_FIELD(AdaptiveTargetHitRatePct),
    PROFILE_FIELD(EnableSpinPollApi),
    PROFILE_FIELD(SpinPollLeadUs),
    PROFILE_FIELD(EnableVirtualLock),
    PROFILE_FIELD(PredictionMinIntervalUs),
    PROFILE_FIELD(PredictionMaxIntervalUs),
    PROFILE_FIELD(VarianceEwmaAlphaPermille),
    PROFILE_FIELD(PredictionErrorEwmaAlphaPermille),
    PROFILE_FIELD(ArmJitterEwmaAlphaPermille),
    PROFILE_FIELD(ConfidenceMinSamples),
    PROFILE_FIELD(PredictionErrorMinSamples),
    PROFILE_FIELD(ConfidenceMinPredictionErrors),
    PROFILE_FIELD(EnablePredictionCalibration),
    PROFILE_FIELD(CalibrationMinSamples),
    PROFILE_FIELD(CalibrationToleranceFloorUs),
    PROFILE_FIELD(CalibrationTolerancePermille),
    PROFILE_FIELD(CalibrationEwmaAlphaPermille),
    PROFILE_FIELD(EnableWilsonConfidenceCalibration),
    PROFILE_FIELD(CalibrationWilsonZPermille),
    PROFILE_FIELD(CalibrationWilsonMinEffectiveSamples),
    PROFILE_FIELD(EnablePredictionErrorRecovery),
    PROFILE_FIELD(RecoveryWarmupSamples),
    PROFILE_FIELD(RecoveryErrorThresholdUs),
    PROFILE_FIELD(RecoveryErrorTolerancePermille),
    PROFILE_FIELD(RecoveryMaxConfidencePermille),
    PROFILE_FIELD(EnableChangePointDetection),
    PROFILE_FIELD(ChangePointMinConsecutiveSamples),
    PROFILE_FIELD(ChangePointRelativeThresholdPermille),
    PROFILE_FIELD(ChangePointSigmaMultiplierPermille),
    PROFILE_FIELD(ChangePointAbsoluteThresholdUs),
    PROFILE_FIELD(FastEwmaAlphaFloorPermille),
    PROFILE_FIELD(ConfidenceWindowThresholdPct),
    PROFILE_FIELD(LowConfidenceWindowMultiplier),
    PROFILE_FIELD(BurstIntervalThresholdUs),
    PROFILE_FIELD(BurstMinConsecutiveIntervals),
    PROFILE_FIELD(AdaptiveMinObservations),
    PROFILE_FIELD(AdaptiveIncreasePct),
    PROFILE_FIELD(AdaptiveDecreasePct),
    PROFILE_FIELD(AdaptiveDecreaseMarginPct),
    PROFILE_FIELD(TimerResolutionMs),
    PROFILE_FIELD(SpinPollMaxWaitMs),
    PROFILE_FIELD(SpinPollMaxIter),
    PROFILE_FIELD(SpinPollMaxDurationUs),
    PROFILE_FIELD(EnableHighRttCompensation),
    PROFILE_FIELD(RttBaselineAlphaPermille),
    PROFILE_FIELD(RttCompensationThresholdMs),
    PROFILE_FIELD(HighRttExtraWindowPermille),
    PROFILE_FIELD(HighRttExtraLeadUs),
    PROFILE_FIELD(HighRttEnterStreak),
    PROFILE_FIELD(HighRttExitStreak),
    PROFILE_FIELD(HighRttHitRateLowPct),
    PROFILE_FIELD(HighRttHitRateHighPct),
    PROFILE_FIELD(HighRttAggPredErrThresholdUs),
    PROFILE_FIELD(EnableNtTimerResolution),
    PROFILE_FIELD(NtTimerResolution100ns),
    PROFILE_FIELD(EnablePreciseTimerWake),
    PROFILE_FIELD(PreciseTimerLeadUs),
    PROFILE_FIELD(PreciseTimerMaxWaitMs),
    PROFILE_FIELD(EnableOutboundSpinPoll),
    PROFILE_FIELD(OutboundSpinLeadUs),
    PROFILE_FIELD(EnableJitterWindow),
    PROFILE_FIELD(JitterWindowKPermille),
    PROFILE_FIELD(JitterWindowFloorUs),
    PROFILE_FIELD(JitterWindowCeilingUs),
    PROFILE_FIELD(ConfidenceHighThresholdPct),
    PROFILE_FIELD(ConfidenceMediumThresholdPct),
    PROFILE_FIELD(MediumConfidenceWindowMultPermille),
    PROFILE_FIELD(EnableLagCorrelation),
    PROFILE_FIELD(EnableLagPatternCorrelation),
    PROFILE_FIELD(LagPatternMinPairs),
    PROFILE_FIELD(LagPatternMaxPairSkewUs),
    PROFILE_FIELD(LagPatternMinAbsCorrelationPermille),
    PROFILE_FIELD(LagPatternErrorAlphaPermille),
    PROFILE_FIELD(LagPatternMaxWeightPermille),
    PROFILE_FIELD(LagPatternMinErrorImprovementPermille),
    PROFILE_FIELD(LagEwmaAlphaPermille),
    PROFILE_FIELD(EnableRttAdaptiveLead),
    PROFILE_FIELD(PingEstimateMs),
    PROFILE_FIELD(RttLeadScalePermille),
    PROFILE_FIELD(RttLeadCapUs),
    PROFILE_FIELD(RttLeadFloorUs),
    PROFILE_FIELD(TxLeadBoostUs),
    PROFILE_FIELD(InboundEnablePredictionCalibration),
    PROFILE_FIELD(InboundPredictionAlphaPermille),
    PROFILE_FIELD(InboundTrendBetaPermille),
    PROFILE_FIELD(InboundVarianceEwmaAlphaPermille),
    PROFILE_FIELD(InboundPredictionErrorEwmaAlphaPermille),
    PROFILE_FIELD(InboundFastEwmaAlphaFloorPermille),
    PROFILE_FIELD(InboundPredictionMinIntervalUs),
    PROFILE_FIELD(InboundPredictionMaxIntervalUs),
    PROFILE_FIELD(InboundPredictionErrorMinSamples),
    PROFILE_FIELD(InboundConfidenceMinSamples),
    PROFILE_FIELD(InboundConfidenceMinPredictionErrors),
    PROFILE_FIELD(InboundCalibrationMinSamples),
    PROFILE_FIELD(InboundCalibrationToleranceFloorUs),
    PROFILE_FIELD(InboundCalibrationTolerancePermille),
    PROFILE_FIELD(InboundCalibrationEwmaAlphaPermille),
    PROFILE_FIELD(InboundEnableChangePointDetection),
    PROFILE_FIELD(InboundChangePointMinConsecutiveSamples),
    PROFILE_FIELD(InboundChangePointRelativeThresholdPermille),
    PROFILE_FIELD(InboundChangePointSigmaMultiplierPermille),
    PROFILE_FIELD(InboundChangePointAbsoluteThresholdUs),
    PROFILE_FIELD(OutboundEnablePredictionCalibration),
    PROFILE_FIELD(OutboundPredictionAlphaPermille),
    PROFILE_FIELD(OutboundTrendBetaPermille),
    PROFILE_FIELD(OutboundVarianceEwmaAlphaPermille),
    PROFILE_FIELD(OutboundPredictionErrorEwmaAlphaPermille),
    PROFILE_FIELD(OutboundFastEwmaAlphaFloorPermille),
    PROFILE_FIELD(OutboundPredictionMinIntervalUs),
    PROFILE_FIELD(OutboundPredictionMaxIntervalUs),
    PROFILE_FIELD(OutboundPredictionErrorMinSamples),
    PROFILE_FIELD(OutboundConfidenceMinSamples),
    PROFILE_FIELD(OutboundConfidenceMinPredictionErrors),
    PROFILE_FIELD(OutboundCalibrationMinSamples),
    PROFILE_FIELD(OutboundCalibrationToleranceFloorUs),
    PROFILE_FIELD(OutboundCalibrationTolerancePermille),
    PROFILE_FIELD(OutboundCalibrationEwmaAlphaPermille),
    PROFILE_FIELD(OutboundEnableChangePointDetection),
    PROFILE_FIELD(OutboundChangePointMinConsecutiveSamples),
    PROFILE_FIELD(OutboundChangePointRelativeThresholdPermille),
    PROFILE_FIELD(OutboundChangePointSigmaMultiplierPermille),
    PROFILE_FIELD(OutboundChangePointAbsoluteThresholdUs),
    PROFILE_FIELD(InboundEnableJitterWindow),
    PROFILE_FIELD(InboundJitterWindowKPermille),
    PROFILE_FIELD(InboundJitterWindowFloorUs),
    PROFILE_FIELD(InboundJitterWindowCeilingUs),
    PROFILE_FIELD(InboundConfidenceHighThresholdPct),
    PROFILE_FIELD(InboundConfidenceMediumThresholdPct),
    PROFILE_FIELD(InboundMediumConfidenceWindowMultPermille),
    PROFILE_FIELD(InboundConfidenceWindowThresholdPct),
    PROFILE_FIELD(InboundLowConfidenceWindowMultiplier),
    PROFILE_FIELD(OutboundEnableJitterWindow),
    PROFILE_FIELD(OutboundJitterWindowKPermille),
    PROFILE_FIELD(OutboundJitterWindowFloorUs),
    PROFILE_FIELD(OutboundJitterWindowCeilingUs),
    PROFILE_FIELD(OutboundConfidenceHighThresholdPct),
    PROFILE_FIELD(OutboundConfidenceMediumThresholdPct),
    PROFILE_FIELD(OutboundMediumConfidenceWindowMultPermille),
    PROFILE_FIELD(OutboundConfidenceWindowThresholdPct),
    PROFILE_FIELD(OutboundLowConfidenceWindowMultiplier),
    PROFILE_FIELD(InboundSpinLeadUs),
    PROFILE_FIELD(InboundHighRttExtraLeadUs),
    PROFILE_FIELD(InboundEnableRttAdaptiveLead),
    PROFILE_FIELD(InboundRttLeadScalePermille),
    PROFILE_FIELD(InboundRttLeadFloorUs),
    PROFILE_FIELD(InboundRttLeadCapUs),
    PROFILE_FIELD(OutboundHighRttExtraLeadUs),
    PROFILE_FIELD(OutboundEnableRttAdaptiveLead),
    PROFILE_FIELD(OutboundRttLeadScalePermille),
    PROFILE_FIELD(OutboundRttLeadFloorUs),
    PROFILE_FIELD(OutboundRttLeadCapUs),
    PROFILE_FIELD(InboundHighRttExtraWindowPermille),
    PROFILE_FIELD(OutboundHighRttExtraWindowPermille),
    PROFILE_FIELD(InboundIdleResetMs),
    PROFILE_FIELD(InboundPreemptMissTimeoutUs),
    PROFILE_FIELD(InboundBurstIntervalThresholdUs),
    PROFILE_FIELD(InboundBurstMinConsecutiveIntervals),
    PROFILE_FIELD(OutboundIdleResetMs),
    PROFILE_FIELD(OutboundPreemptMissTimeoutUs),
    PROFILE_FIELD(OutboundBurstIntervalThresholdUs),
    PROFILE_FIELD(OutboundBurstMinConsecutiveIntervals),
    PROFILE_FIELD(InboundMinConfidencePct),
    PROFILE_FIELD(OutboundMinConfidencePct),
    PROFILE_FIELD(EnableRobustStatistics),
    PROFILE_FIELD(RobustStatisticsWindowSamples),
    PROFILE_FIELD(RobustOutlierMadMultiplierPermille),
    PROFILE_FIELD(EnableConfidenceLead),
    PROFILE_FIELD(ConfidenceLeadHysteresisTicks),
    PROFILE_FIELD(EnableLongTimescalePrediction),
    PROFILE_FIELD(L3EnableLongTimescaleExpert),
    PROFILE_FIELD(L3EnableRobustStatistics),
    PROFILE_FIELD(L3EnableBestExpertOverride),
    PROFILE_FIELD(L3EnableCycleExpert),
    PROFILE_FIELD(InboundL3UseFastFirst8Fallback),
    PROFILE_FIELD(OutboundL3UseFastFirst8Fallback),
    PROFILE_FIELD(L3DeadlineSigmaKPermille),
    PROFILE_FIELD(L3DeadlineCvReferencePermille),
    PROFILE_FIELD(LongTimescaleAlphaPermille),
    PROFILE_FIELD(LongTimescaleMinSamples),
    PROFILE_FIELD(LongTimescaleMaxWeightPermille),
    PROFILE_FIELD(EnablePhaseLockedPrediction),
    PROFILE_FIELD(PhasePllFrequencyAlphaPermille),
    PROFILE_FIELD(PhasePllPhaseAlphaPermille),
    PROFILE_FIELD(PhasePllMaxCorrectionUs),
    PROFILE_FIELD(PhasePllMinSamples),
    PROFILE_FIELD(EnableAr2Prediction),
    PROFILE_FIELD(Ar2AlphaPermille),
    PROFILE_FIELD(Ar2MinSamples),
    PROFILE_FIELD(Ar2MinErrorSamples),
    PROFILE_FIELD(Ar2MaxWeightPermille),
    PROFILE_FIELD(Ar2MinErrorImprovementPermille),
    PROFILE_FIELD(EnableBayesianEnsemble),
    PROFILE_FIELD(BayesianMinSamples),
    PROFILE_FIELD(EnableAdaptiveModelSelection),
    PROFILE_FIELD(ModelSelectionMinSamples),
    PROFILE_FIELD(ModelSelectionMinImprovementPermille),
    PROFILE_FIELD(ModelSelectionHysteresisSamples),
    PROFILE_FIELD(EnableEnsembleDisagreementGuard),
    PROFILE_FIELD(EnsembleDisagreementMinModelSamples),
    PROFILE_FIELD(EnsembleDisagreementMinSpreadPermille),
    PROFILE_FIELD(EnsembleDisagreementPenaltyScalePermille),
    PROFILE_FIELD(EnsembleDisagreementMaxPenaltyPermille),
    PROFILE_FIELD(EnableSpinPollFeedback),
    PROFILE_FIELD(EnableSpinPollDiagnostics),
    PROFILE_FIELD(EnableSpinPollCpuBudget),
    PROFILE_FIELD(SpinPollCpuBudgetUsPerWindow),
    PROFILE_FIELD(SpinPollCpuBudgetWindowMs),
    PROFILE_FIELD(EnableAdaptiveSpinPollDuration),
    PROFILE_FIELD(SpinPollDurationMinUs),
    PROFILE_FIELD(SpinPollDurationMaxUs),
    PROFILE_FIELD(SpinPollDurationAdjustStepUs),
    PROFILE_FIELD(SpinPollDurationMinEpisodes),
    PROFILE_FIELD(SpinPollFeedbackMinEpisodes),
    PROFILE_FIELD(SpinPollFeedbackEmptyPollThreshold),
    PROFILE_FIELD(SpinPollFeedbackMaxBusyUs),
    PROFILE_FIELD(SpinPollFeedbackAdjustStepUs),
    PROFILE_FIELD(EnableInboundTailErrorLead),
    PROFILE_FIELD(EnableOutboundTailErrorLead),
    PROFILE_FIELD(TailErrorLeadScalePermille),
    PROFILE_FIELD(TailErrorLeadCapUs),
    PROFILE_FIELD(TailErrorLeadWindowSamples),
    PROFILE_FIELD(TailErrorLeadPercentilePermille),
    PROFILE_FIELD(EnableInboundSpinPoll),
    PROFILE_FIELD(TickAdjustIntervalMs),
    PROFILE_FIELD(SpinEpisodeMaxUs),
    PROFILE_FIELD(SpinEpisodePriority),
    PROFILE_FIELD(SpinUsefulDeferred),
    PROFILE_FIELD(SpinMode),
    PROFILE_FIELD(InboundUseResetBasedModelLogic),
    PROFILE_FIELD(OutboundUseResetBasedModelLogic),
    PROFILE_FIELD(EnableBestOfEnsemble),
    PROFILE_FIELD(EnableConfidenceLeadTier0Fix),
    PROFILE_FIELD(EnableLeadHardCeilingExt),
    PROFILE_FIELD(SpinLeadHardMaxUs),
    PROFILE_FIELD(InboundSpinLeadHardMaxUs),
    PROFILE_FIELD(OutboundSpinLeadHardMaxUs),
    PROFILE_FIELD(MaxModelSharePermille),
    PROFILE_FIELD(SpinFbLeadFloorUs),
    PROFILE_FIELD(EnableStableTickFallback),
    PROFILE_FIELD(EnableStableTickAnchor),
    PROFILE_FIELD(TechBocpdInboundMode),
    PROFILE_FIELD(TechBocpdOutboundMode),
    PROFILE_FIELD(TechFixedShareInboundMode),
    PROFILE_FIELD(TechFixedShareOutboundMode),
};
#undef PROFILE_FIELD

static UINT32 *cfg_u32_at(WDNP_CFG_GAME_BUBBLE *cfg, size_t offset)
{
    return (UINT32 *)((BYTE *)cfg + offset);
}

/* Load every scalar GameBubble key represented by the checked-in INI from the
 * same section, preserving init_config's value only when an optional key is
 * absent. This keeps replay tuning faithful without linking a second loader. */
static void load_config_values(WDNP_CONFIG *cfg, const char *path)
{
    UINT32 i;
    for (i = 0u; i < (UINT32)(sizeof(g_profile_fields) / sizeof(g_profile_fields[0])); ++i) {
        UINT32 *value = cfg_u32_at(&cfg->GameBubble, g_profile_fields[i].offset);
        *value = (UINT32)GetPrivateProfileIntA(
            "GameBubble", g_profile_fields[i].name, (INT)*value, path);
    }
}

static BOOL make_flow_key(UINT32 flow_id, UINT8 protocol, WDNP_FLOW_KEY *key)
{
    if (!key || protocol == 0u) return FALSE;
    memset(key, 0, sizeof(*key));
    key->Family = 4u;
    key->Protocol = protocol;
    key->SrcIP[0] = gbtr_flow_key_ipv4_source(flow_id);
    key->DstIP[0] = 0x0A000002u;
    key->SrcPort = 40000u;
    key->DstPort = 27015u;
    return TRUE;
}

static WDNP_GB_FLOW *find_production_flow(WDNP_GAMEBUBBLE *gb,
                                           const WDNP_FLOW_KEY *key)
{
    UINT32 i;
    if (!gb || !key) return NULL;
    for (i = 0u; i < WDNP_GB_BUCKETS; ++i) {
        WDNP_GB_FLOW *flow = &gb->Flows[i];
        if (flow->InUse && WdnpKeyEqual(&flow->Key, key))
            return flow;
    }
    return NULL;
}

static BOOL make_memory_test_path(WDNP_CFG_GAME_BUBBLE *cfg, UINT32 session,
                                  UINT32 logic_in, UINT32 logic_out,
                                  char directory[MAX_PATH],
                                  char database_path[MAX_PATH])
{
    char temp_path[MAX_PATH];
    char unique_file[MAX_PATH];
    DWORD length = GetTempPathA((DWORD)sizeof(temp_path), temp_path);
    if (length == 0u || length >= sizeof(temp_path) ||
        !GetTempFileNameA(temp_path, "gbr", 0u, unique_file))
        return FALSE;
    (void)DeleteFileA(unique_file);
    if (!CreateDirectoryA(unique_file, NULL))
        return FALSE;
    if (_snprintf_s(directory, MAX_PATH, _TRUNCATE, "%s", unique_file) < 0 ||
        _snprintf_s(database_path, MAX_PATH, _TRUNCATE,
                    "%s\\traffic-memory.gbpm", directory) < 0 ||
        strlen(database_path) >= sizeof(cfg->PatternMemoryDatabasePath)) {
        (void)RemoveDirectoryA(directory);
        return FALSE;
    }
    (void)session;
    (void)logic_in;
    (void)logic_out;
    (void)strcpy_s(cfg->PatternMemoryDatabasePath,
                   sizeof(cfg->PatternMemoryDatabasePath), database_path);
    return TRUE;
}

static BOOL replay_spin_poll_decision(WDNP_GAMEBUBBLE *gb,
    BOOL outbound, UINT64 now_us)
{
    WDNP_CFG_GAME_BUBBLE *gc;
    BOOL old_api, old_outbound, old_inbound;
    UINT32 wait_ms = 0u;
    BOOL missed = FALSE, active;
    if (!gb || !gb->Cfg) return FALSE;
    gc = &gb->Cfg->GameBubble;
    old_api = gc->EnableSpinPollApi;
    old_outbound = gc->EnableOutboundSpinPoll;
    old_inbound = gc->EnableInboundSpinPoll;
    gc->EnableSpinPollApi = TRUE;
    if (outbound) gc->EnableOutboundSpinPoll = TRUE;
    else gc->EnableInboundSpinPoll = TRUE;
    active = WdnpGameBubbleGetSpinPollDecisionEx(gb, now_us, outbound,
                                                  &wait_ms, &missed);
    gc->EnableSpinPollApi = old_api;
    gc->EnableOutboundSpinPoll = old_outbound;
    gc->EnableInboundSpinPoll = old_inbound;
    return active;
}

static void advance_virtual_tick(WDNP_GAMEBUBBLE *gb, UINT64 timestamp_us,
    BOOL *clock_started, UINT64 *next_tick_ms, UINT64 *next_spin_sample_us,
    GBTR_SPIN_METRICS spin_metrics[2],
    UINT64 flow_spin_since[WDNP_GB_BUCKETS][2])
{
    UINT32 direction;
    if (!*clock_started) {
        *next_tick_ms = timestamp_us / 1000ULL;
        *next_spin_sample_us = ((timestamp_us / 100ULL) + 1ULL) * 100ULL;
        *clock_started = TRUE;
    }
    for (;;) {
        UINT64 tick_us = (*next_tick_ms) * 1000ULL;
        if (tick_us <= timestamp_us && tick_us <= *next_spin_sample_us) {
            WdnpGameBubbleReplayNowUs = tick_us;
            WdnpGameBubbleTick(gb, *next_tick_ms);
            (*next_tick_ms)++;
            continue;
        }
        if (*next_spin_sample_us < timestamp_us) {
            UINT64 sample_us = *next_spin_sample_us;
            WdnpGameBubbleReplayNowUs = sample_us;
            for (direction = 0u; direction < 2u; ++direction) {
                if (replay_spin_poll_decision(gb, direction == 0u, sample_us)) {
                    UINT32 flow_index;
                    UINT64 earliest_deadline = (UINT64)InterlockedCompareExchange64(
                        direction == 0u ?
                            (volatile LONG64 *)&gb->TxEarliestNextArrivalUs :
                            (volatile LONG64 *)&gb->RxEarliestNextArrivalUs,
                        0, 0);
                    spin_metrics[direction].TotalPollActiveUs += 100u;

                    /* Poll is direction-global, but its decision belongs only
                     * to the flow(s) owning that direction's earliest deadline.
                     * Do not credit unrelated active flows with this interval. */
                    if (earliest_deadline == 0u) continue;
                    for (flow_index = 0u; flow_index < WDNP_GB_BUCKETS;
                         ++flow_index) {
                        WDNP_GB_FLOW *flow = &gb->Flows[flow_index];
                        UINT64 flow_deadline, last_arrival;
                        if (!flow->InUse) continue;
                        flow_deadline = direction == 0u ?
                            flow->TxEligibleDeadlineUs : flow->RxEligibleDeadlineUs;
                        if (flow_deadline != earliest_deadline) continue;
                        last_arrival = direction == 0u ?
                            flow->TxLastArrivalUs : flow->RxLastArrivalUs;
                        if (last_arrival != 0u &&
                            UINT64_MAX - flow_spin_since[flow_index][direction] >= 100u)
                            flow_spin_since[flow_index][direction] += 100u;
                    }
                }
            }
            *next_spin_sample_us += 100ULL;
            continue;
        }
        break;
    }
    if (*next_spin_sample_us <= timestamp_us)
        *next_spin_sample_us = ((timestamp_us / 100ULL) + 1ULL) * 100ULL;
    if (WdnpGameBubbleReplayNowUs < timestamp_us)
        WdnpGameBubbleReplayNowUs = timestamp_us;
}

static BOOL replay_session(const char *trace_path, UINT32 session_number,
                           UINT32 logic_in, UINT32 logic_out,
                           UINT32 spin_mode_override, BOOL disable_l3_sigma,
                           const char *config_path, FILE *csv, FILE *timings)
{
    GBTR_READER reader;
    GBTR_TRACKER tracker;
    GBTR_REPLAY_EVENT event;
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb = NULL;
    char reader_error[160] = {0};
    char memory_directory[MAX_PATH] = {0};
    char database_path[MAX_PATH] = {0};
    UINT64 accepted = 0u, nonmonotonic_drops = 0u, unknown_flows = 0u;
    UINT64 capture_observer_drops = 0u, next_out = 0u, next_in = 0u;
    UINT64 deadline_out = 0u, deadline_in = 0u;
    UINT64 next_tick_ms = 0u, next_spin_sample_us = 0u;
    BOOL clock_started = FALSE;
    GBTR_SPIN_METRICS spin_metrics[2];
    UINT64 flow_spin_since[WDNP_GB_BUCKETS][2];
    UINT64 source_dropped;
    int next;
    BOOL initialized = FALSE;

    if (!gbtr_reader_open(&reader, trace_path, reader_error, sizeof(reader_error))) {
        fprintf(stderr, "FAIL session=%u trace=%s: %s\n",
                session_number, trace_path, reader_error);
        return FALSE;
    }
    source_dropped = reader.source_dropped;
    memset(spin_metrics, 0, sizeof(spin_metrics));
    memset(flow_spin_since, 0, sizeof(flow_spin_since));
    if (!gbtr_tracker_init(&tracker)) {
        fprintf(stderr, "FAIL session=%u: cannot allocate monotonic tracker\n", session_number);
        gbtr_reader_close(&reader);
        return FALSE;
    }

    WdnpGameBubbleReplayInitConfig(&cfg, logic_in, logic_out);
    load_config_values(&cfg, config_path);
    /* Test-only ablation: preserve Logic 3 prediction math and disable only
     * the post-prediction residual-sigma deadline adjustment. */
    if (disable_l3_sigma)
        cfg.GameBubble.L3DeadlineSigmaKPermille = 0u;
    cfg.GameBubble.InboundUseResetBasedModelLogic = logic_in;
    cfg.GameBubble.OutboundUseResetBasedModelLogic = logic_out;

    /* Replay only metadata already captured by GameBubble. Do not create a
     * second trace, a trainer thread, a spin worker, or a payload buffer. */
    cfg.GameBubble.TrafficTraceEnabled = FALSE;
    cfg.GameBubble.PatternMemoryInboundMode = 0u;
    cfg.GameBubble.PatternMemoryOutboundMode = 0u;
    cfg.GameBubble.EnableExecutionState = FALSE;
    cfg.GameBubble.EnableVirtualLock = FALSE;
    cfg.GameBubble.EnableNtTimerResolution = FALSE;
    cfg.GameBubble.EnableSpinPollApi = FALSE;
    cfg.GameBubble.EnableInboundSpinPoll = FALSE;
    cfg.GameBubble.EnableOutboundSpinPoll = FALSE;

    if (!cfg.GameBubble.Enabled || !cfg.GameBubble.EnablePredictiveTimer ||
        !cfg.GameBubble.EnableInbound || !cfg.GameBubble.EnableOutbound) {
        fprintf(stderr, "FAIL session=%u: config must enable GameBubble, predictive timer, IN and OUT\n",
                session_number);
        goto cleanup;
    }
    if (!make_memory_test_path(&cfg.GameBubble, session_number, logic_in,
                               logic_out, memory_directory, database_path)) {
        fprintf(stderr, "FAIL session=%u: cannot create isolated temporary GBPM path\n",
                session_number);
        goto cleanup;
    }

    gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
    if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
        fprintf(stderr, "FAIL session=%u: production WdnpGameBubbleInit failed\n",
                session_number);
        goto cleanup;
    }
    initialized = TRUE;
    /* Apply the test-only Spin mode after Init so the replay cannot start a
     * Spin worker. The production Poll API is enabled only around each query. */
    if (spin_mode_override <= 2u)
        cfg.GameBubble.SpinMode = spin_mode_override;
    if (gb->TrafficTrace != NULL || gb->TrainingThread != NULL) {
        fprintf(stderr, "FAIL session=%u: replay unexpectedly started trace/trainer workers\n",
                session_number);
        goto cleanup;
    }

    while ((next = gbtr_reader_next(&reader, &event, reader_error,
                                     sizeof(reader_error))) > 0) {
        WDNP_FLOW_KEY key, rtt_key;
        WDNP_GB_FLOW *flow, *previous_flow;
        UINT64 prearrival_coverage_us = 0u;
        BOOL previous_forecast = FALSE;
        UINT64 actual_interval_us = 0u;
        UINT64 next_arrival_us, eligible_deadline_us;
        UINT64 idle_reset_us;
        UINT32 position_in_burst = 0u;
        UINT32 logic = event.direction == 0u ? logic_out : logic_in;
        UINT32 window_us;
        UINT64 qpc_start = 0u, qpc_end = 0u;
        LARGE_INTEGER qpc;
        double processing_us;
        int tracker_result;

        idle_reset_us = (UINT64)(event.direction == 0u ?
            cfg.GameBubble.OutboundIdleResetMs : cfg.GameBubble.InboundIdleResetMs) * 1000ULL;
        tracker_result = gbtr_tracker_accept(&tracker, &event, idle_reset_us,
                                             &actual_interval_us, &position_in_burst);
        if (tracker_result < 0) {
            fprintf(stderr, "FAIL session=%u: monotonic tracker allocation failed\n",
                    session_number);
            goto cleanup;
        }
        if (tracker_result == 0) {
            nonmonotonic_drops++;
            continue;
        }
        if (!make_flow_key(event.flow_id, event.protocol, &key)) {
            fprintf(stderr, "FAIL session=%u: invalid flow key input\n", session_number);
            goto cleanup;
        }
        /* Verify the synthetic tuple passes the same production Gaming-port
         * predicate used by WdnpCoreObserveGameBubbleCaptureAt. */
        if (!WdnpFlowIsGamePort(&cfg, key.SrcPort) &&
            !WdnpFlowIsGamePort(&cfg, key.DstPort)) {
            fprintf(stderr, "FAIL session=%u flow=%u: Key is not classified as Gaming\n",
                    session_number, event.flow_id);
            unknown_flows++;
            continue;
        }
        rtt_key = key; /* IN and OUT of one flow intentionally share this Key. */

        /* GBTR can interleave producers. Tick follows a monotonic virtual wall
         * clock; packet capture time remains the per-flow timestamp from GBTR. */
        advance_virtual_tick(gb, event.timestamp_us, &clock_started,
                             &next_tick_ms, &next_spin_sample_us,
                             spin_metrics, flow_spin_since);
        previous_flow = find_production_flow(gb, &key);
        if (previous_flow) {
            UINT64 previous_next = event.direction == 0u ?
                previous_flow->TxNextArrivalUs : previous_flow->RxNextArrivalUs;
            UINT64 previous_deadline = event.direction == 0u ?
                previous_flow->TxEligibleDeadlineUs :
                previous_flow->RxEligibleDeadlineUs;
            previous_forecast = (previous_next != 0u || previous_deadline != 0u);
        }
        QueryPerformanceCounter(&qpc);
        qpc_start = (UINT64)qpc.QuadPart;
        WdnpGameBubbleOnCapturePacket(
            gb, NULL, &key, &rtt_key, event.direction,
            NULL, 0u, event.packet_size, event.timestamp_us, TRUE);
        QueryPerformanceCounter(&qpc);
        qpc_end = (UINT64)qpc.QuadPart;
        processing_us = 0.0;
        {
            LARGE_INTEGER frequency;
            if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0 &&
                qpc_end >= qpc_start)
                processing_us = 1000000.0 * (double)(qpc_end - qpc_start) /
                                (double)frequency.QuadPart;
        }

        if (!WdnpGameBubbleIsKnownFlow(gb, &key) ||
            !WdnpGameBubbleWasCaptureObserved(gb, &key, event.direction,
                                              event.timestamp_us)) {
            capture_observer_drops++;
            continue;
        }
        flow = find_production_flow(gb, &key);
        if (!flow) {
            unknown_flows++;
            continue;
        }
        if (event.direction == 0u && flow->TxLastArrivalUs != event.timestamp_us) {
            capture_observer_drops++;
            continue;
        }
        if (event.direction != 0u && flow->RxLastArrivalUs != event.timestamp_us) {
            capture_observer_drops++;
            continue;
        }

        {
            UINT32 flow_index = (UINT32)(flow - gb->Flows);
            if (previous_flow == flow)
                prearrival_coverage_us =
                    flow_spin_since[flow_index][event.direction];
            else
                prearrival_coverage_us = 0u;
            flow_spin_since[flow_index][event.direction] = 0u;
        }

        spin_metrics[event.direction].PacketIntervals++;
        spin_metrics[event.direction].PrearrivalCoverageUs +=
            prearrival_coverage_us;
        if (prearrival_coverage_us != 0u)
            spin_metrics[event.direction].CoveredPacketIntervals++;
        if (previous_forecast) {
            spin_metrics[event.direction].ForecastIntervals++;
            spin_metrics[event.direction].ForecastCoverageUs +=
                prearrival_coverage_us;
            if (prearrival_coverage_us != 0u)
                spin_metrics[event.direction].ForecastCoveredIntervals++;
        }

        next_arrival_us = event.direction == 0u ?
            flow->TxNextArrivalUs : flow->RxNextArrivalUs;
        eligible_deadline_us = event.direction == 0u ?
            flow->TxEligibleDeadlineUs : flow->RxEligibleDeadlineUs;
        window_us = event.direction == 0u ?
            flow->TxEffectiveWindowUs : flow->RxEffectiveWindowUs;
        if (window_us == 0u)
            window_us = event.direction == 0u ?
                cfg.GameBubble.OutboundPreemptWindowUs :
                cfg.GameBubble.InboundPreemptWindowUs;

        if (event.direction == 0u) {
            if (next_arrival_us != 0u) next_out++;
            if (eligible_deadline_us != 0u) deadline_out++;
        } else {
            if (next_arrival_us != 0u) next_in++;
            if (eligible_deadline_us != 0u) deadline_in++;
        }

        if (fprintf(csv,
            "%u,%u,%s,%u,%u,%llu,%llu,%llu,%llu,%u\n",
            session_number, event.flow_id, event.direction == 0u ? "OUT" : "IN",
            logic, position_in_burst,
            (unsigned long long)event.timestamp_us,
            (unsigned long long)actual_interval_us,
            (unsigned long long)next_arrival_us,
            (unsigned long long)eligible_deadline_us,
            window_us) < 0 ||
            fprintf(timings, "%u,%u,%s,%u,%.6f,%u,%u,%llu\n",
            session_number, event.flow_id, event.direction == 0u ? "OUT" : "IN",
            logic, processing_us, (unsigned)cfg.GameBubble.SpinMode,
            previous_forecast ? 1u : 0u,
            (unsigned long long)prearrival_coverage_us) < 0) {
            fprintf(stderr, "FAIL session=%u: output write failed\n", session_number);
            goto cleanup;
        }
        accepted++;
    }
    if (next < 0) {
        fprintf(stderr, "FAIL session=%u trace=%s: %s\n",
                session_number, trace_path, reader_error);
        goto cleanup;
    }

    fprintf(stderr,
        "SPIN_METRICS session=%u mode=%u OUT active_us=%llu prearrival_us=%llu "
        "covered=%llu/%llu forecast_covered=%llu/%llu "
        "IN active_us=%llu prearrival_us=%llu covered=%llu/%llu forecast_covered=%llu/%llu\n",
        session_number, (unsigned)cfg.GameBubble.SpinMode,
        (unsigned long long)spin_metrics[0].TotalPollActiveUs,
        (unsigned long long)spin_metrics[0].PrearrivalCoverageUs,
        (unsigned long long)spin_metrics[0].CoveredPacketIntervals,
        (unsigned long long)spin_metrics[0].PacketIntervals,
        (unsigned long long)spin_metrics[0].ForecastCoveredIntervals,
        (unsigned long long)spin_metrics[0].ForecastIntervals,
        (unsigned long long)spin_metrics[1].TotalPollActiveUs,
        (unsigned long long)spin_metrics[1].PrearrivalCoverageUs,
        (unsigned long long)spin_metrics[1].CoveredPacketIntervals,
        (unsigned long long)spin_metrics[1].PacketIntervals,
        (unsigned long long)spin_metrics[1].ForecastCoveredIntervals,
        (unsigned long long)spin_metrics[1].ForecastIntervals);
    fprintf(stderr,
        "SESSION %u records=%llu accepted=%llu source_dropped=%llu "
        "nonmonotonic_dropped=%llu capture_observer_dropped=%llu unknown_flows=%llu "
        "forecasts_OUT/IN=%llu/%llu deadlines_OUT/IN=%llu/%llu\n",
        session_number, (unsigned long long)reader.record_count,
        (unsigned long long)accepted, (unsigned long long)source_dropped,
        (unsigned long long)nonmonotonic_drops,
        (unsigned long long)capture_observer_drops,
        (unsigned long long)unknown_flows,
        (unsigned long long)next_out, (unsigned long long)next_in,
        (unsigned long long)deadline_out, (unsigned long long)deadline_in);

    if (source_dropped != 0u || nonmonotonic_drops != 0u) {
        fprintf(stderr,
            "FAIL session=%u: source dropped=%llu, nonmonotonic records rejected=%llu\n",
            session_number, (unsigned long long)source_dropped,
            (unsigned long long)nonmonotonic_drops);
        goto cleanup;
    }
    if (accepted == 0u || unknown_flows != 0u || capture_observer_drops != 0u ||
        next_out == 0u || next_in == 0u ||
        deadline_out == 0u || deadline_in == 0u) {
        fprintf(stderr,
            "FAIL session=%u: production flow/deadline gate not exercised "
            "(all-zero deadlines are never accepted)\n", session_number);
        goto cleanup;
    }
    initialized = FALSE;
    WdnpGameBubbleDestroy(gb);
    HeapFree(GetProcessHeap(), 0, gb);
    gb = NULL;
    if (database_path[0]) (void)DeleteFileA(database_path);
    if (memory_directory[0]) (void)RemoveDirectoryA(memory_directory);
    gbtr_tracker_destroy(&tracker);
    gbtr_reader_close(&reader);
    return TRUE;

cleanup:
    if (initialized && gb) WdnpGameBubbleDestroy(gb);
    if (gb) HeapFree(GetProcessHeap(), 0, gb);
    if (database_path[0]) (void)DeleteFileA(database_path);
    if (memory_directory[0]) (void)RemoveDirectoryA(memory_directory);
    gbtr_tracker_destroy(&tracker);
    gbtr_reader_close(&reader);
    return FALSE;
}


typedef struct {
    UINT32 pred_errors;
    UINT64 pred_error_sum;
    double pred_error_ewma;
    UINT32 holt_cal_samples;
    UINT32 fast_cal_samples;
    UINT32 ensemble_cal_samples;
} GB_IDLE_ERROR_SNAPSHOT;

static GB_IDLE_ERROR_SNAPSHOT idle_error_snapshot(const WDNP_GB_FLOW *flow,
                                                   BOOL outbound)
{
    GB_IDLE_ERROR_SNAPSHOT s;
    memset(&s, 0, sizeof(s));
    if (outbound) {
        s.pred_errors = flow->TxPredErrors;
        s.pred_error_sum = flow->TxPredErrSumUs;
        s.pred_error_ewma = flow->TxPredErrEwmaUs;
        s.holt_cal_samples = flow->TxHoltCalSamples;
        s.fast_cal_samples = flow->TxFastCalSamples;
        s.ensemble_cal_samples = flow->TxEnsembleCalSamples;
    } else {
        s.pred_errors = flow->RxPredErrors;
        s.pred_error_sum = flow->RxPredErrSumUs;
        s.pred_error_ewma = flow->RxPredErrEwmaUs;
        s.holt_cal_samples = flow->RxHoltCalSamples;
        s.fast_cal_samples = flow->RxFastCalSamples;
        s.ensemble_cal_samples = flow->RxEnsembleCalSamples;
    }
    return s;
}

static BOOL idle_error_snapshot_equal(const GB_IDLE_ERROR_SNAPSHOT *a,
                                      const GB_IDLE_ERROR_SNAPSHOT *b)
{
    /* Idle reseed may clear old diagnostics; it must never count the gap
     * as a new prediction error or increase any calibration/error statistic. */
    return a->pred_errors >= b->pred_errors &&
        a->pred_error_sum >= b->pred_error_sum &&
        a->pred_error_ewma >= b->pred_error_ewma;
}

static BOOL send_idle_gap_test_packet(WDNP_GAMEBUBBLE *gb,
                                      const WDNP_FLOW_KEY *key,
                                      UINT8 direction, UINT64 timestamp_us)
{
    WdnpGameBubbleReplayNowUs = timestamp_us;
    WdnpGameBubbleOnCapturePacket(gb, NULL, key, key, direction,
                                  NULL, 0u, 100u, timestamp_us, TRUE);
    return WdnpGameBubbleWasCaptureObserved(gb, key, direction, timestamp_us);
}

static BOOL run_idle_gap_error_guard_test(void)
{
    UINT32 logic;
    for (logic = 0u; logic <= 3u; ++logic) {
        WDNP_CONFIG cfg;
        WDNP_GAMEBUBBLE *gb = NULL;
        WDNP_FLOW_KEY unarmed_key, armed_key;
        WDNP_GB_FLOW *unarmed, *armed;
        GB_IDLE_ERROR_SNAPSHOT unarmed_tx_before, unarmed_rx_before;
        GB_IDLE_ERROR_SNAPSHOT armed_tx_before, armed_rx_before;
        GB_IDLE_ERROR_SNAPSHOT unarmed_tx_after, unarmed_rx_after;
        GB_IDLE_ERROR_SNAPSHOT armed_tx_after, armed_rx_after;
        char memory_directory[MAX_PATH] = {0};
        char database_path[MAX_PATH] = {0};
        UINT64 timestamp = 1000000ULL, last_timestamp, gap_timestamp;
        UINT32 i, tx_tail_next_before, rx_tail_next_before;
        UINT32 tx_tail_count_before, rx_tail_count_before;
        UINT64 armed_tx_hits_before, armed_rx_hits_before;
        UINT64 armed_tx_misses_before, armed_rx_misses_before;
        double pre_arm_before, post_arm_before;
        UINT32 j;
        BOOL expect_hit = logic >= 2u;

        WdnpGameBubbleReplayInitConfig(&cfg, logic, logic);
        cfg.GameBubble.IdleResetMs = 500u;
        cfg.GameBubble.OutboundIdleResetMs = 500u;
        cfg.GameBubble.InboundIdleResetMs = 500u;
        cfg.GameBubble.EnableOutboundTailErrorLead = TRUE;
        cfg.GameBubble.EnableInboundTailErrorLead = TRUE;
        cfg.GameBubble.TrafficTraceEnabled = FALSE;
        cfg.GameBubble.PatternMemoryInboundMode = 0u;
        cfg.GameBubble.PatternMemoryOutboundMode = 0u;
        cfg.GameBubble.EnableExecutionState = FALSE;
        cfg.GameBubble.EnableVirtualLock = FALSE;
        cfg.GameBubble.EnableNtTimerResolution = FALSE;
        cfg.GameBubble.EnableSpinPollApi = FALSE;
        cfg.GameBubble.EnableInboundSpinPoll = FALSE;
        cfg.GameBubble.EnableOutboundSpinPoll = FALSE;

        if (!make_memory_test_path(&cfg.GameBubble, logic, logic, logic,
                                   memory_directory, database_path)) {
            fprintf(stderr, "FAIL idle-gap logic=%u: cannot create isolated memory path\n", logic);
            return FALSE;
        }
        gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
        if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
            fprintf(stderr, "FAIL idle-gap logic=%u: production GameBubble init failed\n", logic);
            if (gb) HeapFree(GetProcessHeap(), 0, gb);
            (void)DeleteFileA(database_path);
            (void)RemoveDirectoryA(memory_directory);
            return FALSE;
        }
        if (!make_flow_key(100u + logic * 2u, 17u, &unarmed_key) ||
            !make_flow_key(101u + logic * 2u, 17u, &armed_key)) {
            fprintf(stderr, "FAIL idle-gap logic=%u: cannot construct flow keys\n", logic);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            (void)DeleteFileA(database_path);
            (void)RemoveDirectoryA(memory_directory);
            return FALSE;
        }

        for (i = 0u; i < 30u; ++i) {
            UINT8 direction;
            for (direction = 0u; direction <= 1u; ++direction) {
                if (!send_idle_gap_test_packet(gb, &unarmed_key, direction, timestamp) ||
                    !send_idle_gap_test_packet(gb, &armed_key, direction, timestamp)) {
                    fprintf(stderr, "FAIL idle-gap logic=%u: packet capture rejected during warm-up\n", logic);
                    WdnpGameBubbleDestroy(gb);
                    HeapFree(GetProcessHeap(), 0, gb);
                    (void)DeleteFileA(database_path);
                    (void)RemoveDirectoryA(memory_directory);
                    return FALSE;
                }
            }
            timestamp += 8000ULL;
        }
        last_timestamp = timestamp - 8000ULL;
        gap_timestamp = last_timestamp + 2000000ULL;
        unarmed = find_production_flow(gb, &unarmed_key);
        armed = find_production_flow(gb, &armed_key);
        if (!unarmed || !armed ||
            unarmed->TxSamples < cfg.GameBubble.OutboundPredictionErrorMinSamples ||
            unarmed->RxSamples < cfg.GameBubble.InboundPredictionErrorMinSamples ||
            armed->TxSamples < cfg.GameBubble.OutboundPredictionErrorMinSamples ||
            armed->RxSamples < cfg.GameBubble.InboundPredictionErrorMinSamples) {
            fprintf(stderr, "FAIL idle-gap logic=%u: 30-packet warm-up did not train both directions\n", logic);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            (void)DeleteFileA(database_path);
            (void)RemoveDirectoryA(memory_directory);
            return FALSE;
        }

        /* Make the next arrival explicit so every selector sees the same
         * two-second idle transition. Logic 2/3 additionally classify a long
         * interval as idle even when the old deadline is on time; that case
         * verifies PostArmJitter suppression without suppressing ArmedHits. */
        unarmed->TxNextArrivalUs = last_timestamp + 8000ULL;
        unarmed->RxNextArrivalUs = last_timestamp + 8000ULL;
        armed->TxNextArrivalUs = expect_hit ? gap_timestamp : last_timestamp + 8000ULL;
        armed->RxNextArrivalUs = expect_hit ? gap_timestamp : last_timestamp + 8000ULL;
        unarmed->TxEnsemblePredIntervalUs = unarmed->RxEnsemblePredIntervalUs = 8000.0;
        armed->TxEnsemblePredIntervalUs = armed->RxEnsemblePredIntervalUs = 8000.0;
        unarmed->TxHoltPredIntervalUs = unarmed->RxHoltPredIntervalUs = 8000.0;
        unarmed->TxFastPredIntervalUs = unarmed->RxFastPredIntervalUs = 8000.0;
        armed->TxHoltPredIntervalUs = armed->RxHoltPredIntervalUs = 8000.0;
        armed->TxFastPredIntervalUs = armed->RxFastPredIntervalUs = 8000.0;
        unarmed->TxArmed = FALSE;
        unarmed->RxArmed = FALSE;
        armed->TxArmed = TRUE;
        armed->RxArmed = TRUE;

        gb->TxTailErrorUs[0] = 8000u;
        gb->RxTailErrorUs[0] = 8000u;
        gb->TxTailErrorCount = gb->RxTailErrorCount = 1u;
        gb->TxTailErrorNext = gb->RxTailErrorNext = 1u;
        gb->PreArmJitterUs = 12345.0;
        gb->PostArmJitterUs = 6789.0;

        unarmed_tx_before = idle_error_snapshot(unarmed, TRUE);
        unarmed_rx_before = idle_error_snapshot(unarmed, FALSE);
        armed_tx_before = idle_error_snapshot(armed, TRUE);
        armed_rx_before = idle_error_snapshot(armed, FALSE);
        tx_tail_next_before = gb->TxTailErrorNext;
        rx_tail_next_before = gb->RxTailErrorNext;
        tx_tail_count_before = gb->TxTailErrorCount;
        rx_tail_count_before = gb->RxTailErrorCount;
        pre_arm_before = gb->PreArmJitterUs;
        post_arm_before = gb->PostArmJitterUs;
        armed_tx_hits_before = armed->TxArmedHits;
        armed_rx_hits_before = armed->RxArmedHits;
        armed_tx_misses_before = armed->TxArmedMisses;
        armed_rx_misses_before = armed->RxArmedMisses;

        if (!send_idle_gap_test_packet(gb, &unarmed_key, 0u, gap_timestamp) ||
            !send_idle_gap_test_packet(gb, &unarmed_key, 1u, gap_timestamp) ||
            !send_idle_gap_test_packet(gb, &armed_key, 0u, gap_timestamp) ||
            !send_idle_gap_test_packet(gb, &armed_key, 1u, gap_timestamp)) {
            fprintf(stderr, "FAIL idle-gap logic=%u: gap packet capture rejected\n", logic);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            (void)DeleteFileA(database_path);
            (void)RemoveDirectoryA(memory_directory);
            return FALSE;
        }

        unarmed_tx_after = idle_error_snapshot(unarmed, TRUE);
        unarmed_rx_after = idle_error_snapshot(unarmed, FALSE);
        armed_tx_after = idle_error_snapshot(armed, TRUE);
        armed_rx_after = idle_error_snapshot(armed, FALSE);
        if (!idle_error_snapshot_equal(&unarmed_tx_before, &unarmed_tx_after) ||
            !idle_error_snapshot_equal(&unarmed_rx_before, &unarmed_rx_after) ||
            !idle_error_snapshot_equal(&armed_tx_before, &armed_tx_after) ||
            !idle_error_snapshot_equal(&armed_rx_before, &armed_rx_after) ||
            unarmed_tx_after.holt_cal_samples > unarmed_tx_before.holt_cal_samples ||
            unarmed_tx_after.fast_cal_samples > unarmed_tx_before.fast_cal_samples ||
            unarmed_tx_after.ensemble_cal_samples > unarmed_tx_before.ensemble_cal_samples ||
            unarmed_rx_after.holt_cal_samples > unarmed_rx_before.holt_cal_samples ||
            unarmed_rx_after.fast_cal_samples > unarmed_rx_before.fast_cal_samples ||
            unarmed_rx_after.ensemble_cal_samples > unarmed_rx_before.ensemble_cal_samples ||
            armed_tx_after.holt_cal_samples > armed_tx_before.holt_cal_samples ||
            armed_tx_after.fast_cal_samples > armed_tx_before.fast_cal_samples ||
            armed_tx_after.ensemble_cal_samples > armed_tx_before.ensemble_cal_samples ||
            armed_rx_after.holt_cal_samples > armed_rx_before.holt_cal_samples ||
            armed_rx_after.fast_cal_samples > armed_rx_before.fast_cal_samples ||
            armed_rx_after.ensemble_cal_samples > armed_rx_before.ensemble_cal_samples ||
            gb->TxTailErrorNext != tx_tail_next_before ||
            gb->RxTailErrorNext != rx_tail_next_before ||
            gb->TxTailErrorCount != tx_tail_count_before ||
            gb->RxTailErrorCount != rx_tail_count_before ||
            gb->PreArmJitterUs != pre_arm_before ||
            gb->PostArmJitterUs != post_arm_before) {
            fprintf(stderr, "FAIL idle-gap logic=%u: idle sample polluted predictor error, calibration, tail or jitter state\n", logic);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            (void)DeleteFileA(database_path);
            (void)RemoveDirectoryA(memory_directory);
            return FALSE;
        }
        if ((expect_hit &&
             (armed->TxArmedHits != armed_tx_hits_before + 1ULL ||
              armed->RxArmedHits != armed_rx_hits_before + 1ULL)) ||
            (!expect_hit &&
             (armed->TxArmedMisses != armed_tx_misses_before + 1ULL ||
              armed->RxArmedMisses != armed_rx_misses_before + 1ULL))) {
            fprintf(stderr, "FAIL idle-gap logic=%u: Armed Hit/Miss accounting changed\n", logic);
            WdnpGameBubbleDestroy(gb);
            HeapFree(GetProcessHeap(), 0, gb);
            (void)DeleteFileA(database_path);
            (void)RemoveDirectoryA(memory_directory);
            return FALSE;
        }
        for (j = 0u; j < 32u; ++j) {
            if (gb->TxTailErrorUs[j] > 1000000u || gb->RxTailErrorUs[j] > 1000000u) {
                fprintf(stderr, "FAIL idle-gap logic=%u: tail error exceeded 1,000,000 us\n", logic);
                WdnpGameBubbleDestroy(gb);
                HeapFree(GetProcessHeap(), 0, gb);
                (void)DeleteFileA(database_path);
                (void)RemoveDirectoryA(memory_directory);
                return FALSE;
            }
        }

        for (i = 1u; i < 10u; ++i) {
            UINT8 direction;
            UINT64 next_timestamp = gap_timestamp + (UINT64)i * 8000ULL;
            for (direction = 0u; direction <= 1u; ++direction) {
                if (!send_idle_gap_test_packet(gb, &unarmed_key, direction, next_timestamp) ||
                    !send_idle_gap_test_packet(gb, &armed_key, direction, next_timestamp)) {
                    fprintf(stderr, "FAIL idle-gap logic=%u: post-gap packet capture rejected\n", logic);
                    WdnpGameBubbleDestroy(gb);
                    HeapFree(GetProcessHeap(), 0, gb);
                    (void)DeleteFileA(database_path);
                    (void)RemoveDirectoryA(memory_directory);
                    return FALSE;
                }
            }
        }
        WdnpGameBubbleDestroy(gb);
        HeapFree(GetProcessHeap(), 0, gb);
        (void)DeleteFileA(database_path);
        (void)RemoveDirectoryA(memory_directory);
        printf("PASS idle-gap error isolation Logic=%u (30x8ms, 2s gap, 10 post-gap; OUT/IN)\n", logic);
    }
    return TRUE;
}

static BOOL run_tick_anchor_case(UINT32 logic, BOOL outbound,
    UINT32 disable_mask, UINT32 sigma_k, UINT32 sigma_cv,
    UINT64 expected_shift)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb = NULL;
    WDNP_FLOW_KEY key;
    WDNP_GB_FLOW *flow;
    char memory_directory[MAX_PATH] = {0};
    char database_path[MAX_PATH] = {0};
    UINT64 timestamp = 1000000ULL, last_timestamp, now_us, now_ms;
    UINT64 base_deadline, expected_deadline, next_before;
    double ensemble_before;
    UINT32 i, logic_in, logic_out;
    BOOL ok = FALSE;

    logic_in = outbound ? 0u : logic;
    logic_out = outbound ? logic : 0u;
    WdnpGameBubbleReplayInitConfig(&cfg, logic_in, logic_out);
    cfg.GameBubble.EnableStableTickAnchor = TRUE;
    cfg.GameBubble.SpinMode = 1u;
    cfg.GameBubble.EnableOutbound = outbound;
    cfg.GameBubble.EnableInbound = !outbound;
    cfg.GameBubble.L3DeadlineSigmaKPermille = sigma_k;
    cfg.GameBubble.L3DeadlineCvReferencePermille = sigma_cv;
    cfg.GameBubble.L2TechniqueDisableMask = disable_mask;
    cfg.GameBubble.PatternMemoryOutboundMode = 0u;
    cfg.GameBubble.PatternMemoryInboundMode = 0u;
    cfg.GameBubble.TrafficTraceEnabled = FALSE;
    cfg.GameBubble.EnableExecutionState = FALSE;
    cfg.GameBubble.EnableVirtualLock = FALSE;
    cfg.GameBubble.EnableNtTimerResolution = FALSE;
    cfg.GameBubble.EnableSpinPollApi = FALSE;
    cfg.GameBubble.EnableOutboundSpinPoll = FALSE;
    cfg.GameBubble.EnableInboundSpinPoll = FALSE;

    if (!make_memory_test_path(&cfg.GameBubble, 0u, logic_in, logic_out,
                               memory_directory, database_path)) {
        fprintf(stderr, "FAIL tick-anchor: cannot create isolated memory path\n");
        return FALSE;
    }
    gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
    if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
        fprintf(stderr, "FAIL tick-anchor: production GameBubble init failed\n");
        goto cleanup;
    }
    if (!make_flow_key(333u + logic + (outbound ? 0u : 16u), 17u, &key)) {
        fprintf(stderr, "FAIL tick-anchor: cannot construct flow key\n");
        goto cleanup;
    }
    for (i = 0u; i < 30u; ++i) {
        if (!send_idle_gap_test_packet(gb, &key, outbound ? 0u : 1u, timestamp)) {
            fprintf(stderr, "FAIL tick-anchor: warm-up packet rejected logic=%u dir=%s\n",
                    logic, outbound ? "OUT" : "IN");
            goto cleanup;
        }
        timestamp += 8000ULL;
    }
    last_timestamp = timestamp - 8000ULL;
    flow = find_production_flow(gb, &key);
    if (!flow) {
        fprintf(stderr, "FAIL tick-anchor: production flow not found\n");
        goto cleanup;
    }

    base_deadline = last_timestamp + 16667ULL;
    if (outbound) {
        flow->TxLastArrivalUs = last_timestamp;
        flow->TxLevelUs = 16667.0;
        flow->TxTrendUs = 0.0;
        flow->TxVarUs = 1.0;
        flow->TxSamples = 30u;
        flow->TxBurstCount = 0u;
        flow->TxNextArrivalUs = last_timestamp + 9000ULL;
        flow->TxEnsemblePredIntervalUs = 9000.0;
        flow->TxEligibleDeadlineUs = base_deadline;
        flow->TxArmed = TRUE;
        flow->TxL3Regime = 0u;
        flow->TxL3RegimeResidualVariance[0] = 25000000.0;
        flow->TxL3RegimeResidualSamples[0] = 8u;
        flow->TxL3RegimeMeanUs[0] = 16667.0;
        flow->TxL3RegimeMeanSamples[0] = 8u;
        flow->TxL2Regime = 0u;
        flow->TxL2EmpiricalOffsetUs[0] = 100.0;
        flow->TxL2ResidualVarianceUs2 = 25000000.0;
        flow->TxL2ResidualSamples = 8u;
        flow->TxL2IntervalMeanUs = 16667.0;
        flow->TxL2IntervalSamples = 8u;
        next_before = flow->TxNextArrivalUs;
        ensemble_before = flow->TxEnsemblePredIntervalUs;
    } else {
        flow->RxLastArrivalUs = last_timestamp;
        flow->RxLevelUs = 16667.0;
        flow->RxTrendUs = 0.0;
        flow->RxVarUs = 1.0;
        flow->RxSamples = 30u;
        flow->RxBurstCount = 0u;
        flow->RxNextArrivalUs = last_timestamp + 9000ULL;
        flow->RxEnsemblePredIntervalUs = 9000.0;
        flow->RxEligibleDeadlineUs = base_deadline;
        flow->RxArmed = TRUE;
        flow->RxL3Regime = 0u;
        flow->RxL3RegimeResidualVariance[0] = 25000000.0;
        flow->RxL3RegimeResidualSamples[0] = 8u;
        flow->RxL3RegimeMeanUs[0] = 16667.0;
        flow->RxL3RegimeMeanSamples[0] = 8u;
        flow->RxL2Regime = 0u;
        flow->RxL2EmpiricalOffsetUs[0] = 100.0;
        flow->RxL2ResidualVarianceUs2 = 25000000.0;
        flow->RxL2ResidualSamples = 8u;
        flow->RxL2IntervalMeanUs = 16667.0;
        flow->RxL2IntervalSamples = 8u;
        next_before = flow->RxNextArrivalUs;
        ensemble_before = flow->RxEnsemblePredIntervalUs;
    }

    now_us = last_timestamp + 5000ULL;
    now_ms = now_us / 1000ULL;
    WdnpGameBubbleReplayNowUs = now_us;
    gb->LastAdjustTickMs = now_ms;
    WdnpGameBubbleTick(gb, now_ms);
    expected_deadline = base_deadline - expected_shift;

    if (outbound) {
        if (flow->TxEligibleDeadlineUs != expected_deadline ||
            flow->TxNextArrivalUs != next_before ||
            flow->TxEnsemblePredIntervalUs != ensemble_before) {
            fprintf(stderr,
                "FAIL tick-anchor logic=%u dir=OUT mask=0x%08x deadline=%llu expected=%llu next=%llu/%llu ensemble=%.3f/%.3f\n",
                logic, disable_mask,
                (unsigned long long)flow->TxEligibleDeadlineUs,
                (unsigned long long)expected_deadline,
                (unsigned long long)flow->TxNextArrivalUs,
                (unsigned long long)next_before,
                flow->TxEnsemblePredIntervalUs, ensemble_before);
            goto cleanup;
        }
    } else {
        if (flow->RxEligibleDeadlineUs != expected_deadline ||
            flow->RxNextArrivalUs != next_before ||
            flow->RxEnsemblePredIntervalUs != ensemble_before) {
            fprintf(stderr,
                "FAIL tick-anchor logic=%u dir=IN mask=0x%08x deadline=%llu expected=%llu next=%llu/%llu ensemble=%.3f/%.3f\n",
                logic, disable_mask,
                (unsigned long long)flow->RxEligibleDeadlineUs,
                (unsigned long long)expected_deadline,
                (unsigned long long)flow->RxNextArrivalUs,
                (unsigned long long)next_before,
                flow->RxEnsemblePredIntervalUs, ensemble_before);
            goto cleanup;
        }
    }
    ok = TRUE;

cleanup:
    if (gb) {
        WdnpGameBubbleDestroy(gb);
        HeapFree(GetProcessHeap(), 0, gb);
    }
    if (database_path[0]) (void)DeleteFileA(database_path);
    if (memory_directory[0]) (void)RemoveDirectoryA(memory_directory);
    return ok;
}

static BOOL run_tick_anchor_deadline_shift_test(void)
{
    UINT32 logic, direction;
    const UINT32 l2_masks[4] = {
        0u,
        WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE,
        WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT,
        WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE |
            WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT
    };
    const UINT64 l2_shifts[4] = { 4100ULL, 4000ULL, 100ULL, 0ULL };

    for (direction = 0u; direction < 2u; ++direction) {
        BOOL outbound = direction == 0u;
        for (logic = 0u; logic <= 3u; ++logic) {
            if (logic == 2u) continue;
            if (!run_tick_anchor_case(logic, outbound, 0u, 800u, 250u,
                    logic == 3u ? 4000ULL : 0ULL))
                return FALSE;
        }
        /* L2's private config must supply its documented 180/88 defaults
         * when the shared keys are unset, without changing the source config. */
        for (logic = 0u; logic < 4u; ++logic) {
            const UINT64 default_l2_shifts[4] = {
                1000ULL, 900ULL, 100ULL, 0ULL
            };
            if (!run_tick_anchor_case(2u, outbound, l2_masks[logic],
                                      0u, 0u, default_l2_shifts[logic]))
                return FALSE;
        }
        /* Explicit nonzero L2 sigma values must remain authoritative. */
        for (logic = 0u; logic < 4u; ++logic) {
            if (!run_tick_anchor_case(2u, outbound, l2_masks[logic],
                                      800u, 250u, l2_shifts[logic]))
                return FALSE;
        }
    }
    printf("PASS tick-anchor: selector-specific shifts OUT/IN; L2 mask matrix; predictor state unchanged\n");
    return TRUE;
}

static BOOL run_eviction_deadline_cache_test(void)
{
    WDNP_CONFIG cfg;
    WDNP_GAMEBUBBLE *gb = NULL;
    WDNP_FLOW_KEY collision_keys[WDNP_GB_PROBE_LIMIT];
    WDNP_FLOW_KEY outside_key, new_key, candidate;
    UINT32 mask = WDNP_GB_BUCKETS - 1u;
    UINT32 target_hash = 0u, found = 0u, id, i;
    BOOL have_target = FALSE, have_outside = FALSE, have_new = FALSE;
    BOOL ok = FALSE;

    memset(&outside_key, 0, sizeof(outside_key));
    memset(&new_key, 0, sizeof(new_key));

    for (id = 1u; id < 100000u && found < WDNP_GB_PROBE_LIMIT; ++id) {
        UINT32 hash;
        if (!make_flow_key(id, 17u, &candidate)) return FALSE;
        hash = WdnpKeyHash(&candidate) & mask;
        if (!have_target) {
            target_hash = hash;
            have_target = TRUE;
        }
        if (hash == target_hash)
            collision_keys[found++] = candidate;
    }
    if (found != WDNP_GB_PROBE_LIMIT) {
        fprintf(stderr, "FAIL eviction-cache: could not build full probe collision set\n");
        return FALSE;
    }

    for (id = 100001u; id < 200000u && (!have_outside || !have_new); ++id) {
        UINT32 hash, distance;
        BOOL duplicate = FALSE;
        if (!make_flow_key(id, 17u, &candidate)) return FALSE;
        hash = WdnpKeyHash(&candidate) & mask;
        if (hash == target_hash && !have_new) {
            for (i = 0u; i < WDNP_GB_PROBE_LIMIT; ++i) {
                if (WdnpKeyEqual(&candidate, &collision_keys[i])) {
                    duplicate = TRUE;
                    break;
                }
            }
            if (!duplicate) {
                new_key = candidate;
                have_new = TRUE;
            }
        } else if (!have_outside) {
            distance = (hash - target_hash) & mask;
            if (distance >= WDNP_GB_PROBE_LIMIT) {
                outside_key = candidate;
                have_outside = TRUE;
            }
        }
    }
    if (!have_outside || !have_new) {
        fprintf(stderr, "FAIL eviction-cache: could not build outside/new flow keys\n");
        return FALSE;
    }

    WdnpGameBubbleReplayInitConfig(&cfg, 0u, 0u);
    gb = (WDNP_GAMEBUBBLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb));
    if (!gb || !WdnpGameBubbleInit(gb, &cfg)) {
        fprintf(stderr, "FAIL eviction-cache: production GameBubble init failed\n");
        goto cleanup;
    }

    ok = WdnpGameBubbleTestEvictionDeadlineCache(
        gb, &outside_key, collision_keys, WDNP_GB_PROBE_LIMIT, &new_key);
    if (!ok)
        fprintf(stderr,
            "FAIL eviction-cache: surviving Flow deadline was not republished after LRU eviction\n");
    else
        printf("PASS eviction-cache: surviving out-of-window deadline restored after eviction\n");

cleanup:
    if (gb) {
        WdnpGameBubbleDestroy(gb);
        HeapFree(GetProcessHeap(), 0, gb);
    }
    return ok;
}

static int run_n3_spin_poll_contract_test(void)
{
    static WDNP_CONFIG cfg;
    static WDNP_GAMEBUBBLE gb;
    UINT32 wait_ms = 0u;
    BOOL missed = TRUE;
    WDNP_GB_FLOW *owner = &gb.Flows[0];

    memset(&cfg, 0, sizeof(cfg));
    memset(&gb, 0, sizeof(gb));
    WdnpGameBubbleReplayInitConfig(&cfg, 0u, 0u);
    gb.Cfg = &cfg;
    cfg.GameBubble.SpinMode = WDNP_GB_SPIN_FULL;
    cfg.GameBubble.EnablePredictiveTimer = TRUE;
    cfg.GameBubble.EnableSpinPollApi = TRUE;
    cfg.GameBubble.EnableOutbound = TRUE;
    cfg.GameBubble.EnableInbound = TRUE;
    cfg.GameBubble.EnableOutboundSpinPoll = TRUE;
    cfg.GameBubble.EnableInboundSpinPoll = TRUE;
    cfg.GameBubble.OutboundSpinLeadUs = 3000u;
    cfg.GameBubble.InboundSpinLeadUs = 3000u;
    cfg.GameBubble.OutboundSpinLeadHardMaxUs = 5000u;
    cfg.GameBubble.InboundSpinLeadHardMaxUs = 5000u;
    cfg.GameBubble.OutboundPreemptMissTimeoutUs = 10000u;
    cfg.GameBubble.InboundPreemptMissTimeoutUs = 10000u;
    cfg.GameBubble.SpinPollMaxWaitMs = 100u;
    cfg.GameBubble.TechHazardOutboundMode = 2u;
    cfg.GameBubble.TechHazardInboundMode = 2u;
    cfg.GameBubble.EnableConfidenceLead = FALSE;
    cfg.GameBubble.EnableHighRttCompensation = FALSE;
    cfg.GameBubble.EnableOutboundTailErrorLead = FALSE;
    cfg.GameBubble.EnableInboundTailErrorLead = FALSE;

    owner->InUse = TRUE;
    owner->TxEligibleDeadlineUs = 100000u;
    owner->TxLastArrivalUs = 95000u;
    owner->Tech.TxHazard.Mode = 2u;
    owner->Tech.TxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES;
    owner->Tech.TxHazard.Q10Us = 1u;
    owner->Tech.TxHazard.Q90Us = 7000u;
    owner->RxEligibleDeadlineUs = 200000u;
    owner->RxLastArrivalUs = 195000u;
    owner->Tech.RxHazard.Mode = 2u;
    owner->Tech.RxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES;
    owner->Tech.RxHazard.Q10Us = 1u;
    owner->Tech.RxHazard.Q90Us = 9000u;
    gb.ActiveCount = 1u;
    gb.ActiveIndices[0] = 0u;
    gb.TxEarliestFlowIdx = 0xFFFFFFFFu;
    gb.RxEarliestFlowIdx = 0xFFFFFFFFu;
    gb.TxEarliestNextArrivalUs = 100000u;
    gb.RxEarliestNextArrivalUs = 200000u;

    if (!WdnpGameBubbleTestUpdateN3SpinCache(&gb, TRUE, 0u, 0u) ||
        !WdnpGameBubbleTestUpdateN3SpinCache(&gb, FALSE, 0u, 0u) ||
        gb.TxSpinEndUs != 102000u || gb.RxSpinEndUs != 204000u ||
        gb.TxEarliestNextArrivalUs != 100000u ||
        gb.RxEarliestNextArrivalUs != 200000u ||
        gb.TxEarliestFlowIdx != 0u || gb.RxEarliestFlowIdx != 0u) {
        puts("FAIL N3 production cache did not apply q90 to the deadline owner only");
        return 0;
    }

    if (WdnpGameBubbleGetSpinPollDecisionEx(&gb, 96000u, TRUE,
                                             &wait_ms, &missed) ||
        wait_ms != 1u || missed) {
        printf("FAIL N3 TX pre-Lead: wait=%u missed=%u end=%llu\\n",
            wait_ms, (unsigned)missed, (unsigned long long)gb.TxSpinEndUs);
        return 0;
    }
    if (!WdnpGameBubbleGetSpinPollDecisionEx(&gb, 97000u, TRUE,
                                              &wait_ms, &missed) ||
        wait_ms != 0u || missed) {
        printf("FAIL N3 TX Lead boundary: wait=%u missed=%u\\n",
            wait_ms, (unsigned)missed);
        return 0;
    }
    if (!WdnpGameBubbleGetSpinPollDecisionEx(&gb, 101999u, TRUE,
                                              &wait_ms, &missed) || missed) {
        printf("FAIL N3 TX q90 active interval: wait=%u missed=%u\\n",
            wait_ms, (unsigned)missed);
        return 0;
    }
    if (WdnpGameBubbleGetSpinPollDecisionEx(&gb, 102001u, TRUE,
                                             &wait_ms, &missed) ||
        wait_ms != 100u || missed) {
        printf("FAIL N3 TX q90 end: wait=%u missed=%u\\n",
            wait_ms, (unsigned)missed);
        return 0;
    }
    if (WdnpGameBubbleGetSpinPollDecisionEx(&gb, 196000u, FALSE,
                                             &wait_ms, &missed) ||
        wait_ms != 1u || missed) {
        printf("FAIL N3 RX pre-Lead: wait=%u missed=%u end=%llu\\n",
            wait_ms, (unsigned)missed, (unsigned long long)gb.RxSpinEndUs);
        return 0;
    }
    if (!WdnpGameBubbleGetSpinPollDecisionEx(&gb, 197000u, FALSE,
                                              &wait_ms, &missed) ||
        wait_ms != 0u || missed) {
        printf("FAIL N3 RX Lead boundary: wait=%u missed=%u\\n",
            wait_ms, (unsigned)missed);
        return 0;
    }
    if (!WdnpGameBubbleGetSpinPollDecisionEx(&gb, 203999u, FALSE,
                                              &wait_ms, &missed) || missed) {
        printf("FAIL N3 RX q90 active interval: wait=%u missed=%u\\n",
            wait_ms, (unsigned)missed);
        return 0;
    }
    if (WdnpGameBubbleGetSpinPollDecisionEx(&gb, 204001u, FALSE,
                                             &wait_ms, &missed) ||
        wait_ms != 100u || missed) {
        printf("FAIL N3 RX q90 end: wait=%u missed=%u\\n",
            wait_ms, (unsigned)missed);
        return 0;
    }

    cfg.GameBubble.TechHazardOutboundMode = 1u;
    cfg.GameBubble.TechHazardInboundMode = 1u;
    if (!WdnpGameBubbleTestUpdateN3SpinCache(&gb, TRUE, 100000u, 0u) ||
        !WdnpGameBubbleTestUpdateN3SpinCache(&gb, FALSE, 200000u, 0u) ||
        gb.TxSpinEndUs != 0u || gb.RxSpinEndUs != 0u ||
        !WdnpGameBubbleGetSpinPollDecisionEx(&gb, 102001u, TRUE,
                                              &wait_ms, &missed) || missed ||
        !WdnpGameBubbleGetSpinPollDecisionEx(&gb, 204001u, FALSE,
                                              &wait_ms, &missed) || missed) {
        puts("FAIL N3 Shadow shortened the legacy Spin-End");
        return 0;
    }

    cfg.GameBubble.TechHazardOutboundMode = 0u;
    cfg.GameBubble.TechHazardInboundMode = 0u;
    if (!WdnpGameBubbleTestUpdateN3SpinCache(&gb, TRUE, 100000u, 0u) ||
        !WdnpGameBubbleTestUpdateN3SpinCache(&gb, FALSE, 200000u, 0u) ||
        gb.TxSpinEndUs != 0u || gb.RxSpinEndUs != 0u ||
        !WdnpGameBubbleGetSpinPollDecisionEx(&gb, 102001u, TRUE,
                                              &wait_ms, &missed) || missed ||
        !WdnpGameBubbleGetSpinPollDecisionEx(&gb, 204001u, FALSE,
                                              &wait_ms, &missed) || missed) {
        puts("FAIL N3 Off shortened the legacy Spin-End");
        return 0;
    }

    cfg.GameBubble.TechHazardOutboundMode = 2u;
    cfg.GameBubble.TechHazardInboundMode = 2u;
    owner->Tech.TxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES - 1u;
    owner->Tech.RxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES - 1u;
    if (!WdnpGameBubbleTestUpdateN3SpinCache(&gb, TRUE, 100000u, 0u) ||
        !WdnpGameBubbleTestUpdateN3SpinCache(&gb, FALSE, 200000u, 0u) ||
        gb.TxSpinEndUs != 0u || gb.RxSpinEndUs != 0u) {
        puts("FAIL untrained N3 shortened the legacy Spin-End");
        return 0;
    }

    owner->Tech.TxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES;
    owner->Tech.RxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES;
    {
        WDNP_GB_FLOW *tied = &gb.Flows[1];
        tied->InUse = TRUE;
        tied->TxEligibleDeadlineUs = 100000u;
        tied->RxEligibleDeadlineUs = 200000u;
        tied->Tech.TxHazard.Mode = 2u;
        tied->Tech.TxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES;
        tied->Tech.TxHazard.Q90Us = 100u;
        tied->Tech.RxHazard.Mode = 2u;
        tied->Tech.RxHazard.Samples = WDNP_GB_TECH_HAZARD_MIN_SAMPLES;
        tied->Tech.RxHazard.Q90Us = 100u;
        gb.ActiveCount = 2u;
        gb.ActiveIndices[1] = 1u;
        if (!WdnpGameBubbleTestUpdateN3SpinCache(&gb, TRUE, 100000u, 1u) ||
            !WdnpGameBubbleTestUpdateN3SpinCache(&gb, FALSE, 200000u, 1u) ||
            gb.TxEarliestFlowIdx != 0xFFFFFFFEu ||
            gb.RxEarliestFlowIdx != 0xFFFFFFFEu ||
            gb.TxSpinEndUs != 0u || gb.RxSpinEndUs != 0u) {
            puts("FAIL N3 used one Flow's q90 when earliest deadlines were tied");
            return 0;
        }
    }

    puts("PASS N3 production cache + Spin Poll: TX/RX Lead unchanged, q90-only owner End, tie/Shadow/Off isolation");
    return 1;
}

static WDNP_GB_FLOW *find_n2_runtime_flow(WDNP_GAMEBUBBLE *gb,
    const WDNP_FLOW_KEY *key)
{
    UINT32 i;
    if (!gb || !key) return NULL;
    for (i = 0u; i < WDNP_GB_BUCKETS; ++i) {
        if (gb->Flows[i].InUse &&
            memcmp(&gb->Flows[i].Key, key, sizeof(*key)) == 0)
            return &gb->Flows[i];
    }
    return NULL;
}

static int run_n2_capture_runtime_isolation_test(void)
{
    static const UINT32 modes[3] = { 0u, 1u, 2u };
    UINT32 logic, i, m, dir;
    for (logic = 0u; logic <= 3u; ++logic) {
        WDNP_CONFIG cfg[3];
        WDNP_GAMEBUBBLE *gb[3] = { NULL, NULL, NULL };
        WDNP_GB_FLOW *flow[3] = { NULL, NULL, NULL };
        WDNP_FLOW_KEY key;
        BOOL initialized[3] = { FALSE, FALSE, FALSE };
        BOOL ok = FALSE;

        memset(&key, 0, sizeof(key));
        key.Protocol = WDNP_IPPROTO_UDP;
        key.Family = 4u;
        key.SrcIP[0] = 0x0A000011u;
        key.DstIP[0] = 0x0A000022u;
        key.SrcPort = 41000u;
        key.DstPort = 27015u;

        for (m = 0u; m < 3u; ++m) {
            WdnpGameBubbleReplayInitConfig(&cfg[m], logic, logic);
            cfg[m].GameBubble.TechConformalOutboundMode = modes[m];
            cfg[m].GameBubble.TechConformalInboundMode = modes[m];
            cfg[m].GameBubble.EnablePredictiveTimer = TRUE;
            cfg[m].GameBubble.EnableOutbound = TRUE;
            cfg[m].GameBubble.EnableInbound = TRUE;
            cfg[m].GameBubble.EnableAdaptiveWindow = FALSE;
            cfg[m].GameBubble.IdleResetMs = 500u;
            cfg[m].GameBubble.OutboundIdleResetMs = 500u;
            cfg[m].GameBubble.InboundIdleResetMs = 500u;
            cfg[m].GameBubble.OutboundPreemptWindowUs = 6000u;
            cfg[m].GameBubble.InboundPreemptWindowUs = 6000u;
            cfg[m].GameBubble.OutboundAdaptiveWindowMinUs = 1000u;
            cfg[m].GameBubble.InboundAdaptiveWindowMinUs = 1000u;
            cfg[m].GameBubble.OutboundJitterWindowCeilingUs = 20000u;
            cfg[m].GameBubble.InboundJitterWindowCeilingUs = 20000u;
            cfg[m].GameBubble.EnableConfidenceLead = FALSE;
            cfg[m].GameBubble.EnableHighRttCompensation = FALSE;
            cfg[m].GameBubble.EnableOutboundTailErrorLead = FALSE;
            cfg[m].GameBubble.EnableInboundTailErrorLead = FALSE;

            gb[m] = (WDNP_GAMEBUBBLE *)HeapAlloc(
                GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gb[m]));
            if (!gb[m] || !WdnpGameBubbleInit(gb[m], &cfg[m])) {
                printf("FAIL N2 production init logic=%u mode=%u\n",
                    logic, modes[m]);
                goto cleanup;
            }
            initialized[m] = TRUE;
        }

        for (i = 0u; i < 80u; ++i) {
            UINT64 base = 1000000ULL + (UINT64)i * 16667ULL;
            for (dir = 0u; dir < 2u; ++dir) {
                UINT64 now_us = base + (dir ? 5000ULL : 0ULL);
                WdnpGameBubbleReplayNowUs = now_us;
                for (m = 0u; m < 3u; ++m) {
                    WdnpGameBubbleOnCapturePacket(gb[m], NULL, &key, &key,
                        (UINT8)dir, NULL, 0u, 100u, now_us, TRUE);
                    flow[m] = find_n2_runtime_flow(gb[m], &key);
                    if (!flow[m]) {
                        printf("FAIL N2 missing production Flow logic=%u mode=%u dir=%u packet=%u\n",
                            logic, modes[m], dir, i);
                        goto cleanup;
                    }
                }
                if (flow[0]->TxNextArrivalUs != flow[1]->TxNextArrivalUs ||
                    flow[0]->TxNextArrivalUs != flow[2]->TxNextArrivalUs ||
                    flow[0]->TxEligibleDeadlineUs != flow[1]->TxEligibleDeadlineUs ||
                    flow[0]->TxEligibleDeadlineUs != flow[2]->TxEligibleDeadlineUs ||
                    flow[0]->TxConfidencePct != flow[1]->TxConfidencePct ||
                    flow[0]->TxConfidencePct != flow[2]->TxConfidencePct ||
                    flow[0]->RxNextArrivalUs != flow[1]->RxNextArrivalUs ||
                    flow[0]->RxNextArrivalUs != flow[2]->RxNextArrivalUs ||
                    flow[0]->RxEligibleDeadlineUs != flow[1]->RxEligibleDeadlineUs ||
                    flow[0]->RxEligibleDeadlineUs != flow[2]->RxEligibleDeadlineUs ||
                    flow[0]->RxConfidencePct != flow[1]->RxConfidencePct ||
                    flow[0]->RxConfidencePct != flow[2]->RxConfidencePct) {
                    printf("FAIL N2 changed base forecast/deadline logic=%u dir=%u packet=%u\n",
                        logic, dir, i);
                    goto cleanup;
                }
                if (flow[0]->TxEffectiveWindowUs != flow[1]->TxEffectiveWindowUs ||
                    flow[0]->RxEffectiveWindowUs != flow[1]->RxEffectiveWindowUs) {
                    printf("FAIL N2 Shadow changed EffectiveWindow logic=%u dir=%u packet=%u\n",
                        logic, dir, i);
                    goto cleanup;
                }
            }
        }

        if (flow[0]->Tech.TxConformal.Samples != 0u ||
            flow[0]->Tech.RxConformal.Samples != 0u ||
            flow[0]->Tech.TxConformal.Mode != 0u ||
            flow[0]->Tech.RxConformal.Mode != 0u ||
            flow[0]->Tech.TxConformal.Alpha != 0.0 ||
            flow[0]->Tech.RxConformal.Alpha != 0.0) {
            printf("FAIL N2 Off mutated State logic=%u\n", logic);
            goto cleanup;
        }
        if (flow[1]->Tech.TxConformal.Samples < WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES ||
            flow[1]->Tech.RxConformal.Samples < WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES ||
            flow[2]->Tech.TxConformal.Samples < WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES ||
            flow[2]->Tech.RxConformal.Samples < WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES) {
            printf("FAIL N2 production capture did not score enough prior forecasts logic=%u samples=%u/%u\n",
                logic, flow[1]->Tech.TxConformal.Samples,
                flow[2]->Tech.TxConformal.Samples);
            goto cleanup;
        }
        if (flow[2]->TxEffectiveWindowUs != flow[2]->Tech.TxConformal.WidthUs ||
            flow[2]->RxEffectiveWindowUs != flow[2]->Tech.RxConformal.WidthUs ||
            flow[2]->TxEffectiveWindowUs == flow[0]->TxEffectiveWindowUs ||
            flow[2]->RxEffectiveWindowUs == flow[0]->RxEffectiveWindowUs) {
            printf("FAIL N2 Active did not apply trained directional Window logic=%u TX=%u/%llu RX=%u/%llu\n",
                logic, flow[2]->TxEffectiveWindowUs,
                (unsigned long long)flow[2]->Tech.TxConformal.WidthUs,
                flow[2]->RxEffectiveWindowUs,
                (unsigned long long)flow[2]->Tech.RxConformal.WidthUs);
            goto cleanup;
        }
        /* A long idle interval must not become a conformal residual. The
         * normal direction reset may clear the ring, but Observe must never
         * stamp the idle packet as a scored forecast. */
        for (dir = 0u; dir < 2u; ++dir) {
            UINT64 idle_now = 6000000ULL + (dir ? 5000ULL : 0ULL);
            WdnpGameBubbleReplayNowUs = idle_now;
            for (m = 0u; m < 3u; ++m) {
                WdnpGameBubbleOnCapturePacket(gb[m], NULL, &key, &key,
                    (UINT8)dir, NULL, 0u, 100u, idle_now, TRUE);
                flow[m] = find_n2_runtime_flow(gb[m], &key);
                if (!flow[m] ||
                    (dir == 0u ?
                        flow[m]->Tech.TxConformal.LastObservedAtUs == idle_now :
                        flow[m]->Tech.RxConformal.LastObservedAtUs == idle_now)) {
                    printf("FAIL N2 scored an idle gap logic=%u mode=%u dir=%u\n",
                        logic, modes[m], dir);
                    goto cleanup;
                }
            }
        }
        printf("PASS N2 production Capture/Schedule isolation logic=%u samples TX=%u RX=%u active_window TX=%u RX=%u idle-gap excluded\n",
            logic, flow[2]->Tech.TxConformal.Samples,
            flow[2]->Tech.RxConformal.Samples,
            flow[2]->TxEffectiveWindowUs, flow[2]->RxEffectiveWindowUs);
        ok = TRUE;

cleanup:
        for (m = 0u; m < 3u; ++m) {
            if (initialized[m]) WdnpGameBubbleDestroy(gb[m]);
            if (gb[m]) HeapFree(GetProcessHeap(), 0, gb[m]);
        }
        if (!ok) return 0;
    }
    puts("PASS N2 production Capture/Schedule: Off/Shadow isolation and Active Window across Logic 0/1/2/3, TX/RX");
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--self-test-idle-gap-error-guard") == 0)
        return run_idle_gap_error_guard_test() ? 0 : 1;
    if (argc == 2 && strcmp(argv[1], "--self-test-tick-anchor-shift") == 0)
        return run_tick_anchor_deadline_shift_test() ? 0 : 1;
    if (argc == 2 && strcmp(argv[1], "--self-test-eviction-deadline-cache") == 0)
        return run_eviction_deadline_cache_test() ? 0 : 1;
    if (!run_n3_spin_poll_contract_test()) return 1;
    if (!run_n2_capture_runtime_isolation_test()) return 1;
    const char *config_path = NULL;
    const char *output_path = NULL;
    const char *timing_path = NULL;
    const char *trace_paths[32];
    UINT32 trace_count = 0u, i;
    UINT32 spin_mode_override = 0xFFFFFFFFu;
    BOOL disable_l3_sigma = FALSE;
    int logic_in = -1, logic_out = -1;
    FILE *csv = NULL, *timings = NULL;
    BOOL ok = TRUE;

    for (i = 1u; i < (UINT32)argc; ++i) {
        if (strcmp(argv[i], "--config") == 0 && i + 1u < (UINT32)argc)
            config_path = argv[++i];
        else if (strcmp(argv[i], "--trace") == 0 && i + 1u < (UINT32)argc) {
            if (trace_count >= (UINT32)(sizeof(trace_paths) / sizeof(trace_paths[0]))) {
                fprintf(stderr, "FAIL: more than 32 trace sessions supplied\n");
                return 2;
            }
            trace_paths[trace_count++] = argv[++i];
        } else if (strcmp(argv[i], "--logic-in") == 0 && i + 1u < (UINT32)argc)
            logic_in = atoi(argv[++i]);
        else if (strcmp(argv[i], "--logic-out") == 0 && i + 1u < (UINT32)argc)
            logic_out = atoi(argv[++i]);
        else if (strcmp(argv[i], "--spin-mode") == 0 && i + 1u < (UINT32)argc) {
            int parsed_spin_mode = atoi(argv[++i]);
            if (parsed_spin_mode < 0 || parsed_spin_mode > 2) {
                fprintf(stderr, "FAIL: Spin mode override must be in 0..2\n");
                return 2;
            }
            spin_mode_override = (UINT32)parsed_spin_mode;
        } else if (strcmp(argv[i], "--disable-l3-sigma") == 0) {
            disable_l3_sigma = TRUE;
        }
        else if (strcmp(argv[i], "--output") == 0 && i + 1u < (UINT32)argc)
            output_path = argv[++i];
        else if (strcmp(argv[i], "--timings") == 0 && i + 1u < (UINT32)argc)
            timing_path = argv[++i];
        else {
            fprintf(stderr, "Usage: gamebubble_replay_all.exe --config file --trace a.gbtr --trace b.gbtr --output out.csv --timings time.csv [--logic-in 0..3] [--logic-out 0..3] [--spin-mode 0..2] [--disable-l3-sigma]\n");
            return 2;
        }
    }
    if (!config_path || !output_path || !timing_path || trace_count < 2u ||
        (logic_in < -1 || logic_in > 3) || (logic_out < -1 || logic_out > 3)) {
        fprintf(stderr, "FAIL: config/output/timings and at least two independent GBTR sessions are required\n");
        return 2;
    }

    csv = fopen(output_path, "wb");
    timings = fopen(timing_path, "wb");
    if (!csv || !timings) {
        fprintf(stderr, "FAIL: cannot open replay output files\n");
        if (csv) fclose(csv);
        if (timings) fclose(timings);
        return 2;
    }
    if (fprintf(csv,
        "session,flow,dir,logic,pos_in_burst,timestamp_us,actual_interval_us,next_arrival_us,eligible_deadline_us,window_us\n") < 0 ||
        fprintf(timings, "session,flow,dir,logic,process_us,spin_mode,previous_forecast,prearrival_coverage_us\n") < 0)
        ok = FALSE;

    for (i = 0u; ok && i < trace_count; ++i) {
        WDNP_CONFIG cfg_defaults;
        UINT32 use_in, use_out;
        WdnpGameBubbleReplayInitConfig(&cfg_defaults, 0u, 0u);
        load_config_values(&cfg_defaults, config_path);
        use_in = logic_in >= 0 ? (UINT32)logic_in :
                 cfg_defaults.GameBubble.InboundUseResetBasedModelLogic;
        use_out = logic_out >= 0 ? (UINT32)logic_out :
                  cfg_defaults.GameBubble.OutboundUseResetBasedModelLogic;
        if (use_in > 3u || use_out > 3u) {
            fprintf(stderr, "FAIL: Logic selector must be in 0..3\n");
            ok = FALSE;
            break;
        }
        if (!replay_session(trace_paths[i], i + 1u, use_in, use_out,
                            spin_mode_override, disable_l3_sigma,
                            config_path, csv, timings))
            ok = FALSE;
    }

    if (fclose(csv) != 0) ok = FALSE;
    if (fclose(timings) != 0) ok = FALSE;
    if (!ok) return 1;
    printf("PASS: production GBTR replay sessions=%u CSV=%s\n", trace_count, output_path);
    return 0;
}
