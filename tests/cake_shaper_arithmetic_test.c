#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include "../include/np/windivert_np_cake_arithmetic.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\\n", __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
    const unsigned shift = 16u;
    uint64_t normal = WdnpCakeComputeTransmitTimeNs(1500u, 65536u, shift);
    uint64_t overflow = WdnpCakeComputeTransmitTimeNs(
        UINT32_MAX, UINT64_MAX, shift);
    CHECK(normal == 1500u);
    CHECK(overflow == (UINT64_MAX >> shift));
    CHECK(WdnpCakeComputeTransmitTimeNs(1u, 1u, shift) == 1u);
    CHECK(WdnpCakeComputeTransmitTimeNs(0u, 65536u, shift) == 1u);
    CHECK(WdnpCakeSaturatingAddU64(UINT64_MAX - 5u, 10u) == UINT64_MAX);
    CHECK(WdnpCakeSaturatingAddU64(100u, 200u) == 300u);
    CHECK(WdnpCakeSaturatingAddU64(UINT64_MAX, 0u) == UINT64_MAX);
    CHECK(WdnpCakeMulDivSatU64(1000000u, 8000u, 8000u) == 1000000u);
    CHECK(WdnpCakeMulDivSatU64(UINT64_MAX, 100u, 100u) == UINT64_MAX);
    CHECK(WdnpCakeMulDivSatU64(UINT64_MAX, UINT32_MAX, 8000u) == UINT64_MAX);
    CHECK(WdnpCakeMulDivSatU64(999u, 50u, 100u) == 499u);
    CHECK(WdnpCakeMulDivSatU64(1u, 10u, 0u) == UINT64_MAX);
    puts("PASS: production CAKE shaper arithmetic boundary tests");
    return 0;
}
