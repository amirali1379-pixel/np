/*
 * windivert_dns_mux_policy.c
 *
 * DnsMux Policy — Implementation.
 *
 * اولویت‌بندی:
 *   1. Domain DNS  (specific)
 *   2. Port DNS    (specific)
 *   3. Game Range  → auto best
 *   4. Whitelist   → auto best
 *   5. Default     → calibration best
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
#include "config/dns_mux/windivert_dns_mux_policy.h"

/* ★ از calibration ماژول (هنوز ساخته نشده) */
extern UINT32 DnsMuxCalibBestDns(VOID);
extern BOOL   DnsMuxCalibIsReady(VOID);

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static const DNSMUX_CONFIG *g_cfg = NULL;
static CRITICAL_SECTION    g_policy_lock;
static volatile LONG       g_policy_inited = 0;
static volatile LONG       g_split_view    = 0;

/* Port Lock table (برای learning) */
static DNSMUX_PORT_LOCK    g_port_locks[DNSMUX_PORT_LOCK_MAX];

/* Stats */
static volatile LONG64 g_st_decisions = 0;
static volatile LONG64 g_st_tunnels   = 0;
static volatile LONG64 g_st_directs   = 0;
static volatile LONG64 g_st_blocks    = 0;
static volatile LONG64 g_st_game_hits = 0;

/* ═══════════════════════════════════════════════════════════
 *  HELPERS
 * ═══════════════════════════════════════════════════════════ */
static BOOL policy_str_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle) return FALSE;
    if (!*needle) return TRUE;

    size_t nl = strlen(needle);

    while (*haystack) {
        BOOL match = TRUE;
        for (size_t i = 0; i < nl; i++) {
            char a = haystack[i];
            char b = needle[i];
            if (!a) { match = FALSE; break; }
            if (a >= 'A' && a <= 'Z') a = a - 'A' + 'a';
            if (b >= 'A' && b <= 'Z') b = b - 'A' + 'a';
            if (a != b) { match = FALSE; break; }
        }
        if (match) return TRUE;
        haystack++;
    }
    return FALSE;
}

static BOOL policy_str_ends_with_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle) return FALSE;
    size_t hl = strlen(haystack);
    size_t nl = strlen(needle);
    if (nl > hl) return FALSE;

    const char *h = haystack + hl - nl;
    for (size_t i = 0; i < nl; i++) {
        char a = h[i], b = needle[i];
        if (a >= 'A' && a <= 'Z') a = a - 'A' + 'a';
        if (b >= 'A' && b <= 'Z') b = b - 'A' + 'a';
        if (a != b) return FALSE;
    }
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxPolicyInit(const DNSMUX_CONFIG *cfg)
{
    if (InterlockedCompareExchange(&g_policy_inited, 1, 0) != 0)
        return TRUE;

    if (!cfg) {
        InterlockedExchange(&g_policy_inited, 0);
        return FALSE;
    }

    InitializeCriticalSection(&g_policy_lock);
    ZeroMemory(g_port_locks, sizeof(g_port_locks));
    g_cfg = cfg;

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-POLICY init: rules=%u portdns=%u gamedom=%u gamerange=%u\n",
        cfg->DomainDnsCount, cfg->PortDnsCount,
        cfg->GameDomainCount, cfg->GameRangeCount);

    return TRUE;
}

VOID DnsMuxPolicyShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_policy_inited, 0, 0))
        return;

    DnsMuxPolicyLogStats();

    EnterCriticalSection(&g_policy_lock);
    g_cfg = NULL;
    LeaveCriticalSection(&g_policy_lock);

    DeleteCriticalSection(&g_policy_lock);
    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-POLICY shutdown\n");
}

BOOL DnsMuxPolicyReload(const DNSMUX_CONFIG *cfg)
{
    if (!CAP_ON(CAP_HOT_RELOAD)) return FALSE;
    if (!cfg || !InterlockedCompareExchange(&g_policy_inited, 0, 0))
        return FALSE;

    EnterCriticalSection(&g_policy_lock);
    g_cfg = cfg;
    LeaveCriticalSection(&g_policy_lock);

    CAP_LOG(CAP_HOT_RELOAD,
            "policy reloaded: %u game domains, %u game ranges\n",
            cfg->GameDomainCount, cfg->GameRangeCount);
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  QUICK CHECKS
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxPolicyIsWhitelisted(const char *domain)
{
    if (!domain) return FALSE;
    if (!CAP_ON(CAP_DOMAIN_WHITELIST)) return TRUE;   /* اگه خاموش، همه مجاز */

    if (!g_cfg || !g_cfg->WebWhitelistCount) return TRUE;  /* لیست خالی = همه مجاز */

    for (UINT32 i = 0; i < g_cfg->WebWhitelistCount; i++) {
        const char *w = g_cfg->WebWhitelist[i];
        if (!w[0]) continue;
        if (policy_str_contains_ci(domain, w)) {
            CAP_HIT(CAP_DOMAIN_WHITELIST);
            return TRUE;
        }
    }

    CAP_MISS(CAP_DOMAIN_WHITELIST);
    return FALSE;
}

BOOL DnsMuxPolicyIsBlacklisted(const char *domain)
{
    if (!domain) return FALSE;
    if (!CAP_ON(CAP_DOMAIN_BLACKLIST)) return FALSE;

    if (!g_cfg || !g_cfg->WebBlacklistCount) return FALSE;

    for (UINT32 i = 0; i < g_cfg->WebBlacklistCount; i++) {
        const char *b = g_cfg->WebBlacklist[i];
        if (!b[0]) continue;
        if (policy_str_contains_ci(domain, b)) {
            CAP_HIT(CAP_DOMAIN_BLACKLIST);
            CAP_LOG(CAP_DOMAIN_BLACKLIST, "blacklisted: %s\n", domain);
            return TRUE;
        }
    }

    return FALSE;
}

BOOL DnsMuxPolicyIsGameDomain(const char *domain)
{
    if (!domain) return FALSE;
    if (!CAP_ON(CAP_GAME_DOMAIN_LIST)) return FALSE;
    if (!g_cfg || !g_cfg->GameDomainCount) return FALSE;

    for (UINT32 i = 0; i < g_cfg->GameDomainCount; i++) {
        const char *g = g_cfg->GameDomains[i];
        if (!g[0]) continue;
        if (policy_str_contains_ci(domain, g)) {
            CAP_HIT(CAP_GAME_DOMAIN_LIST);
            return TRUE;
        }
    }
    return FALSE;
}

BOOL DnsMuxPolicyIsGamePort(UINT16 port, const char **name_out)
{
    if (name_out) *name_out = NULL;
    if (!CAP_ON(CAP_GAME_PORT_RANGE)) return FALSE;
    if (!g_cfg || !g_cfg->GameRangeCount) return FALSE;

    for (UINT32 i = 0; i < g_cfg->GameRangeCount; i++) {
        const DNSMUX_GAME_RANGE *r = &g_cfg->GameRanges[i];
        if (port >= r->StartPort && port <= r->EndPort) {
            if (name_out) *name_out = r->GameName;
            CAP_HIT(CAP_GAME_PORT_RANGE);
            return TRUE;
        }
    }
    return FALSE;
}

BOOL DnsMuxPolicyIsPortWhitelisted(UINT16 port)
{
    if (!CAP_ON(CAP_PER_PORT_DNS)) return FALSE;
    if (!g_cfg || !g_cfg->PortWhitelistCount) return FALSE;

    for (UINT32 i = 0; i < g_cfg->PortWhitelistCount; i++) {
        if (g_cfg->PortWhitelist[i] == port) return TRUE;
    }
    return FALSE;
}

BOOL DnsMuxPolicyIsIpWhitelisted(UINT32 ip_be)
{
    if (!g_cfg || !g_cfg->IpWhitelistCount) return FALSE;

    for (UINT32 i = 0; i < g_cfg->IpWhitelistCount; i++) {
        if (g_cfg->IpWhitelist[i] == ip_be) return TRUE;
    }
    return FALSE;
}

/* ═══════════════════════════════════════════════════════════
 *  DNS SELECTION
 * ═══════════════════════════════════════════════════════════ */
UINT32 DnsMuxPolicyPickDnsForDomain(const char *domain)
{
    if (!domain) return 0xFFFFFFFF;
    if (!CAP_ON(CAP_PER_DOMAIN_DNS)) return 0xFFFFFFFF;
    if (!g_cfg || !g_cfg->DomainDnsCount) return 0xFFFFFFFF;

    for (UINT32 i = 0; i < g_cfg->DomainDnsCount; i++) {
        const DNSMUX_DOMAIN_DNS *d = &g_cfg->DomainDns[i];
        if (!d->Domain[0]) continue;
        if (policy_str_contains_ci(domain, d->Domain)) {
            UINT32 idx = d->DnsIdx;
            if (idx > 0 && idx <= g_cfg->ServerCount)
                idx = idx - 1;   /* 1-based → 0-based */
            else if (idx >= g_cfg->ServerCount)
                continue;
            CAP_HIT(CAP_PER_DOMAIN_DNS);
            CAP_LOG(CAP_PER_DOMAIN_DNS, "domain match: %s -> dns[%u]\n",
                    domain, idx);
            return idx;
        }
    }
    return 0xFFFFFFFF;
}

UINT32 DnsMuxPolicyPickDnsForPort(UINT16 port)
{
    if (!CAP_ON(CAP_PER_PORT_DNS)) return 0xFFFFFFFF;
    if (!g_cfg || !g_cfg->PortDnsCount) return 0xFFFFFFFF;

    for (UINT32 i = 0; i < g_cfg->PortDnsCount; i++) {
        const DNSMUX_PORT_DNS *p = &g_cfg->PortDns[i];
        if (p->Port != port) continue;

        /* idx=0 → auto best */
        if (p->DnsIdx == 0) return 0xFFFFFFFF;

        UINT32 idx = p->DnsIdx;
        if (idx > g_cfg->ServerCount) continue;
        idx = idx - 1;   /* 1-based → 0-based */

        CAP_HIT(CAP_PER_PORT_DNS);
        CAP_LOG(CAP_PER_PORT_DNS, "port %u -> dns[%u]\n", port, idx);
        return idx;
    }
    return 0xFFFFFFFF;
}

UINT32 DnsMuxPolicyPickBestDns(VOID)
{
    if (!CAP_ON(CAP_SCORE_SELECTION)) return 0;
    if (!g_cfg || g_cfg->ServerCount == 0) return 0xFFFFFFFF;

    /* ─── از calibration بگیر ─── */
    if (DnsMuxCalibIsReady()) {
        UINT32 idx = DnsMuxCalibBestDns();
        if (idx < g_cfg->ServerCount) {
            CAP_HIT(CAP_SCORE_SELECTION);
            return idx;
        }
    }

    /* ─── fallback: اولین DNS با اولویت بالا ─── */
    UINT32 best_idx = 0xFFFFFFFF;
    UINT32 best_pri = 0xFFFFFFFF;

    for (UINT32 i = 0; i < g_cfg->ServerCount; i++) {
        if (g_cfg->Servers[i].Priority < best_pri) {
            best_pri = g_cfg->Servers[i].Priority;
            best_idx = i;
        }
    }

    return (best_idx == 0xFFFFFFFF) ? 0 : best_idx;
}

/* ═══════════════════════════════════════════════════════════
 *  PORT LOCK (learning)
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxPolicyPortLockStore(UINT16 port, UINT32 dns_idx)
{
    if (!g_cfg || dns_idx >= g_cfg->ServerCount) return;

    EnterCriticalSection(&g_policy_lock);

    /* ─── جستجوی existing ─── */
    DNSMUX_PORT_LOCK *slot = NULL;
    for (UINT32 i = 0; i < DNSMUX_PORT_LOCK_MAX; i++) {
        if (g_port_locks[i].Valid && g_port_locks[i].Port == port) {
            slot = &g_port_locks[i];
            break;
        }
    }

    /* ─── جای خالی ─── */
    if (!slot) {
        for (UINT32 i = 0; i < DNSMUX_PORT_LOCK_MAX; i++) {
            if (!g_port_locks[i].Valid) {
                slot = &g_port_locks[i];
                break;
            }
        }
    }

    if (slot) {
        slot->Port = port;
        slot->DnsIdx = dns_idx;
        slot->LastSuccessAt = GetTickCount();
        InterlockedExchange(&slot->Valid, 1);
    }

    LeaveCriticalSection(&g_policy_lock);
}

BOOL DnsMuxPolicyPortLockLookup(UINT16 port, UINT32 *dns_idx_out)
{
    if (dns_idx_out) *dns_idx_out = 0xFFFFFFFF;
    if (!port || !dns_idx_out) return FALSE;
    if (!InterlockedCompareExchange(&g_policy_inited, 0, 0)) return FALSE;

    BOOL found = FALSE;

    EnterCriticalSection(&g_policy_lock);
    for (UINT32 i = 0; i < DNSMUX_PORT_LOCK_MAX; i++) {
        if (g_port_locks[i].Valid && g_port_locks[i].Port == port) {
            *dns_idx_out = g_port_locks[i].DnsIdx;
            found = TRUE;
            break;
        }
    }
    LeaveCriticalSection(&g_policy_lock);

    return found;
}

/* ═══════════════════════════════════════════════════════════
 *  SPLIT-HORIZON
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxPolicySetSplitView(UINT32 view_id)
{
    if (!CAP_ON(CAP_SPLIT_HORIZON)) return;
    InterlockedExchange(&g_split_view, (LONG)view_id);
    CAP_LOG(CAP_SPLIT_HORIZON, "view set to %u\n", view_id);
}

UINT32 DnsMuxPolicyGetSplitView(VOID)
{
    return (UINT32)InterlockedCompareExchange(&g_split_view, 0, 0);
}

/* ═══════════════════════════════════════════════════════════
 *  MAIN EVALUATION — اولویت‌بندی
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxPolicyEvaluate(const char *domain, UINT16 port,
                           DNSMUX_POLICY_RESULT *out)
{
    if (!out) return FALSE;
    if (!InterlockedCompareExchange(&g_policy_inited, 0, 0)) return FALSE;

    ZeroMemory(out, sizeof(*out));
    out->DnsIdx = 0xFFFFFFFF;
    out->Action = ROUTE_DIRECT;
    out->Source = POLICY_SRC_NONE;
    out->Reason = "none";

    if (!g_cfg || g_cfg->ServerCount == 0) {
        out->Reason = "no_dns_servers";
        return FALSE;
    }

    InterlockedIncrement64(&g_st_decisions);

    /* ═══ اولویت ۰: blacklist ═══ */
    if (domain && DnsMuxPolicyIsBlacklisted(domain)) {
        out->Action = ROUTE_BLOCK;
        out->Reason = "blacklist";
        InterlockedIncrement64(&g_st_blocks);
        CAP_HIT(CAP_DOMAIN_BLACKLIST);
        return TRUE;
    }

    /* ═══ چک گیم ═══ */
    const char *game_name = NULL;
    BOOL is_game_domain = domain ? DnsMuxPolicyIsGameDomain(domain) : FALSE;
    BOOL is_game_port   = port   ? DnsMuxPolicyIsGamePort(port, &game_name) : FALSE;
    BOOL is_game = is_game_domain || is_game_port;

    out->IsGame = is_game;
    out->GameName = game_name;

    if (is_game) {
        InterlockedIncrement64(&g_st_game_hits);
    }

    /* ═══ اولویت ۱: Domain DNS ═══ */
    if (CAP_ON(CAP_POLICY_PRECEDENCE)) {
        UINT32 idx = DnsMuxPolicyPickDnsForDomain(domain);
        if (idx != 0xFFFFFFFF) {
            out->DnsIdx = idx;
            out->Source = POLICY_SRC_DOMAIN_DNS;
            out->Reason = "domain_match";
            out->Action = ROUTE_TUNNEL;
            InterlockedIncrement64(&g_st_tunnels);
            return TRUE;
        }
    }

    /* ═══ اولویت ۲: Port DNS ═══ */
    UINT32 port_idx = DnsMuxPolicyPickDnsForPort(port);
    if (port_idx != 0xFFFFFFFF) {
        out->DnsIdx = port_idx;
        out->Source = POLICY_SRC_PORT_DNS;
        out->Reason = "port_match";
        out->Action = is_game ? ROUTE_TUNNEL : ROUTE_DIRECT;
        if (is_game) InterlockedIncrement64(&g_st_tunnels);
        else         InterlockedIncrement64(&g_st_directs);
        return TRUE;
    }

    /* ═══ اولویت ۳: Game Port Range ═══ */
    if (is_game_port) {
        out->DnsIdx = DnsMuxPolicyPickBestDns();
        out->Source = POLICY_SRC_GAME_RANGE;
        out->Reason = "game_port_range";
        out->Action = ROUTE_TUNNEL;
        InterlockedIncrement64(&g_st_tunnels);
        return TRUE;
    }

    /* ═══ اولویت ۴: Whitelist ═══ */
    if (domain && DnsMuxPolicyIsWhitelisted(domain)) {
        out->DnsIdx = DnsMuxPolicyPickBestDns();
        out->Source = POLICY_SRC_WHITELIST;
        out->Reason = "whitelist";
        out->Action = ROUTE_DIRECT;
        InterlockedIncrement64(&g_st_directs);
        return TRUE;
    }

    /* ═══ اولویت ۵: Default ═══ */
    out->DnsIdx = DnsMuxPolicyPickBestDns();
    out->Source = POLICY_SRC_AUTO_BEST;
    out->Reason = "default_best";
    out->Action = ROUTE_DIRECT;
    InterlockedIncrement64(&g_st_directs);

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxPolicyGetStats(UINT64 *decisions, UINT64 *tunnels,
                           UINT64 *directs, UINT64 *blocks)
{
    if (decisions) *decisions = (UINT64)g_st_decisions;
    if (tunnels)   *tunnels   = (UINT64)g_st_tunnels;
    if (directs)   *directs   = (UINT64)g_st_directs;
    if (blocks)    *blocks    = (UINT64)g_st_blocks;
}

VOID DnsMuxPolicyLogStats(VOID)
{
    WdxControlLogAt(CC_LOG_INFO,
        "════════ DNSMUX POLICY STATS ════════\n");
    WdxControlLogAt(CC_LOG_INFO,
        "  decisions=%lld game_hits=%lld\n",
        (long long)g_st_decisions,
        (long long)g_st_game_hits);
    WdxControlLogAt(CC_LOG_INFO,
        "  tunnels=%lld directs=%lld blocks=%lld\n",
        (long long)g_st_tunnels,
        (long long)g_st_directs,
        (long long)g_st_blocks);
    WdxControlLogAt(CC_LOG_INFO,
        "════════ END POLICY STATS ════════\n");
}