#ifndef __WINDIVERT_NP_GAMEBUBBLE_H
#define __WINDIVERT_NP_GAMEBUBBLE_H

#include "windivert_np.h"
#include "windivert_np_config.h"
#include "windivert_np_gamebubble_math.h"
#include "windivert_np_tcp_rtt.h"
#include "windivert_np_gamebubble_memory.h"
#include "windivert_np_gamebubble_tech.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_GB_BUCKETS     512u
#define WDNP_GB_PROBE_LIMIT 16u

typedef enum {
    WDNP_GB_SPIN_OFF = 0,
    WDNP_GB_SPIN_CONSERVATIVE = 1, /* Reserved: disabled until Task 1.4. */
    WDNP_GB_SPIN_FULL = 2
} WDNP_GB_SPIN_MODE;

typedef struct WDNP_CORE WDNP_CORE;
typedef struct _WDNP_GB_TRACE WDNP_GB_TRACE;

#define NPGB_L2_LEGACY_STATE_FIELDS(X) \
    X(UINT64, TxLastArrivalUs) \
    X(UINT64, TxNextArrivalUs) \
    X(UINT64, RxLastArrivalUs) \
    X(UINT64, RxNextArrivalUs) \
    X(UINT64, TxLastIntervalUs) \
    X(UINT64, TxIntervalObservedAtUs) \
    X(UINT32, TxBurstCount) \
    X(UINT32, RxBurstCount) \
    X(UINT32, TxSamples) \
    X(UINT32, RxSamples) \
    X(UINT32, TxFastSamples) \
    X(UINT32, RxFastSamples) \
    X(UINT32, TxShiftUpCount) \
    X(UINT32, TxShiftDownCount) \
    X(UINT32, RxShiftUpCount) \
    X(UINT32, RxShiftDownCount) \
    X(UINT32, TxHoltErrSamples) \
    X(UINT32, RxHoltErrSamples) \
    X(UINT32, TxFastErrSamples) \
    X(UINT32, RxFastErrSamples) \
    X(UINT32, TxHoltCalSamples) \
    X(UINT32, RxHoltCalSamples) \
    X(UINT32, TxFastCalSamples) \
    X(UINT32, RxFastCalSamples) \
    X(UINT32, TxEnsembleCalSamples) \
    X(UINT32, RxEnsembleCalSamples) \
    X(UINT32, TxLongSamples) \
    X(UINT32, RxLongSamples) \
    X(UINT32, TxLongErrSamples) \
    X(UINT32, RxLongErrSamples) \
    X(UINT32, TxBayesHoltHits) \
    X(UINT32, TxBayesHoltTrials) \
    X(UINT32, TxBayesFastHits) \
    X(UINT32, TxBayesFastTrials) \
    X(UINT32, TxBayesLongHits) \
    X(UINT32, TxBayesLongTrials) \
    X(UINT32, TxBayesPllHits) \
    X(UINT32, TxBayesPllTrials) \
    X(UINT32, RxBayesHoltHits) \
    X(UINT32, RxBayesHoltTrials) \
    X(UINT32, RxBayesFastHits) \
    X(UINT32, RxBayesFastTrials) \
    X(UINT32, RxBayesLongHits) \
    X(UINT32, RxBayesLongTrials) \
    X(UINT32, RxBayesPllHits) \
    X(UINT32, RxBayesPllTrials) \
    X(UINT32, TxPllSamples) \
    X(UINT32, RxPllSamples) \
    X(UINT32, TxPllErrSamples) \
    X(UINT32, RxPllErrSamples) \
    X(UINT32, TxAr2Samples) \
    X(UINT32, RxAr2Samples) \
    X(UINT32, TxAr2ErrorSamples) \
    X(UINT32, RxAr2ErrorSamples) \
    X(UINT32, TxChallengerStreak) \
    X(UINT32, RxChallengerStreak) \
    X(UINT32, LagPatternPairCount) \
    X(UINT32, LagPatternErrorSamples) \
    X(double, TxLevelUs) \
    X(double, TxTrendUs) \
    X(double, TxVarUs) \
    X(double, TxPredErrEwmaUs) \
    X(double, RxLevelUs) \
    X(double, RxTrendUs) \
    X(double, RxVarUs) \
    X(double, RxPredErrEwmaUs) \
    X(double, TxFastLevelUs) \
    X(double, RxFastLevelUs) \
    X(double, TxHoltPredIntervalUs) \
    X(double, RxHoltPredIntervalUs) \
    X(double, TxFastPredIntervalUs) \
    X(double, RxFastPredIntervalUs) \
    X(double, TxEnsemblePredIntervalUs) \
    X(double, RxEnsemblePredIntervalUs) \
    X(double, TxHoltPredErrEwmaUs) \
    X(double, RxHoltPredErrEwmaUs) \
    X(double, TxFastPredErrEwmaUs) \
    X(double, RxFastPredErrEwmaUs) \
    X(double, TxHoltCalHitRatePct) \
    X(double, RxHoltCalHitRatePct) \
    X(double, TxFastCalHitRatePct) \
    X(double, RxFastCalHitRatePct) \
    X(double, TxEnsembleCalHitRatePct) \
    X(double, RxEnsembleCalHitRatePct) \
    X(double, TxLongLevelUs) \
    X(double, RxLongLevelUs) \
    X(double, TxLongPredIntervalUs) \
    X(double, RxLongPredIntervalUs) \
    X(double, TxLongPredErrEwmaUs) \
    X(double, RxLongPredErrEwmaUs) \
    X(double, TxPllPeriodUs) \
    X(double, RxPllPeriodUs) \
    X(double, TxPllPredIntervalUs) \
    X(double, RxPllPredIntervalUs) \
    X(double, TxPllPredErrEwmaUs) \
    X(double, RxPllPredErrEwmaUs) \
    X(double, TxAr2Prev1Us) \
    X(double, TxAr2Prev2Us) \
    X(double, RxAr2Prev1Us) \
    X(double, RxAr2Prev2Us) \
    X(double, TxAr2XX11) \
    X(double, TxAr2XX22) \
    X(double, TxAr2XX12) \
    X(double, TxAr2XY1) \
    X(double, TxAr2XY2) \
    X(double, RxAr2XX11) \
    X(double, RxAr2XX22) \
    X(double, RxAr2XX12) \
    X(double, RxAr2XY1) \
    X(double, RxAr2XY2) \
    X(double, TxAr2PredIntervalUs) \
    X(double, RxAr2PredIntervalUs) \
    X(double, TxAr2PredErrorEwmaUs) \
    X(double, RxAr2PredErrorEwmaUs) \
    X(double, LagPatternXMean) \
    X(double, LagPatternYMean) \
    X(double, LagPatternX2Mean) \
    X(double, LagPatternY2Mean) \
    X(double, LagPatternXYMean) \
    X(double, LagPatternPredIntervalUs) \
    X(double, LagPatternPredErrorEwmaUs) \
    X(UINT64, TxPllNextArrivalUs) \
    X(UINT64, RxPllNextArrivalUs) \
    X(UINT8, TxRobustHistoryCount) \
    X(UINT8, TxRobustHistoryNext) \
    X(UINT8, RxRobustHistoryCount) \
    X(UINT8, RxRobustHistoryNext) \
    X(UINT8, TxSelectedModel) \
    X(UINT8, RxSelectedModel) \
    X(UINT8, TxChallengerModel) \
    X(UINT8, RxChallengerModel) 

typedef struct {
#define NPGB_L2_DECLARE_FIELD(type, name) type name;
    NPGB_L2_LEGACY_STATE_FIELDS(NPGB_L2_DECLARE_FIELD)
#undef NPGB_L2_DECLARE_FIELD
    UINT32 TxRobustHistoryUs[18];
    UINT32 RxRobustHistoryUs[18];
} WDNP_GB_L2_LEGACY_STATE;

typedef struct {
    double HoltLevelUs, HoltTrendUs, HoltVarianceUs;
    double FastLevelUs;
    double HoltPredictionUs, FastPredictionUs;
    double HoltErrorEwmaUs, FastErrorEwmaUs;
    UINT32 HoltSamples, FastSamples, HoltErrorSamples, FastErrorSamples;
    UINT32 RobustHistoryUs[18];
    UINT8 RobustHistoryCount, RobustHistoryNext;
} WDNP_GB_L2_MAD_STATE;

typedef struct {
    WDNP_FLOW_KEY Key;
    BOOL          InUse;

    /* Conservative passive TCP RTT correlation. One outstanding segment per
     * direction is tracked; overlapping sends/retransmits invalidate it. */
    WDNP_TCP_RTT_PENDING TcpRttPending[2];

    /* Holt double-EWMA per direction */
    double        TxLevelUs,  TxTrendUs,  TxVarUs;
    double        RxLevelUs,  RxTrendUs,  RxVarUs;
    UINT64        TxLastArrivalUs, TxNextArrivalUs;
    UINT64        RxLastArrivalUs, RxNextArrivalUs;
    UINT64        TxEligibleDeadlineUs, RxEligibleDeadlineUs;
    UINT32        TxConfidencePct, RxConfidencePct;
    UINT32        TxSamples, TxPredErrors;
    UINT32        RxSamples, RxPredErrors;
    UINT64        TxPredErrSumUs, RxPredErrSumUs;
    BOOL          TxArmed, RxArmed;

    /* ★ NEW — per-flow hit/miss (both directions) */
    UINT64        TxArmedHits, TxArmedMisses;
    UINT64        RxArmedHits, RxArmedMisses;

    /* Direction-isolated burst tracking. Legacy fields are retained. */
    UINT32        TxBurstCount;
    UINT32        RxBurstCount;
    UINT32        BurstCount;        /* legacy/reserved; not used */
    UINT64        LastIntervalUs;    /* legacy/reserved; not used */
    double        TxPredErrEwmaUs;
    double        RxPredErrEwmaUs;
    double        TxPredErrContributionUs, RxPredErrContributionUs;
    BOOL          TxPredErrContributionActive, RxPredErrContributionActive;

    /* ★ Phase 3 — effective window, lag, burst-to-burst */
    UINT32        TxEffectiveWindowUs;
    UINT32        RxEffectiveWindowUs;
    double        LagEwmaUs;
    UINT32        LagSamples;
    /* Reserved legacy telemetry fields: no current producer/consumer.
     * Retained to avoid changing the flow-state layout in this fix. */
    double        TxBurstToBurstUs;
    double        RxBurstToBurstUs;
    UINT32        TxBurstToBurstSamples;
    UINT32        RxBurstToBurstSamples;
    UINT64        TxLastBurstEndUs;
    UINT64        RxLastBurstEndUs;

    UINT64        LastSeenMs;

    /* Shared Pattern Memory state; isolated from all predictor model state. */
    WDNP_GB_MEMORY_FLOW PatternMemory[2]; /* [0]=OUT, [1]=IN */

    /* Additive adaptive ensemble: independent Holt and fast-EWMA forecasts. */
    double        TxFastLevelUs, RxFastLevelUs;
    double        TxHoltPredIntervalUs, RxHoltPredIntervalUs;
    double        TxFastPredIntervalUs, RxFastPredIntervalUs;
    double        TxHoltPredErrEwmaUs, RxHoltPredErrEwmaUs;
    double        TxFastPredErrEwmaUs, RxFastPredErrEwmaUs;
    UINT32        TxFastSamples, RxFastSamples;
    /* Consecutive post-change-point predictions that have re-entered tolerance. */
    UINT32        TxRecoverySamples, RxRecoverySamples;
    UINT8         TxSelectedModel, RxSelectedModel;
    UINT8         TxChallengerModel, RxChallengerModel;
    UINT32        TxChallengerStreak, RxChallengerStreak;
    /* Per-flow TX/RX inter-arrival correlation model (RX predictor input). */
    UINT64        TxLastIntervalUs, RxLastIntervalUs, TxIntervalObservedAtUs;
    UINT32        LagPatternPairCount, LagPatternErrorSamples;
    double        LagPatternXMean, LagPatternYMean;
    double        LagPatternX2Mean, LagPatternY2Mean, LagPatternXYMean;
    double        LagPatternPredIntervalUs, LagPatternPredErrorEwmaUs;
    /* Per-direction AR(2) least-squares state with exponential forgetting. */
    double        TxAr2Prev1Us, TxAr2Prev2Us, RxAr2Prev1Us, RxAr2Prev2Us;
    double        TxAr2XX11, TxAr2XX22, TxAr2XX12, TxAr2XY1, TxAr2XY2;
    double        RxAr2XX11, RxAr2XX22, RxAr2XX12, RxAr2XY1, RxAr2XY2;
    double        TxAr2PredIntervalUs, RxAr2PredIntervalUs;
    double        TxAr2PredErrorEwmaUs, RxAr2PredErrorEwmaUs;
    UINT32        TxAr2Samples, RxAr2Samples;
    UINT32        TxAr2ErrorSamples, RxAr2ErrorSamples;
    BOOL          TxRecoveryActive, RxRecoveryActive;
    UINT32        TxHoltErrSamples, RxHoltErrSamples;
    UINT32        TxFastErrSamples, RxFastErrSamples;

    /* Directional sustained-change counters for regime-shift detection. */
    UINT32        TxShiftUpCount, TxShiftDownCount;
    UINT32        RxShiftUpCount, RxShiftDownCount;

    /* Per-model, per-direction empirical calibration (EWMA hit rate). */
    double        TxHoltCalHitRatePct, RxHoltCalHitRatePct;
    double        TxFastCalHitRatePct, RxFastCalHitRatePct;
    double        TxEnsembleCalHitRatePct, RxEnsembleCalHitRatePct;
    UINT32        TxHoltCalSamples, RxHoltCalSamples;
    UINT32        TxFastCalSamples, RxFastCalSamples;
    UINT32        TxEnsembleCalSamples, RxEnsembleCalSamples;
    double        TxEnsemblePredIntervalUs, RxEnsemblePredIntervalUs;

    /* Opt-in robust interval history; fixed-size, per direction, no heap. */
    UINT32        TxRobustHistoryUs[18], RxRobustHistoryUs[18];
    UINT8         TxRobustHistoryCount, TxRobustHistoryNext;
    UINT8         RxRobustHistoryCount, RxRobustHistoryNext;

    /* Optional slow-timescale EWMA model, isolated per direction. */
    double        TxLongLevelUs, RxLongLevelUs;
    double        TxLongPredIntervalUs, RxLongPredIntervalUs;
    double        TxLongPredErrEwmaUs, RxLongPredErrEwmaUs;
    UINT32        TxLongSamples, RxLongSamples;
    UINT32        TxLongErrSamples, RxLongErrSamples;

    /* Optional absolute-time PLL predictor; independent per direction. */
    double        TxPllPeriodUs, RxPllPeriodUs;
    double        TxPllPredIntervalUs, RxPllPredIntervalUs;
    double        TxPllPredErrEwmaUs, RxPllPredErrEwmaUs;
    UINT64        TxPllNextArrivalUs, RxPllNextArrivalUs;
    UINT32        TxPllSamples, RxPllSamples;
    UINT32        TxPllErrSamples, RxPllErrSamples;

    /* Logic 3: bounded per-direction online expert learning state.
     * Expert order: Holt, Fast, Long, PLL, AR2, L3 modular-cadence, incumbent ensemble. */
    double        TxL3ForecastUs[7], RxL3ForecastUs[7];
    double        TxL3ErrorEwmaUs[7], RxL3ErrorEwmaUs[7];
    UINT32        TxL3ExpertSamples[7], RxL3ExpertSamples[7];
    double        TxL3RegimeErrorEwmaUs[4][7], RxL3RegimeErrorEwmaUs[4][7];
    UINT32        TxL3RegimeExpertSamples[4][7], RxL3RegimeExpertSamples[4][7];
    double        TxL3QuantileOffsetUs, RxL3QuantileOffsetUs;
    double        TxL3LastBaseForecastUs, RxL3LastBaseForecastUs;
    /* Incumbent interval is retained separately for legacy confidence scoring. */
    double        TxL3LastIncumbentForecastUs, RxL3LastIncumbentForecastUs;
    double        TxL3LastFinalForecastUs, RxL3LastFinalForecastUs;
    double        TxL3ShadowLossEwmaUs, RxL3ShadowLossEwmaUs;
    double        TxL3IncumbentLossEwmaUs, RxL3IncumbentLossEwmaUs;
    UINT32        TxL3ShadowLossSamples, RxL3ShadowLossSamples;
    UINT32        TxL3IncumbentLossSamples, RxL3IncumbentLossSamples;
    /* Per-regime paired losses keep the promotion gate in the same context as its safety counters. */
    double        TxL3RegimeShadowLossEwmaUs[4], RxL3RegimeShadowLossEwmaUs[4];
    double        TxL3RegimeIncumbentLossEwmaUs[4], RxL3RegimeIncumbentLossEwmaUs[4];
    UINT32        TxL3RegimeShadowLossSamples[4], RxL3RegimeShadowLossSamples[4];
    UINT32        TxL3RegimeIncumbentLossSamples[4], RxL3RegimeIncumbentLossSamples[4];
    /* Per-regime paired d = |incumbent error| - |shadow error| moments. */
    double        TxL3RegimePairedDiffMeanUs[4], RxL3RegimePairedDiffMeanUs[4];
    double        TxL3RegimePairedDiffM2Us2[4], RxL3RegimePairedDiffM2Us2[4];
    UINT32        TxL3RegimePairedDiffSamples[4], RxL3RegimePairedDiffSamples[4];
    /* Promotion/fallback is isolated per regime; a win in one regime must
     * never authorize publication in another regime. */
    BOOL          TxL3RegimeUsingIncumbent[4], RxL3RegimeUsingIncumbent[4];
    UINT32        TxL3RegimeBetterStreak[4], RxL3RegimeBetterStreak[4];
    UINT32        TxL3RegimeWorseStreak[4], RxL3RegimeWorseStreak[4];
    /* Current-regime mirrors retained for existing diagnostics/layout users. */
    BOOL          TxL3UsingIncumbent, RxL3UsingIncumbent;
    UINT32        TxL3BetterStreak, RxL3BetterStreak;
    UINT32        TxL3WorseStreak, RxL3WorseStreak;
    UINT64        TxL3ShadowBetterPackets, RxL3ShadowBetterPackets;
    UINT64        TxL3ShadowWorsePackets, RxL3ShadowWorsePackets;
    UINT64        TxL3RegimeShadowBetterPackets[4], RxL3RegimeShadowBetterPackets[4];
    UINT64        TxL3RegimeShadowWorsePackets[4], RxL3RegimeShadowWorsePackets[4];
    double        TxL3FinalEarlyMissRateEwma, RxL3FinalEarlyMissRateEwma;
    double        TxL3FinalLateMissRateEwma, RxL3FinalLateMissRateEwma;
    UINT32        TxL3FinalMissSamples, RxL3FinalMissSamples;
    UINT32        TxL3QuantileSamples, RxL3QuantileSamples;
    UINT8         TxL3Regime, RxL3Regime;
    UINT8         TxL3PendingRegime, RxL3PendingRegime;
    UINT32        TxL3RegimeStreak, RxL3RegimeStreak;
    /* L3-only online residual AR(1) learner; isolated per direction. */
    /* Residual autocorrelation is regime-local, matching the forecast loss
     * and promotion evidence used to publish each regime's shadow. */
    double        TxL3RegimeResidualPreviousUs[4], RxL3RegimeResidualPreviousUs[4];
    double        TxL3RegimeResidualCovariance[4], RxL3RegimeResidualCovariance[4];
    double        TxL3RegimeResidualVariance[4], RxL3RegimeResidualVariance[4];
    UINT32        TxL3RegimeResidualSamples[4], RxL3RegimeResidualSamples[4];
    /* Legacy aggregate mirrors; not used as predictor inputs. */
    double        TxL3ResidualPreviousUs, RxL3ResidualPreviousUs;
    double        TxL3ResidualCovariance, RxL3ResidualCovariance;
    double        TxL3ResidualVariance, RxL3ResidualVariance;
    UINT32        TxL3ResidualSamples, RxL3ResidualSamples;
    WDNP_GB_L3_CYCLE_STATE TxL3Cycle[4], RxL3Cycle[4];
    WDNP_GB_L3_CYCLE_STATE TxL3CycleGlobal, RxL3CycleGlobal;
    double        TxL3RegimeMeanUs[4], RxL3RegimeMeanUs[4];
    UINT32        TxL3RegimeMeanSamples[4], RxL3RegimeMeanSamples[4];
    double        TxL3RegimeShadowEarly[4], RxL3RegimeShadowEarly[4];
    double        TxL3RegimeShadowLate[4], RxL3RegimeShadowLate[4];
    double        TxL3RegimeIncumbentEarly[4], RxL3RegimeIncumbentEarly[4];
    double        TxL3RegimeIncumbentLate[4], RxL3RegimeIncumbentLate[4];
    UINT32        TxL3RegimeSafetySamples[4], RxL3RegimeSafetySamples[4];
    UINT32        TxL3RegimeTransitions[4][4], RxL3RegimeTransitions[4][4];
    UINT32        TxL3RegimeTransitions2[4][4][4], RxL3RegimeTransitions2[4][4][4];
    UINT32        TxL3DurationTransitions[4][5][4], RxL3DurationTransitions[4][5][4];
    UINT32        TxL3RegimeAge, RxL3RegimeAge;
    UINT8         TxL3HasRegimeSwitch, RxL3HasRegimeSwitch;
    UINT8         TxL3WarmStartPending, RxL3WarmStartPending;
    UINT8         TxL3PreviousRegime, RxL3PreviousRegime;

    /* Optional Bayesian hit/trial counters, isolated by model and direction. */
    UINT32        TxBayesHoltHits, TxBayesHoltTrials;
    UINT32        TxBayesFastHits, TxBayesFastTrials;
    UINT32        TxBayesLongHits, TxBayesLongTrials;
    UINT32        TxBayesPllHits, TxBayesPllTrials;
    UINT32        RxBayesHoltHits, RxBayesHoltTrials;
    UINT32        RxBayesFastHits, RxBayesFastTrials;
    UINT32        RxBayesLongHits, RxBayesLongTrials;
    UINT32        RxBayesPllHits, RxBayesPllTrials;
    /* Predictor-only Logic 0 shadow; excludes scheduling and aggregate telemetry. */
    WDNP_GB_L2_LEGACY_STATE L2LegacyShadow;
    WDNP_GB_L2_MAD_STATE TxL2Mad, RxL2Mad;
    WDNP_GB_L3_CYCLE_STATE TxL2Cycle, RxL2Cycle;
    double TxL2CyclePredIntervalUs, RxL2CyclePredIntervalUs;
    double TxL2BayesPredIntervalUs, RxL2BayesPredIntervalUs;
    double TxL2BestOfPredIntervalUs, RxL2BestOfPredIntervalUs;
    double TxL2AdaptivePredIntervalUs, RxL2AdaptivePredIntervalUs;
    double TxL2QuantileOffsetUs, RxL2QuantileOffsetUs;
    double TxL2LastBaseForecastUs, RxL2LastBaseForecastUs;
    double TxL2LastFinalForecastUs, RxL2LastFinalForecastUs;
    double TxL2EarlyMissRateEwma, RxL2EarlyMissRateEwma;
    double TxL2LateMissRateEwma, RxL2LateMissRateEwma;
    UINT32 TxL2QuantileSamples, RxL2QuantileSamples;
    UINT32 TxL2MissSamples, RxL2MissSamples;
    double TxL2ResidualMeanUs, RxL2ResidualMeanUs;
    double TxL2ResidualM2Us2, RxL2ResidualM2Us2;
    double TxL2ResidualVarianceUs2, RxL2ResidualVarianceUs2;
    double TxL2IntervalMeanUs, RxL2IntervalMeanUs;
    double TxL2ResidualPendingForecastUs, RxL2ResidualPendingForecastUs;
    UINT32 TxL2ResidualSamples, RxL2ResidualSamples;
    UINT32 TxL2IntervalSamples, RxL2IntervalSamples;
    /* Logic 2 unrestricted union: independent prequential loss by regime. */
    double TxL2ExpertForecastUs[WDNP_GB_L2_EXPERT_COUNT], RxL2ExpertForecastUs[WDNP_GB_L2_EXPERT_COUNT];
    double TxL2ExpertErrorEwmaUs[WDNP_GB_L2_EXPERT_COUNT], RxL2ExpertErrorEwmaUs[WDNP_GB_L2_EXPERT_COUNT];
    UINT32 TxL2ExpertSamples[WDNP_GB_L2_EXPERT_COUNT], RxL2ExpertSamples[WDNP_GB_L2_EXPERT_COUNT];
    double TxL2RegimeErrorEwmaUs[4][WDNP_GB_L2_EXPERT_COUNT], RxL2RegimeErrorEwmaUs[4][WDNP_GB_L2_EXPERT_COUNT];
    UINT32 TxL2RegimeExpertSamples[4][WDNP_GB_L2_EXPERT_COUNT], RxL2RegimeExpertSamples[4][WDNP_GB_L2_EXPERT_COUNT];
    UINT8 TxL2Regime, RxL2Regime, TxL2PendingRegime, RxL2PendingRegime;
    UINT32 TxL2RegimeStreak, RxL2RegimeStreak;
    double TxL2LegacyForecastUs, RxL2LegacyForecastUs;
    /* Logic 2-only signed-bias calibration; forecast is scored prequentially. */
    double TxL2BiasMeanUs[4], RxL2BiasMeanUs[4];
    UINT32 TxL2BiasSamples[4], RxL2BiasSamples[4];
    double TxL2BiasPendingForecastUs, RxL2BiasPendingForecastUs;
    UINT8 TxL2BiasPendingRegime, RxL2BiasPendingRegime;
    /* L2-only idle cadence and post-gap Holt state (TX/RX independent). */
    double TxL2IdleCadenceMeanUs, RxL2IdleCadenceMeanUs;
    UINT32 TxL2IdleCadenceSamples, RxL2IdleCadenceSamples;
    UINT32 TxL2IdleFastAdaptRemaining, RxL2IdleFastAdaptRemaining;
    UINT32 TxL2IdleWarmStartUsed, RxL2IdleWarmStartUsed;
    UINT32 TxL2IdleFastAdaptUsed, RxL2IdleFastAdaptUsed;
    double TxL2GapMeanUs, RxL2GapMeanUs;
    UINT32 TxL2GapSamples, RxL2GapSamples;
    double TxL2PostGapHoltLevelUs, RxL2PostGapHoltLevelUs;
    double TxL2PostGapHoltTrendUs, RxL2PostGapHoltTrendUs;
    double TxL2PostGapHoltVarianceUs2, RxL2PostGapHoltVarianceUs2;
    double TxL2PostGapHoltPredictionUs, RxL2PostGapHoltPredictionUs;
    UINT32 TxL2PostGapHoltSamples, RxL2PostGapHoltSamples;
    UINT32 TxL2PostGapHoltAge, RxL2PostGapHoltAge;
    UINT8 TxL2PostGapPending, RxL2PostGapPending;
    UINT8 TxL2PostGapActive, RxL2PostGapActive;
    /* N1: fixed-size absolute-arrival grid regression, per direction. */
    UINT64 TxL2GridArrivalUs[16], RxL2GridArrivalUs[16];
    UINT32 TxL2GridCount, RxL2GridCount;
    double TxL2GridPredictionUs, RxL2GridPredictionUs;
    /* N2: online packet-length clusters, per-bucket cadence, and transitions. */
    double TxL2LengthCenter[4], RxL2LengthCenter[4];
    double TxL2LengthIntervalMeanUs[4], RxL2LengthIntervalMeanUs[4];
    UINT32 TxL2LengthCenterSamples[4], RxL2LengthCenterSamples[4];
    UINT32 TxL2LengthIntervalSamples[4], RxL2LengthIntervalSamples[4];
    UINT32 TxL2LengthTransition[4][4], RxL2LengthTransition[4][4];
    UINT8 TxL2LengthLastBucket, RxL2LengthLastBucket;
    UINT8 TxL2LengthLastBucketValid, RxL2LengthLastBucketValid;
    double TxL2LengthPredictionUs, RxL2LengthPredictionUs;
    /* N3: independent online interval modes and mode transitions. */
    double TxL2ModeMeanUs[4], RxL2ModeMeanUs[4];
    UINT32 TxL2ModeSamples[4], RxL2ModeSamples[4];
    UINT32 TxL2ModeTransition[4][4], RxL2ModeTransition[4][4];
    UINT8 TxL2ModeLast, RxL2ModeLast;
    UINT8 TxL2ModeLastValid, RxL2ModeLastValid;
    double TxL2ModePredictionUs, RxL2ModePredictionUs;
    /* N4: TX prediction derived from RX's next-arrival grid plus learned lag. */
    double TxL2ReverseLagMeanUs, TxL2ReverseLagPredictionUs;
    UINT32 TxL2ReverseLagSamples;
    /* N5: distribution-free lower-tail residual ring; deadline-only output. */
    double TxL2EmpiricalResidualRing[4][32], RxL2EmpiricalResidualRing[4][32];
    UINT32 TxL2EmpiricalResidualCount[4], RxL2EmpiricalResidualCount[4];
    UINT32 TxL2EmpiricalResidualNext[4], RxL2EmpiricalResidualNext[4];
    double TxL2EmpiricalOffsetUs[4], RxL2EmpiricalOffsetUs[4];
    double TxL2EmpiricalPendingForecastUs, RxL2EmpiricalPendingForecastUs;
    UINT8 TxL2EmpiricalPendingRegime, RxL2EmpiricalPendingRegime;
    double TxL2RegimeResidualPreviousUs[4], RxL2RegimeResidualPreviousUs[4];
    double TxL2RegimeResidualCovariance[4], RxL2RegimeResidualCovariance[4];
    double TxL2RegimeResidualVariance[4], RxL2RegimeResidualVariance[4];
    UINT32 TxL2RegimeResidualSamples[4], RxL2RegimeResidualSamples[4];

    /* T9 additive experts; appended to preserve the complete legacy state prefix. */
    WDNP_GB_TECH_FLOW_STATE Tech;
} WDNP_GB_FLOW;

typedef struct _WDNP_GB_AB_COUNTERS {
    volatile LONG64 PacketsSeen;
    volatile LONG64 EligibleAtArrival;
    volatile LONG64 InsideSpinWindow;
    volatile LONG64 L3FallbackToIncumbent;
    double FinalForecastMaeEwmaUs;
    UINT64 FinalForecastMaeSamples;
} WDNP_GB_AB_COUNTERS;

typedef struct WDNP_GAMEBUBBLE {
    WDNP_CONFIG  *Cfg;
    WDNP_GB_TRACE *TrafficTrace; /* NULL unless explicit trace capture is enabled. */
    HANDLE TrainingThread; /* Periodic 10-minute trace rotation/training worker. */
    HANDLE TrainingStopEvent;
    WDNP_GB_MEMORY *PatternMemory; /* immutable validated trie; NULL means fail-closed. */
    /* Tracks runtime gate transitions so legacy aggregate counters can drop
     * old RX contributions once without disturbing TX history. */
    BOOL          InboundRuntimeEnabled;
    BOOL          OutboundRuntimeEnabled;
    WDNP_GB_FLOW  Flows[WDNP_GB_BUCKETS];
    UINT32        Count;
    /* Dense index of InUse slots; Tick/Stats visit only active flows. */
    UINT32        ActiveCount;
    UINT32        ActiveIndices[WDNP_GB_BUCKETS];
    double        TxPredErrContributionSumUs, RxPredErrContributionSumUs;
    UINT32        TxPredErrContributionCount, RxPredErrContributionCount;

    UINT32        CurrentTimerPeriod;
    UINT64        TimerHighSinceMs;

    double        PreArmJitterUs;
    double        PostArmJitterUs;

    volatile LONG64 TotalPktsTx;
    volatile LONG64 TotalPktsRx;
    /* Read-only A/B telemetry indexed [selector 1, selector 3]. */
    WDNP_GB_AB_COUNTERS TxAB[2], RxAB[2];
    /* Logic 2 owns independent counters and never consumes shared AB slots. */
    WDNP_GB_AB_COUNTERS TxL2AB, RxL2AB;
    volatile LONG64 TimerBoosts;
    volatile LONG64 TimerRestores;

    volatile LONG64 ArmedHits;
    volatile LONG64 ArmedMisses;
    volatile LONG64 TxArmedHits;
    volatile LONG64 TxArmedMisses;
    volatile LONG64 RxArmedHits;
    volatile LONG64 RxArmedMisses;

    /* Independent OUT/TX and IN/RX adaptive-window controllers.
     * AdaptiveWindowUs/LastAdaptiveAdjustMs remain legacy aggregate diagnostics. */
    UINT32        AdaptiveWindowUs;
    UINT64        LastAdaptiveAdjustMs;
    UINT32        TxAdaptiveWindowUs;
    UINT32        RxAdaptiveWindowUs;
    UINT64        TxLastAdaptiveAdjustMs;
    UINT64        RxLastAdaptiveAdjustMs;
    UINT64        TxLastAdaptiveHits;
    UINT64        TxLastAdaptiveMisses;
    UINT64        RxLastAdaptiveHits;
    UINT64        RxLastAdaptiveMisses;

    /* ★ NEW — earliest arrival cache (min of TX & RX deadlines).
     *      Read by fast-path spin query without lock. */
    UINT64        EarliestNextArrivalUs;
    UINT64        RxEarliestNextArrivalUs; /* S2C-only deadline for Relay */
    UINT32        EarliestFlowIdx; /* invalidates EarliestNextArrivalUs on LRU eviction */

    BOOL          ExecutionStateActive;
    BOOL          VirtuallyLocked;

    CRITICAL_SECTION Lock;

    /* ★ Phase 3 — lead EWMA + ping compensation state machine */
    double        RxLeadErrorEwmaUs;
    UINT32        RxLeadErrorEwmaSamples;
    double        RttBaselineEwmaUs;
    UINT32        RttBaselineSamples;
    BOOL          CompensationActive;
    UINT32        CompensationBadStreak;
    UINT32        CompensationGoodStreak;
    UINT64        LastCompUpdateMs;
    volatile LONG64 CompensationEnters;
    volatile LONG64 CompensationExits;
    UINT32        LastAggHitRatePct;
    UINT32        LastAggAvgPredErrUs;

    /* ★ Phase 3 — TX earliest deadline (for OUT-direction spin) */
    UINT64        TxEarliestNextArrivalUs;
    volatile LONG64 TxSpinEndUs, RxSpinEndUs;
    UINT32        TxEarliestFlowIdx, RxEarliestFlowIdx;
    volatile LONG64 TxDeadlinePublishCount, RxDeadlinePublishCount;
    /* Bounded per-direction recent absolute forecast-error windows. */
    UINT32 TxTailErrorUs[32], RxTailErrorUs[32];
    UINT32 TxTailErrorCount, RxTailErrorCount;
    UINT32 TxTailErrorNext, RxTailErrorNext;
    volatile LONG64 TxTailErrorP90Us, RxTailErrorP90Us;
    /* Passive per-direction episode histogram (<=50..>5000us). */
    volatile LONG64 TxSpinDiagEpisodes, RxSpinDiagEpisodes;
    volatile LONG TxAdaptiveSpinDurationUs, RxAdaptiveSpinDurationUs;
    volatile LONG64 TxSpinDiagBuckets[8], RxSpinDiagBuckets[8];

    /* Max RX prediction error among flows with an eligible RX deadline. */
    volatile LONG64 RxLeadErrorUs;
    double        RxLeadErrorExactUs;
    UINT32        RxLeadErrorFlowIdx;
    BOOL          RxLeadErrorCacheValid;

    /* Snapshot of cumulative counters used by interval-based adaptation. */
    UINT64        LastAdaptiveHits;
    UINT64        LastAdaptiveMisses;
    UINT64        LastAdjustTickMs; /* Tick feedback cadence timestamp */

    /* Sparse sampling cadence for validated transport RTT lookups. */
    volatile LONG RttProbeCounter;

    /* Confidence-based spin lead state; RX/IN and TX/OUT are independent. */
    UINT32        LastRxConfidencePct, LastTxConfidencePct;
    UINT32        RxConfidenceLeadTier, TxConfidenceLeadTier;
    UINT32        RxConfidenceLeadPendingTier, TxConfidenceLeadPendingTier;
    UINT32        RxConfidenceLeadPendingTicks, TxConfidenceLeadPendingTicks;
    UINT32        RxConfidenceLeadScalePermille, TxConfidenceLeadScalePermille;

    /* Spin-poll outcome feedback state; RX and TX have separate writers.
     * Legacy GoodStreak storage tracks confirmed misses (increase lead);
     * legacy BadStreak storage tracks useful over-spin (decrease lead). */
    volatile LONG RxSpinFbEpisodes, RxSpinFbUseful, RxSpinFbEmptyPolls, RxSpinFbMaxBusyUs;
    volatile LONG RxSpinFbGoodStreak, RxSpinFbBadStreak, RxSpinFbLeadAdjustUs;
    volatile LONG64 RxSpinFbLastAdjustMs;
    volatile LONG TxSpinFbEpisodes, TxSpinFbUseful, TxSpinFbEmptyPolls, TxSpinFbMaxBusyUs;
    volatile LONG TxSpinFbGoodStreak, TxSpinFbBadStreak, TxSpinFbLeadAdjustUs;
    volatile LONG64 TxSpinFbLastAdjustMs;
} WDNP_GAMEBUBBLE;

/* Lifecycle */
BOOL   WdnpGameBubbleInit(WDNP_GAMEBUBBLE *gb, WDNP_CONFIG *cfg);
VOID   WdnpGameBubbleDestroy(WDNP_GAMEBUBBLE *gb);
VOID   WdnpGameBubbleOnPacket(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                               const WDNP_FLOW_KEY *key,
                               const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                               UINT32 pkt_len, UINT64 now_us);
VOID   WdnpGameBubbleOnCapturePacket(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                                      const WDNP_FLOW_KEY *key,
                                      const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                                      const UINT8 *raw, UINT l4_off,
                                      UINT32 pkt_len, UINT64 now_us,
                                      BOOL capture_timestamp);
BOOL   WdnpGameBubbleWasCaptureObserved(WDNP_GAMEBUBBLE *gb,
                                         const WDNP_FLOW_KEY *key,
                                         UINT8 dir, UINT64 now_us);
BOOL   WdnpGameBubbleIsKnownFlow(WDNP_GAMEBUBBLE *gb,
                                  const WDNP_FLOW_KEY *key);
VOID   WdnpGameBubbleTick(WDNP_GAMEBUBBLE *gb, UINT64 now_ms);
char  *WdnpGameBubbleStatsJson(WDNP_GAMEBUBBLE *gb);

/* Spin-Poll API */
/* Legacy name: reports whether the high-resolution timer request is held. */
BOOL   WdnpGameBubbleIsArmed(WDNP_GAMEBUBBLE *gb);
/* Reports whether any active flow currently has a TX or RX prediction armed. */
BOOL   WdnpGameBubbleHasArmedFlows(WDNP_GAMEBUBBLE *gb);
UINT64 WdnpGameBubbleGetNextArrivalDeadline(WDNP_GAMEBUBBLE *gb);
BOOL   WdnpGameBubbleShouldSpinPoll(WDNP_GAMEBUBBLE *gb, UINT64 now_us);
BOOL   WdnpGameBubbleContainsFlow(WDNP_GAMEBUBBLE *gb, const WDNP_FLOW_KEY *key);
BOOL   WdnpGameBubbleGetSpinPollDecision(WDNP_GAMEBUBBLE *gb, UINT64 now_us, BOOL outbound, UINT32 *wait_ms);
BOOL   WdnpGameBubbleGetSpinPollDecisionEx(WDNP_GAMEBUBBLE *gb,
                                               UINT64 now_us, BOOL outbound,
                                               UINT32 *wait_ms, BOOL *deadline_missed);
BOOL   WdnpGameBubbleShouldSpinPollDirection(WDNP_GAMEBUBBLE *gb, UINT64 now_us, BOOL outbound);
UINT32 WdnpGameBubbleGetSpinLeadUs(WDNP_GAMEBUBBLE *gb);
/* Legacy report has no confirmed-miss bit; useful=FALSE is neutral. */
VOID   WdnpGameBubbleReportSpinPollEpisode(WDNP_GAMEBUBBLE *gb, BOOL outbound,
                                            BOOL useful, UINT32 empty_polls,
                                            UINT32 busy_us);
VOID   WdnpGameBubbleReportSpinPollEpisodeEx(WDNP_GAMEBUBBLE *gb,
                                              BOOL outbound, BOOL useful,
                                              BOOL missed, UINT32 empty_polls,
                                              UINT32 busy_us);

/* ★★ Relay-facing wrapper — defined ONCE, in windivert_np.c */
BOOL WinDivertNpGameBubbleShouldSpinPoll(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinWaitMs(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinEpisodeMaxUs(BOOL outbound);
BOOL   WinDivertNpGameBubbleShouldSpinPollInbound(UINT64 now_us);
BOOL   WinDivertNpGameBubbleShouldSpinPollOutbound(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinWaitMsInbound(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinWaitMsOutbound(UINT64 now_us);
BOOL   WinDivertNpGameBubbleGetSpinPollState(UINT64 now_us, BOOL outbound,
                                               UINT32 *wait_ms, BOOL *deadline_missed);
/* Legacy wrapper: no explicit miss signal, so false is never guessed as a miss. */
VOID   WinDivertNpGameBubbleReportSpinPollEpisode(BOOL outbound, BOOL useful,
                                                   UINT32 empty_polls,
                                                   UINT32 busy_us);
VOID   WinDivertNpGameBubbleReportSpinPollEpisodeEx(
    BOOL outbound, BOOL useful, BOOL missed, UINT32 empty_polls, UINT32 busy_us);

/* ★ Phase 3 — new public APIs (additive) */
BOOL   WdnpGameBubbleIsCompensating(WDNP_GAMEBUBBLE *gb);
/* Compatibility helper with historical 65/85 defaults; runtime paths use
 * the direction-aware configured thresholds below. */
UINT32 WdnpGameBubbleGetConfidenceTier(UINT32 conf_pct);
UINT32 WdnpGameBubbleGetConfidenceTierForDirection(
    WDNP_GAMEBUBBLE *gb, UINT32 conf_pct, BOOL outbound);
UINT64 WdnpGameBubbleGetTxEarliestDeadline(WDNP_GAMEBUBBLE *gb);
BOOL   WdnpGameBubbleHasPendingDeadline(WDNP_GAMEBUBBLE *gb, UINT64 now_us, BOOL include_outbound);
UINT32 WdnpGameBubbleGetEffectiveLeadUs(WDNP_GAMEBUBBLE *gb, BOOL for_outbound);

#ifdef __cplusplus
}
#endif
#endif
