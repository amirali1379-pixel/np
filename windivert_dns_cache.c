/*
 * windivert_dns_cache.c
 *
 * DNS Cache Entry Point — بدون cache داخلی.
 *
 * این فایل فقط نقش "پل" بین relay و DnsMux رو داره:
 *   - پاسخ سریع از DnsMuxCache
 *   - ساخت DNS response packet
 *   - proxy به DnsMuxResolveDomain در صورت cache miss
 *
 * ★ Cache واقعی توی dns_mux/windivert_dns_mux_cache.c هست.
 * ★ Resolver واقعی توی dns_mux/windivert_dns_mux_resolver.c هست.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_dns_cache.h"
#include "DNSM-C/dns_mux/windivert_dns_mux_core.h"
#include "DNSM-C/dns_mux/windivert_dns_mux_cache.h"
#include "DNSM-C/dns_mux/windivert_dns_mux_parse.h"
#include "DNSM-C/windivert_control_center.h"


/* ═══════════════════════════════════════════════════════════
 *  LIMITS (محلی)
 * ═══════════════════════════════════════════════════════════ */
#define DNS_DOMAIN_MAX      256
#define DNS_IPS_MAX         8


/* ═══════════════════════════════════════════════════════════
 *  GLOBALS — فقط وضعیت "پل"، بدون cache
 * ═══════════════════════════════════════════════════════════ */
static struct {
    BOOL                 inited;
    WINDIVERT_DNS_CONFIG cfg;
} g_dns;

static volatile LONG g_dns_next_id = 0;


/* ═══════════════════════════════════════════════════════════
 *  HELPERS
 * ═══════════════════════════════════════════════════════════ */
static __forceinline UINT32 dns_be32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16)
         | ((UINT32)p[2] << 8)  | (UINT32)p[3];
}

/* ═══════════════════════════════════════════════════════════
 *  BUILD REPLY — از IPهای cache/resolver
 * ═══════════════════════════════════════════════════════════ */
static BOOL dns_build_reply(const UINT8 *query_pkt, UINT query_len,
                             const UINT32 *ips, UINT32 ip_count, UINT32 ttl,
                             UINT8 *out_pkt, UINT out_cap, UINT *out_len)
{
    if (query_len < 20 + 8 + 12) return FALSE;
    if (out_cap < query_len + 256) return FALSE;

    UINT ihl = (query_pkt[0] & 0x0F) * 4;
    if (ihl < 20) return FALSE;
    if (query_len < ihl + 8 + 12) return FALSE;

    UINT l4_off = ihl;
    UINT dns_off = l4_off + 8;
    UINT dns_len = query_len - dns_off;
    if (dns_len < 12) return FALSE;

    CopyMemory(out_pkt, query_pkt, query_len);

    /* Reverse IPv4 endpoints as well as UDP ports for the synthesized reply. */
    {
        UINT8 address[4];
        CopyMemory(address, out_pkt + 12, sizeof(address));
        CopyMemory(out_pkt + 12, out_pkt + 16, sizeof(address));
        CopyMemory(out_pkt + 16, address, sizeof(address));
    }

    /* ─── TTL ─── */
    if (ihl >= 9) {
        UINT8 ttl_val = out_pkt[8];
        if (ttl_val < 64) ttl_val = 64;
        out_pkt[8] = ttl_val;
    }

    /* ─── IP ID ─── */
    {
        UINT16 new_id = (UINT16)InterlockedIncrement(&g_dns_next_id);
        out_pkt[4] = (UINT8)(new_id >> 8);
        out_pkt[5] = (UINT8)new_id;
    }

    /* ─── swap src/dst port ─── */
    UINT16 src_port = ((UINT16)query_pkt[l4_off] << 8) | query_pkt[l4_off + 1];
    UINT16 dst_port = ((UINT16)query_pkt[l4_off + 2] << 8) | query_pkt[l4_off + 3];

    out_pkt[l4_off]     = (UINT8)(dst_port >> 8);
    out_pkt[l4_off + 1] = (UINT8)dst_port;
    out_pkt[l4_off + 2] = (UINT8)(src_port >> 8);
    out_pkt[l4_off + 3] = (UINT8)src_port;

    /* ─── DNS header ─── */
    UINT8 *dns = out_pkt + dns_off;
    dns[2] = 0x81;                                  /* QR=1, RD=1, RA=1 */
    dns[3] = 0x80;
    dns[6] = (UINT8)(ip_count >> 8);
    dns[7] = (UINT8)ip_count;
    dns[8] = dns[9] = 0;
    dns[10] = dns[11] = 0;

    /* ─── پیدا کردن انتهای سوال ─── */
    char q_tmp[DNS_DOMAIN_MAX];
    UINT q_after = DnsMuxParseQuestion(query_pkt + dns_off, dns_len,
                                        q_tmp, sizeof(q_tmp), NULL, NULL);
    if (q_after == 0) return FALSE;

    UINT off = dns_off + q_after;

    /* ─── نوشتن A records ─── */
    for (UINT32 k = 0; k < ip_count; k++) {
        if (off + 16 > out_cap) return FALSE;

        out_pkt[off++] = 0xC0;
        out_pkt[off++] = 0x0C;             /* pointer به QNAME */
        out_pkt[off++] = 0; out_pkt[off++] = 1;    /* TYPE=A */
        out_pkt[off++] = 0; out_pkt[off++] = 1;    /* CLASS=IN */
        out_pkt[off++] = (UINT8)(ttl >> 24);
        out_pkt[off++] = (UINT8)(ttl >> 16);
        out_pkt[off++] = (UINT8)(ttl >> 8);
        out_pkt[off++] = (UINT8)ttl;
        out_pkt[off++] = 0; out_pkt[off++] = 4;    /* RDLEN=4 */

        UINT32 ip = ips[k];
        out_pkt[off++] = (UINT8)(ip >> 24);
        out_pkt[off++] = (UINT8)(ip >> 16);
        out_pkt[off++] = (UINT8)(ip >> 8);
        out_pkt[off++] = (UINT8)ip;
    }

    /* ─── UDP length ─── */
    UINT udp_len = off - l4_off;
    out_pkt[l4_off + 4] = (UINT8)(udp_len >> 8);
    out_pkt[l4_off + 5] = (UINT8)udp_len;
    out_pkt[l4_off + 6] = 0;
    out_pkt[l4_off + 7] = 0;

    /* ─── IP total length ─── */
    out_pkt[2] = (UINT8)(off >> 8);
    out_pkt[3] = (UINT8)off;

    /* ─── IP checksum ─── */
    out_pkt[10] = out_pkt[11] = 0;
    UINT32 sum = 0;
    for (UINT i = 0; i < ihl; i += 2) {
        sum += ((UINT32)out_pkt[i] << 8) | out_pkt[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    UINT16 ip_cs = (UINT16)(~sum);
    out_pkt[10] = (UINT8)(ip_cs >> 8);
    out_pkt[11] = (UINT8)ip_cs;

    /* ─── UDP checksum ─── */
    {
        UINT32 s2 = 0;
        s2 += ((UINT32)out_pkt[12] << 8) | out_pkt[13];
        s2 += ((UINT32)out_pkt[14] << 8) | out_pkt[15];
        s2 += ((UINT32)out_pkt[16] << 8) | out_pkt[17];
        s2 += ((UINT32)out_pkt[18] << 8) | out_pkt[19];
        s2 += 17;               /* protocol UDP */
        s2 += udp_len;
        for (UINT i = l4_off; i < off; i += 2) {
            UINT16 w = ((UINT16)out_pkt[i] << 8)
                     | ((i + 1 < off) ? out_pkt[i + 1] : 0);
            s2 += w;
        }
        while (s2 >> 16) s2 = (s2 & 0xFFFF) + (s2 >> 16);
        UINT16 udp_cs = (UINT16)(~s2);
        if (udp_cs == 0) udp_cs = 0xFFFF;
        out_pkt[l4_off + 6] = (UINT8)(udp_cs >> 8);
        out_pkt[l4_off + 7] = (UINT8)udp_cs;
    }

    *out_len = off;
    return TRUE;
}


/* ═══════════════════════════════════════════════════════════
 *  BUILD NXDOMAIN — برای بلاک‌شده‌ها
 * ═══════════════════════════════════════════════════════════ */
static BOOL dns_build_nxdomain(const UINT8 *query_pkt, UINT query_len,
                                UINT8 *out_pkt, UINT out_cap, UINT *out_len)
{
    if (query_len < 20 + 8 + 12) return FALSE;
    if (out_cap < query_len) return FALSE;

    UINT ihl = (query_pkt[0] & 0x0F) * 4;
    if (ihl < 20) return FALSE;
    if (query_len < ihl + 8 + 12) return FALSE;

    UINT l4_off = ihl;
    UINT dns_off = l4_off + 8;
    UINT dns_len = query_len - dns_off;

    CopyMemory(out_pkt, query_pkt, query_len);

    UINT32 src_ip = dns_be32(query_pkt + 12);
    UINT32 dst_ip = dns_be32(query_pkt + 16);

    out_pkt[12] = (UINT8)(dst_ip >> 24); out_pkt[13] = (UINT8)(dst_ip >> 16);
    out_pkt[14] = (UINT8)(dst_ip >> 8);  out_pkt[15] = (UINT8)dst_ip;
    out_pkt[16] = (UINT8)(src_ip >> 24); out_pkt[17] = (UINT8)(src_ip >> 16);
    out_pkt[18] = (UINT8)(src_ip >> 8);  out_pkt[19] = (UINT8)src_ip;

    UINT16 src_port = ((UINT16)query_pkt[l4_off] << 8) | query_pkt[l4_off+1];
    UINT16 dst_port = ((UINT16)query_pkt[l4_off+2] << 8) | query_pkt[l4_off+3];

    out_pkt[l4_off]   = (UINT8)(dst_port >> 8); out_pkt[l4_off+1] = (UINT8)dst_port;
    out_pkt[l4_off+2] = (UINT8)(src_port >> 8); out_pkt[l4_off+3] = (UINT8)src_port;

    UINT udp_len = dns_len + 8;
    out_pkt[l4_off+4] = (UINT8)(udp_len >> 8);
    out_pkt[l4_off+5] = (UINT8)udp_len;
    out_pkt[l4_off+6] = 0;
    out_pkt[l4_off+7] = 0;

    out_pkt[2] = (UINT8)(query_len >> 8);
    out_pkt[3] = (UINT8)query_len;

    UINT8 *dns = out_pkt + dns_off;
    dns[2] = 0x81;
    dns[3] = 0x83;      /* NXDOMAIN */
    dns[6] = dns[7] = 0;
    dns[8] = dns[9] = 0;
    dns[10] = dns[11] = 0;

    /* IP checksum */
    out_pkt[10] = out_pkt[11] = 0;
    UINT32 sum = 0;
    for (UINT i = 0; i < ihl; i += 2)
        sum += ((UINT32)out_pkt[i] << 8) | out_pkt[i+1];
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    UINT16 ip_cs = (UINT16)(~sum);
    out_pkt[10] = (UINT8)(ip_cs >> 8);
    out_pkt[11] = (UINT8)ip_cs;

    /* UDP checksum = 0 (optional in IPv4) */
    out_pkt[l4_off+6] = 0;
    out_pkt[l4_off+7] = 0;

    *out_len = query_len;
    return TRUE;
}


/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE — فقط وضعیت "پل"
 *
 *  ★ DnsMuxCoreInit خودش cache/resolver/policy/calibration رو
 *    راه‌اندازی میکنه. این فایل فقط flag نگه میداره.
 * ═══════════════════════════════════════════════════════════ */
BOOL WinDivertDnsInit(const WINDIVERT_DNS_CONFIG *cfg)
{
    if (!cfg) return FALSE;

    if (g_dns.inited) {
        WinDivertDnsUpdateConfig(cfg);
        return TRUE;
    }

    g_dns.cfg = *cfg;
    g_dns.inited = TRUE;

    WdxControlLogAt(CC_LOG_INFO,
        "[DNS-BRIDGE] initialized (enabled=%u delay=%ums)\n",
        cfg->Enabled, cfg->CacheDelayMs);

    return TRUE;
}

void WinDivertDnsShutdown(void)
{
    if (!g_dns.inited) return;
    g_dns.inited = FALSE;
    WdxControlLogAt(CC_LOG_INFO, "[DNS-BRIDGE] shutdown\n");
}

void WinDivertDnsUpdateConfig(const WINDIVERT_DNS_CONFIG *cfg)
{
    if (!cfg || !g_dns.inited) return;
    g_dns.cfg = *cfg;
}


/* ═══════════════════════════════════════════════════════════
 *  MAIN — Lookup + (اگه miss) Resolve + Build reply
 * ═══════════════════════════════════════════════════════════ */
BOOL WinDivertDnsLookupAndBuildReply(
    const UINT8 *query_pkt, UINT query_len,
    UINT8 *out_pkt, UINT out_cap, UINT *out_len)
{
    if (!g_dns.inited || !g_dns.cfg.Enabled) return FALSE;
    if (!query_pkt || !out_pkt || !out_len) return FALSE;
    if (query_len < 20 + 8 + 12) return FALSE;
    if ((query_pkt[0] >> 4) != 4 || query_pkt[9] != IPPROTO_UDP) return FALSE;
    UINT ihl = (query_pkt[0] & 0x0F) * 4;
    if (ihl < 20 || query_len < ihl + 8 + 12) return FALSE;
    UINT ip_total_len = ((UINT)query_pkt[2] << 8) | query_pkt[3];
    UINT fragment = ((UINT)query_pkt[6] << 8) | query_pkt[7];
    if (ip_total_len != query_len || (fragment & 0x3FFF) != 0) return FALSE;
    UINT udp_off = ihl;
    UINT udp_len = ((UINT)query_pkt[udp_off + 4] << 8) | query_pkt[udp_off + 5];
    UINT dst_port = ((UINT)query_pkt[udp_off + 2] << 8) | query_pkt[udp_off + 3];
    if (dst_port != 53 || udp_len < 8 + 12 || udp_len != ip_total_len - ihl) return FALSE;
    UINT dns_off = ihl + 8;
    UINT dns_len = udp_len - 8;
    if (dns_len < 12) return FALSE;
    UINT16 dns_flags = ((UINT16)query_pkt[dns_off + 2] << 8) | query_pkt[dns_off + 3];
    UINT16 qdcount = ((UINT16)query_pkt[dns_off + 4] << 8) | query_pkt[dns_off + 5];
    if ((dns_flags & 0x8000) != 0 || (dns_flags & 0x7800) != 0 || qdcount != 1) return FALSE;
    /* ─── پارس سوال ─── */
    char domain[DNS_DOMAIN_MAX];
    UINT16 qtype = 0, qclass = 0;
    UINT q_end = DnsMuxParseQuestion(query_pkt + dns_off, dns_len,
                                      domain, sizeof(domain), &qtype, &qclass);
    if (q_end == 0) return FALSE;

    /* ─── فقط A records رو جواب میدیم ─── */
    if (qtype != 1 || qclass != 1) {
        /* ★ برای CNAME/AAAA/etc اجازه میدیم عبور کنه (return FALSE یعنی "من جوابی نساختم") */
        WdxControlLogAt(CC_LOG_TRACE,
            "[DNS-BRIDGE] skip qtype=%u domain=%s\n", qtype, domain);
        return FALSE;
    }

    /* ─── cache delay (اختیاری) — Issue 7 ───
     *
     * Previously this called Sleep(CacheDelayMs) inside the MT packet
     * hook. With multiple concurrent DNS queries this could pin the MT
     * thread for tens of milliseconds per query. The delay added zero
     * correctness value (it was a knob for testing) so it has been
     * removed entirely. CacheDelayMs is still kept in the config struct
     * for backward compatibility but is ignored at runtime.
     */
    /* (intentional no-op) */

    UINT32 ips[DNS_IPS_MAX];
    UINT32 ip_count = 0;
    UINT32 ttl = 0;

    /* ═══ ۱. Cache Lookup ═══ */
    if (DnsMuxCacheLookup(domain, ips, &ip_count, &ttl)) {
        WdxControlLogAt(CC_LOG_TRACE,
            "[DNS-BRIDGE] CACHE HIT domain=%s count=%u ttl=%u\n",
            domain, ip_count, ttl);
    }
        /* Cache lookup does not expose NXDOMAIN versus NODATA. Never turn a
         * negative hit into a misleading NOERROR response with zero answers. */
        if (ip_count == 0) return FALSE;
    /* ═══ ۲. Cache Miss — Issue 7 ═══
     *
     * Previously this branch called DnsMuxResolveDomain synchronously
     * from inside the MT packet-processing thread, which could block
     * for up to timeout_ms × retry_count (800ms × 2 by default) per
     * query. With DnsMux enabled, that pinned the MT thread and
     * starved every other packet. Worse, a Sleep(CacheDelayMs) was
     * inserted before any lookup, adding extra latency even on hits.
     *
     * Now we no longer resolve inline. On cache miss we return FALSE
     * so the caller (relay) lets the original DNS query flow upstream
     * through the OUT path. When the upstream answer comes back via
     * the IN path, WinDivertDnsInsertResponse learns from it and
     * future queries for the same domain will be served from cache.
     *
     * If you genuinely need prefetch / inline resolve, schedule it on
     * a dedicated resolver worker — never inside the MT hook. */
    else {
        WdxControlLogAt(CC_LOG_TRACE,
            "[DNS-BRIDGE] CACHE MISS domain=%s — passing through to upstream "
            "(response will be learned on the way back)\n", domain);
        return FALSE;
    }

    /* ═══ ۴. Build reply packet ═══ */
    if (!dns_build_reply(query_pkt, query_len, ips, ip_count, ttl,
                          out_pkt, out_cap, out_len)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "[DNS-BRIDGE] build FAILED domain=%s\n", domain);
        return FALSE;
    }

    return TRUE;
}


/* ═══════════════════════════════════════════════════════════
 *  Insert Response — از پاسخ WAN به cache
 * ═══════════════════════════════════════════════════════════ */
void WinDivertDnsInsertResponse(const UINT8 *resp_pkt, UINT resp_len)
{
    if (!g_dns.inited || !g_dns.cfg.Enabled) return;
    if (!resp_pkt || resp_len < 20 + 8 + 12) return;
    if ((resp_pkt[0] >> 4) != 4 || resp_pkt[9] != IPPROTO_UDP) return;
    UINT ihl = (resp_pkt[0] & 0x0F) * 4;
    if (ihl < 20 || resp_len < ihl + 8 + 12) return;
    UINT ip_total_len = ((UINT)resp_pkt[2] << 8) | resp_pkt[3];
    UINT fragment = ((UINT)resp_pkt[6] << 8) | resp_pkt[7];
    if (ip_total_len != resp_len || (fragment & 0x3FFF) != 0) return;
    UINT udp_off = ihl;
    UINT udp_len = ((UINT)resp_pkt[udp_off + 4] << 8) | resp_pkt[udp_off + 5];
    UINT src_port = ((UINT)resp_pkt[udp_off] << 8) | resp_pkt[udp_off + 1];
    if (src_port != 53 || udp_len < 8 + 12 || udp_len != ip_total_len - ihl) return;
    UINT dns_off = ihl + 8;
    UINT dns_len = udp_len - 8;
    if (!DnsMuxParseValidate(resp_pkt + dns_off, dns_len) ||
        !DnsMuxParseValidateCompression(resp_pkt + dns_off, dns_len)) return;
    DNSMUX_PARSED parsed;
    if (!DnsMuxParseResponse(resp_pkt + dns_off, dns_len, &parsed)) return;
    if (parsed.IPv4Count == 0) return;
    if (parsed.Domain[0] == '\0') return;

    /* ─── TTL ─── */
    UINT32 ttl = parsed.TTL;
    if (ttl < 30 || ttl > 86400) ttl = 300;

    /* ─── Insert به DnsMuxCache ─── */
    BOOL is_game = DnsMuxIsGameDomain(parsed.Domain);

    DnsMuxCacheInsert(parsed.Domain,
                       parsed.IPv4, parsed.IPv4Count,
                       ttl, is_game);

    WdxControlLogAt(CC_LOG_TRACE,
        "[DNS-BRIDGE] INSERT-RESP domain=%s count=%u ttl=%u game=%d\n",
        parsed.Domain, parsed.IPv4Count, ttl, is_game);
}


/* ═══════════════════════════════════════════════════════════
 *  STATS — از DnsMuxCache
 * ═══════════════════════════════════════════════════════════ */
BOOL WinDivertDnsGetStats(WINDIVERT_DNS_STATS *out)
{
    if (!out || !g_dns.inited) return FALSE;

    ZeroMemory(out, sizeof(*out));

    DNSMUX_CACHE_STATS cs;
    DnsMuxCacheGetStats(&cs);

    /* ─── map فیلدها ─── */
    out->Entries  = cs.Entries;
    out->Hits     = cs.Hits;
    out->Misses   = cs.Misses;
    out->Inserted = cs.Inserts;
    out->Expired  = cs.Expired;
    out->Dropped  = cs.Evicted;

    return TRUE;
}