#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../DNSM-C/dns_mux/windivert_dns_mux_persist_crc.h"

int main(void)
{
    static const char vector[] = "123456789";
    char payload[] = "DNS cache payload";
    uint32_t crc = DnsMuxPersistCrc32(vector, sizeof(vector) - 1);
    uint32_t original = DnsMuxPersistCrc32(payload, sizeof(payload) - 1);

    assert(crc == 0xCBF43926u);
    payload[5] ^= 0x01;
    assert(DnsMuxPersistCrc32(payload, sizeof(payload) - 1) != original);

    puts("PASS: DNS cache persistence payload CRC-32 detects corruption");
    return 0;
}
