/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_parser.c
 *
 *  QoS Engine — Packet parser (L2/L3/L4) and in-place modifiers.
 *
 *  STANDALONE: فقط وابسته به wqe_parser.h, wqe_util.h, wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - هیچ. این فایل کاملاً مستقل است.
 *      - اگر برنامه اصلی parser خودش را دارد، می‌توان این فایل را
 *        جایگزین کرد، اما ABI آن ثابت است.
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_parser.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal helpers
 * ═══════════════════════════════════════════════════════════════════════ */

#define PARSER_MAGIC    0x57514550u  /* "WQEP" */

static volatile LONG g_parser_initialized = 0;

/* Safe bounds check: offset + size must fit within len */
static __inline int pkt_bounds_ok(uint32_t off, uint32_t size, uint32_t len) {
    if (off > len) return 0;
    if (size > len - off) return 0;
    return 1;
}

/* ─── VLAN tag skip ─── */
static WQE_STATUS skip_vlan(const uint8_t *pkt, uint32_t len,
                             uint32_t *off, uint16_t *vlan_id_out,
                             int *has_vlan, uint32_t depth)
{
    uint16_t etype;

    if (depth >= 3) return WQE_ERR_PROTO;   /* too many tags */
    if (!pkt_bounds_ok(*off, 4, len)) return WQE_ERR_TRUNCATED;

    etype = wqe_be16(pkt + *off - 2);   /* previous ethertype at off-2 */
    (void)etype;

    /* at *off we have [TPID 2][TCI 2] */
    {
        uint16_t tpid = wqe_be16(pkt + *off);
        if (tpid != WQE_ETHERTYPE_VLAN && tpid != WQE_ETHERTYPE_QINQ)
            return WQE_OK;
    }

    {
        uint16_t tci = wqe_be16(pkt + *off + 2);
        if (vlan_id_out && depth == 0) {
            *vlan_id_out = (uint16_t)(tci & 0x0FFF);
            if (has_vlan) *has_vlan = 1;
        }
        *off += 4;
    }

    /* next ethertype */
    if (!pkt_bounds_ok(*off, 2, len)) return WQE_ERR_TRUNCATED;
    {
        uint16_t ne = wqe_be16(pkt + *off);
        if (ne == WQE_ETHERTYPE_VLAN || ne == WQE_ETHERTYPE_QINQ) {
            *off += 2;   /* tpid of next */
            return skip_vlan(pkt, len, off, vlan_id_out, has_vlan, depth + 1);
        }
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — L2 parser
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeParseL2(const uint8_t *pkt, uint32_t len,
                       WQE_PACKET_VIEW *v)
{
    uint16_t ethertype;
    uint32_t off = 0;

    if (!pkt || !v) return WQE_ERR_PARAM;
    if (len < WQE_ETH_HDR_LEN) return WQE_ERR_TRUNCATED;

    memcpy(v->eth_dst, pkt + 0, 6);
    memcpy(v->eth_src, pkt + 6, 6);
    ethertype = wqe_be16(pkt + 12);
    v->eth_type = ethertype;
    v->has_eth = 1;
    v->l2_off  = 0;
    off = 14;

    /* VLAN handling */
    if (ethertype == WQE_ETHERTYPE_VLAN || ethertype == WQE_ETHERTYPE_QINQ) {
        int has_vlan = 0;
        uint16_t vid = 0xFFFF;
        WQE_STATUS s = skip_vlan(pkt, len, &off, &vid, &has_vlan, 0);
        if (s != WQE_OK) return s;
        v->has_vlan = has_vlan;
        if (has_vlan) {
            v->vlan_id = vid;
            /* check for QinQ */
            if (ethertype == WQE_ETHERTYPE_QINQ) v->has_qinq = 1;
        }
        /* re-read ethertype at end */
        if (!pkt_bounds_ok(off, 2, len)) return WQE_ERR_TRUNCATED;
        v->eth_type = wqe_be16(pkt + off - 2);
    }

    v->l3_off = off;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — L3 parser (IPv4 / IPv6)
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_STATUS parse_ipv4(const uint8_t *pkt, uint32_t len,
                              WQE_PACKET_VIEW *v)
{
    uint8_t  ihl_bytes;
    uint16_t total_len;
    uint16_t frag_field;

    if (!pkt_bounds_ok(v->l3_off, WQE_IPV4_HDR_MIN, len))
        return WQE_ERR_TRUNCATED;

    {
        const uint8_t *ip = pkt + v->l3_off;

        if ((ip[0] >> 4) != 4) return WQE_ERR_PROTO;

        ihl_bytes = (uint8_t)((ip[0] & 0x0F) * 4);
        if (ihl_bytes < WQE_IPV4_HDR_MIN) return WQE_ERR_PROTO;
        if (!pkt_bounds_ok(v->l3_off, ihl_bytes, len))
            return WQE_ERR_TRUNCATED;

        v->version  = 4;
        v->ihl      = ihl_bytes;
        v->tos      = ip[1];
        v->dscp     = (uint8_t)(ip[1] >> 2);
        v->ecn      = (uint8_t)(ip[1] & 0x03);
        v->total_len = wqe_be16(ip + 2);
        v->ip_id    = wqe_be16(ip + 4);
        frag_field  = wqe_be16(ip + 6);
        v->ip_flags_frag = frag_field;
        v->ttl      = ip[8];
        v->proto    = ip[9];

        v->src_ip   = wqe_be32(ip + 12);
        v->dst_ip   = wqe_be32(ip + 16);

        /* fragment flags */
        v->frag_flags = (uint8_t)((frag_field >> 13) & 0x07);
        v->frag_offset = (uint16_t)(frag_field & WQE_IP_OFFSET_MASK);
        v->frag_class = WqeClassifyFragment(frag_field);

        v->l3_len = ihl_bytes;

        /* clamp total_len to buffer size (defensive) */
        if (v->total_len == 0 || v->total_len > len - v->l3_off) {
            v->total_len = (uint16_t)(len - v->l3_off);
            v->parse_flags |= WQE_PARSE_F_TRUNCATED;
        }

        v->l4_off = v->l3_off + ihl_bytes;
        v->l4_len = 0;
    }

    return WQE_OK;
}

static WQE_STATUS parse_ipv6(const uint8_t *pkt, uint32_t len,
                              WQE_PACKET_VIEW *v)
{
    const uint8_t *ip;
    uint8_t nh;
    uint32_t off;

    if (!pkt_bounds_ok(v->l3_off, WQE_IPV6_HDR_MIN, len))
        return WQE_ERR_TRUNCATED;

    ip = pkt + v->l3_off;
    if ((ip[0] >> 4) != 6) return WQE_ERR_PROTO;

    v->version = 6;
    v->ihl = WQE_IPV6_HDR_MIN;
    v->l3_len = WQE_IPV6_HDR_MIN;

    /* Traffic class (4 bits ver + 4 bits TC upper) + next 4 bits TC lower */
    v->tos = (uint8_t)(((ip[0] & 0x0F) << 4) | (ip[1] >> 4));
    v->dscp = (uint8_t)(v->tos >> 2);
    v->ecn  = (uint8_t)(v->tos & 0x03);

    v->flow_label = ((uint32_t)(ip[1] & 0x0F) << 16) |
                    ((uint32_t)ip[2] << 8) | ip[3];

    v->total_len = (uint16_t)wqe_be16(ip + 4);
    if (v->total_len == 0 || v->total_len > len - v->l3_off) {
        v->total_len = (uint16_t)(len - v->l3_off);
        v->parse_flags |= WQE_PARSE_F_TRUNCATED;
    }

    v->ttl = ip[7];         /* hop limit */
    v->proto = ip[6];       /* next header */
    v->next_hdr = ip[6];

    memcpy(v->src_ip6, ip + 8,  16);
    memcpy(v->dst_ip6, ip + 24, 16);

    /* For flow hashing, fold IPv6 into the 32-bit slots */
    v->src_ip = wqe_be32(ip + 8);
    v->dst_ip = wqe_be32(ip + 24);

    /* Skip extension headers naively up to a small depth. */
    off = v->l3_off + WQE_IPV6_HDR_MIN;
    nh = ip[6];

    for (int depth = 0; depth < 4; depth++) {
        if (nh == WQE_IPPROTO_HOPOPT ||
            nh == WQE_IPPROTO_ROUTING ||
            nh == WQE_IPPROTO_DSTOPTS) {
            if (!pkt_bounds_ok(off, 8, len)) return WQE_ERR_TRUNCATED;
            uint8_t  next = pkt[off];
            uint32_t hlen = ((uint32_t)pkt[off + 1] + 1u) * 8u;
            if (!pkt_bounds_ok(off, hlen, len)) return WQE_ERR_TRUNCATED;
            off += hlen;
            nh = next;
            continue;
        }
        if (nh == WQE_IPPROTO_FRAGMENT) {
            if (!pkt_bounds_ok(off, 8, len)) return WQE_ERR_TRUNCATED;
            uint16_t fo = wqe_be16(pkt + off + 2);
            v->frag_offset = (uint16_t)((fo >> 3) & 0x1FFF);
            v->frag_flags = (uint8_t)((fo >> 1) & 0x01);   /* M bit */
            if (v->frag_offset == 0 && (fo & 0x0001)) {
                v->frag_class = WQE_FRAG_FIRST;
            } else if (v->frag_offset != 0 && (fo & 0x0001)) {
                v->frag_class = WQE_FRAG_MIDDLE;
            } else {
                v->frag_class = WQE_FRAG_LAST;
            }
            v->parse_flags |= WQE_PARSE_F_IS_FRAG;
            nh = pkt[off];
            off += 8;
            continue;
        }
        break;
    }

    v->next_hdr = nh;
    v->proto = nh;
    v->l4_off = off;

    return WQE_OK;
}

WQE_STATUS WqeParseL3(const uint8_t *pkt, uint32_t len,
                       WQE_PACKET_VIEW *v)
{
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (v->l3_off >= len) return WQE_ERR_TRUNCATED;

    {
        uint8_t v0 = pkt[v->l3_off];
        uint8_t ipver = (uint8_t)(v0 >> 4);

        if (ipver == 4) {
            v->parse_flags |= WQE_PARSE_F_IPV4;
            return parse_ipv4(pkt, len, v);
        } else if (ipver == 6) {
            v->parse_flags |= WQE_PARSE_F_IPV6;
            return parse_ipv6(pkt, len, v);
        }
    }
    return WQE_ERR_PROTO;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — TCP options
 * ═══════════════════════════════════════════════════════════════════════ */

const uint8_t *WqeTcpFindOption(const uint8_t *tcp_hdr, uint32_t tcp_len,
                                 uint8_t kind, uint8_t *out_len)
{
    uint32_t i;

    if (!tcp_hdr || tcp_len < 20) return NULL;

    /* header length in bytes */
    {
        uint32_t hlen = ((uint32_t)(tcp_hdr[12] >> 4)) * 4u;
        if (hlen < 20 || hlen > tcp_len) return NULL;

        i = 20;
        while (i < hlen) {
            uint8_t k = tcp_hdr[i];
            if (k == WQE_TCPOPT_END) break;
            if (k == WQE_TCPOPT_NOP) { i++; continue; }
            if (i + 1 >= hlen) break;
            {
                uint8_t l = tcp_hdr[i + 1];
                if (l < 2 || i + l > hlen) break;
                if (k == kind) {
                    if (out_len) *out_len = (uint8_t)(l - 2);
                    return tcp_hdr + i + 2;
                }
                i += l;
            }
        }
    }
    return NULL;
}

WQE_STATUS WqeParseTcpOptions(const uint8_t *tcp_hdr, uint32_t tcp_len,
                                uint16_t *out_mss,
                                uint8_t  *out_has_ts,
                                uint32_t *out_ts_val,
                                uint32_t *out_ts_echo,
                                uint8_t  *out_has_sack,
                                uint8_t  *out_has_wscale,
                                uint8_t  *out_wscale,
                                uint16_t *out_ts_off)
{
    uint32_t hlen, i;

    if (!tcp_hdr || tcp_len < 20) return WQE_ERR_PARAM;

    if (out_mss) *out_mss = 0;
    if (out_has_ts) *out_has_ts = 0;
    if (out_ts_val) *out_ts_val = 0;
    if (out_ts_echo) *out_ts_echo = 0;
    if (out_has_sack) *out_has_sack = 0;
    if (out_has_wscale) *out_has_wscale = 0;
    if (out_wscale) *out_wscale = 0;
    if (out_ts_off) *out_ts_off = 0;

    hlen = ((uint32_t)(tcp_hdr[12] >> 4)) * 4u;
    if (hlen < 20 || hlen > tcp_len) return WQE_ERR_TRUNCATED;

    i = 20;
    while (i < hlen) {
        uint8_t kind = tcp_hdr[i];
        if (kind == WQE_TCPOPT_END) break;
        if (kind == WQE_TCPOPT_NOP) { i++; continue; }
        if (i + 1 >= hlen) break;

        uint8_t olen = tcp_hdr[i + 1];
        if (olen < 2 || i + olen > hlen) break;

        switch (kind) {
        case WQE_TCPOPT_MSS:
            if (olen == 4 && out_mss) {
                *out_mss = wqe_be16(tcp_hdr + i + 2);
            }
            break;

        case WQE_TCPOPT_WS:
            if (olen == 3 && out_has_wscale && out_wscale) {
                *out_has_wscale = 1;
                *out_wscale = tcp_hdr[i + 2];
            }
            break;

        case WQE_TCPOPT_SACK_PERM:
            if (out_has_sack) *out_has_sack = 1;
            break;

        case WQE_TCPOPT_TS:
            if (olen == 10) {
                if (out_has_ts) *out_has_ts = 1;
                if (out_ts_val)  *out_ts_val  = wqe_be32(tcp_hdr + i + 2);
                if (out_ts_echo) *out_ts_echo = wqe_be32(tcp_hdr + i + 6);
                if (out_ts_off)  *out_ts_off  = (uint16_t)(i + 2);
            }
            break;

        case WQE_TCPOPT_SACK:
            if (out_has_sack) *out_has_sack = 1;
            break;

        case WQE_TCPOPT_FASTOPEN:
            break;

        default:
            break;
        }
        i += olen;
    }

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — L4 parser (TCP/UDP/ICMP)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeParseL4(const uint8_t *pkt, uint32_t len,
                       WQE_PACKET_VIEW *v)
{
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (v->l4_off >= len) return WQE_ERR_TRUNCATED;

    if (v->frag_class == WQE_FRAG_MIDDLE || v->frag_class == WQE_FRAG_LAST) {
        /* no L4 header in these fragments */
        v->payload_off = v->l4_off;
        v->payload_len = (v->total_len > (v->l4_off - v->l3_off))
                       ? (v->total_len - (v->l4_off - v->l3_off))
                       : 0;
        return WQE_OK;
    }

    switch (v->proto) {
    case WQE_IPPROTO_TCP: {
        if (!pkt_bounds_ok(v->l4_off, WQE_TCP_HDR_MIN, len))
            return WQE_ERR_TRUNCATED;

        const uint8_t *tcp = pkt + v->l4_off;
        uint8_t tlen = (uint8_t)((tcp[12] >> 4) * 4);
        if (tlen < 20) return WQE_ERR_PROTO;
        if (!pkt_bounds_ok(v->l4_off, tlen, len)) return WQE_ERR_TRUNCATED;

        v->src_port  = wqe_be16(tcp + 0);
        v->dst_port  = wqe_be16(tcp + 2);
        v->seq       = wqe_be32(tcp + 4);
        v->ack       = wqe_be32(tcp + 8);
        v->tcp_flags = tcp[13];
        v->tcp_win   = wqe_be16(tcp + 14);
        v->tcp_csum  = wqe_be16(tcp + 16);
        v->tcp_urg   = wqe_be16(tcp + 18);
        v->tcp_hlen  = tlen;
        v->tcp_csum_off = (uint16_t)(v->l4_off + 16);
        v->tcp_flags_off = (uint16_t)(v->l4_off + 13);
        v->l4_len    = tlen;

        /* Parse TCP options */
        v->mss = 0;
        v->has_ts = 0;
        v->has_sack = 0;
        v->has_wscale = 0;
        v->has_fastopen = 0;
        v->ts_val = 0;
        v->ts_echo = 0;
        v->wscale = 0;
        v->ts_off = 0;

        if (tlen > 20) {
            WqeParseTcpOptions(tcp, tlen,
                                &v->mss,
                                &v->has_ts, &v->ts_val, &v->ts_echo,
                                &v->has_sack,
                                &v->has_wscale, &v->wscale,
                                &v->ts_off);
        }

        v->payload_off = v->l4_off + tlen;
        if (v->total_len > (v->payload_off - v->l3_off)) {
            v->payload_len = v->total_len - (v->payload_off - v->l3_off);
        } else {
            v->payload_len = 0;
        }
        if (v->payload_len > 0) v->parse_flags |= WQE_PARSE_F_HAS_PAYLOAD;
        v->parse_flags |= WQE_PARSE_F_TCP;
        break;
    }

    case WQE_IPPROTO_UDP: {
        if (!pkt_bounds_ok(v->l4_off, WQE_UDP_HDR_LEN, len))
            return WQE_ERR_TRUNCATED;

        const uint8_t *udp = pkt + v->l4_off;
        v->src_port = wqe_be16(udp + 0);
        v->dst_port = wqe_be16(udp + 2);
        v->udp_len  = wqe_be16(udp + 4);
        v->udp_csum = wqe_be16(udp + 6);
        v->l4_len   = WQE_UDP_HDR_LEN;

        v->payload_off = v->l4_off + WQE_UDP_HDR_LEN;
        if (v->udp_len > WQE_UDP_HDR_LEN) {
            uint32_t pl = v->udp_len - WQE_UDP_HDR_LEN;
            uint32_t avail = (v->total_len > (v->payload_off - v->l3_off))
                           ? v->total_len - (v->payload_off - v->l3_off)
                           : 0;
            v->payload_len = (pl < avail) ? pl : avail;
        } else {
            v->payload_len = 0;
        }
        if (v->payload_len > 0) v->parse_flags |= WQE_PARSE_F_HAS_PAYLOAD;
        v->parse_flags |= WQE_PARSE_F_UDP;
        break;
    }

    case WQE_IPPROTO_ICMP: {
        if (!pkt_bounds_ok(v->l4_off, WQE_ICMP_HDR_MIN, len))
            return WQE_ERR_TRUNCATED;
        const uint8_t *icmp = pkt + v->l4_off;
        v->icmp_type = icmp[0];
        v->icmp_code = icmp[1];
        v->l4_len = WQE_ICMP_HDR_MIN;
        v->payload_off = v->l4_off + WQE_ICMP_HDR_MIN;
        if (v->total_len > (v->payload_off - v->l3_off)) {
            v->payload_len = v->total_len - (v->payload_off - v->l3_off);
        } else {
            v->payload_len = 0;
        }
        v->parse_flags |= WQE_PARSE_F_ICMP;
        break;
    }

    case WQE_IPPROTO_ICMPV6: {
        if (!pkt_bounds_ok(v->l4_off, WQE_ICMPV6_HDR_MIN, len))
            return WQE_ERR_TRUNCATED;
        v->l4_len = WQE_ICMPV6_HDR_MIN;
        v->payload_off = v->l4_off + WQE_ICMPV6_HDR_MIN;
        if (v->total_len > (v->payload_off - v->l3_off)) {
            v->payload_len = v->total_len - (v->payload_off - v->l3_off);
        } else {
            v->payload_len = 0;
        }
        v->parse_flags |= WQE_PARSE_F_ICMPV6;
        break;
    }

    case WQE_IPPROTO_SCTP:
        if (!pkt_bounds_ok(v->l4_off, 12, len)) return WQE_ERR_TRUNCATED;
        v->src_port = wqe_be16(pkt + v->l4_off + 0);
        v->dst_port = wqe_be16(pkt + v->l4_off + 2);
        v->l4_len = 12;
        v->payload_off = v->l4_off + 12;
        v->payload_len = (v->total_len > (v->payload_off - v->l3_off))
                       ? (v->total_len - (v->payload_off - v->l3_off)) : 0;
        v->parse_flags |= WQE_PARSE_F_SCTP;
        break;

    case WQE_IPPROTO_GRE:
        if (!pkt_bounds_ok(v->l4_off, 4, len)) return WQE_ERR_TRUNCATED;
        v->l4_len = 4;
        v->payload_off = v->l4_off + 4;
        v->payload_len = (v->total_len > (v->payload_off - v->l3_off))
                       ? (v->total_len - (v->payload_off - v->l3_off)) : 0;
        v->parse_flags |= WQE_PARSE_F_GRE;
        break;

    case WQE_IPPROTO_ESP:
        v->l4_len = 0;
        v->payload_off = v->l4_off;
        v->payload_len = (v->total_len > (v->l4_off - v->l3_off))
                       ? (v->total_len - (v->l4_off - v->l3_off)) : 0;
        v->parse_flags |= WQE_PARSE_F_ESP;
        break;

    default:
        v->l4_len = 0;
        v->payload_off = v->l4_off;
        v->payload_len = (v->total_len > (v->l4_off - v->l3_off))
                       ? (v->total_len - (v->l4_off - v->l3_off)) : 0;
        break;
    }

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Main entry points
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeParse(const uint8_t *pkt, uint32_t len,
                     const WQE_PARSE_OPTS *opts,
                     WQE_PARSED *out)
{
    WQE_STATUS s;
    WQE_PARSE_OPTS def;
    const WQE_PARSE_OPTS *o;

    if (!pkt || !out || len < WQE_MIN_PKT_SIZE)
        return WQE_ERR_PARAM;

    def.has_ethernet   = 0;
    def.skip_vlan      = 1;
    def.strict         = 0;
    def.parse_tcp_opts = 1;
    def.parse_tcp_ts   = 1;
    def.allow_truncated = 1;

    o = opts ? opts : &def;

    memset(out, 0, sizeof(*out));

    /* ─── L2 ─── */
    if (o->has_ethernet) {
        s = WqeParseL2(pkt, len, &out->view);
        if (s != WQE_OK && o->strict) return s;
        if (s != WQE_OK) {
            /* fallback: treat as raw IP */
            out->view.l2_off = 0;
            out->view.l3_off = 0;
            out->view.has_eth = 0;
        }
    } else {
        out->view.l2_off = 0;
        out->view.l3_off = 0;
        out->view.has_eth = 0;
    }

    /* ─── L3 ─── */
    s = WqeParseL3(pkt, len, &out->view);
    if (s != WQE_OK) return s;

    /* ─── L4 ─── */
    s = WqeParseL4(pkt, len, &out->view);
    if (s != WQE_OK && o->strict) return s;

    /* ─── Populate tuple ─── */
    out->tuple.src_ip   = out->view.src_ip;
    out->tuple.dst_ip   = out->view.dst_ip;
    out->tuple.src_port = out->view.src_port;
    out->tuple.dst_port = out->view.dst_port;
    out->tuple.proto    = out->view.proto;
    out->tuple.direction = 0;

    /* ─── Convenience flags ─── */
    out->is_tcp  = (out->view.proto == WQE_IPPROTO_TCP)  ? 1 : 0;
    out->is_udp  = (out->view.proto == WQE_IPPROTO_UDP)  ? 1 : 0;
    out->is_icmp = (out->view.proto == WQE_IPPROTO_ICMP ||
                    out->view.proto == WQE_IPPROTO_ICMPV6) ? 1 : 0;
    out->is_ipv4 = (out->view.version == 4) ? 1 : 0;
    out->is_ipv6 = (out->view.version == 6) ? 1 : 0;
    out->is_fragment = (out->view.frag_class == WQE_FRAG_FIRST ||
                        out->view.frag_class == WQE_FRAG_MIDDLE ||
                        out->view.frag_class == WQE_FRAG_LAST) ? 1 : 0;
    out->is_first_frag = (out->view.frag_class == WQE_FRAG_FIRST) ? 1 : 0;
    out->is_last_frag  = (out->view.frag_class == WQE_FRAG_LAST ||
                          out->view.frag_class == WQE_FRAG_SINGLE) ? 1 : 0;
    out->has_payload = (out->view.payload_len > 0) ? 1 : 0;
    out->truncated = (out->view.parse_flags & WQE_PARSE_F_TRUNCATED) ? 1 : 0;

    return WQE_OK;
}

WQE_STATUS WqeParseFast(const uint8_t *pkt, uint32_t len,
                         WQE_PARSED *out)
{
    WQE_PARSE_OPTS o;
    o.has_ethernet   = 0;
    o.skip_vlan      = 0;
    o.strict         = 0;
    o.parse_tcp_opts = 0;
    o.parse_tcp_ts   = 0;
    o.allow_truncated = 1;
    return WqeParse(pkt, len, &o, out);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Fragments
 * ═══════════════════════════════════════════════════════════════════════ */

uint8_t WqeClassifyFragment(uint16_t ip_flags_frag) {
    uint16_t off = (uint16_t)(ip_flags_frag & WQE_IP_OFFSET_MASK);
    uint16_t mf  = (uint16_t)((ip_flags_frag & WQE_IP_FLAG_MF) ? 1 : 0);

    if (off == 0 && !mf) return WQE_FRAG_SINGLE;
    if (off == 0 && mf)  return WQE_FRAG_FIRST;
    if (off != 0 && mf)  return WQE_FRAG_MIDDLE;
    return WQE_FRAG_LAST;
}

int WqeSameDatagram(uint32_t src, uint32_t dst, uint16_t ip_id,
                     uint8_t proto)
{
    (VOID)src; (VOID)dst; (VOID)ip_id; (VOID)proto;
    return 1;   /* caller's flow table does the real work */
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Checksum recomputation
 * ═══════════════════════════════════════════════════════════════════════ */

uint16_t WqeComputeIpCsum(const uint8_t *ip_hdr, uint32_t ip_len) {
    if (!ip_hdr || ip_len < WQE_IPV4_HDR_MIN) return 0;
    /* zero checksum field first */
    uint32_t sum = 0;
    uint32_t i;
    for (i = 0; i + 1 < ip_len; i += 2) {
        if (i == 10) continue;   /* skip checksum field */
        sum += ((uint32_t)ip_hdr[i] << 8) | ip_hdr[i + 1];
    }
    if (i < ip_len) sum += ((uint32_t)ip_hdr[i] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum);
}

uint16_t WqeComputeL4Csum(const uint8_t *l4_hdr, uint32_t l4_len,
                            uint32_t src_ip, uint32_t dst_ip,
                            uint8_t proto)
{
    uint32_t sum;
    uint32_t i;

    if (!l4_hdr || l4_len == 0) return 0;

    /* pseudo-header */
    sum  = (src_ip >> 16) & 0xFFFF;
    sum += src_ip & 0xFFFF;
    sum += (dst_ip >> 16) & 0xFFFF;
    sum += dst_ip & 0xFFFF;
    sum += (uint32_t)proto;
    sum += l4_len & 0xFFFF;

    /* payload + header (skip checksum field for TCP/UDP) */
    for (i = 0; i + 1 < l4_len; i += 2) {
        if ((proto == WQE_IPPROTO_TCP && i == 16) ||
            (proto == WQE_IPPROTO_UDP && i == 6)) {
            continue;
        }
        sum += ((uint32_t)l4_hdr[i] << 8) | l4_hdr[i + 1];
    }
    if (i < l4_len) sum += ((uint32_t)l4_hdr[i] << 8);

    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum);
}

WQE_STATUS WqeRecomputeIpCsum(uint8_t *pkt, uint32_t len,
                                WQE_PACKET_VIEW *v)
{
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (v->version != 4) return WQE_OK;   /* IPv6 has no header checksum */
    if (!pkt_bounds_ok(v->l3_off, v->l3_len, len)) return WQE_ERR_TRUNCATED;

    pkt[v->l3_off + 10] = 0;
    pkt[v->l3_off + 11] = 0;
    {
        uint16_t cs = WqeComputeIpCsum(pkt + v->l3_off, v->l3_len);
        wqe_wbe16(pkt + v->l3_off + 10, cs);
    }
    return WQE_OK;
}

WQE_STATUS WqeRecomputeL4Csum(uint8_t *pkt, uint32_t len,
                                WQE_PACKET_VIEW *v)
{
    if (!pkt || !v) return WQE_ERR_PARAM;

    if (v->proto == WQE_IPPROTO_UDP) {
        if (!pkt_bounds_ok(v->l4_off, 8, len)) return WQE_ERR_TRUNCATED;
        pkt[v->l4_off + 6] = 0;
        pkt[v->l4_off + 7] = 0;
        {
            uint16_t cs = WqeComputeL4Csum(pkt + v->l4_off,
                                             v->udp_len,
                                             v->src_ip, v->dst_ip,
                                             v->proto);
            wqe_wbe16(pkt + v->l4_off + 6, cs);
        }
    } else if (v->proto == WQE_IPPROTO_TCP) {
        if (!pkt_bounds_ok(v->l4_off, 20, len)) return WQE_ERR_TRUNCATED;
        uint32_t tcp_total = (v->total_len > (v->l4_off - v->l3_off))
                           ? v->total_len - (v->l4_off - v->l3_off) : 0;
        if (tcp_total < 20) return WQE_ERR_PROTO;

        pkt[v->l4_off + 16] = 0;
        pkt[v->l4_off + 17] = 0;
        {
            uint16_t cs = WqeComputeL4Csum(pkt + v->l4_off,
                                             tcp_total,
                                             v->src_ip, v->dst_ip,
                                             v->proto);
            wqe_wbe16(pkt + v->l4_off + 16, cs);
        }
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — View refresh
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeRefreshView(const uint8_t *pkt, uint32_t len,
                            WQE_PACKET_VIEW *v)
{
    WQE_PARSE_OPTS o;
    WQE_PARSED tmp;
    WQE_STATUS s;

    if (!pkt || !v) return WQE_ERR_PARAM;

    o.has_ethernet   = v->has_eth;
    o.skip_vlan      = 1;
    o.strict         = 0;
    o.parse_tcp_opts = 1;
    o.parse_tcp_ts   = 1;
    o.allow_truncated = 1;

    s = WqeParse(pkt, len, &o, &tmp);
    if (s != WQE_OK) return s;
    *v = tmp.view;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Modifiers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeModifyTtl(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                         uint8_t new_ttl)
{
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (v->version != 4) {
        /* IPv6: hop limit at offset 7 */
        if (!pkt_bounds_ok(v->l3_off, 8, len)) return WQE_ERR_TRUNCATED;
        pkt[v->l3_off + 7] = new_ttl;
        return WQE_OK;
    }
    if (!pkt_bounds_ok(v->l3_off, v->l3_len, len)) return WQE_ERR_TRUNCATED;
    if (pkt[v->l3_off + 8] == new_ttl) return WQE_OK;

    {
        uint16_t old_cs = wqe_be16(pkt + v->l3_off + 10);
        uint16_t old_v = (uint16_t)(pkt[v->l3_off + 8] << 8);
        uint16_t new_v = (uint16_t)(new_ttl << 8);
        pkt[v->l3_off + 8] = new_ttl;
        {
            uint16_t new_cs = WqeCsumRepl16(old_cs, old_v, new_v);
            wqe_wbe16(pkt + v->l3_off + 10, new_cs);
        }
    }
    v->ttl = new_ttl;
    return WQE_OK;
}

WQE_STATUS WqeModifyTos(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                         uint8_t new_tos)
{
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (!pkt_bounds_ok(v->l3_off, v->l3_len, len)) return WQE_ERR_TRUNCATED;

    if (v->version == 4) {
        uint8_t old_tos = pkt[v->l3_off + 1];
        if (old_tos == new_tos) return WQE_OK;
        pkt[v->l3_off + 1] = new_tos;
        /* TOS change also touches IP checksum */
        WqeRecomputeIpCsum(pkt, len, v);
    } else {
        /* IPv6 traffic class: two nibbles across bytes 0 and 1 */
        pkt[v->l3_off + 0] = (uint8_t)((pkt[v->l3_off + 0] & 0xF0)
                                       | (new_tos >> 4));
        pkt[v->l3_off + 1] = (uint8_t)((pkt[v->l3_off + 1] & 0x0F)
                                       | ((new_tos & 0x0F) << 4));
    }
    v->tos = new_tos;
    v->dscp = (uint8_t)(new_tos >> 2);
    v->ecn  = (uint8_t)(new_tos & 0x03);
    return WQE_OK;
}

WQE_STATUS WqeModifyDscp(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                          uint8_t dscp)
{
    uint8_t new_tos;
    if (!pkt || !v) return WQE_ERR_PARAM;
    new_tos = (uint8_t)((dscp & 0xFC) | (v->ecn & 0x03));
    return WqeModifyTos(pkt, len, v, new_tos);
}

WQE_STATUS WqeModifyEcn(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                         uint8_t ecn)
{
    uint8_t new_tos;
    if (!pkt || !v) return WQE_ERR_PARAM;
    new_tos = (uint8_t)((v->dscp << 2) | (ecn & 0x03));
    return WqeModifyTos(pkt, len, v, new_tos);
}

WQE_STATUS WqeModifyIpId(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                          uint16_t new_id)
{
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (v->version != 4) return WQE_ERR_UNSUPPORTED;
    if (!pkt_bounds_ok(v->l3_off, v->l3_len, len)) return WQE_ERR_TRUNCATED;

    {
        uint16_t old_id = wqe_be16(pkt + v->l3_off + 4);
        if (old_id == new_id) return WQE_OK;
        wqe_wbe16(pkt + v->l3_off + 4, new_id);
        {
            uint16_t old_cs = wqe_be16(pkt + v->l3_off + 10);
            uint16_t new_cs = WqeCsumRepl16(old_cs, old_id, new_id);
            wqe_wbe16(pkt + v->l3_off + 10, new_cs);
        }
    }
    v->ip_id = new_id;
    return WQE_OK;
}

WQE_STATUS WqeModifyTcpWin(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                            uint16_t new_win)
{
    if (!pkt || !v || v->proto != WQE_IPPROTO_TCP) return WQE_ERR_PARAM;
    if (!pkt_bounds_ok(v->l4_off, 20, len)) return WQE_ERR_TRUNCATED;

    {
        uint16_t old_win = wqe_be16(pkt + v->l4_off + 14);
        if (old_win == new_win) return WQE_OK;
        wqe_wbe16(pkt + v->l4_off + 14, new_win);
        {
            uint16_t old_cs = wqe_be16(pkt + v->l4_off + 16);
            uint16_t new_cs = WqeCsumRepl16(old_cs, old_win, new_win);
            wqe_wbe16(pkt + v->l4_off + 16, new_cs);
        }
    }
    v->tcp_win = new_win;
    return WQE_OK;
}

WQE_STATUS WqeModifyTcpFlags(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                              uint8_t set_mask, uint8_t clear_mask)
{
    if (!pkt || !v || v->proto != WQE_IPPROTO_TCP) return WQE_ERR_PARAM;
    if (!pkt_bounds_ok(v->l4_off, 20, len)) return WQE_ERR_TRUNCATED;

    {
        uint8_t old_flags = pkt[v->l4_off + 13];
        uint8_t new_flags = (uint8_t)((old_flags | set_mask) & ~clear_mask);
        if (new_flags == old_flags) return WQE_OK;
        /* The TCP flags live at the high byte of the 16-bit word at
         * offset 12 ([data offset 4 bits][reserved 4 bits][flags 8 bits]).
         * Rather than doing an incremental checksum delta, we just
         * recompute the whole L4 checksum below — cheaper to reason
         * about and the speed difference is negligible here. */
        pkt[v->l4_off + 13] = new_flags;
        WqeRecomputeL4Csum(pkt, len, v);
        v->tcp_flags = new_flags;
    }
    return WQE_OK;
}

WQE_STATUS WqeModifyTcpSeq(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                             uint32_t new_seq)
{
    if (!pkt || !v || v->proto != WQE_IPPROTO_TCP) return WQE_ERR_PARAM;
    if (!pkt_bounds_ok(v->l4_off, 20, len)) return WQE_ERR_TRUNCATED;
    if (v->seq == new_seq) return WQE_OK;

    {
        uint16_t old_cs = wqe_be16(pkt + v->l4_off + 16);
        uint32_t old_v = wqe_be32(pkt + v->l4_off + 4);
        wqe_wbe32(pkt + v->l4_off + 4, new_seq);
        {
            uint16_t new_cs = WqeCsumRepl32(old_cs, old_v, new_seq);
            wqe_wbe16(pkt + v->l4_off + 16, new_cs);
        }
    }
    v->seq = new_seq;
    return WQE_OK;
}

WQE_STATUS WqeModifyTcpAck(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                             uint32_t new_ack)
{
    if (!pkt || !v || v->proto != WQE_IPPROTO_TCP) return WQE_ERR_PARAM;
    if (!pkt_bounds_ok(v->l4_off, 20, len)) return WQE_ERR_TRUNCATED;
    if (v->ack == new_ack) return WQE_OK;

    {
        uint16_t old_cs = wqe_be16(pkt + v->l4_off + 16);
        uint32_t old_v = wqe_be32(pkt + v->l4_off + 8);
        wqe_wbe32(pkt + v->l4_off + 8, new_ack);
        {
            uint16_t new_cs = WqeCsumRepl32(old_cs, old_v, new_ack);
            wqe_wbe16(pkt + v->l4_off + 16, new_cs);
        }
    }
    v->ack = new_ack;
    return WQE_OK;
}

WQE_STATUS WqeModifyTcpTs(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                            uint32_t new_ts_val)
{
    if (!pkt || !v || v->proto != WQE_IPPROTO_TCP) return WQE_ERR_PARAM;
    if (!v->has_ts || v->ts_off == 0) return WQE_ERR_NOTFOUND;
    if (!pkt_bounds_ok(v->ts_off, 4, len)) return WQE_ERR_TRUNCATED;
    if (v->ts_val == new_ts_val) return WQE_OK;

    {
        uint16_t old_cs = wqe_be16(pkt + v->l4_off + 16);
        uint32_t old_v = v->ts_val;
        wqe_wbe32(pkt + v->ts_off, new_ts_val);
        {
            uint16_t new_cs = WqeCsumRepl32(old_cs, old_v, new_ts_val);
            wqe_wbe16(pkt + v->l4_off + 16, new_cs);
        }
    }
    v->ts_val = new_ts_val;
    return WQE_OK;
}

WQE_STATUS WqeClampMss(uint8_t *pkt, uint32_t len, WQE_PACKET_VIEW *v,
                        uint16_t new_mss)
{
    uint8_t  optlen = 0;
    const uint8_t *opt;
    uint32_t hlen;

    if (!pkt || !v || v->proto != WQE_IPPROTO_TCP) return WQE_ERR_PARAM;
    if (new_mss == 0) return WQE_OK;
    if (!(v->tcp_flags & WQE_TCP_SYN)) return WQE_ERR_NOTFOUND;
    if (!pkt_bounds_ok(v->l4_off, 20, len)) return WQE_ERR_TRUNCATED;

    hlen = v->tcp_hlen;
    if (hlen <= 20) return WQE_ERR_NOTFOUND;
    if (!pkt_bounds_ok(v->l4_off, hlen, len)) return WQE_ERR_TRUNCATED;

    opt = WqeTcpFindOption(pkt + v->l4_off, hlen, WQE_TCPOPT_MSS, &optlen);
    if (!opt || optlen != 2) return WQE_ERR_NOTFOUND;

    {
        uint16_t old_mss = wqe_be16(opt);
        if (old_mss <= new_mss) return WQE_OK;
        {
            uint16_t old_cs = wqe_be16(pkt + v->l4_off + 16);
            wqe_wbe16((uint8_t *)opt, new_mss);
            {
                uint16_t new_cs = WqeCsumRepl16(old_cs, old_mss, new_mss);
                wqe_wbe16(pkt + v->l4_off + 16, new_cs);
            }
        }
        v->mss = new_mss;
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Payload helpers
 * ═══════════════════════════════════════════════════════════════════════ */

const uint8_t *WqePayloadPtr(const uint8_t *pkt,
                               const WQE_PACKET_VIEW *v,
                               uint32_t *out_len)
{
    if (!pkt || !v) { if (out_len) *out_len = 0; return NULL; }
    if (v->payload_len == 0 || v->payload_off == 0) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    if (out_len) *out_len = v->payload_len;
    return pkt + v->payload_off;
}

int WqePayloadStartsWith(const uint8_t *payload, uint32_t len,
                          const uint8_t *magic, uint32_t magic_len)
{
    if (!payload || !magic) return 0;
    if (len < magic_len) return 0;
    return memcmp(payload, magic, magic_len) == 0;
}

double WqePayloadEntropy(const uint8_t *pkt, const WQE_PACKET_VIEW *v) {
    if (!pkt || !v) return 0.0;
    if (v->payload_len == 0) return 0.0;
    return WqeEntropy(pkt + v->payload_off, v->payload_len);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Surgery (length-changing)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeTruncateAsFragment(uint8_t *pkt, uint32_t len,
                                   uint32_t keep_l4,
                                   uint32_t *out_len)
{
    uint32_t ihl, new_total, keep_off;
    uint16_t flags_frag;

    if (!pkt || !out_len) return WQE_ERR_PARAM;
    if (len < WQE_IPV4_HDR_MIN) return WQE_ERR_TRUNCATED;

    ihl = (uint32_t)(pkt[0] & 0x0F) * 4u;
    if (ihl < 20 || ihl > len) return WQE_ERR_PROTO;

    /* new total = IP header + keep_l4 */
    new_total = ihl + keep_l4;
    if (new_total > len) new_total = len;
    if (new_total < ihl + 8) keep_l4 = 8;   /* min L4 */
    new_total = ihl + keep_l4;
    if (new_total > len) new_total = len;

    /* set total length */
    wqe_wbe16(pkt + 2, (uint16_t)new_total);

    /* set MF (more fragments) and clear DF, offset=0 */
    flags_frag = wqe_be16(pkt + 6);
    flags_frag &= (uint16_t)~WQE_IP_FLAG_DF;
    flags_frag &= (uint16_t)~WQE_IP_OFFSET_MASK;
    flags_frag |= WQE_IP_FLAG_MF;
    wqe_wbe16(pkt + 6, flags_frag);

    /* recompute IP header checksum */
    pkt[10] = 0; pkt[11] = 0;
    {
        uint32_t sum = 0;
        for (uint32_t k = 0; k + 1 < ihl; k += 2) {
            sum += ((uint32_t)pkt[k] << 8) | pkt[k + 1];
        }
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        wqe_wbe16(pkt + 10, (uint16_t)(~sum));
    }

    /* zero out any L4 checksum (invalidated) */
    keep_off = ihl;
    if (pkt[9] == WQE_IPPROTO_UDP && len >= ihl + 8) {
        pkt[ihl + 6] = 0;
        pkt[ihl + 7] = 0;
        /* set UDP length to match (min 8) */
        if (keep_l4 >= 8) {
            wqe_wbe16(pkt + ihl + 4, (uint16_t)keep_l4);
        }
    } else if (pkt[9] == WQE_IPPROTO_TCP && len >= ihl + 20) {
        /* TCP checksum cannot be valid with truncated header;
           leave as-is (server will drop) */
    }

    (void)keep_off;
    *out_len = new_total;
    return WQE_OK;
}

WQE_STATUS WqeSplitTcpSegment(uint8_t *pkt, uint32_t len,
                                const WQE_PACKET_VIEW *v,
                                uint32_t split_at_payload_off,
                                uint8_t *out_pkt2, uint32_t out_pkt2_cap,
                                uint32_t *out_len1,
                                uint32_t *out_len2)
{
    /*
     * Splits a TCP segment into two:
     *   part1: [IP hdr][TCP hdr][payload 0..split_at)
     *   part2: [IP hdr][TCP hdr][payload split_at..end)
     *
     * part1 is written back in-place (pkt), part2 into out_pkt2.
     */
    uint32_t ihl, tcp_hlen;
    uint32_t hdr_total;
    uint32_t payload_len;
    uint32_t part1_paylen, part2_paylen;
    uint32_t part1_total, part2_total;
    uint8_t  tcp_flags;

    if (!pkt || !v || !out_pkt2 || !out_len1 || !out_len2)
        return WQE_ERR_PARAM;
    if (v->version != 4) return WQE_ERR_UNSUPPORTED;
    if (v->proto != WQE_IPPROTO_TCP) return WQE_ERR_UNSUPPORTED;

    ihl = v->l3_len;
    tcp_hlen = v->tcp_hlen;
    hdr_total = ihl + tcp_hlen;
    if (hdr_total > len) return WQE_ERR_TRUNCATED;
    payload_len = (len > hdr_total) ? len - hdr_total : 0;

    if (split_at_payload_off == 0 || split_at_payload_off >= payload_len)
        return WQE_ERR_PARAM;

    part1_paylen = split_at_payload_off;
    part2_paylen = payload_len - split_at_payload_off;

    part1_total = hdr_total + part1_paylen;
    part2_total = hdr_total + part2_paylen;

    if (part2_total > out_pkt2_cap) return WQE_ERR_OVERFLOW;

    /* ─── Part 2: build in out_pkt2 ─── */
    memcpy(out_pkt2, pkt, hdr_total);
    /* copy payload split_at..end */
    memcpy(out_pkt2 + hdr_total, pkt + hdr_total + split_at_payload_off,
           part2_paylen);

    /* adjust IP total length */
    wqe_wbe16(out_pkt2 + 2, (uint16_t)part2_total);

    /* adjust TCP seq */
    {
        uint32_t seq = wqe_be32(out_pkt2 + ihl + 4);
        wqe_wbe32(out_pkt2 + ihl + 4, seq + part1_paylen);
    }

    /* clear PSH on part2 (safe) but keep ACK etc */
    tcp_flags = out_pkt2[ihl + 13];

    /* recompute IP checksum part2 */
    out_pkt2[10] = 0;
    out_pkt2[11] = 0;
    {
        uint32_t sum = 0;
        for (uint32_t k = 0; k + 1 < ihl; k += 2) {
            sum += ((uint32_t)out_pkt2[k] << 8) | out_pkt2[k + 1];
        }
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        wqe_wbe16(out_pkt2 + 10, (uint16_t)(~sum));
    }

    /* recompute TCP checksum part2 */
    out_pkt2[ihl + 16] = 0;
    out_pkt2[ihl + 17] = 0;
    {
        uint16_t cs = WqeComputeL4Csum(out_pkt2 + ihl,
                                        part2_total - ihl,
                                        wqe_be32(out_pkt2 + 12),
                                        wqe_be32(out_pkt2 + 16),
                                        WQE_IPPROTO_TCP);
        wqe_wbe16(out_pkt2 + ihl + 16, cs);
    }

    /* ─── Part 1: modify in place ─── */
    wqe_wbe16(pkt + 2, (uint16_t)part1_total);

    /* clear PSH on part1 */
    tcp_flags &= (uint8_t)~WQE_TCP_PSH;
    pkt[ihl + 13] = tcp_flags;

    /* recompute IP checksum part1 */
    pkt[10] = 0;
    pkt[11] = 0;
    {
        uint32_t sum = 0;
        for (uint32_t k = 0; k + 1 < ihl; k += 2) {
            sum += ((uint32_t)pkt[k] << 8) | pkt[k + 1];
        }
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        wqe_wbe16(pkt + 10, (uint16_t)(~sum));
    }

    /* recompute TCP checksum part1 */
    pkt[ihl + 16] = 0;
    pkt[ihl + 17] = 0;
    {
        uint16_t cs = WqeComputeL4Csum(pkt + ihl,
                                        part1_total - ihl,
                                        wqe_be32(pkt + 12),
                                        wqe_be32(pkt + 16),
                                        WQE_IPPROTO_TCP);
        wqe_wbe16(pkt + ihl + 16, cs);
    }

    *out_len1 = part1_total;
    *out_len2 = part2_total;
    return WQE_OK;
}

WQE_STATUS WqeOverwriteRange(uint8_t *pkt, uint32_t len,
                               uint32_t dst_off,
                               const uint8_t *src, uint32_t src_len)
{
    if (!pkt || !src) return WQE_ERR_PARAM;
    if (!pkt_bounds_ok(dst_off, src_len, len)) return WQE_ERR_TRUNCATED;
    memcpy(pkt + dst_off, src, src_len);
    return WQE_OK;
}

WQE_STATUS WqeCorruptByte(uint8_t *pkt, uint32_t len, uint32_t offset,
                            uint8_t xor_mask)
{
    if (!pkt) return WQE_ERR_PARAM;
    if (offset >= len) return WQE_ERR_TRUNCATED;
    pkt[offset] ^= xor_mask;
    return WQE_OK;
}

WQE_STATUS WqeCorruptPayload(uint8_t *pkt, uint32_t len,
                               const WQE_PACKET_VIEW *v,
                               uint32_t count)
{
    uint32_t i;
    if (!pkt || !v) return WQE_ERR_PARAM;
    if (v->payload_len == 0) return WQE_ERR_NOTFOUND;
    if (count > v->payload_len) count = v->payload_len;

    /* corrupt `count` bytes spread through the payload */
    for (i = 0; i < count; i++) {
        uint32_t off = v->payload_off + (WqeRandRange(v->payload_len - 1));
        uint8_t  mask = (uint8_t)(1u << WqeRandRange(7));
        pkt[off] ^= mask;
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeParserInit(void) {
    InterlockedExchange(&g_parser_initialized, 1);
    return WQE_OK;
}

VOID WqeParserShutdown(void) {
    InterlockedExchange(&g_parser_initialized, 0);
}