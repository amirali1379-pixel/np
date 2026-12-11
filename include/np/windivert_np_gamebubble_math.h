#ifndef __WINDIVERT_NP_GAMEBUBBLE_MATH_H
#define __WINDIVERT_NP_GAMEBUBBLE_MATH_H

#include <stdint.h>

/* A fixed idle threshold must not reset a flow whose own forecast says
 * that the observed packet arrived on time. Treat a gap as idle only when it
 * exceeds the configured grace period AND is later than the previous forecast
 * by more than that same grace period. */
static __inline int WdnpGameBubbleIsIdleGap(
    uint64_t observed_interval_us,
    uint64_t now_us,
    uint64_t predicted_deadline_us,
    uint64_t idle_grace_us)
{
    if (observed_interval_us <= idle_grace_us)
        return 0;
    /* With no prior forecast the flow is still in warm-up. Its observed
     * interval is the only cadence evidence available, so do not reset it. */
    if (predicted_deadline_us == 0u)
        return 0;
    if (now_us <= predicted_deadline_us)
        return 0;
    return (now_us - predicted_deadline_us) > idle_grace_us;
}

/* An idle gap is an observation, not a request to seed the model at its
 * configured maximum interval. Preserve the observed cadence when it is
 * representable; clamp only values outside the model's valid interval range.
 *
 * Kept independent of Win32 so the exact production rule can be unit-tested
 * by the small standalone GameBubble test target. */
static __inline uint64_t WdnpGameBubbleBoundIdleReseedInterval(
    uint64_t observed_interval_us,
    uint32_t min_interval_us,
    uint32_t max_interval_us)
{
    if (min_interval_us == 0u)
        min_interval_us = 1u;
    if (max_interval_us < min_interval_us)
        max_interval_us = min_interval_us;

    if (observed_interval_us < (uint64_t)min_interval_us)
        return (uint64_t)min_interval_us;
    if (observed_interval_us > (uint64_t)max_interval_us)
        return (uint64_t)max_interval_us;
    return observed_interval_us;
}

/* Hybrid Logic 3 combines the reset-based current-model selection with the
 * legacy path's timestamp-rollback continuity. These policy helpers are kept
 * platform-independent so the production gates can be regression-tested. */
static __inline int WdnpGameBubbleIsHybridModelLogic(uint32_t model_logic)
{
    return model_logic == 3u;
}

static __inline int WdnpGameBubbleHybridPreservesTimestampRollback(
    uint32_t model_logic, int timestamp_rollback_continuity)
{
    return WdnpGameBubbleIsHybridModelLogic(model_logic) &&
           timestamp_rollback_continuity;
}

static __inline int WdnpGameBubbleShouldUseAdaptiveModelSelection(
    uint32_t model_logic, int configured)
{
    return configured || WdnpGameBubbleIsHybridModelLogic(model_logic);
}

static __inline int WdnpGameBubbleShouldUseDisagreementGuard(
    uint32_t model_logic, int configured)
{
    return configured || WdnpGameBubbleIsHybridModelLogic(model_logic);
}


#define WDNP_GB_L3_EXPERT_COUNT 7u

/* Platform-independent core of Logic 3's contextual online mixture.  Errors
 * are prequential EWMA absolute errors; signed and one-sided residual EWMAs
 * calibrate the asymmetric cost of a late versus early deadline.  next[] is
 * populated with the candidates that must be scored on the next arrival. */
static __inline double WdnpGameBubbleL3Blend(
    const double candidate[WDNP_GB_L3_EXPERT_COUNT],
    const double error[WDNP_GB_L3_EXPERT_COUNT],
    const double bias[WDNP_GB_L3_EXPERT_COUNT],
    const double early[WDNP_GB_L3_EXPERT_COUNT],
    const double late[WDNP_GB_L3_EXPERT_COUNT],
    const uint32_t samples[WDNP_GB_L3_EXPERT_COUNT],
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double next[WDNP_GB_L3_EXPERT_COUNT], double incumbent)
{
    double weights[WDNP_GB_L3_EXPERT_COUNT];
    double total = 0.0, weighted = 0.0, weighted_bias = 0.0;
    double weighted_asymmetry = 0.0, correction, bound;
    uint32_t i, valid = 0u;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        double e, reliability, context = 1.0;
        next[i] = 0.0;
        if (candidate[i] != candidate[i] ||
            candidate[i] < (double)min_us ||
            candidate[i] > (double)max_us ||
            candidate[i] > 1.0e300 || candidate[i] < -1.0e300) {
            weights[i] = 0.0;
            continue;
        }
        next[i] = candidate[i];
        e = error[i];
        if (samples[i] < 3u || e != e || e < 1.0 || e > 1.0e300)
            reliability = 1.0;
        else
            reliability = 1.0 / (e + (double)min_us * 0.05 + 1.0);
        if (regime == 1u) {
            if (i == 1u || i == 4u) context = 1.45;
            if (i == 2u || i == 3u) context = 0.55;
        } else if (regime == 2u) {
            if (i == 0u || i == 4u) context = 1.35;
            if (i == 2u || i == 3u) context = 0.70;
        } else if (regime == 3u) {
            if (i == 0u || i == 6u) context = 1.30;
            if (i == 1u || i == 5u) context = 0.75;
        } else {
            if (i == 2u || i == 3u) context = 1.25;
            if (i == 1u) context = 0.85;
        }
        weights[i] = reliability * context;
        if (weights[i] > 0.0 && weights[i] < 1.0e300) {
            total += weights[i];
            valid++;
        } else weights[i] = 0.0;
    }
    if (valid < 2u || total <= 1.0e-300 || total > 1.0e300)
        return incumbent;
    total = 0.0;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        if (weights[i] > 0.0) {
            weights[i] /= 1.0; /* retain raw loss ratio until capped */
            weights[i] /= (double)valid; /* scale prevents overflow */
            if (weights[i] > 0.55) weights[i] = 0.55;
            total += weights[i];
        }
    }
    if (total <= 1.0e-300) return incumbent;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        if (weights[i] > 0.0) {
            double b = bias[i], a = early[i], l = late[i];
            weighted += weights[i] * candidate[i];
            if (b != b || b > 1.0e300 || b < -1.0e300) b = 0.0;
            if (a != a || a < 0.0 || a > 1.0e300) a = 0.0;
            if (l != l || l < 0.0 || l > 1.0e300) l = 0.0;
            weighted_bias += weights[i] * b;
            weighted_asymmetry += weights[i] * (l - a);
        }
    }
    if (weighted != weighted || weighted <= 0.0) return incumbent;
    weighted /= total;
    weighted_bias /= total;
    weighted_asymmetry /= total;
    correction = 0.10 * weighted_bias - 0.10 * weighted_asymmetry;
    bound = weighted * 0.10;
    if (correction > bound) correction = bound;
    if (correction < -bound) correction = -bound;
    weighted += correction;
    if (weighted < (double)min_us) weighted = (double)min_us;
    if (weighted > (double)max_us) weighted = (double)max_us;
    return weighted;
}

#endif /* __WINDIVERT_NP_GAMEBUBBLE_MATH_H */
