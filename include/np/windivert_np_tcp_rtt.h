#ifndef __WINDIVERT_NP_TCP_RTT_H
#define __WINDIVERT_NP_TCP_RTT_H

#include <stdint.h>

/* Portable, bounded state for Karn-safe passive TCP RTT sampling.
 * This helper deliberately does not parse packets or infer UDP RTT. */
typedef struct _WDNP_TCP_RTT_PENDING {
    uint32_t seq_end;
    uint64_t sent_us;
    uint8_t valid;
    uint8_t ambiguous;
} WDNP_TCP_RTT_PENDING;

#if defined(_MSC_VER)
#define WDNP_TCP_RTT_INLINE static __inline
#else
#define WDNP_TCP_RTT_INLINE static inline
#endif

/* Process an ACK for one direction's outstanding data.
 * Returns 1 only for an exact, unambiguous ACK within the 10s lifetime.
 * Modular comparison handles sequence wrap without signed overflow. */
WDNP_TCP_RTT_INLINE int WdnpTcpRttProcessAck(
    WDNP_TCP_RTT_PENDING *pending, uint32_t ack, uint64_t now_us,
    uint64_t *sample_us)
{
    uint32_t forward;
    uint64_t age;

    if (sample_us) *sample_us = 0;
    if (!pending || !pending->valid) return 0;

    if (now_us > pending->sent_us) {
        age = now_us - pending->sent_us;
        if (age > 10000000ULL) {
            pending->valid = 0;
            pending->ambiguous = 0;
            return 0;
        }
    } else {
        return 0;
    }

    forward = ack - pending->seq_end;
    if (forward == 0u && !pending->ambiguous) {
        if (sample_us) *sample_us = age;
        pending->valid = 0;
        pending->ambiguous = 0;
        return 1;
    }

    /* ACK at/after boundary in the forward half of sequence space is
     * cumulative/ambiguous: retire without sampling. Older ACKs are ignored. */
    if (forward < 0x80000000u) {
        pending->valid = 0;
        pending->ambiguous = 0;
    }
    return 0;
}

/* Register a data/SYN/FIN sequence boundary. A second outstanding segment,
 * including a retransmission, makes the entire window ineligible (Karn). */
WDNP_TCP_RTT_INLINE void WdnpTcpRttTrackSegment(
    WDNP_TCP_RTT_PENDING *pending, uint32_t seq_end, uint64_t now_us)
{
    if (!pending || now_us == 0u) return;
    if (!pending->valid) {
        pending->seq_end = seq_end;
        pending->sent_us = now_us;
        pending->valid = 1;
        pending->ambiguous = 0;
    } else {
        pending->ambiguous = 1;
    }
}

#undef WDNP_TCP_RTT_INLINE
#endif
