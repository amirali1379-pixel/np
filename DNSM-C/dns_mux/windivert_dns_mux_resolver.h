/*
 * windivert_dns_mux_resolver.h
 *
 * DnsMux Resolver — Upstream DNS queries (UDP/TCP/DoH/DoT) + fragment.
 *
 * مسئول: ارسال query به DNS upstream، دریافت پاسخ، failover، cooldown.
 */

#ifndef __WINDIVERT_DNS_MUX_RESOLVER_H
#define __WINDIVERT_DNS_MUX_RESOLVER_H

#include <windows.h>
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  LIMITS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_RESOLVER_MAX_QUERY   512
#define DNSMUX_RESOLVER_MAX_RESP    2048
#define DNSMUX_RESOLVER_MAX_ATTEMPTS 4
#define DNSMUX_RESOLVER_DOH_PORT    443
#define DNSMUX_RESOLVER_DOT_PORT    853
#define DNSMUX_RESOLVER_EDNS0_SIZE  1232

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxResolverShutdown(VOID);

/* ═══════════════════════════════════════════════════════════
 *  MAIN RESOLVE (فراخوانی از core)
 * ═══════════════════════════════════════════════════════════ */

/* ─── Resolve با اولویت‌بندی + failover ─── */
BOOL DnsMuxResolverResolve(const char *domain, UINT16 port,
                            UINT32 *ips_out, UINT32 *ip_count_out,
                            UINT32 *ttl_out);

/* ═══════════════════════════════════════════════════════════
 *  TRANSPORT LAYER
 * ═══════════════════════════════════════════════════════════ */

/* ─── UDP query ─── */
BOOL DnsMuxResolverUDP(UINT32 server_ip, UINT16 server_port,
                        const UINT8 *query, UINT query_len,
                        UINT8 *resp, UINT *resp_len, UINT max_cap);

/* ─── TCP fallback (وقتی TC flag ست شده) ─── */
BOOL DnsMuxResolverTCP(UINT32 server_ip, UINT16 server_port,
                        const UINT8 *query, UINT query_len,
                        UINT8 *resp, UINT *resp_len, UINT max_cap);

/* ─── DoH (DNS-over-HTTPS) ─── */
BOOL DnsMuxResolverDoH(UINT32 server_ip, const char *domain,
                        UINT8 *resp, UINT *resp_len, UINT max_cap);

/* ─── DoT (DNS-over-TLS) ─── */
BOOL DnsMuxResolverDoT(UINT32 server_ip, const char *domain,
                        UINT8 *resp, UINT *resp_len, UINT max_cap);

/* ═══════════════════════════════════════════════════════════
 *  FRAGMENT (CAP 1)
 * ═══════════════════════════════════════════════════════════ */

/* ─── Fragment کردن یک packet به دو تکه ───
 * packet: پکت اصلی (شامل L2 + L3 + L4)
 * fragment_size: اندازه fragment دوم (معمولاً 2 بایت)
 * return: TRUE اگه fragment انجام شد
 */
BOOL DnsMuxResolverFragment(BYTE *packet, UINT packet_len,
                             UINT fragment_size, UINT fragment_syn_only,
                             void *addr, void *w_handle);

/* ═══════════════════════════════════════════════════════════
 *  FAILOVER / COOLDOWN
 * ═══════════════════════════════════════════════════════════ */

/* ─── علامت‌گذاری DNS به عنوان failed ─── */
VOID DnsMuxResolverMarkFailed(UINT32 idx);

/* ─── علامت‌گذاری DNS به عنوان موفق ─── */
VOID DnsMuxResolverMarkSuccess(UINT32 idx, DWORD latency_ms);

/* ─── بررسی cooldown ─── */
BOOL DnsMuxResolverIsCoolingDown(UINT32 idx);

/* ─── بررسی dead ─── */
BOOL DnsMuxResolverIsDead(UINT32 idx);

/* ═══════════════════════════════════════════════════════════
 *  QUERY HELPERS
 * ═══════════════════════════════════════════════════════════ */

/* ─── ساخت DNS query packet ─── */
UINT DnsMuxResolverBuildQuery(const char *domain, UINT16 qtype,
                               UINT8 *out, UINT out_cap,
                               UINT16 *query_id_out);

/* ─── پارس پاسخ به IPها ─── */
BOOL DnsMuxResolverParseResponse(const UINT8 *resp, UINT resp_len,
                                   UINT32 *ips_out, UINT32 *ip_count_out,
                                   UINT32 *ttl_out);

/* ─── تولید Query ID تصادفی ─── */
UINT16 DnsMuxResolverNextQueryId(VOID);

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_RESOLVER_STATS {
    UINT64 UdpQueries;
    UINT64 TcpQueries;
    UINT64 DoHQueries;
    UINT64 DoTQueries;
    UINT64 TotalSuccess;
    UINT64 TotalFail;
    UINT64 Timeouts;
    UINT64 Failovers;
    UINT64 Deduped;
    UINT64 Fragmented;
    UINT64 AvgLatencyMs;
} DNSMUX_RESOLVER_STATS;

VOID DnsMuxResolverGetStats(DNSMUX_RESOLVER_STATS *out);
VOID DnsMuxResolverLogStats(VOID);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_RESOLVER_H */