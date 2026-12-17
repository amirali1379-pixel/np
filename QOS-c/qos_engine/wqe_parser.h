/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_parser.h
 *
 *  QoS Engine — Packet parser (L2 / L3 / L4) and in-place modifiers.
 *
 *  این فایل مسئول:
 *      1. Parse کردن بسته خام WinDivert به view ساخت‌یافته
 *      2. استخراج 5-tuple + همه‌ی فیلدهای L3/L4
 *      3. Parse کردن TCP options (MSS / TS / SACK / WScale)
 *      4. تشخیص fragment (first / middle / last)
 *      5. Modify کردن in-place با checksum incremental
 *      6. ساختاردهی payload pointer برای DPI
 *
 *  پشتیبانی:
 *      - IPv4 (کامل)
 *      - IPv6 (کامل)
 *      - TCP / UDP / ICMP / ICMPv6 / GRE / ESP / SCTP (parse)
 *      - Ethernet / Raw IP (L2 aware)
 *      - VLAN 802.1Q / QinQ (skip)
 *      - MPLS (skip)
 *
 *  همه‌ی modifierها checksum را incremental بروز می‌کنند تا O(1) باشد.
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_PARSER_H
#define WQE_PARSER_H

#include "wqe_types.h"
#include "wqe_util.h"   /* WqeHashTuple5 (used by inline wqe_tuple_hash) */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* EtherTypes */
#define WQE_ETHERTYPE_IPV4       0x0800
#define WQE_ETHERTYPE_ARP        0x0806
#define WQE_ETHERTYPE_VLAN       0x8100
#define WQE_ETHERTYPE_QINQ       0x88A8
#define WQE_ETHERTYPE_IPV6       0x86DD
#define WQE_ETHERTYPE_MPLS       0x8847
#define WQE_ETHERTYPE_PPPOE      0x8864

/* IP protocol numbers — re-aliased for convenience */
#define WQE_IPPROTO_HOPOPT       0
#define WQE_IPPROTO_ICMP         1
#define WQE_IPPROTO_IGMP         2
#define WQE_IPPROTO_TCP          6
#define WQE_IPPROTO_UDP          17
#define WQE_IPPROTO_IPV6         41
#define WQE_IPPROTO_ROUTING      43
#define WQE_IPPROTO_FRAGMENT     44
#define WQE_IPPROTO_GRE          47
#define WQE_IPPROTO_ESP          50
#define WQE_IPPROTO_AH           51
#define WQE_IPPROTO_ICMPV6       58
#define WQE_IPPROTO_NONE         59
#define WQE_IPPROTO_DSTOPTS      60
#define WQE_IPPROTO_OSPF         89
#define WQE_IPPROTO_SCTP         132

/* Minimum header sizes */
#define WQE_IPV4_HDR_MIN         20
#define WQE_IPV6_HDR_MIN         40
#define WQE_TCP_HDR_MIN          20
#define WQE_UDP_HDR_LEN          8
#define WQE_ICMP_HDR_MIN         8
#define WQE_ICMPV6_HDR_MIN       4

/* Ethernet */
#define WQE_ETH_HDR_LEN          14
#define WQE_VLAN_HDR_LEN         4
#define WQE_MPLS_LABEL_LEN       4

/* TCP option kinds */
#define WQE_TCPOPT_END           0
#define WQE_TCPOPT_NOP           1
#define WQE_TCPOPT_MSS           2
#define WQE_TCPOPT_WS            3
#define WQE_TCPOPT_SACK_PERM     4
#define WQE_TCPOPT_SACK          5
#define WQE_TCPOPT_TS            8
#define WQE_TCPOPT_MD5           19
#define WQE_TCPOPT_FASTOPEN      34

/* TCP option lengths */
#define WQE_TCPOPT_MSS_LEN       4
#define WQE_TCPOPT_WS_LEN        3
#define WQE_TCPOPT_TS_LEN        10
#define WQE_TCPOPT_SACK_PERM_LEN 2

/* Fragment flags */
#define WQE_FRAG_NONE            0
#define WQE_FRAG_FIRST           1
#define WQE_FRAG_MIDDLE          2
#define WQE_FRAG_LAST            3
#define WQE_FRAG_SINGLE          4   /* not fragmented */

/* Parser flags */
#define WQE_PARSE_F_IPV4         (1u << 0)
#define WQE_PARSE_F_IPV6         (1u << 1)
#define WQE_PARSE_F_HAS_ETH      (1u << 2)
#define WQE_PARSE_F_HAS_VLAN     (1u << 3)
#define WQE_PARSE_F_HAS_QINQ     (1u << 4)
#define WQE_PARSE_F_HAS_MPLS     (1u << 5)
#define WQE_PARSE_F_IS_FRAG      (1u << 6)
#define WQE_PARSE_F_IS_FIRST     (1u << 7)
#define WQE_PARSE_F_IS_LAST      (1u << 8)
#define WQE_PARSE_F_TCP          (1u << 9)
#define WQE_PARSE_F_UDP          (1u << 10)
#define WQE_PARSE_F_ICMP         (1u << 11)
#define WQE_PARSE_F_ICMPV6       (1u << 12)
#define WQE_PARSE_F_SCTP         (1u << 13)
#define WQE_PARSE_F_GRE          (1u << 14)
#define WQE_PARSE_F_ESP          (1u << 15)
#define WQE_PARSE_F_HAS_PAYLOAD  (1u << 16)
#define WQE_PARSE_F_TRUNCATED    (1u << 17)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Packet view (parsed header fields)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PACKET_VIEW_S {
    /* ─── L2 (optional) ─── */
    uint16_t  eth_type;             /* 0x0800, 0x86DD, ... */
    uint16_t  vlan_id;              /* 0xFFFF = none */
    uint16_t  vlan_id_inner;        /* QinQ inner */
    uint8_t   has_eth;
    uint8_t   has_vlan;
    uint8_t   has_qinq;
    uint8_t   has_mpls;
    uint8_t   eth_src[6];
    uint8_t   eth_dst[6];

    /* ─── L3 ─── */
    uint8_t   version;              /* 4 or 6 */
    uint8_t   ihl;                  /* IPv4 header length in bytes */
    uint8_t   tos;                  /* IPv4 TOS / IPv6 Traffic Class */
    uint8_t   dscp;                 /* TOS >> 2 */
    uint8_t   ecn;                  /* TOS & 0x03 */
    uint8_t   ttl;                  /* IPv4 TTL / IPv6 Hop Limit */
    uint8_t   proto;                /* L4 protocol */
    uint8_t   _pad0;
    uint16_t  total_len;            /* IP total length (host order) */
    uint16_t  ip_id;                /* IPv4 identification */
    uint16_t  ip_flags_frag;        /* flags + fragment offset */
    uint8_t   frag_flags;           /* parsed: DF/MF bits */
    uint8_t   frag_class;           /* WQE_FRAG_* */
    uint16_t  frag_offset;          /* in 8-byte units */
    uint32_t  src_ip;               /* IPv4 */
    uint32_t  dst_ip;
    uint8_t   src_ip6[16];
    uint8_t   dst_ip6[16];
    uint32_t  flow_label;           /* IPv6 flow label */
    uint8_t   next_hdr;             /* IPv6 next header */
    uint8_t   hop_limit;            /* IPv6 hop limit */

    /* ─── Offsets ─── */
    uint32_t  l2_off;               /* offset of L2 header (0 if none) */
    uint32_t  l3_off;               /* offset of IP header */
    uint32_t  l4_off;               /* offset of L4 header */
    uint32_t  payload_off;          /* offset of payload */
    uint32_t  payload_len;          /* payload bytes */
    uint32_t  l3_len;               /* IP header length */
    uint32_t  l4_len;               /* L4 header length */
    uint32_t  wire_len;             /* total bytes in packet buffer */

    /* ─── L4 — TCP ─── */
    uint16_t  src_port;
    uint16_t  dst_port;
    uint32_t  seq;
    uint32_t  ack;
    uint8_t   tcp_flags;
    uint16_t  tcp_win;
    uint16_t  tcp_urg;
    uint8_t   tcp_hlen;
    uint16_t  tcp_csum;
    uint16_t  tcp_csum_off;         /* offset within packet */
    uint16_t  tcp_flags_off;

    /* ─── TCP options ─── */
    uint16_t  mss;                  /* 0 if absent */
    uint8_t   has_ts;
    uint8_t   has_sack;
    uint8_t   has_wscale;
    uint8_t   has_fastopen;
    uint32_t  ts_val;
    uint32_t  ts_echo;
    uint8_t   wscale;
    uint16_t  ts_off;               /* offset of TS option value */

    /* ─── L4 — UDP ─── */
    uint16_t  udp_len;
    uint16_t  udp_csum;

    /* ─── L4 — ICMP ─── */
    uint8_t   icmp_type;
    uint8_t   icmp_code;

    /* ─── Flags ─── */
    uint32_t  parse_flags;          /* WQE_PARSE_F_* */
    uint32_t  reserved;
} WQE_PACKET_VIEW;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — 5-tuple
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_TUPLE_S {
    uint32_t  src_ip;
    uint32_t  dst_ip;
    uint16_t  src_port;
    uint16_t  dst_port;
    uint8_t   proto;
    uint8_t   direction;      /* 0=forward, 1=reverse */
    uint8_t   _pad[2];
} WQE_TUPLE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Parsed packet (view + tuple + metadata)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PARSED_S {
    WQE_PACKET_VIEW  view;
    WQE_TUPLE        tuple;
    /* Convenience aliases (avoid recompute) */
    uint8_t          is_tcp;
    uint8_t          is_udp;
    uint8_t          is_icmp;
    uint8_t          is_ipv4;
    uint8_t          is_ipv6;
    uint8_t          is_fragment;
    uint8_t          is_first_frag;
    uint8_t          is_last_frag;
    uint8_t          has_payload;
    uint8_t          truncated;
    uint8_t          _pad[2];
} WQE_PARSED;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Parse options
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PARSE_OPTS_S {
    /* Layers to skip: WinDivert may strip L2. */
    int       has_ethernet;      /* 1 = packet starts with Ethernet */
    int       skip_vlan;         /* 1 = auto-skip VLAN tags */
    int       strict;            /* 1 = fail on any malformed field */
    int       parse_tcp_opts;    /* 1 = parse MSS/TS/SACK/WScale */
    int       parse_tcp_ts;      /* 1 = parse timestamps */
    int       allow_truncated;   /* 1 = don't fail on short payload */
} WQE_PARSE_OPTS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Parser API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Main entry point.
 *   - pkt, len       : raw packet buffer
 *   - opts           : parse options (can be NULL for defaults)
 *   - out            : parsed output (must be non-NULL)
 *
 * Returns WQE_OK on success. On malformed packet returns
 * WQE_ERR_TRUNCATED / WQE_ERR_PROTO / WQE_ERR_PARAM.
 *
 * Note: does NOT validate checksums (that's caller's job).
 */
WQE_STATUS  WqeParse(const uint8_t *pkt, uint32_t len,
                      const WQE_PARSE_OPTS *opts,
                      WQE_PARSED *out);

/*
 * Fast variant — assumes Ethernet-less packet (raw IP from WinDivert),
 * and no options parsing. Use when you know the context.
 */
WQE_STATUS  WqeParseFast(const uint8_t *pkt, uint32_t len,
                          WQE_PARSED *out);

/*
 * Parse L2 only — fills eth_* fields and adjusts l3_off.
 * Useful when caller wants to inspect L2 then continue.
 */
WQE_STATUS  WqeParseL2(const uint8_t *pkt, uint32_t len,
                        WQE_PACKET_VIEW *view);

/*
 * Parse L3 (IPv4/IPv6) given view.l3_off already set.
 */
WQE_STATUS  WqeParseL3(const uint8_t *pkt, uint32_t len,
                        WQE_PACKET_VIEW *view);

/*
 * Parse L4 (TCP/UDP/ICMP) given view.l4_off already set.
 */
WQE_STATUS  WqeParseL4(const uint8_t *pkt, uint32_t len,
                        WQE_PACKET_VIEW *view);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — TCP options parsing
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Parse TCP options block.
 *   tcp_hdr  : pointer to start of TCP header
 *   tcp_len  : total bytes of TCP header including options
 *   out_*    : optional outputs (can be NULL)
 *
 * Returns WQE_OK on success, WQE_ERR_PARAM if header too short,
 * WQE_ERR_TRUNCATED if options block truncated.
 */
WQE_STATUS  WqeParseTcpOptions(const uint8_t *tcp_hdr, uint32_t tcp_len,
                                uint16_t *out_mss,
                                uint8_t  *out_has_ts,
                                uint32_t *out_ts_val,
                                uint32_t *out_ts_echo,
                                uint8_t  *out_has_sack,
                                uint8_t  *out_has_wscale,
                                uint8_t  *out_wscale,
                                uint16_t *out_ts_off);

/*
 * Locate a specific TCP option.
 *   kind : WQE_TCPOPT_*
 *   Returns pointer to option data (after kind+len), or NULL.
 *   out_len receives data length (excluding kind and len bytes).
 */
const uint8_t *WqeTcpFindOption(const uint8_t *tcp_hdr, uint32_t tcp_len,
                                 uint8_t kind, uint8_t *out_len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Fragment helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Classify IPv4 fragment.
 *   Returns WQE_FRAG_NONE / FIRST / MIDDLE / LAST / SINGLE.
 */
uint8_t  WqeClassifyFragment(uint16_t ip_flags_frag);

/* Check if two fragments belong to same datagram */
int      WqeSameDatagram(uint32_t src, uint32_t dst, uint16_t ip_id,
                          uint8_t proto);

/* Compute fragment offset in bytes (not 8-byte units). */
WQE_INLINE uint32_t wqe_frag_offset_bytes(uint16_t ip_flags_frag) {
    return (uint32_t)(ip_flags_frag & WQE_IP_OFFSET_MASK) * 8u;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Packet modification (in-place, incremental checksum)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * All modifiers operate on the raw buffer in place.
 *
 * They MUST be called with a `p` view that was produced by the same
 * buffer (offsets consistent). After modification, the view fields
 * are NOT automatically updated — callers must call WqeRefreshView()
 * if they need updated fields.
 *
 * Checksum updates:
 *   - IPv4 header checksum: incremental update
 *   - TCP/UDP checksum    : incremental update (opt. via setting)
 *   - If incremental cannot be done (e.g. length change), full
 *     recomputation is used (WqeRecomputeL4Csum).
 */

WQE_STATUS  WqeModifyTtl(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                          uint8_t new_ttl);

WQE_STATUS  WqeModifyTos(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                          uint8_t new_tos);

WQE_STATUS  WqeModifyDscp(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                           uint8_t dscp);

WQE_STATUS  WqeModifyEcn(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                          uint8_t ecn);

WQE_STATUS  WqeModifyIpId(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                           uint16_t new_id);

WQE_STATUS  WqeModifyTcpWin(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                             uint16_t new_win);

WQE_STATUS  WqeModifyTcpFlags(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                               uint8_t set_mask, uint8_t clear_mask);

WQE_STATUS  WqeModifyTcpSeq(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                             uint32_t new_seq);

WQE_STATUS  WqeModifyTcpAck(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                             uint32_t new_ack);

WQE_STATUS  WqeModifyTcpTs(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                            uint32_t new_ts_val);

WQE_STATUS  WqeClampMss(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *p,
                         uint16_t new_mss);

/* ─── Checksum recomputation ─── */
WQE_STATUS  WqeRecomputeIpCsum(uint8_t *pkt, uint32_t len,
                                WQE_PACKET_VIEW *p);
WQE_STATUS  WqeRecomputeL4Csum(uint8_t *pkt, uint32_t len,
                                WQE_PACKET_VIEW *p);

/* ─── Refresh view after modification ─── */
WQE_STATUS  WqeRefreshView(const uint8_t *pkt, uint32_t len,
                            WQE_PACKET_VIEW *p);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Packet surgery (length-changing)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * These change packet length. They require extra buffer space
 * (max_new_len must be >= len + added bytes).
 *
 * They return the NEW length via *out_len.
 */

/*
 * Truncate as IPv4 first fragment.
 *   - Keeps IP header + first `keep_l4` bytes of L4.
 *   - Sets MF flag, clears DF.
 *   - Fragment offset = 0.
 *   - Recomputes IP total length + checksum.
 *   - L4 checksum is INVALIDATED (set to 0 for UDP, left for TCP).
 *
 * Used for "ghost drop": server cannot reassemble, drops after timeout.
 */
WQE_STATUS  WqeTruncateAsFragment(uint8_t *pkt, uint32_t len,
                                    uint32_t keep_l4,
                                    uint32_t *out_len);

/*
 * Split packet at given offset into two TCP segments.
 *   - Both share original IP ID.
 *   - First segment: FIN=0, PSH=0, MF=0, len = split_at
 *   - Second segment: seq += split_at_bytes, MF=0
 *   - Both get recomputed checksums.
 *
 * Needed for SNI fragmentation.
 *
 * NOTE: `pkt` is NOT const — part 1 is written back in place.
 * Only part 2 is emitted through out_pkt2.
 *
 * `out_pkt2` must point to pre-allocated buffer of at least `len`.
 * `out_len1` / `out_len2` receive resulting lengths.
 */
WQE_STATUS  WqeSplitTcpSegment(uint8_t *pkt, uint32_t len,
                                const WQE_PACKET_VIEW *p,
                                uint32_t split_at_payload_off,
                                uint8_t *out_pkt2, uint32_t out_pkt2_cap,
                                uint32_t *out_len1,
                                uint32_t *out_len2);

/*
 * Overwrite a byte range with another byte range (for overlap desync).
 * Both ranges must be within packet.
 */
WQE_STATUS  WqeOverwriteRange(uint8_t *pkt, uint32_t len,
                                uint32_t dst_off,
                                const uint8_t *src, uint32_t src_len);

/*
 * Corrupt a single byte (XOR with mask).
 */
WQE_STATUS  WqeCorruptByte(uint8_t *pkt, uint32_t len, uint32_t offset,
                            uint8_t xor_mask);

/*
 * Corrupt N bytes at random offsets within payload.
 */
WQE_STATUS  WqeCorruptPayload(uint8_t *pkt, uint32_t len,
                                const WQE_PACKET_VIEW *p,
                                uint32_t count);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Payload extraction helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Extract payload pointer + length.
 * Returns pointer into packet buffer, or NULL if no payload.
 */
const uint8_t *WqePayloadPtr(const uint8_t *pkt,
                               const WQE_PACKET_VIEW *p,
                               uint32_t *out_len);

/*
 * Check if payload starts with a given magic (first N bytes).
 */
int  WqePayloadStartsWith(const uint8_t *payload, uint32_t len,
                           const uint8_t *magic, uint32_t magic_len);

/*
 * Compute Shannon entropy of payload.
 * Useful for encrypted vs plaintext discrimination.
 */
double  WqePayloadEntropy(const uint8_t *pkt, const WQE_PACKET_VIEW *p);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Pseudo-header & checksum helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Compute TCP/UDP checksum from scratch.
 * `l4_hdr` points to TCP/UDP header; `l4_len` includes header + payload.
 */
uint16_t  WqeComputeL4Csum(const uint8_t *l4_hdr, uint32_t l4_len,
                            uint32_t src_ip, uint32_t dst_ip,
                            uint8_t proto);

uint16_t  WqeComputeIpCsum(const uint8_t *ip_hdr, uint32_t ip_len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Utility queries on parsed view
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * True if packet is pure ACK (ACK flag set, no payload, no SYN/FIN/RST).
 */
WQE_INLINE int wqe_is_pure_ack(const WQE_PARSED *p) {
    return p->is_tcp
        && (p->view.tcp_flags & WQE_TCP_ACK)
        && !(p->view.tcp_flags & (WQE_TCP_SYN | WQE_TCP_FIN | WQE_TCP_RST))
        && (p->view.payload_len == 0);
}

/*
 * True if packet is TCP handshake packet (SYN only, no ACK).
 */
WQE_INLINE int wqe_is_syn(const WQE_PARSED *p) {
    return p->is_tcp
        && (p->view.tcp_flags & WQE_TCP_SYN)
        && !(p->view.tcp_flags & WQE_TCP_ACK);
}

WQE_INLINE int wqe_is_syn_ack(const WQE_PARSED *p) {
    return p->is_tcp
        && (p->view.tcp_flags & WQE_TCP_SYN)
        && (p->view.tcp_flags & WQE_TCP_ACK);
}

WQE_INLINE int wqe_is_fin(const WQE_PARSED *p) {
    return p->is_tcp && (p->view.tcp_flags & WQE_TCP_FIN);
}

WQE_INLINE int wqe_is_rst(const WQE_PARSED *p) {
    return p->is_tcp && (p->view.tcp_flags & WQE_TCP_RST);
}

WQE_INLINE int wqe_is_udp_short(const WQE_PARSED *p) {
    return p->is_udp && p->view.payload_len < 16;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — 5-tuple helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_tuple_eq(const WQE_TUPLE *a, const WQE_TUPLE *b) {
    return a->src_ip   == b->src_ip
        && a->dst_ip   == b->dst_ip
        && a->src_port == b->src_port
        && a->dst_port == b->dst_port
        && a->proto    == b->proto;
}

WQE_INLINE void wqe_tuple_reverse(WQE_TUPLE *t) {
    uint32_t tmp_ip   = t->src_ip;
    uint16_t tmp_port = t->src_port;
    t->src_ip   = t->dst_ip;
    t->dst_ip   = tmp_ip;
    t->src_port = t->dst_port;
    t->dst_port = tmp_port;
    t->direction = (uint8_t)(t->direction ? 0 : 1);
}

WQE_INLINE uint32_t wqe_tuple_hash(const WQE_TUPLE *t) {
    return WqeHashTuple5(t->src_ip, t->dst_ip, t->src_port,
                          t->dst_port, t->proto);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Global init
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeParserInit(void);
VOID        WqeParserShutdown(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_parser.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_PARSER_H */