/*
 * windivert_dns_mux.c
 *
 * Compatibility bridge — forwards to new modular DnsMux.
 *
 * ★ حذف کامل:
 *   - g_cache[]           → الان در dns_mux_cache.c
 *   - g_servers[]         → الان در dns_mux_calibration.c
 *   - g_locks[]           → الان در dns_mux_policy.c
 *   - g_fails[]           → الان در dns_mux_resolver.c
 *   - g_rot[]             → حذف (توسط policy)
 *   - g_ip_src[]          → حذف (توسط cache)
 *   - SQLite code         → stubs
 *   - DNS query sockets   → الان در dns_mux_resolver.c
 *   - Calibration/ping    → الان در dns_mux_calibration.c
 *
 * این فایل فقط نام‌های قدیمی رو به API جدید map می‌کنه.
 * بدون هیچ منطق.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "windivert_dns_mux.h"
#include "config/windivert_control_center.h"
#include "config/dns_mux/windivert_dns_mux_core.h"
#include "config/dns_mux/windivert_dns_mux_cache.h"
#include "config/dns_mux/windivert_dns_mux_policy.h"
#include "config/dns_mux/windivert_dns_mux_resolver.h"
#include "config/dns_mux/windivert_dns_mux_calibration.h"

#pragma comment(lib, "ws2_32.lib")


/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxInit(const char *ini_path)
{
    WdxControlLogAt(CC_LOG_INFO,
        "[DNSMUX-BRIDGE] Init → DnsMuxCoreInit\n");
    return DnsMuxCoreInit(ini_path);
}

BOOL DnsMuxInitWithDb(const char *ini_path, const DNSMUX_DB_CONFIG *db_config)
{
    (void)db_config;   /* SQLite not integrated — CoreInit handles everything */
    return DnsMuxCoreInit(ini_path);
}

VOID DnsMuxShutdown(VOID)
{
    WdxControlLogAt(CC_LOG_INFO,
        "[DNSMUX-BRIDGE] Shutdown → DnsMuxCoreShutdown\n");
    DnsMuxCoreShutdown();
}

VOID DnsMuxStartupPing(VOID)
{
    /* ★ Calibration حالا در DnsMuxCoreInit انجام میشه (یک بار) */
    WdxControlLogAt(CC_LOG_INFO,
        "[DNSMUX-BRIDGE] StartupPing skipped (calibration in CoreInit)\n");
}


/* ═══════════════════════════════════════════════════════════
 *  QUERY
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxQueryDomainEx(const char *domain, UINT16 port,
                          UINT32 *ips_out, UINT32 *ip_count_out)
{
    UINT32 ttl = 300;
    return DnsMuxResolveDomain(domain, port, ips_out, ip_count_out, &ttl);
}

BOOL DnsMuxQueryDomain(const char *domain,
                        UINT32 *ips_out, UINT32 *ip_count_out)
{
    return DnsMuxQueryDomainEx(domain, 0, ips_out, ip_count_out);
}


/* ═══════════════════════════════════════════════════════════
 *  ROUTE
 * ═══════════════════════════════════════════════════════════ */
DNSMUX_ROUTE_ACTION DnsMuxEvaluateRoute(
    UINT32 src_ip, UINT32 dst_ip,
    UINT16 src_port, UINT16 dst_port,
    UINT8  protocol, UINT32 *out_dns_idx)
{
    (void)src_ip; (void)dst_ip; (void)src_port; (void)protocol;

    if (out_dns_idx) *out_dns_idx = 0xFFFFFFFF;

    DNSMUX_POLICY_RESULT pr;
    if (DnsMuxPolicyEvaluate(NULL, dst_port, &pr)) {
        if (out_dns_idx) *out_dns_idx = pr.DnsIdx;
        return pr.Action;
    }

    return ROUTE_DIRECT;
}


/* ═══════════════════════════════════════════════════════════
 *  WHITELIST
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxIsWebWhitelisted(const char *domain)
{
    return DnsMuxPolicyIsWhitelisted(domain);
}

BOOL DnsMuxIsPortWhitelisted(UINT16 port)
{
    return DnsMuxPolicyIsPortWhitelisted(port);
}

BOOL DnsMuxIsIpWhitelisted(UINT32 ip_net_order)
{
    return DnsMuxPolicyIsIpWhitelisted(ip_net_order);
}


/* ═══════════════════════════════════════════════════════════
 *  HOOKS (Learning — handled internally by resolver/policy)
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxNoteSuccess(UINT32 ip, UINT16 port)
{
    (void)ip; (void)port;
    /* ★ Resolver خودش success رو ثبت میکنه
     *   Policy خودش port lock رو یاد می‌گیره */
}

VOID DnsMuxNoteFail(UINT32 ip, UINT16 port)
{
    (void)ip; (void)port;
    /* ★ Resolver خودش fail رو ثبت میکنه */
}


/* ═══════════════════════════════════════════════════════════
 *  FRAGMENT
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxFragmentPacket(BYTE *packet, UINT packet_len,
                           void *addr, void *w_handle)
{
    DNSMUX_CONFIG *cfg = DnsMuxCoreGetConfig();
    if (!cfg) return FALSE;

    return DnsMuxResolverFragment(packet, packet_len,
                                   cfg->FragmentSize,
                                   cfg->FragmentSynOnly,
                                   addr, w_handle);
}


/* ═══════════════════════════════════════════════════════════
 *  CACHE CONTROL
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxInvalidateByIp(UINT32 ip_net_order)
{
    DnsMuxCacheInvalidateByIp(ip_net_order);
}

VOID DnsMuxReset(VOID)
{
    DnsMuxCacheFlush();
}


/* ═══════════════════════════════════════════════════════════
 *  SAVE / LOAD
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxSave(VOID)
{
    DNSMUX_CONFIG *cfg = DnsMuxCoreGetConfig();
    if (!cfg || !cfg->IniDir[0]) return;

    char path[MAX_PATH * 2];
    _snprintf_s(path, sizeof(path), _TRUNCATE,
                "%s\\dns_cache.bin", cfg->IniDir);

    DnsMuxCacheSaveToDisk(path);
}

VOID DnsMuxLoad(VOID)
{
    DNSMUX_CONFIG *cfg = DnsMuxCoreGetConfig();
    if (!cfg || !cfg->IniDir[0]) return;

    char path[MAX_PATH * 2];
    _snprintf_s(path, sizeof(path), _TRUNCATE,
                "%s\\dns_cache.bin", cfg->IniDir);

    DnsMuxCacheLoadFromDisk(path);
}


/* ═══════════════════════════════════════════════════════════
 *  STATS — aggregate از ماژول‌ها
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxGetStats(DNSMUX_STATS *out)
{
    if (!out) return;
    ZeroMemory(out, sizeof(*out));

    /* ─── Cache ─── */
    DNSMUX_CACHE_STATS cs;
    DnsMuxCacheGetStats(&cs);
    out->CacheHits   = cs.Hits;
    out->CacheMisses = cs.Misses;

    /* ─── Resolver ─── */
    DNSMUX_RESOLVER_STATS rs;
    DnsMuxResolverGetStats(&rs);
    out->TotalQueries   = rs.UdpQueries + rs.TcpQueries;
    out->ServersQueried = rs.TotalSuccess;
    out->Timeouts       = rs.Timeouts;
    out->Failovers      = rs.Failovers;
    out->FragmentsSent  = rs.Fragmented;

    /* ─── Policy ─── */
    UINT64 decisions = 0, tunnels = 0, directs = 0, blocks = 0;
    DnsMuxPolicyGetStats(&decisions, &tunnels, &directs, &blocks);
    out->RoutedTunnel = tunnels;
    out->RoutedDirect = directs;
}


/* ═══════════════════════════════════════════════════════════
 *  DB API — stubs (SQLite not integrated)
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxDbOpen(const char *db_path, DNSMUX_DB_HANDLE *handle)
{ (void)db_path; (void)handle; return FALSE; }

VOID DnsMuxDbClose(DNSMUX_DB_HANDLE *handle)
{ (void)handle; }

BOOL DnsMuxDbCompact(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbBackup(const char *backup_path)
{ (void)backup_path; return FALSE; }

BOOL DnsMuxDbSaveAll(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbLoadAll(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbSaveCache(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbLoadCache(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbSaveLocks(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbLoadLocks(DNSMUX_DB_HANDLE *handle)
{ (void)handle; return FALSE; }

BOOL DnsMuxDbGetDomainLock(const char *domain, UINT32 *dns_idx)
{ (void)domain; (void)dns_idx; return FALSE; }

BOOL DnsMuxDbSetDomainLock(const char *domain, UINT32 dns_idx)
{ (void)domain; (void)dns_idx; return FALSE; }

BOOL DnsMuxDbRemoveDomainLock(const char *domain)
{ (void)domain; return FALSE; }

UINT32 DnsMuxDbGetLockCount(VOID)
{ return 0; }

BOOL DnsMuxDbGetCachedIps(const char *domain, UINT32 *ips, UINT32 *count)
{ (void)domain; (void)ips; (void)count; return FALSE; }

BOOL DnsMuxDbSetCachedIps(const char *domain, const UINT32 *ips,
                           UINT32 count, UINT32 ttl)
{ (void)domain; (void)ips; (void)count; (void)ttl; return FALSE; }

BOOL DnsMuxDbRemoveCachedEntry(const char *domain)
{ (void)domain; return FALSE; }

UINT32 DnsMuxDbGetCacheCount(VOID)
{ return 0; }

BOOL DnsMuxDbSetEventCallback(DNSMUX_DB_EVENT_CALLBACK callback, void *user_data)
{ (void)callback; (void)user_data; return FALSE; }

VOID DnsMuxDbNotifyEvent(UINT32 event_type, const char *domain, UINT32 dns_idx)
{ (void)event_type; (void)domain; (void)dns_idx; }

BOOL DnsMuxDbStartAutoSync(UINT32 interval_ms)
{ (void)interval_ms; return FALSE; }

VOID DnsMuxDbStopAutoSync(VOID)
{ }

BOOL DnsMuxDbCleanupExpired(VOID)
{ return FALSE; }

BOOL DnsMuxDbOptimize(VOID)
{ return FALSE; }

UINT64 DnsMuxDbGetSize(VOID)
{ return 0; }

BOOL DnsMuxDbCheckIntegrity(VOID)
{ return FALSE; }