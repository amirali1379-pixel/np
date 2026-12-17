/*
 * nm_common.c — Shared helpers for new_modules.
 */

#include "wqe_nm_common.h"
#include "wqe_nm_config.h"
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Time                                                               */
/* ------------------------------------------------------------------ */

uint64_t nm_now_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER now;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t)(now.QuadPart * 1000ULL / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Atomic helpers                                                     */
/* ------------------------------------------------------------------ */

uint32_t nm_atomic_cas32(volatile uint32_t *dst, uint32_t expected,
                          uint32_t desired) {
#ifdef _WIN32
    return (uint32_t)InterlockedCompareExchange((volatile LONG *)dst,
                                                  (LONG)desired,
                                                  (LONG)expected);
#else
    return __sync_val_compare_and_swap(dst, expected, desired);
#endif
}

uint32_t nm_atomic_inc32(volatile uint32_t *dst) {
#ifdef _WIN32
    return (uint32_t)InterlockedIncrement((volatile LONG *)dst);
#else
    return __sync_add_and_fetch(dst, 1u);
#endif
}

uint64_t nm_atomic_load64(volatile uint64_t *src) {
#ifdef _WIN32
    /* InterlockedCompareExchange64 is available to MSVC x86 and x64.
     * Do not use GCC __sync builtins in the Win32 production target. */
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)src, 0, 0);
#else
    return __sync_fetch_and_add(src, 0u);
#endif
}

/* ------------------------------------------------------------------ */
/* Global context                                                     */
/* ------------------------------------------------------------------ */

struct NM_CTX {
    NM_CONFIG          cfg;
    struct NM_NAT           *nat;
    struct NM_DPI_EXT       *dpi_ext;
    struct NM_UDP_ENGINE    *udp_engine;
    struct NM_MTU_ACTIVATOR *mtu_activator;
    struct NM_SCHED_EXT     *sched_ext;
    struct NM_ROUTE_ENGINE  *route_engine;
    struct NM_ANTI_CENSOR   *anti_censor;
    NM_STATS           stats;
    int                inited;
    int                stats_lock_initialized;
    CRITICAL_SECTION   stats_lock;
};

static NM_CTX g_ctx;

int nm_is_inited(void) {
    return g_ctx.inited;
}

NM_STATUS nm_init(const char *config_path) {
    if (g_ctx.inited) return NM_OK;

    memset(&g_ctx, 0, sizeof(g_ctx));
    InitializeCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats_lock_initialized = 1;

    NM_STATUS st = nm_config_load(config_path, &g_ctx.cfg);
    if (st != NM_OK) {
        DeleteCriticalSection(&g_ctx.stats_lock);
        g_ctx.stats_lock_initialized = 0;
        return st;
    }

    /* Order matters: NAT and DPI ext are independent; route engine
     * depends on nothing but uses line definitions; udp_engine and
     * mtu_activator can be inited in any order after NAT (they don't
     * actually use NAT, but order makes integration cleaner). */

    if (g_ctx.cfg.nat.enabled) {
        st = nm_nat_init(&g_ctx.nat, config_path);
        if (st != NM_OK) goto fail;
    }
    if (g_ctx.cfg.dpi_ext.enabled) {
        st = nm_dpi_ext_init(&g_ctx.dpi_ext, config_path);
        if (st != NM_OK) goto fail;
    }
    if (g_ctx.cfg.udp_reliability.enabled || g_ctx.cfg.udp_multipath.enabled) {
        st = nm_udp_engine_init(&g_ctx.udp_engine, config_path);
        if (st != NM_OK) goto fail;
    }
    if (g_ctx.cfg.mtu_activator.enabled) {
        st = nm_mtu_activator_init(&g_ctx.mtu_activator, config_path);
        if (st != NM_OK) goto fail;
    }
    if (g_ctx.cfg.sched_ext.enabled) {
        st = nm_sched_ext_init(&g_ctx.sched_ext, config_path);
        if (st != NM_OK) goto fail;
    }
    if (g_ctx.cfg.route_engine.enabled) {
        st = nm_route_engine_init(&g_ctx.route_engine, config_path);
        if (st != NM_OK) goto fail;
    }
    if (g_ctx.cfg.anti_censor.enabled) {
        st = nm_anti_censor_init(&g_ctx.anti_censor, config_path);
        if (st != NM_OK) goto fail;
    }

    g_ctx.inited = 1;
    return NM_OK;

fail:
    nm_shutdown();
    return st;
}

void nm_shutdown(void) {
    if (g_ctx.anti_censor)        { nm_anti_censor_shutdown(g_ctx.anti_censor);        g_ctx.anti_censor = NULL; }
    if (g_ctx.route_engine)       { nm_route_engine_shutdown(g_ctx.route_engine);       g_ctx.route_engine = NULL; }
    if (g_ctx.sched_ext)          { nm_sched_ext_shutdown(g_ctx.sched_ext);             g_ctx.sched_ext = NULL; }
    if (g_ctx.mtu_activator)      { nm_mtu_activator_shutdown(g_ctx.mtu_activator);     g_ctx.mtu_activator = NULL; }
    if (g_ctx.udp_engine)         { nm_udp_engine_shutdown(g_ctx.udp_engine);           g_ctx.udp_engine = NULL; }
    if (g_ctx.dpi_ext)            { nm_dpi_ext_shutdown(g_ctx.dpi_ext);                 g_ctx.dpi_ext = NULL; }
    if (g_ctx.nat)                { nm_nat_shutdown(g_ctx.nat);                         g_ctx.nat = NULL; }
    if (g_ctx.stats_lock_initialized) {
        DeleteCriticalSection(&g_ctx.stats_lock);
        g_ctx.stats_lock_initialized = 0;
    }
    g_ctx.inited = 0;
}

/* ------------------------------------------------------------------ */
/* Accessors used by integration code                                */
/* ------------------------------------------------------------------ */

struct NM_NAT           *nm_ctx_nat(void)             { return g_ctx.nat; }
struct NM_DPI_EXT       *nm_ctx_dpi_ext(void)         { return g_ctx.dpi_ext; }
struct NM_UDP_ENGINE    *nm_ctx_udp_engine(void)      { return g_ctx.udp_engine; }
struct NM_MTU_ACTIVATOR *nm_ctx_mtu_activator(void)   { return g_ctx.mtu_activator; }
struct NM_SCHED_EXT     *nm_ctx_sched_ext(void)       { return g_ctx.sched_ext; }
struct NM_ROUTE_ENGINE  *nm_ctx_route_engine(void)    { return g_ctx.route_engine; }
struct NM_ANTI_CENSOR   *nm_ctx_anti_censor(void)     { return g_ctx.anti_censor; }
const struct NM_CONFIG  *nm_ctx_config(void)          { return (const struct NM_CONFIG *)&g_ctx.cfg; }

/* ------------------------------------------------------------------ */
/* Stats                                                              */
/* ------------------------------------------------------------------ */

void nm_get_stats(NM_STATS *out) {
    if (!out) return;
    if (!g_ctx.stats_lock_initialized) {
        memset(out, 0, sizeof(*out));
        return;
    }
    EnterCriticalSection(&g_ctx.stats_lock);
    *out = g_ctx.stats;
    LeaveCriticalSection(&g_ctx.stats_lock);
}

void nm_reset_stats(void) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    memset(&g_ctx.stats, 0, sizeof(g_ctx.stats));
    LeaveCriticalSection(&g_ctx.stats_lock);
}

void nm_stat_inc_nat_probes_sent(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.nat_probes_sent += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_nat_probes_ok(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.nat_probes_ok += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_nat_type(int t, uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    if (t < 0 || t >= 8) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.nat_types_detected[t] += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_dpi_reasm(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.dpi_reassembly_hits += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_dpi_ja4(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.dpi_ja4_computed += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_udp_mp(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.udp_multipath_sends += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_mtu_probe_sent(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.mtu_probes_sent += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_mtu_probe_acked(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.mtu_probes_acked += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_mtu_bh(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.mtu_blackholes_detected += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_route_failover(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.route_failovers += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_anti_censor_split(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.anti_censor_splits += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
void nm_stat_inc_anti_censor_pad(uint64_t n) {
    if (!g_ctx.stats_lock_initialized) return;
    EnterCriticalSection(&g_ctx.stats_lock);
    g_ctx.stats.anti_censor_pads += n;
    LeaveCriticalSection(&g_ctx.stats_lock);
}
