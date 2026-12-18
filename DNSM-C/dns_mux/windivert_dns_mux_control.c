/*
 * windivert_dns_mux_control.c
 *
 * DnsMux Control Center Bridge — Implementation.
 *
 * همه ۷۰ قابلیت اینجا ثبت، کنترل، لاگ و آمارگیری میشن.
 * تمام لاگ‌ها به control_center فرستاده میشن.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "config/windivert_control_center.h"
#include "config/dns_mux/windivert_dns_mux_control.h"

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static DNSMUX_CAP_ENTRY    g_caps[DNSMUX_CAP_MAX];
static CRITICAL_SECTION    g_caps_lock;
static BOOL                g_caps_lock_init = FALSE;
static volatile LONG       g_control_inited = 0;

/* ═══════════════════════════════════════════════════════════
 *  CAPABILITY TABLE — لیست کامل ۷۰ قابلیت با نام و توضیح
 * ═══════════════════════════════════════════════════════════ */
typedef struct {
    DNSMUX_CAP_ID id;
    const char   *name;
    const char   *desc;
    BOOL          default_on;
} CAP_DEF;

static const CAP_DEF g_cap_defs[] = {
    /* ─── ISP Bypass (1-8) ─── */
    { CAP_DNS_FRAGMENT,         "dns_fragment",         "Fragment DNS queries to bypass DPI",           TRUE  },
    { CAP_DNS_POOL_GLOBAL,      "dns_pool_global",      "Use global DNS server pool",                   TRUE  },
    { CAP_MULTI_DNS_RESOLUTION, "multi_dns_resolution", "Try multiple DNS for best answer",             TRUE  },
    { CAP_POISONING_DETECTION,  "poisoning_detection",  "Detect DNS poisoning / fake IPs",              TRUE  },
    { CAP_PORT53_BYPASS,        "port53_bypass",        "Bypass port 53 blocking via alt ports",        FALSE },
    { CAP_NXDOMAIN_HANDLE,      "nxdomain_handle",      "Handle NXDOMAIN responses",                    TRUE  },
    { CAP_DOH,                  "doh",                  "DNS-over-HTTPS",                               FALSE },
    { CAP_DOT,                  "dot",                  "DNS-over-TLS",                                 FALSE },

    /* ─── Sanctions (9-15) ─── */
    { CAP_GLOBAL_POOL,          "global_pool",          "Global DNS pool only (no Iran DNS)",           TRUE  },
    { CAP_GEO_PREFERENCE,       "geo_preference",       "Prefer geographically close DNS",              TRUE  },
    { CAP_FAKEIP_FILTER,        "fakeip_filter",        "Filter fake/poisoned IPs",                     TRUE  },
    { CAP_FALLBACK_DNS,         "fallback_dns",         "Fallback to next DNS on failure",              TRUE  },
    { CAP_DOMAIN_WHITELIST,     "domain_whitelist",     "Only resolve whitelisted domains",             FALSE },
    { CAP_DOMAIN_BLACKLIST,     "domain_blacklist",     "Block blacklisted domains",                    TRUE  },
    { CAP_CDN_AWARE,            "cdn_aware",            "CDN-aware IP selection",                       FALSE },

    /* ─── Gaming (16-29) ─── */
    { CAP_ONETIME_CALIBRATION,  "onetime_calibration",  "One-time DNS calibration at startup",          TRUE  },
    { CAP_JITTER_MEASUREMENT,   "jitter_measurement",   "Measure DNS jitter for gaming",                TRUE  },
    { CAP_LATENCY_MEASUREMENT,  "latency_measurement",  "Measure DNS latency",                          TRUE  },
    { CAP_SCORE_SELECTION,      "score_selection",      "Score-based DNS selection",                    TRUE  },
    { CAP_PERSISTENT_CACHE,     "persistent_cache",     "Persistent DNS cache to disk",                 FALSE },
    { CAP_GAME_TTL,             "game_ttl",             "Extended TTL for game domains",                TRUE  },
    { CAP_DEFAULT_TTL,          "default_ttl",          "Default TTL for other domains",                TRUE  },
    { CAP_ZERO_RUNTIME_WORK,    "zero_runtime_work",    "No runtime calibration/flush",                 TRUE  },
    { CAP_PER_PORT_DNS,         "per_port_dns",         "Per-port DNS assignment",                      TRUE  },
    { CAP_PER_DOMAIN_DNS,       "per_domain_dns",       "Per-domain DNS assignment",                    TRUE  },
    { CAP_PREWARM_CACHE,        "prewarm_cache",        "Pre-warm cache at startup",                    FALSE },
    { CAP_CACHE_FLUSH_ONCE,     "cache_flush_once",     "Flush OS cache once at startup",               TRUE  },
    { CAP_GAME_DOMAIN_LIST,     "game_domain_list",     "Game domain list (TTL boost)",                 TRUE  },
    { CAP_GAME_PORT_RANGE,      "game_port_range",      "Game port range list",                         TRUE  },

    /* ─── Resilience (30-37) ─── */
    { CAP_AUTO_FAILOVER,        "auto_failover",        "Auto-failover to next DNS",                    TRUE  },
    { CAP_COOLDOWN_TRACKING,    "cooldown_tracking",    "Track failed DNS cooldown",                    TRUE  },
    { CAP_RETRY_COUNT,          "retry_count",          "Retry DNS query N times",                      TRUE  },
    { CAP_ADAPTIVE_TIMEOUT,     "adaptive_timeout",     "Adaptive DNS timeout",                         FALSE },
    { CAP_STATE_PERSIST,        "state_persist",        "Persist state across restarts",                FALSE },
    { CAP_MULTISAMPLE_TEST,     "multisample_test",     "Multi-sample DNS test",                        TRUE  },
    { CAP_DEAD_DNS_DETECTION,   "dead_dns_detection",   "Detect dead DNS servers",                      TRUE  },
    { CAP_RECOVERY_DETECTION,   "recovery_detection",   "Detect DNS recovery",                          TRUE  },

    /* ─── Monitoring (38-43) ─── */
    { CAP_PER_DNS_STATS,        "per_dns_stats",        "Per-DNS statistics",                           TRUE  },
    { CAP_LATENCY_LOG,          "latency_log",          "Log DNS latency",                              TRUE  },
    { CAP_HITMISS_COUNTER,      "hitmiss_counter",      "Hit/miss counter",                             TRUE  },
    { CAP_FAIL_COUNTER,         "fail_counter",         "Failure counter",                              TRUE  },
    { CAP_SCORE_LOG,            "score_log",            "Log DNS scores",                               TRUE  },
    { CAP_CALIBRATION_REPORT,   "calibration_report",   "Full calibration report",                      TRUE  },

    /* ─── Control (44-50) ─── */
    { CAP_ENABLE_DISABLE,       "enable_disable",       "Master enable/disable",                        TRUE  },
    { CAP_LOG_LEVEL,            "log_level",            "Log level control",                            TRUE  },
    { CAP_CACHE_SIZE_LIMIT,     "cache_size_limit",     "Cache size limit",                             TRUE  },
    { CAP_TTL_LIMITS,           "ttl_limits",           "Min/max TTL limits",                           TRUE  },
    { CAP_TIMEOUT_LIMITS,       "timeout_limits",       "Min/max timeout limits",                       TRUE  },
    { CAP_WEIGHT_CONFIG,        "weight_config",        "Latency/jitter weight config",                 TRUE  },
    { CAP_MAX_LATENCY_THRESHOLD,"max_latency_threshold","Max latency threshold",                        TRUE  },

    /* ─── Advanced (51-70) ─── */
    { CAP_QUERY_COALESCING,     "query_coalescing",     "Coalesce identical concurrent queries",        TRUE  },
    { CAP_STAMPEDE_PROTECTION,  "stampede_protection",  "Prevent cache stampede",                       TRUE  },
    { CAP_RESPONSE_VALIDATION,  "response_validation",  "Validate query/response match",                TRUE  },
    { CAP_CNAME_CHAIN,          "cname_chain",          "Follow CNAME chains",                          TRUE  },
    { CAP_NEGATIVE_CACHE,       "negative_cache",       "Negative cache (NXDOMAIN/NODATA)",             TRUE  },
    { CAP_STALE_FALLBACK,       "stale_fallback",       "Use stale cache on resolver failure",          FALSE },
    { CAP_TCP_FALLBACK,         "tcp_fallback",         "Fallback to TCP on truncated",                 TRUE  },
    { CAP_EDNS0,                "edns0",                "EDNS0 support",                                TRUE  },
    { CAP_COMPRESSION_VALIDATION,"compression_validation","Validate DNS compression pointers",          TRUE  },
    { CAP_RRSET_AWARE,          "rrset_aware",          "RRset-aware cache",                            TRUE  },
    { CAP_IPV4_IPV6_POLICY,     "ipv4_ipv6_policy",     "Independent A/AAAA policy",                    TRUE  },
    { CAP_RETRY_DEDUP,          "retry_dedup",          "Deduplicate retry queries",                    TRUE  },
    { CAP_UPSTREAM_CONN_REUSE,  "upstream_conn_reuse",  "Reuse upstream connections (DoH/DoT)",         TRUE  },
    { CAP_MEMORY_BUDGET,        "memory_budget",        "DNS cache memory budget",                      TRUE  },
    { CAP_HOT_RELOAD,           "hot_reload",           "Config hot reload",                            TRUE  },
    { CAP_POLICY_PRECEDENCE,    "policy_precedence",    "Policy precedence: domain > port > default",   TRUE  },
    { CAP_SPLIT_HORIZON,        "split_horizon",        "Split-horizon DNS support",                    FALSE },
    { CAP_QUERY_COHERENCY,      "query_coherency",      "Query coherency across generations",           TRUE  },
    { CAP_NEGATIVE_VALIDATION,  "negative_validation",  "Validate negative responses",                  TRUE  },
    { CAP_PERSIST_VALIDATION,   "persist_validation",   "Validate persisted cache data",                TRUE  },
};

#define CAP_DEF_COUNT  (sizeof(g_cap_defs) / sizeof(g_cap_defs[0]))

/* ═══════════════════════════════════════════════════════════
 *  HELPER — چک امنیت
 * ═══════════════════════════════════════════════════════════ */
static __forceinline BOOL cap_valid(DNSMUX_CAP_ID id)
{
    return (id > 0 && id < DNSMUX_CAP_MAX);
}

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxControlInit(VOID)
{
    if (InterlockedCompareExchange(&g_control_inited, 1, 0) != 0)
        return TRUE;

    InitializeCriticalSection(&g_caps_lock);
    g_caps_lock_init = TRUE;

    ZeroMemory(g_caps, sizeof(g_caps));

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-CONTROL init: registering %u capabilities\n",
        (unsigned)CAP_DEF_COUNT);

    /* ثبت همه */
    DnsMuxControlRegisterAll();

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CONTROL ready ✅\n");
    return TRUE;
}

VOID DnsMuxControlShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_control_inited, 0, 0))
        return;

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CONTROL shutting down\n");

    /* Summary نهایی */
    DnsMuxControlSummary();

    if (g_caps_lock_init) {
        DeleteCriticalSection(&g_caps_lock);
        g_caps_lock_init = FALSE;
    }
}

/* ═══════════════════════════════════════════════════════════
 *  REGISTRATION
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxControlRegister(DNSMUX_CAP_ID id, const char *name,
                            const char *desc, BOOL default_on)
{
    if (!cap_valid(id) || !name) return;

    EnterCriticalSection(&g_caps_lock);
    DNSMUX_CAP_ENTRY *e = &g_caps[id];
    e->id          = id;
    e->name        = name;
    e->description = desc;
    e->default_on  = default_on;
    InterlockedExchange(&e->enabled, default_on ? 1 : 0);
    e->hits    = 0;
    e->misses  = 0;
    e->errors  = 0;
    e->dropped = 0;
    LeaveCriticalSection(&g_caps_lock);

    WdxControlLogAt(CC_LOG_TRACE,
        "DNSMUX-CAP[%02d] %-24s registered (default=%s)\n",
        (int)id, name, default_on ? "ON" : "OFF");
}

VOID DnsMuxControlRegisterAll(VOID)
{
    for (size_t i = 0; i < CAP_DEF_COUNT; i++) {
        DnsMuxControlRegister(
            g_cap_defs[i].id,
            g_cap_defs[i].name,
            g_cap_defs[i].desc,
            g_cap_defs[i].default_on);
    }
}

/* ═══════════════════════════════════════════════════════════
 *  CAPABILITY API
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCapIsEnabled(DNSMUX_CAP_ID id)
{
    if (!cap_valid(id)) return FALSE;
    return InterlockedCompareExchange(&g_caps[id].enabled, 0, 0) != 0;
}

VOID DnsMuxCapSetEnabled(DNSMUX_CAP_ID id, BOOL enabled)
{
    if (!cap_valid(id)) return;

    LONG old = InterlockedExchange(&g_caps[id].enabled, enabled ? 1 : 0);

    if ((old != 0) != (enabled != 0)) {
        WdxControlLogAt(CC_LOG_INFO,
            "DNSMUX-CAP[%02d] %s -> %s\n",
            (int)id,
            g_caps[id].name ? g_caps[id].name : "?",
            enabled ? "ON" : "OFF");
    }
}

BOOL DnsMuxCapCheckAndLog(DNSMUX_CAP_ID id)
{
    BOOL on = DnsMuxCapIsEnabled(id);
    if (!on) {
        CAP_MISS(id);
    }
    return on;
}

const char *DnsMuxCapName(DNSMUX_CAP_ID id)
{
    if (!cap_valid(id)) return "unknown";
    return g_caps[id].name ? g_caps[id].name : "unknown";
}

const char *DnsMuxCapDesc(DNSMUX_CAP_ID id)
{
    if (!cap_valid(id)) return "";
    return g_caps[id].description ? g_caps[id].description : "";
}

/* ═══════════════════════════════════════════════════════════
 *  LOGGING
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCapLog(DNSMUX_CAP_ID id, const char *fmt, ...)
{
    if (!cap_valid(id)) return;
    if (!DnsMuxCapIsEnabled(id)) return;

    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-CAP[%02d:%s] %s",
        (int)id, DnsMuxCapName(id), buf);
}

VOID DnsMuxCapLogError(DNSMUX_CAP_ID id, const char *fmt, ...)
{
    if (!cap_valid(id)) return;

    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    /* خطاها حتی اگه cap خاموش باشه لاگ میشن */
    WdxControlLogAt(CC_LOG_ERROR,
        "DNSMUX-CAP[%02d:%s] ERR: %s",
        (int)id, DnsMuxCapName(id), buf);
}

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCapStats(DNSMUX_CAP_ID id, const char *metric, UINT64 value)
{
    if (!cap_valid(id) || !metric) return;

    DNSMUX_CAP_ENTRY *e = &g_caps[id];

    if (strcmp(metric, "hit") == 0) {
        InterlockedIncrement64(&e->hits);
    } else if (strcmp(metric, "miss") == 0) {
        InterlockedIncrement64(&e->misses);
    } else if (strcmp(metric, "error") == 0) {
        InterlockedIncrement64(&e->errors);
    } else if (strcmp(metric, "dropped") == 0) {
        InterlockedIncrement64(&e->dropped);
    } else {
        /* metric دلخواه — فعلاً نادیده */
        (void)value;
    }
}

UINT64 DnsMuxCapGetStats(DNSMUX_CAP_ID id, const char *metric)
{
    if (!cap_valid(id) || !metric) return 0;

    DNSMUX_CAP_ENTRY *e = &g_caps[id];

    if (strcmp(metric, "hit") == 0)     return (UINT64)e->hits;
    if (strcmp(metric, "miss") == 0)    return (UINT64)e->misses;
    if (strcmp(metric, "error") == 0)   return (UINT64)e->errors;
    if (strcmp(metric, "dropped") == 0) return (UINT64)e->dropped;
    return 0;
}

VOID DnsMuxCapReset(DNSMUX_CAP_ID id)
{
    if (!cap_valid(id)) return;
    DNSMUX_CAP_ENTRY *e = &g_caps[id];
    InterlockedExchange64(&e->hits, 0);
    InterlockedExchange64(&e->misses, 0);
    InterlockedExchange64(&e->errors, 0);
    InterlockedExchange64(&e->dropped, 0);
}

/* ═══════════════════════════════════════════════════════════
 *  REPORTING
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxControlSummary(VOID)
{
    WdxControlLogAt(CC_LOG_INFO,
        "════════════ DNSMUX CAPABILITIES SUMMARY ════════════\n");

    UINT32 on_count = 0;
    UINT32 off_count = 0;
    UINT64 total_hits = 0;
    UINT64 total_misses = 0;
    UINT64 total_errors = 0;
    UINT64 total_dropped = 0;

    for (UINT32 i = 1; i < DNSMUX_CAP_MAX; i++) {
        DNSMUX_CAP_ENTRY *e = &g_caps[i];
        if (!e->name) continue;

        BOOL enabled = (InterlockedCompareExchange(&e->enabled, 0, 0) != 0);
        if (enabled) on_count++; else off_count++;

        UINT64 h = (UINT64)e->hits;
        UINT64 m = (UINT64)e->misses;
        UINT64 er = (UINT64)e->errors;
        UINT64 dr = (UINT64)e->dropped;

        total_hits    += h;
        total_misses  += m;
        total_errors  += er;
        total_dropped += dr;

        /* فقط قابلیت‌هایی که آمار داشتن */
        if (h || m || er || dr) {
            WdxControlLogAt(CC_LOG_INFO,
                "  CAP[%02u] %-24s en=%s hit=%llu miss=%llu err=%llu drop=%llu\n",
                i, e->name,
                enabled ? "ON " : "OFF",
                (unsigned long long)h,
                (unsigned long long)m,
                (unsigned long long)er,
                (unsigned long long)dr);
        }
    }

    WdxControlLogAt(CC_LOG_INFO,
        "─────────────────────────────────────────────────────\n");
    WdxControlLogAt(CC_LOG_INFO,
        "TOTAL: on=%u off=%u | hits=%llu misses=%llu errors=%llu dropped=%llu\n",
        on_count, off_count,
        (unsigned long long)total_hits,
        (unsigned long long)total_misses,
        (unsigned long long)total_errors,
        (unsigned long long)total_dropped);
    WdxControlLogAt(CC_LOG_INFO,
        "════════════ END DNSMUX CAPABILITIES SUMMARY ════════\n");
}

VOID DnsMuxControlDumpCap(DNSMUX_CAP_ID id)
{
    if (!cap_valid(id)) return;
    DNSMUX_CAP_ENTRY *e = &g_caps[id];
    if (!e->name) return;

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-CAP[%02d] name=%s desc=%s enabled=%ld "
        "hit=%lld miss=%lld err=%lld drop=%lld\n",
        (int)id, e->name,
        e->description ? e->description : "",
        (long)InterlockedCompareExchange(&e->enabled, 0, 0),
        (long long)e->hits,
        (long long)e->misses,
        (long long)e->errors,
        (long long)e->dropped);
}

VOID DnsMuxControlDumpAll(VOID)
{
    WdxControlLogAt(CC_LOG_INFO, "──── DNSMUX CAPS DUMP ALL ────\n");
    for (UINT32 i = 1; i < DNSMUX_CAP_MAX; i++) {
        DnsMuxControlDumpCap((DNSMUX_CAP_ID)i);
    }
    WdxControlLogAt(CC_LOG_INFO, "──── END DUMP ────\n");
}

VOID DnsMuxControlReportToFile(const char *path)
{
    if (!path || !path[0]) return;

    FILE *f = NULL;
    if (fopen_s(&f, path, "w") != 0 || !f) return;

    fprintf(f, "=== DNSMUX CAPABILITIES REPORT ===\n\n");

    for (UINT32 i = 1; i < DNSMUX_CAP_MAX; i++) {
        DNSMUX_CAP_ENTRY *e = &g_caps[i];
        if (!e->name) continue;
        BOOL enabled = (InterlockedCompareExchange(&e->enabled, 0, 0) != 0);
        fprintf(f, "CAP[%02u] %-24s en=%s hit=%lld miss=%lld err=%lld drop=%lld\n",
                i, e->name,
                enabled ? "ON " : "OFF",
                (long long)e->hits,
                (long long)e->misses,
                (long long)e->errors,
                (long long)e->dropped);
    }

    fprintf(f, "\n=== END REPORT ===\n");
    fclose(f);
}