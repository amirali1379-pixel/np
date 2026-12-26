#include <math.h>
#include <stdio.h>
#include <string.h>
#include "windivert_np_gamebubble_math.h"
#include "windivert_np_gamebubble_tech.h"
#include "windivert_np_gamebubble_memory.h"

static unsigned failures;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s\n", message); \
        failures++; \
    } \
} while (0)

static int finite_value(double value)
{
    return WdnpGameBubbleTechFinite(value);
}

static void test_kalman_constant(void)
{
    WDNP_GB_TECH_KALMAN_STATE state;
    double forecast = 0.0;
    unsigned i;
    WdnpGameBubbleTechKalmanReset(&state);
    CHECK(WdnpGameBubbleTechKalmanUpdate(&state, 1000.0, 100.0, 50000.0, 0),
          "Kalman initializes from first positive interval");
    CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 50000.0, &forecast),
          "Kalman publishes after initialization");
    for (i = 0; i < 100u; ++i) {
        CHECK(WdnpGameBubbleTechKalmanScore(&state, 1000.0, 0),
              "Kalman scores pending constant forecast");
        CHECK(WdnpGameBubbleTechKalmanUpdate(&state, 1000.0, 100.0, 50000.0, 0),
              "Kalman updates constant interval");
        CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 50000.0, &forecast),
              "Kalman republishes constant forecast");
    }
    CHECK(forecast >= 900.0 && forecast <= 1100.0,
          "constant cadence remains near its observed interval");
    CHECK(finite_value(state.MeasurementVarianceUs2) &&
          state.MeasurementVarianceUs2 >= 10000.0,
          "measurement variance respects its 100us squared floor");
    CHECK(finite_value(state.ModelProbability[0]) &&
          finite_value(state.ModelProbability[1]) &&
          finite_value(state.ModelProbability[2]),
          "all IMM model probabilities remain finite");
    CHECK(fabs(state.ModelProbability[0] + state.ModelProbability[1] +
               state.ModelProbability[2] - 1.0) < 1e-9,
          "IMM model probabilities remain normalized");
}

static void test_kalman_trend_and_shift(void)
{
    WDNP_GB_TECH_KALMAN_STATE state;
    double forecast = 0.0;
    unsigned i;
    WdnpGameBubbleTechKalmanReset(&state);
    CHECK(WdnpGameBubbleTechKalmanUpdate(&state, 1000.0, 100.0, 50000.0, 0),
          "trend test initializes");
    CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 50000.0, &forecast),
          "trend test initial publish");
    for (i = 1; i <= 80u; ++i) {
        double actual = 1000.0 + (double)i * 12.0;
        (void)WdnpGameBubbleTechKalmanScore(&state, actual, 0);
        CHECK(WdnpGameBubbleTechKalmanUpdate(&state, actual, 100.0, 50000.0, 0),
              "Kalman accepts rising cadence");
        CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 50000.0, &forecast),
              "Kalman publishes rising cadence");
    }
    CHECK(finite_value(forecast) && forecast >= 100.0 && forecast <= 50000.0,
          "trend forecast remains finite and bounded");
    CHECK(state.TrendUs[1] > 0.0,
          "IMM trend model learns a positive cadence slope");

    for (i = 0; i < 40u; ++i) {
        (void)WdnpGameBubbleTechKalmanScore(&state, 3000.0, 0);
        CHECK(WdnpGameBubbleTechKalmanUpdate(&state, 3000.0, 100.0, 50000.0, 0),
              "Kalman accepts cadence step");
        CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 50000.0, &forecast),
              "Kalman publishes after cadence step");
    }
    CHECK(forecast > 1800.0 && forecast <= 50000.0,
          "noisy/constant IMM bank responds to a cadence step");
}

static void test_kalman_invalid_and_large_input(void)
{
    WDNP_GB_TECH_KALMAN_STATE state;
    double forecast = 0.0;
    WdnpGameBubbleTechKalmanReset(&state);
    CHECK(!WdnpGameBubbleTechKalmanUpdate(&state, 0.0, 100.0, 2000000.0, 0),
          "zero interval is not admitted to Kalman state");
    CHECK(WdnpGameBubbleTechKalmanUpdate(&state, 1e300, 100.0, 2000000.0, 0),
          "very large finite interval is safely bounded before update");
    CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 2000000.0, &forecast),
          "large-input state still publishes");
    CHECK(finite_value(forecast) && forecast >= 100.0 && forecast <= 2000000.0,
          "large-input forecast remains finite and inside configured bounds");
    CHECK(WdnpGameBubbleTechKalmanScore(&state, 1e300, 0),
          "large actual can be scored without NaN");
    CHECK(finite_value(state.ErrorEwmaUs),
          "large prediction error remains finite");
    CHECK(WdnpGameBubbleTechKalmanPublish(&state, 100.0, 2000000.0, &forecast),
          "Kalman publishes before idle-gap rejection");
    CHECK(!WdnpGameBubbleTechKalmanScore(&state, 1000.0, 1),
          "idle-gap forecast is not scored");
    CHECK(!WdnpGameBubbleTechKalmanUpdate(&state, 1000.0, 100.0, 2000000.0, 1),
          "idle-gap interval does not update Kalman");
    CHECK(!WdnpGameBubbleTechKalmanScore(&state, 1000.0, 0),
          "idle-gap clears the pending Kalman forecast");
}

static void test_conditional_cells_and_warmup(void)
{
    WDNP_GB_TECH_CONDITIONAL_STATE state;
    double forecast = 0.0;
    unsigned i;
    uint8_t size_bucket = WdnpGameBubbleTechConditionalSizeBucket(128u);
    uint8_t position_bucket = WdnpGameBubbleTechConditionalPositionBucket(1u);
    WdnpGameBubbleTechConditionalReset(&state);
    CHECK(size_bucket == 7u, "size buckets use the shared floor(log2(size)) mapping");
    CHECK(WdnpGameBubbleTechConditionalSizeBucket(256u) == 8u,
          "adjacent power-of-two packet sizes use adjacent buckets");
    CHECK(WdnpGameBubbleTechConditionalPositionBucket(2u) == 1u,
          "position 2 has its own bucket");
    CHECK(WdnpGameBubbleTechConditionalPositionBucket(4u) == 2u &&
          WdnpGameBubbleTechConditionalPositionBucket(8u) == 3u &&
          WdnpGameBubbleTechConditionalPositionBucket(9u) == 4u,
          "position buckets are 3-4, 5-8 and 9+");

    for (i = 0; i < 8u; ++i) {
        CHECK(!WdnpGameBubbleTechConditionalPublish(
                  &state, 128u, 1u, 100.0, 50000.0, &forecast),
              "conditional forecast stays unavailable before eight samples");
        CHECK(WdnpGameBubbleTechConditionalUpdate(
                  &state, 1000.0, 100.0, 50000.0, 0),
              "conditional cell accepts a training interval");
    }
    CHECK(state.Samples[size_bucket][position_bucket] == 8u,
          "conditional cell reaches the eight-sample threshold");
    CHECK(WdnpGameBubbleTechConditionalPublish(
              &state, 128u, 1u, 100.0, 50000.0, &forecast),
          "conditional forecast becomes available at eight samples");
    CHECK(fabs(forecast - 1000.0) < 1e-9,
          "conditional forecast uses the selected cell EWMA");

    CHECK(WdnpGameBubbleTechConditionalScore(&state, 1200.0, 0),
          "conditional expert scores its pending forecast");
    CHECK(WdnpGameBubbleTechConditionalUpdate(
              &state, 1200.0, 100.0, 50000.0, 0),
          "conditional expert updates the scored cell");
    CHECK(fabs(state.IntervalMeanUs[size_bucket][position_bucket] - 1030.0) < 1e-9,
          "conditional EWMA uses alpha 0.15");

    CHECK(!WdnpGameBubbleTechConditionalPublish(
              &state, 128u, 2u, 100.0, 50000.0, &forecast),
          "different packet position has an independent cold cell");
    CHECK(WdnpGameBubbleTechConditionalUpdate(
              &state, 4000.0, 100.0, 50000.0, 0),
          "independent position cell accepts its own sample");
    CHECK(state.Samples[size_bucket][1] == 1u,
          "position 2 sample does not contaminate position 1");
    CHECK(state.Samples[size_bucket][0] == 9u,
          "position 1 retains its own sample count");
}

static void test_conditional_idle_gap_and_large_input(void)
{
    WDNP_GB_TECH_CONDITIONAL_STATE state;
    double forecast = 0.0;
    double old_mean;
    unsigned i;
    uint8_t bucket = WdnpGameBubbleTechConditionalSizeBucket(64u);
    WdnpGameBubbleTechConditionalReset(&state);
    for (i = 0; i < 8u; ++i) {
        (void)WdnpGameBubbleTechConditionalPublish(
            &state, 64u, 1u, 100.0, 2000000.0, &forecast);
        CHECK(WdnpGameBubbleTechConditionalUpdate(
            &state, 1000.0, 100.0, 2000000.0, 0),
            "conditional idle test warms its cell");
    }
    CHECK(WdnpGameBubbleTechConditionalPublish(
        &state, 64u, 1u, 100.0, 2000000.0, &forecast),
        "conditional idle test has a forecast");
    old_mean = state.IntervalMeanUs[bucket][0];
    CHECK(!WdnpGameBubbleTechConditionalScore(&state, 5000.0, 1),
          "idle-gap sample is not scored");
    CHECK(!WdnpGameBubbleTechConditionalUpdate(
        &state, 5000.0, 100.0, 2000000.0, 1),
        "idle-gap sample is not learned");
    CHECK(state.Samples[bucket][0] == 8u &&
          state.IntervalMeanUs[bucket][0] == old_mean,
          "idle-gap leaves conditional cell unchanged");

    WdnpGameBubbleTechConditionalReset(&state);
    CHECK(!WdnpGameBubbleTechConditionalPublish(
        &state, 64u, 1u, 100.0, 2000000.0, &forecast),
        "cold conditional cell has no forecast");
    CHECK(!WdnpGameBubbleTechConditionalUpdate(
        &state, 0.0, 100.0, 2000000.0, 0),
        "zero interval is not learned");
    CHECK(WdnpGameBubbleTechConditionalPublish(
        &state, 64u, 1u, 100.0, 2000000.0, &forecast) == 0,
        "zero interval did not increase conditional support");
    CHECK(WdnpGameBubbleTechConditionalUpdate(
        &state, 1e300, 100.0, 2000000.0, 0),
        "very large conditional interval is safely bounded");
    CHECK(state.IntervalMeanUs[bucket][0] == 2000000.0,
          "conditional mean clamps very large interval to configured maximum");
    for (i = 1; i < 8u; ++i) {
        (void)WdnpGameBubbleTechConditionalPublish(
            &state, 64u, 1u, 100.0, 2000000.0, &forecast);
        CHECK(WdnpGameBubbleTechConditionalUpdate(
            &state, 2000000.0, 100.0, 2000000.0, 0),
            "conditional cell accumulates to its minimum sample count");
    }
    CHECK(WdnpGameBubbleTechConditionalPublish(
        &state, 64u, 1u, 100.0, 2000000.0, &forecast),
        "conditional cell publishes after eight accepted samples");
    CHECK(finite_value(forecast) && forecast == 2000000.0,
          "conditional output remains bounded after large input");
}

static void test_hazard_quantiles_and_ring(void)
{
    WDNP_GB_TECH_HAZARD_STATE state;
    unsigned i;
    WdnpGameBubbleTechHazardReset(&state);
    for (i = 1u; i <= 31u; ++i)
        CHECK(WdnpGameBubbleTechHazardObserve(
            &state, (uint64_t)i * 100u, (uint64_t)i, 0),
            "hazard accepts a distinct positive interval");
    CHECK(state.Samples == 31u && state.Q10Us == 0u && state.Q90Us == 0u,
          "hazard stays unpublished below 32 samples");
    CHECK(WdnpGameBubbleTechHazardObserve(&state, 3200u, 32u, 0),
          "hazard accepts its 32nd sample");
    CHECK(state.Samples == 32u && state.Q10Us == 4u && state.Q90Us == 29u,
          "hazard uses nearest-rank q10/q90 after warm-up");
    CHECK(!WdnpGameBubbleTechHazardObserve(&state, 3200u, 999u, 0),
          "duplicate packet timestamp cannot duplicate an interval");
    CHECK(!WdnpGameBubbleTechHazardObserve(&state, 3250u, 100000u, 1),
          "idle gap is excluded from hazard interval support");
    CHECK(state.Samples == 32u && state.Q90Us == 29u,
          "idle gap cannot inflate the q90 tail");
    for (i = 33u; i <= 96u; ++i)
        CHECK(WdnpGameBubbleTechHazardObserve(
            &state, (uint64_t)i * 100u, (uint64_t)i, 0),
            "hazard accepts ring replacement sample");
    CHECK(state.Samples == 64u && state.Next == 32u,
          "hazard ring remains fixed at 64 entries");
    CHECK(state.Q10Us == 39u && state.Q90Us == 90u,
          "quantiles are recomputed from the latest 64 intervals");
    CHECK(WdnpGameBubbleTechHazardObserve(&state, 100u, 1u, 0),
          "timestamp rollback resets stale hazard history before accepting data");
    CHECK(state.Samples == 1u && state.Q10Us == 0u && state.Q90Us == 0u,
          "rollback cannot preserve a stale high-tail distribution");
    WdnpGameBubbleTechHazardReset(&state);
    CHECK(state.Samples == 0u && state.LastObservedAtUs == 0u &&
          state.Q10Us == 0u && state.Q90Us == 0u,
          "hazard reset clears only its bounded local state");
}

static void test_hazard_spin_end_clamp(void)
{
    CHECK(WdnpGameBubbleTechHazardSpinEnd(10000u, 5000u, 4000u, 3000u) == 10000u,
          "N3 q90 before deadline clamps Spin-End to deadline");
    CHECK(WdnpGameBubbleTechHazardSpinEnd(10000u, 5000u, 7000u, 3000u) == 12000u,
          "N3 shortens only the Spin-End when q90 falls inside miss timeout");
    CHECK(WdnpGameBubbleTechHazardSpinEnd(10000u, 5000u, 20000u, 3000u) == 13000u,
          "N3 cannot extend the current deadline plus miss timeout");
    CHECK(WdnpGameBubbleTechHazardSpinEnd(UINT64_MAX - 5u,
              UINT64_MAX - 5u, 10u, 10u) == UINT64_MAX,
          "N3 end arithmetic saturates safely on UINT64 overflow");
    CHECK(WdnpGameBubbleTechHazardSpinEnd(0u, 5000u, 7000u, 3000u) == 0u,
          "N3 has no Spin-End without an eligible deadline");
}

static void test_conformal_window_and_alpha(void)
{
    WDNP_GB_TECH_CONFORMAL_STATE state;
    unsigned i;
    WdnpGameBubbleTechConformalReset(&state);
    CHECK(state.Alpha == 0.0,
          "N2 reset leaves its state byte-zero; first observation seeds alpha");
    for (i = 1u; i <= 15u; ++i)
        CHECK(WdnpGameBubbleTechConformalObserve(
            &state, (uint64_t)i * 100u, 1100u, 1000u,
            200u, 100u, 500u),
            "N2 accepts a unique forecast residual");
    CHECK(state.Samples == 15u && state.WidthUs == 0u,
          "N2 does not publish a width before 16 samples");
    CHECK(fabs(state.Alpha - 0.115) < 1e-12,
          "N2 alpha rises by 0.001 for each non-error sample");
    CHECK(WdnpGameBubbleTechConformalObserve(
        &state, 1600u, 1100u, 1000u, 200u, 100u, 500u),
        "N2 publishes at its 16th sample");
    CHECK(state.Samples == 16u && state.WidthUs == 100u,
          "N2 quantile is clamped to the direction minimum window");
    CHECK(fabs(state.Alpha - 0.116) < 1e-12,
          "N2 updates alpha before computing the new quantile");
    CHECK(!WdnpGameBubbleTechConformalObserve(
        &state, 1600u, 9000u, 1000u, 200u, 100u, 500u),
        "N2 ignores duplicate capture timestamps");
    CHECK(state.Samples == 16u,
          "duplicate capture timestamp cannot duplicate conformal residual");
    state.Mode = 1u;
    CHECK(WdnpGameBubbleTechConformalSelectWindow(
        &state, 1u, 500u, 100u, 500u) == 500u,
        "N2 Shadow keeps the existing window unchanged");
    state.Mode = 2u;
    CHECK(WdnpGameBubbleTechConformalSelectWindow(
        &state, 2u, 500u, 100u, 500u) == 100u,
        "N2 Active selects its trained conformal width");
    CHECK(WdnpGameBubbleTechConformalSelectWindow(
        &state, 0u, 500u, 100u, 500u) == 500u,
        "N2 Off keeps the existing window unchanged");
    state.Samples = 15u;
    CHECK(WdnpGameBubbleTechConformalSelectWindow(
        &state, 2u, 500u, 100u, 500u) == 500u,
        "N2 Active preserves the old window before 16 samples");

    WdnpGameBubbleTechConformalReset(&state);
    CHECK(WdnpGameBubbleTechConformalObserve(
        &state, 100u, 200u, 100u, 50u, 100u, 500u),
        "N2 records a residual outside its previous width");
    CHECK(fabs(state.Alpha - 0.091) < 1e-12,
          "N2 alpha falls by 0.009 when absolute error exceeds w");

    WdnpGameBubbleTechConformalReset(&state);
    for (i = 1u; i <= 16u; ++i)
        CHECK(WdnpGameBubbleTechConformalObserve(
            &state, (uint64_t)i * 100u, 5000u, 1000u,
            100u, 100u, 500u),
            "N2 accepts large residuals for conservative window growth");
    CHECK(state.WidthUs == 500u,
          "N2 conformal width is capped by the same-direction jitter ceiling");
    CHECK(fabs(state.Alpha - 0.01) < 1e-12,
          "N2 alpha has a hard lower bound of 0.01");

    WdnpGameBubbleTechConformalReset(&state);
    for (i = 1u; i <= 80u; ++i)
        CHECK(WdnpGameBubbleTechConformalObserve(
            &state, (uint64_t)i * 100u, 1010u, 1000u,
            200u, 50u, 1000u),
            "N2 replaces old residuals in its fixed ring");
    CHECK(state.Samples == 64u && state.Next == 16u,
          "N2 residual ring remains bounded at 64 samples");
    CHECK(state.WidthUs == 50u,
          "N2 lower clamp is re-applied after ring rollover");
    CHECK(!WdnpGameBubbleTechConformalObserve(
        &state, 100u, 9000u, 1000u, 200u, 50u, 1000u),
        "N2 timestamp rollback resets stale history without accepting the old sample");
    CHECK(state.Samples == 0u && state.LastObservedAtUs == 100u &&
          state.Alpha == 0.0,
          "N2 rollback resets ring, width and alpha independently");
}

static void test_bocpd_shadow_active_and_lifecycle(void)
{
    WDNP_GB_TECH_BOCPD_STATE state;
    unsigned i;
    int triggered = 0;
    WdnpGameBubbleTechBocpdReset(&state);
    for (i = 1u; i <= 100u; ++i) {
        CHECK(!WdnpGameBubbleTechBocpdObserve(
            &state, 1u, (uint64_t)i * 1000u, 1000.0, 1000.0,
            10000.0, 0), "BOCPD Shadow never triggers the existing reset path");
    }
    CHECK(state.Initialized && state.Observations == 100u &&
          finite_value(state.ChangeProbability) &&
          state.ChangeProbability >= 0.0 && state.ChangeProbability <= 1.0,
          "BOCPD Shadow publishes a bounded normalized change probability");
    CHECK(!WdnpGameBubbleTechBocpdObserve(
        &state, 1u, 101000u, 3000.0, 1000.0, 10000.0, 0),
        "BOCPD Shadow observes a cadence shift without changing behavior");
    CHECK(state.ChangeProbability > 0.5,
          "BOCPD Shadow reports the configured run-length change threshold");
    CHECK(!WdnpGameBubbleTechBocpdObserve(
        &state, 1u, 101000u, 9000.0, 1000.0, 10000.0, 0) &&
        state.Observations == 101u,
        "BOCPD duplicate timestamp cannot double-score a packet");

    WdnpGameBubbleTechBocpdReset(&state);
    for (i = 1u; i <= 100u; ++i)
        (void)WdnpGameBubbleTechBocpdObserve(
            &state, 2u, (uint64_t)i * 1000u, 1000.0, 1000.0,
            10000.0, 0);
    triggered = WdnpGameBubbleTechBocpdObserve(
        &state, 2u, 101000u, 3000.0, 1000.0, 10000.0, 0);
    CHECK(triggered && state.ChangeProbability > 0.5,
          "BOCPD Active triggers only above P(run<=2)>0.5");

    WdnpGameBubbleTechBocpdReset(&state);
    (void)WdnpGameBubbleTechBocpdObserve(
        &state, 2u, 1000u, 1000.0, 1000.0, 10000.0, 0);
    CHECK(!WdnpGameBubbleTechBocpdObserve(
        &state, 2u, 2000u, 1000000.0, 1000.0, 10000.0, 1) &&
        state.Observations == 0u && state.LastObservedAtUs == 2000u,
        "BOCPD idle gap resets its own state without producing a change trigger");
    CHECK(!WdnpGameBubbleTechBocpdObserve(
        &state, 2u, 1500u, 1000.0, 1000.0, 10000.0, 0) &&
        state.Observations == 0u,
        "BOCPD timestamp rollback resets stale history and does not score it");

    (void)WdnpGameBubbleTechBocpdObserve(
        &state, 2u, 3000u, 1000.0, 1000.0, 10000.0, 0);
    CHECK(!WdnpGameBubbleTechBocpdObserve(
        &state, 0u, 4000u, 1000.0, 1000.0, 10000.0, 0) &&
        state.Mode == 0u && !state.Initialized,
        "BOCPD Off clears only its own state");
}

static void test_fixed_share_walk_forward_and_modes(void)
{
    WDNP_GB_TECH_FIXED_SHARE_STATE state;
    double candidates[WDNP_GB_TECH_FIXED_SHARE_EXPERTS] = {0.0};
    double prediction = 0.0, weight_sum = 0.0;
    uint32_t i;
    WdnpGameBubbleTechFixedShareReset(&state);
    candidates[0] = 1000.0;
    candidates[1] = 2000.0;
    candidates[2] = 3000.0;
    candidates[19] = 1500.0; /* Pattern Memory candidate slot. */
    candidates[20] = 1100.0; /* N1 Kalman candidate slot. */
    candidates[21] = 1200.0; /* N6 Conditional candidate slot. */
    CHECK(WdnpGameBubbleTechFixedSharePublish(
        &state, 1u, candidates, WDNP_GB_TECH_FIXED_SHARE_EXPERTS,
        100u, 50000u, &prediction),
        "Fixed-Share Shadow computes an available candidate portfolio");
    CHECK(fabs(prediction - (9800.0 / 6.0)) < 1e-9 &&
          (state.PendingMask & (1u << 19)) != 0u &&
          (state.PendingMask & (1u << 20)) != 0u &&
          (state.PendingMask & (1u << 21)) != 0u,
        "Fixed-Share starts uniformly and retains Memory, N1 and N6 as separate slots");
    CHECK(WdnpGameBubbleTechFixedShareScore(&state, 1000.0),
          "Fixed-Share scores the pending forecasts on the next arrival");
    CHECK(state.Samples == 1u && state.PendingMask == 0u,
          "Fixed-Share consumes exactly one pending score");
    for (i = 0u; i < WDNP_GB_TECH_FIXED_SHARE_EXPERTS; ++i)
        if (i == 0u || i == 1u || i == 2u || i == 19u ||
            i == 20u || i == 21u)
            weight_sum += state.Weight[i];
    CHECK(fabs(weight_sum - 1.0) < 1e-9,
          "Fixed-Share weights normalize after exponential loss");
    CHECK(state.Weight[0] > state.Weight[1] &&
          state.Weight[0] > state.Weight[2] &&
          state.Weight[0] > state.Weight[19] &&
          state.Weight[0] > state.Weight[20] &&
          state.Weight[0] > state.Weight[21],
          "Fixed-Share rewards the best walk-forward expert");
    CHECK(state.Weight[1] >= 0.02 / 4.0 &&
          state.Weight[2] >= 0.02 / 4.0 &&
          state.Weight[19] >= 0.02 / 6.0 &&
          state.Weight[20] >= 0.02 / 6.0 &&
          state.Weight[21] >= 0.02 / 6.0,
          "Fixed-Share preserves 2% uniform exploration share across all six active candidates");
    CHECK(!WdnpGameBubbleTechFixedShareScore(&state, 1000.0),
          "Fixed-Share cannot score the same arrival twice");

    CHECK(WdnpGameBubbleTechFixedSharePublish(
        &state, 1u, candidates, WDNP_GB_TECH_FIXED_SHARE_EXPERTS,
        100u, 50000u, &prediction),
        "Fixed-Share Shadow continues publishing after walk-forward training");
    CHECK(prediction < 1875.0 && prediction >= 1000.0 && prediction <= 3000.0,
          "Fixed-Share shifts the portfolio toward the lower-error candidate");
    CHECK(WdnpGameBubbleTechFixedShareScore(&state, 1000000.0),
          "Fixed-Share safely scores a very large finite actual");
    CHECK(state.Samples == 2u,
          "Fixed-Share sample count advances once per scored packet");

    WdnpGameBubbleTechFixedShareReset(&state);
    CHECK(WdnpGameBubbleTechFixedSharePublish(
        &state, 2u, candidates, WDNP_GB_TECH_FIXED_SHARE_EXPERTS,
        100u, 50000u, &prediction) &&
        WdnpGameBubbleTechFixedShareScore(&state, 1000.0) &&
        state.Mode == 2u && state.Samples == 1u,
        "Fixed-Share Active maintains its own independently initialized lifecycle");

    CHECK(!WdnpGameBubbleTechFixedSharePublish(
        &state, 0u, candidates, WDNP_GB_TECH_FIXED_SHARE_EXPERTS,
        100u, 50000u, &prediction) &&
        state.Mode == 0u && !state.Initialized && state.PendingMask == 0u,
        "Fixed-Share Off clears only its own state");
    candidates[0] = 0.0;
    candidates[1] = 1e300;
    CHECK(!WdnpGameBubbleTechFixedSharePublish(
        &state, 2u, candidates, 2u, 100u, 50000u, &prediction),
        "Fixed-Share rejects zero and out-of-range candidates");
}

static void test_l2_union_n1_n6_candidate_slots(void)
{
    double candidate[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0.0};
    double error[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0.0};
    uint32_t samples[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0u};
    double next[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0.0};
    double selected = 0.0, result;
    candidate[20] = 1000.0;
    candidate[21] = 2000.0;
    error[20] = 10.0;
    error[21] = 100.0;
    samples[20] = samples[21] = 64u;
    result = WdnpGameBubbleL3BlendWithEvidenceMinN(
        candidate, error, samples, NULL, NULL,
        WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT, 3u, 0xFFFFFFFFu,
        0u, 100u, 50000u, next, 1500.0, 1.0);
    CHECK(next[20] == 1000.0 && next[21] == 2000.0 &&
          result >= 1000.0 && result <= 2000.0,
          "Logic 2 blend accepts distinct N1/N6 candidate slots 20 and 21");
    CHECK(WdnpGameBubbleL3BestExpertOverrideN(
        candidate, error, samples, NULL, NULL,
        WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT, 0u, 100u, 50000u,
        &selected) && selected == 1000.0,
        "Logic 2 best-expert selector evaluates the N1/N6 slots without truncation");
}

static void test_pattern_memory_drift_guard(void)
{
    WDNP_GB_MEMORY_DRIFT_STATE flow, untouched;
    uint32_t flags = 0u, i, shadowed = 0u;
    memset(&flow, 0, sizeof(flow));
    memset(&untouched, 0, sizeof(untouched));
    for (i = 0u; i < WDNP_GBM_DRIFT_SCORE_WINDOW; ++i) {
        flags = WdnpGbMemoryDriftObserveStep(
            &flow, 1100u, 1000u, 1000u, 1, 1);
        if (flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) ++shadowed;
        if (i + 1u < WDNP_GBM_DRIFT_SCORE_WINDOW)
            CHECK((flags & WDNP_GBM_DRIFT_FLAG_ACTIVATED) == 0u,
                  "Drift Guard waits for all 16 paired scored predictions");
    }
    CHECK((flags & WDNP_GBM_DRIFT_FLAG_ACTIVATED) != 0u &&
          (flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) != 0u &&
          flow.DriftGuardActive == 1u &&
          flow.DriftShadowPacketsRemaining == 256u,
          "worse Memory error activates a 256-packet per-flow Shadow window");
    CHECK(untouched.DriftGuardActive == 0u &&
          untouched.DriftShadowPacketsRemaining == 0u,
          "Drift Guard state is isolated between flows and directions");

    for (i = 0u; i < 255u; ++i) {
        flags = WdnpGbMemoryDriftObserveStep(&flow, 0u, 0u, 0u, 0, 1);
        if (flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) ++shadowed;
        CHECK((flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) != 0u,
              "Drift Guard remains Shadow during the 256-packet window");
    }
    CHECK(flow.DriftShadowPacketsRemaining == 1u &&
          flow.DriftGuardActive == 1u && shadowed == 256u,
          "activation packet is included in the exact 256-packet Shadow count");
    flags = WdnpGbMemoryDriftObserveStep(&flow, 0u, 0u, 0u, 0, 1);
    CHECK((flags & WDNP_GBM_DRIFT_FLAG_SHADOWED) == 0u &&
          flow.DriftShadowPacketsRemaining == 0u &&
          flow.DriftGuardActive == 0u,
          "Drift Guard returns to configured mode after exactly 256 packets");

    memset(&flow, 0, sizeof(flow));
    for (i = 0u; i < WDNP_GBM_DRIFT_SCORE_WINDOW; ++i) {
        flags = WdnpGbMemoryDriftObserveStep(
            &flow, 1000u, 1000u, 1100u, 1, 1);
    }
    CHECK((flags & WDNP_GBM_DRIFT_FLAG_ACTIVATED) == 0u &&
          flow.DriftGuardActive == 0u,
          "Drift Guard does not shadow Memory when Memory error is no worse than base");

    memset(&flow, 0, sizeof(flow));
    for (i = 0u; i < 8u; ++i)
        (void)WdnpGbMemoryDriftObserveStep(
            &flow, 1000u, 1000u, 1000u, 0, 1);
    CHECK(flow.DriftSamples == 0u,
          "idle/unscored packets never enter the 16-sample Drift Guard window");
    flow.DriftGuardActive = 1u;
    flow.DriftShadowPacketsRemaining = 100u;
    (void)WdnpGbMemoryDriftObserveStep(&flow, 0u, 0u, 0u, 0, 0);
    CHECK(flow.DriftGuardActive == 0u &&
          flow.DriftShadowPacketsRemaining == 0u &&
          flow.DriftSamples == 0u,
          "disabling Drift Guard clears only its runtime shadow state");

    CHECK(WdnpGbMemoryBlendDeadline(1000u, 2000u, 8u) == 1000u,
          "soft blend has zero weight at eight samples");
    CHECK(WdnpGbMemoryBlendDeadline(1000u, 2000u, 20u) == 1500u,
          "soft blend reaches half weight at twenty samples");
    CHECK(WdnpGbMemoryBlendDeadline(1000u, 2000u, 32u) == 2000u,
          "soft blend reaches full weight at thirty-two samples");
    CHECK(WdnpGbMemoryBlendDeadline(2000u, 1000u, 20u) == 1500u,
          "soft blend is symmetric when Memory deadline is earlier");
    CHECK(WdnpGbMemoryBlendDeadline(0u, 2000u, 32u) == 0u,
          "zero incumbent remains owned by the existing ColdArm gate");
}

static void test_memory_expert_walk_forward_isolation(void)
{
    WDNP_GB_TECH_MEMORY_EXPERT_STATE state;
    WdnpGameBubbleTechMemoryExpertReset(&state);
    CHECK(WdnpGameBubbleTechMemoryExpertPublish(
        &state, 1u, 1000.0, 100u, 50000u),
        "Memory Expert Shadow stores an eligible candidate");
    CHECK(WdnpGameBubbleTechMemoryExpertScore(
        &state, 1u, 1100.0, 0) &&
        state.Samples == 1u && fabs(state.ErrorMeanUs - 100.0) < 1e-9,
        "Memory Expert records its own first walk-forward absolute error");
    CHECK(WdnpGameBubbleTechMemoryExpertPublish(
        &state, 1u, 1000.0, 100u, 50000u),
        "Memory Expert republishes independently");
    CHECK(WdnpGameBubbleTechMemoryExpertScore(
        &state, 1u, 900.0, 0) &&
        state.Samples == 2u && fabs(state.ErrorMeanUs - 100.0) < 1e-9,
        "Memory Expert uses a bounded running MAE without touching database counters");
    CHECK(WdnpGameBubbleTechMemoryExpertPublish(
        &state, 1u, 1000.0, 100u, 50000u),
        "Memory Expert accepts another pending candidate");
    CHECK(!WdnpGameBubbleTechMemoryExpertScore(
        &state, 1u, 9000.0, 1) &&
        state.Samples == 2u && !state.PendingValid,
        "Memory Expert excludes idle-gap observations from its score");
    CHECK(WdnpGameBubbleTechMemoryExpertPublish(
        &state, 2u, 1200.0, 100u, 50000u) &&
        state.Samples == 0u && state.ErrorMeanUs == 0.0,
        "Memory Expert mode transition starts an independent score lifecycle");
    CHECK(WdnpGameBubbleTechMemoryExpertScore(
        &state, 2u, 1e300, 0) && finite_value(state.ErrorMeanUs),
        "Memory Expert safely scores very large finite errors");
    CHECK(!WdnpGameBubbleTechMemoryExpertPublish(
        &state, 0u, 1000.0, 100u, 50000u) &&
        state.Mode == 0u && state.Samples == 0u &&
        !state.PendingValid && state.ErrorMeanUs == 0.0,
        "Memory Expert Off clears only its own state");
}

static void test_expert_compare_64_sample_gate(void)
{
    WDNP_GB_TECH_EXPERT_COMPARE_STATE state;
    double selected;
    unsigned i;
    WdnpGameBubbleTechExpertCompareReset(&state);
    for (i = 0u; i < WDNP_GB_TECH_EXPERT_SCORE_WINDOW; ++i) {
        WdnpGameBubbleTechExpertComparePublish(
            &state, 1200.0, 1000.0, 1, 1100.0, 1);
        WdnpGameBubbleTechExpertCompareScore(&state, 1000.0, 0);
    }
    CHECK(state.BaseKalman.Samples == 64u &&
          state.BaseConditional.Samples == 64u &&
          state.Kalman.Samples == 64u && state.Conditional.Samples == 64u,
          "N1/N6 selection uses 64 paired incumbent and candidate outcomes");
    CHECK(state.Kalman.EwmaUs <= state.BaseKalman.EwmaUs * 0.95,
          "Kalman candidate demonstrates at least five percent lower paired EWMA error");
    selected = WdnpGameBubbleTechExpertCompareSelect(
        &state, 1u, 1u, 1200.0, 1000.0, 1100.0);
    CHECK(selected == 1200.0,
          "Shadow N1/N6 candidates never replace the incumbent");
    selected = WdnpGameBubbleTechExpertCompareSelect(
        &state, 2u, 2u, 1200.0, 1000.0, 1100.0);
    CHECK(selected == 1000.0,
          "Active selects the best N1/N6 candidate only after the 64-sample gate");

    for (i = 0u; i < WDNP_GB_TECH_EXPERT_SCORE_WINDOW; ++i) {
        WdnpGameBubbleTechExpertComparePublish(
            &state, 1000.0, 1300.0, 1, 1200.0, 1);
        WdnpGameBubbleTechExpertCompareScore(&state, 1000.0, 0);
    }
    CHECK(state.BaseKalman.Samples == 64u &&
          state.Kalman.Samples == 64u &&
          state.Kalman.EwmaUs > state.BaseKalman.EwmaUs,
          "rolling 64-sample evidence forgets the previously good candidate");
    selected = WdnpGameBubbleTechExpertCompareSelect(
        &state, 2u, 2u, 1000.0, 1300.0, 1200.0);
    CHECK(selected == 1000.0,
          "Active automatically reverts when N1/N6 no longer beat the incumbent");

    WdnpGameBubbleTechExpertComparePublish(
        &state, 1000.0, 900.0, 1, 950.0, 1);
    WdnpGameBubbleTechExpertCompareScore(&state, 100000.0, 1);
    CHECK(state.BaseKalman.Samples == 64u &&
          state.BaseConditional.Samples == 64u &&
          state.Kalman.Samples == 64u &&
          state.Conditional.Samples == 64u &&
          !state.PendingBaseValid && !state.PendingKalmanValid &&
          !state.PendingConditionalValid,
          "idle gaps clear pending paired forecasts without entering selection evidence");

    WdnpGameBubbleTechExpertCompareReset(&state);
    for (i = 0u; i < 32u; ++i) {
        WdnpGameBubbleTechExpertComparePublish(
            &state, 1200.0, 1000.0, 1, 1000.0, 1);
        WdnpGameBubbleTechExpertCompareScore(&state, 1000.0, 0);
    }
    for (i = 0u; i < 64u; ++i) {
        WdnpGameBubbleTechExpertComparePublish(
            &state, 1000.0, 0.0, 0, 0.0, 0);
        WdnpGameBubbleTechExpertCompareScore(&state, 1000.0, 0);
    }
    for (i = 0u; i < 32u; ++i) {
        WdnpGameBubbleTechExpertComparePublish(
            &state, 1000.0, 1000.0, 1, 1000.0, 1);
        WdnpGameBubbleTechExpertCompareScore(&state, 1000.0, 0);
    }
    CHECK(state.BaseKalman.Samples == 64u &&
          state.BaseConditional.Samples == 64u &&
          state.BaseKalman.EwmaUs > 0.0 &&
          state.BaseConditional.EwmaUs > 0.0,
          "each expert retains 64 incumbent errors from exactly its own paired packets");
}

static void test_direction_reset(void)
{
    WDNP_GB_TECH_FLOW_STATE state;
    memset(&state, 0, sizeof(state));
    state.TxKalman.Initialized = 1u;
    state.RxKalman.Initialized = 1u;
    state.TxConditional.Samples[1][1] = 9u;
    state.RxConditional.Samples[1][1] = 7u;
    state.TxConformal.Samples = 11u;
    state.RxConformal.Samples = 13u;
    state.TxHazard.Samples = 17u;
    state.RxHazard.Samples = 23u;
    state.TxBocpd.Initialized = 1u;
    state.RxBocpd.Initialized = 1u;
    state.TxFixedShare.Initialized = 1u;
    state.RxFixedShare.Initialized = 1u;
    state.TxMemoryExpert.PendingValid = 1u;
    state.RxMemoryExpert.PendingValid = 1u;
    state.TxExpertCompare.BaseKalman.Samples = 64u;
    state.TxExpertCompare.BaseConditional.Samples = 64u;
    state.RxExpertCompare.BaseKalman.Samples = 64u;
    state.RxExpertCompare.BaseConditional.Samples = 64u;
    WdnpGameBubbleTechFlowResetDirection(&state, 1);
    CHECK(state.TxKalman.Initialized == 0u &&
          state.TxConditional.Samples[1][1] == 0u &&
          state.TxConformal.Samples == 0u &&
          state.TxBocpd.Initialized == 0u &&
          state.TxFixedShare.Initialized == 0u &&
          state.TxMemoryExpert.PendingValid == 0u &&
          state.TxExpertCompare.BaseKalman.Samples == 0u &&
          state.TxExpertCompare.BaseConditional.Samples == 0u,
          "TX reset clears only TX expert state");
    CHECK(state.RxKalman.Initialized == 1u &&
          state.RxConditional.Samples[1][1] == 7u &&
          state.RxConformal.Samples == 13u &&
          state.RxHazard.Samples == 23u &&
          state.RxBocpd.Initialized == 1u &&
          state.RxFixedShare.Initialized == 1u &&
          state.RxMemoryExpert.PendingValid == 1u &&
          state.RxExpertCompare.BaseKalman.Samples == 64u &&
          state.RxExpertCompare.BaseConditional.Samples == 64u,
          "TX reset preserves RX expert state");
    WdnpGameBubbleTechFlowResetDirection(&state, 0);
    CHECK(state.RxKalman.Initialized == 0u &&
          state.RxConditional.Samples[1][1] == 0u &&
          state.RxConformal.Samples == 0u &&
          state.RxHazard.Samples == 0u &&
          state.RxBocpd.Initialized == 0u &&
          state.RxFixedShare.Initialized == 0u &&
          state.RxMemoryExpert.PendingValid == 0u,
          "RX reset clears RX expert state");
}

int main(void)
{
    test_kalman_constant();
    test_kalman_trend_and_shift();
    test_kalman_invalid_and_large_input();
    test_conditional_cells_and_warmup();
    test_conditional_idle_gap_and_large_input();
    test_hazard_quantiles_and_ring();
    test_hazard_spin_end_clamp();
    test_conformal_window_and_alpha();
    test_bocpd_shadow_active_and_lifecycle();
    test_fixed_share_walk_forward_and_modes();
    test_l2_union_n1_n6_candidate_slots();
    test_pattern_memory_drift_guard();
    test_memory_expert_walk_forward_isolation();
    test_expert_compare_64_sample_gate();
    test_direction_reset();
    if (failures) {
        fprintf(stderr, "GameBubble N1/N6 expert tests: FAIL (%u)\n", failures);
        return 1;
    }
    puts("GameBubble N1/N6 expert tests: PASS");
    return 0;
}
