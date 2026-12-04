#ifndef __WINDIVERT_NP_GAMEBUBBLE_MATH_H
#define __WINDIVERT_NP_GAMEBUBBLE_MATH_H

#include <stdint.h>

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

#endif /* __WINDIVERT_NP_GAMEBUBBLE_MATH_H */
