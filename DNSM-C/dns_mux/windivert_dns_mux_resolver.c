/*
 * windivert_dns_mux_resolver.c
 *
 * DnsMux Resolver — Implementation.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

/* ★ FIX LNK4217: windivert.h داخلی استفاده میشه، نه از DLL خارجی */
#ifndef WINDIVERTEXPORT
#define WINDIVERTEXPORT extern
#endif
#ifndef WINDIVERT_DLL
#define WINDIVERT_DLL
#endif

#include "windivert.h"
#include "../windivert_control_center.h"
#include "windivert_dns_mux_core.h"
#include "windivert_dns_mux_control.h"
#include "windivert_dns_mux_policy.h"
#include "windivert_dns_mux_cache.h"
#include "windivert_dns_mux_parse.h"
#include "windivert_dns_mux_resolver.h"

#pragma comment(lib, "ws2_32.lib")

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static const DNSMUX_CONFIG *g_cfg = NULL;
static CRITICAL_SECTION    g_res_lock;
static volatile LONG       g_res_inited = 0;
static volatile LONG       g_txid_counter = 0;

/* ★ dedup cache کوچیک برای retry dedup */
typedef struct {
    UINT16 QueryId;
    char   Domain[128];
    UINT32 Timestamp;
    volatile LONG Active;
} RES_DEDUP_ENTRY;

#define RES_DEDUP_SIZE  256
static RES_DEDUP_ENTRY g_dedup[RES_DEDUP_SIZE];

/* Stats */
static volatile LONG64 g_st_udp_q        = 0;
static volatile LONG64 g_st_tcp_q        = 0;
static volatile LONG64 g_st_doh_q        = 0;
static volatile LONG64 g_st_dot_q        = 0;
static volatile LONG64 g_st_success      = 0;
static volatile LONG64 g_st_fail         = 0;
static volatile LONG64 g_st_timeouts     = 0;
static volatile LONG64 g_st_failovers    = 0;
static volatile LONG64 g_st_deduped      = 0;
static volatile LONG64 g_st_fragmented   = 0;
static volatile LONG64 g_st_total_lat    = 0;

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverInit(const DNSMUX_CONFIG *cfg)
{
    if (InterlockedCompareExchange(&g_res_inited, 1, 0) != 0)
        return TRUE;

    if (!cfg) {
        InterlockedExchange(&g_res_inited, 0);
        return FALSE;
    }

    InitializeCriticalSection(&g_res_lock);
    ZeroMemory(g_dedup, sizeof(g_dedup));
    g_cfg = cfg;

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-RESOLVER init: timeout=%u retry=%u\n",
        cfg->TimeoutMs, cfg->RetryCount);

    return TRUE;
}

VOID DnsMuxResolverShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_res_inited, 0, 0))
        return;

    DnsMuxResolverLogStats();

    EnterCriticalSection(&g_res_lock);
    g_cfg = NULL;
    ZeroMemory(g_dedup, sizeof(g_dedup));
    LeaveCriticalSection(&g_res_lock);

    DeleteCriticalSection(&g_res_lock);
    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-RESOLVER shutdown\n");
}

/* ═══════════════════════════════════════════════════════════
 *  QUERY ID
 * ═══════════════════════════════════════════════════════════ */
UINT16 DnsMuxResolverNextQueryId(VOID)
{
    LONG v = InterlockedIncrement(&g_txid_counter);
    return (UINT16)(v ^ (v >> 16));
}

/* ═══════════════════════════════════════════════════════════
 *  BUILD QUERY
 * ═══════════════════════════════════════════════════════════ */
UINT DnsMuxResolverBuildQuery(const char *domain, UINT16 qtype,
                               UINT8 *out, UINT out_cap,
                               UINT16 *query_id_out)
{
    if (!domain || !out || out_cap < 64) return 0;

    size_t dlen = strlen(domain);
    if (dlen < 1 || dlen > 253) return 0;
    if (12 + dlen + 6 > out_cap) return 0;

    UINT16 qid = DnsMuxResolverNextQueryId();
    if (query_id_out) *query_id_out = qid;

    /* ─── Header ─── */
    out[0] = (UINT8)(qid >> 8);
    out[1] = (UINT8)qid;
    out[2] = 0x01;   /* RD=1 */
    out[3] = 0x00;
    out[4] = 0x00; out[5] = 0x01;   /* QDCOUNT=1 */
    out[6] = 0x00; out[7] = 0x00;   /* ANCOUNT=0 */
    out[8] = 0x00; out[9] = 0x00;   /* NSCOUNT=0 */
    out[10] = 0x00; out[11] = 0x00; /* ARCOUNT=0 */

    /* ─── QNAME ─── */
    UINT off = 12;
    const char *p = domain;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t L = dot ? (size_t)(dot - p) : strlen(p);
        if (L == 0 || L > 63) return 0;
        if (off + 1 + L > out_cap) return 0;
        out[off++] = (UINT8)L;
        for (size_t i = 0; i < L; i++) {
            char c = p[i];
            if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
            out[off++] = (UINT8)c;
        }
        if (!dot) break;
        p = dot + 1;
    }

    if (off + 5 > out_cap) return 0;
    out[off++] = 0;                    /* root */
    out[off++] = (UINT8)(qtype >> 8);  /* QTYPE */
    out[off++] = (UINT8)qtype;
    out[off++] = 0x00;                 /* QCLASS IN */
    out[off++] = 0x01;

    return off;
}

/* ═══════════════════════════════════════════════════════════
 *  UDP QUERY
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverUDP(UINT32 server_ip, UINT16 server_port,
                        const UINT8 *query, UINT query_len,
                        UINT8 *resp, UINT *resp_len, UINT max_cap)
{
    if (!query || !resp || !resp_len) return FALSE;
    if (query_len == 0 || query_len > DNSMUX_RESOLVER_MAX_QUERY) return FALSE;
    if (max_cap < 12) return FALSE;

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return FALSE;

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);

    struct sockaddr_in dst;
    ZeroMemory(&dst, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(server_port);
    dst.sin_addr.s_addr = htonl(server_ip);

    int sent = sendto(s, (const char*)query, query_len, 0,
                       (struct sockaddr*)&dst, sizeof(dst));
    if (sent == SOCKET_ERROR) {
        closesocket(s);
        return FALSE;
    }

    DWORD timeout = g_cfg ? g_cfg->TimeoutMs : 800;
    DWORD deadline = GetTickCount() + timeout;

    BOOL ok = FALSE;

    while (GetTickCount() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);

        struct timeval tv;
        DWORD remain = deadline - GetTickCount();
        if (remain > timeout) remain = timeout;
        tv.tv_sec  = remain / 1000;
        tv.tv_usec = (remain % 1000) * 1000;

        int sel = select(0, &rfds, NULL, NULL, &tv);
        if (sel <= 0) break;

        struct sockaddr_in from;
        int fromlen = sizeof(from);
        int n = recvfrom(s, (char*)resp, max_cap, 0,
                         (struct sockaddr*)&from, &fromlen);
        if (n <= 0) continue;

        /* Accept responses only from the configured DNS endpoint. */
        if (from.sin_addr.s_addr != htonl(server_ip) ||
            from.sin_port != htons(server_port)) continue;

        /* ─── چک Query ID ─── */
        if (n >= 2) {
            UINT16 qid = ((UINT16)query[0] << 8) | query[1];
            UINT16 rid = ((UINT16)resp[0] << 8) | resp[1];
            if (qid != rid) continue;
        }

        *resp_len = (UINT)n;
        ok = TRUE;
        break;
    }

    closesocket(s);
    return ok;
}

/* ═══════════════════════════════════════════════════════════
 *  TCP FALLBACK (CAP 57)
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverTCP(UINT32 server_ip, UINT16 server_port,
                        const UINT8 *query, UINT query_len,
                        UINT8 *resp, UINT *resp_len, UINT max_cap)
{
    if (!CAP_ON(CAP_TCP_FALLBACK)) return FALSE;
    if (!query || !resp || !resp_len) return FALSE;
    if (query_len == 0 || query_len > DNSMUX_RESOLVER_MAX_QUERY) return FALSE;
    if (max_cap < 12) return FALSE;

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return FALSE;

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);

    struct sockaddr_in dst;
    ZeroMemory(&dst, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(server_port);
    dst.sin_addr.s_addr = htonl(server_ip);

    int r = connect(s, (struct sockaddr*)&dst, sizeof(dst));
    if (r == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK) { closesocket(s); return FALSE; }
    }

    /* ─── wait for connect ─── */
    DWORD timeout = g_cfg ? g_cfg->TimeoutMs : 800;
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(s, &wfds);

    struct timeval tv;
    tv.tv_sec = timeout / 1000;
    tv.tv_usec = (timeout % 1000) * 1000;

    if (select(0, NULL, &wfds, NULL, &tv) <= 0) {
        closesocket(s);
        return FALSE;
    }

    /* ─── send with 2-byte length prefix ─── */
    UINT8 frame[2 + DNSMUX_RESOLVER_MAX_QUERY];
    frame[0] = (UINT8)(query_len >> 8);
    frame[1] = (UINT8)query_len;
    memcpy(frame + 2, query, query_len);

    if (send(s, (const char*)frame, query_len + 2, 0) == SOCKET_ERROR) {
        closesocket(s);
        return FALSE;
    }

    /* ─── read response ─── */
    UINT8 buf[DNSMUX_RESOLVER_MAX_RESP];
    UINT total = 0;
    DWORD dl = GetTickCount() + timeout;

    while (total < sizeof(buf) && GetTickCount() < dl) {
        int n = recv(s, (char*)buf + total, sizeof(buf) - total, 0);
        if (n == 0) break;
        if (n < 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) break;
            Sleep(2);
            continue;
        }
        total += n;
        if (total >= 2) {
            UINT16 exp = ((UINT16)buf[0] << 8) | buf[1];
            if (total >= 2 + exp) break;
        }
    }

    closesocket(s);

    if (total < 14) return FALSE;

    UINT16 dns_len = ((UINT16)buf[0] << 8) | buf[1];
    if (dns_len + 2 > total) return FALSE;
    if (dns_len > max_cap) return FALSE;

    memcpy(resp, buf + 2, dns_len);
    *resp_len = dns_len;

    CAP_HIT(CAP_TCP_FALLBACK);
    InterlockedIncrement64(&g_st_tcp_q);
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  DoH / DoT — فعلاً placeholder (نیاز به OpenSSL)
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverDoH(UINT32 server_ip, const char *domain,
                        UINT8 *resp, UINT *resp_len, UINT max_cap)
{
    (void)server_ip; (void)domain; (void)resp; (void)resp_len; (void)max_cap;
    if (!CAP_ON(CAP_DOH)) return FALSE;

    /* TODO: پیاده‌سازی کامل با WinHTTP */
    CAP_LOG(CAP_DOH, "DoH not yet implemented\n");
    return FALSE;
}

BOOL DnsMuxResolverDoT(UINT32 server_ip, const char *domain,
                        UINT8 *resp, UINT *resp_len, UINT max_cap)
{
    (void)server_ip; (void)domain; (void)resp; (void)resp_len; (void)max_cap;
    if (!CAP_ON(CAP_DOT)) return FALSE;

    /* TODO: پیاده‌سازی کامل با Schannel */
    CAP_LOG(CAP_DOT, "DoT not yet implemented\n");
    return FALSE;
}

/* ═══════════════════════════════════════════════════════════
 *  PARSE RESPONSE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverParseResponse(const UINT8 *resp, UINT resp_len,
                                   UINT32 *ips_out, UINT32 *ip_count_out,
                                   UINT32 *ttl_out)
{
    if (!resp || !ips_out || !ip_count_out) return FALSE;
    if (resp_len < DNSMUX_PARSE_MIN_HDR) return FALSE;

    DNSMUX_PARSED parsed;
    if (!DnsMuxParseResponse(resp, resp_len, &parsed)) return FALSE;

    /* ─── poisoning check ─── */
    if (DnsMuxParseDetectPoisoning(&parsed)) {
        CAP_LOG(CAP_POISONING_DETECTION,
                "poisoned response dropped: %s\n", parsed.Domain);
        return FALSE;
    }

    if (parsed.IPv4Count == 0) return FALSE;

    for (UINT32 i = 0; i < parsed.IPv4Count; i++)
        ips_out[i] = parsed.IPv4[i];
    *ip_count_out = parsed.IPv4Count;
    if (ttl_out) *ttl_out = parsed.TTL;

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  FAILOVER / COOLDOWN
 * ═══════════════════════════════════════════════════════════ */
static DNSMUX_SERVER *res_server(UINT32 idx)
{
    if (!g_cfg || idx >= g_cfg->ServerCount) return NULL;
    return (DNSMUX_SERVER *)&g_cfg->Servers[idx];
}

VOID DnsMuxResolverMarkFailed(UINT32 idx)
{
    DNSMUX_SERVER *s = res_server(idx);
    if (!s) return;

    EnterCriticalSection(&g_res_lock);
    InterlockedExchange(&s->State, 2);   /* BAD */
    s->CooldownUntil = GetTickCount() +
                        (g_cfg ? g_cfg->FailCooldownMs : 60000);

    if (CAP_ON(CAP_COOLDOWN_TRACKING)) {
        CAP_HIT(CAP_COOLDOWN_TRACKING);
        CAP_LOG(CAP_COOLDOWN_TRACKING,
                "DNS[%u] %s marked BAD, cooldown %ums\n",
                idx, s->Name, g_cfg ? g_cfg->FailCooldownMs : 60000);
    }
    LeaveCriticalSection(&g_res_lock);
}

VOID DnsMuxResolverMarkSuccess(UINT32 idx, DWORD latency_ms)
{
    DNSMUX_SERVER *s = res_server(idx);
    if (!s) return;

    EnterCriticalSection(&g_res_lock);
    InterlockedExchange(&s->State, 1);   /* GOOD */
    s->PingMs = latency_ms;
    s->LastSuccessAt = GetTickCount();
    s->CooldownUntil = 0;

    if (CAP_ON(CAP_RECOVERY_DETECTION) &&
        (UINT64)s->PingMs < latency_ms) {
        /* recovered */
        CAP_LOG(CAP_RECOVERY_DETECTION,
                "DNS[%u] %s recovered (%ums)\n", idx, s->Name, latency_ms);
    }
    LeaveCriticalSection(&g_res_lock);

    InterlockedExchangeAdd64(&g_st_total_lat, latency_ms);
    InterlockedIncrement64(&g_st_success);
}

BOOL DnsMuxResolverIsCoolingDown(UINT32 idx)
{
    DNSMUX_SERVER *s = res_server(idx);
    if (!s) return FALSE;
    return GetTickCount() < s->CooldownUntil;
}

BOOL DnsMuxResolverIsDead(UINT32 idx)
{
    DNSMUX_SERVER *s = res_server(idx);
    if (!s) return TRUE;
    return InterlockedCompareExchange(&s->State, 0, 0) == 2 &&
           DnsMuxResolverIsCoolingDown(idx);
}

/* ═══════════════════════════════════════════════════════════
 *  DEDUP (CAP 62)
 * ═══════════════════════════════════════════════════════════ */
static BOOL res_dedup_check_and_add(const char *domain, UINT16 qid)
{
    if (!CAP_ON(CAP_RETRY_DEDUP)) return FALSE;

    DWORD now = GetTickCount();

    EnterCriticalSection(&g_res_lock);
    for (UINT32 i = 0; i < RES_DEDUP_SIZE; i++) {
        RES_DEDUP_ENTRY *e = &g_dedup[i];
        if (!e->Active) continue;
        if (now - e->Timestamp > 5000) {
            InterlockedExchange(&e->Active, 0);
            continue;
        }
        if (e->QueryId == qid &&
            _stricmp(e->Domain, domain) == 0) {
            LeaveCriticalSection(&g_res_lock);
            InterlockedIncrement64(&g_st_deduped);
            CAP_HIT(CAP_RETRY_DEDUP);
            return TRUE;
        }
    }

    /* ─── اضافه کن ─── */
    for (UINT32 i = 0; i < RES_DEDUP_SIZE; i++) {
        RES_DEDUP_ENTRY *e = &g_dedup[i];
        if (!e->Active) {
            e->QueryId = qid;
            strcpy_s(e->Domain, sizeof(e->Domain), domain);
            e->Timestamp = now;
            InterlockedExchange(&e->Active, 1);
            break;
        }
    }
    LeaveCriticalSection(&g_res_lock);
    return FALSE;
}

/* ═══════════════════════════════════════════════════════════
 *  MAIN RESOLVE
 * ═══════════════════════════════════════════════════════════ */
static BOOL DnsMuxResolverResolveInternal(const char *domain, UINT16 port,
                                    UINT32 *ips_out, UINT32 *ip_count_out,
                                    UINT32 *ttl_out)
{
    if (!domain || !ips_out || !ip_count_out) return FALSE;
    if (!InterlockedCompareExchange(&g_res_inited, 0, 0)) return FALSE;
    if (!g_cfg || g_cfg->ServerCount == 0) return FALSE;

    *ip_count_out = 0;
    if (ttl_out) *ttl_out = 300;

    /* ─── Policy evaluation ─── */
    DNSMUX_POLICY_RESULT pr;
    if (!DnsMuxPolicyEvaluate(domain, port, &pr)) {
        return FALSE;
    }

    /* ─── ساخت query ─── */
    UINT8 query[DNSMUX_RESOLVER_MAX_QUERY];
    UINT16 qid = 0;
    UINT qlen = DnsMuxResolverBuildQuery(domain, 1 /* A */,
                                          query, sizeof(query), &qid);
    if (qlen == 0) return FALSE;

    /* ─── EDNS0 ─── */
    if (CAP_ON(CAP_EDNS0)) {
        DnsMuxParseAddEDNS0(query, &qlen, sizeof(query),
                             DNSMUX_RESOLVER_EDNS0_SIZE);
    }

    /* ─── dedup ─── */
    if (res_dedup_check_and_add(domain, qid)) {
        return FALSE;   /* duplicate در حال پردازش */
    }

    /* ─── ترتیب DNS برای تلاش ─── */
    UINT32 attempts[DNSMUX_RESOLVER_MAX_ATTEMPTS];
    UINT32 attempt_count = 0;

    /* اول اگه policy یه DNS خاص داد */
    if (pr.DnsIdx != 0xFFFFFFFF && pr.DnsIdx < g_cfg->ServerCount) {
        attempts[attempt_count++] = pr.DnsIdx;
    }

    /* بقیه DNSها به ترتیب priority */
    for (UINT32 i = 0; i < g_cfg->ServerCount &&
                       attempt_count < DNSMUX_RESOLVER_MAX_ATTEMPTS; i++) {
        if (i == pr.DnsIdx) continue;
        if (DnsMuxResolverIsDead(i)) continue;

        BOOL already = FALSE;
        for (UINT32 j = 0; j < attempt_count; j++) {
            if (attempts[j] == i) { already = TRUE; break; }
        }
        if (!already) attempts[attempt_count++] = i;
    }

    if (attempt_count == 0) return FALSE;

    /* ─── تلاش‌ها ─── */
    UINT32 max_try = attempt_count;
    UINT32 retry_cap = g_cfg->RetryCount;
    if (retry_cap == 0) retry_cap = 1;
    if (retry_cap > max_try) retry_cap = max_try;

    UINT8 resp[DNSMUX_RESOLVER_MAX_RESP];

    for (UINT32 a = 0; a < retry_cap; a++) {
        UINT32 idx = attempts[a];
        DNSMUX_SERVER *srv = res_server(idx);
        if (!srv) continue;

        if (DnsMuxResolverIsCoolingDown(idx) && a > 0) {
            if (CAP_ON(CAP_AUTO_FAILOVER)) {
                InterlockedIncrement64(&g_st_failovers);
                CAP_HIT(CAP_AUTO_FAILOVER);
                CAP_LOG(CAP_AUTO_FAILOVER,
                        "skip cooling DNS[%u] %s\n", idx, srv->Name);
            }
            continue;
        }

        UINT resp_len = 0;
        DWORD t0 = GetTickCount();

        BOOL ok = FALSE;

        /* ─── UDP اول ─── */
        ok = DnsMuxResolverUDP(srv->IP, srv->Port,
                                query, qlen,
                                resp, &resp_len, sizeof(resp));
        if (ok) InterlockedIncrement64(&g_st_udp_q);

        /* ─── TCP fallback اگه TC ست شد ─── */
        if (ok && resp_len >= 4) {
            UINT16 flags = ((UINT16)resp[2] << 8) | resp[3];
            if ((flags & DNSMUX_FLAG_TC) && CAP_ON(CAP_TCP_FALLBACK)) {
                CAP_LOG(CAP_TCP_FALLBACK,
                        "TC flag set, retrying via TCP (DNS[%u])\n", idx);
                resp_len = 0;
                ok = DnsMuxResolverTCP(srv->IP, srv->Port,
                                        query, qlen,
                                        resp, &resp_len, sizeof(resp));
            }
        }

        if (!ok) {
            InterlockedIncrement64(&g_st_timeouts);
            DnsMuxResolverMarkFailed(idx);
            continue;
        }

        /* Validate the received message against the exact query before
         * trusting any answer records. UDP source endpoint + ID alone are
         * not sufficient to establish that this is the matching response. */
        if (!DnsMuxParseValidate(resp, resp_len) ||
            !DnsMuxParseValidateMatch(query, qlen, resp, resp_len) ||
            !DnsMuxParseValidateCompression(resp, resp_len)) {
            DnsMuxResolverMarkFailed(idx);
            continue;
        }

        if (DnsMuxParseIsServerFailure(resp, resp_len)) {
            DnsMuxResolverMarkFailed(idx);
            continue;
        }

        DNSMUX_PARSED parsed;
        if (!DnsMuxParseResponse(resp, resp_len, &parsed)) {
            DnsMuxResolverMarkFailed(idx);
            continue;
        }

        if (parsed.IsNegative &&
            !DnsMuxParseValidateNegative(resp, resp_len)) {
            DnsMuxResolverMarkFailed(idx);
            continue;
        }

        /* NXDOMAIN, NODATA, AAAA-only, and CNAME-only answers are valid DNS
         * outcomes, not evidence that the upstream server is dead. This
         * resolver API only returns IPv4 A records; let Relay pass the
         * original query upstream when no A answer can be synthesized. */
        DWORD lat = GetTickCount() - t0;
        if (parsed.IPv4Count == 0) {
            DnsMuxResolverMarkSuccess(idx, lat);
            return FALSE;
        }

        if (DnsMuxParseDetectPoisoning(&parsed)) {
            DnsMuxResolverMarkFailed(idx);
            continue;
        }

        DnsMuxResolverMarkSuccess(idx, lat);

        for (UINT32 i = 0; i < parsed.IPv4Count; i++)
            ips_out[i] = parsed.IPv4[i];
        *ip_count_out = parsed.IPv4Count;
        if (ttl_out) *ttl_out = parsed.TTL;

        if (CAP_ON(CAP_LATENCY_LOG)) {
            CAP_LOG(CAP_LATENCY_LOG,
                    "resolved %s via DNS[%u] %s in %ums (%u IPs)\n",
                    domain, idx, srv->Name, lat, parsed.IPv4Count);
        }

        return TRUE;
    }

    InterlockedIncrement64(&g_st_fail);
    return FALSE;
}

/* Serialize concurrent upstream resolutions for the same domain.
 * The losing query returns FALSE so Relay forwards its original DNS packet;
 * it never waits while holding the cache lock or fabricates a cache hit. */
BOOL DnsMuxResolverResolve(const char *domain, UINT16 port,
                            UINT32 *ips_out, UINT32 *ip_count_out,
                            UINT32 *ttl_out)
{
    if (!domain || !ips_out || !ip_count_out) return FALSE;

    if (!DnsMuxCacheTryLock(domain)) {
        DnsMuxCacheNoteCoalesced();
        return FALSE;
    }

    BOOL resolved = DnsMuxResolverResolveInternal(
        domain, port, ips_out, ip_count_out, ttl_out);
    DnsMuxCacheUnlock(domain);
    return resolved;
}

/* ═══════════════════════════════════════════════════════════
 *  FRAGMENT (CAP 1)
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxResolverFragment(BYTE *packet, UINT packet_len,
                             UINT fragment_size, UINT fragment_syn_only,
                             void *addr, void *w_handle)
{
    /* TCP fragmentation is intentionally disabled. The previous
     * implementation emitted a second IPv4 fragment with a copied TCP
     * header and invalid fragment-offset/checksum semantics. */
    (void)packet;
    (void)packet_len;
    (void)fragment_size;
    (void)fragment_syn_only;
    (void)addr;
    (void)w_handle;
    return FALSE;
}

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxResolverGetStats(DNSMUX_RESOLVER_STATS *out)
{
    if (!out) return;
    ZeroMemory(out, sizeof(*out));
    out->UdpQueries  = (UINT64)g_st_udp_q;
    out->TcpQueries  = (UINT64)g_st_tcp_q;
    out->DoHQueries  = (UINT64)g_st_doh_q;
    out->DoTQueries  = (UINT64)g_st_dot_q;
    out->TotalSuccess= (UINT64)g_st_success;
    out->TotalFail   = (UINT64)g_st_fail;
    out->Timeouts    = (UINT64)g_st_timeouts;
    out->Failovers   = (UINT64)g_st_failovers;
    out->Deduped     = (UINT64)g_st_deduped;
    out->Fragmented  = (UINT64)g_st_fragmented;

    if (g_st_success > 0)
        out->AvgLatencyMs = (UINT64)g_st_total_lat / (UINT64)g_st_success;
}

VOID DnsMuxResolverLogStats(VOID)
{
    DNSMUX_RESOLVER_STATS s;
    DnsMuxResolverGetStats(&s);

    WdxControlLogAt(CC_LOG_INFO,
        "════════ DNSMUX RESOLVER STATS ════════\n");
    WdxControlLogAt(CC_LOG_INFO,
        "  udp=%llu tcp=%llu doh=%llu dot=%llu\n",
        (unsigned long long)s.UdpQueries,
        (unsigned long long)s.TcpQueries,
        (unsigned long long)s.DoHQueries,
        (unsigned long long)s.DoTQueries);
    WdxControlLogAt(CC_LOG_INFO,
        "  success=%llu fail=%llu timeouts=%llu\n",
        (unsigned long long)s.TotalSuccess,
        (unsigned long long)s.TotalFail,
        (unsigned long long)s.Timeouts);
    WdxControlLogAt(CC_LOG_INFO,
        "  failovers=%llu deduped=%llu fragmented=%llu avg=%llums\n",
        (unsigned long long)s.Failovers,
        (unsigned long long)s.Deduped,
        (unsigned long long)s.Fragmented,
        (unsigned long long)s.AvgLatencyMs);
    WdxControlLogAt(CC_LOG_INFO,
        "════════ END RESOLVER STATS ════════\n");
}