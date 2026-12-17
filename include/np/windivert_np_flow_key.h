#ifndef __WINDIVERT_NP_FLOW_KEY_H
#define __WINDIVERT_NP_FLOW_KEY_H

#include <stdint.h>

/* Convert a 16-byte IPv6 address in wire/network byte order into the four
 * host-order 32-bit words used by WDNP_FLOW_KEY. This is representation
 * conversion only; it performs no scope-id or mapped-address normalization. */
#if defined(_MSC_VER)
#define WDNP_FLOW_KEY_INLINE static __inline
#else
#define WDNP_FLOW_KEY_INLINE static inline
#endif

WDNP_FLOW_KEY_INLINE int WdnpFlowKeyDecodeIpv6(
    uint32_t words[4], const uint8_t address[16])
{
    uint32_t i;
    if (!words || !address) return 0;
    for (i = 0; i < 4u; ++i) {
        const uint8_t *p = address + (i * 4u);
        words[i] = ((uint32_t)p[0] << 24) |
                   ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8) |
                   (uint32_t)p[3];
    }
    return 1;
}

#undef WDNP_FLOW_KEY_INLINE
#endif
