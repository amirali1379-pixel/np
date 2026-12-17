/*
 * windivert_dns_mux.h
 *
 * Compatibility shim — deprecated monolithic interface.
 *
 * ★ همه typeها و API در ماژول‌های جدید هستن:
 *   - config/dns_mux/windivert_dns_mux_core.h
 *   - config/dns_mux/windivert_dns_mux_cache.h
 *   - config/dns_mux/windivert_dns_mux_policy.h
 *   - config/dns_mux/windivert_dns_mux_resolver.h
 *   - config/dns_mux/windivert_dns_mux_calibration.h
 *
 * این فایل فقط برای backward compatibility نگه داشته شده.
 */

#ifndef __WINDIVERT_DNS_MUX_H
#define __WINDIVERT_DNS_MUX_H

#include <windows.h>
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  Legacy DB handle (not in new core.h — kept for compat)
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_DB_HANDLE {
    void            *DbPtr;
    BOOL             IsOpen;
    UINT32           Version;
    CRITICAL_SECTION Lock;
} DNSMUX_DB_HANDLE;

typedef VOID (*DNSMUX_DB_EVENT_CALLBACK)(
    UINT32      event_type,
    const char *domain,
    UINT32      dns_idx,
    UINT64      timestamp,
    void       *user_data);

/* ═══════════════════════════════════════════════════════════
 *  Legacy API — bridged to new modular DnsMux
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxInit(const char *ini_path);
BOOL DnsMuxInitWithDb(const char *ini_path, const DNSMUX_DB_CONFIG *db_config);
VOID DnsMuxShutdown(VOID);
VOID DnsMuxStartupPing(VOID);

BOOL DnsMuxQueryDomain(const char *domain, UINT32 *ips_out, UINT32 *ip_count_out);
BOOL DnsMuxQueryDomainEx(const char *domain, UINT16 port,
                          UINT32 *ips_out, UINT32 *ip_count_out);

BOOL DnsMuxIsWebWhitelisted(const char *domain);
BOOL DnsMuxIsPortWhitelisted(UINT16 port);
BOOL DnsMuxIsIpWhitelisted(UINT32 ip_net_order);

VOID DnsMuxNoteSuccess(UINT32 ip, UINT16 port);
VOID DnsMuxNoteFail(UINT32 ip, UINT16 port);

/* ═══════════════════════════════════════════════════════════
 *  ★ FIX — NXDOMAIN detection helpers
 *
 *  این helper‌ها به resolver اجازه می‌دن که قبل از صدا زدن
 *  DnsMuxNoteFail() تشخیص بده که آیا پاسخ یه failure واقعیه
 *  یا فقط یه NXDOMAIN/NODATA معتبره.
 *
 *  ریشه‌ی bug: وقتی سرور DNS یه NXDOMAIN برمی‌گردوند (یعنی
 *  دامنه وجود نداره)، resolver به اشتباه اون رو به عنوان نشانه
 *  خرابی سرور در نظر می‌گرفت و DnsMuxNoteFail رو صدا می‌زد.
 *  این کار باعث می‌شد سرورها به ترتیب BAD بشن و در نهایت
 *  وقتی همه سرورها در cooldown بودن، کوئری‌های DNS بعدی
 *  Drop بشن (NP L3 DROP).
 *
 *  راه‌حل: resolver باید قبل از NoteFail این helper‌ها رو
 *  صدا بزنه. اگه پاسخ NXDOMAIN یا NODATA بود، NoteFail صدا
 *  زده نمی‌شه — فقط cache می‌شه و برمی‌گرده.
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseIsNxDomainResponse(const UINT8 *pkt, UINT pkt_len);
BOOL DnsMuxParseIsServerFailure(const UINT8 *pkt, UINT pkt_len);

DNSMUX_ROUTE_ACTION DnsMuxEvaluateRoute(
    UINT32 src_ip, UINT32 dst_ip,
    UINT16 src_port, UINT16 dst_port,
    UINT8  protocol, UINT32 *out_dns_idx);

BOOL DnsMuxFragmentPacket(BYTE *packet, UINT packet_len,
                           void *addr, void *w_handle);

VOID DnsMuxReset(VOID);
VOID DnsMuxGetStats(DNSMUX_STATS *out);
VOID DnsMuxSave(VOID);
VOID DnsMuxLoad(VOID);
VOID DnsMuxInvalidateByIp(UINT32 ip_net_order);

/* ═══════════════════════════════════════════════════════════
 *  Legacy DB API — stubs (SQLite not integrated yet)
 * ═══════════════════════════════════════════════════════════ */
BOOL   DnsMuxDbOpen(const char *db_path, DNSMUX_DB_HANDLE *handle);
VOID   DnsMuxDbClose(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbCompact(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbBackup(const char *backup_path);
BOOL   DnsMuxDbSaveAll(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbLoadAll(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbSaveCache(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbLoadCache(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbSaveLocks(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbLoadLocks(DNSMUX_DB_HANDLE *handle);
BOOL   DnsMuxDbGetDomainLock(const char *domain, UINT32 *dns_idx);
BOOL   DnsMuxDbSetDomainLock(const char *domain, UINT32 dns_idx);
BOOL   DnsMuxDbRemoveDomainLock(const char *domain);
UINT32 DnsMuxDbGetLockCount(VOID);
BOOL   DnsMuxDbGetCachedIps(const char *domain, UINT32 *ips, UINT32 *count);
BOOL   DnsMuxDbSetCachedIps(const char *domain, const UINT32 *ips,
                             UINT32 count, UINT32 ttl);
BOOL   DnsMuxDbRemoveCachedEntry(const char *domain);
UINT32 DnsMuxDbGetCacheCount(VOID);
BOOL   DnsMuxDbSetEventCallback(DNSMUX_DB_EVENT_CALLBACK callback, void *user_data);
VOID   DnsMuxDbNotifyEvent(UINT32 event_type, const char *domain, UINT32 dns_idx);
BOOL   DnsMuxDbStartAutoSync(UINT32 interval_ms);
VOID   DnsMuxDbStopAutoSync(VOID);
BOOL   DnsMuxDbCleanupExpired(VOID);
BOOL   DnsMuxDbOptimize(VOID);
UINT64 DnsMuxDbGetSize(VOID);
BOOL   DnsMuxDbCheckIntegrity(VOID);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_H */