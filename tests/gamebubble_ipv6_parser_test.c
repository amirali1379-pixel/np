#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../include/np/windivert_np_ipv6_parse.h"

static int check(int condition, const char *name)
{
    if (!condition) {
        printf("FAIL: %s\n", name);
        return 0;
    }
    return 1;
}

static void init_packet(uint8_t *p, uint8_t next, uint16_t payload)
{
    memset(p, 0, 1024);
    p[0] = 0x60u;
    p[4] = (uint8_t)(payload >> 8);
    p[5] = (uint8_t)payload;
    p[6] = next;
    p[8] = 0x20u; p[9] = 0x01u; p[23] = 0x01u;
    p[24] = 0x26u; p[25] = 0x06u; p[39] = 0x02u;
}

static void put_udp(uint8_t *p, uint32_t off)
{
    p[off] = 0x12u; p[off + 1u] = 0x34u;
    p[off + 2u] = 0x01u; p[off + 3u] = 0xbbu;
    p[off + 4u] = 0u; p[off + 5u] = 8u;
}

static void put_tcp(uint8_t *p, uint32_t off)
{
    p[off] = 0x13u; p[off + 1u] = 0x88u;
    p[off + 2u] = 0x01u; p[off + 3u] = 0xbbu;
    p[off + 12u] = 0x50u;
}

int main(void)
{
    uint8_t p[1024];
    WDNP_IPV6_PARSE_RESULT r;

    init_packet(p, 6u, 20u);
    put_tcp(p, 40u);
    if (!check(WdnpIpv6ParseL3(p, 60u, 8u, &r), "base IPv6 TCP parsed") ||
        !check(r.Protocol == 6u && r.L4Offset == 40u, "base TCP protocol and offset") ||
        !check(!r.IsFragment && !r.IsFirstFragment, "unfragmented packet has no fragment flags") ||
        !check(r.SrcPort == 0x1388u && r.DstPort == 443u, "base TCP ports") ||
        !check(r.SrcIP[0] == 0x20u && r.DstIP[0] == 0x26u, "128-bit addresses copied"))
        return 1;

    init_packet(p, 0u, 16u);
    p[40] = 17u; p[41] = 0u; put_udp(p, 48u);
    if (!check(WdnpIpv6ParseL3(p, 56u, 8u, &r), "Hop-by-Hop plus UDP parsed") ||
        !check(r.Protocol == 17u && r.L4Offset == 48u, "Hop-by-Hop advances L4 offset") ||
        !check(r.SrcPort == 0x1234u && r.DstPort == 443u, "UDP ports after extension"))
        return 1;

    init_packet(p, 43u, 24u);
    p[40] = 60u; p[41] = 0u;
    p[48] = 17u; p[49] = 0u;
    put_udp(p, 56u);
    if (!check(WdnpIpv6ParseL3(p, 64u, 8u, &r), "Routing and Destination chain parsed") ||
        !check(r.L4Offset == 56u && r.Protocol == 17u, "multi-extension chain offset"))
        return 1;

    init_packet(p, 44u, 28u);
    p[40] = 6u; p[41] = 0u; p[42] = 0u; p[43] = 1u;
    put_tcp(p, 48u);
    if (!check(WdnpIpv6ParseL3(p, 68u, 8u, &r), "first fragment TCP parsed") ||
        !check(r.IsFragment && r.IsFirstFragment && r.MoreFragments,
               "first fragment metadata preserved"))
        return 1;

    init_packet(p, 44u, 28u);
    p[40] = 6u; p[43] = 8u; put_tcp(p, 48u);
    if (!check(!WdnpIpv6ParseL3(p, 68u, 8u, &r),
               "non-initial fragment rejected without transport tuple"))
        return 1;

    init_packet(p, 51u, 20u);
    p[40] = 17u; p[41] = 1u; put_udp(p, 52u);
    if (!check(WdnpIpv6ParseL3(p, 60u, 8u, &r), "AH plus UDP parsed") ||
        !check(r.L4Offset == 52u && r.Protocol == 17u, "AH length formula"))
        return 1;

    init_packet(p, 0u, 8u);
    p[40] = 17u; p[41] = 2u;
    if (!check(!WdnpIpv6ParseL3(p, 48u, 8u, &r),
               "truncated extension header rejected"))
        return 1;

    init_packet(p, 44u, 36u);
    p[40] = 44u; p[41] = 0u;
    p[48] = 6u; p[49] = 0u;
    p[56] = 6u; p[57] = 0u;
    if (!check(!WdnpIpv6ParseL3(p, 76u, 8u, &r),
               "duplicate fragment header rejected"))
        return 1;

    init_packet(p, 60u, 16u);
    p[40] = 0u; p[41] = 0u; /* Hop-by-Hop in an invalid non-first position. */
    p[48] = 17u; p[49] = 0u; put_udp(p, 56u);
    if (!check(!WdnpIpv6ParseL3(p, 64u, 8u, &r),
               "Hop-by-Hop header must be first"))
        return 1;

    init_packet(p, 60u, 80u);
    {
        uint32_t i;
        for (i = 0u; i < 9u; ++i) {
            uint32_t off = 40u + i * 8u;
            p[off] = (i == 8u) ? 17u : 60u;
            p[off + 1u] = 0u;
        }
        put_udp(p, 112u);
    }
    if (!check(!WdnpIpv6ParseL3(p, 120u, 8u, &r),
               "extension header count limit enforced"))
        return 1;

    init_packet(p, 60u, 520u);
    p[40] = 60u; p[41] = 31u; /* 256-byte extension. */
    p[296] = 17u; p[297] = 31u; /* Second 256-byte extension exceeds budget. */
    put_udp(p, 552u);
    if (!check(!WdnpIpv6ParseL3(p, 560u, 8u, &r),
               "aggregate extension byte budget enforced"))
        return 1;

    init_packet(p, 50u, 8u);
    if (!check(WdnpIpv6ParseL3(p, 48u, 8u, &r) &&
               r.Protocol == 50u && r.L4Offset == 40u &&
               r.SrcPort == 0u && r.DstPort == 0u,
               "ESP remains opaque terminal protocol"))
        return 1;

    init_packet(p, 59u, 0u);
    if (!check(WdnpIpv6ParseL3(p, 40u, 8u, &r) &&
               r.Protocol == 59u && r.L4Offset == 40u,
               "valid empty No-Next-Header packet accepted"))
        return 1;
    init_packet(p, 6u, 0u);
    if (!check(!WdnpIpv6ParseL3(p, 40u, 8u, &r),
               "zero-payload jumbogram/nonempty protocol rejected"))
        return 1;

    init_packet(p, 6u, 20u);
    if (!check(!WdnpIpv6ParseL3(p, 50u, 8u, &r),
               "truncated declared IPv6 payload rejected"))
        return 1;

    puts("PASS: bounded IPv6 base, extension, AH, fragment and malformed-packet parsing.");
    return 0;
}
