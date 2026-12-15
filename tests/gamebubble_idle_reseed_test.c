#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../include/np/windivert_np_gamebubble_math.h"

static void test_preserves_observed_idle_gap(void)
{
    /* Regression: previous code replaced every idle gap with max_interval,
     * so a 250ms gap could seed a 20s forecast. */
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        250000ULL, 200u, 20000000u) == 250000ULL);
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        1500000ULL, 200u, 20000000u) == 1500000ULL);
}

static void test_clamps_only_out_of_range_observations(void)
{
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        100ULL, 200u, 20000000u) == 200ULL);
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        25000000ULL, 200u, 20000000u) == 20000000ULL);
}

static void test_idle_detection_uses_the_flow_forecast(void)
{
    /* A 250ms cadence is not idle just because IdleResetMs is 200ms. */
    assert(!WdnpGameBubbleIsIdleGap(
        250000ULL, 250000ULL, 250000ULL, 200000ULL));

    /* A packet modestly late versus its own forecast remains continuous. */
    assert(!WdnpGameBubbleIsIdleGap(
        350000ULL, 350000ULL, 250000ULL, 200000ULL));

    /* Reset only after the packet is later than the forecast plus grace. */
    assert(WdnpGameBubbleIsIdleGap(
        451000ULL, 451000ULL, 250000ULL, 200000ULL));

    /* During warm-up there is no cadence baseline, so retain observations. */
    assert(!WdnpGameBubbleIsIdleGap(
        250000ULL, 250000ULL, 0ULL, 200000ULL));
    assert(!WdnpGameBubbleIsIdleGap(
        150000ULL, 150000ULL, 0ULL, 200000ULL));

    /* An arrival before the predicted deadline is never an idle gap. */
    assert(!WdnpGameBubbleIsIdleGap(
        250000ULL, 250000ULL, 300000ULL, 200000ULL));
}

static void test_invalid_bounds_remain_ordered(void)
{
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        500ULL, 1000u, 500u) == 1000ULL);
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        0ULL, 0u, 0u) == 1ULL);
}


static void test_hybrid_logic3_policy(void)
{
    /* Logic 3 alone combines the reset-based path with legacy rollback
     * continuity. Existing selector values keep their original policy. */
    assert(!WdnpGameBubbleIsHybridModelLogic(0u));
    assert(!WdnpGameBubbleIsHybridModelLogic(1u));
    assert(!WdnpGameBubbleIsHybridModelLogic(2u));
    assert(WdnpGameBubbleIsHybridModelLogic(3u));

    assert(!WdnpGameBubbleHybridPreservesTimestampRollback(1u, 1));
    assert(!WdnpGameBubbleHybridPreservesTimestampRollback(2u, 1));
    assert(WdnpGameBubbleHybridPreservesTimestampRollback(3u, 1));
    assert(!WdnpGameBubbleHybridPreservesTimestampRollback(3u, 0));

    /* Logic 3 uses its own online mixture, leaving the legacy adaptive
     * selector state untouched; disagreement protection follows its explicit configuration. */
    assert(!WdnpGameBubbleShouldUseAdaptiveModelSelection(1u, 0));
    assert(!WdnpGameBubbleShouldUseAdaptiveModelSelection(3u, 0));
    assert(WdnpGameBubbleShouldUseAdaptiveModelSelection(1u, 1));
    assert(!WdnpGameBubbleShouldUseDisagreementGuard(1u, 0));
    assert(!WdnpGameBubbleShouldUseDisagreementGuard(3u, 0));
    assert(WdnpGameBubbleShouldUseDisagreementGuard(1u, 1));
    assert(WdnpGameBubbleShouldUseDisagreementGuard(3u, 1));
}

int main(void)
{
    test_preserves_observed_idle_gap();
    test_clamps_only_out_of_range_observations();
    test_invalid_bounds_remain_ordered();
    test_idle_detection_uses_the_flow_forecast();
    test_hybrid_logic3_policy();
    puts("GameBubble idle-reseed tests: PASS");
    return 0;
}
