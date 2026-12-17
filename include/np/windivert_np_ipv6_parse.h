#ifndef __WINDIVERT_NP_IPV6_PARSE_H
#define __WINDIVERT_NP_IPV6_PARSE_H

#include <stdint.h>

#define WDNP_IPV6_MAX_EXT_HEADERS 8u
#define WDNP_IPV6_MAX_EXT_BYTES   256u

typedef struct _WDNP_IPV6_PARSE_RESULT {
    uint8_t SrcIP[16];
    uint8_t DstIP[16];
    uint8_t Protocol;
    uint32_t L4Offset;
    uint16_t SrcPort;
    uint16_t DstPort;
    uint8_t IsFragment;
    uint8_t IsFirstFragment;
    uint8_t MoreFragments;
} WDNP_IPV6_PARSE_RESULT;

#if defined(_MSC_VER)
#define WDNP_IPV6_INLINE static __inline
#else
#define WDNP_IPV6_INLINE static inline
#endif

WDNP_IPV6_INLINE uint16_t WdnpIpv6ReadBe16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* Bounded IPv6 L3 parser. Supports Hop-by-Hop, Routing, Destination Options,
 * Fragment and AH extension headers. Unknown/opaque next headers are returned
 * as terminal protocols with no transport ports. Jumbograms and non-initial
 * fragments are rejected so callers can fail open without inventing tuples. */
WDNP_IPV6_INLINE int WdnpIpv6ParseL3(const uint8_t *packet, uint32_t length,
                                     uint8_t max_ext_headers,
                                     WDNP_IPV6_PARSE_RESULT *result)
{
    uint32_t offset = 40u, packet_end, ext_bytes = 0u, ext_count = 0u;
    uint8_t next, fragment_seen = 0u;
    uint16_t payload_len;

    if (!packet || !result || length < 40u || (packet[0] >> 4) != 6u)
        return 0;
    payload_len = WdnpIpv6ReadBe16(packet + 4u);
    if (payload_len == 0u) return 0; /* jumbograms are not supported */
    packet_end = 40u + (uint32_t)payload_len;
    if (packet_end > length) return 0;

    result->SrcPort = 0u;
    result->DstPort = 0u;
    result->IsFragment = 0u;
    result->IsFirstFragment = 1u;
    result->MoreFragments = 0u;
    result->L4Offset = 40u;
    for (ext_count = 0u; ext_count < 16u; ++ext_count) {
        /* Extension count is capped by caller and by a hard safety ceiling. */
        uint32_t ext_len;
        uint8_t current = packet[offset < packet_end ? offset - 1u : 6u];
        (void)current;
        next = packet[offset == 40u ? 6u : offset - 1u];

        if (next == 0u || next == 43u || next == 60u) {
            if (ext_count >= (max_ext_headers ? max_ext_headers :
                              WDNP_IPV6_MAX_EXT_HEADERS) ||
                offset + 2u > packet_end) return 0;
            ext_len = ((uint32_t)packet[offset + 1u] + 1u) * 8u;
            if (ext_len < 8u || ext_len > packet_end - offset) return 0;
        } else if (next == 44u) {
            uint16_t fragment;
            if (fragment_seen || ext_count >=
                (max_ext_headers ? max_ext_headers : WDNP_IPV6_MAX_EXT_HEADERS) ||
                offset + 8u > packet_end) return 0;
            fragment_seen = 1u;
            fragment = WdnpIpv6ReadBe16(packet + offset + 2u);
            if ((packet[offset + 1u] != 0u) || (fragment & 0x0006u) != 0u)
                return 0;
            result->IsFragment = 1u;
            result->MoreFragments = (uint8_t)(fragment & 1u);
            result->IsFirstFragment = (uint8_t)((fragment & 0xfff8u) == 0u);
            if (!result->IsFirstFragment) return 0;
            ext_len = 8u;
        } else if (next == 51u) {
            if (ext_count >= (max_ext_headers ? max_ext_headers :
                              WDNP_IPV6_MAX_EXT_HEADERS) ||
                offset + 2u > packet_end) return 0;
            ext_len = ((uint32_t)packet[offset + 1u] + 2u) * 4u;
            if (ext_len < 12u || ext_len > packet_end - offset) return 0;
        } else {
            break;
        }

        if (ext_len > WDNP_IPV6_MAX_EXT_BYTES - ext_bytes) return 0;
        ext_bytes += ext_len;
        next = packet[offset];
        offset += ext_len;
        ext_count++;
    }
    if (ext_count == 16u) return 0;

    result->Protocol = next;
    result->L4Offset = offset;
    result->SrcPort = 0u;
    result->DstPort = 0u;

    if (next == 6u) {
        uint32_t tcp_hlen;
        if (packet_end - offset < 20u) return 0;
        tcp_hlen = (uint32_t)(packet[offset + 12u] >> 4) * 4u;
        if (tcp_hlen < 20u || tcp_hlen > packet_end - offset) return 0;
        result->SrcPort = WdnpIpv6ReadBe16(packet + offset);
        result->DstPort = WdnpIpv6ReadBe16(packet + offset + 2u);
    } else if (next == 17u) {
        uint16_t udp_len;
        if (packet_end - offset < 8u) return 0;
        udp_len = WdnpIpv6ReadBe16(packet + offset + 4u);
        if (udp_len < 8u ||
            (!result->MoreFragments && udp_len > packet_end - offset))
            return 0;
        result->SrcPort = WdnpIpv6ReadBe16(packet + offset);
        result->DstPort = WdnpIpv6ReadBe16(packet + offset + 2u);
    }

    {
        uint32_t i;
        for (i = 0u; i < 16u; ++i) {
            result->SrcIP[i] = packet[8u + i];
            result->DstIP[i] = packet[24u + i];
        }
    }
    return 1;
}

#undef WDNP_IPV6_INLINE
#endif
