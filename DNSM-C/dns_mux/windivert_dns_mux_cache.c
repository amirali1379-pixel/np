/*
 * windivert_dns_mux_cache.c
 *
 * DnsMux Cache — Implementation.
 *
 * تنها Cache سیستم. windivert_dns_cache.c فقط از این استفاده میکنه.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "config/windivert_control_center.h"
#include "config/dns_mux/windivert_dns_mux_core.h"
#include "config/dns_mux/windivert_dns_mux_control.h"
#include "config/dns_mux/windivert_dns_mux_cache.h"
#include "config/dns_mux/windivert_dns_mux_persist_time.h"
#include "config/dns_mux/windivert_dns_mux_persist_crc.h"

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static DNSMUX_CACHE_ENTRY  g_cache[DNSMUX_CACHE_MAX_ENTRIES];
static CRITICAL_SECTION    g_cache_lock;
static volatile LONG       g_cache_inited   = 0;
static UINT32              g_cache_size     = DNSMUX_CACHE_MAX_ENTRIES;
static UINT32              g_default_ttl    = 3600;
static UINT32              g_game_ttl       = 7200;
static UINT64              g_memory_budget  = DNSMUX_CACHE_DEFAULT_SIZE;
static volatile LONG       g_os_flushed     = 0;

/* Stats */
static volatile LONG64 g_st_hits            = 0;
static volatile LONG64 g_st_misses          = 0;
static volatile LONG64 g_st_inserts         = 0;
static volatile LONG64 g_st_expired         = 0;
static volatile LONG64 g_st_evicted         = 0;
static volatile LONG64 g_st_stale_hits      = 0;
static volatile LONG64 g_st_negative_hits   = 0;
static volatile LONG64 g_st_stampede        = 0;
static volatile LONG64 g_st_coalesced       = 0;
static volatile LONG64 g_st_persist_saves   = 0;
static volatile LONG64 g_st_persist_loads   = 0;
static volatile LONG64 g_st_persist_errors  = 0;

/* ═══════════════════════════════════════════════════════════
 *  HELPERS
 * ═══════════════════════════════════════════════════════════ */
static __forceinline UINT64 cache_now_ms(VOID)
{
    return GetTickCount64();
}

static UINT32 cache_hash(const char *domain)
{
    UINT32 h = 0x811C9DC5u;
    while (*domain) {
        UINT8 c = (UINT8)*domain++;
        if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        h ^= c;
        h *= 0x01000193u;
    }
    return (h ^ (h >> 16)) % g_cache_size;
}

static BOOL cache_domain_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = ca - 'A' + 'a';
        if (cb >= 'A' && cb <= 'Z') cb = cb - 'A' + 'a';
        if (ca != cb) return FALSE;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static BOOL cache_is_expired(const DNSMUX_CACHE_ENTRY *e)
{
    if (!e || !(e->Flags & DNSMUX_CEF_VALID)) return TRUE;
    return cache_now_ms() > e->ExpireMs;
}

static BOOL cache_is_stale_usable(const DNSMUX_CACHE_ENTRY *e)
{
    if (!e || !(e->Flags & DNSMUX_CEF_VALID)) return FALSE;
    if (!(e->Flags & DNSMUX_CEF_STALE)) return FALSE;
    return cache_now_ms() < e->StaleUntilMs;
}

static void cache_copy_domain(char *dst, size_t dst_cap, const char *src)
{
    size_t i = 0;
    if (!src) { dst[0] = 0; return; }
    while (src[i] && i + 1 < dst_cap) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        dst[i] = c;
        i++;
    }
    dst[i] = 0;
}

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCacheInit(const DNSMUX_CONFIG *cfg)
{
    if (InterlockedCompareExchange(&g_cache_inited, 1, 0) != 0)
        return TRUE;

    InitializeCriticalSection(&g_cache_lock);
    ZeroMemory(g_cache, sizeof(g_cache));

    if (cfg) {
        g_cache_size    = cfg->CacheSize;
        g_default_ttl   = cfg->DefaultTtl;
        g_game_ttl      = cfg->GameTtl;
        if (g_cache_size == 0 ||
            g_cache_size > DNSMUX_CACHE_MAX_ENTRIES)
            g_cache_size = DNSMUX_CACHE_MAX_ENTRIES;
        if (g_default_ttl < DNSMUX_CACHE_MIN_TTL) g_default_ttl = 300;
        if (g_game_ttl < g_default_ttl) g_game_ttl = g_default_ttl * 2;
    }

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-CACHE init: size=%u default_ttl=%u game_ttl=%u budget=%llu\n",
        g_cache_size, g_default_ttl, g_game_ttl,
        (unsigned long long)g_memory_budget);

    /* ★ CAP 27: OS cache flush — فقط یک بار */
    if (cfg && cfg->FlushDnsOnStartup) {
        DnsMuxCacheFlushOS();
    }

    /* Load the optional persistent cache after the in-memory table is ready. */
    if (cfg && CAP_ON(CAP_PERSISTENT_CACHE) && cfg->IniDir[0]) {
        char path[MAX_PATH * 2];
        _snprintf_s(path, sizeof(path), _TRUNCATE,
                    "%s\\dns_cache.bin", cfg->IniDir);
        DnsMuxCacheLoadFromDisk(path);
    }

    return TRUE;
}

VOID DnsMuxCacheShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0))
        return;

    /* ★ CAP 20: ذخیره روی دیسک */
    if (CAP_ON(CAP_PERSISTENT_CACHE)) {
        DNSMUX_CONFIG *cfg = DnsMuxCoreGetConfig();
        if (cfg && cfg->IniDir[0]) {
            char path[MAX_PATH * 2];
            _snprintf_s(path, sizeof(path), _TRUNCATE,
                        "%s\\dns_cache.bin", cfg->IniDir);
            DnsMuxCacheSaveToDisk(path);
        }
    }

    DnsMuxCacheLogStats();

    EnterCriticalSection(&g_cache_lock);
    ZeroMemory(g_cache, sizeof(g_cache));
    LeaveCriticalSection(&g_cache_lock);

    DeleteCriticalSection(&g_cache_lock);
    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CACHE shutdown\n");
}

/* ═══════════════════════════════════════════════════════════
 *  LOOKUP
 * ═══════════════════════════════════════════════════════════ */
static DNSMUX_CACHE_ENTRY *cache_find_locked(const char *domain)
{
    UINT32 h = cache_hash(domain);
    UINT32 probe_count = g_cache_size < 16 ? g_cache_size : 16;
    for (UINT32 i = 0; i < probe_count; i++) {
        DNSMUX_CACHE_ENTRY *e = &g_cache[(h + i) % g_cache_size];
        if (!(e->Flags & DNSMUX_CEF_VALID)) continue;
        if (cache_domain_eq(e->Domain, domain)) return e;
    }
    return NULL;
}

BOOL DnsMuxCacheLookup(const char *domain,
                       UINT32 *ips_out, UINT32 *ip_count_out,
                       UINT32 *ttl_out)
{
    if (!domain || !ips_out || !ip_count_out) return FALSE;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return FALSE;

    BOOL found = FALSE;

    EnterCriticalSection(&g_cache_lock);
    DNSMUX_CACHE_ENTRY *e = cache_find_locked(domain);

    if (e && !cache_is_expired(e)) {
        /* ★ CAP 55: negative cache */
        if (e->Flags & DNSMUX_CEF_NEGATIVE) {
            CAP_HIT(CAP_NEGATIVE_CACHE);
            *ip_count_out = 0;
            *ttl_out = (UINT32)((e->ExpireMs - cache_now_ms()) / 1000);
            if (*ttl_out == 0) *ttl_out = 1;
            InterlockedIncrement64(&e->HitCount);
            InterlockedIncrement64(&g_st_negative_hits);
            found = TRUE;
        } else if (e->IPv4Count > 0) {
            for (UINT32 i = 0; i < e->IPv4Count; i++)
                ips_out[i] = e->IPv4[i];
            *ip_count_out = e->IPv4Count;
            *ttl_out = (UINT32)((e->ExpireMs - cache_now_ms()) / 1000);
            if (*ttl_out == 0) *ttl_out = 1;
            InterlockedIncrement64(&e->HitCount);
            found = TRUE;
        }
    }

    LeaveCriticalSection(&g_cache_lock);

    if (found) {
        InterlockedIncrement64(&g_st_hits);
        CAP_HIT(CAP_HITMISS_COUNTER);
        CAP_LOG(CAP_HITMISS_COUNTER, "HIT %s\n", domain);
    } else {
        InterlockedIncrement64(&g_st_misses);
        CAP_MISS(CAP_HITMISS_COUNTER);
    }

    return found;
}

BOOL DnsMuxCacheLookupStale(const char *domain,
                             UINT32 *ips_out, UINT32 *ip_count_out,
                             UINT32 *ttl_out, BOOL *is_stale_out)
{
    if (!domain || !ips_out || !ip_count_out) return FALSE;
    if (!CAP_ON(CAP_STALE_FALLBACK)) {
        return DnsMuxCacheLookup(domain, ips_out, ip_count_out, ttl_out);
    }
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return FALSE;

    BOOL found = FALSE;
    BOOL stale = FALSE;

    EnterCriticalSection(&g_cache_lock);
    DNSMUX_CACHE_ENTRY *e = cache_find_locked(domain);

    if (e) {
        if (!cache_is_expired(e) && e->IPv4Count > 0) {
            /* fresh */
            for (UINT32 i = 0; i < e->IPv4Count; i++)
                ips_out[i] = e->IPv4[i];
            *ip_count_out = e->IPv4Count;
            *ttl_out = (UINT32)((e->ExpireMs - cache_now_ms()) / 1000);
            if (*ttl_out == 0) *ttl_out = 1;
            InterlockedIncrement64(&e->HitCount);
            found = TRUE;
        } else if (cache_is_stale_usable(e) && e->IPv4Count > 0) {
            /* stale */
            for (UINT32 i = 0; i < e->IPv4Count; i++)
                ips_out[i] = e->IPv4[i];
            *ip_count_out = e->IPv4Count;
            *ttl_out = 5;   /* TTL کوتاه برای stale */
            stale = TRUE;
            InterlockedIncrement64(&e->HitCount);
            InterlockedIncrement64(&g_st_stale_hits);
            found = TRUE;
        }
    }

    LeaveCriticalSection(&g_cache_lock);

    if (found) {
        InterlockedIncrement64(&g_st_hits);
        if (stale) {
            CAP_HIT(CAP_STALE_FALLBACK);
            CAP_LOG(CAP_STALE_FALLBACK, "STALE %s\n", domain);
        }
    } else {
        InterlockedIncrement64(&g_st_misses);
    }

    if (is_stale_out) *is_stale_out = stale;
    return found;
}

/* ═══════════════════════════════════════════════════════════
 *  INSERT
 * ═══════════════════════════════════════════════════════════ */
static DNSMUX_CACHE_ENTRY *cache_alloc_locked(const char *domain)
{
    UINT32 h = cache_hash(domain);
    UINT32 probe_count = g_cache_size < 16 ? g_cache_size : 16;

    /* ─── ۱. جستجوی existing ─── */
    DNSMUX_CACHE_ENTRY *e = cache_find_locked(domain);
    if (e) return e;

    /* ─── ۲. جای خالی ─── */
    for (UINT32 i = 0; i < probe_count; i++) {
        DNSMUX_CACHE_ENTRY *c = &g_cache[(h + i) % g_cache_size];
        if (!(c->Flags & DNSMUX_CEF_VALID)) return c;
    }

    /* ─── ۳. جای منقضی ─── */
    for (UINT32 i = 0; i < probe_count; i++) {
        DNSMUX_CACHE_ENTRY *c = &g_cache[(h + i) % g_cache_size];
        if (cache_is_expired(c)) {
            InterlockedExchange(&c->Active, 0);
            InterlockedIncrement64(&g_st_expired);
            return c;
        }
    }

    /* ─── ۴. Evict کم‌استفاده‌ترین ─── */
    DNSMUX_CACHE_ENTRY *victim = &g_cache[h % g_cache_size];
    LONG64 min_hits = victim->HitCount;

    for (UINT32 i = 1; i < probe_count; i++) {
        DNSMUX_CACHE_ENTRY *c = &g_cache[(h + i) % g_cache_size];
        if (c->HitCount < min_hits) {
            victim = c;
            min_hits = c->HitCount;
        }
    }

    InterlockedExchange(&victim->Active, 0);
    InterlockedIncrement64(&g_st_evicted);
    return victim;
}

VOID DnsMuxCacheInsert(const char *domain,
                        const UINT32 *ips, UINT32 ip_count,
                        UINT32 ttl, BOOL is_game_domain)
{
    if (!domain || !ips || ip_count == 0) return;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    /* ─── TTL adjustment ─── */
    if (ttl < DNSMUX_CACHE_MIN_TTL) {
        ttl = is_game_domain && CAP_ON(CAP_GAME_TTL)
            ? g_game_ttl : g_default_ttl;
    }
    if (ttl > DNSMUX_CACHE_MAX_TTL) ttl = DNSMUX_CACHE_MAX_TTL;
    if (ip_count > DNSMUX_CACHE_MAX_RRSET) ip_count = DNSMUX_CACHE_MAX_RRSET;

    UINT64 now = cache_now_ms();

    EnterCriticalSection(&g_cache_lock);
    DNSMUX_CACHE_ENTRY *e = cache_alloc_locked(domain);
    if (!e) {
        LeaveCriticalSection(&g_cache_lock);
        return;
    }

    cache_copy_domain(e->Domain, sizeof(e->Domain), domain);
    e->DomainHash  = cache_hash(domain);
    e->IPv4Count   = ip_count;
    for (UINT32 i = 0; i < ip_count; i++) e->IPv4[i] = ips[i];
    e->TTL         = ttl;
    e->InsertedMs  = now;
    e->ExpireMs    = now + ((UINT64)ttl * 1000ULL);
    e->StaleUntilMs = e->ExpireMs + (300ULL * 1000ULL);   /* ۵ دقیقه stale */
    e->HitCount    = 0;

    UINT8 flags = DNSMUX_CEF_VALID;
    if (is_game_domain && CAP_ON(CAP_GAME_TTL))
        flags |= DNSMUX_CEF_GAME;
    if (CAP_ON(CAP_STALE_FALLBACK))
        flags |= DNSMUX_CEF_STALE;
    if (CAP_ON(CAP_PERSISTENT_CACHE))
        flags |= DNSMUX_CEF_PERSIST;
    e->Flags = flags;

    InterlockedExchange(&e->Active, 1);
    InterlockedIncrement64(&g_st_inserts);

    LeaveCriticalSection(&g_cache_lock);

    CAP_LOG(CAP_PERSISTENT_CACHE, "INSERT %s ttl=%u game=%d\n",
            domain, ttl, is_game_domain);
}

VOID DnsMuxCacheInsertNegative(const char *domain, UINT32 negative_ttl)
{
    if (!domain) return;
    if (!CAP_ON(CAP_NEGATIVE_CACHE)) return;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    if (negative_ttl < 30)  negative_ttl = 30;
    if (negative_ttl > 300) negative_ttl = 300;   /* NXDOMAIN TTL کوتاه */

    UINT64 now = cache_now_ms();

    EnterCriticalSection(&g_cache_lock);
    DNSMUX_CACHE_ENTRY *e = cache_alloc_locked(domain);
    if (!e) {
        LeaveCriticalSection(&g_cache_lock);
        return;
    }

    cache_copy_domain(e->Domain, sizeof(e->Domain), domain);
    e->DomainHash  = cache_hash(domain);
    e->IPv4Count   = 0;
    e->TTL         = negative_ttl;
    e->InsertedMs  = now;
    e->ExpireMs    = now + ((UINT64)negative_ttl * 1000ULL);
    e->StaleUntilMs = e->ExpireMs;
    e->HitCount    = 0;
    e->Flags       = DNSMUX_CEF_VALID | DNSMUX_CEF_NEGATIVE;

    InterlockedExchange(&e->Active, 1);
    LeaveCriticalSection(&g_cache_lock);

    CAP_LOG(CAP_NEGATIVE_CACHE, "INSERT NEG %s ttl=%u\n", domain, negative_ttl);
}

/* ═══════════════════════════════════════════════════════════
 *  INVALIDATE
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCacheInvalidate(const char *domain)
{
    if (!domain) return;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    EnterCriticalSection(&g_cache_lock);
    DNSMUX_CACHE_ENTRY *e = cache_find_locked(domain);
    if (e) {
        _InterlockedExchange8((volatile char *)&e->Flags, 0);
        InterlockedExchange(&e->Active, 0);
    }
    LeaveCriticalSection(&g_cache_lock);

    CAP_LOG(CAP_PERSISTENT_CACHE, "INVALIDATE %s\n", domain);
}

VOID DnsMuxCacheInvalidateByIp(UINT32 ip_be)
{
    if (!ip_be) return;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    UINT32 count = 0;

    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < g_cache_size; i++) {
        DNSMUX_CACHE_ENTRY *e = &g_cache[i];
        if (!(e->Flags & DNSMUX_CEF_VALID)) continue;
        for (UINT32 j = 0; j < e->IPv4Count; j++) {
            if (e->IPv4[j] == ip_be) {
                _InterlockedExchange8((volatile char *)&e->Flags, 0);
                InterlockedExchange(&e->Active, 0);
                count++;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_cache_lock);

    if (count) {
        CAP_LOG(CAP_PERSISTENT_CACHE,
                "INVALIDATE IP %u.%u.%u.%u — %u entries\n",
                (ip_be >> 24) & 0xFF, (ip_be >> 16) & 0xFF,
                (ip_be >> 8) & 0xFF, ip_be & 0xFF, count);
    }
}

VOID DnsMuxCacheFlush(VOID)
{
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < g_cache_size; i++) {
        _InterlockedExchange8((volatile char *)&g_cache[i].Flags, 0);
        InterlockedExchange(&g_cache[i].Active, 0);
    }
    LeaveCriticalSection(&g_cache_lock);

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CACHE FLUSH ALL\n");
}

/* ═══════════════════════════════════════════════════════════
 *  STAMPEDE PROTECTION
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCacheTryLock(const char *domain)
{
    if (!CAP_ON(CAP_STAMPEDE_PROTECTION)) return TRUE;
    if (!domain) return FALSE;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return FALSE;

    UINT32 h = cache_hash(domain);

    EnterCriticalSection(&g_cache_lock);

    /* An existing in-flight query owns this domain. */
    DNSMUX_CACHE_ENTRY *e = cache_find_locked(domain);
    if (e && (e->Flags & DNSMUX_CEF_LOCKED)) {
        LeaveCriticalSection(&g_cache_lock);
        InterlockedIncrement64(&g_st_stampede);
        CAP_HIT(CAP_STAMPEDE_PROTECTION);
        CAP_LOG(CAP_STAMPEDE_PROTECTION, "LOCKED %s — coalesce\\n", domain);
        return FALSE;
    }

    /* Reuse the bounded free/expired/LFU allocator instead of failing just
     * because the first 16 probe slots happen to be occupied. */
    if (!e) {
        e = cache_alloc_locked(domain);
        if (!e) {
            LeaveCriticalSection(&g_cache_lock);
            return FALSE;
        }
        cache_copy_domain(e->Domain, sizeof(e->Domain), domain);
        e->DomainHash = h;
        e->IPv4Count = 0;
        e->TTL = 0;
        e->ExpireMs = 0;
        e->StaleUntilMs = 0;
        e->Flags = DNSMUX_CEF_VALID | DNSMUX_CEF_LOCKED;
        InterlockedExchange(&e->Active, 1);
    } else {
        e->Flags |= DNSMUX_CEF_LOCKED;
    }

    LeaveCriticalSection(&g_cache_lock);
    return TRUE;
}

VOID DnsMuxCacheUnlock(const char *domain)
{
    if (!domain) return;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    EnterCriticalSection(&g_cache_lock);
    DNSMUX_CACHE_ENTRY *e = cache_find_locked(domain);
    if (e) {
        e->Flags &= ~DNSMUX_CEF_LOCKED;
    }
    LeaveCriticalSection(&g_cache_lock);
}

VOID DnsMuxCacheNoteCoalesced(VOID)
{
    InterlockedIncrement64(&g_st_coalesced);
    CAP_HIT(CAP_QUERY_COALESCING);
}

/* ═══════════════════════════════════════════════════════════
 *  MEMORY MANAGEMENT
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCacheCleanupExpired(VOID)
{
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    UINT64 now = cache_now_ms();
    UINT32 removed = 0;

    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < g_cache_size; i++) {
        DNSMUX_CACHE_ENTRY *e = &g_cache[i];
        if (!(e->Flags & DNSMUX_CEF_VALID)) continue;
        if (now > e->StaleUntilMs) {
            _InterlockedExchange8((volatile char *)&e->Flags, 0);
            InterlockedExchange(&e->Active, 0);
            InterlockedIncrement64(&g_st_expired);
            removed++;
        }
    }
    LeaveCriticalSection(&g_cache_lock);

    if (removed) {
        CAP_LOG(CAP_MEMORY_BUDGET, "cleanup removed %u entries\n", removed);
    }
}

UINT64 DnsMuxCacheMemoryUsage(VOID)
{
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return 0;

    UINT64 total = 0;
    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < g_cache_size; i++) {
        if (g_cache[i].Flags & DNSMUX_CEF_VALID)
            total += sizeof(DNSMUX_CACHE_ENTRY);
    }
    LeaveCriticalSection(&g_cache_lock);
    return total;
}

UINT32 DnsMuxCacheCount(VOID)
{
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return 0;

    UINT32 count = 0;
    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < g_cache_size; i++)
        if (g_cache[i].Flags & DNSMUX_CEF_VALID) count++;
    LeaveCriticalSection(&g_cache_lock);
    return count;
}

VOID DnsMuxCacheMemoryBudget(VOID)
{
    if (!CAP_ON(CAP_MEMORY_BUDGET)) return;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return;

    UINT64 used = DnsMuxCacheMemoryUsage();
    if (used <= g_memory_budget) return;

    CAP_LOG(CAP_MEMORY_BUDGET,
            "over budget: used=%llu limit=%llu — evicting\n",
            (unsigned long long)used, (unsigned long long)g_memory_budget);

    /* Evict کم‌استفاده‌ترین‌ها */
    EnterCriticalSection(&g_cache_lock);
    UINT32 evicted = 0;
    while (used > g_memory_budget && evicted < 128) {
        LONG64 min_hits = 0x7FFFFFFFFFFFFFFFLL;
        DNSMUX_CACHE_ENTRY *victim = NULL;

        for (UINT32 i = 0; i < g_cache_size; i++) {
            DNSMUX_CACHE_ENTRY *e = &g_cache[i];
            if (!(e->Flags & DNSMUX_CEF_VALID)) continue;
            if (e->HitCount < min_hits) {
                min_hits = e->HitCount;
                victim = e;
            }
        }

        if (!victim) break;

        _InterlockedExchange8((volatile char *)&victim->Flags, 0);
        InterlockedExchange(&victim->Active, 0);
        InterlockedIncrement64(&g_st_evicted);
        used -= sizeof(DNSMUX_CACHE_ENTRY);
        evicted++;
    }
    LeaveCriticalSection(&g_cache_lock);

    CAP_LOG(CAP_MEMORY_BUDGET, "evicted %u entries\n", evicted);
}

/* ═══════════════════════════════════════════════════════════
 *  PERSISTENCE
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_CACHE_PERSIST_MAGIC   0x444E5343u   /* "DNSC" */
#define DNSMUX_CACHE_PERSIST_VERSION 0x00030000u
#define DNSMUX_CACHE_PERSIST_VERSION_V2 0x00020000u
#define DNSMUX_CACHE_PERSIST_VERSION_V1 0x00010000u
#define DNSMUX_CACHE_PERSIST_STALE_MS (300ULL * 1000ULL)

typedef struct {
    UINT32 Magic;
    UINT32 Version;
    UINT32 EntryCount;
    UINT32 Crc;
} DNSMUX_PERSIST_HDR;

BOOL DnsMuxCacheSaveToDisk(const char *path)
{
    if (!CAP_ON(CAP_PERSISTENT_CACHE)) return FALSE;
    if (!path || !path[0]) return FALSE;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return FALSE;

    FILE *f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) {
        InterlockedIncrement64(&g_st_persist_errors);
        CAP_ERR(CAP_PERSISTENT_CACHE, "cannot open %s for save\n", path);
        return FALSE;
    }

    UINT64 now = cache_now_ms();
    DNSMUX_PERSIST_HDR hdr = {0};
    hdr.Magic = DNSMUX_CACHE_PERSIST_MAGIC;
    hdr.Version = DNSMUX_CACHE_PERSIST_VERSION;

    BOOL write_ok = TRUE;
    UINT32 count = 0;
    UINT32 crc_state = 0xFFFFFFFFu;
    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < g_cache_size; i++) {
        DNSMUX_CACHE_ENTRY *e = &g_cache[i];
        UINT64 expire_remaining = 0, stale_remaining = 0;
        if (!(e->Flags & DNSMUX_CEF_VALID)) continue;
        if (DnsMuxPersistCaptureRemaining(now, e->ExpireMs, e->StaleUntilMs,
                                          &expire_remaining, &stale_remaining))
            count++;
    }

    hdr.EntryCount = count;
    hdr.Crc = 0; /* finalized after the serialized payload is written */
    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1) write_ok = FALSE;

    for (UINT32 i = 0; write_ok && i < g_cache_size; i++) {
        DNSMUX_CACHE_ENTRY *e = &g_cache[i];
        DNSMUX_CACHE_ENTRY saved;
        UINT64 expire_remaining = 0, stale_remaining = 0;
        if (!(e->Flags & DNSMUX_CEF_VALID)) continue;
        if (!DnsMuxPersistCaptureRemaining(now, e->ExpireMs, e->StaleUntilMs,
                                           &expire_remaining, &stale_remaining))
            continue;

        saved = *e;
        saved.InsertedMs = 0;
        saved.ExpireMs = expire_remaining;
        saved.StaleUntilMs = stale_remaining;
        saved.Flags = (UINT8)(saved.Flags & ~DNSMUX_CEF_LOCKED);
        saved.Lock = 0;
        saved.Active = 0;
        if (fwrite(&saved, sizeof(saved), 1, f) != 1) {
            write_ok = FALSE;
        } else {
            crc_state = DnsMuxPersistCrc32Update(
                crc_state, &saved, sizeof(saved));
        }
    }
    LeaveCriticalSection(&g_cache_lock);

    if (write_ok) {
        hdr.Crc = DnsMuxPersistCrc32Finalize(crc_state);
        if (fseek(f, 0, SEEK_SET) != 0 ||
            fwrite(&hdr, sizeof(hdr), 1, f) != 1)
            write_ok = FALSE;
    }
    if (fclose(f) != 0) write_ok = FALSE;
    if (!write_ok) {
        InterlockedIncrement64(&g_st_persist_errors);
        CAP_ERR(CAP_PERSISTENT_CACHE, "failed writing cache file %s\n", path);
        return FALSE;
    }

    InterlockedIncrement64(&g_st_persist_saves);
    CAP_LOG(CAP_PERSISTENT_CACHE, "saved %u entries to %s\n", count, path);
    return TRUE;
}

BOOL DnsMuxCacheValidatePersist(const void *data, UINT32 size)
{
    if (!CAP_ON(CAP_PERSIST_VALIDATION)) return TRUE;
    if (!data || size < sizeof(DNSMUX_PERSIST_HDR)) return FALSE;

    const DNSMUX_PERSIST_HDR *hdr = (const DNSMUX_PERSIST_HDR *)data;
    if (hdr->Magic != DNSMUX_CACHE_PERSIST_MAGIC) return FALSE;
    if (hdr->Version != DNSMUX_CACHE_PERSIST_VERSION) return FALSE;
    if (hdr->EntryCount > DNSMUX_CACHE_MAX_ENTRIES) return FALSE;

    UINT64 expected = sizeof(DNSMUX_PERSIST_HDR) +
                      (UINT64)hdr->EntryCount * sizeof(DNSMUX_CACHE_ENTRY);
    if ((UINT64)size != expected) return FALSE;

    const UINT8 *payload = (const UINT8 *)data + sizeof(DNSMUX_PERSIST_HDR);
    UINT32 crc = DnsMuxPersistCrc32(
        payload, size - (UINT32)sizeof(DNSMUX_PERSIST_HDR));
    if (crc != hdr->Crc) return FALSE;

    if (CAP_ON(CAP_PERSIST_VALIDATION))
        CAP_HIT(CAP_PERSIST_VALIDATION);
    return TRUE;
}

BOOL DnsMuxCacheLoadFromDisk(const char *path)
{
    if (!CAP_ON(CAP_PERSISTENT_CACHE)) return FALSE;
    if (!path || !path[0]) return FALSE;
    if (!InterlockedCompareExchange(&g_cache_inited, 0, 0)) return FALSE;

    FILE *f = NULL;
    if (fopen_s(&f, path, "rb") != 0 || !f) {
        CAP_LOG(CAP_PERSISTENT_CACHE, "no persist file %s\n", path);
        return FALSE;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return FALSE;
    }
    long fsize = ftell(f);
    UINT64 max_file_size = sizeof(DNSMUX_PERSIST_HDR) +
        (UINT64)DNSMUX_CACHE_MAX_ENTRIES * sizeof(DNSMUX_CACHE_ENTRY);
    if (fsize < (long)sizeof(DNSMUX_PERSIST_HDR) ||
        (UINT64)fsize > max_file_size ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return FALSE;
    }

    UINT8 *data = (UINT8 *)malloc((size_t)fsize);
    if (!data) {
        fclose(f);
        InterlockedIncrement64(&g_st_persist_errors);
        return FALSE;
    }
    BOOL read_ok = fread(data, 1, (size_t)fsize, f) == (size_t)fsize;
    fclose(f);
    if (!read_ok) {
        free(data);
        InterlockedIncrement64(&g_st_persist_errors);
        return FALSE;
    }

    const DNSMUX_PERSIST_HDR *hdr = (const DNSMUX_PERSIST_HDR *)data;
    if (hdr->Magic != DNSMUX_CACHE_PERSIST_MAGIC ||
        (hdr->Version != DNSMUX_CACHE_PERSIST_VERSION &&
         hdr->Version != DNSMUX_CACHE_PERSIST_VERSION_V2 &&
         hdr->Version != DNSMUX_CACHE_PERSIST_VERSION_V1) ||
        hdr->EntryCount > DNSMUX_CACHE_MAX_ENTRIES) {
        free(data);
        InterlockedIncrement64(&g_st_persist_errors);
        return FALSE;
    }

    UINT64 expected = sizeof(DNSMUX_PERSIST_HDR) +
                      (UINT64)hdr->EntryCount * sizeof(DNSMUX_CACHE_ENTRY);
    UINT32 expected_crc;
    if (hdr->Version == DNSMUX_CACHE_PERSIST_VERSION ||
            hdr->Version == DNSMUX_CACHE_PERSIST_VERSION_V2) {
        expected_crc = DnsMuxPersistCrc32(
            data + sizeof(DNSMUX_PERSIST_HDR),
            (size_t)fsize - sizeof(DNSMUX_PERSIST_HDR));
    } else {
        /* v1/v2 used a header-only XOR checksum; keep migration support. */
        expected_crc = hdr->Magic ^ hdr->Version ^ hdr->EntryCount;
    }
    if ((UINT64)fsize != expected || hdr->Crc != expected_crc ||
        (hdr->Version == DNSMUX_CACHE_PERSIST_VERSION &&
         CAP_ON(CAP_PERSIST_VALIDATION) &&
         !DnsMuxCacheValidatePersist(data, (UINT32)fsize))) {
        free(data);
        InterlockedIncrement64(&g_st_persist_errors);
        return FALSE;
    }

    UINT64 now = cache_now_ms();
    UINT32 loaded = 0;
    const DNSMUX_CACHE_ENTRY *entries =
        (const DNSMUX_CACHE_ENTRY *)(data + sizeof(DNSMUX_PERSIST_HDR));

    EnterCriticalSection(&g_cache_lock);
    for (UINT32 i = 0; i < hdr->EntryCount; i++) {
        DNSMUX_CACHE_ENTRY tmp;
        memcpy(&tmp, &entries[i], sizeof(tmp));

        if (!(tmp.Flags & DNSMUX_CEF_VALID) || !tmp.Domain[0] ||
            !memchr(tmp.Domain, '\0', sizeof(tmp.Domain)) ||
            tmp.IPv4Count > DNSMUX_CACHE_MAX_RRSET ||
            tmp.TTL == 0 || tmp.TTL > DNSMUX_CACHE_MAX_TTL) {
            continue;
        }

        if (hdr->Version == DNSMUX_CACHE_PERSIST_VERSION) {
            UINT64 restored_expire = 0, restored_stale = 0;
            if (!DnsMuxPersistRestoreRemaining(
                    now, tmp.ExpireMs, tmp.StaleUntilMs,
                    ((UINT64)DNSMUX_CACHE_MAX_TTL * 1000ULL) +
                        DNSMUX_CACHE_PERSIST_STALE_MS,
                    &restored_expire, &restored_stale))
                continue;
            tmp.ExpireMs = restored_expire;
            tmp.StaleUntilMs = restored_stale;
        } else {
            /* Legacy v1 stored GetTickCount64 absolute values. Those values
             * cannot survive reboot; migrate using the bounded saved TTL. */
            tmp.ExpireMs = now + ((UINT64)tmp.TTL * 1000ULL);
            tmp.StaleUntilMs = tmp.ExpireMs +
                ((tmp.Flags & DNSMUX_CEF_NEGATIVE) ? 0 :
                 DNSMUX_CACHE_PERSIST_STALE_MS);
        }

        if ((tmp.Flags & DNSMUX_CEF_NEGATIVE) && tmp.IPv4Count != 0)
            continue;
        if (!(tmp.Flags & DNSMUX_CEF_NEGATIVE) && tmp.IPv4Count == 0)
            continue;

        tmp.InsertedMs = now;
        tmp.DomainHash = cache_hash(tmp.Domain);
        tmp.Flags = (UINT8)((tmp.Flags | DNSMUX_CEF_VALID) &
                            ~DNSMUX_CEF_LOCKED);
        tmp.Lock = 0;
        tmp.Active = 0;

        DNSMUX_CACHE_ENTRY *slot = cache_alloc_locked(tmp.Domain);
        if (!slot) continue;
        *slot = tmp;
        InterlockedExchange(&slot->Active, 1);
        loaded++;
    }
    LeaveCriticalSection(&g_cache_lock);

    free(data);
    if (loaded) InterlockedIncrement64(&g_st_persist_loads);
    CAP_LOG(CAP_PERSISTENT_CACHE, "loaded %u entries from %s\n", loaded, path);
    return loaded > 0;
}

/* ═══════════════════════════════════════════════════════════
 *  OS CACHE FLUSH (یک بار)
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCacheFlushOS(VOID)
{
    if (!CAP_ON(CAP_CACHE_FLUSH_ONCE)) return;

    if (InterlockedExchange(&g_os_flushed, 1) != 0) return;

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CACHE: flushing OS DNS cache...\n");

    STARTUPINFOA si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    char cmd[] = "ipconfig /flushdns";
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CAP_HIT(CAP_CACHE_FLUSH_ONCE);
        CAP_LOG(CAP_CACHE_FLUSH_ONCE, "OS cache flushed\n");
    } else {
        CAP_ERR(CAP_CACHE_FLUSH_ONCE, "ipconfig /flushdns failed\n");
    }
}

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCacheGetStats(DNSMUX_CACHE_STATS *out)
{
    if (!out) return;
    ZeroMemory(out, sizeof(*out));
    out->Hits                = (UINT64)g_st_hits;
    out->Misses              = (UINT64)g_st_misses;
    out->Inserts             = (UINT64)g_st_inserts;
    out->Expired             = (UINT64)g_st_expired;
    out->Evicted             = (UINT64)g_st_evicted;
    out->StaleHits           = (UINT64)g_st_stale_hits;
    out->NegativeHits        = (UINT64)g_st_negative_hits;
    out->StampedePrevented   = (UINT64)g_st_stampede;
    out->Coalesced           = (UINT64)g_st_coalesced;
    out->PersistSaves        = (UINT64)g_st_persist_saves;
    out->PersistLoads        = (UINT64)g_st_persist_loads;
    out->PersistErrors       = (UINT64)g_st_persist_errors;
    out->MemoryUsedBytes     = DnsMuxCacheMemoryUsage();
    out->Entries             = DnsMuxCacheCount();
}

VOID DnsMuxCacheResetStats(VOID)
{
    InterlockedExchange64(&g_st_hits, 0);
    InterlockedExchange64(&g_st_misses, 0);
    InterlockedExchange64(&g_st_inserts, 0);
    InterlockedExchange64(&g_st_expired, 0);
    InterlockedExchange64(&g_st_evicted, 0);
    InterlockedExchange64(&g_st_stale_hits, 0);
    InterlockedExchange64(&g_st_negative_hits, 0);
    InterlockedExchange64(&g_st_stampede, 0);
    InterlockedExchange64(&g_st_coalesced, 0);
}

VOID DnsMuxCacheLogStats(VOID)
{
    DNSMUX_CACHE_STATS s;
    DnsMuxCacheGetStats(&s);

    WdxControlLogAt(CC_LOG_INFO,
        "════════ DNSMUX CACHE STATS ════════\n");
    WdxControlLogAt(CC_LOG_INFO,
        "  entries=%llu memory=%llu bytes\n",
        (unsigned long long)s.Entries,
        (unsigned long long)s.MemoryUsedBytes);
    WdxControlLogAt(CC_LOG_INFO,
        "  hits=%llu misses=%llu inserts=%llu\n",
        (unsigned long long)s.Hits,
        (unsigned long long)s.Misses,
        (unsigned long long)s.Inserts);
    WdxControlLogAt(CC_LOG_INFO,
        "  expired=%llu evicted=%llu stale=%llu negative=%llu\n",
        (unsigned long long)s.Expired,
        (unsigned long long)s.Evicted,
        (unsigned long long)s.StaleHits,
        (unsigned long long)s.NegativeHits);
    WdxControlLogAt(CC_LOG_INFO,
        "  stampede=%llu coalesced=%llu\n",
        (unsigned long long)s.StampedePrevented,
        (unsigned long long)s.Coalesced);
    WdxControlLogAt(CC_LOG_INFO,
        "  persist saves=%llu loads=%llu errors=%llu\n",
        (unsigned long long)s.PersistSaves,
        (unsigned long long)s.PersistLoads,
        (unsigned long long)s.PersistErrors);
    WdxControlLogAt(CC_LOG_INFO,
        "════════ END DNSMUX CACHE STATS ════════\n");
}