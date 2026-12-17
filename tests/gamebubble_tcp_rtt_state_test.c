#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../include/np/windivert_np_tcp_rtt.h"

static int fail(const char *name)
{
    printf("FAIL: %s\n", name);
    return 1;
}

static int test_exact_ack(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 0;
    WdnpTcpRttTrackSegment(&p, 1200u, 1000000u);
    if (!p.valid || p.ambiguous) return fail("track first segment");
    if (!WdnpTcpRttProcessAck(&p, 1200u, 1025000u, &sample))
        return fail("exact ACK accepted");
    if (sample != 25000u || p.valid) return fail("exact ACK sample and retire");
    return 0;
}

static int test_sequence_wrap(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 0;
    WdnpTcpRttTrackSegment(&p, 0x00000010u, 2000000u);
    if (!WdnpTcpRttProcessAck(&p, 0x00000010u, 2010000u, &sample))
        return fail("wrapped exact ACK");
    if (sample != 10000u) return fail("wrapped sample duration");
    return 0;
}

static int test_cumulative_ack(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 77u;
    WdnpTcpRttTrackSegment(&p, 4000u, 3000000u);
    if (WdnpTcpRttProcessAck(&p, 4001u, 3010000u, &sample))
        return fail("cumulative ACK must not sample");
    if (sample != 0u || p.valid) return fail("cumulative ACK retires without sample");
    return 0;
}

static int test_old_ack_then_exact(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 0;
    WdnpTcpRttTrackSegment(&p, 5000u, 4000000u);
    if (WdnpTcpRttProcessAck(&p, 4999u, 4010000u, &sample))
        return fail("older ACK ignored");
    if (!p.valid) return fail("older ACK retains pending");
    if (!WdnpTcpRttProcessAck(&p, 5000u, 4020000u, &sample))
        return fail("subsequent exact ACK accepted");
    if (sample != 20000u) return fail("subsequent exact ACK sample");
    return 0;
}

static int test_pipeline_and_retransmit(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 0;
    WdnpTcpRttTrackSegment(&p, 6000u, 5000000u);
    WdnpTcpRttTrackSegment(&p, 7000u, 5001000u);
    if (!p.ambiguous) return fail("pipelined segment marks ambiguity");
    if (WdnpTcpRttProcessAck(&p, 6000u, 5010000u, &sample))
        return fail("pipelined window never samples");
    if (p.valid) return fail("ambiguous exact ACK retires");
    memset(&p, 0, sizeof(p));
    WdnpTcpRttTrackSegment(&p, 8000u, 6000000u);
    WdnpTcpRttTrackSegment(&p, 8000u, 6001000u);
    if (!p.ambiguous) return fail("retransmission marks Karn ambiguity");
    if (WdnpTcpRttProcessAck(&p, 8000u, 6010000u, &sample))
        return fail("retransmitted data never samples");
    return 0;
}

static int test_timeout_and_boundary(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 0;
    WdnpTcpRttTrackSegment(&p, 9000u, 7000000u);
    if (!WdnpTcpRttProcessAck(&p, 9000u, 17000000u, &sample))
        return fail("10 second boundary remains eligible");
    if (sample != 10000000u) return fail("10 second sample");
    WdnpTcpRttTrackSegment(&p, 10000u, 18000000u);
    if (WdnpTcpRttProcessAck(&p, 10000u, 28000001u, &sample))
        return fail("expired pending must not sample");
    if (p.valid || sample != 0u) return fail("expired pending retired");
    return 0;
}

static int test_nonmonotonic_clock_and_zero_time(void)
{
    WDNP_TCP_RTT_PENDING p = {0};
    uint64_t sample = 9u;
    WdnpTcpRttTrackSegment(&p, 11000u, 8000000u);
    if (WdnpTcpRttProcessAck(&p, 11000u, 7999999u, &sample))
        return fail("nonmonotonic ACK clock rejected");
    if (!p.valid || sample != 0u) return fail("nonmonotonic clock preserves pending");
    WdnpTcpRttTrackSegment(&p, 12000u, 0u);
    if (p.seq_end != 11000u || p.sent_us != 8000000u)
        return fail("zero timestamp ignored");
    return 0;
}

int main(void)
{
    if (test_exact_ack() || test_sequence_wrap() || test_cumulative_ack() ||
        test_old_ack_then_exact() || test_pipeline_and_retransmit() ||
        test_timeout_and_boundary() || test_nonmonotonic_clock_and_zero_time())
        return 1;
    puts("PASS: passive TCP RTT correlation exact ACK, wrap, cumulative ACK, stale ACK, Karn ambiguity and timeout.");
    return 0;
}
