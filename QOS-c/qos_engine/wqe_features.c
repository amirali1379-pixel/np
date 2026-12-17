/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_features.c
 *
 *  QoS Engine — Feature extraction implementation (109 signals).
 *
 *  STANDALONE: وابسته به wqe_features.h, wqe_flow.h, wqe_parser.h,
 *              wqe_dpi.h, wqe_periodicity.h, wqe_util.h, wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeFeatStateCreate/Destroy: در flow lifecycle صدا زده می‌شود
 *      - WqeFeatUpdate: در hot path (per packet)
 *      - WqeFeatExtract: از classifier (on-demand)
 *      - WqeFeatSingle: از policy برای rule matching
 *      - feature vector snapshot: در WQE_FLOW.feat_vec_snapshot
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_features.h"
#include "wqe_flow.h"
#include "wqe_parser.h"
#include "wqe_dpi.h"
#include "wqe_periodicity.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct FEAT_GLOBAL_S {
    volatile LONG     initialized;

    /* Stats */
    volatile LONG64   updates;
    volatile LONG64   extracts;
    volatile LONG64   single_calls;
    volatile LONG64   state_creates;
    volatile LONG64   state_destroys;
    volatile LONG64   expensive_extracts;
    volatile LONG64   nan_returns;
    volatile LONG64   not_ready;
    volatile LONG     states_live;
    volatile LONG     states_peak;
} FEAT_GLOBAL;

static FEAT_GLOBAL g_feat = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Feature state structure
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Opaque WQE_FEAT_STATE implementation.
 *
 * Memory layout (per flow):
 *   - 3 ring buffers (intervals, sizes, seqs)
 *   - EWMA for pps/bps smoothing
 *   - counters for idle/burst
 *   - cached last update
 *   - cumulative stats
 *
 * Total ≈ 2 KB per flow.
 */

struct WQE_FEAT_STATE_S {
    /* ─── Ring buffers ─── */
    double     interval_ring[WQE_FEAT_INTERVAL_RING];
    uint32_t   interval_head;
    uint32_t   interval_count;

    double     size_ring[WQE_FEAT_SIZE_RING]; /* outbound profile (legacy layout) */
    uint32_t   size_head;
    uint32_t   size_count;

    double     interval_ring_in[WQE_FEAT_INTERVAL_RING];
    uint32_t   interval_head_in;
    uint32_t   interval_count_in;
    double     size_ring_in[WQE_FEAT_SIZE_RING];
    uint32_t   size_head_in;
    uint32_t   size_count_in;

    uint32_t   seq_ring[WQE_FEAT_SEQ_RING];
    uint32_t   seq_head;
    uint32_t   seq_count;

    /* ─── Burst detection ─── */
    uint32_t   burst_pkt_count;
    WQE_TIME_MS burst_start_ms;
    WQE_TIME_MS last_gap_ms;
    uint32_t   burst_len_max;
    uint32_t   burst_pkt_count_in;
    WQE_TIME_MS last_gap_in_ms;
    uint32_t   burst_len_max_in;

    /* ─── Direction-specific sample clocks / idle counters ─── */
    uint32_t   idle_period_count;
    uint32_t   idle_period_count_in;
    WQE_TIME_MS last_data_seen_out_ms;
    WQE_TIME_MS last_data_seen_in_ms;
    uint32_t   data_samples_out;
    uint32_t   data_samples_in;
    WQE_TIME_MS last_seen_ms;

    /* ─── Rate EWMAs ─── */
    WQE_EWMA   ewma_pps;
    WQE_EWMA   ewma_bps;
    WQE_EWMA   ewma_size;
    WQE_EWMA   ewma_pps_in;
    WQE_EWMA   ewma_bps_in;
    WQE_EWMA   ewma_size_in;

    /* ─── Cumulative ─── */
    uint64_t   total_pkts;
    uint64_t   total_bytes;
    uint64_t   total_ack_pkts;
    uint64_t   total_data_pkts;
    uint64_t   total_retrans;
    uint64_t   total_ooo;

    /* ─── Last sample ─── */
    WQE_TIME_MS last_update_ms;
    uint32_t    last_pkt_len;
    uint32_t    last_entropy_x100;
    uint32_t    min_size;
    uint32_t    max_size;

    /* ─── Cached extracted vector (lazy) ─── */
    WQE_FEATURE_VEC cached_vec;
    WQE_TIME_MS     cached_at_ms;
    uint32_t        cache_version;

    /* ─── Flags ─── */
    uint32_t   flags;
    uint32_t   _pad;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Feature metadata table
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Metadata for each feature. Used for:
 *   - config parsing (det_<name>)
 *   - normalization (lo/hi)
 *   - display/debug
 *   - category grouping
 */

static const WQE_FEAT_META g_meta[WQE_FEATURE_COUNT] = {
    /* ─── SINGLE-PACKET (0..31) ─── */
    [WQE_F_SIZE]           = { WQE_F_SIZE, "size", "packet wire size",
                                "bytes", WQE_FF_NEEDS_FLOW,
                                0, 1500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SIZE_DIST]      = { WQE_F_SIZE_DIST, "size_dist", "size distribution mode",
                                "", WQE_FF_NEEDS_FLOW, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PROTO]          = { WQE_F_PROTO, "proto", "IP protocol",
                                "", WQE_FF_CATEGORICAL, 0, 255, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SRCPORT]        = { WQE_F_SRCPORT, "srcport", "source port",
                                "", 0, 0, 65535, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DSTPORT]        = { WQE_F_DSTPORT, "dstport", "destination port",
                                "", 0, 0, 65535, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SRCIP]          = { WQE_F_SRCIP, "srcip", "source IP (top 32)",
                                "", 0, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DSTIP]          = { WQE_F_DSTIP, "dstip", "destination IP",
                                "", 0, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TTL]            = { WQE_F_TTL, "ttl", "TTL / hop limit",
                                "", 0, 0, 255, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_IPID]           = { WQE_F_IPID, "ipid", "IP identification",
                                "", 0, 0, 65535, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_IPFLAGS]        = { WQE_F_IPFLAGS, "ipflags", "IP flags",
                                "", 0, 0, 7, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_FRAGOFF]        = { WQE_F_FRAGOFF, "fragoff", "fragment offset",
                                "", 0, 0, 8191, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TOS]            = { WQE_F_TOS, "tos", "TOS byte",
                                "", 0, 0, 255, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_ECN]            = { WQE_F_ECN, "ecn", "ECN bits",
                                "", WQE_FF_BINARY, 0, 3, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TCPFLAGS]       = { WQE_F_TCPFLAGS, "tcpflags", "TCP flags",
                                "", 0, 0, 255, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_WIN]            = { WQE_F_WIN, "win", "TCP window size",
                                "bytes", 0, 0, 65535, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TCPOPT]         = { WQE_F_TCPOPT, "tcpopt", "TCP options present",
                                "", WQE_FF_BINARY, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TCPTS]          = { WQE_F_TCPTS, "tcpts", "TCP timestamp option",
                                "", WQE_FF_BINARY, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TCPHLEN]        = { WQE_F_TCPHLEN, "tcphlen", "TCP header length",
                                "bytes", 0, 20, 60, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_UDPLEN]         = { WQE_F_UDPLEN, "udplen", "UDP length",
                                "bytes", 0, 0, 65535, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_ENTROPY]        = { WQE_F_ENTROPY, "entropy", "payload entropy",
                                "bits", 0, 0, 8, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PAYLOAD_MAGIC]  = { WQE_F_PAYLOAD_MAGIC, "payload_magic", "payload starts with magic",
                                "", WQE_FF_BINARY, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PAYLOAD_SIG]    = { WQE_F_PAYLOAD_SIG, "payload_sig", "payload signature match",
                                "", WQE_FF_BINARY, 0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TLS_SNI]        = { WQE_F_TLS_SNI, "tls_sni", "TLS SNI present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_QUIC_SNI]       = { WQE_F_QUIC_SNI, "quic_sni", "QUIC SNI present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TLS_VER]        = { WQE_F_TLS_VER, "tls_ver", "TLS version",
                                "", WQE_FF_NEEDS_DPI, 0, 0x0304, 0,
                                WQE_CLASS_UNKNOWN },
    [WQE_F_TLS_CIPHERS]    = { WQE_F_TLS_CIPHERS, "tls_ciphers", "cipher count",
                                "", WQE_FF_NEEDS_DPI, 0, 64, 0,
                                WQE_CLASS_UNKNOWN },
    [WQE_F_HTTP_HOST]      = { WQE_F_HTTP_HOST, "http_host", "HTTP Host present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_HTTP_UA]        = { WQE_F_HTTP_UA, "http_ua", "HTTP User-Agent present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DNS_QNAME]      = { WQE_F_DNS_QNAME, "dns_qname", "DNS QNAME present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DNS_QTYPE]      = { WQE_F_DNS_QTYPE, "dns_qtype", "DNS query type",
                                "", WQE_FF_NEEDS_DPI,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_QUIC_VER]       = { WQE_F_QUIC_VER, "quic_ver", "QUIC version",
                                "", WQE_FF_NEEDS_DPI,
                                0, 1e9, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_QUIC_CIDLEN]    = { WQE_F_QUIC_CIDLEN, "quic_cidlen", "QUIC CID length",
                                "bytes", WQE_FF_NEEDS_DPI,
                                0, 20, 0, WQE_CLASS_UNKNOWN },

    /* ─── FLOW AGGREGATE (32..69) ─── */
    [WQE_F_PPS]            = { WQE_F_PPS, "pps", "packets per second",
                                "pps", WQE_FF_NEEDS_FLOW,
                                0, 2000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_BPS]            = { WQE_F_BPS, "bps", "bits per second",
                                "bps", WQE_FF_NEEDS_FLOW,
                                0, 100000000, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_INTERVAL_MEAN]  = { WQE_F_INTERVAL_MEAN, "interval_mean",
                                "mean inter-packet interval",
                                "ms", WQE_FF_NEEDS_FLOW,
                                0, 500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_INTERVAL_VAR]   = { WQE_F_INTERVAL_VAR, "interval_var",
                                "variance of intervals",
                                "ms^2", WQE_FF_NEEDS_FLOW,
                                0, 10000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TICK_RATE]      = { WQE_F_TICK_RATE, "tick_rate", "estimated tick rate",
                                "Hz", WQE_FF_NEEDS_FLOW | WQE_FF_EXPENSIVE,
                                0, 512, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_BURST_LEN]      = { WQE_F_BURST_LEN, "burst_len", "mean burst length",
                                "pkts", WQE_FF_NEEDS_FLOW,
                                0, 64, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_BURST_GAP]      = { WQE_F_BURST_GAP, "burst_gap", "mean burst gap",
                                "ms", WQE_FF_NEEDS_FLOW,
                                0, 1000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SYMMETRY]       = { WQE_F_SYMMETRY, "symmetry", "bidirectional symmetry",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_ULDL_RATIO]     = { WQE_F_ULDL_RATIO, "uldl_ratio", "uplink/downlink ratio",
                                "ratio", WQE_FF_NEEDS_FLOW,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PKTSIZE_MEAN]   = { WQE_F_PKTSIZE_MEAN, "pktsize_mean", "mean packet size",
                                "bytes", WQE_FF_NEEDS_FLOW,
                                0, 1500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PKTSIZE_STD]    = { WQE_F_PKTSIZE_STD, "pktsize_std", "packet size stddev",
                                "bytes", WQE_FF_NEEDS_FLOW,
                                0, 1500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PKTSIZE_ENTROPY]= { WQE_F_PKTSIZE_ENTROPY, "pktsize_entropy",
                                "packet size entropy",
                                "bits", WQE_FF_NEEDS_FLOW,
                                0, 8, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_FLOW_DURATION]  = { WQE_F_FLOW_DURATION, "flow_duration",
                                "flow age",
                                "s", WQE_FF_NEEDS_FLOW,
                                0, 3600, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_IDLE_PERIODS]   = { WQE_F_IDLE_PERIODS, "idle_periods",
                                "idle periods count",
                                "", WQE_FF_NEEDS_FLOW,
                                0, 1000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_ACK_DATA_RATIO] = { WQE_F_ACK_DATA_RATIO, "ack_data_ratio",
                                "ACK to data ratio",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RETRANS]        = { WQE_F_RETRANS, "retrans", "retransmission rate",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_OOO]            = { WQE_F_OOO, "ooo", "out-of-order rate",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RTT]            = { WQE_F_RTT, "rtt", "smoothed RTT",
                                "ms", WQE_FF_NEEDS_FLOW,
                                0, 500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RTT_VAR]        = { WQE_F_RTT_VAR, "rtt_var", "RTT variance",
                                "ms", WQE_FF_NEEDS_FLOW,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RTT_MINMAX]     = { WQE_F_RTT_MINMAX, "rtt_minmax", "RTT max/min spread",
                                "ms", WQE_FF_NEEDS_FLOW,
                                0, 500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_WIN_DYNAMICS]   = { WQE_F_WIN_DYNAMICS, "win_dynamics",
                                "TCP window dynamics",
                                "", WQE_FF_NEEDS_FLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SLOWSTART]      = { WQE_F_SLOWSTART, "slowstart",
                                "slow-start flag",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_FLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CONG_EVENTS]    = { WQE_F_CONG_EVENTS, "cong_events",
                                "congestion event rate",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SEQ_GAPS]       = { WQE_F_SEQ_GAPS, "seq_gaps", "sequence gaps count",
                                "", WQE_FF_NEEDS_FLOW,
                                0, 1000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RCVWIN_GROWTH]  = { WQE_F_RCVWIN_GROWTH, "rcvwin_growth",
                                "receive window growth",
                                "", WQE_FF_NEEDS_FLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CWND]           = { WQE_F_CWND, "cwnd", "inferred cwnd",
                                "bytes", WQE_FF_NEEDS_FLOW,
                                0, 1000000, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_TCP_STATE]      = { WQE_F_TCP_STATE, "tcp_state", "TCP state",
                                "", WQE_FF_CATEGORICAL | WQE_FF_NEEDS_FLOW,
                                0, 11, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CONN_AGE]       = { WQE_F_CONN_AGE, "conn_age", "connection age",
                                "s", WQE_FF_NEEDS_FLOW,
                                0, 3600, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SINCE_LAST]     = { WQE_F_SINCE_LAST, "since_last",
                                "ms since last packet",
                                "ms", WQE_FF_NEEDS_FLOW,
                                0, 10000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_BYTES_IO]       = { WQE_F_BYTES_IO, "bytes_io", "total bytes",
                                "bytes", WQE_FF_NEEDS_FLOW,
                                0, 1e9, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_PKTCOUNT]       = { WQE_F_PKTCOUNT, "pktcount", "total packets",
                                "", WQE_FF_NEEDS_FLOW,
                                0, 1e7, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_PEAK_AVG]       = { WQE_F_PEAK_AVG, "peak_avg", "peak to average ratio",
                                "ratio", WQE_FF_NEEDS_FLOW,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RATE_STABILITY] = { WQE_F_RATE_STABILITY, "rate_stability",
                                "rate stability",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PERIODICITY]    = { WQE_F_PERIODICITY, "periodicity",
                                "periodicity strength",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_EXPENSIVE |
                                WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SPECTRAL_ENTROPY]= { WQE_F_SPECTRAL_ENTROPY, "spectral_entropy",
                                "spectral entropy",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_EXPENSIVE |
                                WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_FRACTAL]        = { WQE_F_FRACTAL, "fractal", "fractal dimension",
                                "", WQE_FF_NEEDS_FLOW | WQE_FF_EXPENSIVE,
                                1, 2, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_HURST]          = { WQE_F_HURST, "hurst", "Hurst exponent",
                                "", WQE_FF_NEEDS_FLOW | WQE_FF_EXPENSIVE,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_BIMODALITY]     = { WQE_F_BIMODALITY, "bimodality", "bimodality coefficient",
                                "ratio", WQE_FF_NEEDS_FLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },

    /* ─── MULTI-FLOW (70..81) ─── */
    [WQE_F_FLOW_COUNT_HOST]= { WQE_F_FLOW_COUNT_HOST, "flow_count_host",
                                "flows per host",
                                "", WQE_FF_NEEDS_CROSSFLOW,
                                0, 256, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_FLOW_COUNT_SUBNET]={ WQE_F_FLOW_COUNT_SUBNET, "flow_count_subnet",
                                "flows per subnet",
                                "", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1024, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CORR_BURSTS]    = { WQE_F_CORR_BURSTS, "corr_bursts",
                                "correlated bursts",
                                "", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PARENT_CHILD]   = { WQE_F_PARENT_CHILD, "parent_child",
                                "parent-child relation present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_CROSSFLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_BW_PER_HOST]    = { WQE_F_BW_PER_HOST, "bw_per_host",
                                "bandwidth per host",
                                "bps", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1e9, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_ASN_SHARE]      = { WQE_F_ASN_SHARE, "asn_share", "ASN share",
                                "ratio", WQE_FF_NEEDS_CROSSFLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DOMAIN_SHARE]   = { WQE_F_DOMAIN_SHARE, "domain_share",
                                "domain share",
                                "ratio", WQE_FF_NEEDS_CROSSFLOW | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_NEWFLOW_RATE]   = { WQE_F_NEWFLOW_RATE, "newflow_rate",
                                "new-flow creation rate",
                                "flows/s", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1000, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_FLOW_CHURN]     = { WQE_F_FLOW_CHURN, "flow_churn",
                                "flow churn rate",
                                "ratio", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_PARALLEL_STREAMS]={ WQE_F_PARALLEL_STREAMS, "parallel_streams",
                                "parallel streams to same dst",
                                "", WQE_FF_NEEDS_CROSSFLOW,
                                0, 256, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CROSSFLOW_TIMING]={ WQE_F_CROSSFLOW_TIMING, "crossflow_timing",
                                "cross-flow timing correlation",
                                "", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_HOST_PROFILE]   = { WQE_F_HOST_PROFILE, "host_profile",
                                "host behavior profile",
                                "", WQE_FF_NEEDS_CROSSFLOW,
                                0, 1, 0, WQE_CLASS_UNKNOWN },

    /* ─── DPI (82..91) ─── */
    [WQE_F_JA3]            = { WQE_F_JA3, "ja3", "JA3 hash",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_JA3S]           = { WQE_F_JA3S, "ja3s", "JA3S hash",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_JA4]            = { WQE_F_JA4, "ja4", "JA4 hash",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CERT_CN]        = { WQE_F_CERT_CN, "cert_cn", "certificate CN",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CERT_ISSUER]    = { WQE_F_CERT_ISSUER, "cert_issuer",
                                "certificate issuer",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_ALPN]           = { WQE_F_ALPN, "alpn", "ALPN present",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_SNI_CATEGORY]   = { WQE_F_SNI_CATEGORY, "sni_category",
                                "SNI category",
                                "", WQE_FF_CATEGORICAL | WQE_FF_NEEDS_DPI,
                                0, 15, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DNS_PATTERN]    = { WQE_F_DNS_PATTERN, "dns_pattern",
                                "DNS pattern match",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_QUIC_FP]        = { WQE_F_QUIC_FP, "quic_fp", "QUIC fingerprint",
                                "", WQE_FF_BINARY | WQE_FF_NEEDS_DPI,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_UDP_SIG]        = { WQE_F_UDP_SIG, "udp_sig", "UDP signature",
                                "", WQE_FF_BINARY,
                                0, 1, 0, WQE_CLASS_UNKNOWN },

    /* ─── CONTEXT (92..99) ─── */
    [WQE_F_LINE_ID]        = { WQE_F_LINE_ID, "line_id", "line identifier",
                                "", WQE_FF_CATEGORICAL,
                                0, 16, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_LINE_CONGESTED] = { WQE_F_LINE_CONGESTED, "line_congested",
                                "line congestion flag",
                                "", WQE_FF_BINARY,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TIME_OF_DAY]    = { WQE_F_TIME_OF_DAY, "time_of_day",
                                "time of day (sec)",
                                "s", 0, 0, 86399, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_DAY_OF_WEEK]    = { WQE_F_DAY_OF_WEEK, "day_of_week",
                                "day of week",
                                "", WQE_FF_CATEGORICAL,
                                0, 6, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_LINE_RTT]       = { WQE_F_LINE_RTT, "line_rtt", "line RTT",
                                "ms", 0, 0, 500, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_TOTAL_BW]       = { WQE_F_TOTAL_BW, "total_bw", "total bandwidth",
                                "bps", 0, 0, 1e9, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_HEADROOM]       = { WQE_F_HEADROOM, "headroom", "available bandwidth",
                                "bps", 0, 0, 1e9, 1, WQE_CLASS_UNKNOWN },
    [WQE_F_HISTORY_CLASS]  = { WQE_F_HISTORY_CLASS, "history_class",
                                "history class",
                                "", WQE_FF_CATEGORICAL,
                                0, 15, 0, WQE_CLASS_UNKNOWN },

    /* ─── ML (100..108) ─── */
    [WQE_F_COSINE]         = { WQE_F_COSINE, "cosine", "cosine similarity",
                                "ratio", WQE_FF_NEEDS_ML | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_MAHALANOBIS]    = { WQE_F_MAHALANOBIS, "mahalanobis",
                                "Mahalanobis distance",
                                "", WQE_FF_NEEDS_ML,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_HMM]            = { WQE_F_HMM, "hmm", "HMM state likelihood",
                                "ratio", WQE_FF_NEEDS_ML | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_GMM]            = { WQE_F_GMM, "gmm", "GMM cluster prob",
                                "ratio", WQE_FF_NEEDS_ML | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_RF]             = { WQE_F_RF, "rf", "Random Forest output",
                                "ratio", WQE_FF_NEEDS_ML | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_KALMAN]         = { WQE_F_KALMAN, "kalman", "Kalman estimate",
                                "", WQE_FF_NEEDS_ML,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_WAVELET]        = { WQE_F_WAVELET, "wavelet", "wavelet coefficient",
                                "", WQE_FF_NEEDS_ML | WQE_FF_EXPENSIVE,
                                0, 100, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_CHANGEPOINT]    = { WQE_F_CHANGEPOINT, "changepoint",
                                "change point score",
                                "ratio", WQE_FF_NEEDS_ML | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
    [WQE_F_NOVELTY]        = { WQE_F_NOVELTY, "novelty", "novelty score",
                                "ratio", WQE_FF_NEEDS_ML | WQE_FF_RATIO,
                                0, 1, 0, WQE_CLASS_UNKNOWN },
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeFeaturesInit(VOID) {
    if (InterlockedCompareExchange(&g_feat.initialized, 0, 0)) {
        return WQE_OK;
    }
    memset(&g_feat, 0, sizeof(g_feat));
    InterlockedExchange(&g_feat.initialized, 1);
    WqeLog(WQE_LOG_INFO, "Features init: %u features", WQE_FEATURE_COUNT);
    return WQE_OK;
}

VOID WqeFeaturesShutdown(VOID) {
    InterlockedExchange(&g_feat.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Features shutdown");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — State create / destroy
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_FEAT_STATE *WqeFeatStateCreate(void) {
    WQE_FEAT_STATE *st = (WQE_FEAT_STATE *)WqeAllocZero(
                            sizeof(WQE_FEAT_STATE));
    if (!st) return NULL;

    WqeFeatStateReset(st);

    InterlockedIncrement64(&g_feat.state_creates);
    LONG live = InterlockedIncrement(&g_feat.states_live);
    LONG peak = InterlockedCompareExchange(&g_feat.states_peak, 0, 0);
    while (live > peak) {
        LONG prev = InterlockedCompareExchange(&g_feat.states_peak,
                                                live, peak);
        if (prev == peak) break;
        peak = prev;
    }
    return st;
}

VOID WqeFeatStateDestroy(WQE_FEAT_STATE *st) {
    if (!st) return;
    WqeFree(st);
    InterlockedIncrement64(&g_feat.state_destroys);
    InterlockedDecrement(&g_feat.states_live);
}

VOID WqeFeatStateReset(WQE_FEAT_STATE *st) {
    if (!st) return;

    uint32_t i;
    for (i = 0; i < WQE_FEAT_INTERVAL_RING; i++) st->interval_ring[i] = 0;
    for (i = 0; i < WQE_FEAT_SIZE_RING; i++) st->size_ring[i] = 0;
    for (i = 0; i < WQE_FEAT_INTERVAL_RING; i++) st->interval_ring_in[i] = 0;
    for (i = 0; i < WQE_FEAT_SIZE_RING; i++) st->size_ring_in[i] = 0;
    for (i = 0; i < WQE_FEAT_SEQ_RING; i++) st->seq_ring[i] = 0;

    st->interval_head = 0;
    st->interval_count = 0;
    st->size_head = 0;
    st->size_count = 0;
    st->interval_head_in = 0;
    st->interval_count_in = 0;
    st->size_head_in = 0;
    st->size_count_in = 0;
    st->seq_head = 0;
    st->seq_count = 0;

    st->burst_pkt_count = 0;
    st->burst_start_ms = 0;
    st->last_gap_ms = 0;
    st->burst_len_max = 0;
    st->burst_pkt_count_in = 0;
    st->last_gap_in_ms = 0;
    st->burst_len_max_in = 0;

    st->idle_period_count = 0;
    st->idle_period_count_in = 0;
    st->last_data_seen_out_ms = 0;
    st->last_data_seen_in_ms = 0;
    st->data_samples_out = 0;
    st->data_samples_in = 0;
    st->last_seen_ms = 0;

    WqeEwmaInit(&st->ewma_pps, WQE_FEAT_RATE_EWMA_ALPHA);
    WqeEwmaInit(&st->ewma_bps, WQE_FEAT_RATE_EWMA_ALPHA);
    WqeEwmaInit(&st->ewma_size, WQE_FEAT_RATE_EWMA_ALPHA);
    WqeEwmaInit(&st->ewma_pps_in, WQE_FEAT_RATE_EWMA_ALPHA);
    WqeEwmaInit(&st->ewma_bps_in, WQE_FEAT_RATE_EWMA_ALPHA);
    WqeEwmaInit(&st->ewma_size_in, WQE_FEAT_RATE_EWMA_ALPHA);

    st->total_pkts = 0;
    st->total_bytes = 0;
    st->total_ack_pkts = 0;
    st->total_data_pkts = 0;
    st->total_retrans = 0;
    st->total_ooo = 0;

    st->last_update_ms = 0;
    st->last_pkt_len = 0;
    st->last_entropy_x100 = 0;
    st->min_size = 65535;
    st->max_size = 0;

    memset(&st->cached_vec, 0, sizeof(st->cached_vec));
    st->cached_at_ms = 0;
    st->cache_version = 0;

    st->flags = 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Ring buffer push helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static __inline void ring_push_double(double *buf, uint32_t cap,
                                        uint32_t *head, uint32_t *count,
                                        double v)
{
    buf[*head] = v;
    *head = (*head + 1) % cap;
    if (*count < cap) (*count)++;
}

static __inline void ring_push_u32(uint32_t *buf, uint32_t cap,
                                     uint32_t *head, uint32_t *count,
                                     uint32_t v)
{
    buf[*head] = v;
    *head = (*head + 1) % cap;
    if (*count < cap) (*count)++;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Update (per-packet)
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFeatUpdate(WQE_FEAT_STATE *st, WQE_FLOW *flow,
                    const WQE_PARSED *p,
                    const WQE_DPI_RESULT *dpi,
                    uint32_t pkt_len, int is_outbound,
                    WQE_TIME_MS now_ms)
{
    WQE_TIME_MS delta_ms = 0;
    WQE_TIME_MS *last_data_seen;
    uint32_t *idle_count;
    uint32_t *burst_count;
    uint32_t *burst_max;
    WQE_TIME_MS *last_gap;
    int eligible;

    if (!st || !p) return;
    InterlockedIncrement64(&g_feat.updates);

    /* Keep data fingerprints direction-specific. Pure TCP ACKs still count
     * in flow/ACK statistics, but do not distort application-data timing
     * and packet-size profiles. */
    eligible = !(p->is_tcp && wqe_is_pure_ack(p));
    last_data_seen = is_outbound ? &st->last_data_seen_out_ms
                                 : &st->last_data_seen_in_ms;
    idle_count = is_outbound ? &st->idle_period_count
                             : &st->idle_period_count_in;
    burst_count = is_outbound ? &st->burst_pkt_count
                              : &st->burst_pkt_count_in;
    burst_max = is_outbound ? &st->burst_len_max
                            : &st->burst_len_max_in;
    last_gap = is_outbound ? &st->last_gap_ms : &st->last_gap_in_ms;

    if (eligible) {
        delta_ms = (*last_data_seen != 0 && now_ms > *last_data_seen)
                 ? now_ms - *last_data_seen : 0;
        if (delta_ms >= WQE_FEAT_IDLE_MIN_MS) (*idle_count)++;

        if (is_outbound) {
            if (*last_data_seen != 0)
                ring_push_double(st->interval_ring, WQE_FEAT_INTERVAL_RING,
                                 &st->interval_head, &st->interval_count,
                                 (double)delta_ms);
            ring_push_double(st->size_ring, WQE_FEAT_SIZE_RING,
                             &st->size_head, &st->size_count, (double)pkt_len);
            st->data_samples_out++;
        } else {
            if (*last_data_seen != 0)
                ring_push_double(st->interval_ring_in, WQE_FEAT_INTERVAL_RING,
                                 &st->interval_head_in, &st->interval_count_in,
                                 (double)delta_ms);
            ring_push_double(st->size_ring_in, WQE_FEAT_SIZE_RING,
                             &st->size_head_in, &st->size_count_in,
                             (double)pkt_len);
            st->data_samples_in++;
        }

        if (delta_ms > 0 && delta_ms < 5) {
            (*burst_count)++;
            if (*burst_count > *burst_max) *burst_max = *burst_count;
        } else {
            *burst_count = 1;
        }
        *last_gap = delta_ms;

        if (delta_ms > 0) {
            double pps_sample = 1000.0 / (double)delta_ms;
            double bps_sample = ((double)pkt_len * 8.0 * 1000.0)
                              / (double)delta_ms;
            if (is_outbound) {
                WqeEwmaUpdate(&st->ewma_pps, pps_sample);
                WqeEwmaUpdate(&st->ewma_bps, bps_sample);
                WqeEwmaUpdate(&st->ewma_size, (double)pkt_len);
            } else {
                WqeEwmaUpdate(&st->ewma_pps_in, pps_sample);
                WqeEwmaUpdate(&st->ewma_bps_in, bps_sample);
                WqeEwmaUpdate(&st->ewma_size_in, (double)pkt_len);
            }
        } else if (is_outbound) {
            WqeEwmaUpdate(&st->ewma_size, (double)pkt_len);
        } else {
            WqeEwmaUpdate(&st->ewma_size_in, (double)pkt_len);
        }
        *last_data_seen = now_ms;
    }

    if (pkt_len < st->min_size) st->min_size = pkt_len;
    if (pkt_len > st->max_size) st->max_size = pkt_len;
    st->total_pkts++;
    st->total_bytes += pkt_len;

    if (p->is_tcp) {
        if (wqe_is_pure_ack(p)) st->total_ack_pkts++;
        else if (p->view.payload_len > 0) st->total_data_pkts++;
    }
    if (p->is_tcp && p->view.payload_len > 0)
        ring_push_u32(st->seq_ring, WQE_FEAT_SEQ_RING,
                      &st->seq_head, &st->seq_count, p->view.seq);

    st->last_seen_ms = now_ms;
    st->last_update_ms = now_ms;
    st->last_pkt_len = pkt_len;
    st->cache_version++;

    (VOID)flow;
    (VOID)dpi;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Ring buffer statistics helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static double ring_mean(const double *buf, uint32_t cap,
                         uint32_t head, uint32_t count)
{
    double sum = 0.0;
    if (count == 0) return 0.0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (head + cap - count + i) % cap;
        sum += buf[idx];
    }
    return sum / (double)count;
}

static double ring_stddev(const double *buf, uint32_t cap,
                            uint32_t head, uint32_t count, double mean)
{
    double var = 0.0;
    if (count < 2) return 0.0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (head + cap - count + i) % cap;
        double d = buf[idx] - mean;
        var += d * d;
    }
    return sqrt(var / (double)count);
}

static double ring_min(const double *buf, uint32_t cap,
                        uint32_t head, uint32_t count)
{
    double m = 1e300;
    if (count == 0) return 0.0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (head + cap - count + i) % cap;
        if (buf[idx] < m) m = buf[idx];
    }
    return m;
}

static double ring_max(const double *buf, uint32_t cap,
                        uint32_t head, uint32_t count)
{
    double m = -1e300;
    if (count == 0) return 0.0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (head + cap - count + i) % cap;
        if (buf[idx] > m) m = buf[idx];
    }
    return m;
}

static uint32_t ring_copy(const double *buf, uint32_t cap,
                            uint32_t head, uint32_t count,
                            double *out, uint32_t out_max)
{
    uint32_t n = count < out_max ? count : out_max;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (head + cap - count + i) % cap;
        out[i] = buf[idx];
    }
    return n;
}

/* Keep legacy feature IDs/config keys stable while choosing one directional
 * application-data profile. Outbound commands take precedence; inbound is
 * used for receive-only flows. */
static void feat_interval_view(const WQE_FEAT_STATE *st,
                               const double **buf, uint32_t *head,
                               uint32_t *count)
{
    if (st->interval_count >= 2 || st->interval_count_in < 2) {
        *buf = st->interval_ring; *head = st->interval_head;
        *count = st->interval_count;
    } else {
        *buf = st->interval_ring_in; *head = st->interval_head_in;
        *count = st->interval_count_in;
    }
}
static void feat_size_view(const WQE_FEAT_STATE *st,
                           const double **buf, uint32_t *head,
                           uint32_t *count)
{
    if (st->size_count >= 2 || st->size_count_in < 2) {
        *buf = st->size_ring; *head = st->size_head; *count = st->size_count;
    } else {
        *buf = st->size_ring_in; *head = st->size_head_in;
        *count = st->size_count_in;
    }
}
static uint32_t feat_interval_samples(const WQE_FEAT_STATE *st)
{
    return (st->interval_count >= 2 || st->interval_count_in < 2)
         ? st->interval_count : st->interval_count_in;
}
static uint32_t feat_size_samples(const WQE_FEAT_STATE *st)
{
    return (st->size_count >= 2 || st->size_count_in < 2)
         ? st->size_count : st->size_count_in;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Direct per-feature extractors
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeFeatSize(const WQE_PARSED *p, uint32_t pkt_len) {
    (VOID)p;
    return (double)pkt_len;
}

double WqeFeatProto(const WQE_PARSED *p) {
    return p ? (double)p->view.proto : 0.0;
}

double WqeFeatSrcPort(const WQE_PARSED *p) {
    return p ? (double)p->view.src_port : 0.0;
}

double WqeFeatDstPort(const WQE_PARSED *p) {
    return p ? (double)p->view.dst_port : 0.0;
}

double WqeFeatTtl(const WQE_PARSED *p) {
    return p ? (double)p->view.ttl : 0.0;
}

double WqeFeatTos(const WQE_PARSED *p) {
    return p ? (double)p->view.tos : 0.0;
}

double WqeFeatEcn(const WQE_PARSED *p) {
    return p ? (double)p->view.ecn : 0.0;
}

double WqeFeatTcpFlags(const WQE_PARSED *p) {
    return p ? (double)p->view.tcp_flags : 0.0;
}

double WqeFeatTcpWin(const WQE_PARSED *p) {
    return p ? (double)p->view.tcp_win : 0.0;
}

double WqeFeatTcpHlen(const WQE_PARSED *p) {
    return p ? (double)p->view.tcp_hlen : 0.0;
}

double WqeFeatUdpLen(const WQE_PARSED *p) {
    return p ? (double)p->view.udp_len : 0.0;
}

double WqeFeatEntropy(const WQE_PARSED *p, const uint8_t *pkt) {
    if (!p || !pkt) return 0.0;
    if (p->view.payload_len == 0) return 0.0;
    return WqeEntropy(pkt + p->view.payload_off, p->view.payload_len);
}

/* ─── Flow-aggregate ─── */

double WqeFeatPps(const WQE_FLOW *f) {
    if (!f) return 0.0;
    return (double)(f->pps_in + f->pps_out);
}

double WqeFeatBps(const WQE_FLOW *f) {
    if (!f) return 0.0;
    return (double)(f->bps_in + f->bps_out);
}

double WqeFeatRtt(const WQE_FLOW *f) {
    return f ? (double)f->rtt_ms : 0.0;
}

double WqeFeatRttVar(const WQE_FLOW *f) {
    return f ? (double)f->rtt_var_ms : 0.0;
}

double WqeFeatRetrans(const WQE_FLOW *f) {
    if (!f) return 0.0;
    uint64_t total = (uint64_t)f->pkt_in + (uint64_t)f->pkt_out;
    if (total == 0) return 0.0;
    return (double)f->retrans_count / (double)total;
}

double WqeFeatOoo(const WQE_FLOW *f) {
    if (!f) return 0.0;
    uint64_t total = (uint64_t)f->pkt_in + (uint64_t)f->pkt_out;
    if (total == 0) return 0.0;
    return (double)f->ooo_count / (double)total;
}

double WqeFeatSymmetry(const WQE_FLOW *f) {
    return f ? wqe_flow_symmetry(f) : 0.0;
}

double WqeFeatUlDlRatio(const WQE_FLOW *f) {
    return f ? wqe_flow_uldl_ratio(f) : 0.0;
}

double WqeFeatFlowDuration(const WQE_FLOW *f, WQE_TIME_MS now) {
    if (!f) return 0.0;
    if (now < f->first_seen_ms) return 0.0;
    return (double)(now - f->first_seen_ms) / 1000.0;   /* seconds */
}

double WqeFeatBytesIo(const WQE_FLOW *f) {
    if (!f) return 0.0;
    return (double)((uint64_t)f->bytes_in + (uint64_t)f->bytes_out);
}

double WqeFeatPktCount(const WQE_FLOW *f) {
    if (!f) return 0.0;
    return (double)((uint64_t)f->pkt_in + (uint64_t)f->pkt_out);
}

/* ─── Ring-buffer based ─── */

double WqeFeatIntervalMean(const WQE_FEAT_STATE *st) {
    const double *buf; uint32_t head, count;
    if (!st) return 0.0;
    feat_interval_view(st, &buf, &head, &count);
    return ring_mean(buf, WQE_FEAT_INTERVAL_RING, head, count);
}

double WqeFeatIntervalVar(const WQE_FEAT_STATE *st) {
    const double *buf; uint32_t head, count; double mean;
    if (!st) return 0.0;
    feat_interval_view(st, &buf, &head, &count);
    mean = ring_mean(buf, WQE_FEAT_INTERVAL_RING, head, count);
    { double sd = ring_stddev(buf, WQE_FEAT_INTERVAL_RING, head, count, mean);
      return sd * sd; }
}

double WqeFeatPktSizeMean(const WQE_FEAT_STATE *st) {
    const double *buf; uint32_t head, count;
    if (!st) return 0.0;
    feat_size_view(st, &buf, &head, &count);
    return ring_mean(buf, WQE_FEAT_SIZE_RING, head, count);
}

double WqeFeatPktSizeStd(const WQE_FEAT_STATE *st) {
    const double *buf; uint32_t head, count; double mean;
    if (!st) return 0.0;
    feat_size_view(st, &buf, &head, &count);
    mean = ring_mean(buf, WQE_FEAT_SIZE_RING, head, count);
    return ring_stddev(buf, WQE_FEAT_SIZE_RING, head, count, mean);
}

double WqeFeatPktSizeEntropy(const WQE_FEAT_STATE *st) {
    uint32_t counts[16] = { 0 };
    const double *buf; uint32_t head, n, i;
    if (!st) return 0.0;
    feat_size_view(st, &buf, &head, &n);
    if (n == 0) return 0.0;
    for (i = 0; i < n; i++) {
        uint32_t idx = (head + WQE_FEAT_SIZE_RING - n + i) % WQE_FEAT_SIZE_RING;
        uint32_t bucket = (uint32_t)buf[idx] / 100;
        if (bucket > 15) bucket = 15;
        counts[bucket]++;
    }
    {
        double h = 0.0;
        for (i = 0; i < 16; i++) {
            if (!counts[i]) continue;
            { double pr = (double)counts[i] / (double)n; h -= pr * log2(pr); }
        }
        return h;
    }
}

double WqeFeatBurstLen(const WQE_FEAT_STATE *st) {
    if (!st) return 0.0;
    return (double)((st->data_samples_out || !st->data_samples_in)
                  ? st->burst_len_max : st->burst_len_max_in);
}
double WqeFeatBurstGap(const WQE_FEAT_STATE *st) {
    if (!st) return 0.0;
    return (double)((st->data_samples_out || !st->data_samples_in)
                  ? st->last_gap_ms : st->last_gap_in_ms);
}
double WqeFeatIdlePeriods(const WQE_FEAT_STATE *st) {
    if (!st) return 0.0;
    return (double)((st->data_samples_out || !st->data_samples_in)
                  ? st->idle_period_count : st->idle_period_count_in);
}

double WqeFeatRateStability(const WQE_FLOW *f) {
    if (!f) return 0.0;
    /* Use pps history: if pps_in and pps_out stable → high */
    /* We approximate using RTT stability */
    if (f->rtt_ms == 0 || f->rtt_var_ms == 0) return 0.5;
    double cv = (double)f->rtt_var_ms / (double)f->rtt_ms;
    double s = 1.0 - cv;
    if (s < 0.0) s = 0.0;
    if (s > 1.0) s = 1.0;
    return s;
}

double WqeFeatBimodality(const WQE_FEAT_STATE *st) {
    double tmp[WQE_FEAT_SIZE_RING];
    const double *buf; uint32_t head, count, n;
    if (!st) return 0.0;
    feat_size_view(st, &buf, &head, &count);
    n = ring_copy(buf, WQE_FEAT_SIZE_RING, head, count, tmp, WQE_FEAT_SIZE_RING);
    if (n < 4) return 0.0;
    return WqeBimodality(tmp, n);
}

double WqeFeatPeakAvg(const WQE_FLOW *f) {
    if (!f) return 0.0;
    uint32_t avg_pps = f->pps_in + f->pps_out;
    if (avg_pps == 0) return 0.0;
    return (double)f->pps_peak / (double)avg_pps;
}

double WqeFeatPeriodicity(const WQE_FLOW *f) {
    if (!f) return 0.0;
    return WqePeriodFeaturePeriodicity(f);
}

double WqeFeatTickRate(const WQE_FLOW *f) {
    if (!f) return 0.0;
    return WqePeriodFeatureTickRate(f);
}

/* ─── DPI-based ─── */

double WqeFeatSniCategory(const WQE_DPI_RESULT *dpi) {
    if (!dpi) return 0.0;
    if (!(dpi->flags & WQE_DPI_F_CATEGORIZED)) return 0.0;
    return (double)dpi->sni_category;
}

double WqeFeatTlsVersion(const WQE_DPI_RESULT *dpi) {
    if (!dpi) return 0.0;
    return (double)dpi->tls_version;
}

double WqeFeatQuicVersion(const WQE_DPI_RESULT *dpi) {
    if (!dpi) return 0.0;
    return (double)dpi->quic_version;
}

double WqeFeatHttpMethod(const WQE_DPI_RESULT *dpi) {
    if (!dpi) return 0.0;
    return (double)dpi->http_method;
}

double WqeFeatDnsQtype(const WQE_DPI_RESULT *dpi) {
    if (!dpi) return 0.0;
    return (double)dpi->dns_qtype;
}

/* ─── Context-based ─── */

double WqeFeatLineId(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->line_id : 0.0;
}

double WqeFeatLineCongested(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->line_congested : 0.0;
}

double WqeFeatLineRtt(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->line_rtt_ms : 0.0;
}

double WqeFeatTotalBw(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->total_bps : 0.0;
}

double WqeFeatHeadroom(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->headroom_bps : 0.0;
}

double WqeFeatTimeOfDay(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->time_of_day : 0.0;
}

double WqeFeatDayOfWeek(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->day_of_week : 0.0;
}

double WqeFeatFlowCountHost(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->flow_count_host : 0.0;
}

double WqeFeatParallelStreams(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->parallel_streams : 0.0;
}

double WqeFeatHistoryClass(const WQE_FEAT_CTX *ctx) {
    return ctx ? (double)ctx->history_class : 0.0;
}

/* ─── Internal helpers ─── */

double WqeFeatComputeEntropy(const uint8_t *data, uint32_t len) {
    return WqeEntropy(data, len);
}

double WqeFeatComputeHurst(const double *samples, uint32_t n) {
    return WqeHurst(samples, n);
}

double WqeFeatComputeFractal(const double *samples, uint32_t n) {
    /* Simplified Higuchi-like estimate: use log ratio of consecutive
       length variations. Returns value in [1, 2] approximate. */
    if (!samples || n < 8) return 1.5;
    double sum = 0.0;
    uint32_t count = 0;
    for (uint32_t i = 0; i < n - 1; i++) {
        double d = fabs(samples[i + 1] - samples[i]);
        if (d > 1e-9) {
            sum += log(d + 1.0);
            count++;
        }
    }
    if (count == 0) return 1.5;
    double avg = sum / (double)count;
    /* Map to [1, 2] */
    double fd = 1.0 + avg / 10.0;
    if (fd < 1.0) fd = 1.0;
    if (fd > 2.0) fd = 2.0;
    return fd;
}

double WqeFeatComputeSpectralEntropy(const double *samples, uint32_t n) {
    /* Approximate by applying simple DFT on a small window. */
    double re[64] = {0}, im[64] = {0};
    uint32_t N = 64;
    if (!samples || n == 0) return 0.0;
    if (n > N) n = N;

    for (uint32_t k = 0; k < N / 2; k++) {
        for (uint32_t i = 0; i < n; i++) {
            double ang = -2.0 * 3.14159265358979 * (double)k * (double)i
                       / (double)N;
            re[k] += samples[i] * cos(ang);
            im[k] += samples[i] * sin(ang);
        }
    }
    double mag[32];
    double total = 0.0;
    for (uint32_t k = 0; k < N / 2; k++) {
        mag[k] = sqrt(re[k] * re[k] + im[k] * im[k]);
        total += mag[k];
    }
    if (total < 1e-9) return 0.0;

    double h = 0.0;
    for (uint32_t k = 0; k < N / 2; k++) {
        double pr = mag[k] / total;
        if (pr > 1e-12) h -= pr * log2(pr);
    }
    /* Normalize to 0..1 */
    double max_h = log2((double)(N / 2));
    return max_h > 0.0 ? h / max_h : 0.0;
}

uint32_t WqeFeatComputeOoo(const uint32_t *seqs, uint32_t n) {
    uint32_t ooo = 0;
    if (!seqs || n < 2) return 0;
    for (uint32_t i = 1; i < n; i++) {
        if ((int32_t)(seqs[i] - seqs[i - 1]) < 0) ooo++;
    }
    return ooo;
}

uint32_t WqeFeatComputeRetrans(const uint32_t *seqs, uint32_t n) {
    uint32_t rt = 0;
    if (!seqs || n < 2) return 0;
    for (uint32_t i = 1; i < n; i++) {
        if (seqs[i] == seqs[i - 1]) rt++;
    }
    return rt;
}

double WqeFeatComputePeakAvg(const double *samples, uint32_t n) {
    if (!samples || n == 0) return 0.0;
    double sum = 0.0, peak = 0.0;
    for (uint32_t i = 0; i < n; i++) {
        sum += samples[i];
        if (samples[i] > peak) peak = samples[i];
    }
    double avg = sum / (double)n;
    if (avg < 1e-9) return 0.0;
    return peak / avg;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Extract full vector
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeFeatExtract(WQE_FEAT_STATE *st, WQE_FLOW *flow,
                            const WQE_PARSED *p,
                            const WQE_DPI_RESULT *dpi,
                            const WQE_FEAT_CTX *ctx,
                            WQE_FEATURE_VEC *out)
{
    WQE_TIME_MS now;

    if (!out) return WQE_ERR_PARAM;

    InterlockedIncrement64(&g_feat.extracts);
    now = wqe_now_ms();

    WqeFeatReset(out);

    /* ─── Single-packet features ─── */
    if (p) {
        WqeFeatSet(out, WQE_F_SIZE,   WqeFeatSize(p, p->view.total_len));
        WqeFeatSet(out, WQE_F_PROTO,  WqeFeatProto(p));
        WqeFeatSet(out, WQE_F_SRCPORT, WqeFeatSrcPort(p));
        WqeFeatSet(out, WQE_F_DSTPORT, WqeFeatDstPort(p));
        WqeFeatSet(out, WQE_F_SRCIP,   (double)(p->view.src_ip & 0xFF));
        WqeFeatSet(out, WQE_F_DSTIP,   (double)(p->view.dst_ip & 0xFF));
        WqeFeatSet(out, WQE_F_TTL,     WqeFeatTtl(p));
        WqeFeatSet(out, WQE_F_IPID,    (double)p->view.ip_id);
        WqeFeatSet(out, WQE_F_IPFLAGS, (double)p->view.frag_flags);
        WqeFeatSet(out, WQE_F_FRAGOFF, (double)p->view.frag_offset);
        WqeFeatSet(out, WQE_F_TOS,     WqeFeatTos(p));
        WqeFeatSet(out, WQE_F_ECN,     WqeFeatEcn(p));

        if (p->is_tcp) {
            WqeFeatSet(out, WQE_F_TCPFLAGS, WqeFeatTcpFlags(p));
            WqeFeatSet(out, WQE_F_WIN,      WqeFeatTcpWin(p));
            WqeFeatSet(out, WQE_F_TCPHLEN,  WqeFeatTcpHlen(p));
            WqeFeatSet(out, WQE_F_TCPOPT,   p->view.tcp_hlen > 20 ? 1.0 : 0.0);
            WqeFeatSet(out, WQE_F_TCPTS,    p->view.has_ts ? 1.0 : 0.0);
        }
        if (p->is_udp) {
            WqeFeatSet(out, WQE_F_UDPLEN, WqeFeatUdpLen(p));
        }

        /* Entropy from parser if payload available (caller may pass pkt) */
        /* st doesn't carry pkt; skip here unless we want to require it. */
    }

    /* ─── Flow-aggregate ─── */
    if (flow) {
        WqeFeatSet(out, WQE_F_PPS,           WqeFeatPps(flow));
        WqeFeatSet(out, WQE_F_BPS,           WqeFeatBps(flow));
        WqeFeatSet(out, WQE_F_RTT,           WqeFeatRtt(flow));
        WqeFeatSet(out, WQE_F_RTT_VAR,       WqeFeatRttVar(flow));
        WqeFeatSet(out, WQE_F_RETRANS,       WqeFeatRetrans(flow));
        WqeFeatSet(out, WQE_F_OOO,           WqeFeatOoo(flow));
        WqeFeatSet(out, WQE_F_SYMMETRY,      WqeFeatSymmetry(flow));
        WqeFeatSet(out, WQE_F_ULDL_RATIO,    WqeFeatUlDlRatio(flow));
        WqeFeatSet(out, WQE_F_FLOW_DURATION, WqeFeatFlowDuration(flow, now));
        WqeFeatSet(out, WQE_F_BYTES_IO,      WqeFeatBytesIo(flow));
        WqeFeatSet(out, WQE_F_PKTCOUNT,      WqeFeatPktCount(flow));
        WqeFeatSet(out, WQE_F_TCP_STATE,     (double)flow->tcp_state);
        WqeFeatSet(out, WQE_F_CONN_AGE,
                    (double)(now - flow->first_seen_ms) / 1000.0);
        WqeFeatSet(out, WQE_F_SINCE_LAST,
                    now > flow->last_seen_ms
                    ? (double)(now - flow->last_seen_ms) : 0.0);

        WqeFeatSet(out, WQE_F_RATE_STABILITY, WqeFeatRateStability(flow));
        WqeFeatSet(out, WQE_F_PEAK_AVG,       WqeFeatPeakAvg(flow));
    }

    /* ─── Ring-based (state) ─── */
    if (st && feat_interval_samples(st) >= 2) {
        WqeFeatSet(out, WQE_F_INTERVAL_MEAN, WqeFeatIntervalMean(st));
        WqeFeatSet(out, WQE_F_INTERVAL_VAR,  WqeFeatIntervalVar(st));
    }
    if (st && feat_size_samples(st) >= 2) {
        WqeFeatSet(out, WQE_F_PKTSIZE_MEAN,    WqeFeatPktSizeMean(st));
        WqeFeatSet(out, WQE_F_PKTSIZE_STD,     WqeFeatPktSizeStd(st));
        WqeFeatSet(out, WQE_F_PKTSIZE_ENTROPY, WqeFeatPktSizeEntropy(st));
        WqeFeatSet(out, WQE_F_BIMODALITY,      WqeFeatBimodality(st));
    }
    if (st) {
        WqeFeatSet(out, WQE_F_BURST_LEN,    WqeFeatBurstLen(st));
        WqeFeatSet(out, WQE_F_BURST_GAP,    WqeFeatBurstGap(st));
        WqeFeatSet(out, WQE_F_IDLE_PERIODS, WqeFeatIdlePeriods(st));

        /* ACK/data ratio */
        if (st->total_pkts > 0) {
            double r = (double)st->total_ack_pkts
                     / (double)(st->total_ack_pkts + st->total_data_pkts
                                + 1);
            WqeFeatSet(out, WQE_F_ACK_DATA_RATIO, r);
        }
    }

    /* ─── Periodicity (expensive — needs flow state) ─── */
    if (flow && flow->period_state) {
        InterlockedIncrement64(&g_feat.expensive_extracts);
        WqeFeatSet(out, WQE_F_PERIODICITY, WqeFeatPeriodicity(flow));
        WqeFeatSet(out, WQE_F_TICK_RATE,   WqeFeatTickRate(flow));
        WqeFeatSet(out, WQE_F_SPECTRAL_ENTROPY,
                    (double)WqePeriodFeatureSpectralEntropy(flow));
    }

    /* ─── DPI ─── */
    if (dpi) {
        WqeFeatSet(out, WQE_F_TLS_SNI,  (dpi->flags & WQE_DPI_F_SNI) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_QUIC_SNI, (dpi->flags & WQE_DPI_F_QUIC) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_TLS_VER,  WqeFeatTlsVersion(dpi));
        WqeFeatSet(out, WQE_F_HTTP_HOST,(dpi->flags & WQE_DPI_F_HTTP_HOST) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_HTTP_UA,  (dpi->flags & WQE_DPI_F_HTTP_UA) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_DNS_QNAME,(dpi->flags & WQE_DPI_F_DNS_QNAME) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_DNS_QTYPE,WqeFeatDnsQtype(dpi));
        WqeFeatSet(out, WQE_F_QUIC_VER, WqeFeatQuicVersion(dpi));
        WqeFeatSet(out, WQE_F_QUIC_CIDLEN,(double)dpi->quic_cid_len);

        WqeFeatSet(out, WQE_F_JA3,      (dpi->flags & WQE_DPI_F_JA3) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_JA3S,     (dpi->flags & WQE_DPI_F_JA3S) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_JA4,      (dpi->flags & WQE_DPI_F_JA4) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_CERT_CN,  (dpi->flags & WQE_DPI_F_CERT_CN) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_CERT_ISSUER,(dpi->flags & WQE_DPI_F_CERT_ISSUER) ? 1.0 : 0.0);
        WqeFeatSet(out, WQE_F_ALPN,     (dpi->flags & WQE_DPI_F_ALPN) ? 1.0 : 0.0);

        if (dpi->flags & WQE_DPI_F_CATEGORIZED) {
            WqeFeatSet(out, WQE_F_SNI_CATEGORY, WqeFeatSniCategory(dpi));
        }
    }

    /* ─── Context ─── */
    if (ctx) {
        WqeFeatSet(out, WQE_F_LINE_ID,       WqeFeatLineId(ctx));
        WqeFeatSet(out, WQE_F_LINE_CONGESTED,WqeFeatLineCongested(ctx));
        WqeFeatSet(out, WQE_F_TIME_OF_DAY,   WqeFeatTimeOfDay(ctx));
        WqeFeatSet(out, WQE_F_DAY_OF_WEEK,   WqeFeatDayOfWeek(ctx));
        WqeFeatSet(out, WQE_F_LINE_RTT,      WqeFeatLineRtt(ctx));
        WqeFeatSet(out, WQE_F_TOTAL_BW,      WqeFeatTotalBw(ctx));
        WqeFeatSet(out, WQE_F_HEADROOM,      WqeFeatHeadroom(ctx));
        WqeFeatSet(out, WQE_F_HISTORY_CLASS, WqeFeatHistoryClass(ctx));
        WqeFeatSet(out, WQE_F_FLOW_COUNT_HOST, WqeFeatFlowCountHost(ctx));
        WqeFeatSet(out, WQE_F_PARALLEL_STREAMS, WqeFeatParallelStreams(ctx));
    }

    out->version = WQE_FEATURE_VEC_VERSION;
    out->computed_at_ms = (uint32_t)now;

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Single feature fast path
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeFeatSingle(WQE_FEAT_STATE *st, WQE_FLOW *flow,
                      uint32_t feat_idx,
                      const WQE_PARSED *p,
                      const WQE_DPI_RESULT *dpi,
                      const WQE_FEAT_CTX *ctx)
{
    InterlockedIncrement64(&g_feat.single_calls);

    switch (feat_idx) {
    /* Single-packet */
    case WQE_F_SIZE:      return p ? (double)p->view.total_len : 0.0;
    case WQE_F_PROTO:     return WqeFeatProto(p);
    case WQE_F_SRCPORT:   return WqeFeatSrcPort(p);
    case WQE_F_DSTPORT:   return WqeFeatDstPort(p);
    case WQE_F_TTL:       return WqeFeatTtl(p);
    case WQE_F_TOS:       return WqeFeatTos(p);
    case WQE_F_ECN:       return WqeFeatEcn(p);
    case WQE_F_TCPFLAGS:  return WqeFeatTcpFlags(p);
    case WQE_F_WIN:       return WqeFeatTcpWin(p);
    case WQE_F_TCPHLEN:   return WqeFeatTcpHlen(p);
    case WQE_F_UDPLEN:    return WqeFeatUdpLen(p);
    case WQE_F_TCPOPT:
        return (p && p->is_tcp && p->view.tcp_hlen > 20) ? 1.0 : 0.0;
    case WQE_F_TCPTS:
        return (p && p->view.has_ts) ? 1.0 : 0.0;

    /* Flow aggregate */
    case WQE_F_PPS:           return WqeFeatPps(flow);
    case WQE_F_BPS:           return WqeFeatBps(flow);
    case WQE_F_RTT:           return WqeFeatRtt(flow);
    case WQE_F_RTT_VAR:       return WqeFeatRttVar(flow);
    case WQE_F_RETRANS:       return WqeFeatRetrans(flow);
    case WQE_F_OOO:           return WqeFeatOoo(flow);
    case WQE_F_SYMMETRY:      return WqeFeatSymmetry(flow);
    case WQE_F_ULDL_RATIO:    return WqeFeatUlDlRatio(flow);
    case WQE_F_BYTES_IO:      return WqeFeatBytesIo(flow);
    case WQE_F_PKTCOUNT:      return WqeFeatPktCount(flow);
    case WQE_F_RATE_STABILITY:return WqeFeatRateStability(flow);
    case WQE_F_PEAK_AVG:      return WqeFeatPeakAvg(flow);
    case WQE_F_FLOW_DURATION:
        return WqeFeatFlowDuration(flow, wqe_now_ms());

    /* Ring-based */
    case WQE_F_INTERVAL_MEAN: return WqeFeatIntervalMean(st);
    case WQE_F_INTERVAL_VAR:  return WqeFeatIntervalVar(st);
    case WQE_F_PKTSIZE_MEAN:  return WqeFeatPktSizeMean(st);
    case WQE_F_PKTSIZE_STD:   return WqeFeatPktSizeStd(st);
    case WQE_F_PKTSIZE_ENTROPY:return WqeFeatPktSizeEntropy(st);
    case WQE_F_BURST_LEN:     return WqeFeatBurstLen(st);
    case WQE_F_BURST_GAP:     return WqeFeatBurstGap(st);
    case WQE_F_IDLE_PERIODS:  return WqeFeatIdlePeriods(st);
    case WQE_F_BIMODALITY:    return WqeFeatBimodality(st);

    /* Periodicity (expensive) */
    case WQE_F_PERIODICITY:
        InterlockedIncrement64(&g_feat.expensive_extracts);
        return WqeFeatPeriodicity(flow);
    case WQE_F_TICK_RATE:
        InterlockedIncrement64(&g_feat.expensive_extracts);
        return WqeFeatTickRate(flow);
    case WQE_F_SPECTRAL_ENTROPY:
        InterlockedIncrement64(&g_feat.expensive_extracts);
        return flow && flow->period_state
             ? (double)WqePeriodFeatureSpectralEntropy(flow) : 0.0;

    /* DPI */
    case WQE_F_TLS_SNI:  return dpi && (dpi->flags & WQE_DPI_F_SNI) ? 1.0 : 0.0;
    case WQE_F_QUIC_SNI: return dpi && (dpi->flags & WQE_DPI_F_QUIC) ? 1.0 : 0.0;
    case WQE_F_TLS_VER:  return WqeFeatTlsVersion(dpi);
    case WQE_F_JA3:      return dpi && (dpi->flags & WQE_DPI_F_JA3) ? 1.0 : 0.0;
    case WQE_F_JA3S:     return dpi && (dpi->flags & WQE_DPI_F_JA3S) ? 1.0 : 0.0;
    case WQE_F_ALPN:     return dpi && (dpi->flags & WQE_DPI_F_ALPN) ? 1.0 : 0.0;
    case WQE_F_SNI_CATEGORY:return WqeFeatSniCategory(dpi);
    case WQE_F_DNS_QTYPE:return WqeFeatDnsQtype(dpi);
    case WQE_F_QUIC_VER: return WqeFeatQuicVersion(dpi);

    /* Context */
    case WQE_F_LINE_ID:        return WqeFeatLineId(ctx);
    case WQE_F_LINE_CONGESTED: return WqeFeatLineCongested(ctx);
    case WQE_F_LINE_RTT:       return WqeFeatLineRtt(ctx);
    case WQE_F_TOTAL_BW:       return WqeFeatTotalBw(ctx);
    case WQE_F_HEADROOM:       return WqeFeatHeadroom(ctx);
    case WQE_F_TIME_OF_DAY:    return WqeFeatTimeOfDay(ctx);
    case WQE_F_DAY_OF_WEEK:    return WqeFeatDayOfWeek(ctx);
    case WQE_F_FLOW_COUNT_HOST:return WqeFeatFlowCountHost(ctx);
    case WQE_F_PARALLEL_STREAMS:return WqeFeatParallelStreams(ctx);
    case WQE_F_HISTORY_CLASS:  return WqeFeatHistoryClass(ctx);

    default:
        InterlockedIncrement64(&g_feat.nan_returns);
        return 0.0;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Normalization
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeFeatNormalize(uint32_t feat_idx, double raw) {
    if (feat_idx >= WQE_FEATURE_COUNT) return 0.0;
    const WQE_FEAT_META *m = &g_meta[feat_idx];
    if (m->flags & WQE_FF_CATEGORICAL) return raw;
    if (m->flags & WQE_FF_BINARY) return raw != 0.0 ? 1.0 : 0.0;

    double lo = m->lo, hi = m->hi;
    if (hi <= lo) return 0.0;

    double v = raw;
    if (m->log_scale) {
        if (v < 1.0) v = 1.0;
        if (hi < 1.0) hi = 1.0;
        if (lo < 1.0) lo = 1.0;
        v  = log10(v);
        hi = log10(hi);
        lo = log10(lo);
    }
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (v - lo) / (hi - lo);
}

double WqeFeatDenormalize(uint32_t feat_idx, double norm) {
    if (feat_idx >= WQE_FEATURE_COUNT) return 0.0;
    const WQE_FEAT_META *m = &g_meta[feat_idx];
    if (norm < 0.0) norm = 0.0;
    if (norm > 1.0) norm = 1.0;

    double lo = m->lo, hi = m->hi;
    if (m->log_scale) {
        if (lo < 1.0) lo = 1.0;
        if (hi < 1.0) hi = 1.0;
        lo = log10(lo);
        hi = log10(hi);
    }
    double v = lo + norm * (hi - lo);
    if (m->log_scale) v = pow(10.0, v);
    return v;
}

VOID WqeFeatNormalizeVec(WQE_FEATURE_VEC *v) {
    if (!v) return;
    for (uint32_t i = 0; i < WQE_FEATURE_COUNT; i++) {
        if (!WqeFeatValid(v, i)) continue;
        v->v[i] = WqeFeatNormalize(i, v->v[i]);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Metadata
 * ═══════════════════════════════════════════════════════════════════════ */

const WQE_FEAT_META *WqeFeatMeta(uint32_t feat_idx) {
    if (feat_idx >= WQE_FEATURE_COUNT) return NULL;
    return &g_meta[feat_idx];
}

const char *WqeFeatName(uint32_t feat_idx) {
    if (feat_idx >= WQE_FEATURE_COUNT) return "?";
    return g_meta[feat_idx].name ? g_meta[feat_idx].name : "?";
}

int WqeFeatByName(const char *name) {
    if (!name) return -1;
    for (uint32_t i = 0; i < WQE_FEATURE_COUNT; i++) {
        if (g_meta[i].name &&
            WqeStrCaseCmp(g_meta[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

WQE_FEAT_CATEGORY WqeFeatCategory(uint32_t feat_idx) {
    if (feat_idx >= WQE_FEATURE_COUNT) return WQE_FCAT_UNKNOWN;
    if (feat_idx <= 31) return WQE_FCAT_SINGLE;
    if (feat_idx <= 69) return WQE_FCAT_FLOW;
    if (feat_idx <= 81) return WQE_FCAT_CROSSFLOW;
    if (feat_idx <= 91) return WQE_FCAT_DPI;
    if (feat_idx <= 99) return WQE_FCAT_CTX;
    return WQE_FCAT_ML;
}

int WqeFeatNextInCategory(WQE_FEAT_CATEGORY cat, int prev_idx) {
    int start = prev_idx < 0 ? 0 : prev_idx + 1;
    for (int i = start; i < (int)WQE_FEATURE_COUNT; i++) {
        if (WqeFeatCategory((uint32_t)i) == cat) return i;
    }
    return -1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFeaturesGetStats(WQE_FEAT_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->updates = (uint64_t)WQE_ATOMIC_GET64(&g_feat.updates);
    out->extracts = (uint64_t)WQE_ATOMIC_GET64(&g_feat.extracts);
    out->single_calls = (uint64_t)WQE_ATOMIC_GET64(&g_feat.single_calls);
    out->state_creates = (uint64_t)WQE_ATOMIC_GET64(&g_feat.state_creates);
    out->state_destroys = (uint64_t)WQE_ATOMIC_GET64(&g_feat.state_destroys);
    out->expensive_extracts = (uint64_t)WQE_ATOMIC_GET64(&g_feat.expensive_extracts);
    out->nan_returns = (uint64_t)WQE_ATOMIC_GET64(&g_feat.nan_returns);
    out->not_ready = (uint64_t)WQE_ATOMIC_GET64(&g_feat.not_ready);
    out->states_live = (uint32_t)InterlockedCompareExchange(&g_feat.states_live,
                                                             0, 0);
    out->states_peak = (uint32_t)InterlockedCompareExchange(&g_feat.states_peak,
                                                             0, 0);
}

VOID WqeFeaturesResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_feat.updates, 0);
    WQE_ATOMIC_SET64(&g_feat.extracts, 0);
    WQE_ATOMIC_SET64(&g_feat.single_calls, 0);
    WQE_ATOMIC_SET64(&g_feat.state_creates, 0);
    WQE_ATOMIC_SET64(&g_feat.state_destroys, 0);
    WQE_ATOMIC_SET64(&g_feat.expensive_extracts, 0);
    WQE_ATOMIC_SET64(&g_feat.nan_returns, 0);
    WQE_ATOMIC_SET64(&g_feat.not_ready, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Debug / serialization
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFeatDump(const WQE_FEATURE_VEC *v, WQE_LOG_LEVEL level,
                  const char *prefix)
{
    if (!v) return;
    const char *p = prefix ? prefix : "";
    WqeLog(level, "%sFeature vector (%u valid):", p, 0);
    for (uint32_t i = 0; i < WQE_FEATURE_COUNT; i++) {
        if (!WqeFeatValid(v, i)) continue;
        WqeLog(level, "%s  [%3u] %-20s = %.4f",
                p, i, WqeFeatName(i), v->v[i]);
    }
}

WQE_STATUS WqeFeatToJson(const WQE_FEATURE_VEC *v, char *buf,
                          uint32_t buf_sz)
{
    uint32_t pos = 0;
    int n;
    if (!v || !buf || buf_sz < 64) return WQE_ERR_PARAM;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "{");
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    int first = 1;
    for (uint32_t i = 0; i < WQE_FEATURE_COUNT; i++) {
        if (!WqeFeatValid(v, i)) continue;
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                         "%s\"%s\":%.4f",
                         first ? "" : ",",
                         WqeFeatName(i),
                         v->v[i]);
        if (n < 0) return WQE_ERR_OVERFLOW;
        pos += (uint32_t)n;
        first = 0;
        if (pos + 32 >= buf_sz) break;
    }
    _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "}");
    return WQE_OK;
}

WQE_STATUS WqeFeatToCsv(const WQE_FEATURE_VEC *v, char *buf,
                         uint32_t buf_sz)
{
    uint32_t pos = 0;
    if (!v || !buf || buf_sz < 32) return WQE_ERR_PARAM;

    /* header */
    for (uint32_t i = 0; i < WQE_FEATURE_COUNT; i++) {
        int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                             "%s%s", i == 0 ? "" : ",",
                             WqeFeatName(i));
        if (n < 0) return WQE_ERR_OVERFLOW;
        pos += (uint32_t)n;
    }
    /* newline */
    if (pos + 2 < buf_sz) {
        buf[pos++] = '\n'; buf[pos] = 0;
    }
    /* values */
    for (uint32_t i = 0; i < WQE_FEATURE_COUNT; i++) {
        int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                             "%s%.4f", i == 0 ? "" : ",",
                             WqeFeatValid(v, i) ? v->v[i] : 0.0);
        if (n < 0) return WQE_ERR_OVERFLOW;
        pos += (uint32_t)n;
    }
    if (pos + 2 < buf_sz) {
        buf[pos++] = '\n'; buf[pos] = 0;
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Feature mask presets
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFeatMaskFast(WQE_DETECT_MASK *m) {
    wqe_det_clear(m);
    /* only cheap single + basic flow features */
    wqe_det_set(m, WQE_F_SIZE);
    wqe_det_set(m, WQE_F_PROTO);
    wqe_det_set(m, WQE_F_SRCPORT);
    wqe_det_set(m, WQE_F_DSTPORT);
    wqe_det_set(m, WQE_F_TCPFLAGS);
    wqe_det_set(m, WQE_F_PPS);
    wqe_det_set(m, WQE_F_BPS);
    wqe_det_set(m, WQE_F_PKTSIZE_MEAN);
    wqe_det_set(m, WQE_F_SYMMETRY);
    wqe_det_set(m, WQE_F_ULDL_RATIO);
}

VOID WqeFeatMaskBalanced(WQE_DETECT_MASK *m) {
    wqe_det_clear(m);
    /* all single + flow (skip expensive & ML & crossflow) */
    for (uint32_t i = 0; i <= WQE_F_BIMODALITY; i++) {
        if (g_meta[i].flags & WQE_FF_EXPENSIVE) continue;
        wqe_det_set(m, i);
    }
    /* DPI basics */
    wqe_det_set(m, WQE_F_TLS_SNI);
    wqe_det_set(m, WQE_F_DNS_QNAME);
    wqe_det_set(m, WQE_F_SNI_CATEGORY);
}

VOID WqeFeatMaskFull(WQE_DETECT_MASK *m) {
    wqe_det_set_all(m);
}

VOID WqeFeatMaskGame(WQE_DETECT_MASK *m) {
    wqe_det_clear(m);
    wqe_det_set(m, WQE_F_PPS);
    wqe_det_set(m, WQE_F_BPS);
    wqe_det_set(m, WQE_F_PKTSIZE_MEAN);
    wqe_det_set(m, WQE_F_PKTSIZE_STD);
    wqe_det_set(m, WQE_F_BIMODALITY);
    wqe_det_set(m, WQE_F_SYMMETRY);
    wqe_det_set(m, WQE_F_ULDL_RATIO);
    wqe_det_set(m, WQE_F_INTERVAL_MEAN);
    wqe_det_set(m, WQE_F_INTERVAL_VAR);
    wqe_det_set(m, WQE_F_PERIODICITY);
    wqe_det_set(m, WQE_F_TICK_RATE);
    wqe_det_set(m, WQE_F_RTT);
    wqe_det_set(m, WQE_F_RTT_VAR);
    wqe_det_set(m, WQE_F_FLOW_DURATION);
    wqe_det_set(m, WQE_F_RATE_STABILITY);
    wqe_det_set(m, WQE_F_BURST_LEN);
}

VOID WqeFeatMaskStream(WQE_DETECT_MASK *m) {
    wqe_det_clear(m);
    wqe_det_set(m, WQE_F_PPS);
    wqe_det_set(m, WQE_F_BPS);
    wqe_det_set(m, WQE_F_ULDL_RATIO);
    wqe_det_set(m, WQE_F_PKTSIZE_MEAN);
    wqe_det_set(m, WQE_F_PKTSIZE_STD);
    wqe_det_set(m, WQE_F_RATE_STABILITY);
    wqe_det_set(m, WQE_F_FLOW_DURATION);
    wqe_det_set(m, WQE_F_BYTES_IO);
    wqe_det_set(m, WQE_F_PEAK_AVG);
    wqe_det_set(m, WQE_F_SNI_CATEGORY);
}