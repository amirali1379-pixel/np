#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../DNSM-C/dns_mux/windivert_dns_mux_persist_time.h"

int main(void)
{
    uint64_t expire_remaining = 0, stale_remaining = 0;
    uint64_t expire = 0, stale_until = 0;

    assert(DnsMuxPersistCaptureRemaining(10000, 15000, 20000,
                                         &expire_remaining, &stale_remaining));
    assert(expire_remaining == 5000 && stale_remaining == 10000);
    assert(DnsMuxPersistRestoreRemaining(500, expire_remaining, stale_remaining,
                                         90000000, &expire, &stale_until));
    assert(expire == 5500 && stale_until == 10500);

    /* Expired but still inside the stale window. */
    assert(DnsMuxPersistCaptureRemaining(20000, 15000, 25000,
                                         &expire_remaining, &stale_remaining));
    assert(expire_remaining == 0 && stale_remaining == 5000);
    assert(DnsMuxPersistRestoreRemaining(100, expire_remaining, stale_remaining,
                                         90000000, &expire, &stale_until));
    assert(expire == 100 && stale_until == 5100);

    assert(!DnsMuxPersistCaptureRemaining(30000, 15000, 25000,
                                          &expire_remaining, &stale_remaining));
    assert(!DnsMuxPersistRestoreRemaining(100, 6000, 5000, 90000000,
                                          &expire, &stale_until));
    assert(!DnsMuxPersistRestoreRemaining(UINT64_MAX - 5, 1, 10, 90000000,
                                          &expire, &stale_until));

    puts("PASS: DNS cache persistence stores/restores monotonic remaining lifetimes safely");
    return 0;
}
