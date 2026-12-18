#ifndef WDNP_CAKE_ARITHMETIC_H
#define WDNP_CAKE_ARITHMETIC_H

#include <stdint.h>
#include <limits.h>

/* CAKE's 16.16 fixed-point byte-time conversion, kept portable so the exact
 * production arithmetic can be tested under both GCC and MSVC. */
static inline uint64_t WdnpCakeComputeTransmitTimeNs(
    uint32_t packet_bytes, uint64_t time_per_byte_fp, unsigned shift)
{
    uint64_t scaled;
    if (time_per_byte_fp == 0) return 0;
    if (packet_bytes != 0 &&
        time_per_byte_fp > UINT64_MAX / (uint64_t)packet_bytes) {
        scaled = UINT64_MAX >> shift;
    } else {
        scaled = ((uint64_t)packet_bytes * time_per_byte_fp) >> shift;
    }
    return scaled == 0 ? 1 : scaled;
}

static inline uint64_t WdnpCakeSaturatingAddU64(uint64_t a, uint64_t b)
{
    return UINT64_MAX - a < b ? UINT64_MAX : a + b;
}

/* Exact floor(a*b/divisor) without overflowing the intermediate product.
 * The remainder product is safe for the small CAKE divisors (8000 and 100).
 */
static inline uint64_t WdnpCakeMulDivSatU64(
    uint64_t a, uint64_t b, uint64_t divisor)
{
    uint64_t quotient;
    uint64_t remainder;
    uint64_t whole;
    uint64_t fraction;
    if (divisor == 0) return UINT64_MAX;
    quotient = a / divisor;
    remainder = a % divisor;
    if (quotient != 0 && b > UINT64_MAX / quotient) return UINT64_MAX;
    whole = quotient * b;
    if (remainder != 0 && b > UINT64_MAX / remainder) return UINT64_MAX;
    fraction = (remainder * b) / divisor;
    return WdnpCakeSaturatingAddU64(whole, fraction);
}

#endif
