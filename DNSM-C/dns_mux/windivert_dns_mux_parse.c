/*
 * windivert_dns_mux_parse.c
 *
 * DnsMux Parser — Implementation.
 *
 * پارس کامل DNS packet + validation + CNAME + EDNS0 + compression check.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "config/windivert_control_center.h"
#include "config/dns_mux/windivert_dns_mux_core.h"
#include "config/dns_mux/windivert_dns_mux_control.h"
#include "config/dns_mux/windivert_dns_mux_parse.h"

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static volatile LONG g_parse_inited = 0;

/* ═══════════════════════════════════════════════════════════
 *  HELPERS
 * ═══════════════════════════════════════════════════════════ */
static __forceinline UINT16 parse_be16(const UINT8 *p)
{
    return ((UINT16)p[0] << 8) | (UINT16)p[1];
}

static __forceinline UINT32 parse_be32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16)
         | ((UINT32)p[2] << 8)  | (UINT32)p[3];
}

static void parse_lower(char *s)
{
    if (!s) return;
    while (*s) {
        if (*s >= 'A' && *s <= 'Z') *s = *s - 'A' + 'a';
        s++;
    }
}

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseInit(VOID)
{
    if (InterlockedCompareExchange(&g_parse_inited, 1, 0) != 0)
        return TRUE;
    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-PARSE init OK\n");
    return TRUE;
}

VOID DnsMuxParseShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_parse_inited, 0, 0))
        return;
    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-PARSE shutdown\n");
}

/* ═══════════════════════════════════════════════════════════
 *  NAME READER — با pointer compression
 * ═══════════════════════════════════════════════════════════ */
UINT DnsMuxParseName(const UINT8 *pkt, UINT pkt_len, UINT off,
                     char *out, UINT out_cap)
{
    if (!pkt || !out || out_cap < 2) return 0;
    if (off >= pkt_len) return 0;

    UINT out_len = 0;
    UINT jumps = 0;
    UINT first_off_after = 0;
    BOOL jumped = FALSE;
    BOOL invalid = FALSE;

    out[0] = '\0';

    while (off < pkt_len) {
        UINT8 len = pkt[off];

        /* ─── End of name ─── */
        if (len == 0) {
            if (!jumped) first_off_after = off + 1;
            if (out_len > 0 && out[out_len - 1] == '.')
                out[out_len - 1] = '\0';
            else
                out[out_len] = '\0';
            return jumped ? first_off_after : (off + 1);
        }

        /* ─── Compression pointer ─── */
        if ((len & 0xC0) == 0xC0) {
            if (off + 1 >= pkt_len) { invalid = TRUE; break; }
            UINT16 ptr = ((UINT16)(len & 0x3F) << 8) | pkt[off + 1];

            if (!jumped) first_off_after = off + 2;
            jumped = TRUE;

            /* ★ جلوگیری از حلقه */
            if (ptr >= off) { invalid = TRUE; break; }   /* pointer باید به عقب اشاره کنه */
            if (ptr >= pkt_len) { invalid = TRUE; break; }

            jumps++;
            if (jumps > DNSMUX_PARSE_MAX_JUMPS) { invalid = TRUE; break; }

            off = ptr;
            continue;
        }

        /* ─── Label ─── */
        if (len > 63) { invalid = TRUE; break; }
        if (off + 1 + len > pkt_len) { invalid = TRUE; break; }
        if (out_len + len + 2 > out_cap) { invalid = TRUE; break; }

        for (UINT i = 0; i < len; i++) {
            char c = (char)pkt[off + 1 + i];
            if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
            out[out_len++] = c;
        }
        out[out_len++] = '.';

        off += 1 + len;
    }

    if (invalid) {
        CAP_ERR(CAP_COMPRESSION_VALIDATION, "invalid name at off=%u\n", off);
        return 0;
    }

    out[out_len] = '\0';
    return jumped ? first_off_after : off;
}

/* ═══════════════════════════════════════════════════════════
 *  QUESTION READER
 * ═══════════════════════════════════════════════════════════ */
UINT DnsMuxParseQuestion(const UINT8 *pkt, UINT pkt_len,
                         char *domain_out, UINT domain_cap,
                         UINT16 *qtype_out, UINT16 *qclass_out)
{
    if (pkt_len < DNSMUX_PARSE_MIN_HDR) return 0;

    UINT off = DnsMuxParseName(pkt, pkt_len, DNSMUX_PARSE_MIN_HDR,
                                domain_out, domain_cap);
    if (off == 0) return 0;
    if (off + 4 > pkt_len) return 0;

    if (qtype_out)  *qtype_out  = parse_be16(pkt + off);
    if (qclass_out) *qclass_out = parse_be16(pkt + off + 2);

    return off + 4;
}

/* ═══════════════════════════════════════════════════════════
 *  FULL QUERY PARSING
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseQuery(const UINT8 *pkt, UINT pkt_len,
                      char *domain_out, UINT domain_cap,
                      UINT16 *qtype_out)
{
    if (!pkt || !domain_out || pkt_len < DNSMUX_PARSE_MIN_HDR)
        return FALSE;

    UINT16 qdcount = parse_be16(pkt + 4);
    if (qdcount == 0) return FALSE;

    UINT off = DnsMuxParseQuestion(pkt, pkt_len,
                                    domain_out, domain_cap,
                                    qtype_out, NULL);
    return off != 0;
}

/* ═══════════════════════════════════════════════════════════
 *  FULL RESPONSE PARSING
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseResponse(const UINT8 *pkt, UINT pkt_len, DNSMUX_PARSED *out)
{
    if (!pkt || !out || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    ZeroMemory(out, sizeof(*out));

    out->QueryId = parse_be16(pkt);
    out->Flags   = parse_be16(pkt + 2);

    UINT16 qdcount = parse_be16(pkt + 4);
    UINT16 ancount = parse_be16(pkt + 6);

    /* ─── چک پاسخ بودن ─── */
    if (!(out->Flags & DNSMUX_FLAG_QR)) return FALSE;

    /* ─── Negative response ─── */
    UINT8 rcode = out->Flags & 0x000F;
    if (rcode == 3 || rcode == 0) {
        if (rcode == 3) {
            out->IsNegative = TRUE;
            CAP_HIT(CAP_NXDOMAIN_HANDLE);
            CAP_LOG(CAP_NXDOMAIN_HANDLE, "NXDOMAIN detected id=0x%04X\n", out->QueryId);
            /* ★ FIX NOTE: NXDOMAIN یعنی "دامنه وجود نداره" — یه پاسخ معتبر از
             *   سروره، نه failure. برای جلوگیری از BAD marking اشتباه،
             *   resolver نباید IsNegative رو به عنوان failure در نظر بگیره.
             *   به‌جاش باید DnsMuxParseIsNxDomainResponse(pkt, pkt_len) یا
             *   DnsMuxParseIsServerFailure(pkt, pkt_len) رو صدا بزنه که در
             *   انتهای این فایل اضافه شدن. این helper‌ها روی raw packet
             *   کار می‌کنن و نیازی به تغییر struct ندارن. */
        }
    }

    /* ─── Skip questions ─── */
    UINT off = DNSMUX_PARSE_MIN_HDR;
    char qname[DNSMUX_DOMAIN_MAX];

    for (UINT q = 0; q < qdcount; q++) {
        UINT16 qtype = 0;

        /* Advance from the current question offset. DnsMuxParseQuestion()
         * intentionally starts at byte 12, so it is only suitable for the
         * first question in a DNS message. */
        off = DnsMuxParseName(pkt, pkt_len, off, qname, sizeof(qname));
        if (off == 0 || off + 4 > pkt_len) return FALSE;

        qtype = parse_be16(pkt + off);
        (void)qtype;
        off += 4; /* QTYPE + QCLASS */

        if (q == 0) {
            strcpy_s(out->Domain, sizeof(out->Domain), qname);
        }
    }

    /* ─── Parse answers ─── */
    for (UINT a = 0; a < ancount; a++) {
        char name[DNSMUX_PARSE_MAX_NAME];
        UINT next = DnsMuxParseName(pkt, pkt_len, off, name, sizeof(name));
        if (next == 0) return FALSE;
        off = next;

        if (off + 10 > pkt_len) return FALSE;

        UINT16 rtype  = parse_be16(pkt + off);
        UINT32 ttl    = parse_be32(pkt + off + 4);
        UINT16 rdlen  = parse_be16(pkt + off + 8);
        off += 10;

        if (off + rdlen > pkt_len) return FALSE;

        /* ─── A record ─── */
        if (rtype == DNSMUX_TYPE_A && rdlen == 4) {
            UINT32 ip = parse_be32(pkt + off);
            if (out->IPv4Count < DNSMUX_MAX_IPS) {
                out->IPv4[out->IPv4Count++] = ip;
            }
            if (ttl > 0 && (out->TTL == 0 || ttl < out->TTL))
                out->TTL = ttl;
        }
        /* ─── CNAME ─── */
        else if (rtype == DNSMUX_TYPE_CNAME) {
            char cname[DNSMUX_PARSE_MAX_CNAME];
            if (DnsMuxParseName(pkt, pkt_len, off, cname, sizeof(cname))) {
                strcpy_s(out->CNAME, sizeof(out->CNAME), cname);
                out->HasCNAME = TRUE;
                CAP_HIT(CAP_CNAME_CHAIN);
                CAP_LOG(CAP_CNAME_CHAIN, "CNAME %s -> %s\n", out->Domain, cname);
            }
        }
        /* ─── AAAA (فعلاً نادیده) ─── */
        else if (rtype == DNSMUX_TYPE_AAAA) {
            /* CAP 61 — policy */
            CAP_HIT(CAP_IPV4_IPV6_POLICY);
        }
        /* ─── EDNS0 ─── */
        else if (rtype == DNSMUX_TYPE_OPT) {
            CAP_HIT(CAP_EDNS0);
        }

        off += rdlen;
    }

    /* ─── NODATA ─── */
    if (!out->IsNegative && out->IPv4Count == 0 && !out->HasCNAME) {
        out->IsNegative = TRUE;
        CAP_HIT(CAP_NEGATIVE_CACHE);
    }

    /* ─── TTL default ─── */
    if (out->TTL == 0) out->TTL = 300;

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  CNAME CHAIN FOLLOWING
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseFollowCNAME(const UINT8 *pkt, UINT pkt_len,
                             DNSMUX_PARSED *out)
{
    if (!CAP_ON(CAP_CNAME_CHAIN)) return TRUE;
    if (!pkt || !out) return FALSE;

    /* Already parsed, just verify chain */
    if (out->HasCNAME && out->IPv4Count > 0) {
        CAP_HIT(CAP_CNAME_CHAIN);
        CAP_LOG(CAP_CNAME_CHAIN,
                "chain resolved: %s -> %s (%u IPs)\n",
                out->Domain, out->CNAME, out->IPv4Count);
        return TRUE;
    }

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  VALIDATION
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseValidate(const UINT8 *pkt, UINT pkt_len)
{
    if (!pkt || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;
    if (pkt_len > DNSMUX_PARSE_MAX_PKT) return FALSE;

    /* ─── QR flag باید پاسخ باشه ─── */
    UINT16 flags = parse_be16(pkt + 2);
    if (!(flags & DNSMUX_FLAG_QR)) return FALSE;

    /* ─── Opcode باید QUERY باشه ─── */
    UINT8 opcode = (flags >> 11) & 0x0F;
    if (opcode != 0) return FALSE;

    return TRUE;
}

BOOL DnsMuxParseValidateMatch(const UINT8 *query, UINT query_len,
                               const UINT8 *response, UINT response_len)
{
    if (!CAP_ON(CAP_RESPONSE_VALIDATION)) return TRUE;
    if (!query || !response) return FALSE;
    if (query_len < DNSMUX_PARSE_MIN_HDR) return FALSE;
    if (response_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    /* ─── چک Query ID ─── */
    UINT16 qid = parse_be16(query);
    UINT16 rid = parse_be16(response);
    if (qid != rid) {
        CAP_ERR(CAP_RESPONSE_VALIDATION,
                "ID mismatch: query=0x%04X response=0x%04X\n", qid, rid);
        return FALSE;
    }

    /* ─── چک question count ─── */
    UINT16 q_qdcount = parse_be16(query + 4);
    UINT16 r_qdcount = parse_be16(response + 4);
    if (q_qdcount != r_qdcount) {
        CAP_ERR(CAP_RESPONSE_VALIDATION, "qdcount mismatch\n");
        return FALSE;
    }

    /* ─── چک question matching ─── */
    char q_domain[DNSMUX_DOMAIN_MAX];
    char r_domain[DNSMUX_DOMAIN_MAX];
    UINT16 q_type = 0, r_type = 0;

    if (!DnsMuxParseQuery(query, query_len, q_domain, sizeof(q_domain), &q_type))
        return FALSE;
    if (!DnsMuxParseQuestion(response, response_len, r_domain, sizeof(r_domain),
                              &r_type, NULL))
        return FALSE;

    if (strcmp(q_domain, r_domain) != 0) {
        CAP_ERR(CAP_RESPONSE_VALIDATION,
                "domain mismatch: query=%s response=%s\n", q_domain, r_domain);
        return FALSE;
    }
    if (q_type != r_type) {
        CAP_ERR(CAP_RESPONSE_VALIDATION, "type mismatch\n");
        return FALSE;
    }

    CAP_HIT(CAP_RESPONSE_VALIDATION);
    return TRUE;
}

BOOL DnsMuxParseValidateCompression(const UINT8 *pkt, UINT pkt_len)
{
    if (!CAP_ON(CAP_COMPRESSION_VALIDATION)) return TRUE;
    if (!pkt || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    UINT16 qdcount = parse_be16(pkt + 4);
    UINT16 ancount = parse_be16(pkt + 6);
    UINT16 nscount = parse_be16(pkt + 8);
    UINT16 arcount = parse_be16(pkt + 10);

    UINT off = DNSMUX_PARSE_MIN_HDR;
    char tmp[DNSMUX_PARSE_MAX_NAME];

    /* Questions */
    for (UINT i = 0; i < qdcount; i++) {
        off = DnsMuxParseName(pkt, pkt_len, off, tmp, sizeof(tmp));
        if (off == 0) { CAP_ERRSTAT(CAP_COMPRESSION_VALIDATION); return FALSE; }
        if (off + 4 > pkt_len) { CAP_ERRSTAT(CAP_COMPRESSION_VALIDATION); return FALSE; }
        off += 4;
    }

    /* Records */
    UINT total_rr = ancount + nscount + arcount;
    for (UINT i = 0; i < total_rr; i++) {
        off = DnsMuxParseName(pkt, pkt_len, off, tmp, sizeof(tmp));
        if (off == 0) { CAP_ERRSTAT(CAP_COMPRESSION_VALIDATION); return FALSE; }
        if (off + 10 > pkt_len) { CAP_ERRSTAT(CAP_COMPRESSION_VALIDATION); return FALSE; }
        UINT16 rdlen = parse_be16(pkt + off + 8);
        off += 10;
        if (off + rdlen > pkt_len) { CAP_ERRSTAT(CAP_COMPRESSION_VALIDATION); return FALSE; }
        off += rdlen;
    }

    CAP_HIT(CAP_COMPRESSION_VALIDATION);
    return TRUE;
}

BOOL DnsMuxParseValidateNegative(const UINT8 *pkt, UINT pkt_len)
{
    if (!CAP_ON(CAP_NEGATIVE_VALIDATION)) return TRUE;
    if (!pkt || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    UINT16 flags = parse_be16(pkt + 2);
    UINT8 rcode = flags & 0x000F;

    /* ─── RCODE باید NXDOMAIN(3) یا NOERROR(0) باشه ─── */
    if (rcode != 3 && rcode != 0) {
        CAP_ERR(CAP_NEGATIVE_VALIDATION, "invalid negative rcode=%u\n", rcode);
        return FALSE;
    }

    /* ─── چک NXDOMAIN با 0 answers ─── */
    UINT16 ancount = parse_be16(pkt + 6);
    if (rcode == 3 && ancount > 0) {
        CAP_ERR(CAP_NEGATIVE_VALIDATION, "NXDOMAIN with ancount=%u\n", ancount);
        return FALSE;
    }

    CAP_HIT(CAP_NEGATIVE_VALIDATION);
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  DETECTION
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseIsFakeIP(UINT32 ip_be)
{
    if (!CAP_ON(CAP_FAKEIP_FILTER)) return FALSE;

    DNSMUX_CONFIG *cfg = DnsMuxCoreGetConfig();
    if (!cfg || !cfg->FakeIPCount) return FALSE;

    for (UINT32 i = 0; i < cfg->FakeIPCount; i++) {
        if (cfg->FakeIPs[i] == ip_be) {
            CAP_HIT(CAP_FAKEIP_FILTER);
            CAP_LOG(CAP_FAKEIP_FILTER, "fake IP detected: %u.%u.%u.%u\n",
                    (ip_be >> 24) & 0xFF, (ip_be >> 16) & 0xFF,
                    (ip_be >> 8) & 0xFF, ip_be & 0xFF);
            return TRUE;
        }
    }
    return FALSE;
}

BOOL DnsMuxParseDetectPoisoning(const DNSMUX_PARSED *parsed)
{
    if (!CAP_ON(CAP_POISONING_DETECTION)) return FALSE;
    if (!parsed) return FALSE;

    /* ─── چک fake IP ─── */
    for (UINT32 i = 0; i < parsed->IPv4Count; i++) {
        if (DnsMuxParseIsFakeIP(parsed->IPv4[i])) {
            CAP_HIT(CAP_POISONING_DETECTION);
            CAP_LOG(CAP_POISONING_DETECTION,
                    "poisoned response for %s (fake IP)\n", parsed->Domain);
            return TRUE;
        }
    }

    /* ─── چک IP های غیرمجاز ─── */
    for (UINT32 i = 0; i < parsed->IPv4Count; i++) {
        UINT32 ip = parsed->IPv4[i];

        /* 0.0.0.0 */
        if (ip == 0) {
            CAP_HIT(CAP_POISONING_DETECTION);
            return TRUE;
        }
        /* 127.x.x.x — loopback */
        if ((ip & 0xFF000000) == 0x7F000000) {
            CAP_HIT(CAP_POISONING_DETECTION);
            return TRUE;
        }
        /* 10.x.x.x — private */
        if ((ip & 0xFF000000) == 0x0A000000) {
            CAP_HIT(CAP_POISONING_DETECTION);
            return TRUE;
        }
        /* 192.168.x.x — private */
        if ((ip & 0xFFFF0000) == 0xC0A80000) {
            CAP_HIT(CAP_POISONING_DETECTION);
            return TRUE;
        }
        /* 172.16-31.x.x — private */
        if ((ip & 0xFFF00000) == 0xAC100000) {
            CAP_HIT(CAP_POISONING_DETECTION);
            return TRUE;
        }
    }

    return FALSE;
}

BOOL DnsMuxParseDomainEq(const char *a, const char *b)
{
    if (!a || !b) return FALSE;
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = ca - 'A' + 'a';
        if (cb >= 'A' && cb <= 'Z') cb = cb - 'A' + 'a';
        if (ca != cb) return FALSE;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

VOID DnsMuxParseDomainLower(char *s)
{
    parse_lower(s);
}

/* ═══════════════════════════════════════════════════════════
 *  EDNS0
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseAddEDNS0(UINT8 *query, UINT *query_len, UINT max_cap,
                         UINT16 udp_size)
{
    if (!CAP_ON(CAP_EDNS0)) return FALSE;
    if (!query || !query_len) return FALSE;
    if (*query_len + 11 > max_cap) return FALSE;

    /* ─── چک: قبلاً EDNS0 داره؟ ─── */
    UINT16 arcount = parse_be16(query + 10);
    if (arcount > 0) return TRUE;   /* فرض: قبلاً داره */

    UINT off = *query_len;

    /* ─── OPT record ─── */
    query[off++] = 0;            /* NAME = root */
    query[off++] = 0;            /* TYPE = OPT (high) */
    query[off++] = 41;           /* TYPE = OPT (low) */
    query[off++] = (UINT8)(udp_size >> 8);   /* CLASS = UDP size */
    query[off++] = (UINT8)(udp_size & 0xFF);
    query[off++] = 0;            /* TTL = extended rcode (0) */
    query[off++] = 0;
    query[off++] = 0;
    query[off++] = 0;            /* flags (0 = no DO) */
    query[off++] = 0;            /* RDLEN = 0 */
    query[off++] = 0;

    /* ─── ARCOUNT++ ─── */
    arcount++;
    query[10] = (UINT8)(arcount >> 8);
    query[11] = (UINT8)(arcount & 0xFF);

    *query_len = off;
    CAP_HIT(CAP_EDNS0);
    return TRUE;
}

BOOL DnsMuxParseHasEDNS0(const UINT8 *pkt, UINT pkt_len, UINT16 *udp_size_out)
{
    if (!pkt || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    UINT16 arcount = parse_be16(pkt + 10);
    if (arcount == 0) return FALSE;

    UINT16 qdcount = parse_be16(pkt + 4);
    UINT16 ancount = parse_be16(pkt + 6);
    UINT16 nscount = parse_be16(pkt + 8);

    /* ─── Skip questions ─── */
    UINT off = DNSMUX_PARSE_MIN_HDR;
    char tmp[DNSMUX_PARSE_MAX_NAME];

    for (UINT i = 0; i < qdcount; i++) {
        off = DnsMuxParseName(pkt, pkt_len, off, tmp, sizeof(tmp));
        if (off == 0) return FALSE;
        if (off + 4 > pkt_len) return FALSE;
        off += 4;
    }

    /* ─── Skip answers + authority ─── */
    UINT total_rr = ancount + nscount;
    for (UINT i = 0; i < total_rr; i++) {
        off = DnsMuxParseName(pkt, pkt_len, off, tmp, sizeof(tmp));
        if (off == 0) return FALSE;
        if (off + 10 > pkt_len) return FALSE;
        UINT16 rdlen = parse_be16(pkt + off + 8);
        off += 10 + rdlen;
        if (off > pkt_len) return FALSE;
    }

    /* ─── Look for OPT in additional ─── */
    for (UINT i = 0; i < arcount; i++) {
        off = DnsMuxParseName(pkt, pkt_len, off, tmp, sizeof(tmp));
        if (off == 0) return FALSE;
        if (off + 10 > pkt_len) return FALSE;

        UINT16 rtype = parse_be16(pkt + off);
        UINT16 rclass = parse_be16(pkt + off + 2);
        UINT16 rdlen = parse_be16(pkt + off + 8);
        off += 10;

        if (rtype == DNSMUX_TYPE_OPT) {
            if (udp_size_out) *udp_size_out = rclass;
            CAP_HIT(CAP_EDNS0);
            return TRUE;
        }
        off += rdlen;
    }

    return FALSE;
}

/* ═══════════════════════════════════════════════════════════
 *  ★ FIX — DnsMuxParseIsNxDomainResponse
 *
 *  Helper برای resolver: تشخیص اینکه آیا یه پاسخ NXDOMAIN هست یا نه.
 *  این تابع روی RAW packet bytes کار می‌کنه و نیازی به تغییر struct
 *  DNSMUX_PARSED نداره.
 *
 *  NXDOMAIN یعنی "دامنه وجود نداره" — یه پاسخ کاملاً معتبر از سرور
 *  DNS و نباید به عنوان نشانه‌ای از خرابی سرور (BAD marking) در نظر
 *  گرفته بشه.
 *
 *  نمونه استفاده در resolver:
 *
 *      if (DnsMuxParseIsNxDomainResponse(response_pkt, response_len)) {
 *          // پاسخ NXDOMAIN — معتبره، سرور رو BAD نکن
 *          // فقط cache کن و برگرد
 *      } else if (DnsMuxParseIsServerFailure(response_pkt, response_len)) {
 *          // failure واقعی (SERVFAIL/REFUSED/NOTIMP) — سرور رو BAD کن
 *          DnsMuxNoteFail(server_ip, port);
 *      } else {
 *          // پاسخ موفق یا NODATA — سرور رو BAD نکن
 *          DnsMuxNoteSuccess(server_ip, port);
 *      }
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseIsNxDomainResponse(const UINT8 *pkt, UINT pkt_len)
{
    if (!pkt || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    /* چک پاسخ بودن (QR=1) */
    UINT16 flags = parse_be16(pkt + 2);
    if (!(flags & DNSMUX_FLAG_QR)) return FALSE;

    /* rcode == 3 یعنی NXDOMAIN */
    UINT8 rcode = (UINT8)(flags & 0x000F);
    return (rcode == 3);
}

/* ═══════════════════════════════════════════════════════════
 *  ★ FIX — DnsMuxParseIsServerFailure
 *
 *  Helper متمایز کننده‌ی failure واقعی از پاسخ‌های معتبر.
 *  این تابع ONLY برای پاسخ‌های واقعاً problematic برمی‌گرده:
 *    - SERVFAIL (rcode=2)
 *    - NOTIMP   (rcode=4)
 *    - REFUSED  (rcode=5)
 *
 *  و برای پاسخ‌های زیر FALSE برمی‌گرده:
 *    - NOERROR  (rcode=0) — موفق یا NODATA
 *    - NXDOMAIN (rcode=3) — دامنه وجود نداره، پاسخ معتبره
 *    - FORMERR  (rcode=1) — اغلب از کلاینت میاد نه سرور
 *
 *  resolver باید این تابع رو به جای چک IsNegative برای تصمیم
 *  BAD marking صدا بزنه. این تابع روی raw packet کار می‌کنه و
 *  نیازی به تغییر struct نداره.
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseIsServerFailure(const UINT8 *pkt, UINT pkt_len)
{
    if (!pkt || pkt_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    UINT16 flags = parse_be16(pkt + 2);
    if (!(flags & DNSMUX_FLAG_QR)) return FALSE;

    UINT8 rcode = (UINT8)(flags & 0x000F);
    /* SERVFAIL=2، NOTIMP=4، REFUSED=5 */
    return (rcode == 2 || rcode == 4 || rcode == 5);
}