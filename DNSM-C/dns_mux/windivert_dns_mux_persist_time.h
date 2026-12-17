#ifndef DNSMUX_PERSIST_TIME_H
#define DNSMUX_PERSIST_TIME_H

#include <stdint.h>

/* Persist monotonic cache deadlines as remaining durations, never as raw
 * GetTickCount64 values that are meaningless after a reboot. */
static inline int DnsMuxPersistCaptureRemaining(
    uint64_t now_ms,
    uint64_t expire_ms,
    uint64_t stale_until_ms,
    uint64_t *expire_remaining_ms,
    uint64_t *stale_remaining_ms)
{
    if (!expire_remaining_ms || !stale_remaining_ms) return 0;
    if (stale_until_ms <= now_ms) return 0;

    *expire_remaining_ms = expire_ms > now_ms ? expire_ms - now_ms : 0;
    *stale_remaining_ms = stale_until_ms - now_ms;
    return *expire_remaining_ms <= *stale_remaining_ms;
}

static inline int DnsMuxPersistRestoreRemaining(
    uint64_t now_ms,
    uint64_t expire_remaining_ms,
    uint64_t stale_remaining_ms,
    uint64_t max_lifetime_ms,
    uint64_t *expire_ms,
    uint64_t *stale_until_ms)
{
    if (!expire_ms || !stale_until_ms) return 0;
    if (expire_remaining_ms > stale_remaining_ms ||
        stale_remaining_ms > max_lifetime_ms ||
        stale_remaining_ms > UINT64_MAX - now_ms)
        return 0;

    *expire_ms = now_ms + expire_remaining_ms;
    *stale_until_ms = now_ms + stale_remaining_ms;
    return 1;
}

#endif /* DNSMUX_PERSIST_TIME_H */
