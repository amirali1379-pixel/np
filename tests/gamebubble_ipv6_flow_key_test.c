#include <stdio.h>
#include <stdint.h>
#include "../include/np/windivert_np_flow_key.h"

static int check(int condition, const char *name)
{
    if (!condition) {
        printf("FAIL: %s\n", name);
        return 0;
    }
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
    puts("PASS: IPv6 flow-key address conversion preserves all 128 bits in canonical word order.");
    return 0;
}
