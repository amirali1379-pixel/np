/*
 * Bounded, non-blocking DNS-Mux work queue.
 * The packet hook copies only a domain; no packet or WinDivert state is queued.
 */
#ifndef WINDIVERT_RELAY_DNS_ASYNC_H
#define WINDIVERT_RELAY_DNS_ASYNC_H
#include <stdint.h>
#include <string.h>
#define RLY_DNS_ASYNC_QUEUE_CAPACITY       128u
#define RLY_DNS_ASYNC_DOMAIN_MAX           256u
#define RLY_DNS_ASYNC_QUEUE_MAX_AGE_MS     5000u

typedef struct _RLY_DNS_ASYNC_QUERY {
    char Domain[RLY_DNS_ASYNC_DOMAIN_MAX];
    uint64_t EnqueuedAtMs;
} RLY_DNS_ASYNC_QUERY;

typedef struct _RLY_DNS_ASYNC_QUEUE {
    RLY_DNS_ASYNC_QUERY Items[RLY_DNS_ASYNC_QUEUE_CAPACITY];
    uint32_t Head;
    uint32_t Count;
    int ActiveValid;
    char ActiveDomain[RLY_DNS_ASYNC_DOMAIN_MAX];
    uint64_t Accepted;
    uint64_t Coalesced;
    uint64_t Rejected;
    uint64_t Expired;
    uint64_t ShutdownDropped;
} RLY_DNS_ASYNC_QUEUE;

enum {
    RLY_DNS_ASYNC_REJECTED = 0,
    RLY_DNS_ASYNC_ENQUEUED = 1,
    RLY_DNS_ASYNC_COALESCED = 2
};

static inline int RlyDnsAsyncDomainEqual(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static inline int RlyDnsAsyncCopyDomain(char out[RLY_DNS_ASYNC_DOMAIN_MAX],
                                         const char *domain)
{
    uint32_t i;
    if (!out || !domain || domain[0] == '\0') return 0;
    for (i = 0; i < RLY_DNS_ASYNC_DOMAIN_MAX; ++i) {
        if (domain[i] == '\0') {
            if (i == 0) return 0;
            memcpy(out, domain, (size_t)i + 1u);
            return 1;
        }
    }
    return 0;
}

/* Caller serializes Submit/Pop/Complete/Discard with its queue lock. */
static inline int RlyDnsAsyncQueueSubmit(RLY_DNS_ASYNC_QUEUE *queue,
                                          const char *domain,
                                          uint64_t now_ms)
{
    char copy[RLY_DNS_ASYNC_DOMAIN_MAX];
    uint32_t i, slot;
    if (!queue || !RlyDnsAsyncCopyDomain(copy, domain)) {
        if (queue) ++queue->Rejected;
        return RLY_DNS_ASYNC_REJECTED;
    }
    if (queue->ActiveValid &&
        RlyDnsAsyncDomainEqual(queue->ActiveDomain, copy)) {
        ++queue->Coalesced;
        return RLY_DNS_ASYNC_COALESCED;
    }
    for (i = 0; i < queue->Count; ++i) {
        slot = (queue->Head + i) % RLY_DNS_ASYNC_QUEUE_CAPACITY;
        if (RlyDnsAsyncDomainEqual(queue->Items[slot].Domain, copy)) {
            ++queue->Coalesced;
            return RLY_DNS_ASYNC_COALESCED;
        }
    }
    if (queue->Count >= RLY_DNS_ASYNC_QUEUE_CAPACITY) {
        ++queue->Rejected;
        return RLY_DNS_ASYNC_REJECTED;
    }
    slot = (queue->Head + queue->Count) % RLY_DNS_ASYNC_QUEUE_CAPACITY;
    memcpy(queue->Items[slot].Domain, copy, sizeof(copy));
    queue->Items[slot].EnqueuedAtMs = now_ms;
    ++queue->Count;
    ++queue->Accepted;
    return RLY_DNS_ASYNC_ENQUEUED;
}

static inline int RlyDnsAsyncQueuePop(RLY_DNS_ASYNC_QUEUE *queue,
                                       RLY_DNS_ASYNC_QUERY *out)
{
    if (!queue || !out || queue->Count == 0 || queue->ActiveValid) return 0;
    *out = queue->Items[queue->Head];
    queue->Head = (queue->Head + 1u) % RLY_DNS_ASYNC_QUEUE_CAPACITY;
    --queue->Count;
    memcpy(queue->ActiveDomain, out->Domain, sizeof(queue->ActiveDomain));
    queue->ActiveValid = 1;
    return 1;
}

static inline void RlyDnsAsyncQueueComplete(RLY_DNS_ASYNC_QUEUE *queue,
                                             const char *domain)
{
    if (!queue || !queue->ActiveValid ||
        !RlyDnsAsyncDomainEqual(queue->ActiveDomain, domain)) return;
    queue->ActiveValid = 0;
    queue->ActiveDomain[0] = '\0';
}

static inline int RlyDnsAsyncQueryExpired(const RLY_DNS_ASYNC_QUERY *query,
                                           uint64_t now_ms)
{
    return query && now_ms >= query->EnqueuedAtMs &&
           now_ms - query->EnqueuedAtMs > RLY_DNS_ASYNC_QUEUE_MAX_AGE_MS;
}

static inline void RlyDnsAsyncQueueNoteExpired(RLY_DNS_ASYNC_QUEUE *queue)
{
    if (queue) ++queue->Expired;
}

static inline void RlyDnsAsyncQueueRejectLast(RLY_DNS_ASYNC_QUEUE *queue)
{
    if (!queue) return;
    if (queue->Count > 0) --queue->Count;
    ++queue->Rejected;
}

static inline void RlyDnsAsyncQueueDiscardPending(RLY_DNS_ASYNC_QUEUE *queue)
{
    if (!queue) return;
    queue->ShutdownDropped += queue->Count;
    queue->Head = 0;
    queue->Count = 0;
}
#endif /* WINDIVERT_RELAY_DNS_ASYNC_H */
