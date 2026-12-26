#ifndef WINDIVERT_NP_GAMEBUBBLE_TECH_H
#define WINDIVERT_NP_GAMEBUBBLE_TECH_H

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#define WDNP_GB_TECH_STATE_VERSION 1u
#define WDNP_GB_TECH_KALMAN_MODELS 3u
#define WDNP_GB_TECH_CONDITIONAL_SIZE_BUCKETS 16u
#define WDNP_GB_TECH_CONDITIONAL_POSITION_BUCKETS 5u
#define WDNP_GB_TECH_MIN_VARIANCE_US2 10000.0
#define WDNP_GB_TECH_KALMAN_R_ALPHA 0.05
#define WDNP_GB_TECH_KALMAN_ERROR_ALPHA 0.05
#define WDNP_GB_TECH_CONDITIONAL_ALPHA 0.15
#define WDNP_GB_TECH_CONDITIONAL_MIN_SAMPLES 8u
#define WDNP_GB_TECH_EXPERT_SCORE_WINDOW 64u
#define WDNP_GB_TECH_EXPERT_SCORE_ALPHA 0.05

#if defined(_MSC_VER)
#define WDNP_GB_TECH_INLINE static __inline
#else
#define WDNP_GB_TECH_INLINE static inline
#endif

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechFinite(double value);

typedef struct _WDNP_GB_TECH_KALMAN_STATE {
    double LevelUs[WDNP_GB_TECH_KALMAN_MODELS];
    double TrendUs[WDNP_GB_TECH_KALMAN_MODELS];
    double CovLevelUs2[WDNP_GB_TECH_KALMAN_MODELS];
    double CovCrossUs2[WDNP_GB_TECH_KALMAN_MODELS];
    double CovTrendUs2[WDNP_GB_TECH_KALMAN_MODELS];
    double ModelProbability[WDNP_GB_TECH_KALMAN_MODELS];
    double MeasurementVarianceUs2;
    double PendingForecastUs;
    double ErrorEwmaUs;
    uint32_t Samples;
    uint32_t ErrorSamples;
    uint8_t Initialized;
    uint8_t PendingValid;
    uint8_t Mode;
} WDNP_GB_TECH_KALMAN_STATE;

typedef struct _WDNP_GB_TECH_CONDITIONAL_STATE {
    double IntervalMeanUs[WDNP_GB_TECH_CONDITIONAL_SIZE_BUCKETS]
                         [WDNP_GB_TECH_CONDITIONAL_POSITION_BUCKETS];
    uint32_t Samples[WDNP_GB_TECH_CONDITIONAL_SIZE_BUCKETS]
                    [WDNP_GB_TECH_CONDITIONAL_POSITION_BUCKETS];
    double PendingForecastUs;
    double ErrorEwmaUs;
    uint32_t ErrorSamples;
    uint8_t PendingSizeBucket;
    uint8_t PendingPositionBucket;
    uint8_t PendingCellValid;
    uint8_t PendingForecastValid;
    uint8_t BurstPosition;
    uint8_t Mode;
} WDNP_GB_TECH_CONDITIONAL_STATE;

typedef struct _WDNP_GB_TECH_ERROR_WINDOW {
    /* Float storage halves per-Flow ring memory; at the configured interval
     * range its resolution is far below the 5% promotion threshold. */
    float ErrorUs[WDNP_GB_TECH_EXPERT_SCORE_WINDOW];
    double EwmaUs;
    uint32_t Samples;
    uint32_t Next;
} WDNP_GB_TECH_ERROR_WINDOW;

typedef struct _WDNP_GB_TECH_EXPERT_COMPARE_STATE {
    double PendingBaseUs;
    double PendingKalmanUs;
    double PendingConditionalUs;
    uint8_t PendingBaseValid;
    uint8_t PendingKalmanValid;
    uint8_t PendingConditionalValid;
    WDNP_GB_TECH_ERROR_WINDOW BaseKalman;
    WDNP_GB_TECH_ERROR_WINDOW BaseConditional;
    WDNP_GB_TECH_ERROR_WINDOW Kalman;
    WDNP_GB_TECH_ERROR_WINDOW Conditional;
} WDNP_GB_TECH_EXPERT_COMPARE_STATE;

#define WDNP_GB_TECH_CONFORMAL_WINDOW 64u
#define WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES 16u
#define WDNP_GB_TECH_CONFORMAL_INITIAL_ALPHA 0.10
#define WDNP_GB_TECH_CONFORMAL_ALPHA_STEP 0.01
#define WDNP_GB_TECH_CONFORMAL_TARGET_ERROR 0.10

typedef struct _WDNP_GB_TECH_CONFORMAL_STATE {
    uint64_t AbsoluteErrorUs[WDNP_GB_TECH_CONFORMAL_WINDOW];
    uint64_t LastObservedAtUs;
    uint64_t WidthUs;
    uint32_t Samples;
    uint32_t Next;
    double Alpha;
    uint8_t Mode;
} WDNP_GB_TECH_CONFORMAL_STATE;

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechConformalReset(
    WDNP_GB_TECH_CONFORMAL_STATE *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));
}

/* Online conformal residual ring. The current error indicator is evaluated
 * against the previous width; alpha is then updated and the new quantile is
 * published. Sorting is bounded to this 64-element stack-local copy. */
WDNP_GB_TECH_INLINE int WdnpGameBubbleTechConformalObserve(
    WDNP_GB_TECH_CONFORMAL_STATE *state, uint64_t observed_at_us,
    uint64_t actual_interval_us, uint64_t predicted_interval_us,
    uint64_t fallback_width_us, uint64_t minimum_window_us,
    uint64_t jitter_ceiling_us)
{
    uint64_t sorted[WDNP_GB_TECH_CONFORMAL_WINDOW], error_us, threshold_us, value;
    double alpha, target_rank;
    uint32_t i, j, n, rank;
    int error_flag;

    if (!state || observed_at_us == 0u) return 0;
    if (state->LastObservedAtUs == observed_at_us) return 0;
    if (state->LastObservedAtUs > observed_at_us) {
        WdnpGameBubbleTechConformalReset(state);
        state->LastObservedAtUs = observed_at_us;
        return 0;
    }
    state->LastObservedAtUs = observed_at_us;
    if (actual_interval_us == 0u || predicted_interval_us == 0u) return 0;

    error_us = actual_interval_us > predicted_interval_us ?
        actual_interval_us - predicted_interval_us :
        predicted_interval_us - actual_interval_us;
    threshold_us = (state->Samples >= WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES &&
                    state->WidthUs != 0u) ?
        state->WidthUs : fallback_width_us;
    if (threshold_us == 0u) threshold_us = minimum_window_us;
    error_flag = error_us > threshold_us;

    alpha = state->Alpha;
    if (!(alpha >= 0.01 && alpha <= 0.50))
        alpha = WDNP_GB_TECH_CONFORMAL_INITIAL_ALPHA;
    alpha += WDNP_GB_TECH_CONFORMAL_ALPHA_STEP *
        (WDNP_GB_TECH_CONFORMAL_TARGET_ERROR - (error_flag ? 1.0 : 0.0));
    if (alpha < 0.01) alpha = 0.01;
    if (alpha > 0.50) alpha = 0.50;
    state->Alpha = alpha;

    state->AbsoluteErrorUs[state->Next] = error_us;
    state->Next = (state->Next + 1u) % WDNP_GB_TECH_CONFORMAL_WINDOW;
    if (state->Samples < WDNP_GB_TECH_CONFORMAL_WINDOW) state->Samples++;
    if (state->Samples < WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES) {
        state->WidthUs = 0u;
        return 1;
    }

    n = state->Samples;
    for (i = 0u; i < n; ++i) sorted[i] = state->AbsoluteErrorUs[i];
    for (i = 1u; i < n; ++i) {
        value = sorted[i];
        j = i;
        while (j > 0u && sorted[j - 1u] > value) {
            sorted[j] = sorted[j - 1u];
            --j;
        }
        sorted[j] = value;
    }
    target_rank = (1.0 - alpha) * (double)n;
    rank = (uint32_t)target_rank;
    if ((double)rank < target_rank) rank++;
    if (rank == 0u) rank = 1u;
    if (rank > n) rank = n;
    value = sorted[rank - 1u];

    if (minimum_window_us == 0u) minimum_window_us = 1u;
    if (jitter_ceiling_us < minimum_window_us)
        jitter_ceiling_us = minimum_window_us;
    if (value < minimum_window_us) value = minimum_window_us;
    if (value > jitter_ceiling_us) value = jitter_ceiling_us;
    state->WidthUs = value;
    return 1;
}

WDNP_GB_TECH_INLINE uint32_t WdnpGameBubbleTechConformalSelectWindow(
    const WDNP_GB_TECH_CONFORMAL_STATE *state, uint32_t mode,
    uint32_t current_window_us, uint32_t minimum_window_us,
    uint32_t jitter_ceiling_us)
{
    uint64_t width;
    if (!state || mode != 2u || state->Mode != 2u ||
        state->Samples < WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES ||
        state->WidthUs == 0u)
        return current_window_us;
    if (minimum_window_us == 0u) minimum_window_us = 1u;
    if (jitter_ceiling_us < minimum_window_us)
        jitter_ceiling_us = minimum_window_us;
    width = state->WidthUs;
    if (width < minimum_window_us) width = minimum_window_us;
    if (width > jitter_ceiling_us) width = jitter_ceiling_us;
    return (uint32_t)width;
}

#define WDNP_GB_TECH_HAZARD_WINDOW 64u
#define WDNP_GB_TECH_HAZARD_MIN_SAMPLES 32u

#define WDNP_GB_TECH_BOCPD_MAX_RUN 32u
#define WDNP_GB_TECH_BOCPD_HAZARD 0.01
#define WDNP_GB_TECH_BOCPD_VARIANCE_FLOOR 10000.0

typedef struct _WDNP_GB_TECH_BOCPD_STATE {
    double RunProbability[WDNP_GB_TECH_BOCPD_MAX_RUN + 1u];
    double RunMeanUs[WDNP_GB_TECH_BOCPD_MAX_RUN + 1u];
    uint32_t RunSamples[WDNP_GB_TECH_BOCPD_MAX_RUN + 1u];
    double ChangeProbability;
    uint64_t LastObservedAtUs;
    uint32_t Observations;
    uint8_t Mode;
    uint8_t Initialized;
} WDNP_GB_TECH_BOCPD_STATE;

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechBocpdReset(
    WDNP_GB_TECH_BOCPD_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

WDNP_GB_TECH_INLINE double WdnpGameBubbleTechGaussianLikelihood(
    double value, double mean, double variance)
{
    double z, exponent, denominator;
    if (!WdnpGameBubbleTechFinite(value) ||
        !WdnpGameBubbleTechFinite(mean) ||
        !WdnpGameBubbleTechFinite(variance) || variance <= 0.0)
        return 0.0;
    z = (value - mean) / sqrt(variance);
    if (!WdnpGameBubbleTechFinite(z) || fabs(z) > 38.6)
        return 0.0;
    exponent = -0.5 * z * z;
    denominator = sqrt(6.28318530717958647692 * variance);
    if (!WdnpGameBubbleTechFinite(denominator) || denominator <= 0.0)
        return 0.0;
    return exp(exponent) / denominator;
}

/* Bounded Gaussian BOCPD. The existing per-flow level/variance provide the
 * prior mean and observation variance; no independent guessed cadence prior
 * is introduced. Run length is capped at 32 and hazard is fixed at 1/100. */
WDNP_GB_TECH_INLINE int WdnpGameBubbleTechBocpdObserve(
    WDNP_GB_TECH_BOCPD_STATE *state, uint32_t mode,
    uint64_t observed_at_us, double actual_us, double baseline_mean_us,
    double baseline_variance_us2, int idle_gap)
{
    double next_probability[WDNP_GB_TECH_BOCPD_MAX_RUN + 1u] = {0.0};
    double next_mean_sum[WDNP_GB_TECH_BOCPD_MAX_RUN + 1u] = {0.0};
    double next_total = 0.0, cp_likelihood, cp_mass = 0.0;
    double variance, prior_variance;
    uint32_t next_samples[WDNP_GB_TECH_BOCPD_MAX_RUN + 1u] = {0u};
    uint32_t r;
    if (!state) return 0;
    if (mode > 2u) mode = 0u;
    if (mode == 0u) {
        WdnpGameBubbleTechBocpdReset(state);
        return 0;
    }
    if (state->Mode != mode) {
        WdnpGameBubbleTechBocpdReset(state);
        state->Mode = (uint8_t)mode;
    }
    if (observed_at_us == 0u) return 0;
    if (state->LastObservedAtUs == observed_at_us) return 0;
    if (state->LastObservedAtUs > observed_at_us) {
        WdnpGameBubbleTechBocpdReset(state);
        state->Mode = (uint8_t)mode;
        state->LastObservedAtUs = observed_at_us;
        return 0;
    }
    if (idle_gap) {
        WdnpGameBubbleTechBocpdReset(state);
        state->Mode = (uint8_t)mode;
        state->LastObservedAtUs = observed_at_us;
        return 0;
    }
    if (!WdnpGameBubbleTechFinite(actual_us) || actual_us <= 0.0 ||
        !WdnpGameBubbleTechFinite(baseline_mean_us) || baseline_mean_us <= 0.0)
        return 0;
    variance = baseline_variance_us2;
    if (!WdnpGameBubbleTechFinite(variance) ||
        variance < WDNP_GB_TECH_BOCPD_VARIANCE_FLOOR)
        variance = WDNP_GB_TECH_BOCPD_VARIANCE_FLOOR;

    if (!state->Initialized) {
        state->RunProbability[0] = 1.0;
        state->RunMeanUs[0] = actual_us;
        state->RunSamples[0] = 1u;
        state->Initialized = 1u;
        state->LastObservedAtUs = observed_at_us;
        state->Observations = 1u;
        state->ChangeProbability = 0.0;
        return 0;
    }

    prior_variance = variance <= DBL_MAX / 2.0 ? variance * 2.0 : variance;
    cp_likelihood = WdnpGameBubbleTechGaussianLikelihood(
        actual_us, baseline_mean_us, prior_variance);
    for (r = 0u; r <= WDNP_GB_TECH_BOCPD_MAX_RUN; ++r) {
        double probability = state->RunProbability[r];
        double mean = state->RunMeanUs[r];
        uint32_t samples = state->RunSamples[r];
        double predictive_variance, likelihood, growth_mass, updated_mean;
        uint32_t destination;
        if (!WdnpGameBubbleTechFinite(probability) || probability <= 0.0 ||
            !WdnpGameBubbleTechFinite(mean) || mean <= 0.0)
            continue;
        if (samples == 0u) samples = 1u;
        predictive_variance = variance *
            (1.0 + 1.0 / (double)samples);
        if (!WdnpGameBubbleTechFinite(predictive_variance) ||
            predictive_variance < variance)
            predictive_variance = variance;
        likelihood = WdnpGameBubbleTechGaussianLikelihood(
            actual_us, mean, predictive_variance);
        cp_mass += probability * WDNP_GB_TECH_BOCPD_HAZARD * cp_likelihood;
        growth_mass = probability * (1.0 - WDNP_GB_TECH_BOCPD_HAZARD) *
            likelihood;
        if (growth_mass <= 0.0 || !WdnpGameBubbleTechFinite(growth_mass))
            continue;
        destination = r < WDNP_GB_TECH_BOCPD_MAX_RUN ? r + 1u : r;
        updated_mean = mean + (actual_us - mean) / (double)(samples + 1u);
        if (!WdnpGameBubbleTechFinite(updated_mean) || updated_mean <= 0.0)
            updated_mean = actual_us;
        next_probability[destination] += growth_mass;
        next_mean_sum[destination] += growth_mass * updated_mean;
        next_samples[destination] = destination == WDNP_GB_TECH_BOCPD_MAX_RUN ?
            WDNP_GB_TECH_BOCPD_MAX_RUN : destination + 1u;
    }

    next_probability[0] += cp_mass;
    next_mean_sum[0] += cp_mass * actual_us;
    next_samples[0] = 1u;
    for (r = 0u; r <= WDNP_GB_TECH_BOCPD_MAX_RUN; ++r)
        next_total += next_probability[r];
    if (!WdnpGameBubbleTechFinite(next_total) || next_total <= DBL_MIN) {
        WdnpGameBubbleTechBocpdReset(state);
        state->Mode = (uint8_t)mode;
        state->RunProbability[0] = 1.0;
        state->RunMeanUs[0] = actual_us;
        state->RunSamples[0] = 1u;
        state->Initialized = 1u;
        state->LastObservedAtUs = observed_at_us;
        state->Observations = 1u;
        return 0;
    }

    state->ChangeProbability = 0.0;
    for (r = 0u; r <= WDNP_GB_TECH_BOCPD_MAX_RUN; ++r) {
        state->RunProbability[r] = next_probability[r] / next_total;
        if (next_probability[r] > 0.0) {
            state->RunMeanUs[r] = next_mean_sum[r] /
                next_probability[r];
            state->RunSamples[r] = next_samples[r];
        } else {
            state->RunMeanUs[r] = 0.0;
            state->RunSamples[r] = 0u;
        }
        if (r <= 2u) state->ChangeProbability += state->RunProbability[r];
    }
    state->LastObservedAtUs = observed_at_us;
    if (state->Observations < UINT32_MAX) state->Observations++;
    return mode == 2u && state->ChangeProbability > 0.5;
}


typedef struct _WDNP_GB_TECH_HAZARD_STATE {
    uint64_t IntervalUs[WDNP_GB_TECH_HAZARD_WINDOW];
    uint64_t LastObservedAtUs;
    uint64_t Q10Us;
    uint64_t Q90Us;
    uint32_t Samples;
    uint32_t Next;
    uint8_t Mode;
} WDNP_GB_TECH_HAZARD_STATE;

#define WDNP_GB_TECH_FIXED_SHARE_EXPERTS 22u
#define WDNP_GB_TECH_FIXED_SHARE_RATE 0.02
#define WDNP_GB_TECH_FIXED_SHARE_LOSS_SCALE 0.5

typedef struct _WDNP_GB_TECH_FIXED_SHARE_STATE {
    double Weight[WDNP_GB_TECH_FIXED_SHARE_EXPERTS];
    double PendingForecastUs[WDNP_GB_TECH_FIXED_SHARE_EXPERTS];
    uint32_t PendingMask;
    uint32_t Samples;
    uint8_t Mode;
    uint8_t Initialized;
} WDNP_GB_TECH_FIXED_SHARE_STATE;

typedef struct _WDNP_GB_TECH_MEMORY_EXPERT_STATE {
    double PendingForecastUs;
    double ErrorMeanUs;
    uint32_t Samples;
    uint8_t Mode;
    uint8_t PendingValid;
} WDNP_GB_TECH_MEMORY_EXPERT_STATE;

typedef struct _WDNP_GB_TECH_FLOW_STATE {
    WDNP_GB_TECH_KALMAN_STATE TxKalman;
    WDNP_GB_TECH_KALMAN_STATE RxKalman;
    WDNP_GB_TECH_CONDITIONAL_STATE TxConditional;
    WDNP_GB_TECH_CONDITIONAL_STATE RxConditional;
    /* N2 conformal window state is independent per direction. */
    WDNP_GB_TECH_CONFORMAL_STATE TxConformal;
    WDNP_GB_TECH_CONFORMAL_STATE RxConformal;
    /* N3 is independent per direction; q10 is diagnostic-only, q90 is
     * reserved for the bounded Spin-End adjustment. */
    WDNP_GB_TECH_HAZARD_STATE TxHazard;
    WDNP_GB_TECH_HAZARD_STATE RxHazard;
    /* T11 N4 BOCPD is independent of the existing CUSUM/change-point state. */
    WDNP_GB_TECH_BOCPD_STATE TxBocpd;
    WDNP_GB_TECH_BOCPD_STATE RxBocpd;
    /* T11 N5 weights/pending forecasts are isolated from legacy L2 arrays. */
    WDNP_GB_TECH_FIXED_SHARE_STATE TxFixedShare;
    WDNP_GB_TECH_FIXED_SHARE_STATE RxFixedShare;
    /* Pattern Memory candidate score is isolated from the database flow state. */
    WDNP_GB_TECH_MEMORY_EXPERT_STATE TxMemoryExpert;
    WDNP_GB_TECH_MEMORY_EXPERT_STATE RxMemoryExpert;
    /* N1/N6 selection evidence is independent from the published predictor. */
    WDNP_GB_TECH_EXPERT_COMPARE_STATE TxExpertCompare;
    WDNP_GB_TECH_EXPERT_COMPARE_STATE RxExpertCompare;
} WDNP_GB_TECH_FLOW_STATE;

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechHazardReset(
    WDNP_GB_TECH_HAZARD_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

/* Nearest-rank quantiles over a fixed 64-sample ring. Idle gaps are
 * deliberately excluded so a pause cannot inflate the Spin tail. */
WDNP_GB_TECH_INLINE int WdnpGameBubbleTechHazardObserve(
    WDNP_GB_TECH_HAZARD_STATE *state, uint64_t observed_at_us,
    uint64_t interval_us, int idle_gap)
{
    uint64_t sorted[WDNP_GB_TECH_HAZARD_WINDOW], value;
    uint32_t i, j, n, rank10, rank90;
    if (!state || observed_at_us == 0u) return 0;
    if (state->LastObservedAtUs == observed_at_us) return 0;
    if (state->LastObservedAtUs > observed_at_us)
        WdnpGameBubbleTechHazardReset(state);
    state->LastObservedAtUs = observed_at_us;
    if (idle_gap || interval_us == 0u) return 0;
    state->IntervalUs[state->Next] = interval_us;
    state->Next = (state->Next + 1u) % WDNP_GB_TECH_HAZARD_WINDOW;
    if (state->Samples < WDNP_GB_TECH_HAZARD_WINDOW) state->Samples++;
    if (state->Samples < WDNP_GB_TECH_HAZARD_MIN_SAMPLES) {
        state->Q10Us = state->Q90Us = 0u;
        return 1;
    }
    n = state->Samples;
    for (i = 0u; i < n; ++i) sorted[i] = state->IntervalUs[i];
    for (i = 1u; i < n; ++i) {
        value = sorted[i]; j = i;
        while (j > 0u && sorted[j - 1u] > value) {
            sorted[j] = sorted[j - 1u]; --j;
        }
        sorted[j] = value;
    }
    rank10 = (n + 9u) / 10u;
    rank90 = (9u * n + 9u) / 10u;
    if (rank10 == 0u) rank10 = 1u;
    if (rank90 == 0u) rank90 = 1u;
    if (rank10 > n) rank10 = n;
    if (rank90 > n) rank90 = n;
    state->Q10Us = sorted[rank10 - 1u];
    state->Q90Us = sorted[rank90 - 1u];
    return 1;
}

WDNP_GB_TECH_INLINE uint64_t WdnpGameBubbleTechHazardSpinEnd(
    uint64_t deadline_us, uint64_t last_arrival_us,
    uint64_t q90_us, uint64_t miss_timeout_us)
{
    uint64_t current_end, hazard_end;
    if (deadline_us == 0u || last_arrival_us == 0u || q90_us == 0u)
        return 0u;
    current_end = UINT64_MAX - deadline_us < miss_timeout_us ?
        UINT64_MAX : deadline_us + miss_timeout_us;
    hazard_end = UINT64_MAX - last_arrival_us < q90_us ?
        UINT64_MAX : last_arrival_us + q90_us;
    if (hazard_end < current_end) current_end = hazard_end;
    if (current_end < deadline_us) current_end = deadline_us;
    return current_end;
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechFinite(double value)
{
    return value == value && value <= DBL_MAX && value >= -DBL_MAX;
}

WDNP_GB_TECH_INLINE double WdnpGameBubbleTechClampInterval(
    double value, double minimum_us, double maximum_us)
{
    if (!WdnpGameBubbleTechFinite(minimum_us) || minimum_us < 1.0)
        minimum_us = 1.0;
    if (!WdnpGameBubbleTechFinite(maximum_us) || maximum_us < minimum_us)
        maximum_us = minimum_us;
    if (!WdnpGameBubbleTechFinite(value)) value = maximum_us;
    if (value < minimum_us) value = minimum_us;
    if (value > maximum_us) value = maximum_us;
    return value;
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechErrorWindowReset(
    WDNP_GB_TECH_ERROR_WINDOW *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechErrorWindowObserve(
    WDNP_GB_TECH_ERROR_WINDOW *state, double forecast_us, double actual_us)
{
    uint32_t i, oldest;
    double ewma = 0.0;
    if (!state || !WdnpGameBubbleTechFinite(forecast_us) ||
        forecast_us <= 0.0 || !WdnpGameBubbleTechFinite(actual_us) ||
        actual_us <= 0.0)
        return 0;
    state->ErrorUs[state->Next] = (float)fabs(actual_us - forecast_us);
    state->Next = (state->Next + 1u) % WDNP_GB_TECH_EXPERT_SCORE_WINDOW;
    if (state->Samples < WDNP_GB_TECH_EXPERT_SCORE_WINDOW)
        state->Samples++;
    oldest = (state->Next + WDNP_GB_TECH_EXPERT_SCORE_WINDOW -
        state->Samples) % WDNP_GB_TECH_EXPERT_SCORE_WINDOW;
    for (i = 0u; i < state->Samples; ++i) {
        double error = (double)state->ErrorUs[
            (oldest + i) % WDNP_GB_TECH_EXPERT_SCORE_WINDOW];
        if (i == 0u) ewma = error;
        else ewma += WDNP_GB_TECH_EXPERT_SCORE_ALPHA * (error - ewma);
    }
    state->EwmaUs = ewma;
    return 1;
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechExpertCompareReset(
    WDNP_GB_TECH_EXPERT_COMPARE_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechExpertCompareScore(
    WDNP_GB_TECH_EXPERT_COMPARE_STATE *state, double actual_us, int idle_gap)
{
    if (!state) return;
    if (!idle_gap && WdnpGameBubbleTechFinite(actual_us) && actual_us > 0.0 &&
        state->PendingBaseValid) {
        /* Each candidate is compared only with the incumbent forecast from
         * the exact same packet. N1 and N6 have separate paired baselines. */
        if (state->PendingKalmanValid) {
            (void)WdnpGameBubbleTechErrorWindowObserve(
                &state->BaseKalman, state->PendingBaseUs, actual_us);
            (void)WdnpGameBubbleTechErrorWindowObserve(
                &state->Kalman, state->PendingKalmanUs, actual_us);
        }
        if (state->PendingConditionalValid) {
            (void)WdnpGameBubbleTechErrorWindowObserve(
                &state->BaseConditional, state->PendingBaseUs, actual_us);
            (void)WdnpGameBubbleTechErrorWindowObserve(
                &state->Conditional, state->PendingConditionalUs, actual_us);
        }
    }
    state->PendingBaseUs = state->PendingKalmanUs =
        state->PendingConditionalUs = 0.0;
    state->PendingBaseValid = state->PendingKalmanValid =
        state->PendingConditionalValid = 0u;
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechExpertComparePublish(
    WDNP_GB_TECH_EXPERT_COMPARE_STATE *state, double base_us,
    double kalman_us, int kalman_valid,
    double conditional_us, int conditional_valid)
{
    if (!state) return;
    state->PendingBaseValid = (uint8_t)(
        WdnpGameBubbleTechFinite(base_us) && base_us > 0.0);
    state->PendingBaseUs = state->PendingBaseValid ? base_us : 0.0;
    state->PendingKalmanValid = (uint8_t)(
        kalman_valid && WdnpGameBubbleTechFinite(kalman_us) && kalman_us > 0.0);
    state->PendingKalmanUs = state->PendingKalmanValid ? kalman_us : 0.0;
    state->PendingConditionalValid = (uint8_t)(
        conditional_valid && WdnpGameBubbleTechFinite(conditional_us) &&
        conditional_us > 0.0);
    state->PendingConditionalUs = state->PendingConditionalValid ?
        conditional_us : 0.0;
}

/* Logic 1/3 may replace the incumbent only after 64 paired observations and
 * a 5% lower rolling EWMA error. Shadow (1) always returns the incumbent. */
WDNP_GB_TECH_INLINE double WdnpGameBubbleTechExpertCompareSelect(
    const WDNP_GB_TECH_EXPERT_COMPARE_STATE *state,
    uint32_t kalman_mode, uint32_t conditional_mode,
    double incumbent_us, double kalman_us, double conditional_us)
{
    double best_us = incumbent_us;
    double best_error = 0.0;
    int selected = 0;
    if (!state || !WdnpGameBubbleTechFinite(incumbent_us) ||
        incumbent_us <= 0.0)
        return incumbent_us;
    if (kalman_mode == 2u &&
        state->BaseKalman.Samples >= WDNP_GB_TECH_EXPERT_SCORE_WINDOW &&
        state->Kalman.Samples >= WDNP_GB_TECH_EXPERT_SCORE_WINDOW &&
        WdnpGameBubbleTechFinite(kalman_us) && kalman_us > 0.0 &&
        WdnpGameBubbleTechFinite(state->BaseKalman.EwmaUs) &&
        WdnpGameBubbleTechFinite(state->Kalman.EwmaUs) &&
        state->Kalman.EwmaUs <= state->BaseKalman.EwmaUs * 0.95) {
        best_us = kalman_us;
        best_error = state->Kalman.EwmaUs;
        selected = 1;
    }
    if (conditional_mode == 2u &&
        state->BaseConditional.Samples >= WDNP_GB_TECH_EXPERT_SCORE_WINDOW &&
        state->Conditional.Samples >= WDNP_GB_TECH_EXPERT_SCORE_WINDOW &&
        WdnpGameBubbleTechFinite(conditional_us) && conditional_us > 0.0 &&
        WdnpGameBubbleTechFinite(state->BaseConditional.EwmaUs) &&
        WdnpGameBubbleTechFinite(state->Conditional.EwmaUs) &&
        state->Conditional.EwmaUs <= state->BaseConditional.EwmaUs * 0.95 &&
        (!selected || state->Conditional.EwmaUs < best_error))
        best_us = conditional_us;
    return best_us;
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechKalmanReset(
    WDNP_GB_TECH_KALMAN_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechKalmanScore(
    WDNP_GB_TECH_KALMAN_STATE *state, double actual_us, int idle_gap)
{
    double error;
    if (!state) return 0;
    if (idle_gap) {
        state->PendingValid = 0u;
        return 0;
    }
    if (!state->PendingValid) return 0;
    state->PendingValid = 0u;
    if (!WdnpGameBubbleTechFinite(actual_us) || actual_us <= 0.0)
        return 0;
    error = fabs(actual_us - state->PendingForecastUs);
    if (!WdnpGameBubbleTechFinite(error)) error = DBL_MAX;
    if (state->ErrorSamples == 0u)
        state->ErrorEwmaUs = error;
    else
        state->ErrorEwmaUs += WDNP_GB_TECH_KALMAN_ERROR_ALPHA *
            (error - state->ErrorEwmaUs);
    if (!WdnpGameBubbleTechFinite(state->ErrorEwmaUs) ||
        state->ErrorEwmaUs < 0.0)
        state->ErrorEwmaUs = error;
    if (state->ErrorSamples < UINT32_MAX) state->ErrorSamples++;
    return 1;
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechKalmanUpdate(
    WDNP_GB_TECH_KALMAN_STATE *state, double actual_us,
    double minimum_us, double maximum_us, int idle_gap)
{
    static const double transition[3][3] = {
        { 0.95, 0.025, 0.025 },
        { 0.025, 0.95, 0.025 },
        { 0.025, 0.025, 0.95 }
    };
    double predicted_level[3], predicted_trend[3];
    double predicted_p00[3], predicted_p01[3], predicted_p11[3];
    double next_probability[3];
    double measurement, variance, combined_prediction = 0.0;
    double likelihood_sum = 0.0;
    uint32_t i, j;

    if (!state || idle_gap || !WdnpGameBubbleTechFinite(actual_us) ||
        actual_us <= 0.0)
        return 0;
    measurement = WdnpGameBubbleTechClampInterval(
        actual_us, minimum_us, maximum_us);

    if (!state->Initialized) {
        state->MeasurementVarianceUs2 = WDNP_GB_TECH_MIN_VARIANCE_US2;
        for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i) {
            state->LevelUs[i] = measurement;
            state->TrendUs[i] = 0.0;
            state->CovLevelUs2[i] = WDNP_GB_TECH_MIN_VARIANCE_US2;
            state->CovCrossUs2[i] = 0.0;
            state->CovTrendUs2[i] = (i == 1u) ?
                WDNP_GB_TECH_MIN_VARIANCE_US2 : 0.0;
            state->ModelProbability[i] = 1.0 / 3.0;
        }
        state->Initialized = 1u;
        state->Samples = 1u;
        return 1;
    }

    variance = state->MeasurementVarianceUs2;
    if (!WdnpGameBubbleTechFinite(variance) ||
        variance < WDNP_GB_TECH_MIN_VARIANCE_US2)
        variance = WDNP_GB_TECH_MIN_VARIANCE_US2;

    for (j = 0; j < WDNP_GB_TECH_KALMAN_MODELS; ++j) {
        double model_probability = 0.0;
        double mixed_weight[3];
        double level = 0.0, trend = 0.0;
        double p00 = 0.0, p01 = 0.0, p11 = 0.0;
        double q_level, q_trend;
        double innovation, innovation_variance;
        double gain_level, gain_trend, exponent;
        double likelihood_value;

        for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i) {
            double probability = state->ModelProbability[i];
            if (!WdnpGameBubbleTechFinite(probability) || probability < 0.0)
                probability = 0.0;
            model_probability += probability * transition[i][j];
        }
        if (!WdnpGameBubbleTechFinite(model_probability) ||
            model_probability <= DBL_MIN) {
            model_probability = 1.0 / 3.0;
            for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i)
                mixed_weight[i] = 1.0 / 3.0;
        } else {
            for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i) {
                double probability = state->ModelProbability[i];
                if (!WdnpGameBubbleTechFinite(probability) || probability < 0.0)
                    probability = 0.0;
                mixed_weight[i] = probability * transition[i][j] /
                    model_probability;
            }
        }

        for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i) {
            level += mixed_weight[i] * state->LevelUs[i];
            trend += mixed_weight[i] * state->TrendUs[i];
        }
        for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i) {
            double dl = state->LevelUs[i] - level;
            double dt = state->TrendUs[i] - trend;
            p00 += mixed_weight[i] *
                (state->CovLevelUs2[i] + dl * dl);
            p01 += mixed_weight[i] *
                (state->CovCrossUs2[i] + dl * dt);
            p11 += mixed_weight[i] *
                (state->CovTrendUs2[i] + dt * dt);
        }

        q_level = (j == 0u) ? 0.01 * variance :
                  ((j == 2u) ? variance : 0.0);
        q_trend = (j == 1u) ? 0.001 * variance : 0.0;

        predicted_level[j] = level + trend;
        predicted_trend[j] = trend;
        predicted_p00[j] = p00 + 2.0 * p01 + p11 + q_level;
        predicted_p01[j] = p01 + p11;
        predicted_p11[j] = p11 + q_trend;
        if (!WdnpGameBubbleTechFinite(predicted_p00[j]) ||
            predicted_p00[j] < WDNP_GB_TECH_MIN_VARIANCE_US2)
            predicted_p00[j] = WDNP_GB_TECH_MIN_VARIANCE_US2;
        if (!WdnpGameBubbleTechFinite(predicted_p01[j]))
            predicted_p01[j] = 0.0;
        if (!WdnpGameBubbleTechFinite(predicted_p11[j]) ||
            predicted_p11[j] < 0.0)
            predicted_p11[j] = 0.0;

        innovation = measurement - predicted_level[j];
        innovation_variance = predicted_p00[j] + variance;
        if (!WdnpGameBubbleTechFinite(innovation_variance) ||
            innovation_variance < WDNP_GB_TECH_MIN_VARIANCE_US2)
            innovation_variance = WDNP_GB_TECH_MIN_VARIANCE_US2;
        gain_level = predicted_p00[j] / innovation_variance;
        gain_trend = predicted_p01[j] / innovation_variance;
        if (!WdnpGameBubbleTechFinite(gain_level)) gain_level = 0.0;
        if (!WdnpGameBubbleTechFinite(gain_trend)) gain_trend = 0.0;
        if (gain_level < 0.0) gain_level = 0.0;
        if (gain_level > 1.0) gain_level = 1.0;

        state->LevelUs[j] = predicted_level[j] + gain_level * innovation;
        state->TrendUs[j] = predicted_trend[j] + gain_trend * innovation;
        state->CovLevelUs2[j] =
            (1.0 - gain_level) * predicted_p00[j];
        state->CovCrossUs2[j] =
            (1.0 - gain_level) * predicted_p01[j];
        state->CovTrendUs2[j] =
            predicted_p11[j] - gain_trend * predicted_p01[j];

        if (j != 1u) {
            state->TrendUs[j] = 0.0;
            state->CovCrossUs2[j] = 0.0;
            state->CovTrendUs2[j] = 0.0;
        }
        if (!WdnpGameBubbleTechFinite(state->LevelUs[j]))
            state->LevelUs[j] = measurement;
        if (!WdnpGameBubbleTechFinite(state->TrendUs[j]))
            state->TrendUs[j] = 0.0;
        if (!WdnpGameBubbleTechFinite(state->CovLevelUs2[j]) ||
            state->CovLevelUs2[j] < WDNP_GB_TECH_MIN_VARIANCE_US2)
            state->CovLevelUs2[j] = WDNP_GB_TECH_MIN_VARIANCE_US2;
        if (!WdnpGameBubbleTechFinite(state->CovCrossUs2[j]))
            state->CovCrossUs2[j] = 0.0;
        if (!WdnpGameBubbleTechFinite(state->CovTrendUs2[j]) ||
            state->CovTrendUs2[j] < 0.0)
            state->CovTrendUs2[j] = 0.0;

        exponent = -0.5 * innovation * innovation / innovation_variance;
        if (!WdnpGameBubbleTechFinite(exponent) || exponent < -745.0)
            likelihood_value = 0.0;
        else
            likelihood_value = exp(exponent) /
                sqrt(6.28318530717958647692 * innovation_variance);
        if (!WdnpGameBubbleTechFinite(likelihood_value) ||
            likelihood_value < 0.0)
            likelihood_value = 0.0;
        next_probability[j] = model_probability * likelihood_value;
        likelihood_sum += next_probability[j];
        combined_prediction += model_probability * predicted_level[j];
    }

    if (!WdnpGameBubbleTechFinite(likelihood_sum) ||
        likelihood_sum <= DBL_MIN) {
        for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i)
            state->ModelProbability[i] = 1.0 / 3.0;
    } else {
        for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i)
            state->ModelProbability[i] = next_probability[i] / likelihood_sum;
    }

    {
        double innovation = measurement - combined_prediction;
        double updated_variance;
        if (!WdnpGameBubbleTechFinite(innovation))
            updated_variance = variance;
        else
            updated_variance = (1.0 - WDNP_GB_TECH_KALMAN_R_ALPHA) *
                variance + WDNP_GB_TECH_KALMAN_R_ALPHA *
                innovation * innovation;
        if (!WdnpGameBubbleTechFinite(updated_variance) ||
            updated_variance < WDNP_GB_TECH_MIN_VARIANCE_US2)
            updated_variance = WDNP_GB_TECH_MIN_VARIANCE_US2;
        state->MeasurementVarianceUs2 = updated_variance;
    }
    if (state->Samples < UINT32_MAX) state->Samples++;
    return 1;
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechKalmanPublish(
    WDNP_GB_TECH_KALMAN_STATE *state, double minimum_us,
    double maximum_us, double *forecast_us)
{
    double forecast = 0.0;
    uint32_t i;
    if (!state || !forecast_us || !state->Initialized) return 0;
    for (i = 0; i < WDNP_GB_TECH_KALMAN_MODELS; ++i) {
        double probability = state->ModelProbability[i];
        double candidate = state->LevelUs[i] + state->TrendUs[i];
        if (!WdnpGameBubbleTechFinite(probability) || probability < 0.0)
            probability = 0.0;
        if (!WdnpGameBubbleTechFinite(candidate)) candidate = state->LevelUs[i];
        if (!WdnpGameBubbleTechFinite(candidate)) candidate = 0.0;
        forecast += probability * candidate;
    }
    if (!WdnpGameBubbleTechFinite(forecast) || forecast <= 0.0) {
        uint32_t best = 0u;
        for (i = 1u; i < WDNP_GB_TECH_KALMAN_MODELS; ++i)
            if (state->ModelProbability[i] > state->ModelProbability[best])
                best = i;
        forecast = state->LevelUs[best] + state->TrendUs[best];
    }
    forecast = WdnpGameBubbleTechClampInterval(
        forecast, minimum_us, maximum_us);
    state->PendingForecastUs = forecast;
    state->PendingValid = 1u;
    *forecast_us = forecast;
    return 1;
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechConditionalReset(
    WDNP_GB_TECH_CONDITIONAL_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

WDNP_GB_TECH_INLINE uint8_t WdnpGameBubbleTechConditionalSizeBucket(
    uint32_t packet_size)
{
    uint8_t bucket = 0u;
    if (packet_size == 0u) return 0u;
    while (packet_size > 1u &&
           (uint32_t)bucket + 1u < WDNP_GB_TECH_CONDITIONAL_SIZE_BUCKETS) {
        packet_size >>= 1;
        bucket++;
    }
    return bucket;
}

WDNP_GB_TECH_INLINE uint8_t WdnpGameBubbleTechConditionalPositionBucket(
    uint32_t position)
{
    if (position <= 1u) return 0u;
    if (position == 2u) return 1u;
    if (position <= 4u) return 2u;
    if (position <= 8u) return 3u;
    return 4u;
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechConditionalPublish(
    WDNP_GB_TECH_CONDITIONAL_STATE *state, uint32_t packet_size,
    uint32_t position, double minimum_us, double maximum_us,
    double *forecast_us)
{
    uint8_t size_bucket, position_bucket;
    double forecast;
    if (!state || !forecast_us || packet_size == 0u || position == 0u) {
        if (state) {
            state->PendingCellValid = 0u;
            state->PendingForecastValid = 0u;
        }
        return 0;
    }
    size_bucket = WdnpGameBubbleTechConditionalSizeBucket(packet_size);
    position_bucket = WdnpGameBubbleTechConditionalPositionBucket(position);
    state->PendingSizeBucket = size_bucket;
    state->PendingPositionBucket = position_bucket;
    state->PendingCellValid = 1u;
    state->PendingForecastValid = 0u;
    if (state->Samples[size_bucket][position_bucket] <
        WDNP_GB_TECH_CONDITIONAL_MIN_SAMPLES)
        return 0;
    forecast = state->IntervalMeanUs[size_bucket][position_bucket];
    if (!WdnpGameBubbleTechFinite(forecast) || forecast <= 0.0)
        return 0;
    forecast = WdnpGameBubbleTechClampInterval(
        forecast, minimum_us, maximum_us);
    state->PendingForecastUs = forecast;
    state->PendingForecastValid = 1u;
    *forecast_us = forecast;
    return 1;
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechConditionalScore(
    WDNP_GB_TECH_CONDITIONAL_STATE *state, double actual_us, int idle_gap)
{
    double error;
    if (!state) return 0;
    if (idle_gap) {
        state->PendingForecastValid = 0u;
        return 0;
    }
    if (!state->PendingForecastValid) return 0;
    state->PendingForecastValid = 0u;
    if (!WdnpGameBubbleTechFinite(actual_us) || actual_us <= 0.0)
        return 0;
    error = fabs(actual_us - state->PendingForecastUs);
    if (!WdnpGameBubbleTechFinite(error)) error = DBL_MAX;
    if (state->ErrorSamples == 0u)
        state->ErrorEwmaUs = error;
    else
        state->ErrorEwmaUs += WDNP_GB_TECH_CONDITIONAL_ALPHA *
            (error - state->ErrorEwmaUs);
    if (!WdnpGameBubbleTechFinite(state->ErrorEwmaUs) ||
        state->ErrorEwmaUs < 0.0)
        state->ErrorEwmaUs = error;
    if (state->ErrorSamples < UINT32_MAX) state->ErrorSamples++;
    return 1;
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechConditionalUpdate(
    WDNP_GB_TECH_CONDITIONAL_STATE *state, double actual_us,
    double minimum_us, double maximum_us, int idle_gap)
{
    double value, *mean;
    uint32_t *samples;
    if (!state) return 0;
    if (idle_gap) {
        state->PendingCellValid = 0u;
        state->PendingForecastValid = 0u;
        return 0;
    }
    if (!state->PendingCellValid) return 0;
    state->PendingCellValid = 0u;
    if (!WdnpGameBubbleTechFinite(actual_us) || actual_us <= 0.0)
        return 0;
    value = WdnpGameBubbleTechClampInterval(
        actual_us, minimum_us, maximum_us);
    mean = &state->IntervalMeanUs[state->PendingSizeBucket]
                                 [state->PendingPositionBucket];
    samples = &state->Samples[state->PendingSizeBucket]
                              [state->PendingPositionBucket];
    if (*samples == 0u || !WdnpGameBubbleTechFinite(*mean) || *mean <= 0.0)
        *mean = value;
    else
        *mean += WDNP_GB_TECH_CONDITIONAL_ALPHA * (value - *mean);
    if (!WdnpGameBubbleTechFinite(*mean) || *mean <= 0.0)
        *mean = value;
    if (*samples < UINT32_MAX) (*samples)++;
    return 1;
}



WDNP_GB_TECH_INLINE void WdnpGameBubbleTechFixedShareReset(
    WDNP_GB_TECH_FIXED_SHARE_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

/* Publish stores one pending forecast per available expert. Shadow mode
 * computes the same portfolio but callers must retain the incumbent output. */
WDNP_GB_TECH_INLINE int WdnpGameBubbleTechFixedSharePublish(
    WDNP_GB_TECH_FIXED_SHARE_STATE *state, uint32_t mode,
    const double *candidate, uint32_t candidate_count,
    uint32_t min_us, uint32_t max_us, double *prediction)
{
    double total_weight = 0.0, weighted = 0.0;
    uint32_t valid_count = 0u, i, mask = 0u;
    if (!state || !candidate || !prediction || candidate_count == 0u ||
        candidate_count > WDNP_GB_TECH_FIXED_SHARE_EXPERTS)
        return 0;
    if (mode > 2u) mode = 0u;
    if (mode == 0u) {
        WdnpGameBubbleTechFixedShareReset(state);
        return 0;
    }
    if (state->Mode != mode) {
        WdnpGameBubbleTechFixedShareReset(state);
        state->Mode = (uint8_t)mode;
    }
    if (min_us == 0u) min_us = 1u;
    if (max_us < min_us) max_us = min_us;
    memset(state->PendingForecastUs, 0, sizeof(state->PendingForecastUs));
    state->PendingMask = 0u;
    for (i = 0u; i < candidate_count; ++i) {
        if (!WdnpGameBubbleTechFinite(candidate[i]) ||
            candidate[i] < (double)min_us ||
            candidate[i] > (double)max_us)
            continue;
        mask |= (1u << i);
        state->PendingForecastUs[i] = candidate[i];
        valid_count++;
    }
    if (valid_count == 0u) return 0;
    if (!state->Initialized) {
        for (i = 0u; i < candidate_count; ++i)
            state->Weight[i] = (mask & (1u << i)) ?
                1.0 / (double)valid_count : 0.0;
        state->Initialized = 1u;
    } else {
        for (i = 0u; i < candidate_count; ++i) {
            if ((mask & (1u << i)) == 0u) continue;
            if (!WdnpGameBubbleTechFinite(state->Weight[i]) ||
                state->Weight[i] <= 0.0)
                state->Weight[i] = 1.0 / (double)valid_count;
        }
    }
    for (i = 0u; i < candidate_count; ++i) {
        if ((mask & (1u << i)) == 0u) continue;
        total_weight += state->Weight[i];
    }
    if (!WdnpGameBubbleTechFinite(total_weight) || total_weight <= DBL_MIN) {
        for (i = 0u; i < candidate_count; ++i)
            if (mask & (1u << i))
                state->Weight[i] = 1.0 / (double)valid_count;
        total_weight = 1.0;
    }
    for (i = 0u; i < candidate_count; ++i) {
        if ((mask & (1u << i)) == 0u) continue;
        weighted += (state->Weight[i] / total_weight) * candidate[i];
    }
    if (!WdnpGameBubbleTechFinite(weighted) || weighted <= 0.0) {
        state->PendingMask = 0u;
        return 0;
    }
    if (weighted < (double)min_us) weighted = (double)min_us;
    if (weighted > (double)max_us) weighted = (double)max_us;
    *prediction = weighted;
    state->PendingMask = mask;
    return 1;
}

/* Prequential Fixed-Share update: exponential relative loss, normalize,
 * then reserve 2% total probability mass for uniform exploration. */
WDNP_GB_TECH_INLINE int WdnpGameBubbleTechFixedShareScore(
    WDNP_GB_TECH_FIXED_SHARE_STATE *state, double actual_us)
{
    double total_weight = 0.0;
    uint32_t i, valid_count = 0u;
    if (!state || state->PendingMask == 0u) return 0;
    if (!WdnpGameBubbleTechFinite(actual_us) || actual_us <= 0.0) {
        state->PendingMask = 0u;
        memset(state->PendingForecastUs, 0, sizeof(state->PendingForecastUs));
        return 0;
    }
    for (i = 0u; i < WDNP_GB_TECH_FIXED_SHARE_EXPERTS; ++i) {
        double forecast, loss, factor;
        if ((state->PendingMask & (1u << i)) == 0u) continue;
        forecast = state->PendingForecastUs[i];
        if (!WdnpGameBubbleTechFinite(forecast) || forecast <= 0.0) continue;
        loss = fabs(actual_us - forecast) / forecast;
        if (!WdnpGameBubbleTechFinite(loss) || loss > 1.0) loss = 1.0;
        factor = exp(-WDNP_GB_TECH_FIXED_SHARE_LOSS_SCALE * loss);
        state->Weight[i] *= factor;
        if (!WdnpGameBubbleTechFinite(state->Weight[i]) ||
            state->Weight[i] < 0.0)
            state->Weight[i] = 0.0;
        total_weight += state->Weight[i];
        valid_count++;
    }
    if (valid_count == 0u) {
        state->PendingMask = 0u;
        memset(state->PendingForecastUs, 0, sizeof(state->PendingForecastUs));
        return 0;
    }
    if (!WdnpGameBubbleTechFinite(total_weight) || total_weight <= DBL_MIN) {
        for (i = 0u; i < WDNP_GB_TECH_FIXED_SHARE_EXPERTS; ++i)
            if (state->PendingMask & (1u << i))
                state->Weight[i] = 1.0 / (double)valid_count;
        total_weight = 1.0;
    }
    for (i = 0u; i < WDNP_GB_TECH_FIXED_SHARE_EXPERTS; ++i) {
        if (state->PendingMask & (1u << i)) {
            state->Weight[i] = (1.0 - WDNP_GB_TECH_FIXED_SHARE_RATE) *
                (state->Weight[i] / total_weight) +
                WDNP_GB_TECH_FIXED_SHARE_RATE / (double)valid_count;
        }
    }
    if (state->Samples < UINT32_MAX) state->Samples++;
    state->PendingMask = 0u;
    memset(state->PendingForecastUs, 0, sizeof(state->PendingForecastUs));
    return 1;
}



WDNP_GB_TECH_INLINE void WdnpGameBubbleTechMemoryExpertReset(
    WDNP_GB_TECH_MEMORY_EXPERT_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

WDNP_GB_TECH_INLINE int WdnpGameBubbleTechMemoryExpertPublish(
    WDNP_GB_TECH_MEMORY_EXPERT_STATE *state, uint32_t mode,
    double candidate_us, uint32_t min_us, uint32_t max_us)
{
    if (!state) return 0;
    if (mode > 2u) mode = 0u;
    if (mode == 0u) {
        WdnpGameBubbleTechMemoryExpertReset(state);
        return 0;
    }
    if (state->Mode != mode) {
        WdnpGameBubbleTechMemoryExpertReset(state);
        state->Mode = (uint8_t)mode;
    }
    state->PendingValid = 0u;
    state->PendingForecastUs = 0.0;
    if (!WdnpGameBubbleTechFinite(candidate_us) || candidate_us <= 0.0 ||
        min_us == 0u || max_us < min_us ||
        candidate_us < (double)min_us || candidate_us > (double)max_us)
        return 0;
    state->PendingForecastUs = candidate_us;
    state->PendingValid = 1u;
    return 1;
}

/* Independent walk-forward MAE; idle gaps are excluded and the Pattern
 * Memory database's own hit/miss counters are never written here. */
WDNP_GB_TECH_INLINE int WdnpGameBubbleTechMemoryExpertScore(
    WDNP_GB_TECH_MEMORY_EXPERT_STATE *state, uint32_t mode,
    double actual_us, int idle_gap)
{
    double error;
    if (!state) return 0;
    if (mode == 0u || mode > 2u || state->Mode != mode) {
        WdnpGameBubbleTechMemoryExpertReset(state);
        return 0;
    }
    if (!state->PendingValid) return 0;
    state->PendingValid = 0u;
    if (idle_gap || !WdnpGameBubbleTechFinite(actual_us) || actual_us <= 0.0) {
        state->PendingForecastUs = 0.0;
        return 0;
    }
    error = fabs(actual_us - state->PendingForecastUs);
    state->PendingForecastUs = 0.0;
    if (!WdnpGameBubbleTechFinite(error)) return 0;
    if (state->Samples == 0u) state->ErrorMeanUs = error;
    else state->ErrorMeanUs +=
        (error - state->ErrorMeanUs) / ((double)state->Samples + 1.0);
    if (!WdnpGameBubbleTechFinite(state->ErrorMeanUs) ||
        state->ErrorMeanUs < 0.0)
        state->ErrorMeanUs = 0.0;
    if (state->Samples < UINT32_MAX) state->Samples++;
    return 1;
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechFlowResetDirection(
    WDNP_GB_TECH_FLOW_STATE *state, int outbound)
{
    if (!state) return;
    if (outbound) {
        WdnpGameBubbleTechKalmanReset(&state->TxKalman);
        WdnpGameBubbleTechConditionalReset(&state->TxConditional);
        WdnpGameBubbleTechConformalReset(&state->TxConformal);
        WdnpGameBubbleTechHazardReset(&state->TxHazard);
        WdnpGameBubbleTechBocpdReset(&state->TxBocpd);
        WdnpGameBubbleTechFixedShareReset(&state->TxFixedShare);
        WdnpGameBubbleTechMemoryExpertReset(&state->TxMemoryExpert);
        WdnpGameBubbleTechExpertCompareReset(&state->TxExpertCompare);
    } else {
        WdnpGameBubbleTechKalmanReset(&state->RxKalman);
        WdnpGameBubbleTechConditionalReset(&state->RxConditional);
        WdnpGameBubbleTechConformalReset(&state->RxConformal);
        WdnpGameBubbleTechHazardReset(&state->RxHazard);
        WdnpGameBubbleTechBocpdReset(&state->RxBocpd);
        WdnpGameBubbleTechFixedShareReset(&state->RxFixedShare);
        WdnpGameBubbleTechMemoryExpertReset(&state->RxMemoryExpert);
        WdnpGameBubbleTechExpertCompareReset(&state->RxExpertCompare);
    }
}

WDNP_GB_TECH_INLINE void WdnpGameBubbleTechFlowResetAll(
    WDNP_GB_TECH_FLOW_STATE *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

#undef WDNP_GB_TECH_INLINE

#endif
