#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../np-c/windivert_np_gamebubble_math.h"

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

static void test_invalid_bounds_remain_ordered(void)
{
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        500ULL, 1000u, 500u) == 1000ULL);
    assert(WdnpGameBubbleBoundIdleReseedInterval(
        0ULL, 0u, 0u) == 1ULL);
}

int main(void)
{
    test_preserves_observed_idle_gap();
    test_clamps_only_out_of_range_observations();
    test_invalid_bounds_remain_ordered();
    puts("GameBubble idle-reseed tests: PASS");
    return 0;
}
