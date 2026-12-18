/*
 * windivert_dns_mux_cache.h
 *
 * DnsMux Cache — Domain→IP cache with RRset awareness, negative cache,
 *                 stale fallback, memory budget, persistence.
 *
 * این تنها Cache سیستمه. windivert_dns_cache.c از این استفاده میکنه.
 */

#ifndef __WINDIVERT_DNS_MUX_CACHE_H
#define __WINDIVERT_DNS_MUX_CACHE_H

#include <windows.h>
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  LIMITS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_CACHE_MAX_ENTRIES   4096
#define DNSMUX_CACHE_MAX_RRSET     8
#define DNSMUX_CACHE_MAX_DOMAIN    256
#define DNSMUX_CACHE_MIN_TTL       30
#define DNSMUX_CACHE_MAX_TTL       86400   /* 24 ساعت */
#define DNSMUX_CACHE_DEFAULT_SIZE  (4 * 1024 * 1024)   /* 4 MB budget */

/* ═══════════════════════════════════════════════════════════
 *  ENTRY FLAGS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_CEF_VALID       0x0001
#define DNSMUX_CEF_NEGATIVE    0x0002   /* NXDOMAIN / NODATA */
#define DNSMUX_CEF_CNAME       0x0004
#define DNSMUX_CEF_STALE       0x0008   /* منقضی شده ولی قابل استفاده */
#define DNSMUX_CEF_LOCKED      0x0010   /* در حال query (stampede) */
#define DNSMUX_CEF_GAME        0x0020   /* دامنه گیم */
#define DNSMUX_CEF_PERSIST     0x0040   /* باید ذخیره بشه */

/* ═══════════════════════════════════════════════════════════
 *  CACHE ENTRY
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_CACHE_ENTRY {
    char             Domain[DNSMUX_CACHE_MAX_DOMAIN];
    UINT32           DomainHash;
    UINT32           IPv4[DNSMUX_CACHE_MAX_RRSET];
    UINT32           IPv4Count;
    UINT32           TTL;
    UINT64           InsertedMs;
    UINT64           ExpireMs;
    UINT64           StaleUntilMs;
    UINT32           QueryId;
    UINT8            Flags;
    UINT8            Padding[3];
    volatile LONG64  HitCount;
    volatile LONG    Lock;          /* برای stampede protection */
    volatile LONG    Active;
} DNSMUX_CACHE_ENTRY;

/* ═══════════════════════════════════════════════════════════
 *  CACHE STATS
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_CACHE_STATS {
    UINT64 Hits;
    UINT64 Misses;
    UINT64 Inserts;
    UINT64 Expired;
    UINT64 Evicted;
    UINT64 StaleHits;
    UINT64 NegativeHits;
    UINT64 StampedePrevented;
    UINT64 Coalesced;
    UINT64 PersistSaves;
    UINT64 PersistLoads;
    UINT64 PersistErrors;
    UINT64 MemoryUsedBytes;
    UINT64 Entries;
} DNSMUX_CACHE_STATS;

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCacheInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxCacheShutdown(VOID);

/* ═══════════════════════════════════════════════════════════
 *  CORE LOOKUP / INSERT
 * ═══════════════════════════════════════════════════════════ */

/* ─── Lookup — فقط active ─── */
BOOL DnsMuxCacheLookup(const char *domain,
                       UINT32 *ips_out, UINT32 *ip_count_out,
                       UINT32 *ttl_out);

/* ─── Lookup با stale fallback ─── */
BOOL DnsMuxCacheLookupStale(const char *domain,
                             UINT32 *ips_out, UINT32 *ip_count_out,
                             UINT32 *ttl_out, BOOL *is_stale_out);

/* ─── Insert ─── */
VOID DnsMuxCacheInsert(const char *domain,
                        const UINT32 *ips, UINT32 ip_count,
                        UINT32 ttl, BOOL is_game_domain);

/* ─── Insert negative (NXDOMAIN/NODATA) ─── */
VOID DnsMuxCacheInsertNegative(const char *domain, UINT32 negative_ttl);

/* ─── Invalidate ─── */
VOID DnsMuxCacheInvalidate(const char *domain);
VOID DnsMuxCacheInvalidateByIp(UINT32 ip_be);
VOID DnsMuxCacheFlush(VOID);

/* ═══════════════════════════════════════════════════════════
 *  STAMPEDE PROTECTION
 * ═══════════════════════════════════════════════════════════ */

/* ─── تلاش برای گرفتن قفل query برای یه دامنه ───
 * return TRUE = این thread باید query کنه
 *        FALSE = thread دیگه‌ای در حال query هست
 */
BOOL DnsMuxCacheTryLock(const char *domain);

/* ─── آزاد کردن قفل ─── */
VOID DnsMuxCacheUnlock(const char *domain);

/* ─── ثبت coalescing ─── */
VOID DnsMuxCacheNoteCoalesced(VOID);

/* ═══════════════════════════════════════════════════════════
 *  MEMORY MANAGEMENT
 * ═══════════════════════════════════════════════════════════ */

/* ─── بررسی و آزادسازی حافظه ─── */
VOID DnsMuxCacheMemoryBudget(VOID);

/* ─── پاکسازی entryهای منقضی ─── */
VOID DnsMuxCacheCleanupExpired(VOID);

/* ─── اندازه تقریبی حافظه ─── */
UINT64 DnsMuxCacheMemoryUsage(VOID);

/* ─── تعداد entryهای فعال ─── */
UINT32 DnsMuxCacheCount(VOID);

/* ═══════════════════════════════════════════════════════════
 *  PERSISTENCE (اختیاری)
 * ═══════════════════════════════════════════════════════════ */

/* ─── ذخیره روی دیسک ─── */
BOOL DnsMuxCacheSaveToDisk(const char *path);

/* ─── بارگذاری از دیسک ─── */
BOOL DnsMuxCacheLoadFromDisk(const char *path);

/* ─── اعتبارسنجی داده ذخیره‌شده ─── */
BOOL DnsMuxCacheValidatePersist(const void *data, UINT32 size);

/* ═══════════════════════════════════════════════════════════
 *  OS CACHE FLUSH (یک بار در startup)
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCacheFlushOS(VOID);

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCacheGetStats(DNSMUX_CACHE_STATS *out);
VOID DnsMuxCacheResetStats(VOID);
VOID DnsMuxCacheLogStats(VOID);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_CACHE_H */