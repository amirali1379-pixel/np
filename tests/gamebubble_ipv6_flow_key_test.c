#include <stdio.h>
#include <stdint.h>
#include "../include/np/windivert_np_flow_key.h"
#include "../np-c/windivert_np_gameflow.h"

static int check(int condition, const char *name)
{
    if (!condition) {
        printf("FAIL: %s\n", name);
        return 0;
    }
    return 1;
}

static int test_family_aware_gameflow(void)
{
    WDNP_GAMEFLOW_TUPLE_V2 tuple = {
        {0x20010db8u, 0x00000001u, 0x02030405u, 0xfedcba98u},
        {0x26064700u, 0x00000000u, 0x00000000u, 0x00000001u},
        40000u, 443u, 6u, 6u
    };
    WDNP_GAMEFLOW_TUPLE_V2 v4 = {
        {0x0a000001u, 0u, 0u, 0u},
        {0x08080808u, 0u, 0u, 0u},
        1234u, 443u, 17u, 4u
    };
    WDNP_GAMEFLOW_TUPLE_V2 invalid = {{1u,2u,3u,4u},{5u,6u,7u,8u},
                                      1u,2u,17u,5u};

    if (!check(WdnpGameFlowNormalizeTupleV2(&tuple, 0, 0x0a000001u, 0x0a000002u),
               "IPv6 inbound normalization accepted") ||
        !check(tuple.SrcIP[0] == 0x26064700u && tuple.SrcIP[1] == 0u &&
               tuple.SrcIP[2] == 0u && tuple.SrcIP[3] == 1u,
               "IPv6 destination becomes canonical source") ||
        !check(tuple.DstIP[0] == 0x20010db8u && tuple.DstIP[1] == 1u &&
               tuple.DstIP[2] == 0x02030405u && tuple.DstIP[3] == 0xfedcba98u,
               "all 128 bits preserved in reverse direction") ||
        !check(tuple.SrcPort == 443u && tuple.DstPort == 40000u,
               "ports reverse with IPv6 addresses"))
        return 0;

    if (!check(WdnpGameFlowNormalizeTupleV2(&v4, 1, 0x0a000001u, 0x0a000002u),
               "IPv4 normalization accepted") ||
        !check(v4.SrcIP[0] == 0x0a000002u,
               "IPv4 NAT source translation retained"))
        return 0;

    if (!check(!WdnpGameFlowNormalizeTupleV2(&invalid, 0, 0u, 0u),
               "unknown family rejected") ||
        !check(invalid.SrcIP[0] == 1u && invalid.DstIP[0] == 5u,
               "invalid family leaves tuple untouched"))
        return 0;
    return 1;
}

int main(void)
{
    const uint8_t address[16] = {
        0x20,0x01,0x0d,0xb8, 0x00,0x00,0x00,0x01,
        0x02,0x03,0x04,0x05, 0xfe,0xdc,0xba,0x98
    };
    uint32_t words[4] = {0,0,0,0};

    if (!WdnpFlowKeyDecodeIpv6(words, address))
        return check(0, "valid IPv6 address accepted") ? 0 : 1;
    if (!check(words[0] == 0x20010db8u, "word 0 network byte order") ||
        !check(words[1] == 0x00000001u, "word 1 network byte order") ||
        !check(words[2] == 0x02030405u, "word 2 network byte order") ||
        !check(words[3] == 0xfedcba98u, "word 3 network byte order"))
        return 1;
    if (!check(!WdnpFlowKeyDecodeIpv6(words, NULL), "null address rejected") ||
        !check(!WdnpFlowKeyDecodeIpv6(NULL, address), "null output rejected"))
        return 1;
    if (!test_family_aware_gameflow()) return 1;
    puts("PASS: IPv6 flow-key address conversion preserves all 128 bits in canonical word order.");
    puts("PASS: family-aware GameFlow normalization preserves IPv6 and retains IPv4 NAT behavior.");
    return 0;
}
