/*
 * Packet-level regression tests for the DNS cache bridge.
 * This translation unit includes the production bridge and supplies only
 * deterministic DNS parser/cache stubs, so the real packet builder,
 * pending-query table and response-correlation code execute unchanged.
 */
#include <stdio.h>
#include <string.h>

#ifndef WdxControlLogAt
#define WdxControlLogAt(...) ((void)0)
#endif
#include "windivert_dns_cache.c"

static int g_cache_mode;
static UINT32 g_cache_ip = 0x01020304u;
static UINT32 g_cache_ttl = 60;
static volatile LONG g_insert_calls;
static UINT32 g_inserted_ip;

static void put16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v >> 8);
    p[1] = (UINT8)v;
}

static UINT16 get16(const UINT8 *p)
{
    return (UINT16)(((UINT16)p[0] << 8) | p[1]);
}

static void put32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v >> 24);
    p[1] = (UINT8)(v >> 16);
    p[2] = (UINT8)(v >> 8);
    p[3] = (UINT8)v;
}

static UINT32 get32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static UINT32 checksum_add(const UINT8 *p, UINT len, UINT32 sum)
{
    UINT i;
    for (i = 0; i + 1 < len; i += 2)
        sum += ((UINT32)p[i] << 8) | p[i + 1];
    if (i < len) sum += (UINT32)p[i] << 8;
    return sum;
}

static UINT16 checksum_finish(UINT32 sum)
{
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (UINT16)~sum;
}

static void finish_ipv4_udp(UINT8 *pkt, UINT len)
{
    UINT ihl = (pkt[0] & 0x0Fu) * 4u;
    UINT udp_len = len - ihl;
    UINT32 sum;
    UINT16 cs;

    put16(pkt + 2, (UINT16)len);
    pkt[10] = pkt[11] = 0;
    cs = checksum_finish(checksum_add(pkt, ihl, 0));
    put16(pkt + 10, cs);

    put16(pkt + ihl + 4, (UINT16)udp_len);
    pkt[ihl + 6] = pkt[ihl + 7] = 0;
    sum = checksum_add(pkt + 12, 8, 0);
    sum += 17u;
    sum += udp_len;
    sum = checksum_add(pkt + ihl, udp_len, sum);
    cs = checksum_finish(sum);
    if (cs == 0) cs = 0xFFFFu;
    put16(pkt + ihl + 6, cs);
}

static BOOL valid_ipv4_checksum(const UINT8 *pkt)
{
    UINT ihl = (pkt[0] & 0x0Fu) * 4u;
    return checksum_finish(checksum_add(pkt, ihl, 0)) == 0;
}

static BOOL valid_udp_checksum(const UINT8 *pkt, UINT len)
{
    UINT ihl = (pkt[0] & 0x0Fu) * 4u;
    UINT udp_len = len - ihl;
    UINT32 sum = checksum_add(pkt + 12, 8, 0);
    sum += 17u;
    sum += udp_len;
    sum = checksum_add(pkt + ihl, udp_len, sum);
    return checksum_finish(sum) == 0;
}

static UINT encode_name(UINT8 *out, const char *domain)
{
    UINT off = 0;
    const char *p = domain;
    while (*p) {
        const char *dot = strchr(p, '.');
        UINT n = dot ? (UINT)(dot - p) : (UINT)strlen(p);
        out[off++] = (UINT8)n;
        memcpy(out + off, p, n);
        off += n;
        if (!dot) break;
        p = dot + 1;
    }
    out[off++] = 0;
    return off;
}

UINT DnsMuxParseQuestion(const UINT8 *pkt, UINT pkt_len,
                         char *domain_out, UINT domain_cap,
                         UINT16 *qtype_out, UINT16 *qclass_out)
{
    UINT off = 12, used = 0;
    if (!pkt || !domain_out || domain_cap == 0 || pkt_len < 12) return 0;
    while (off < pkt_len) {
        UINT n = pkt[off++];
        if (n == 0) break;
        if ((n & 0xC0u) != 0 || n > 63 || off + n > pkt_len) return 0;
        if (used && used + 1 < domain_cap) domain_out[used++] = '.';
        if (used + n >= domain_cap) return 0;
        for (UINT i = 0; i < n; ++i) {
            char c = (char)pkt[off++];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            domain_out[used++] = c;
        }
    }
    if (off + 4 > pkt_len) return 0;
    domain_out[used] = '\0';
    if (qtype_out) *qtype_out = get16(pkt + off);
    if (qclass_out) *qclass_out = get16(pkt + off + 2);
    return off + 4;
}

BOOL DnsMuxParseValidate(const UINT8 *pkt, UINT pkt_len)
{
    if (!pkt || pkt_len < 12) return FALSE;
    return (get16(pkt + 2) & 0x8000u) != 0;
}

BOOL DnsMuxParseValidateCompression(const UINT8 *pkt, UINT pkt_len)
{
    return pkt != NULL && pkt_len >= 12;
}

BOOL DnsMuxParseResponse(const UINT8 *pkt, UINT pkt_len, DNSMUX_PARSED *out)
{
    UINT q_end, off;
    UINT16 qtype = 0, qclass = 0;
    char domain[DNS_DOMAIN_MAX];
    if (!pkt || !out || pkt_len < 12) return FALSE;
    ZeroMemory(out, sizeof(*out));
    out->QueryId = get16(pkt);
    out->Flags = get16(pkt + 2);
    q_end = DnsMuxParseQuestion(pkt, pkt_len, domain, sizeof(domain),
                                &qtype, &qclass);
    if (!q_end) return FALSE;
    strcpy_s(out->Domain, sizeof(out->Domain), domain);
    off = q_end;
    if (get16(pkt + 6) == 0) return TRUE;
    if (off + 12 > pkt_len) return FALSE;
    if ((pkt[off] & 0xC0u) == 0xC0u) off += 2;
    else return FALSE;
    if (off + 10 > pkt_len) return FALSE;
    {
        UINT16 type = get16(pkt + off);
        UINT32 ttl = get32(pkt + off + 4);
        UINT16 rdlen = get16(pkt + off + 8);
        off += 10;
        if (off + rdlen > pkt_len) return FALSE;
        if (type == 1 && rdlen == 4) {
            out->IPv4[0] = get32(pkt + off);
            out->IPv4Count = 1;
            out->TTL = ttl;
        }
    }
    (void)qtype;
    (void)qclass;
    return TRUE;
}

BOOL DnsMuxIsGameDomain(const char *domain)
{
    (void)domain;
    return FALSE;
}

BOOL DnsMuxCacheLookup(const char *domain, UINT32 *ips_out,
                       UINT32 *ip_count_out, UINT32 *ttl_out)
{
    (void)domain;
    if (g_cache_mode == 0) return FALSE;
    if (g_cache_mode == 2) {
        *ip_count_out = 0;
        *ttl_out = 30;
        return TRUE;
    }
    ips_out[0] = g_cache_ip;
    *ip_count_out = 1;
    *ttl_out = g_cache_ttl;
    return TRUE;
}

VOID DnsMuxCacheInsert(const char *domain, const UINT32 *ips,
                       UINT32 ip_count, UINT32 ttl, BOOL is_game_domain)
{
    (void)domain;
    (void)ttl;
    (void)is_game_domain;
    InterlockedIncrement(&g_insert_calls);
    if (ip_count) g_inserted_ip = ips[0];
}

VOID DnsMuxCacheGetStats(DNSMUX_CACHE_STATS *out)
{
    ZeroMemory(out, sizeof(*out));
}

static UINT build_query(UINT8 *pkt, const char *domain, UINT16 id)
{
    UINT dns_off = 28;
    UINT qlen;
    ZeroMemory(pkt, 1024);
    pkt[0] = 0x45;
    pkt[8] = 64;
    pkt[9] = 17;
    put32(pkt + 12, 0x0A000002u);
    put32(pkt + 16, 0x08080808u);
    put16(pkt + 20, 53000);
    put16(pkt + 22, 53);
    put16(pkt + dns_off, id);
    put16(pkt + dns_off + 2, 0x0100);
    put16(pkt + dns_off + 4, 1);
    qlen = encode_name(pkt + dns_off + 12, domain);
    put16(pkt + dns_off + 12 + qlen, 1);
    put16(pkt + dns_off + 14 + qlen, 1);
    qlen += 16;
    put16(pkt + 24, (UINT16)(8 + qlen));
    finish_ipv4_udp(pkt, dns_off + qlen);
    /* A zero UDP checksum is legal for IPv4 queries. */
    pkt[26] = pkt[27] = 0;
    return dns_off + qlen;
}

static UINT build_response(const UINT8 *query, UINT query_len,
                           UINT8 *response, UINT16 id_delta,
                           BOOL change_question, BOOL change_port)
{
    UINT ihl = (query[0] & 0x0Fu) * 4u;
    UINT dns_off = ihl + 8u;
    char query_domain[DNS_DOMAIN_MAX];
    UINT q_end = DnsMuxParseQuestion(query + dns_off,
                                    query_len - dns_off,
                                    query_domain, sizeof(query_domain),
                                    NULL, NULL);
    UINT off;
    memcpy(response, query, query_len);
    {
        UINT8 tmp[4];
        memcpy(tmp, response + 12, 4);
        memcpy(response + 12, response + 16, 4);
        memcpy(response + 16, tmp, 4);
    }
    put32(response + 16, 0xC0000201u);
    put16(response + ihl, 53);
    put16(response + ihl + 2,
          (UINT16)(get16(query + ihl) + (change_port ? 1u : 0u)));
    put16(response + dns_off, (UINT16)(get16(query + dns_off) + id_delta));
    if (change_question)
        response[dns_off + 13] = (UINT8)'x';
    put16(response + dns_off + 2, 0x8180);
    put16(response + dns_off + 6, 1);
    put16(response + dns_off + 8, 0);
    put16(response + dns_off + 10, 0);
    off = dns_off + q_end;
    response[off++] = 0xC0;
    response[off++] = 0x0C;
    put16(response + off, 1); off += 2;
    put16(response + off, 1); off += 2;
    put32(response + off, 60); off += 4;
    put16(response + off, 4); off += 2;
    put32(response + off, 0x05060708u); off += 4;
    finish_ipv4_udp(response, off);
    return off;
}

static int count_pending(void)
{
    int count = 0;
    for (UINT32 i = 0; i < DNS_PENDING_CAPACITY; ++i)
        if (g_dns_pending[i].Valid) ++count;
    return count;
}

static int check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        return 0;
    }
    return 1;
}

#define DNS_RACE_THREADS 16

typedef struct _DNS_TRACK_RACE_ARGS {
    const UINT8 *Query;
    UINT QueryLength;
    UINT32 ClientIp;
} DNS_TRACK_RACE_ARGS;

static const UINT8 *g_race_response;
static UINT g_race_response_len;

static DWORD WINAPI dns_track_race_thread(LPVOID context)
{
    DNS_TRACK_RACE_ARGS *args = (DNS_TRACK_RACE_ARGS *)context;
    return WinDivertDnsTrackQuery(args->Query, args->QueryLength,
                                  args->ClientIp) ? 0u : 1u;
}

static DWORD WINAPI dns_response_race_thread(LPVOID context)
{
    (void)context;
    WinDivertDnsInsertResponse(g_race_response, g_race_response_len);
    return 0u;
}

static BOOL run_thread_race(LPTHREAD_START_ROUTINE routine, LPVOID context)
{
    HANDLE threads[DNS_RACE_THREADS];
    DWORD wait_result;
    BOOL ok = TRUE;
    UINT created = 0;

    for (; created < DNS_RACE_THREADS; ++created) {
        threads[created] = CreateThread(NULL, 0, routine, context, 0, NULL);
        if (!threads[created]) {
            ok = FALSE;
            break;
        }
    }
    if (created == DNS_RACE_THREADS) {
        wait_result = WaitForMultipleObjects(DNS_RACE_THREADS, threads, TRUE, 5000);
        if (wait_result != WAIT_OBJECT_0) ok = FALSE;
        for (UINT i = 0; i < DNS_RACE_THREADS; ++i) {
            DWORD exit_code = 1;
            if (!GetExitCodeThread(threads[i], &exit_code) || exit_code != 0u)
                ok = FALSE;
        }
    } else {
        for (UINT i = 0; i < created; ++i)
            WaitForSingleObject(threads[i], 5000);
    }
    for (UINT i = 0; i < created; ++i)
        CloseHandle(threads[i]);
    return ok;
}

int main(void)
{
    UINT8 query[1024], response[1024], reply[1024];
    UINT query_len, response_len, reply_len = 0;
    WINDIVERT_DNS_CONFIG cfg;
    UINT32 translated_ip = 0xC0000201u;
    int ok = 1;

    ZeroMemory(&cfg, sizeof(cfg));
    cfg.Enabled = 1;
    ok &= check(WinDivertDnsInit(&cfg), "bridge init");
    if (!ok) return 1;

    query_len = build_query(query, "example.com", 0x1234);

    /* Positive cache hit must produce a complete, correctly reversed reply. */
    g_cache_mode = 1;
    ok &= check(WinDivertDnsLookupAndBuildReply(query, query_len, reply,
                                                 sizeof(reply), &reply_len),
                "positive cache hit must be served");
    ok &= check(reply_len > query_len, "cache reply must include an answer RR");
    ok &= check(get32(reply + 12) == 0x08080808u &&
                get32(reply + 16) == 0x0A000002u,
                "reply IPv4 endpoints must be reversed");
    ok &= check(get16(reply + 20) == 53 && get16(reply + 22) == 53000,
                "reply UDP ports must be reversed");
    ok &= check(get16(reply + 28 + 6) == 1,
                "reply must contain exactly one A answer");
    ok &= check(valid_ipv4_checksum(reply), "reply IPv4 checksum");
    ok &= check(valid_udp_checksum(reply, reply_len), "reply UDP checksum");

    /* Cache miss and negative cache hit must fail open, not synthesize empty NOERROR. */
    g_cache_mode = 0;
    ok &= check(!WinDivertDnsLookupAndBuildReply(query, query_len, reply,
                                                  sizeof(reply), &reply_len),
                "cache miss must pass through");
    g_cache_mode = 2;
    ok &= check(!WinDivertDnsLookupAndBuildReply(query, query_len, reply,
                                                  sizeof(reply), &reply_len),
                "negative cache hit must pass through");

    /* A matching pending query learns exactly once. */
    g_cache_mode = 0;
    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip),
                "track valid outbound query");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1 && g_inserted_ip == 0x05060708u,
                "matching response should populate cache");
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1, "duplicate response must not be learned twice");

    /* Exact retransmissions coalesce into one pending slot. */
    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip),
                "track first retransmission");
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip),
                "coalesce identical retransmission");
    ok &= check(count_pending() == 1, "identical retransmissions must share one slot");
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1, "coalesced transaction learns once");

    /* ID, question and reverse tuple mismatches must not consume the pending query. */
    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip), "track ID mismatch case");
    response_len = build_response(query, query_len, response, 1, FALSE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "transaction ID mismatch rejected");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1, "valid response remains eligible after ID mismatch");

    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip), "track question mismatch case");
    response_len = build_response(query, query_len, response, 0, TRUE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "question mismatch rejected");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1, "valid question remains eligible after mismatch");

    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip), "track tuple mismatch case");
    response_len = build_response(query, query_len, response, 0, FALSE, TRUE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "reverse tuple mismatch rejected");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1, "valid tuple remains eligible after mismatch");

    /* A malformed answer must not consume a valid pending transaction. */
    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip),
                "track malformed-answer case");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    {
        char domain[DNS_DOMAIN_MAX];
        UINT q_end = DnsMuxParseQuestion(response + 28, response_len - 28,
                                         domain, sizeof(domain), NULL, NULL);
        put16(response + 28 + q_end + 10, 0x7FFFu);
    }
    finish_ipv4_udp(response, response_len);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "malformed DNS answer rejected");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1,
                "malformed answer does not consume pending transaction");

    /* A forged upstream address must not consume the pending transaction. */
    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip),
                "track forged upstream address case");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    put32(response + 12, 0x09090909u);
    finish_ipv4_udp(response, response_len);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "forged upstream source IP rejected");
    put32(response + 12, 0x08080808u);
    finish_ipv4_udp(response, response_len);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1,
                "valid upstream source IP remains eligible after forged response");

    /* Upstream source port must be 53; the reverse client port is checked separately. */
    g_insert_calls = 0;
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip),
                "track upstream source-port case");
    response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
    put16(response + 20, 5353);
    finish_ipv4_udp(response, response_len);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "non-53 upstream source port rejected");
    put16(response + 20, 53);
    finish_ipv4_udp(response, response_len);
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 1,
                "valid source port remains eligible after forged response");

    /* Concurrent identical queries coalesce, and concurrent duplicate replies learn once. */
    {
        DNS_TRACK_RACE_ARGS args;
        args.Query = query;
        args.QueryLength = query_len;
        args.ClientIp = translated_ip;
        g_insert_calls = 0;
        ok &= check(run_thread_race(dns_track_race_thread, &args),
                    "concurrent pending-query registration threads complete");
        ok &= check(count_pending() == 1,
                    "concurrent identical queries share exactly one pending slot");

        response_len = build_response(query, query_len, response, 0, FALSE, FALSE);
        g_race_response = response;
        g_race_response_len = response_len;
        ok &= check(run_thread_race(dns_response_race_thread, NULL),
                    "concurrent duplicate-response threads complete");
        ok &= check(g_insert_calls == 1,
                    "concurrent duplicate responses populate cache exactly once");
    }

    /* Unsolicited and expired responses cannot populate the cache. */
    g_insert_calls = 0;
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "unsolicited response rejected");
    ok &= check(WinDivertDnsTrackQuery(query, query_len, translated_ip), "track expiry case");
    for (UINT32 i = 0; i < DNS_PENDING_CAPACITY; ++i)
        if (g_dns_pending[i].Valid) g_dns_pending[i].ExpiresAtMs = 0;
    WinDivertDnsInsertResponse(response, response_len);
    ok &= check(g_insert_calls == 0, "expired pending query rejected");

    WinDivertDnsShutdown();
    if (!ok) return 1;
    puts("PASS: DNS bridge packet reply checksums, cache hit/miss, transaction matching, mismatch, expiry and replay");
    return 0;
}
