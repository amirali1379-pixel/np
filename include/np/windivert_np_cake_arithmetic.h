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

#endif
