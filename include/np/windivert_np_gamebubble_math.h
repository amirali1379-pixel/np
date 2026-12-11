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

#endif /* __WINDIVERT_NP_GAMEBUBBLE_MATH_H */
