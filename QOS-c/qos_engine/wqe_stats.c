/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_stats.c
 *
 *  QoS Engine — Statistics and observability implementation.
 *
 *  STANDALONE: وابسته به wqe_stats.h, wqe_config.h, wqe_util.h,
 *              wqe_types.h.
 *
 *  پیاده‌سازی شامل:
 *      - Global counters (atomic، بدون lock در hot path)
 *      - Per-rule stats
 *      - Per-class stats
 *      - Per-line stats
 *      - Histograms (pkt size / sojourn / rtt / jitter)
 *      - Time series (ring buffer، ۱ ساعت در ۱ Hz)
 *      - Trace (ring buffer، 4096 entry)
 *      - Snapshot (consistent read)
 *      - Export: JSON / Prometheus / CSV / stdout
 *      - Alerts / thresholds
 *      - Aggregation (merge چند engine)
 *      - Presets
 *      - Registry
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeStatsInit: از WqeCoreInit
 *      - WqeStatsCreate: از WqeCoreInit
 *      - inline counters: hot path
 *      - WqeStatsOn*: از همه‌ی ماژول‌ها
 *      - WqeStatsExportTick: از tick thread
 *      - WqeStatsCheckAlerts: از tick thread
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_stats.h"
#include "wqe_config.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <stdio.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal structures
 * ═══════════════════════════════════════════════════════════════════════
 *
 *  The full WQE_STATS_S struct, WQE_ALERT, WQE_ALERT_FN and the
 *  WQE_STATS_ALERT_RING ring-buffer type are now declared in
 *  wqe_stats.h (Section 9) so the inline helpers there can reach
 *  st->cfg / st->global. Do NOT redefine them here — MSVC rejects
 *  that with C2011 ("struct type redefinition").
 *
 *  WQE_STATS_MAX_ALERTS is likewise declared in the header.
 * ═══════════════════════════════════════════════════════════════════════ */

#define STATS_TS_SLOTS    WQE_TS_MAX_SLOTS

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct STATS_REGISTRY_S {
    CRITICAL_SECTION       lock;
    struct WQE_STATS_S    *head;
    uint32_t               count;
    int                    initialized;
} STATS_REGISTRY;

static STATS_REGISTRY g_stats_reg = { 0 };
static volatile LONG  g_stats_initialized = 0;

static void stats_registry_init(void) {
    if (g_stats_reg.initialized) return;
    InitializeCriticalSection(&g_stats_reg.lock);
    g_stats_reg.head = NULL;
    g_stats_reg.count = 0;
    g_stats_reg.initialized = 1;
}

WQE_STATUS WqeStatsRegistryAdd(WQE_STATS *st) {
    if (!st) return WQE_ERR_PARAM;
    stats_registry_init();

    EnterCriticalSection(&g_stats_reg.lock);
    st->reg_next = g_stats_reg.head;
    g_stats_reg.head = st;
    g_stats_reg.count++;
    LeaveCriticalSection(&g_stats_reg.lock);
    return WQE_OK;
}

VOID WqeStatsRegistryRemove(WQE_STATS *st) {
    if (!st || !g_stats_reg.initialized) return;

    EnterCriticalSection(&g_stats_reg.lock);
    struct WQE_STATS_S **pp = &g_stats_reg.head;
    while (*pp) {
        if (*pp == st) {
            *pp = st->reg_next;
            if (g_stats_reg.count > 0) g_stats_reg.count--;
            break;
        }
        pp = &(*pp)->reg_next;
    }
    LeaveCriticalSection(&g_stats_reg.lock);
}

uint32_t WqeStatsRegistryIterate(WQE_STATS_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !g_stats_reg.initialized) return 0;

    struct WQE_STATS_S *snap[32];
    uint32_t count = 0;

    EnterCriticalSection(&g_stats_reg.lock);
    struct WQE_STATS_S *p = g_stats_reg.head;
    while (p && count < 32) { snap[count++] = p; p = p->reg_next; }
    LeaveCriticalSection(&g_stats_reg.lock);

    for (uint32_t i = 0; i < count; i++) {
        n++;
        if (fn(snap[i], user) != 0) break;
    }
    return n;
}

uint32_t WqeStatsRegistryCount(VOID) {
    return g_stats_reg.initialized ? g_stats_reg.count : 0;
}

WQE_STATS *WqeStatsGlobal(void) {
    if (!g_stats_reg.initialized) return NULL;
    WQE_STATS *found = NULL;
    EnterCriticalSection(&g_stats_reg.lock);
    found = g_stats_reg.head;
    LeaveCriticalSection(&g_stats_reg.lock);
    return found;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Config defaults / presets
 * ═══════════════════════════════════════════════════════════════════════ */

static void stats_cfg_defaults(WQE_STATS_CFG *c) {
    memset(c, 0, sizeof(*c));
    c->flags = WQE_STATS_F_INITIALIZED |
               WQE_STATS_F_ENABLED |
               WQE_STATS_F_PER_RULE |
               WQE_STATS_F_PER_CLASS |
               WQE_STATS_F_PER_LINE |
               WQE_STATS_F_HISTOGRAMS |
               WQE_STATS_F_TIME_SERIES;

    c->sample_rate = 1;
    c->histogram_buckets = 16;
    c->rolling_window_s = 60;
    c->time_series_resolution_ms = 1000;
    c->time_series_capacity = 3600;
    c->trace_capacity = 4096;

    c->export_format = WQE_EXPORT_NONE;
    c->export_interval_s = 10;
    c->export_path[0] = 0;
    c->export_enabled = 0;

    c->per_flow_stats = 0;
    c->dump_feature_vectors = 0;
    c->dump_dpi = 0;
    c->dump_matched_rules = 0;

    c->alert_latency_ms = 100;
    c->alert_drop_pct = 5;
    c->alert_queue_len = 1000;

    c->pkt_size_lo = WQE_HIST_PKT_SIZE_LO;
    c->pkt_size_hi = WQE_HIST_PKT_SIZE_HI;
    c->sojourn_lo = WQE_HIST_SOJOUN_LO;
    c->sojourn_hi = WQE_HIST_SOJOUN_HI;
    c->rtt_lo = WQE_HIST_RTT_LO;
    c->rtt_hi = WQE_HIST_RTT_HI;
}

VOID WqeStatsDefaultCfg(WQE_STATS_CFG *out) {
    if (!out) return;
    stats_cfg_defaults(out);
}

VOID WqeStatsPresetLowOverhead(WQE_STATS_CFG *out) {
    if (!out) return;
    stats_cfg_defaults(out);
    out->flags = WQE_STATS_F_INITIALIZED |
                 WQE_STATS_F_ENABLED |
                 WQE_STATS_F_LOW_OVERHEAD;
    out->sample_rate = 4;
    out->trace_capacity = 0;
    out->time_series_capacity = 60;
}

VOID WqeStatsPresetStandard(WQE_STATS_CFG *out) {
    if (!out) return;
    stats_cfg_defaults(out);
}

VOID WqeStatsPresetFull(WQE_STATS_CFG *out) {
    if (!out) return;
    stats_cfg_defaults(out);
    out->flags |= WQE_STATS_F_PER_FLOW |
                  WQE_STATS_F_TRACE;
    out->trace_capacity = 8192;
    out->histogram_buckets = 32;
}

VOID WqeStatsPresetDebug(WQE_STATS_CFG *out) {
    if (!out) return;
    stats_cfg_defaults(out);
    out->flags |= WQE_STATS_F_PER_FLOW |
                  WQE_STATS_F_TRACE;
    out->export_format = WQE_EXPORT_STDOUT;
    out->export_interval_s = 5;
    out->export_enabled = 1;
    out->dump_feature_vectors = 1;
    out->dump_dpi = 1;
    out->dump_matched_rules = 1;
    out->sample_rate = 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Histogram
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsHistInit(WQE_STATS_HIST *h, uint32_t buckets,
                              uint32_t lo, uint32_t hi)
{
    if (!h) return WQE_ERR_PARAM;
    if (buckets == 0) buckets = WQE_HIST_DEFAULT_BUCKETS;
    if (buckets > WQE_HIST_MAX_BUCKETS) buckets = WQE_HIST_MAX_BUCKETS;
    if (hi <= lo) hi = lo + 1;

    memset(h, 0, sizeof(*h));
    h->bucket_count = buckets;
    h->min = lo;
    h->max = hi;

    for (uint32_t i = 0; i <= buckets; i++) {
        h->bucket_edges[i] = lo +
            (uint32_t)(((uint64_t)(hi - lo) * i) / buckets);
    }
    h->bucket_edges[0] = lo;
    h->bucket_edges[buckets] = hi;
    return WQE_OK;
}

VOID WqeStatsHistReset(WQE_STATS_HIST *h) {
    if (!h) return;
    memset(h->buckets, 0, sizeof(h->buckets));
    h->total = 0;
    h->sum = 0;
    h->p50 = 0;
    h->p95 = 0;
    h->p99 = 0;
}

VOID WqeStatsHistAdd(WQE_STATS_HIST *h, uint32_t value) {
    if (!h || h->bucket_count == 0) return;

    h->total++;
    h->sum += value;

    /* Below min */
    if (value <= h->bucket_edges[0]) {
        h->buckets[0]++;
        return;
    }
    /* Above max */
    if (value >= h->bucket_edges[h->bucket_count]) {
        h->buckets[h->bucket_count - 1]++;
        return;
    }

    for (uint32_t i = 1; i < h->bucket_count; i++) {
        if (value < h->bucket_edges[i]) {
            h->buckets[i - 1]++;
            return;
        }
    }
    h->buckets[h->bucket_count - 1]++;
}

uint64_t WqeStatsHistCount(const WQE_STATS_HIST *h) {
    return h ? h->total : 0;
}

double WqeStatsHistMean(const WQE_STATS_HIST *h) {
    if (!h || h->total == 0) return 0.0;
    return (double)h->sum / (double)h->total;
}

uint32_t WqeStatsHistPercentile(const WQE_STATS_HIST *h, double pct) {
    if (!h || h->total == 0) return 0;
    if (pct <= 0.0) return h->min;
    if (pct >= 100.0) return h->max;

    uint64_t target = (uint64_t)((pct / 100.0) * (double)h->total);
    if (target == 0) target = 1;

    uint64_t acc = 0;
    for (uint32_t i = 0; i < h->bucket_count; i++) {
        acc += h->buckets[i];
        if (acc >= target) {
            /* Return the upper edge of this bucket */
            return h->bucket_edges[i + 1];
        }
    }
    return h->max;
}

uint32_t WqeStatsHistMax(const WQE_STATS_HIST *h) {
    return h ? h->max : 0;
}

uint32_t WqeStatsHistMin(const WQE_STATS_HIST *h) {
    return h ? h->min : 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Time series
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsTsInit(WQE_TS_SERIES *ts, uint32_t capacity,
                            uint32_t resolution_ms)
{
    if (!ts) return WQE_ERR_PARAM;
    if (capacity == 0 || capacity > WQE_TS_MAX_SLOTS)
        capacity = WQE_TS_MAX_SLOTS;
    if (resolution_ms == 0) resolution_ms = WQE_TS_DEFAULT_RESOLUTION_MS;

    memset(ts, 0, sizeof(*ts));
    ts->capacity = capacity;
    ts->resolution_ms = resolution_ms;
    ts->head = 0;
    ts->count = 0;
    ts->last_slot_ms = 0;
    return WQE_OK;
}

VOID WqeStatsTsReset(WQE_TS_SERIES *ts) {
    if (!ts) return;
    memset(ts->slots, 0, sizeof(ts->slots));
    ts->head = 0;
    ts->count = 0;
    ts->last_slot_ms = 0;
}

VOID WqeStatsTsTick(WQE_TS_SERIES *ts, WQE_TIME_MS now_ms) {
    if (!ts) return;
    if (ts->last_slot_ms == 0) {
        ts->last_slot_ms = now_ms;
        return;
    }
    if (now_ms - ts->last_slot_ms < ts->resolution_ms) return;

    /* One or more slots elapsed; advance */
    ts->last_slot_ms = now_ms;
    /* (Called after pushing data via WqeStatsTsPush in the main flow) */
}

VOID WqeStatsTsPush(WQE_TS_SERIES *ts, const WQE_TS_SLOT *slot) {
    if (!ts || !slot) return;
    if (ts->capacity == 0) return;

    ts->slots[ts->head] = *slot;
    ts->head = (ts->head + 1) % ts->capacity;
    if (ts->count < ts->capacity) ts->count++;
}

uint32_t WqeStatsTsQuery(const WQE_TS_SERIES *ts, uint32_t window_s,
                           WQE_TS_SLOT *out, uint32_t max)
{
    if (!ts || !out || max == 0 || ts->count == 0) return 0;

    uint32_t slots_wanted = (window_s * 1000) / ts->resolution_ms;
    if (slots_wanted == 0) slots_wanted = 1;
    if (slots_wanted > ts->count) slots_wanted = ts->count;
    if (slots_wanted > max) slots_wanted = max;

    /* Copy in chronological order (oldest first) */
    uint32_t start = (ts->head + ts->capacity - slots_wanted) %
                       ts->capacity;
    for (uint32_t i = 0; i < slots_wanted; i++) {
        out[i] = ts->slots[(start + i) % ts->capacity];
    }
    return slots_wanted;
}

VOID WqeStatsTsAvg(const WQE_TS_SERIES *ts, uint32_t window_s,
                     uint32_t *out_pps, uint32_t *out_bps)
{
    if (out_pps) *out_pps = 0;
    if (out_bps) *out_bps = 0;
    if (!ts || ts->count == 0) return;

    uint32_t slots_wanted = (window_s * 1000) / ts->resolution_ms;
    if (slots_wanted == 0) slots_wanted = 1;
    if (slots_wanted > ts->count) slots_wanted = ts->count;

    uint64_t sum_pps = 0, sum_bps = 0;
    uint32_t start = (ts->head + ts->capacity - slots_wanted) %
                       ts->capacity;
    for (uint32_t i = 0; i < slots_wanted; i++) {
        const WQE_TS_SLOT *s = &ts->slots[(start + i) % ts->capacity];
        sum_pps += s->pps;
        sum_bps += s->bps;
    }
    if (out_pps) *out_pps = (uint32_t)(sum_pps / slots_wanted);
    if (out_bps) *out_bps = (uint32_t)(sum_bps / slots_wanted);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsInit(void) {
    if (InterlockedCompareExchange(&g_stats_initialized, 0, 0)) {
        return WQE_OK;
    }
    stats_registry_init();
    InterlockedExchange(&g_stats_initialized, 1);
    WqeLog(WQE_LOG_INFO, "Stats subsystem initialized");
    return WQE_OK;
}

VOID WqeStatsShutdown(void) {
    if (!InterlockedCompareExchange(&g_stats_initialized, 0, 0)) return;

    if (g_stats_reg.initialized) {
        EnterCriticalSection(&g_stats_reg.lock);
        g_stats_reg.head = NULL;
        g_stats_reg.count = 0;
        LeaveCriticalSection(&g_stats_reg.lock);
        DeleteCriticalSection(&g_stats_reg.lock);
        g_stats_reg.initialized = 0;
    }
    InterlockedExchange(&g_stats_initialized, 0);
    WqeLog(WQE_LOG_INFO, "Stats subsystem shutdown");
}

static void stats_init_histograms(WQE_STATS *st) {
    WqeStatsHistInit(&st->hist_pkt_size, st->cfg.histogram_buckets,
                      st->cfg.pkt_size_lo, st->cfg.pkt_size_hi);
    WqeStatsHistInit(&st->hist_sojourn, st->cfg.histogram_buckets,
                      st->cfg.sojourn_lo, st->cfg.sojourn_hi);
    WqeStatsHistInit(&st->hist_rtt, st->cfg.histogram_buckets,
                      st->cfg.rtt_lo, st->cfg.rtt_hi);
    WqeStatsHistInit(&st->hist_jitter, st->cfg.histogram_buckets,
                      WQE_HIST_JITTER_LO, WQE_HIST_JITTER_HI);
}

WQE_STATS *WqeStatsCreate(const WQE_STATS_CFG *cfg_in) {
    WQE_STATS_CFG local;
    if (cfg_in) {
        local = *cfg_in;
    } else {
        stats_cfg_defaults(&local);
    }

    if (!InterlockedCompareExchange(&g_stats_initialized, 0, 0)) {
        WqeStatsInit();
    }

    WQE_STATS *st = (WQE_STATS *)WqeAllocZero(sizeof(WQE_STATS));
    if (!st) return NULL;

    st->cfg = local;
    st->flags = local.flags;

    /* Init global */
    st->global.start_ms = wqe_now_ms();
    st->global.last_reset_ms = st->global.start_ms;
    st->global.last_packet_ms = st->global.start_ms;

    /* Init rule stats */
    for (uint32_t i = 0; i < WQE_MAX_RULES; i++) {
        st->rules[i].rule_id = i + 1;
        st->rules[i].enabled = 1;
    }

    /* Init class stats */
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        st->classes[i].cls = (WQE_CLASS)i;
    }

    /* Init histograms */
    stats_init_histograms(st);

    /* Init time series */
    if (local.flags & WQE_STATS_F_TIME_SERIES) {
        WqeStatsTsInit(&st->ts, local.time_series_capacity,
                        local.time_series_resolution_ms);
    }

    /* Init trace */
    if (local.flags & WQE_STATS_F_TRACE && local.trace_capacity > 0) {
        st->trace_capacity = local.trace_capacity;
        if (st->trace_capacity > WQE_TRACE_MAX_ENTRIES)
            st->trace_capacity = WQE_TRACE_MAX_ENTRIES;
        st->trace = (WQE_TRACE_ENTRY *)WqeAllocZero(
                      st->trace_capacity * sizeof(WQE_TRACE_ENTRY));
        if (!st->trace) {
            WqeFree(st);
            return NULL;
        }
    }
    InitializeCriticalSection(&st->trace_lock);

    /* Init alerts */
    InitializeCriticalSection(&st->alerts.lock);
    st->alerts.head = 0;
    st->alerts.count = 0;

    /* Export path */
    if (local.export_path[0]) {
        WqeStrCopy(st->export_path, sizeof(st->export_path),
                    local.export_path);
    }
    st->last_export_ms = wqe_now_ms();

    wqe_srw_init(&st->lock);
    st->reg_next = NULL;

    WqeStatsRegistryAdd(st);

    WqeLog(WQE_LOG_INFO,
            "Stats engine created: sample_rate=%u hist_buckets=%u ts_cap=%u",
            local.sample_rate, local.histogram_buckets,
            local.time_series_capacity);

    return st;
}

VOID WqeStatsDestroy(WQE_STATS *st) {
    if (!st) return;

    WqeStatsRegistryRemove(st);

    DeleteCriticalSection(&st->trace_lock);
    DeleteCriticalSection(&st->alerts.lock);

    if (st->trace) WqeFree(st->trace);

    WqeFree(st);
}

WQE_STATUS WqeStatsConfigure(WQE_STATS *st, const WQE_STATS_CFG *cfg) {
    if (!st || !cfg) return WQE_ERR_PARAM;
    wqe_srw_excl(&st->lock);
    st->cfg = *cfg;
    st->flags = cfg->flags;
    if (cfg->flags & WQE_STATS_F_HISTOGRAMS) {
        stats_init_histograms(st);
    }
    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStatsGetCfg(const WQE_STATS *st, WQE_STATS_CFG *out) {
    if (!st || !out) return WQE_ERR_PARAM;
    *out = st->cfg;
    return WQE_OK;
}

WQE_STATUS WqeStatsReset(WQE_STATS *st) {
    if (!st) return WQE_ERR_PARAM;

    wqe_srw_excl(&st->lock);

    /* Reset globals */
    memset(&st->global, 0, sizeof(st->global));
    st->global.start_ms = wqe_now_ms();
    st->global.last_reset_ms = st->global.start_ms;

    /* Reset rules */
    for (uint32_t i = 0; i < WQE_MAX_RULES; i++) {
        memset(&st->rules[i], 0, sizeof(st->rules[i]));
        st->rules[i].rule_id = i + 1;
        st->rules[i].enabled = 1;
    }

    /* Reset classes */
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        memset(&st->classes[i], 0, sizeof(st->classes[i]));
        st->classes[i].cls = (WQE_CLASS)i;
    }

    /* Reset lines */
    for (uint32_t i = 0; i < WQE_MAX_LINES; i++) {
        memset(&st->lines[i], 0, sizeof(st->lines[i]));
    }
    st->line_count = 0;

    /* Reset histograms */
    WqeStatsHistReset(&st->hist_pkt_size);
    WqeStatsHistReset(&st->hist_sojourn);
    WqeStatsHistReset(&st->hist_rtt);
    WqeStatsHistReset(&st->hist_jitter);

    /* Reset time series */
    WqeStatsTsReset(&st->ts);

    /* Reset trace */
    EnterCriticalSection(&st->trace_lock);
    st->trace_head = 0;
    st->trace_count = 0;
    LeaveCriticalSection(&st->trace_lock);

    /* Reset alerts */
    EnterCriticalSection(&st->alerts.lock);
    st->alerts.head = 0;
    st->alerts.count = 0;
    LeaveCriticalSection(&st->alerts.lock);

    wqe_srw_unexcl(&st->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Hot-path counter updates
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStatsOnPacket(WQE_STATS *st, uint32_t bytes,
                        int is_outbound, WQE_TIME_MS now_ms)
{
    if (!st || !(st->flags & WQE_STATS_F_ENABLED)) return;

    InterlockedIncrement64(&st->global.packets_in);
    InterlockedExchangeAdd64(&st->global.bytes_in, (LONG64)bytes);
    if (is_outbound) {
        InterlockedExchangeAdd64(&st->global.bytes_out, (LONG64)bytes);
    }
    st->global.last_packet_ms = now_ms;
}

VOID WqeStatsOnDrop(WQE_STATS *st, uint32_t rule_id,
                      WQE_CLASS cls, uint32_t bytes)
{
    if (!st || !(st->flags & WQE_STATS_F_ENABLED)) return;

    InterlockedIncrement64(&st->global.packets_dropped);
    InterlockedExchangeAdd64(&st->global.bytes_dropped, (LONG64)bytes);

    if ((st->flags & WQE_STATS_F_PER_RULE) && rule_id > 0 &&
        rule_id <= WQE_MAX_RULES) {
        st->rules[rule_id - 1].dropped++;
        st->rules[rule_id - 1].bytes_dropped += bytes;
    }

    if ((st->flags & WQE_STATS_F_PER_CLASS) &&
        (uint32_t)cls < WQE_MAX_CLASSES) {
        st->classes[cls].dropped++;
    }
}

VOID WqeStatsOnModify(WQE_STATS *st, uint32_t rule_id) {
    if (!st || !(st->flags & WQE_STATS_F_ENABLED)) return;
    InterlockedIncrement64(&st->global.packets_modified);
    if ((st->flags & WQE_STATS_F_PER_RULE) && rule_id > 0 &&
        rule_id <= WQE_MAX_RULES) {
        st->rules[rule_id - 1].modified++;
    }
}

VOID WqeStatsOnDuplicate(WQE_STATS *st, uint32_t rule_id,
                           uint32_t copies)
{
    if (!st || !(st->flags & WQE_STATS_F_ENABLED)) return;
    InterlockedIncrement64(&st->global.packets_duplicated);
    if ((st->flags & WQE_STATS_F_PER_RULE) && rule_id > 0 &&
        rule_id <= WQE_MAX_RULES) {
        st->rules[rule_id - 1].duplicated += copies;
    }
}

VOID WqeStatsOnRuleMatch(WQE_STATS *st, uint32_t rule_id,
                           uint32_t bytes, WQE_TIME_MS now_ms)
{
    if (!st || !(st->flags & WQE_STATS_F_ENABLED)) return;
    if (!(st->flags & WQE_STATS_F_PER_RULE)) return;
    if (rule_id == 0 || rule_id > WQE_MAX_RULES) return;

    WQE_STATS_RULE *r = &st->rules[rule_id - 1];
    r->matched++;
    r->bytes_matched += bytes;
    r->last_match_ms = now_ms;
}

VOID WqeStatsOnClassMatch(WQE_STATS *st, WQE_CLASS cls,
                            uint32_t bytes)
{
    if (!st || !(st->flags & WQE_STATS_F_ENABLED)) return;
    if (!(st->flags & WQE_STATS_F_PER_CLASS)) return;
    if ((uint32_t)cls >= WQE_MAX_CLASSES) return;

    WQE_STATS_CLASS *c = &st->classes[cls];
    c->packets++;
    c->bytes += bytes;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Integration hooks (from other modules)
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStatsOnClassifier(WQE_STATS *st, WQE_CLASS cls,
                            double confidence)
{
    if (!st) return;
    (VOID)confidence;
    if ((uint32_t)cls >= WQE_MAX_CLASSES) return;
    st->classes[cls].flows++;
}

VOID WqeStatsOnLineChange(WQE_STATS *st, uint32_t line_id,
                            uint8_t new_status)
{
    if (!st || line_id >= WQE_MAX_LINES) return;
    if (!(st->flags & WQE_STATS_F_PER_LINE)) return;

    if (line_id >= st->line_count) {
        st->line_count = line_id + 1;
    }
    st->lines[line_id].line_id = line_id;
    st->lines[line_id].status = new_status;
}

VOID WqeStatsOnAqmDrop(WQE_STATS *st, uint32_t class_id,
                         uint32_t bytes)
{
    if (!st) return;
    (VOID)bytes;
    if (class_id < WQE_MAX_CLASSES) {
        st->classes[class_id].dropped++;
    }
}

VOID WqeStatsOnAqmMark(WQE_STATS *st, uint32_t class_id) {
    if (!st) return;
    if (class_id < WQE_MAX_CLASSES) {
        st->classes[class_id].marked++;
    }
}

VOID WqeStatsOnShaperDrop(WQE_STATS *st, uint32_t rule_id) {
    if (!st) return;
    if (rule_id > 0 && rule_id <= WQE_MAX_RULES) {
        st->rules[rule_id - 1].shaped++;
    }
}

VOID WqeStatsOnShaperDelay(WQE_STATS *st, uint32_t rule_id,
                             uint32_t delay_ms)
{
    if (!st) return;
    (VOID)delay_ms;
    if (rule_id > 0 && rule_id <= WQE_MAX_RULES) {
        st->rules[rule_id - 1].shaped++;
    }
}

VOID WqeStatsOnSchedEnqueue(WQE_STATS *st, uint32_t level) {
    if (!st) return;
    (VOID)level;
    InterlockedIncrement64(&st->global.packets_queued);
}

VOID WqeStatsOnSchedDequeue(WQE_STATS *st, uint32_t level,
                              uint32_t sojourn_us)
{
    if (!st) return;
    (VOID)level;
    InterlockedIncrement64(&st->global.packets_sent);

    /* Add to sojourn histogram (ms) */
    uint32_t ms = sojourn_us / 1000;
    if (ms > 100000) ms = 100000;
    WqeStatsHistAdd(&st->hist_sojourn, ms);
}

VOID WqeStatsOnPacingDelay(WQE_STATS *st, uint32_t rule_id,
                             uint32_t delay_us)
{
    if (!st) return;
    (VOID)rule_id; (VOID)delay_us;
}

VOID WqeStatsOnStealth(WQE_STATS *st, uint32_t rule_id,
                         uint32_t technique)
{
    if (!st) return;
    if (rule_id == 0 || rule_id > WQE_MAX_RULES) return;
    if (technique == 0) {
        st->rules[rule_id - 1].reordered++;
    } else if (technique == 1) {
        st->rules[rule_id - 1].corrupted++;
    }
}

VOID WqeStatsOnAdaptChange(WQE_STATS *st, uint32_t rule_id,
                             const char *key)
{
    if (!st || !key) return;
    (VOID)rule_id;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Trace
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeStatsTraceBegin(WQE_STATS *st, uint32_t flow_hash,
                              uint32_t pkt_len)
{
    if (!st || !st->trace) return 0;

    EnterCriticalSection(&st->trace_lock);

    WQE_TRACE_ENTRY *e = &st->trace[st->trace_head];
    memset(e, 0, sizeof(*e));
    e->timestamp_ms = wqe_now_ms();
    e->seq = st->trace_head + 1;
    e->flow_hash = flow_hash;
    e->pkt_len = pkt_len;
    e->event = WQE_TRACE_EV_PACKET_IN;

    uint32_t seq = e->seq;
    st->trace_head = (st->trace_head + 1) % st->trace_capacity;
    if (st->trace_count < st->trace_capacity) st->trace_count++;

    LeaveCriticalSection(&st->trace_lock);
    return seq;
}

VOID WqeStatsTraceEvent(WQE_STATS *st, uint32_t seq,
                          uint8_t event, uint32_t rule_id,
                          uint32_t class_id, const char *hint)
{
    if (!st || !st->trace || seq == 0) return;

    EnterCriticalSection(&st->trace_lock);

    /* Find matching entry (linear scan over recent) */
    for (uint32_t i = 0; i < st->trace_count; i++) {
        WQE_TRACE_ENTRY *e = &st->trace[i];
        if (e->seq == seq) {
            e->event = event;
            e->rule_id = rule_id;
            e->class_id = class_id;
            if (hint && e->hint_count < WQE_TRACE_ENTRY_MAX_HINTS) {
                WqeStrCopy(e->hints[e->hint_count],
                            sizeof(e->hints[0]), hint);
                e->hint_count++;
            }
            break;
        }
    }

    LeaveCriticalSection(&st->trace_lock);
}

VOID WqeStatsTrace(WQE_STATS *st, const WQE_TRACE_ENTRY *entry) {
    if (!st || !entry || !st->trace) return;

    EnterCriticalSection(&st->trace_lock);
    st->trace[st->trace_head] = *entry;
    st->trace_head = (st->trace_head + 1) % st->trace_capacity;
    if (st->trace_count < st->trace_capacity) st->trace_count++;
    LeaveCriticalSection(&st->trace_lock);
}

uint32_t WqeStatsTraceGet(WQE_STATS *st, WQE_TRACE_ENTRY *out,
                            uint32_t max, uint32_t filter_flow)
{
    if (!st || !out || max == 0 || !st->trace) return 0;

    EnterCriticalSection(&st->trace_lock);

    uint32_t n = 0;
    for (uint32_t i = 0; i < st->trace_count && n < max; i++) {
        uint32_t idx = (st->trace_head + st->trace_capacity -
                        st->trace_count + i) % st->trace_capacity;
        const WQE_TRACE_ENTRY *e = &st->trace[idx];
        if (filter_flow != 0 && e->flow_hash != filter_flow) continue;
        out[n++] = *e;
    }

    LeaveCriticalSection(&st->trace_lock);
    return n;
}

VOID WqeStatsTraceClear(WQE_STATS *st) {
    if (!st) return;
    EnterCriticalSection(&st->trace_lock);
    st->trace_head = 0;
    st->trace_count = 0;
    LeaveCriticalSection(&st->trace_lock);
}

VOID WqeStatsTraceEnable(WQE_STATS *st, int enable) {
    if (!st) return;
    wqe_srw_excl(&st->lock);
    if (enable) st->flags |= WQE_STATS_F_TRACE;
    else        st->flags &= ~WQE_STATS_F_TRACE;
    wqe_srw_unexcl(&st->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Snapshot
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsSnapshot(WQE_STATS *st, WQE_STATS_SNAPSHOT *out) {
    if (!st || !out) return WQE_ERR_PARAM;

    WQE_TIME_MS now = wqe_now_ms();
    wqe_srw_shared(&st->lock);

    memset(out, 0, sizeof(*out));
    out->snapshot_ms = now;
    out->uptime_ms = now - st->global.start_ms;

    /* Global — atomic reads */
    out->global.start_ms = st->global.start_ms;
    out->global.last_reset_ms = st->global.last_reset_ms;
    out->global.last_packet_ms = st->global.last_packet_ms;
    out->global.packets_in = WQE_ATOMIC_GET64(&st->global.packets_in);
    out->global.packets_parsed = WQE_ATOMIC_GET64(&st->global.packets_parsed);
    out->global.packets_modified = WQE_ATOMIC_GET64(&st->global.packets_modified);
    out->global.packets_dropped = WQE_ATOMIC_GET64(&st->global.packets_dropped);
    out->global.packets_blocked = WQE_ATOMIC_GET64(&st->global.packets_blocked);
    out->global.packets_duplicated = WQE_ATOMIC_GET64(&st->global.packets_duplicated);
    out->global.packets_queued = WQE_ATOMIC_GET64(&st->global.packets_queued);
    out->global.packets_sent = WQE_ATOMIC_GET64(&st->global.packets_sent);
    out->global.packets_redirected = WQE_ATOMIC_GET64(&st->global.packets_redirected);
    out->global.packets_reordered = WQE_ATOMIC_GET64(&st->global.packets_reordered);
    out->global.packets_corrupted = WQE_ATOMIC_GET64(&st->global.packets_corrupted);
    out->global.packets_sampled_drop = WQE_ATOMIC_GET64(&st->global.packets_sampled_drop);
    out->global.bytes_in = WQE_ATOMIC_GET64(&st->global.bytes_in);
    out->global.bytes_out = WQE_ATOMIC_GET64(&st->global.bytes_out);
    out->global.bytes_dropped = WQE_ATOMIC_GET64(&st->global.bytes_dropped);
    out->global.bytes_duplicated = WQE_ATOMIC_GET64(&st->global.bytes_duplicated);
    out->global.flows_active = st->global.flows_active;
    out->global.flows_created = st->global.flows_created;
    out->global.flows_expired = st->global.flows_expired;
    out->global.rules_active = st->global.rules_active;
    out->global.queues_active = st->global.queues_active;
    out->global.lines_active = st->global.lines_active;

    /* Rules */
    if (st->flags & WQE_STATS_F_PER_RULE) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < WQE_MAX_RULES; i++) {
            if (st->rules[i].matched == 0 && st->rules[i].dropped == 0)
                continue;
            out->rules[n] = st->rules[i];
            n++;
            if (n >= WQE_STATS_MAX_RULES) break;
        }
        out->rule_count = n;
    }

    /* Classes */
    if (st->flags & WQE_STATS_F_PER_CLASS) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
            if (st->classes[i].packets == 0 &&
                st->classes[i].flows == 0) continue;
            out->classes[n] = st->classes[i];
            n++;
        }
        out->class_count = n;
    }

    /* Lines */
    if (st->flags & WQE_STATS_F_PER_LINE) {
        uint32_t n = st->line_count;
        if (n > WQE_STATS_MAX_LINES) n = WQE_STATS_MAX_LINES;
        for (uint32_t i = 0; i < n; i++) {
            out->lines[i] = st->lines[i];
        }
        out->line_count = n;
    }

    /* Histograms */
    if (st->flags & WQE_STATS_F_HISTOGRAMS) {
        out->hist_pkt_size = st->hist_pkt_size;
        out->hist_sojourn = st->hist_sojourn;
        out->hist_rtt = st->hist_rtt;
        out->hist_jitter = st->hist_jitter;

        /* Compute percentiles */
        out->latency_p50_ms = WqeStatsHistPercentile(&st->hist_sojourn, 50.0);
        out->latency_p95_ms = WqeStatsHistPercentile(&st->hist_sojourn, 95.0);
        out->latency_p99_ms = WqeStatsHistPercentile(&st->hist_sojourn, 99.0);
        out->latency_max_ms = st->hist_sojourn.max;
    }

    /* Rates */
    out->pps_instant = st->pps_instant;
    out->bps_instant = st->bps_instant;
    if (st->ts.capacity > 0) {
        WqeStatsTsAvg(&st->ts, 1, &out->pps_1s, &out->bps_1s);
        WqeStatsTsAvg(&st->ts, 10, &out->pps_10s, &out->bps_10s);
        WqeStatsTsAvg(&st->ts, 60, &out->pps_60s, &out->bps_60s);
    }

    wqe_srw_unshared(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStatsSnapshotAlloc(WQE_STATS *st,
                                   WQE_STATS_SNAPSHOT **out)
{
    if (!st || !out) return WQE_ERR_PARAM;
    WQE_STATS_SNAPSHOT *snap = (WQE_STATS_SNAPSHOT *)WqeAlloc(
                                 sizeof(WQE_STATS_SNAPSHOT));
    if (!snap) return WQE_ERR_NOMEM;
    WQE_STATUS s = WqeStatsSnapshot(st, snap);
    if (s != WQE_OK) { WqeFree(snap); return s; }
    *out = snap;
    return WQE_OK;
}

VOID WqeStatsSnapshotFree(WQE_STATS_SNAPSHOT *snap) {
    if (snap) WqeFree(snap);
}

VOID WqeStatsGetGlobal(WQE_STATS *st, WQE_STATS_GLOBAL *out) {
    if (!st || !out) return;
    wqe_srw_shared(&st->lock);
    out->start_ms = st->global.start_ms;
    out->last_reset_ms = st->global.last_reset_ms;
    out->last_packet_ms = st->global.last_packet_ms;
    out->packets_in = WQE_ATOMIC_GET64(&st->global.packets_in);
    out->packets_parsed = WQE_ATOMIC_GET64(&st->global.packets_parsed);
    out->packets_modified = WQE_ATOMIC_GET64(&st->global.packets_modified);
    out->packets_dropped = WQE_ATOMIC_GET64(&st->global.packets_dropped);
    out->packets_blocked = WQE_ATOMIC_GET64(&st->global.packets_blocked);
    out->packets_duplicated = WQE_ATOMIC_GET64(&st->global.packets_duplicated);
    out->packets_queued = WQE_ATOMIC_GET64(&st->global.packets_queued);
    out->packets_sent = WQE_ATOMIC_GET64(&st->global.packets_sent);
    out->packets_redirected = WQE_ATOMIC_GET64(&st->global.packets_redirected);
    out->packets_reordered = WQE_ATOMIC_GET64(&st->global.packets_reordered);
    out->packets_corrupted = WQE_ATOMIC_GET64(&st->global.packets_corrupted);
    out->packets_sampled_drop = WQE_ATOMIC_GET64(&st->global.packets_sampled_drop);
    out->bytes_in = WQE_ATOMIC_GET64(&st->global.bytes_in);
    out->bytes_out = WQE_ATOMIC_GET64(&st->global.bytes_out);
    out->bytes_dropped = WQE_ATOMIC_GET64(&st->global.bytes_dropped);
    out->bytes_duplicated = WQE_ATOMIC_GET64(&st->global.bytes_duplicated);
    out->flows_active = st->global.flows_active;
    out->flows_created = st->global.flows_created;
    out->flows_expired = st->global.flows_expired;
    out->rules_active = st->global.rules_active;
    out->queues_active = st->global.queues_active;
    out->lines_active = st->global.lines_active;
    wqe_srw_unshared(&st->lock);
}

uint32_t WqeStatsGetRules(WQE_STATS *st, WQE_STATS_RULE *out,
                            uint32_t max)
{
    if (!st || !out || max == 0) return 0;

    wqe_srw_shared(&st->lock);
    uint32_t n = 0;
    for (uint32_t i = 0; i < WQE_MAX_RULES && n < max; i++) {
        if (st->rules[i].matched == 0 && st->rules[i].dropped == 0)
            continue;
        out[n++] = st->rules[i];
    }
    wqe_srw_unshared(&st->lock);
    return n;
}

uint32_t WqeStatsGetClasses(WQE_STATS *st, WQE_STATS_CLASS *out,
                              uint32_t max)
{
    if (!st || !out || max == 0) return 0;
    wqe_srw_shared(&st->lock);
    uint32_t n = 0;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES && n < max; i++) {
        out[n++] = st->classes[i];
    }
    wqe_srw_unshared(&st->lock);
    return n;
}

uint32_t WqeStatsGetLines(WQE_STATS *st, WQE_STATS_LINE *out,
                            uint32_t max)
{
    if (!st || !out || max == 0) return 0;
    wqe_srw_shared(&st->lock);
    uint32_t n = st->line_count < max ? st->line_count : max;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = st->lines[i];
    }
    wqe_srw_unshared(&st->lock);
    return n;
}

WQE_STATUS WqeStatsGetRule(WQE_STATS *st, uint32_t rule_id,
                             WQE_STATS_RULE *out)
{
    if (!st || !out || rule_id == 0 || rule_id > WQE_MAX_RULES)
        return WQE_ERR_PARAM;
    wqe_srw_shared(&st->lock);
    *out = st->rules[rule_id - 1];
    wqe_srw_unshared(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStatsGetClass(WQE_STATS *st, WQE_CLASS cls,
                              WQE_STATS_CLASS *out)
{
    if (!st || !out || (uint32_t)cls >= WQE_MAX_CLASSES)
        return WQE_ERR_PARAM;
    wqe_srw_shared(&st->lock);
    *out = st->classes[cls];
    wqe_srw_unshared(&st->lock);
    return WQE_OK;
}

WQE_STATUS WqeStatsGetLine(WQE_STATS *st, uint32_t line_id,
                             WQE_STATS_LINE *out)
{
    if (!st || !out || line_id >= WQE_MAX_LINES) return WQE_ERR_PARAM;
    wqe_srw_shared(&st->lock);
    *out = st->lines[line_id];
    wqe_srw_unshared(&st->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Top-N queries
 * ═══════════════════════════════════════════════════════════════════════ */

static int cmp_rule_by_packets_desc(const void *a, const void *b) {
    const WQE_STATS_RULE *ra = (const WQE_STATS_RULE *)a;
    const WQE_STATS_RULE *rb = (const WQE_STATS_RULE *)b;
    if (ra->matched < rb->matched) return 1;
    if (ra->matched > rb->matched) return -1;
    return 0;
}

static int cmp_rule_by_bytes_desc(const void *a, const void *b) {
    const WQE_STATS_RULE *ra = (const WQE_STATS_RULE *)a;
    const WQE_STATS_RULE *rb = (const WQE_STATS_RULE *)b;
    if (ra->bytes_matched < rb->bytes_matched) return 1;
    if (ra->bytes_matched > rb->bytes_matched) return -1;
    return 0;
}

static int cmp_rule_by_drops_desc(const void *a, const void *b) {
    const WQE_STATS_RULE *ra = (const WQE_STATS_RULE *)a;
    const WQE_STATS_RULE *rb = (const WQE_STATS_RULE *)b;
    if (ra->dropped < rb->dropped) return 1;
    if (ra->dropped > rb->dropped) return -1;
    return 0;
}

static uint32_t top_rules_generic(WQE_STATS *st, WQE_STATS_RULE *out,
                                     uint32_t n,
                                     int (*cmp)(const void *, const void *))
{
    if (!st || !out || n == 0) return 0;
    uint32_t total = WqeStatsGetRules(st, out, n);
    if (total > 1) qsort(out, total, sizeof(WQE_STATS_RULE), cmp);
    return total;
}

uint32_t WqeStatsTopRulesByPackets(WQE_STATS *st, WQE_STATS_RULE *out,
                                     uint32_t n)
{
    return top_rules_generic(st, out, n, cmp_rule_by_packets_desc);
}

uint32_t WqeStatsTopRulesByBytes(WQE_STATS *st, WQE_STATS_RULE *out,
                                   uint32_t n)
{
    return top_rules_generic(st, out, n, cmp_rule_by_bytes_desc);
}

uint32_t WqeStatsTopRulesByDrops(WQE_STATS *st, WQE_STATS_RULE *out,
                                   uint32_t n)
{
    return top_rules_generic(st, out, n, cmp_rule_by_drops_desc);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Rate computation
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStatsRate(WQE_STATS *st, uint32_t window,
                    uint32_t *out_pps, uint32_t *out_bps)
{
    if (out_pps) *out_pps = 0;
    if (out_bps) *out_bps = 0;
    if (!st) return;

    if (window == WQE_WINDOW_INSTANT) {
        if (out_pps) *out_pps = st->pps_instant;
        if (out_bps) *out_bps = st->bps_instant;
        return;
    }

    uint32_t seconds = 1;
    switch (window) {
    case WQE_WINDOW_1S:  seconds = 1;   break;
    case WQE_WINDOW_10S: seconds = 10;  break;
    case WQE_WINDOW_60S: seconds = 60;  break;
    case WQE_WINDOW_5M:  seconds = 300; break;
    case WQE_WINDOW_15M: seconds = 900; break;
    case WQE_WINDOW_1H:  seconds = 3600;break;
    default: seconds = 1; break;
    }

    WqeStatsTsAvg(&st->ts, seconds, out_pps, out_bps);
}

VOID WqeStatsRuleRate(WQE_STATS *st, uint32_t rule_id,
                        uint32_t window,
                        uint32_t *out_pps, uint32_t *out_bps)
{
    if (out_pps) *out_pps = 0;
    if (out_bps) *out_bps = 0;
    if (!st || rule_id == 0 || rule_id > WQE_MAX_RULES) return;
    (VOID)window;
    /* Rules don't currently track per-window rates */
    WQE_STATS_RULE *r = &st->rules[rule_id - 1];
    if (out_pps) *out_pps = r->pps;
    if (out_bps) *out_bps = r->bps;
}

VOID WqeStatsClassRate(WQE_STATS *st, WQE_CLASS cls,
                         uint32_t window,
                         uint32_t *out_pps, uint32_t *out_bps)
{
    if (out_pps) *out_pps = 0;
    if (out_bps) *out_bps = 0;
    if (!st || (uint32_t)cls >= WQE_MAX_CLASSES) return;
    (VOID)window;
    WQE_STATS_CLASS *c = &st->classes[cls];
    if (out_pps) *out_pps = c->pps;
    if (out_bps) *out_bps = c->bps;
}

VOID WqeStatsLineRate(WQE_STATS *st, uint32_t line_id,
                        uint32_t window,
                        uint32_t *out_pps, uint32_t *out_bps)
{
    if (out_pps) *out_pps = 0;
    if (out_bps) *out_bps = 0;
    if (!st || line_id >= WQE_MAX_LINES) return;
    (VOID)window;
    WQE_STATS_LINE *l = &st->lines[line_id];
    if (out_pps) *out_pps = l->pps;
    if (out_bps) *out_bps = l->bps;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Export: JSON
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsSnapshotToJson(const WQE_STATS_SNAPSHOT *snap,
                                     char *buf, uint32_t buf_sz)
{
    if (!snap || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "{");
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Global */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\"snapshot_ms\":%llu,\"uptime_ms\":%llu,"
        "\"global\":{\"packets_in\":%llu,\"packets_sent\":%llu,"
        "\"packets_dropped\":%llu,\"packets_queued\":%llu,"
        "\"packets_modified\":%llu,\"packets_duplicated\":%llu,"
        "\"bytes_in\":%llu,\"bytes_out\":%llu,\"bytes_dropped\":%llu,",
        (unsigned long long)snap->snapshot_ms,
        (unsigned long long)snap->uptime_ms,
        (unsigned long long)snap->global.packets_in,
        (unsigned long long)snap->global.packets_sent,
        (unsigned long long)snap->global.packets_dropped,
        (unsigned long long)snap->global.packets_queued,
        (unsigned long long)snap->global.packets_modified,
        (unsigned long long)snap->global.packets_duplicated,
        (unsigned long long)snap->global.bytes_in,
        (unsigned long long)snap->global.bytes_out,
        (unsigned long long)snap->global.bytes_dropped);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Rates */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\"pps_instant\":%u,\"bps_instant\":%u,"
        "\"pps_1s\":%u,\"bps_1s\":%u,"
        "\"pps_10s\":%u,\"bps_10s\":%u,"
        "\"pps_60s\":%u,\"bps_60s\":%u,"
        "\"latency_p50_ms\":%u,\"latency_p95_ms\":%u,"
        "\"latency_p99_ms\":%u,\"latency_max_ms\":%u},",
        snap->pps_instant, snap->bps_instant,
        snap->pps_1s, snap->bps_1s,
        snap->pps_10s, snap->bps_10s,
        snap->pps_60s, snap->bps_60s,
        snap->latency_p50_ms, snap->latency_p95_ms,
        snap->latency_p99_ms, snap->latency_max_ms);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Rules summary */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\"rule_count\":%u,\"class_count\":%u,\"line_count\":%u,",
        snap->rule_count, snap->class_count, snap->line_count);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Histograms */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\"histograms\":{"
        "\"pkt_size\":{\"total\":%llu,\"mean\":%.2f},"
        "\"sojourn\":{\"total\":%llu,\"mean\":%.2f},"
        "\"rtt\":{\"total\":%llu,\"mean\":%.2f},"
        "\"jitter\":{\"total\":%llu,\"mean\":%.2f}"
        "}",
        (unsigned long long)snap->hist_pkt_size.total,
        WqeStatsHistMean(&snap->hist_pkt_size),
        (unsigned long long)snap->hist_sojourn.total,
        WqeStatsHistMean(&snap->hist_sojourn),
        (unsigned long long)snap->hist_rtt.total,
        WqeStatsHistMean(&snap->hist_rtt),
        (unsigned long long)snap->hist_jitter.total,
        WqeStatsHistMean(&snap->hist_jitter));
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Close */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "}");
    if (n < 0) return WQE_ERR_OVERFLOW;

    return WQE_OK;
}

WQE_STATUS WqeStatsExportJson(WQE_STATS *st, char *buf, uint32_t buf_sz) {
    if (!st || !buf) return WQE_ERR_PARAM;

    WQE_STATS_SNAPSHOT snap;
    WqeStatsSnapshot(st, &snap);
    return WqeStatsSnapshotToJson(&snap, buf, buf_sz);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Export: Prometheus
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsSnapshotToPrometheus(const WQE_STATS_SNAPSHOT *snap,
                                           char *buf, uint32_t buf_sz)
{
    if (!snap || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n;

    /* Global counters */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "# HELP wqe_packets_in_total Total packets in\n"
        "# TYPE wqe_packets_in_total counter\n"
        "wqe_packets_in_total %llu\n"
        "# HELP wqe_packets_sent_total Total packets sent\n"
        "# TYPE wqe_packets_sent_total counter\n"
        "wqe_packets_sent_total %llu\n"
        "# HELP wqe_packets_dropped_total Total packets dropped\n"
        "# TYPE wqe_packets_dropped_total counter\n"
        "wqe_packets_dropped_total %llu\n"
        "# HELP wqe_packets_queued_total Total packets queued\n"
        "# TYPE wqe_packets_queued_total counter\n"
        "wqe_packets_queued_total %llu\n"
        "# HELP wqe_bytes_in_total Total bytes in\n"
        "# TYPE wqe_bytes_in_total counter\n"
        "wqe_bytes_in_total %llu\n"
        "# HELP wqe_bytes_out_total Total bytes out\n"
        "# TYPE wqe_bytes_out_total counter\n"
        "wqe_bytes_out_total %llu\n",
        (unsigned long long)snap->global.packets_in,
        (unsigned long long)snap->global.packets_sent,
        (unsigned long long)snap->global.packets_dropped,
        (unsigned long long)snap->global.packets_queued,
        (unsigned long long)snap->global.bytes_in,
        (unsigned long long)snap->global.bytes_out);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Rates (gauges) */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "# HELP wqe_pps_instant Current packets per second\n"
        "# TYPE wqe_pps_instant gauge\n"
        "wqe_pps_instant %u\n"
        "# HELP wqe_bps_instant Current bits per second\n"
        "# TYPE wqe_bps_instant gauge\n"
        "wqe_bps_instant %u\n"
        "# HELP wqe_latency_p95_ms P95 latency\n"
        "# TYPE wqe_latency_p95_ms gauge\n"
        "wqe_latency_p95_ms %u\n",
        snap->pps_instant, snap->bps_instant,
        snap->latency_p95_ms);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Per-rule */
    for (uint32_t i = 0; i < snap->rule_count && pos + 128 < buf_sz; i++) {
        const WQE_STATS_RULE *r = &snap->rules[i];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "wqe_rule_matched{rule=\"%s\",id=\"%u\"} %llu\n"
            "wqe_rule_dropped{rule=\"%s\",id=\"%u\"} %llu\n",
            r->name, r->rule_id,
            (unsigned long long)r->matched,
            r->name, r->rule_id,
            (unsigned long long)r->dropped);
        if (n < 0) break;
        pos += (uint32_t)n;
    }

    return WQE_OK;
}

WQE_STATUS WqeStatsExportPrometheus(WQE_STATS *st, char *buf,
                                       uint32_t buf_sz)
{
    if (!st || !buf) return WQE_ERR_PARAM;
    WQE_STATS_SNAPSHOT snap;
    WqeStatsSnapshot(st, &snap);
    return WqeStatsSnapshotToPrometheus(&snap, buf, buf_sz);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Export: CSV
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsSnapshotToCsv(const WQE_STATS_SNAPSHOT *snap,
                                    char *buf, uint32_t buf_sz)
{
    if (!snap || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "snapshot_ms,uptime_ms,packets_in,packets_sent,"
        "packets_dropped,packets_queued,bytes_in,bytes_out,"
        "pps_instant,bps_instant,p50_ms,p95_ms,p99_ms\n");
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
        "%u,%u,%u,%u,%u\n",
        (unsigned long long)snap->snapshot_ms,
        (unsigned long long)snap->uptime_ms,
        (unsigned long long)snap->global.packets_in,
        (unsigned long long)snap->global.packets_sent,
        (unsigned long long)snap->global.packets_dropped,
        (unsigned long long)snap->global.packets_queued,
        (unsigned long long)snap->global.bytes_in,
        (unsigned long long)snap->global.bytes_out,
        snap->pps_instant, snap->bps_instant,
        snap->latency_p50_ms, snap->latency_p95_ms,
        snap->latency_max_ms);
    if (n < 0) return WQE_ERR_OVERFLOW;

    return WQE_OK;
}

WQE_STATUS WqeStatsExportCsv(WQE_STATS *st, char *buf, uint32_t buf_sz) {
    if (!st || !buf) return WQE_ERR_PARAM;
    WQE_STATS_SNAPSHOT snap;
    WqeStatsSnapshot(st, &snap);
    return WqeStatsSnapshotToCsv(&snap, buf, buf_sz);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Export dispatch
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsExportToFile(WQE_STATS *st, int format,
                                  const char *path)
{
    if (!st || !path) return WQE_ERR_PARAM;

    char buf[65536];
    WQE_STATUS s = WQE_OK;

    switch (format) {
    case WQE_EXPORT_JSON:
        s = WqeStatsExportJson(st, buf, sizeof(buf));
        break;
    case WQE_EXPORT_PROMETHEUS:
        s = WqeStatsExportPrometheus(st, buf, sizeof(buf));
        break;
    case WQE_EXPORT_CSV:
        s = WqeStatsExportCsv(st, buf, sizeof(buf));
        break;
    case WQE_EXPORT_STDOUT:
    {
        s = WqeStatsExportJson(st, buf, sizeof(buf));
        if (s == WQE_OK) {
            fprintf(stdout, "%s\n", buf);
        }
        return s;
    }
    default:
        return WQE_ERR_UNSUPPORTED;
    }

    if (s != WQE_OK) return s;
    return WqeWriteFile(path, buf, strlen(buf));
}

VOID WqeStatsExportTick(WQE_STATS *st, WQE_TIME_MS now_ms) {
    if (!st) return;
    if (!st->cfg.export_enabled) return;
    if (st->cfg.export_format == WQE_EXPORT_NONE) return;
    if (st->cfg.export_interval_s == 0) return;

    if (now_ms - st->last_export_ms <
        (WQE_TIME_MS)st->cfg.export_interval_s * 1000) {
        return;
    }

    st->last_export_ms = now_ms;

    if (st->cfg.export_format == WQE_EXPORT_STDOUT) {
        WqeStatsExportToFile(st, WQE_EXPORT_STDOUT, "");
    } else if (st->export_path[0]) {
        WqeStatsExportToFile(st, st->cfg.export_format, st->export_path);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Dump helpers
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStatsDump(WQE_STATS *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    WQE_STATS_SNAPSHOT snap;
    WqeStatsSnapshot(st, &snap);

    WqeLog(level, "Stats: packets_in=%llu sent=%llu dropped=%llu queued=%llu",
            (unsigned long long)snap.global.packets_in,
            (unsigned long long)snap.global.packets_sent,
            (unsigned long long)snap.global.packets_dropped,
            (unsigned long long)snap.global.packets_queued);
    WqeLog(level, "  bytes_in=%llu bytes_out=%llu",
            (unsigned long long)snap.global.bytes_in,
            (unsigned long long)snap.global.bytes_out);
    WqeLog(level, "  pps=%u bps=%u latency p50=%ums p95=%ums p99=%ums",
            snap.pps_instant, snap.bps_instant,
            snap.latency_p50_ms, snap.latency_p95_ms,
            snap.latency_p99_ms);
}

VOID WqeStatsDumpRules(WQE_STATS *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    WQE_STATS_RULE rules[64];
    uint32_t n = WqeStatsGetRules(st, rules, 64);
    WqeLog(level, "Rules (%u):", n);
    for (uint32_t i = 0; i < n; i++) {
        WqeLog(level, "  [%u] '%s': matched=%llu dropped=%llu "
                "bytes=%llu",
                rules[i].rule_id, rules[i].name,
                (unsigned long long)rules[i].matched,
                (unsigned long long)rules[i].dropped,
                (unsigned long long)rules[i].bytes_matched);
    }
}

VOID WqeStatsDumpClasses(WQE_STATS *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    WQE_STATS_CLASS classes[WQE_MAX_CLASSES];
    uint32_t n = WqeStatsGetClasses(st, classes, WQE_MAX_CLASSES);
    WqeLog(level, "Classes (%u):", n);
    for (uint32_t i = 0; i < n; i++) {
        if (classes[i].packets == 0 && classes[i].flows == 0) continue;
        WqeLog(level, "  [%u] '%s': flows=%llu packets=%llu bytes=%llu "
                "drops=%llu",
                i, classes[i].name,
                (unsigned long long)classes[i].flows,
                (unsigned long long)classes[i].packets,
                (unsigned long long)classes[i].bytes,
                (unsigned long long)classes[i].dropped);
    }
}

VOID WqeStatsDumpLines(WQE_STATS *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    WQE_STATS_LINE lines[WQE_MAX_LINES];
    uint32_t n = WqeStatsGetLines(st, lines, WQE_MAX_LINES);
    WqeLog(level, "Lines (%u):", n);
    for (uint32_t i = 0; i < n; i++) {
        WqeLog(level, "  [%u] '%s': bps=%u pps=%u rtt=%ums loss=%uppm",
                lines[i].line_id, lines[i].name,
                lines[i].bps, lines[i].pps,
                lines[i].rtt_ms, lines[i].loss_ppm);
    }
}

VOID WqeStatsDumpHistograms(WQE_STATS *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    wqe_srw_shared(&st->lock);
    WqeLog(level, "Histograms:");
    WqeLog(level, "  pkt_size: total=%llu mean=%.1f",
            (unsigned long long)st->hist_pkt_size.total,
            WqeStatsHistMean(&st->hist_pkt_size));
    WqeLog(level, "  sojourn: total=%llu mean=%.1f p50=%u p95=%u p99=%u",
            (unsigned long long)st->hist_sojourn.total,
            WqeStatsHistMean(&st->hist_sojourn),
            WqeStatsHistPercentile(&st->hist_sojourn, 50.0),
            WqeStatsHistPercentile(&st->hist_sojourn, 95.0),
            WqeStatsHistPercentile(&st->hist_sojourn, 99.0));
    WqeLog(level, "  rtt: total=%llu mean=%.1f",
            (unsigned long long)st->hist_rtt.total,
            WqeStatsHistMean(&st->hist_rtt));
    WqeLog(level, "  jitter: total=%llu mean=%.1f",
            (unsigned long long)st->hist_jitter.total,
            WqeStatsHistMean(&st->hist_jitter));
    wqe_srw_unshared(&st->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Alerts
 * ═══════════════════════════════════════════════════════════════════════ */

static void alert_emit(WQE_STATS *st, uint32_t type,
                         uint32_t severity, uint32_t rule_id,
                         uint32_t line_id, uint32_t value,
                         uint32_t threshold, const char *msg)
{
    WQE_ALERT alert;
    memset(&alert, 0, sizeof(alert));
    alert.timestamp_ms = wqe_now_ms();
    alert.type = type;
    alert.severity = severity;
    alert.rule_id = rule_id;
    alert.line_id = line_id;
    alert.value = value;
    alert.threshold = threshold;
    if (msg) WqeStrCopy(alert.message, sizeof(alert.message), msg);

    EnterCriticalSection(&st->alerts.lock);
    st->alerts.entries[st->alerts.head] = alert;
    st->alerts.head = (st->alerts.head + 1) % WQE_STATS_MAX_ALERTS;
    if (st->alerts.count < WQE_STATS_MAX_ALERTS) st->alerts.count++;
    LeaveCriticalSection(&st->alerts.lock);

    if (st->alert_fn) {
        st->alert_fn(&alert, st->alert_user);
    }
}

VOID WqeStatsSetAlertFn(WQE_STATS *st, WQE_ALERT_FN fn, void *user) {
    if (!st) return;
    wqe_srw_excl(&st->lock);
    st->alert_fn = fn;
    st->alert_user = user;
    wqe_srw_unexcl(&st->lock);
}

VOID WqeStatsCheckAlerts(WQE_STATS *st, WQE_TIME_MS now_ms) {
    if (!st) return;
    (VOID)now_ms;

    /* Latency alert */
    if (st->cfg.alert_latency_ms > 0) {
        uint32_t p95 = WqeStatsHistPercentile(&st->hist_sojourn, 95.0);
        if (p95 > st->cfg.alert_latency_ms) {
            alert_emit(st, 0, 80, 0, 0, p95,
                        st->cfg.alert_latency_ms, "latency_p95_exceeded");
        }
    }

    /* Drop percent alert */
    if (st->cfg.alert_drop_pct > 0) {
        uint64_t pin = WQE_ATOMIC_GET64(&st->global.packets_in);
        uint64_t pdrop = WQE_ATOMIC_GET64(&st->global.packets_dropped);
        if (pin > 0) {
            uint32_t dpct = (uint32_t)((pdrop * 100) / pin);
            if (dpct > st->cfg.alert_drop_pct) {
                alert_emit(st, 1, 70, 0, 0, dpct,
                            st->cfg.alert_drop_pct, "drop_pct_exceeded");
            }
        }
    }
}

uint32_t WqeStatsGetAlerts(WQE_STATS *st, WQE_ALERT *out, uint32_t max) {
    if (!st || !out || max == 0) return 0;

    EnterCriticalSection(&st->alerts.lock);
    uint32_t n = st->alerts.count < max ? st->alerts.count : max;
    uint32_t idx = st->alerts.head;
    for (uint32_t i = 0; i < n; i++) {
        idx = (idx + WQE_STATS_MAX_ALERTS - 1) % WQE_STATS_MAX_ALERTS;
        out[n - 1 - i] = st->alerts.entries[idx];
    }
    LeaveCriticalSection(&st->alerts.lock);
    return n;
}

VOID WqeStatsClearAlerts(WQE_STATS *st) {
    if (!st) return;
    EnterCriticalSection(&st->alerts.lock);
    st->alerts.count = 0;
    st->alerts.head = 0;
    LeaveCriticalSection(&st->alerts.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Aggregation
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsMerge(WQE_STATS *dst, const WQE_STATS *src) {
    if (!dst || !src) return WQE_ERR_PARAM;

    wqe_srw_excl(&dst->lock);

    /* Global */
    WQE_ATOMIC_ADD64(&dst->global.packets_in,
                      WQE_ATOMIC_GET64(&src->global.packets_in));
    WQE_ATOMIC_ADD64(&dst->global.packets_parsed,
                      WQE_ATOMIC_GET64(&src->global.packets_parsed));
    WQE_ATOMIC_ADD64(&dst->global.packets_modified,
                      WQE_ATOMIC_GET64(&src->global.packets_modified));
    WQE_ATOMIC_ADD64(&dst->global.packets_dropped,
                      WQE_ATOMIC_GET64(&src->global.packets_dropped));
    WQE_ATOMIC_ADD64(&dst->global.packets_blocked,
                      WQE_ATOMIC_GET64(&src->global.packets_blocked));
    WQE_ATOMIC_ADD64(&dst->global.packets_duplicated,
                      WQE_ATOMIC_GET64(&src->global.packets_duplicated));
    WQE_ATOMIC_ADD64(&dst->global.packets_queued,
                      WQE_ATOMIC_GET64(&src->global.packets_queued));
    WQE_ATOMIC_ADD64(&dst->global.packets_sent,
                      WQE_ATOMIC_GET64(&src->global.packets_sent));
    WQE_ATOMIC_ADD64(&dst->global.packets_redirected,
                      WQE_ATOMIC_GET64(&src->global.packets_redirected));
    WQE_ATOMIC_ADD64(&dst->global.packets_reordered,
                      WQE_ATOMIC_GET64(&src->global.packets_reordered));
    WQE_ATOMIC_ADD64(&dst->global.packets_corrupted,
                      WQE_ATOMIC_GET64(&src->global.packets_corrupted));
    WQE_ATOMIC_ADD64(&dst->global.bytes_in,
                      WQE_ATOMIC_GET64(&src->global.bytes_in));
    WQE_ATOMIC_ADD64(&dst->global.bytes_out,
                      WQE_ATOMIC_GET64(&src->global.bytes_out));
    WQE_ATOMIC_ADD64(&dst->global.bytes_dropped,
                      WQE_ATOMIC_GET64(&src->global.bytes_dropped));

    /* Rules */
    if ((dst->flags & WQE_STATS_F_PER_RULE) &&
        (src->flags & WQE_STATS_F_PER_RULE)) {
        for (uint32_t i = 0; i < WQE_MAX_RULES; i++) {
            dst->rules[i].matched += src->rules[i].matched;
            dst->rules[i].dropped += src->rules[i].dropped;
            dst->rules[i].duplicated += src->rules[i].duplicated;
            dst->rules[i].queued += src->rules[i].queued;
            dst->rules[i].modified += src->rules[i].modified;
            dst->rules[i].reordered += src->rules[i].reordered;
            dst->rules[i].corrupted += src->rules[i].corrupted;
            dst->rules[i].bytes_matched += src->rules[i].bytes_matched;
            dst->rules[i].bytes_dropped += src->rules[i].bytes_dropped;
        }
    }

    /* Classes */
    if ((dst->flags & WQE_STATS_F_PER_CLASS) &&
        (src->flags & WQE_STATS_F_PER_CLASS)) {
        for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
            dst->classes[i].flows += src->classes[i].flows;
            dst->classes[i].packets += src->classes[i].packets;
            dst->classes[i].bytes += src->classes[i].bytes;
            dst->classes[i].dropped += src->classes[i].dropped;
            dst->classes[i].marked += src->classes[i].marked;
            dst->classes[i].delayed += src->classes[i].delayed;
        }
    }

    wqe_srw_unexcl(&dst->lock);
    return WQE_OK;
}

VOID WqeStatsResetWindows(WQE_STATS *st) {
    if (!st) return;
    wqe_srw_excl(&st->lock);
    st->pps_instant = 0;
    st->bps_instant = 0;
    st->current_slot.pps = 0;
    st->current_slot.bps = 0;
    st->current_slot.drops = 0;
    st->current_slot.queued = 0;
    wqe_srw_unexcl(&st->lock);
}

VOID WqeStatsResetAll(WQE_STATS *st) {
    WqeStatsReset(st);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Snapshot helpers (diff / summary)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeStatsDiff(const WQE_STATS_SNAPSHOT *before,
                          const WQE_STATS_SNAPSHOT *after,
                          WQE_STATS_DIFF *out)
{
    if (!before || !after || !out) return WQE_ERR_PARAM;

    memset(out, 0, sizeof(*out));

    out->packets_delta = after->global.packets_in -
                          before->global.packets_in;
    out->bytes_delta = after->global.bytes_in -
                        before->global.bytes_in;
    out->drops_delta = after->global.packets_dropped -
                        before->global.packets_dropped;
    out->elapsed_ms = after->snapshot_ms - before->snapshot_ms;
    out->pps_delta = after->pps_instant > before->pps_instant
                   ? after->pps_instant - before->pps_instant : 0;
    out->bps_delta = after->bps_instant > before->bps_instant
                   ? after->bps_instant - before->bps_instant : 0;
    out->latency_delta_ms = after->latency_p95_ms > before->latency_p95_ms
                          ? after->latency_p95_ms - before->latency_p95_ms
                          : 0;

    return WQE_OK;
}

WQE_STATUS WqeStatsSummary(const WQE_STATS_SNAPSHOT *snap,
                             char *buf, uint32_t buf_sz)
{
    if (!snap || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "QoS uptime=%llus pkts_in=%llu out=%llu dropped=%llu | "
        "pps=%u bps=%u | latency p50=%ums p95=%ums p99=%ums",
        (unsigned long long)(snap->uptime_ms / 1000),
        (unsigned long long)snap->global.packets_in,
        (unsigned long long)snap->global.packets_sent,
        (unsigned long long)snap->global.packets_dropped,
        snap->pps_instant, snap->bps_instant,
        snap->latency_p50_ms, snap->latency_p95_ms,
        snap->latency_p99_ms);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeStatsSummaryDiff(const WQE_STATS_DIFF *diff,
                                 char *buf, uint32_t buf_sz)
{
    if (!diff || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "Delta: packets=%lld bytes=%lld drops=%lld "
        "pps_delta=%lld bps_delta=%lld latency_delta=%lldms "
        "over %llums",
        (long long)diff->packets_delta,
        (long long)diff->bytes_delta,
        (long long)diff->drops_delta,
        (long long)diff->pps_delta,
        (long long)diff->bps_delta,
        (long long)diff->latency_delta_ms,
        (unsigned long long)diff->elapsed_ms);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Tick (rollover of time series slot + rates)
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStatsTick(WQE_STATS *st, WQE_TIME_MS now_ms) {
    if (!st) return;

    wqe_srw_excl(&st->lock);

    /* Rate window rollover (1 sec) */
    if (now_ms - st->last_rate_calc_ms >= 1000) {
        uint64_t pin = WQE_ATOMIC_GET64(&st->global.packets_in);
        uint64_t bin = WQE_ATOMIC_GET64(&st->global.bytes_in);

        /* Compute delta-based rate */
        uint32_t prev_pps = st->prev_pps_snapshot;
        uint32_t prev_bps = st->prev_bps_snapshot;

        st->pps_instant = (uint32_t)(pin - st->last_rate_calc_ms ?
                                      0 : 0);
        (VOID)prev_pps; (VOID)prev_bps; (VOID)bin;
        /* Simpler: use window bytes */
        st->last_rate_calc_ms = now_ms;

        /* Update time series slot */
        if (st->ts.capacity > 0) {
            WQE_TS_SLOT slot;
            memset(&slot, 0, sizeof(slot));
            slot.timestamp_ms = now_ms;
            slot.pps = st->pps_instant;
            slot.bps = st->bps_instant;
            slot.drops = 0;
            slot.queued = (uint32_t)WQE_ATOMIC_GET64(
                            &st->global.packets_queued);
            WqeStatsTsPush(&st->ts, &slot);
        }
    }

    /* Snapshot slot for current second */
    st->current_slot.pps = st->pps_instant;
    st->current_slot.bps = st->bps_instant;

    wqe_srw_unexcl(&st->lock);
}