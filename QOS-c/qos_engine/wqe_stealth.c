/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_stealth.c
 *
 *  QoS Engine — Stealth / anti-DPI / desync implementation.
 *
 *  STANDALONE: وابسته به wqe_stealth.h, wqe_parser.h, wqe_flow.h,
 *              wqe_util.h, wqe_types.h.
 *
 *  پیاده‌سازی شامل:
 *      - Reorder (probabilistic، با ramp-up)
 *      - SNI fragmentation (split TLS ClientHello)
 *      - Fake TTL (decoy با TTL پایین)
 *      - Corruption (bit-flip / byte-swap / range)
 *      - Overlap (TCP segment duplicate with modification)
 *      - Window manipulation
 *      - IP-ID randomization / zero
 *      - TCP TS perturbation
 *      - DSCP wash
 *      - MSS clamp
 *      - Ghost fragment (frag drop)
 *      - Per-flow ramp-up state
 *      - Preset profiles
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeStealthInit: از WqeCoreInit
 *      - WqeStealthCreate: از WqeCoreInit
 *      - WqeStealthDecide/Apply: hot path بعد از policy
 *      - WqeStealthOnFlowCreate/Destroy: از flow lifecycle
 *      - WqeStealthHandshakeDone: برای flag per-flow
 *
 *  Copyright (c) 2024-2025
 *  
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_stealth.h"
#include "wqe_parser.h"
#include "wqe_flow.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Global state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct STEALTH_GLOBAL_S {
    volatile LONG     initialized;

    /* Registry */
    CRITICAL_SECTION  reg_lock;
    struct WQE_STEALTH_S **registry;
    uint32_t          reg_count;
    uint32_t          reg_capacity;

    /* Global stats */
    volatile LONG64   engines_live;
    volatile LONG64   total_applied;
    volatile LONG64   total_reorder;
    volatile LONG64   total_split;
    volatile LONG64   total_corrupt;
    volatile LONG64   total_fake_ttl;
} STEALTH_GLOBAL;

static STEALTH_GLOBAL g_stealth = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Per-flow ramp state
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Per-flow stealth state. Attached lazily to a flow via a hash table
 * keyed by flow hash. Contains ramp-up timer, handshake flag, counters.
 */

typedef struct FLOW_STEALTH_S {
    uint32_t      flow_hash;
    WQE_TIME_MS   ramp_start_ms;
    uint32_t      handshake_done;
    uint32_t      reorder_count;
    uint32_t      corrupt_count;
    uint32_t      pkt_count;
    int           in_use;
} FLOW_STEALTH;

#define FLOW_STEALTH_SLOTS  4096
#define FLOW_STEALTH_MASK   (FLOW_STEALTH_SLOTS - 1)

/* Bounds-check parser metadata before any packet-buffer access. */
static int stealth_packet_bounds_ok(const uint8_t *pkt, uint32_t pkt_len,
                                    const WQE_PARSED *parsed)
{
    const WQE_PACKET_VIEW *v;
    if (!pkt || !parsed) return 0;
    v = &parsed->view;
    if (v->l3_off > pkt_len || v->l3_len > pkt_len - v->l3_off)
        return 0;
    if (v->l4_off > pkt_len || v->l4_len > pkt_len - v->l4_off)
        return 0;
    if (v->payload_off > pkt_len ||
        v->payload_len > pkt_len - v->payload_off)
        return 0;
    if (parsed->is_ipv4 && v->l3_len < 20) return 0;
    if (parsed->is_ipv6 && v->l3_len < 40) return 0;
    return 1;
}

static int stealth_view_sane(const WQE_PARSED *parsed)
{
    const WQE_PACKET_VIEW *v;
    if (!parsed) return 0;
    v = &parsed->view;
    if (v->payload_off > UINT32_MAX - v->payload_len) return 0;
    if (v->l3_off > UINT32_MAX - v->l3_len) return 0;
    if (v->l4_off > UINT32_MAX - v->l4_len) return 0;
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Main stealth engine structure
 * ═══════════════════════════════════════════════════════════════════════ */

struct WQE_STEALTH_S {
    WQE_STEALTH_CFG   cfg;

    /* Per-flow state hash table */
    FLOW_STEALTH     *flows;

    /* Cumulative stats */
    uint64_t          decisions;
    uint64_t          applied;
    uint64_t          noop;

    uint64_t          reorder_requested;
    uint64_t          reorder_applied;
    uint64_t          reorder_skipped;
    uint32_t          reorder_queue_len;
    uint32_t          reorder_queue_peak;

    uint64_t          sni_split_attempts;
    uint64_t          sni_split_applied;
    uint64_t          sni_split_missed;

    uint64_t          fake_ttl_applied;
    uint64_t          fake_ttl_decoys_sent;

    uint64_t          corrupt_applied;
    uint64_t          corrupt_bytes_total;

    uint64_t          overlap_applied;
    uint64_t          win_change_applied;
    uint64_t          ipid_applied;
    uint64_t          ts_perturb_applied;
    uint64_t          dscp_wash_applied;
    uint64_t          mss_clamp_applied;

    uint32_t          ramp_flows_active;
    uint32_t          ramp_flows_peak;
    uint32_t          ramp_avg_factor_x100;

    WQE_TIME_MS       last_reorder_ms;
    WQE_TIME_MS       last_split_ms;
    WQE_TIME_MS       last_corrupt_ms;
    WQE_TIME_MS       last_fake_ttl_ms;

    /* Lock (قبلاً SRWLOCK بود؛ به WQE_SRW_LOCK تغییر یافت تا با
     * توابع wqe_srw_* هماهنگ باشد — type mismatch در MSVC.) */
    WQE_SRW_LOCK      lock;

    struct WQE_STEALTH_S *reg_next;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthRegistryAdd(WQE_STEALTH *st) {
    if (!st) return WQE_ERR_PARAM;

    EnterCriticalSection(&g_stealth.reg_lock);

    if (g_stealth.reg_count >= g_stealth.reg_capacity) {
        uint32_t nc = g_stealth.reg_capacity ? g_stealth.reg_capacity * 2 : 16;
        if (nc > 256) nc = 256;
        WQE_STEALTH **arr = (WQE_STEALTH **)WqeAllocZero(nc * sizeof(WQE_STEALTH *));
        if (!arr) {
            LeaveCriticalSection(&g_stealth.reg_lock);
            return WQE_ERR_NOMEM;
        }
        if (g_stealth.registry) {
            memcpy(arr, g_stealth.registry,
                    g_stealth.reg_count * sizeof(WQE_STEALTH *));
            WqeFree(g_stealth.registry);
        }
        g_stealth.registry = arr;
        g_stealth.reg_capacity = nc;
    }
    g_stealth.registry[g_stealth.reg_count++] = st;
    LeaveCriticalSection(&g_stealth.reg_lock);

    InterlockedIncrement64(&g_stealth.engines_live);
    return WQE_OK;
}

VOID WqeStealthRegistryRemove(WQE_STEALTH *st) {
    if (!st || !g_stealth.initialized) return;
    EnterCriticalSection(&g_stealth.reg_lock);
    for (uint32_t i = 0; i < g_stealth.reg_count; i++) {
        if (g_stealth.registry[i] == st) {
            g_stealth.registry[i] =
                g_stealth.registry[g_stealth.reg_count - 1];
            g_stealth.reg_count--;
            break;
        }
    }
    LeaveCriticalSection(&g_stealth.reg_lock);
    InterlockedDecrement64(&g_stealth.engines_live);
}

uint32_t WqeStealthRegistryIterate(WQE_STEALTH_ITER_FN fn, void *user) {
    if (!fn || !g_stealth.initialized) return 0;
    WQE_STEALTH *snap[64];
    uint32_t n = 0;
    EnterCriticalSection(&g_stealth.reg_lock);
    for (uint32_t i = 0; i < g_stealth.reg_count && n < 64; i++) {
        snap[n++] = g_stealth.registry[i];
    }
    LeaveCriticalSection(&g_stealth.reg_lock);
    uint32_t it = 0;
    for (uint32_t i = 0; i < n; i++) {
        it++;
        if (fn(snap[i], user) != 0) break;
    }
    return it;
}

uint32_t WqeStealthRegistryCount(VOID) {
    return g_stealth.initialized ? g_stealth.reg_count : 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Config defaults / presets
 * ═══════════════════════════════════════════════════════════════════════ */

static void stealth_cfg_defaults(WQE_STEALTH_CFG *c) {
    memset(c, 0, sizeof(*c));
    c->flags = WQE_STEALTH_F_INITIALIZED;
    c->enable = 0;
    c->aggressive = 0;
    c->profile_id = WQE_STEALTH_PROFILE_NONE;

    /* Reorder */
    c->reorder_mode = WQE_REORDER_OFF;
    c->reorder_ms = 0;
    c->reorder_prob = 40;
    c->reorder_jitter_ms = 5;
    c->reorder_max_queue = 64;
    c->reorder_burst_size = 4;
    c->reorder_ramp_ms = 3000;
    c->reorder_ramp_mode = WQE_RAMP_LINEAR;

    /* SNI split */
    c->sni_split_mode = WQE_SNI_SPLIT_AT_SNI;
    c->sni_split_offset = 0;
    c->sni_split_prob = 80;
    c->sni_chunk_max = 4;

    /* Fake TTL */
    c->fake_ttl_mode = WQE_FAKETTL_OFF;
    c->fake_ttl_value = 5;
    c->fake_ttl_prob = 50;

    /* Corruption */
    c->corrupt_mode = WQE_CORRUPT_OFF;
    c->corrupt_prob = 0;
    c->corrupt_bytes = 1;
    c->corrupt_offset_min = 0;
    c->corrupt_offset_max = 64;

    /* Overlap */
    c->overlap_mode = WQE_OVERLAP_OFF;
    c->overlap_prob = 0;
    c->overlap_extra_bytes = 1;

    /* Window */
    c->win_size_override = 0;
    c->win_size_jitter = 0;
    c->win_size_prob = 0;

    /* IP-ID */
    c->ipid_mode = 0;
    c->ipid_seq_start = 0;

    /* TS */
    c->ts_jitter_ms = 0;
    c->ts_offset = 0;

    /* DSCP wash */
    c->dscp_wash_mask = 0;

    /* MSS */
    c->mss_clamp = 0;

    c->global_prob = 100;
}

/* Keep runtime configuration inside bounded, well-defined ranges.
 * These limits protect the packet hot path from overflow and pathological
 * delays; they are not intended to disguise traffic from any detector. */
static void stealth_cfg_sanitize(WQE_STEALTH_CFG *c)
{
    if (!c) return;
    if (c->reorder_prob > 100) c->reorder_prob = 100;
    if (c->global_prob > 100) c->global_prob = 100;
    if (c->sni_split_prob > 100) c->sni_split_prob = 100;
    if (c->fake_ttl_prob > 100) c->fake_ttl_prob = 100;
    if (c->corrupt_prob > 100) c->corrupt_prob = 100;
    if (c->overlap_prob > 100) c->overlap_prob = 100;
    if (c->win_size_prob > 100) c->win_size_prob = 100;

    /* All time values are milliseconds. Bound them before signed math or
     * random-range helpers can see them. */
    if (c->reorder_ms > 60000u) c->reorder_ms = 60000u;
    if (c->reorder_jitter_ms > 60000u) c->reorder_jitter_ms = 60000u;
    if (c->reorder_ramp_ms > 3600000u) c->reorder_ramp_ms = 3600000u;
    if (c->ts_jitter_ms > 60000u) c->ts_jitter_ms = 60000u;

    if (c->reorder_max_queue > 4096u) c->reorder_max_queue = 4096u;
    if (c->reorder_burst_size > 1024u) c->reorder_burst_size = 1024u;
    if (c->sni_chunk_max > 64u) c->sni_chunk_max = 64u;
    if (c->corrupt_bytes > 65535u) c->corrupt_bytes = 65535u;
    if (c->corrupt_offset_max < c->corrupt_offset_min)
        c->corrupt_offset_max = c->corrupt_offset_min;
}

VOID WqeStealthDefaultCfg(WQE_STEALTH_CFG *out) {
    if (!out) return;
    stealth_cfg_defaults(out);
}

WQE_STATUS WqeStealthPresetAntiDpi(WQE_STEALTH_CFG *out) {
    if (!out) return WQE_ERR_PARAM;
    stealth_cfg_defaults(out);
    out->enable = 1;
    out->profile_id = WQE_STEALTH_PROFILE_ANTI_DPI;

    out->sni_split_mode = WQE_SNI_SPLIT_AT_SNI;
    out->sni_split_prob = 90;

    out->fake_ttl_mode = WQE_FAKETTL_DECOY_LOW;
    out->fake_ttl_value = 5;
    out->fake_ttl_prob = 60;

    out->overlap_mode = WQE_OVERLAP_DUP_PAYLOAD;
    out->overlap_prob = 40;

    out->flags = WQE_STEALTH_F_INITIALIZED |
                 WQE_STEALTH_F_SNI_SPLIT_ENABLED |
                 WQE_STEALTH_F_FAKE_TTL_ENABLED |
                 WQE_STEALTH_F_OVERLAP_ENABLED;
    return WQE_OK;
}

WQE_STATUS WqeStealthPresetAntiQos(WQE_STEALTH_CFG *out) {
    if (!out) return WQE_ERR_PARAM;
    stealth_cfg_defaults(out);
    out->enable = 1;
    out->profile_id = WQE_STEALTH_PROFILE_ANTI_QOS;

    out->reorder_mode = WQE_REORDER_PROBABILISTIC;
    out->reorder_ms = 15;
    out->reorder_prob = 30;
    out->reorder_jitter_ms = 5;
    out->reorder_ramp_ms = 5000;
    out->reorder_ramp_mode = WQE_RAMP_LOGISTIC;

    out->ipid_mode = 1;   /* random */

    out->ts_jitter_ms = 5;

    out->flags = WQE_STEALTH_F_INITIALIZED |
                 WQE_STEALTH_F_REORDER_ENABLED |
                 WQE_STEALTH_F_IPID_RANDOM |
                 WQE_STEALTH_F_TS_PERTURB;
    return WQE_OK;
}

WQE_STATUS WqeStealthPresetSilentKill(WQE_STEALTH_CFG *out) {
    if (!out) return WQE_ERR_PARAM;
    stealth_cfg_defaults(out);
    out->enable = 1;

    out->corrupt_mode = WQE_CORRUPT_BIT_FLIP;
    out->corrupt_prob = 100;
    out->corrupt_bytes = 1;

    out->flags = WQE_STEALTH_F_INITIALIZED |
                 WQE_STEALTH_F_CORRUPT_ENABLED;
    return WQE_OK;
}

WQE_STATUS WqeStealthPresetGaming(WQE_STEALTH_CFG *out) {
    if (!out) return WQE_ERR_PARAM;
    stealth_cfg_defaults(out);
    out->enable = 1;

    out->reorder_mode = WQE_REORDER_PROBABILISTIC;
    out->reorder_ms = 8;
    out->reorder_prob = 10;
    out->reorder_jitter_ms = 2;
    out->reorder_ramp_ms = 4000;
    out->reorder_ramp_mode = WQE_RAMP_EXPONENTIAL;

    out->flags = WQE_STEALTH_F_INITIALIZED |
                 WQE_STEALTH_F_REORDER_ENABLED;
    return WQE_OK;
}

WQE_STATUS WqeStealthPresetBalanced(WQE_STEALTH_CFG *out) {
    if (!out) return WQE_ERR_PARAM;
    stealth_cfg_defaults(out);
    out->enable = 1;

    out->reorder_mode = WQE_REORDER_PROBABILISTIC;
    out->reorder_ms = 10;
    out->reorder_prob = 20;
    out->reorder_ramp_ms = 3000;

    out->sni_split_mode = WQE_SNI_SPLIT_AT_SNI;
    out->sni_split_prob = 50;

    out->flags = WQE_STEALTH_F_INITIALIZED |
                 WQE_STEALTH_F_REORDER_ENABLED |
                 WQE_STEALTH_F_SNI_SPLIT_ENABLED;
    return WQE_OK;
}

WQE_STATUS WqeStealthPresetAggressive(WQE_STEALTH_CFG *out) {
    if (!out) return WQE_ERR_PARAM;
    stealth_cfg_defaults(out);
    out->enable = 1;
    out->aggressive = 1;

    out->reorder_mode = WQE_REORDER_PROBABILISTIC;
    out->reorder_ms = 20;
    out->reorder_prob = 50;
    out->reorder_jitter_ms = 10;
    out->reorder_ramp_ms = 2000;

    out->sni_split_mode = WQE_SNI_SPLIT_AT_SNI;
    out->sni_split_prob = 100;

    out->fake_ttl_mode = WQE_FAKETTL_TRIPLE;
    out->fake_ttl_value = 5;
    out->fake_ttl_prob = 100;

    out->overlap_mode = WQE_OVERLAP_DUP_PAYLOAD;
    out->overlap_prob = 60;

    out->corrupt_mode = WQE_CORRUPT_BIT_FLIP;
    out->corrupt_prob = 5;

    out->ipid_mode = 1;
    out->ts_jitter_ms = 10;

    out->flags = WQE_STEALTH_F_INITIALIZED |
                 WQE_STEALTH_F_REORDER_ENABLED |
                 WQE_STEALTH_F_SNI_SPLIT_ENABLED |
                 WQE_STEALTH_F_FAKE_TTL_ENABLED |
                 WQE_STEALTH_F_CORRUPT_ENABLED |
                 WQE_STEALTH_F_OVERLAP_ENABLED |
                 WQE_STEALTH_F_IPID_RANDOM |
                 WQE_STEALTH_F_TS_PERTURB |
                 WQE_STEALTH_F_COMBO |
                 WQE_STEALTH_F_AGGRESSIVE;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthInit(void) {
    if (InterlockedCompareExchange(&g_stealth.initialized, 0, 0)) {
        return WQE_OK;
    }
    memset(&g_stealth, 0, sizeof(g_stealth));
    InitializeCriticalSection(&g_stealth.reg_lock);
    InterlockedExchange(&g_stealth.initialized, 1);
    WqeLog(WQE_LOG_INFO, "Stealth subsystem initialized");
    return WQE_OK;
}

VOID WqeStealthShutdown(void) {
    if (!InterlockedCompareExchange(&g_stealth.initialized, 0, 0)) return;

    EnterCriticalSection(&g_stealth.reg_lock);
    if (g_stealth.registry) {
        WqeFree(g_stealth.registry);
        g_stealth.registry = NULL;
    }
    g_stealth.reg_count = 0;
    g_stealth.reg_capacity = 0;
    LeaveCriticalSection(&g_stealth.reg_lock);
    DeleteCriticalSection(&g_stealth.reg_lock);

    InterlockedExchange(&g_stealth.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Stealth subsystem shutdown");
}

WQE_STEALTH *WqeStealthCreate(const WQE_STEALTH_CFG *cfg_in) {
    WQE_STEALTH_CFG local;
    if (cfg_in) {
        local = *cfg_in;
    } else {
        stealth_cfg_defaults(&local);
    }

    if (!InterlockedCompareExchange(&g_stealth.initialized, 0, 0)) {
        WqeStealthInit();
    }

    WQE_STEALTH *st = (WQE_STEALTH *)WqeAllocZero(sizeof(WQE_STEALTH));
    if (!st) return NULL;

    stealth_cfg_sanitize(&local);
    st->cfg = local;
    st->flows = (FLOW_STEALTH *)WqeAllocZero(
                  FLOW_STEALTH_SLOTS * sizeof(FLOW_STEALTH));
    if (!st->flows) {
        WqeFree(st);
        return NULL;
    }

    wqe_srw_init(&st->lock);
    st->reg_next = NULL;

    WqeStealthRegistryAdd(st);

    WqeLog(WQE_LOG_INFO,
            "Stealth engine created: enable=%d profile=%u",
            local.enable, local.profile_id);
    return st;
}

VOID WqeStealthDestroy(WQE_STEALTH *st) {
    if (!st) return;
    WqeStealthRegistryRemove(st);
    if (st->flows) WqeFree(st->flows);
    WqeFree(st);
}

WQE_STEALTH *WqeStealthGlobal(void) {
    if (!g_stealth.initialized) return NULL;
    WQE_STEALTH *found = NULL;
    EnterCriticalSection(&g_stealth.reg_lock);
    found = g_stealth.reg_count ? g_stealth.registry[0] : NULL;
    LeaveCriticalSection(&g_stealth.reg_lock);
    return found;
}

WQE_STATUS WqeStealthReset(WQE_STEALTH *st) {
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    if (st->flows) {
        memset(st->flows, 0,
                FLOW_STEALTH_SLOTS * sizeof(FLOW_STEALTH));
    }
    st->decisions = 0;
    st->applied = 0;
    st->noop = 0;
    st->reorder_requested = 0;
    st->reorder_applied = 0;
    st->sni_split_attempts = 0;
    st->sni_split_applied = 0;
    st->corrupt_applied = 0;
    st->fake_ttl_applied = 0;
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthConfigure(WQE_STEALTH *st, const WQE_STEALTH_CFG *cfg) {
    if (!st || !cfg) return WQE_ERR_PARAM;
    WQE_STEALTH_CFG safe_cfg = *cfg;
    stealth_cfg_sanitize(&safe_cfg);
    wqe_srw_excl(&st->lock);
    st->cfg = safe_cfg;
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthGetCfg(const WQE_STEALTH *st, WQE_STEALTH_CFG *out) {
    if (!st || !out) return WQE_ERR_PARAM;
    *out = st->cfg;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Per-flow state
 * ═══════════════════════════════════════════════════════════════════════ */

static FLOW_STEALTH *flow_state_get(WQE_STEALTH *st, uint32_t flow_hash,
                                      int create, WQE_TIME_MS now_ms)
{
    if (!st->flows) return NULL;

    uint32_t idx = flow_hash & FLOW_STEALTH_MASK;
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (idx + i) & FLOW_STEALTH_MASK;
        FLOW_STEALTH *f = &st->flows[k];
        if (f->in_use && f->flow_hash == flow_hash) return f;
    }

    if (!create) return NULL;

    /* Create in first empty slot */
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (idx + i) & FLOW_STEALTH_MASK;
        FLOW_STEALTH *f = &st->flows[k];
        if (!f->in_use) {
            memset(f, 0, sizeof(*f));
            f->flow_hash = flow_hash;
            f->ramp_start_ms = now_ms;
            f->in_use = 1;
            return f;
        }
    }
    return NULL;
}

VOID WqeStealthOnFlowCreate(WQE_STEALTH *st, WQE_FLOW *flow) {
    if (!st || !flow) return;
    wqe_srw_excl(&st->lock);
    flow_state_get(st, flow->hash, 1, wqe_now_ms());
    wqe_srw_unexcl(&st->lock);
}

VOID WqeStealthOnFlowDestroy(WQE_STEALTH *st, WQE_FLOW *flow) {
    if (!st || !flow) return;
    wqe_srw_excl(&st->lock);
    if (st->flows) {
        uint32_t idx = flow->hash & FLOW_STEALTH_MASK;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (idx + i) & FLOW_STEALTH_MASK;
            if (st->flows[k].in_use &&
                st->flows[k].flow_hash == flow->hash) {
                st->flows[k].in_use = 0;
                break;
            }
        }
    }
    wqe_srw_unexcl(&st->lock);
}

int WqeStealthHandshakeDone(WQE_STEALTH *st, WQE_FLOW *flow) {
    if (!st || !flow) return 0;
    wqe_srw_shared(&st->lock);
    FLOW_STEALTH *f = flow_state_get(st, flow->hash, 0, 0);
    int done = f ? (int)f->handshake_done : 0;
    wqe_srw_unshared(&st->lock);
    return done;
}

VOID WqeStealthMarkHandshakeDone(WQE_STEALTH *st, WQE_FLOW *flow) {
    if (!st || !flow) return;
    wqe_srw_excl(&st->lock);
    FLOW_STEALTH *f = flow_state_get(st, flow->hash, 1, wqe_now_ms());
    if (f) f->handshake_done = 1;
    wqe_srw_unexcl(&st->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Ramp-up
 * ═══════════════════════════════════════════════════════════════════════ */

static double ramp_compute(uint8_t mode, double t) {
    /* t in [0, 1] → factor in [0, 1] */
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    switch (mode) {
    case WQE_RAMP_LINEAR:      return t;
    case WQE_RAMP_EXPONENTIAL: return 1.0 - exp(-5.0 * t);
    case WQE_RAMP_LOGISTIC:    return 1.0 / (1.0 + exp(-10.0 * (t - 0.5)));
    case WQE_RAMP_STEPPED:     return (t < 0.33) ? 0.33
                                    : (t < 0.66) ? 0.66 : 1.0;
    default: return t;
    }
}

double WqeStealthRampFactor(WQE_STEALTH *st, WQE_FLOW *flow,
                              WQE_TIME_MS now_ms)
{
    if (!st || !flow) return 1.0;

    wqe_srw_excl(&st->lock);
    FLOW_STEALTH *f = flow_state_get(st, flow->hash, 1, now_ms);
    if (!f) {
        wqe_srw_unexcl(&st->lock);
        return 1.0;
    }

    uint32_t ramp_ms = st->cfg.reorder_ramp_ms;
    if (ramp_ms == 0) {
        wqe_srw_unexcl(&st->lock);
        return 1.0;
    }

    WQE_TIME_MS elapsed = now_ms - f->ramp_start_ms;
    double t = (double)elapsed / (double)ramp_ms;
    double factor = ramp_compute(st->cfg.reorder_ramp_mode, t);

    /* Track active ramp flows */
    if (t < 1.0) {
        /* already counted implicitly */
    }

    wqe_srw_unexcl(&st->lock);
    return factor;
}

VOID WqeStealthRampReset(WQE_STEALTH *st, WQE_FLOW *flow) {
    if (!st || !flow) return;
    wqe_srw_excl(&st->lock);
    FLOW_STEALTH *f = flow_state_get(st, flow->hash, 1, wqe_now_ms());
    if (f) f->ramp_start_ms = wqe_now_ms();
    wqe_srw_unexcl(&st->lock);
}

uint32_t WqeStealthApplyRamp(WQE_STEALTH *st, WQE_FLOW *flow,
                               uint32_t base_delay_ms,
                               WQE_TIME_MS now_ms)
{
    double factor = WqeStealthRampFactor(st, flow, now_ms);
    return (uint32_t)((double)base_delay_ms * factor);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Reorder decision
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeStealthShouldReorder(WQE_STEALTH *st, WQE_FLOW *flow) {
    if (!st) return 0;
    if (!(st->cfg.flags & WQE_STEALTH_F_REORDER_ENABLED)) return 0;
    if (st->cfg.reorder_mode == WQE_REORDER_OFF) return 0;

    wqe_srw_excl(&st->lock);
    uint32_t prob = st->cfg.reorder_prob;
    if (prob == 0) prob = 40;
    if (prob > 100) prob = 100;

    int result = ((uint32_t)WqeRandRange(99) < prob) ? 1 : 0;

    if (result) st->reorder_requested++;
    wqe_srw_unexcl(&st->lock);
    (VOID)flow;
    return result;
}

uint32_t WqeStealthReorderDelay(WQE_STEALTH *st, WQE_FLOW *flow,
                                  WQE_TIME_MS now_ms)
{
    if (!st || !flow) return 0;

    wqe_srw_excl(&st->lock);

    uint32_t base = st->cfg.reorder_ms;
    if (base == 0) {
        wqe_srw_unexcl(&st->lock);
        return 0;
    }

    /* Ramp-up */
    FLOW_STEALTH *f = flow_state_get(st, flow->hash, 1, now_ms);
    double factor = 1.0;
    if (f && st->cfg.reorder_ramp_ms > 0) {
        WQE_TIME_MS el = now_ms - f->ramp_start_ms;
        double t = (double)el / (double)st->cfg.reorder_ramp_ms;
        factor = ramp_compute(st->cfg.reorder_ramp_mode, t);
    }

    int32_t base_ramped = (int32_t)((double)base * factor);

    /* Jitter */
    int32_t jitter = 0;
    if (st->cfg.reorder_jitter_ms > 0) {
        jitter = WqeRandSigned((int32_t)st->cfg.reorder_jitter_ms);
    }

    int32_t final_ms = base_ramped + jitter;
    if (final_ms < 0) final_ms = 0;

    st->reorder_applied++;
    st->last_reorder_ms = now_ms;

    wqe_srw_unexcl(&st->lock);
    return (uint32_t)final_ms;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — SNI fragmentation helpers
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeStealthIsClientHello(const uint8_t *pkt,
                              const WQE_PARSED *parsed)
{
    if (!pkt || !stealth_view_sane(parsed)) return 0;
    if (!parsed->is_tcp) return 0;
    if (parsed->view.payload_len < 6) return 0;

    const uint8_t *p = pkt + parsed->view.payload_off;
    if (p[0] != 0x16) return 0;   /* TLS handshake */
    /* Skip record layer */
    if (p[5] != 0x01) return 0;   /* ClientHello */
    return 1;
}

uint32_t WqeStealthFindSniOffset(const uint8_t *pkt,
                                   const WQE_PARSED *parsed,
                                   uint32_t *out_sni_len)
{
    uint32_t payload_len, off, record_end, handshake_end, ext_end;
    const uint8_t *p;
    uint32_t base;

    if (out_sni_len) *out_sni_len = 0;
    if (!pkt || !stealth_view_sane(parsed) || !parsed->is_tcp) return 0;

    base = parsed->view.payload_off;
    payload_len = parsed->view.payload_len;
    if (payload_len < 9) return 0;
    p = pkt + base;

    /* Only inspect a complete TLS record and ClientHello handshake. */
    if (p[0] != 0x16 || p[1] != 0x03) return 0;
    {
        uint32_t rec_len = wqe_be16(p + 3);
        if (rec_len < 4 || rec_len > payload_len - 5) return 0;
        record_end = 5 + rec_len;
    }
    if (p[5] != 0x01 || record_end < 9) return 0;
    {
        uint32_t hs_len = ((uint32_t)p[6] << 16) |
                          ((uint32_t)p[7] << 8) | (uint32_t)p[8];
        if (hs_len > record_end - 9) return 0;
        handshake_end = 9 + hs_len;
    }

    off = 9;
    if (off > handshake_end || handshake_end - off < 34) return 0;
    off += 34; /* client_version + random */

    /* session_id */
    if (off >= handshake_end) return 0;
    {
        uint32_t n = p[off++];
        if (n > handshake_end - off) return 0;
        off += n;
    }

    /* cipher_suites */
    if (handshake_end - off < 2) return 0;
    {
        uint32_t n = wqe_be16(p + off);
        off += 2;
        if (n > handshake_end - off || (n & 1u)) return 0;
        off += n;
    }

    /* compression_methods */
    if (off >= handshake_end) return 0;
    {
        uint32_t n = p[off++];
        if (n > handshake_end - off) return 0;
        off += n;
    }

    /* Extensions */
    if (off == handshake_end || handshake_end - off < 2) return 0;
    {
        uint32_t n = wqe_be16(p + off);
        off += 2;
        if (n > handshake_end - off) return 0;
        ext_end = off + n;
    }

    while (off < ext_end) {
        uint32_t elen, data_off;
        uint16_t etype;
        if (ext_end - off < 4) return 0;
        etype = wqe_be16(p + off);
        elen = wqe_be16(p + off + 2);
        off += 4;
        if (elen > ext_end - off) return 0;
        data_off = off;

        if (etype == 0x0000) {
            uint32_t list_len, name_len;
            if (elen < 5) return 0;
            list_len = wqe_be16(p + data_off);
            if (list_len < 3 || list_len > elen - 2) return 0;
            if (p[data_off + 2] != 0x00) return 0;
            name_len = wqe_be16(p + data_off + 3);
            if (name_len == 0 || name_len > elen - 5 ||
                name_len > list_len - 3) return 0;
            if (out_sni_len) *out_sni_len = name_len;
            return base + data_off + 5;
        }
        off += elen;
    }
    return 0;
}

uint32_t WqeStealthComputeSplitOffset(uint8_t mode,
                                        uint32_t fixed_off,
                                        uint32_t pkt_len,
                                        uint32_t sni_off)
{
    switch (mode) {
    case WQE_SNI_SPLIT_OFF:
        return 0;
    case WQE_SNI_SPLIT_FIXED:
        if (fixed_off == 0 || fixed_off >= pkt_len) return 0;
        return fixed_off;
    case WQE_SNI_SPLIT_RANDOM:
        if (pkt_len < WQE_STL_MIN_SPLIT_OFFSET * 2) return 0;
        return WQE_STL_MIN_SPLIT_OFFSET +
               WqeRandRange(pkt_len - WQE_STL_MIN_SPLIT_OFFSET * 2);
    case WQE_SNI_SPLIT_AT_SNI:
        if (sni_off == 0) return 0;
        /* Split in the middle of the SNI */
        return sni_off + 1;
    case WQE_SNI_SPLIT_TWO_COPIES:
        return WQE_STL_MIN_SPLIT_OFFSET;
    default:
        return 0;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Fake TTL
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthMakeDecoy(const uint8_t *pkt, uint32_t pkt_len,
                                 const WQE_PARSED *parsed,
                                 uint8_t fake_ttl,
                                 uint8_t *out_decoy_pkt,
                                 uint32_t out_cap,
                                 uint32_t *out_len)
{
    if (!pkt || !parsed || !out_decoy_pkt || !out_len)
        return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (out_cap < pkt_len) return WQE_ERR_OVERFLOW;

    memcpy(out_decoy_pkt, pkt, pkt_len);

    if (parsed->is_ipv4) {
        uint32_t l3 = parsed->view.l3_off;
        out_decoy_pkt[l3 + 8] = fake_ttl;
        /* Recompute IP checksum */
        out_decoy_pkt[l3 + 10] = 0;
        out_decoy_pkt[l3 + 11] = 0;
        uint32_t sum = 0;
        uint32_t ihl = parsed->view.l3_len;
        for (uint32_t i = 0; i + 1 < ihl; i += 2) {
            sum += ((uint32_t)out_decoy_pkt[l3 + i] << 8) |
                   out_decoy_pkt[l3 + i + 1];
        }
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        wqe_wbe16(out_decoy_pkt + l3 + 10, (uint16_t)(~sum));
    } else if (parsed->is_ipv6) {
        uint32_t l3 = parsed->view.l3_off;
        out_decoy_pkt[l3 + 7] = fake_ttl;
    }

    *out_len = pkt_len;
    return WQE_OK;
}

WQE_STATUS WqeStealthMakeFakeSyn(const uint8_t *pkt, uint32_t pkt_len,
                                   const WQE_PARSED *parsed,
                                   uint8_t fake_ttl,
                                   uint8_t *out_pkt,
                                   uint32_t out_cap,
                                   uint32_t *out_len)
{
    return WqeStealthMakeDecoy(pkt, pkt_len, parsed, fake_ttl,
                                out_pkt, out_cap, out_len);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Corruption
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthCorruptBit(uint8_t *pkt, uint32_t pkt_len,
                                   const WQE_PARSED *parsed,
                                   uint32_t offset)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (parsed->view.payload_len == 0) return WQE_ERR_NOTFOUND;

    uint32_t base = parsed->view.payload_off;
    uint32_t max_off = parsed->view.payload_len;
    if (offset >= max_off) offset = max_off - 1;

    uint32_t target = base + offset;
    if (target >= pkt_len) return WQE_ERR_PARAM;

    uint8_t bit = (uint8_t)(1u << (WqeRandRange(7)));
    pkt[target] ^= bit;

    /* Recompute TCP/UDP checksum */
    if (parsed->is_tcp || parsed->is_udp) {
        WQE_PACKET_VIEW tmp = parsed->view;
        WqeRecomputeL4Csum(pkt, pkt_len, &tmp);
    }

    return WQE_OK;
}

WQE_STATUS WqeStealthCorruptRange(uint8_t *pkt, uint32_t pkt_len,
                                    const WQE_PARSED *parsed,
                                    uint32_t offset, uint32_t n_bytes,
                                    uint8_t xor_mask)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (parsed->view.payload_len == 0) return WQE_ERR_NOTFOUND;

    uint32_t base = parsed->view.payload_off;
    uint32_t max_off = parsed->view.payload_len;

    if (offset >= max_off) offset = 0;
    uint32_t avail = max_off - offset;
    if (n_bytes > avail) n_bytes = avail;
    if (n_bytes > WQE_STL_MAX_CORRUPT_BYTES) n_bytes = WQE_STL_MAX_CORRUPT_BYTES;

    for (uint32_t i = 0; i < n_bytes; i++) {
        uint32_t target = base + offset + i;
        if (target >= pkt_len) break;
        pkt[target] ^= xor_mask;
    }

    if (parsed->is_tcp || parsed->is_udp) {
        WQE_PACKET_VIEW tmp = parsed->view;
        WqeRecomputeL4Csum(pkt, pkt_len, &tmp);
    }
    return WQE_OK;
}

WQE_STATUS WqeStealthCorrupt(uint8_t *pkt, uint32_t pkt_len,
                                const WQE_PARSED *parsed,
                                uint8_t mode,
                                uint32_t offset_min,
                                uint32_t offset_max,
                                uint32_t n_bytes,
                                WQE_TIME_MS now_ms)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (parsed->view.payload_len == 0) return WQE_ERR_NOTFOUND;

    uint32_t payload_len = parsed->view.payload_len;
    if (offset_max >= payload_len) offset_max = payload_len - 1;
    if (offset_min > offset_max) offset_min = 0;

    uint32_t range = offset_max - offset_min;
    uint32_t offset = offset_min;
    if (range > 0) offset = offset_min + WqeRandRange(range);

    switch (mode) {
    case WQE_CORRUPT_BIT_FLIP:
        return WqeStealthCorruptBit(pkt, pkt_len, parsed, offset);

    case WQE_CORRUPT_BYTE_SWAP:
        if (offset + 1 < payload_len) {
            uint32_t base = parsed->view.payload_off;
            uint8_t t = pkt[base + offset];
            pkt[base + offset] = pkt[base + offset + 1];
            pkt[base + offset + 1] = t;
            if (parsed->is_tcp || parsed->is_udp) {
                WQE_PACKET_VIEW tmp = parsed->view;
                WqeRecomputeL4Csum(pkt, pkt_len, &tmp);
            }
        }
        return WQE_OK;

    case WQE_CORRUPT_RANGE:
    {
        uint8_t mask = (uint8_t)(WqeRandRange(255) | 1);
        return WqeStealthCorruptRange(pkt, pkt_len, parsed, offset,
                                        n_bytes, mask);
    }

    case WQE_CORRUPT_HEADER_MAGIC:
        /* Corrupt a byte in the L4 header */
        if (parsed->view.l4_len > 0) {
            uint32_t target = parsed->view.l4_off +
                              WqeRandRange(parsed->view.l4_len - 1);
            pkt[target] ^= 0xFF;
        }
        return WQE_OK;

    case WQE_CORRUPT_LAST_BYTE:
        return WqeStealthCorruptBit(pkt, pkt_len, parsed,
                                     payload_len - 1);

    default:
        return WQE_ERR_PARAM;
    }
    (VOID)now_ms;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Overlap
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthOverlapDup(const uint8_t *pkt, uint32_t pkt_len,
                                   const WQE_PARSED *parsed,
                                   uint32_t extra_bytes,
                                   uint8_t *out_extra_pkt,
                                   uint32_t out_cap,
                                   uint32_t *out_extra_len)
{
    if (!pkt || !parsed || !out_extra_pkt || !out_extra_len)
        return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (out_cap < pkt_len) return WQE_ERR_OVERFLOW;

    memcpy(out_extra_pkt, pkt, pkt_len);

    /* Modify a byte in the payload */
    if (parsed->view.payload_len > 0) {
        uint32_t idx = (uint32_t)WqeRandRange(parsed->view.payload_len - 1);
        uint32_t target = parsed->view.payload_off + idx;
        out_extra_pkt[target] ^= (uint8_t)(1u << WqeRandRange(7));
        if (parsed->is_tcp || parsed->is_udp) {
            WQE_PACKET_VIEW tmp = parsed->view;
            WqeRecomputeL4Csum(out_extra_pkt, pkt_len, &tmp);
        }
    }

    *out_extra_len = pkt_len;
    (VOID)extra_bytes;
    return WQE_OK;
}

WQE_STATUS WqeStealthOverlapTrim(uint8_t *pkt, uint32_t *pkt_len,
                                    const WQE_PARSED *parsed,
                                    uint32_t new_len)
{
    if (!pkt || !pkt_len || !parsed) return WQE_ERR_PARAM;
    if (new_len >= *pkt_len) return WQE_ERR_PARAM;
    if (new_len < parsed->view.l3_off + 20) return WQE_ERR_PARAM;

    /* Truncate packet */
    *pkt_len = new_len;

    /* Fix IP total length */
    if (parsed->is_ipv4) {
        uint32_t l3 = parsed->view.l3_off;
        uint32_t new_total = new_len - l3;
        wqe_wbe16(pkt + l3 + 2, (uint16_t)new_total);
        /* Recompute IP checksum */
        pkt[l3 + 10] = 0;
        pkt[l3 + 11] = 0;
        uint32_t sum = 0;
        uint32_t ihl = parsed->view.l3_len;
        for (uint32_t i = 0; i + 1 < ihl; i += 2) {
            sum += ((uint32_t)pkt[l3 + i] << 8) | pkt[l3 + i + 1];
        }
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        wqe_wbe16(pkt + l3 + 10, (uint16_t)(~sum));
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Window / IP-ID / TS / DSCP / MSS
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthSetWindow(uint8_t *pkt, uint32_t pkt_len,
                                 const WQE_PARSED *parsed,
                                 uint16_t new_window)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (!parsed->is_tcp) return WQE_ERR_PARAM;
    return WqeModifyTcpWin(pkt, pkt_len, &((WQE_PARSED *)parsed)->view,
                            new_window);
}

WQE_STATUS WqeStealthPerturbTs(uint8_t *pkt, uint32_t pkt_len,
                                 const WQE_PARSED *parsed,
                                 int32_t delta)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (!parsed->view.has_ts) return WQE_ERR_NOTFOUND;

    uint32_t old_ts = parsed->view.ts_val;
    int64_t new_ts = (int64_t)old_ts + (int64_t)delta;
    if (new_ts < 0) new_ts = 0;
    if (new_ts > 0xFFFFFFFF) new_ts = 0xFFFFFFFF;

    return WqeModifyTcpTs(pkt, pkt_len, &((WQE_PARSED *)parsed)->view,
                           (uint32_t)new_ts);
}

WQE_STATUS WqeStealthSetIpId(uint8_t *pkt, uint32_t pkt_len,
                               const WQE_PARSED *parsed,
                               uint16_t new_id)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    return WqeModifyIpId(pkt, pkt_len, &((WQE_PARSED *)parsed)->view,
                          new_id);
}

WQE_STATUS WqeStealthWashDscp(uint8_t *pkt, uint32_t pkt_len,
                                const WQE_PARSED *parsed,
                                uint8_t mask)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (mask == 0) return WQE_OK;

    if (parsed->is_ipv4 && parsed->view.l3_off + 2 <= pkt_len) {
        pkt[parsed->view.l3_off + 1] &= mask;
        WQE_PACKET_VIEW tmp = parsed->view;
        WqeRecomputeIpCsum(pkt, pkt_len, &tmp);
    } else if (parsed->is_ipv6) {
        uint8_t tc = (uint8_t)(((pkt[0] & 0x0F) << 4) | (pkt[1] >> 4));
        tc &= mask;
        pkt[0] = (uint8_t)((pkt[0] & 0xF0) | (tc >> 4));
        pkt[1] = (uint8_t)(((tc & 0x0F) << 4) | (pkt[1] & 0x0F));
    }
    return WQE_OK;
}

WQE_STATUS WqeStealthClampMss(uint8_t *pkt, uint32_t pkt_len,
                                const WQE_PARSED *parsed,
                                uint16_t new_mss)
{
    if (!pkt || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, pkt_len, parsed))
        return WQE_ERR_PARAM;
    if (!parsed->is_tcp) return WQE_ERR_PARAM;
    return WqeClampMss(pkt, pkt_len, &((WQE_PARSED *)parsed)->view,
                        new_mss);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Ghost fragment
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthGhostFragment(uint8_t *pkt, uint32_t *pkt_len,
                                     const WQE_PARSED *parsed,
                                     uint32_t keep_l4_bytes)
{
    if (!pkt || !pkt_len || !parsed) return WQE_ERR_PARAM;

    uint32_t new_len = *pkt_len;
    WQE_STATUS s = WqeTruncateAsFragment(pkt, *pkt_len,
                                           keep_l4_bytes, &new_len);
    if (s != WQE_OK) return s;

    *pkt_len = new_len;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Main decide
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthDecide(WQE_STEALTH *st, WQE_FLOW *flow,
                              const WQE_PARSED *parsed,
                              uint32_t pkt_len,
                              int is_outbound,
                              WQE_TIME_MS now_ms,
                              WQE_STEALTH_DEC *out)
{
    if (!st || !out) return WQE_ERR_PARAM;
    if (!st->cfg.enable) {
        wqe_stealth_dec_init(out);
        out->rc = WQE_STL_RC_NOOP;
        return WQE_OK;
    }

    memset(out, 0, sizeof(*out));
    out->rc = WQE_STL_RC_NOOP;
    out->reason = WQE_STL_REASON_OFF;
    out->applied_at_ms = now_ms;

    st->decisions++;

    /* ─── Global probability ─── */
    if (st->cfg.global_prob < 100) {
        if ((uint32_t)WqeRandRange(99) >= st->cfg.global_prob) {
            return WQE_OK;
        }
    }

    /* ─── Reorder ─── */
    if (st->cfg.flags & WQE_STEALTH_F_REORDER_ENABLED &&
        st->cfg.reorder_mode != WQE_REORDER_OFF) {
        uint32_t prob = st->cfg.reorder_prob ? st->cfg.reorder_prob : 40;
        if ((uint32_t)WqeRandRange(99) < prob) {
            uint32_t delay = WqeStealthReorderDelay(st, flow, now_ms);
            if (delay > 0) {
                out->do_reorder = 1;
                out->reorder_delay_ms = delay;
                out->flags |= WQE_STL_ACT_REORDER;
                out->reason = WQE_STL_REASON_PROBABILITY;
            }
        }
    }

    /* ─── SNI split ───
     * NOTE: WqeStealthDecide does NOT receive the raw packet buffer, so
     * we cannot call WqeStealthIsClientHello() here (it needs `pkt`).
     * The previous code passed `parsed` cast to `const uint8_t *`,
     * which read random bytes from the WQE_PARSED struct — undefined
     * behavior. Instead, do a cheap structural pre-check here, and let
     * WqeStealthApply() — which DOES have the packet — call
     * WqeStealthFindSniOffset() to confirm SNI is actually present
     * before splitting.
     */
    if (st->cfg.flags & WQE_STEALTH_F_SNI_SPLIT_ENABLED &&
        parsed && parsed->is_tcp &&
        parsed->view.payload_len >= 6) {
        uint32_t prob = st->cfg.sni_split_prob ? st->cfg.sni_split_prob : 80;
        if ((uint32_t)WqeRandRange(99) < prob) {
            out->do_split = 1;
            out->flags |= WQE_STL_ACT_SPLIT;
            out->reason = WQE_STL_REASON_HANDSHAKE;
        }
    }

    /* ─── Fake TTL ─── */
    if (st->cfg.flags & WQE_STEALTH_F_FAKE_TTL_ENABLED &&
        st->cfg.fake_ttl_mode != WQE_FAKETTL_OFF) {
        uint32_t prob = st->cfg.fake_ttl_prob ? st->cfg.fake_ttl_prob : 50;
        if ((uint32_t)WqeRandRange(99) < prob) {
            out->do_fake_ttl = 1;
            out->fake_ttl = st->cfg.fake_ttl_value
                          ? st->cfg.fake_ttl_value : 5;
            out->decoy_count = (st->cfg.fake_ttl_mode == WQE_FAKETTL_TRIPLE)
                             ? 3 : 1;
            for (uint8_t i = 0; i < out->decoy_count; i++) {
                out->decoy_ttl[i] = (uint8_t)(out->fake_ttl + i * 2);
            }
            out->flags |= WQE_STL_ACT_FAKE_TTL;
            out->reason = WQE_STL_REASON_PROBABILITY;
        }
    }

    /* ─── Corruption ─── */
    if (st->cfg.flags & WQE_STEALTH_F_CORRUPT_ENABLED &&
        st->cfg.corrupt_mode != WQE_CORRUPT_OFF) {
        uint32_t prob = st->cfg.corrupt_prob;
        if (prob > 0 && (uint32_t)WqeRandRange(99) < prob) {
            out->do_corrupt = 1;
            out->corrupt_mode = st->cfg.corrupt_mode;
            out->corrupt_bytes = st->cfg.corrupt_bytes ?
                                 st->cfg.corrupt_bytes : 1;
            out->corrupt_offset = st->cfg.corrupt_offset_min;
            out->corrupt_xor_mask = (uint8_t)(1u << WqeRandRange(7));
            out->flags |= WQE_STL_ACT_CORRUPT;
            out->reason = WQE_STL_REASON_PROBABILITY;
        }
    }

    /* ─── Overlap ─── */
    if (st->cfg.flags & WQE_STEALTH_F_OVERLAP_ENABLED &&
        st->cfg.overlap_mode != WQE_OVERLAP_OFF) {
        uint32_t prob = st->cfg.overlap_prob;
        if (prob > 0 && (uint32_t)WqeRandRange(99) < prob) {
            out->do_overlap = 1;
            out->overlap_mode = st->cfg.overlap_mode;
            out->flags |= WQE_STL_ACT_OVERLAP;
        }
    }

    /* ─── Window change ─── */
    if (st->cfg.win_size_override != 0) {
        uint32_t prob = st->cfg.win_size_prob ? st->cfg.win_size_prob : 50;
        if ((uint32_t)WqeRandRange(99) < prob) {
            out->do_win_change = 1;
            out->new_window = (uint16_t)st->cfg.win_size_override;
            out->flags |= WQE_STL_ACT_WIN_CHANGE;
        }
    }

    /* ─── IP-ID randomization ─── */
    if (st->cfg.ipid_mode != 0) {
        out->do_ipid = 1;
        out->ipid_mode = (uint8_t)st->cfg.ipid_mode;
        out->new_ipid = (uint16_t)WqeRandNext();
        out->flags |= WQE_STL_ACT_IPID;
    }

    /* ─── TS perturbation ─── */
    if (st->cfg.ts_jitter_ms > 0 && parsed && parsed->view.has_ts) {
        out->do_ts_perturb = 1;
        out->ts_delta = (uint32_t)WqeRandSigned((int32_t)st->cfg.ts_jitter_ms);
        out->flags |= WQE_STL_ACT_TS_PERTURB;
    }

    /* ─── DSCP wash ─── */
    if (st->cfg.dscp_wash_mask != 0) {
        out->do_dscp_wash = 1;
        out->flags |= WQE_STL_ACT_DSCP_WASH;
    }

    /* ─── MSS clamp ─── */
    if (st->cfg.mss_clamp != 0 && parsed && parsed->is_tcp &&
        (parsed->view.tcp_flags & WQE_TCP_SYN)) {
        out->do_mss_clamp = 1;
        out->mss_value = st->cfg.mss_clamp;
        out->flags |= WQE_STL_ACT_MSS_CLAMP;
    }

    if (out->flags != 0) {
        out->rc = WQE_STL_RC_APPLIED;
        st->applied++;
        InterlockedIncrement64(&g_stealth.total_applied);
    } else {
        st->noop++;
    }

    (VOID)flow; (VOID)is_outbound; (VOID)pkt_len;

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Apply
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthApply(const WQE_STEALTH_DEC *dec,
                              uint8_t *pkt, uint32_t *len,
                              WQE_PARSED *parsed,
                              uint8_t *out_extra_pkt,
                              uint32_t out_extra_cap,
                              uint32_t *out_extra_len)
{
    if (!dec || !pkt || !len || !parsed) return WQE_ERR_PARAM;
    if (!stealth_packet_bounds_ok(pkt, *len, parsed))
        return WQE_ERR_PARAM;
    if (out_extra_len) *out_extra_len = 0;

    /* ─── DSCP wash ─── */
    if (dec->do_dscp_wash) {
        uint8_t mask = 0x00;   /* clear all DSCP bits, keep ECN */
        WqeStealthWashDscp(pkt, *len, parsed, mask);
    }

    /* ─── MSS clamp ─── */
    if (dec->do_mss_clamp && dec->mss_value != 0) {
        WqeStealthClampMss(pkt, *len, parsed, dec->mss_value);
    }

    /* ─── Window ─── */
    if (dec->do_win_change) {
        WqeStealthSetWindow(pkt, *len, parsed, dec->new_window);
    }

    /* ─── IP-ID ─── */
    if (dec->do_ipid) {
        WqeStealthSetIpId(pkt, *len, parsed, dec->new_ipid);
    }

    /* ─── TS perturb ─── */
    if (dec->do_ts_perturb) {
        WqeStealthPerturbTs(pkt, *len, parsed, (int32_t)dec->ts_delta);
    }

    /* ─── SNI split ─── */
    if (dec->do_split && out_extra_pkt && out_extra_len) {
        uint32_t sni_off_local = WqeStealthFindSniOffset(pkt, parsed, NULL);
        uint32_t split_at = WqeStealthComputeSplitOffset(
            WQE_SNI_SPLIT_AT_SNI, 0, *len, sni_off_local);
        if (split_at > 0 && split_at < *len) {
            uint32_t len1 = *len, len2 = 0;
            WQE_STATUS s = WqeSplitTcpSegment(pkt, *len, &parsed->view,
                                                split_at - parsed->view.payload_off,
                                                out_extra_pkt,
                                                out_extra_cap,
                                                &len1, &len2);
            if (s == WQE_OK) {
                *len = len1;
                *out_extra_len = len2;
            }
        }
    }

    /* ─── Corruption ─── */
    if (dec->do_corrupt) {
        WqeStealthCorrupt(pkt, *len, parsed, dec->corrupt_mode,
                           dec->corrupt_offset, dec->corrupt_offset + 64,
                           dec->corrupt_bytes, dec->applied_at_ms);
    }

    /* ─── Overlap (creates second packet) ─── */
    if (dec->do_overlap && out_extra_pkt && out_extra_len &&
        *out_extra_len == 0) {
        uint32_t extra_len = 0;
        WqeStealthOverlapDup(pkt, *len, parsed, 1,
                              out_extra_pkt, out_extra_cap, &extra_len);
        *out_extra_len = extra_len;
    }

    /* ─── Frag drop (ghost fragment) ─── */
    if (dec->frag_drop) {
        WQE_STATUS s = WqeStealthGhostFragment(pkt, len, parsed, 8);
        (VOID)s;
    }

    return WQE_OK;
}

WQE_STATUS WqeStealthProcess(WQE_STEALTH *st, WQE_FLOW *flow,
                                uint8_t *pkt, uint32_t *len,
                                WQE_PARSED *parsed,
                                uint8_t *out_extra_pkt,
                                uint32_t out_extra_cap,
                                uint32_t *out_extra_len,
                                int is_outbound,
                                WQE_TIME_MS now_ms,
                                WQE_STEALTH_DEC *out_dec)
{
    if (!st || !pkt || !len || !parsed) return WQE_ERR_PARAM;

    WQE_STEALTH_DEC dec;
    WQE_STATUS s = WqeStealthDecide(st, flow, parsed, *len,
                                      is_outbound, now_ms, &dec);
    if (s != WQE_OK) return s;

    if (dec.flags == 0) {
        if (out_dec) *out_dec = dec;
        return WQE_STL_RC_NOOP;
    }

    WQE_STATUS a = WqeStealthApply(&dec, pkt, len, parsed,
                                     out_extra_pkt, out_extra_cap,
                                     out_extra_len);
    if (a != WQE_OK) return a;

    if (out_dec) *out_dec = dec;
    return dec.rc;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Runtime config
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStealthSetFlag(WQE_STEALTH *st, uint32_t flag, int enable) {
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    if (enable) st->cfg.flags |= flag;
    else        st->cfg.flags &= ~flag;
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthSetReorder(WQE_STEALTH *st, uint32_t ms,
                                  uint32_t prob)
{
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg.reorder_ms = ms > 60000u ? 60000u : ms;
    st->cfg.reorder_prob = prob > 100 ? 100 : prob;
    if (st->cfg.reorder_jitter_ms > 60000u)
        st->cfg.reorder_jitter_ms = 60000u;
    if (ms > 0) {
        st->cfg.reorder_mode = WQE_REORDER_PROBABILISTIC;
        st->cfg.flags |= WQE_STEALTH_F_REORDER_ENABLED;
    }
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthSetSniSplit(WQE_STEALTH *st, uint8_t mode,
                                   uint32_t offset)
{
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg.sni_split_mode = mode;
    st->cfg.sni_split_offset = offset;
    if (mode != WQE_SNI_SPLIT_OFF) {
        st->cfg.flags |= WQE_STEALTH_F_SNI_SPLIT_ENABLED;
    }
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthSetCorrupt(WQE_STEALTH *st, uint32_t prob,
                                  uint32_t bytes)
{
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg.corrupt_prob = prob > 100 ? 100 : prob;
    st->cfg.corrupt_bytes = bytes ? bytes : 1;
    if (prob > 0) {
        st->cfg.corrupt_mode = WQE_CORRUPT_BIT_FLIP;
        st->cfg.flags |= WQE_STEALTH_F_CORRUPT_ENABLED;
    }
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthSetFakeTtl(WQE_STEALTH *st, uint8_t value,
                                  uint32_t prob)
{
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg.fake_ttl_value = value;
    st->cfg.fake_ttl_prob = prob > 100 ? 100 : prob;
    if (value > 0) {
        st->cfg.fake_ttl_mode = WQE_FAKETTL_DECOY_LOW;
        st->cfg.flags |= WQE_STEALTH_F_FAKE_TTL_ENABLED;
    }
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthSetWindowOverride(WQE_STEALTH *st, uint32_t win) {
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg.win_size_override = win;
    if (win) st->cfg.flags |= WQE_STEALTH_F_WIN_MANIP_ENABLED;
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStealthSetMssClamp(WQE_STEALTH *st, uint16_t mss) {
    if (!st) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg.mss_clamp = mss;
    if (mss) st->cfg.flags |= WQE_STEALTH_F_MSS_CLAMP;
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStealthGetStats(WQE_STEALTH *st, WQE_STEALTH_STATS *out) {
    if (!st || !out) return;
    memset(out, 0, sizeof(*out));

    wqe_srw_shared(&st->lock);
    out->decisions = st->decisions;
    out->applied = st->applied;
    out->noop = st->noop;
    out->reorder_requested = st->reorder_requested;
    out->reorder_applied = st->reorder_applied;
    out->reorder_skipped = st->reorder_skipped;
    out->reorder_queue_len = st->reorder_queue_len;
    out->reorder_queue_peak = st->reorder_queue_peak;
    out->sni_split_attempts = st->sni_split_attempts;
    out->sni_split_applied = st->sni_split_applied;
    out->sni_split_missed = st->sni_split_missed;
    out->fake_ttl_applied = st->fake_ttl_applied;
    out->fake_ttl_decoys_sent = st->fake_ttl_decoys_sent;
    out->corrupt_applied = st->corrupt_applied;
    out->corrupt_bytes_total = st->corrupt_bytes_total;
    out->overlap_applied = st->overlap_applied;
    out->win_change_applied = st->win_change_applied;
    out->ipid_applied = st->ipid_applied;
    out->ts_perturb_applied = st->ts_perturb_applied;
    out->dscp_wash_applied = st->dscp_wash_applied;
    out->mss_clamp_applied = st->mss_clamp_applied;
    out->ramp_flows_active = st->ramp_flows_active;
    out->ramp_flows_peak = st->ramp_flows_peak;
    out->ramp_avg_factor_x100 = st->ramp_avg_factor_x100;
    out->last_reorder_ms = st->last_reorder_ms;
    out->last_split_ms = st->last_split_ms;
    out->last_corrupt_ms = st->last_corrupt_ms;
    out->last_fake_ttl_ms = st->last_fake_ttl_ms;
    wqe_srw_unshared(&st->lock);
}

VOID WqeStealthResetStats(WQE_STEALTH *st) {
    if (!st) return;
    wqe_srw_excl(&st->lock);
    st->decisions = 0;
    st->applied = 0;
    st->noop = 0;
    st->reorder_requested = 0;
    st->reorder_applied = 0;
    st->sni_split_attempts = 0;
    st->sni_split_applied = 0;
    st->corrupt_applied = 0;
    st->fake_ttl_applied = 0;
    wqe_srw_unexcl(&st->lock);
}

VOID WqeStealthGetGlobalStats(WQE_STEALTH_GLOBAL_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->engines_live = (uint32_t)InterlockedCompareExchange64(
                         &g_stealth.engines_live, 0, 0);
    out->total_applied = (uint64_t)WQE_ATOMIC_GET64(&g_stealth.total_applied);
    out->total_reorder = (uint64_t)WQE_ATOMIC_GET64(&g_stealth.total_reorder);
    out->total_split = (uint64_t)WQE_ATOMIC_GET64(&g_stealth.total_split);
    out->total_corrupt = (uint64_t)WQE_ATOMIC_GET64(&g_stealth.total_corrupt);
    out->total_fake_ttl = (uint64_t)WQE_ATOMIC_GET64(&g_stealth.total_fake_ttl);
}

VOID WqeStealthResetGlobalStats(VOID) {
    WQE_ATOMIC_SET64(&g_stealth.total_applied, 0);
    WQE_ATOMIC_SET64(&g_stealth.total_reorder, 0);
    WQE_ATOMIC_SET64(&g_stealth.total_split, 0);
    WQE_ATOMIC_SET64(&g_stealth.total_corrupt, 0);
    WQE_ATOMIC_SET64(&g_stealth.total_fake_ttl, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Debug / JSON
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStealthDumpState(WQE_STEALTH *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    WqeLog(level, "Stealth state:");
    WqeLog(level, "  enable=%d profile=%u flags=0x%X",
            st->cfg.enable, st->cfg.profile_id, st->cfg.flags);
    WqeLog(level, "  reorder: mode=%u ms=%u prob=%u%% ramp=%ums/%u",
            st->cfg.reorder_mode, st->cfg.reorder_ms,
            st->cfg.reorder_prob, st->cfg.reorder_ramp_ms,
            st->cfg.reorder_ramp_mode);
    WqeLog(level, "  sni_split: mode=%u prob=%u%%",
            st->cfg.sni_split_mode, st->cfg.sni_split_prob);
    WqeLog(level, "  fake_ttl: mode=%u value=%u prob=%u%%",
            st->cfg.fake_ttl_mode, st->cfg.fake_ttl_value,
            st->cfg.fake_ttl_prob);
    WqeLog(level, "  corrupt: mode=%u prob=%u%% bytes=%u",
            st->cfg.corrupt_mode, st->cfg.corrupt_prob,
            st->cfg.corrupt_bytes);
    WqeLog(level, "  counters: decisions=%llu applied=%llu noop=%llu",
            (unsigned long long)st->decisions,
            (unsigned long long)st->applied,
            (unsigned long long)st->noop);
}

VOID WqeStealthDumpCfg(const WQE_STEALTH_CFG *cfg, WQE_LOG_LEVEL level) {
    if (!cfg) return;
    WqeLog(level, "Stealth cfg:");
    WqeLog(level, "  enable=%d aggressive=%d flags=0x%X",
            cfg->enable, cfg->aggressive, cfg->flags);
    WqeLog(level, "  reorder: mode=%u ms=%u prob=%u%%",
            cfg->reorder_mode, cfg->reorder_ms, cfg->reorder_prob);
    WqeLog(level, "  sni_split: mode=%u prob=%u%%",
            cfg->sni_split_mode, cfg->sni_split_prob);
    WqeLog(level, "  fake_ttl: mode=%u value=%u",
            cfg->fake_ttl_mode, cfg->fake_ttl_value);
    WqeLog(level, "  corrupt: mode=%u prob=%u%%",
            cfg->corrupt_mode, cfg->corrupt_prob);
}

VOID WqeStealthDumpDecision(const WQE_STEALTH_DEC *dec,
                              WQE_LOG_LEVEL level)
{
    if (!dec) return;
    WqeLog(level, "Stealth decision: rc=%u reason=%u flags=0x%X",
            dec->rc, dec->reason, dec->flags);
    if (dec->do_reorder)
        WqeLog(level, "  reorder delay=%ums", dec->reorder_delay_ms);
    if (dec->do_split)
        WqeLog(level, "  split at=%u", dec->split_at);
    if (dec->do_fake_ttl)
        WqeLog(level, "  fake_ttl=%u decoys=%u", dec->fake_ttl,
                dec->decoy_count);
    if (dec->do_corrupt)
        WqeLog(level, "  corrupt mode=%u offset=%u bytes=%u",
                dec->corrupt_mode, dec->corrupt_offset,
                dec->corrupt_bytes);
    if (dec->do_overlap)
        WqeLog(level, "  overlap mode=%u", dec->overlap_mode);
    if (dec->do_ipid)
        WqeLog(level, "  ipid new=0x%04X", dec->new_ipid);
}

WQE_STATUS WqeStealthStatsToJson(const WQE_STEALTH_STATS *s,
                                    char *buf, uint32_t buf_sz)
{
    if (!s || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"decisions\":%llu,\"applied\":%llu,\"noop\":%llu,"
        "\"reorder_requested\":%llu,\"reorder_applied\":%llu,"
        "\"sni_split_attempts\":%llu,\"sni_split_applied\":%llu,"
        "\"corrupt_applied\":%llu,\"fake_ttl_applied\":%llu,"
        "\"overlap_applied\":%llu,\"ipid_applied\":%llu,"
        "\"ts_perturb_applied\":%llu,\"dscp_wash_applied\":%llu,"
        "\"mss_clamp_applied\":%llu}",
        (unsigned long long)s->decisions,
        (unsigned long long)s->applied,
        (unsigned long long)s->noop,
        (unsigned long long)s->reorder_requested,
        (unsigned long long)s->reorder_applied,
        (unsigned long long)s->sni_split_attempts,
        (unsigned long long)s->sni_split_applied,
        (unsigned long long)s->corrupt_applied,
        (unsigned long long)s->fake_ttl_applied,
        (unsigned long long)s->overlap_applied,
        (unsigned long long)s->ipid_applied,
        (unsigned long long)s->ts_perturb_applied,
        (unsigned long long)s->dscp_wash_applied,
        (unsigned long long)s->mss_clamp_applied);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeStealthStateToJson(WQE_STEALTH *st, char *buf,
                                   uint32_t buf_sz)
{
    if (!st || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"enable\":%d,\"profile\":%u,\"flags\":%u,"
        "\"reorder_mode\":%u,\"reorder_ms\":%u,\"reorder_prob\":%u,"
        "\"reorder_ramp_ms\":%u,\"reorder_ramp_mode\":%u,"
        "\"sni_split_mode\":%u,\"sni_split_prob\":%u,"
        "\"fake_ttl_mode\":%u,\"fake_ttl_value\":%u,"
        "\"corrupt_mode\":%u,\"corrupt_prob\":%u,"
        "\"overlap_mode\":%u,\"overlap_prob\":%u}",
        st->cfg.enable, st->cfg.profile_id, st->cfg.flags,
        st->cfg.reorder_mode, st->cfg.reorder_ms,
        st->cfg.reorder_prob, st->cfg.reorder_ramp_ms,
        st->cfg.reorder_ramp_mode,
        st->cfg.sni_split_mode, st->cfg.sni_split_prob,
        st->cfg.fake_ttl_mode, st->cfg.fake_ttl_value,
        st->cfg.corrupt_mode, st->cfg.corrupt_prob,
        st->cfg.overlap_mode, st->cfg.overlap_prob);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeStealthDecisionToJson(const WQE_STEALTH_DEC *d,
                                      char *buf, uint32_t buf_sz)
{
    if (!d || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"rc\":%u,\"reason\":%u,\"flags\":%u,"
        "\"do_reorder\":%d,\"reorder_delay_ms\":%u,"
        "\"do_split\":%d,\"split_at\":%u,"
        "\"do_fake_ttl\":%d,\"fake_ttl\":%u,\"decoy_count\":%u,"
        "\"do_corrupt\":%d,\"corrupt_mode\":%u,\"corrupt_bytes\":%u,"
        "\"do_overlap\":%d,\"do_ipid\":%d,\"new_ipid\":%u,"
        "\"do_ts_perturb\":%d,\"ts_delta\":%u}",
        d->rc, d->reason, d->flags,
        d->do_reorder, d->reorder_delay_ms,
        d->do_split, d->split_at,
        d->do_fake_ttl, d->fake_ttl, d->decoy_count,
        d->do_corrupt, d->corrupt_mode, d->corrupt_bytes,
        d->do_overlap, d->do_ipid, d->new_ipid,
        d->do_ts_perturb, d->ts_delta);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeStealthExplain(WQE_STEALTH *st, WQE_FLOW *flow,
                               const WQE_PARSED *parsed,
                               uint32_t pkt_len,
                               char *buf, uint32_t buf_sz)
{
    if (!st || !buf) return WQE_ERR_PARAM;

    WQE_STEALTH_DEC dec;
    WqeStealthDecide(st, flow, parsed, pkt_len, 1, wqe_now_ms(), &dec);

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "Stealth evaluation:\n"
        "  enabled=%d aggressive=%d\n"
        "  would apply: flags=0x%X\n"
        "  reorder=%d delay=%ums\n"
        "  sni_split=%d\n"
        "  fake_ttl=%d value=%u\n"
        "  corrupt=%d mode=%u\n"
        "  overlap=%d\n"
        "  ipid=%d\n"
        "  ts_perturb=%d\n",
        st->cfg.enable, st->cfg.aggressive,
        dec.flags,
        dec.do_reorder, dec.reorder_delay_ms,
        dec.do_split,
        dec.do_fake_ttl, dec.fake_ttl,
        dec.do_corrupt, dec.corrupt_mode,
        dec.do_overlap,
        dec.do_ipid,
        dec.do_ts_perturb);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}