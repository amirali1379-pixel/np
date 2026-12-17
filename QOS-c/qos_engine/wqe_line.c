/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_line.c
 *
 *  QoS Engine — Multi-WAN line selection implementation.
 *
 *  STANDALONE: وابسته به wqe_line.h, wqe_config.h, wqe_util.h,
 *              wqe_types.h.
 *
 *  پیاده‌سازی شامل:
 *      - Per-line state tracking (RTT, loss, congestion, online)
 *      - ۸ سیاست انتخاب (least_loaded / weighted / hash / sticky /
 *        lowest_rtt / round_robin / priority / adaptive)
 *      - Failover (خط down → خط backup)
 *      - Rebalance (توزیع مجدد بار)
 *      - Flow affinity (per-flow stickiness)
 *      - Per-class preference (class → line mapping)
 *      - Probe mechanism (health check)
 *      - Tick / aging / reevaluation
 *      - Statistics + JSON + debug
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeLineInit: از WqeCoreInit
 *      - WqeLineAdd: از config loader
 *      - WqeLineSelect: از policy engine قبل از send
 *      - WqeLineOnIngress/Egress: از hot path
 *      - WqeLineOnRtt/Loss: از flow module
 *      - WqeLineTick: از tick thread (1 Hz)
 *      - WqeLineTriggerFailover: از reevaluate
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_line.h"
#include "wqe_config.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

#define LINE_FLOW_AFFINITY_SLOTS   4096
#define LINE_FLOW_AFFINITY_MASK    (LINE_FLOW_AFFINITY_SLOTS - 1)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Flow affinity entry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct AFFINITY_ENTRY_S {
    uint32_t      flow_hash;
    uint32_t      line_id;
    WQE_TIME_MS   expires_at_ms;
    int           in_use;
} AFFINITY_ENTRY;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Line manager structure
 * ═══════════════════════════════════════════════════════════════════════ */

struct WQE_LINE_MGR_S {
    WQE_LINE_CFG     cfg;

    /* ─── Lines ─── */
    WQE_LINE_STATE   lines[WQE_MAX_LINES];
    uint32_t         line_count;

    /* ─── Round robin counter ─── */
    uint32_t         rr_offset;

    /* ─── Flow affinity table ─── */
    AFFINITY_ENTRY  *affinity;

    /* ─── Per-class preference ─── */
    int32_t          class_prefer[WQE_MAX_CLASSES];
    int32_t          class_fallback[WQE_MAX_CLASSES];

    /* ─── Probe callback ─── */
    WQE_LINE_PROBE_FN probe_fn;
    void             *probe_user;
    uint32_t          probe_target[WQE_MAX_LINES];

    /* ─── Path-change callback ─── */
    WQE_PATH_CHANGE_FN_A path_change_fn;
    void              *path_change_user;

    /* ─── Congestion callback ─── */
    WQE_CONG_CHANGE_FN_A cong_change_fn;
    void               *cong_change_user;

    /* ─── Aggregates ─── */
    uint64_t         total_selections;
    uint64_t         total_failovers;
    uint64_t         total_rebalances;
    uint64_t         total_sticky_hits;
    uint64_t         total_no_line;

    uint64_t         failover_events;
    uint64_t         rebalance_events;
    uint64_t         line_up_events;
    uint64_t         line_down_events;

    WQE_TIME_MS      last_failover_ms;
    WQE_TIME_MS      last_rebalance_ms;
    WQE_TIME_MS      last_probe_ms;
    WQE_TIME_MS      last_tick_ms;

    /* ─── Lock ─── */
    WQE_SRW_LOCK     lock;   /* was SRWLOCK — aligned with wqe_srw_* helpers */

    /* ─── Registry link ─── */
    struct WQE_LINE_MGR_S *reg_next;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct LINE_REGISTRY_S {
    CRITICAL_SECTION       lock;
    struct WQE_LINE_MGR_S *head;
    uint32_t               count;
    int                    initialized;
} LINE_REGISTRY;

static LINE_REGISTRY g_line_reg = { 0 };

static void line_registry_init(void) {
    if (g_line_reg.initialized) return;
    InitializeCriticalSection(&g_line_reg.lock);
    g_line_reg.head = NULL;
    g_line_reg.count = 0;
    g_line_reg.initialized = 1;
}

WQE_STATUS WqeLineRegistryAdd(WQE_LINE_MGR *mgr) {
    if (!mgr) return WQE_ERR_PARAM;
    line_registry_init();

    EnterCriticalSection(&g_line_reg.lock);
    mgr->reg_next = g_line_reg.head;
    g_line_reg.head = mgr;
    g_line_reg.count++;
    LeaveCriticalSection(&g_line_reg.lock);
    return WQE_OK;
}

VOID WqeLineRegistryRemove(WQE_LINE_MGR *mgr) {
    if (!mgr || !g_line_reg.initialized) return;

    EnterCriticalSection(&g_line_reg.lock);
    struct WQE_LINE_MGR_S **pp = &g_line_reg.head;
    while (*pp) {
        if (*pp == mgr) {
            *pp = mgr->reg_next;
            if (g_line_reg.count > 0) g_line_reg.count--;
            break;
        }
        pp = &(*pp)->reg_next;
    }
    LeaveCriticalSection(&g_line_reg.lock);
}

uint32_t WqeLineRegistryIterate(WQE_LINE_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !g_line_reg.initialized) return 0;

    struct WQE_LINE_MGR_S *snapshot[64];
    uint32_t count = 0;

    EnterCriticalSection(&g_line_reg.lock);
    struct WQE_LINE_MGR_S *mgr = g_line_reg.head;
    while (mgr && count < 64) {
        snapshot[count++] = mgr;
        mgr = mgr->reg_next;
    }
    LeaveCriticalSection(&g_line_reg.lock);

    for (uint32_t i = 0; i < count; i++) {
        n++;
        if (fn(snapshot[i], user) != 0) break;
    }
    return n;
}

uint32_t WqeLineRegistryCount(VOID) {
    return g_line_reg.initialized ? g_line_reg.count : 0;
}

VOID WqeLineTickAll(WQE_TIME_MS now_ms) {
    struct WQE_LINE_MGR_S *snapshot[64];
    uint32_t n = 0;

    line_registry_init();
    EnterCriticalSection(&g_line_reg.lock);
    struct WQE_LINE_MGR_S *mgr = g_line_reg.head;
    while (mgr && n < 64) {
        snapshot[n++] = mgr;
        mgr = mgr->reg_next;
    }
    LeaveCriticalSection(&g_line_reg.lock);

    for (uint32_t i = 0; i < n; i++) {
        WqeLineTick(snapshot[i], now_ms);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Config defaults / presets
 * ═══════════════════════════════════════════════════════════════════════ */

static void line_cfg_defaults(WQE_LINE_CFG *c) {
    memset(c, 0, sizeof(*c));
    c->flags = WQE_LINE_F_INITIALIZED |
               WQE_LINE_F_AUTO_FAILOVER |
               WQE_LINE_F_AUTO_REBALANCE |
               WQE_LINE_F_PROBE_ENABLED |
               WQE_LINE_F_STICKY_ENABLED;

    c->selector = WQE_SELECT_LEAST_LOAD;
    c->mode = WQE_LINE_MODE_ACTIVE_PASSIVE;

    c->sticky_ms = WQE_LINE_DEFAULT_STICKY_MS;
    c->rebalance_interval_ms = WQE_LINE_DEFAULT_REBALANCE_MS;
    c->hysteresis_ms = WQE_LINE_DEFAULT_HYSTERESIS_MS;
    c->probe_interval_ms = WQE_LINE_DEFAULT_PROBE_INTERVAL_MS;
    c->probe_timeout_ms = WQE_LINE_DEFAULT_PROBE_TIMEOUT_MS;
    c->probe_fail_threshold = WQE_LINE_DEFAULT_PROBE_FAIL_THRESH;
    c->probe_success_threshold = WQE_LINE_DEFAULT_PROBE_SUCCESS_TH;

    c->rtt_degraded_ms = WQE_LINE_DEFAULT_RTT_DEGRADED_MS;
    c->rtt_high_ms = WQE_LINE_DEFAULT_RTT_HIGH_MS;
    c->loss_degraded_ppm = WQE_LINE_DEFAULT_LOSS_DEGRADED_PPM;
    c->loss_high_ppm = WQE_LINE_DEFAULT_LOSS_HIGH_PPM;
    c->util_congested_pct = WQE_LINE_DEFAULT_UTIL_CONGESTED_PCT;

    c->failover_rtt_ratio = WQE_LINE_DEFAULT_FAILOVER_RTT_RATIO;
    c->failover_loss_ppm = WQE_LINE_DEFAULT_FAILOVER_LOSS_PPM;

    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        c->class_prefer[i] = -1;
        c->class_fallback[i] = -1;
    }

    c->hash_seed = 0xC0FFEEu;
    c->rebalance_band_pct = 15;
}

VOID WqeLineDefaultCfg(WQE_LINE_CFG *out) {
    if (!out) return;
    line_cfg_defaults(out);
}

VOID WqeLinePresetDualWan(WQE_LINE_CFG *out) {
    if (!out) return;
    line_cfg_defaults(out);
    out->selector = WQE_SELECT_PRIORITY;
    out->flags |= WQE_LINE_F_AUTO_FAILOVER;
    out->sticky_ms = 60000;
    out->failover_rtt_ratio = 2.5;
    out->failover_loss_ppm = 150000;
}

VOID WqeLinePresetBalanced(WQE_LINE_CFG *out) {
    if (!out) return;
    line_cfg_defaults(out);
    out->selector = WQE_SELECT_WEIGHTED;
    out->flags |= WQE_LINE_F_AUTO_REBALANCE;
    out->rebalance_interval_ms = 10000;
}

VOID WqeLinePresetFailover(WQE_LINE_CFG *out) {
    if (!out) return;
    line_cfg_defaults(out);
    out->selector = WQE_SELECT_PRIORITY;
    out->sticky_ms = 0;
    out->rebalance_interval_ms = 0;
}

VOID WqeLinePresetGaming(WQE_LINE_CFG *out) {
    if (!out) return;
    line_cfg_defaults(out);
    out->selector = WQE_SELECT_LOWEST_RTT;
    out->flags |= WQE_LINE_F_STICKY_ENABLED;
    out->sticky_ms = 120000;   /* 2 min */
    out->rtt_degraded_ms = 60;
    out->rtt_high_ms = 150;
    out->failover_rtt_ratio = 1.8;
}

VOID WqeLinePresetBulk(WQE_LINE_CFG *out) {
    if (!out) return;
    line_cfg_defaults(out);
    out->selector = WQE_SELECT_LEAST_LOAD;
    out->flags |= WQE_LINE_F_AUTO_REBALANCE;
    out->rebalance_interval_ms = 5000;
    out->rebalance_band_pct = 20;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeLineInit(void) {
    line_registry_init();
    WqeLog(WQE_LOG_INFO, "Line subsystem initialized");
    return WQE_OK;
}

VOID WqeLineShutdown(void) {
    if (g_line_reg.initialized) {
        EnterCriticalSection(&g_line_reg.lock);
        g_line_reg.head = NULL;
        g_line_reg.count = 0;
        LeaveCriticalSection(&g_line_reg.lock);
        DeleteCriticalSection(&g_line_reg.lock);
        g_line_reg.initialized = 0;
    }
    WqeLog(WQE_LOG_INFO, "Line subsystem shutdown");
}

WQE_LINE_MGR *WqeLineMgrCreate(const WQE_LINE_CFG *cfg_in) {
    WQE_LINE_CFG local;
    if (cfg_in) {
        local = *cfg_in;
    } else {
        line_cfg_defaults(&local);
    }

    WQE_LINE_MGR *mgr = (WQE_LINE_MGR *)WqeAllocZero(sizeof(WQE_LINE_MGR));
    if (!mgr) return NULL;

    mgr->cfg = local;
    mgr->line_count = 0;
    mgr->rr_offset = 0;

    mgr->affinity = (AFFINITY_ENTRY *)WqeAllocZero(
                      LINE_FLOW_AFFINITY_SLOTS * sizeof(AFFINITY_ENTRY));
    if (!mgr->affinity) {
        WqeFree(mgr);
        return NULL;
    }

    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        mgr->class_prefer[i] = local.class_prefer[i];
        mgr->class_fallback[i] = local.class_fallback[i];
    }

    for (uint32_t i = 0; i < WQE_MAX_LINES; i++) {
        mgr->lines[i].id = i;
        mgr->lines[i].status = WQE_LINE_STATUS_UNKNOWN;
        mgr->probe_target[i] = 0;
    }

    mgr->probe_fn = NULL;
    mgr->probe_user = NULL;
    mgr->path_change_fn = NULL;
    mgr->cong_change_fn = NULL;
    mgr->last_tick_ms = wqe_now_ms();

    wqe_srw_init(&mgr->lock);

    mgr->reg_next = NULL;

    WqeLineRegistryAdd(mgr);

    WqeLog(WQE_LOG_INFO, "Line manager created (selector=%d)",
            (int)local.selector);
    return mgr;
}

VOID WqeLineMgrDestroy(WQE_LINE_MGR *mgr) {
    if (!mgr) return;
    WqeLineRegistryRemove(mgr);
    if (mgr->affinity) {
        WqeFree(mgr->affinity);
        mgr->affinity = NULL;
    }
    WqeFree(mgr);
}

WQE_LINE_MGR *WqeLineMgrGlobal(void) {
    /* Return the first manager registered (or NULL) */
    if (!g_line_reg.initialized) return NULL;
    WQE_LINE_MGR *found = NULL;
    EnterCriticalSection(&g_line_reg.lock);
    found = g_line_reg.head;
    LeaveCriticalSection(&g_line_reg.lock);
    return found;
}

WQE_STATUS WqeLineMgrReset(WQE_LINE_MGR *mgr) {
    if (!mgr) return WQE_ERR_PARAM;

    wqe_srw_excl(&mgr->lock);

    memset(mgr->lines, 0, sizeof(mgr->lines));
    for (uint32_t i = 0; i < WQE_MAX_LINES; i++) {
        mgr->lines[i].id = i;
        mgr->lines[i].status = WQE_LINE_STATUS_UNKNOWN;
    }
    mgr->line_count = 0;
    mgr->rr_offset = 0;

    if (mgr->affinity) {
        memset(mgr->affinity, 0,
                LINE_FLOW_AFFINITY_SLOTS * sizeof(AFFINITY_ENTRY));
    }

    mgr->total_selections = 0;
    mgr->total_failovers = 0;
    mgr->total_rebalances = 0;
    mgr->total_sticky_hits = 0;
    mgr->total_no_line = 0;

    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Line registration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeLineAdd(WQE_LINE_MGR *mgr, const WQE_LINE *def) {
    if (!mgr || !def) return WQE_ERR_PARAM;

    wqe_srw_excl(&mgr->lock);

    if (mgr->line_count >= WQE_MAX_LINES) {
        wqe_srw_unexcl(&mgr->lock);
        return WQE_ERR_FULL;
    }

    uint32_t idx = mgr->line_count;
    WQE_LINE_STATE *l = &mgr->lines[idx];

    memset(l, 0, sizeof(*l));
    l->id = def->id ? def->id : idx;
    WqeStrCopy(l->name, sizeof(l->name), def->name);
    l->ifindex = def->ifindex;
    l->role = def->role;
    l->status = def->enabled ? WQE_LINE_STATUS_UP
                             : WQE_LINE_STATUS_DISABLED;
    l->up_kbps = def->up_kbps;
    l->down_kbps = def->down_kbps;
    l->cost = def->cost;
    l->weight = def->weight ? def->weight : 100;
    l->enabled = def->enabled;
    l->health_flags = l->enabled ? WQE_LINE_HF_ONLINE : 0;
    l->rtt_ms = def->rtt_ms;
    l->rtt_min_ms = def->rtt_ms;
    l->rtt_max_ms = def->rtt_ms;
    l->weight_effective = l->weight;
    l->first_seen_ms = wqe_now_ms();
    l->last_activity_ms = l->first_seen_ms;
    l->last_status_change_ms = l->first_seen_ms;
    l->rate_window_start_ms = l->first_seen_ms;

    mgr->line_count++;

    WqeLog(WQE_LOG_INFO, "Line added: id=%u name=%s ifindex=%u "
            "up=%u down=%u", l->id, l->name, l->ifindex,
            l->up_kbps, l->down_kbps);

    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineRemove(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return WQE_ERR_PARAM;

    wqe_srw_excl(&mgr->lock);

    int32_t found = -1;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (mgr->lines[i].id == line_id) {
            found = (int32_t)i;
            break;
        }
    }
    if (found < 0) {
        wqe_srw_unexcl(&mgr->lock);
        return WQE_ERR_NOTFOUND;
    }

    /* Shift array */
    for (uint32_t i = (uint32_t)found; i + 1 < mgr->line_count; i++) {
        mgr->lines[i] = mgr->lines[i + 1];
    }
    mgr->line_count--;

    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineEnable(WQE_LINE_MGR *mgr, uint32_t line_id,
                           int enable)
{
    if (!mgr) return WQE_ERR_PARAM;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = NULL;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (mgr->lines[i].id == line_id) {
            l = &mgr->lines[i];
            break;
        }
    }
    if (!l) {
        wqe_srw_unexcl(&mgr->lock);
        return WQE_ERR_NOTFOUND;
    }

    l->enabled = enable ? 1 : 0;
    if (enable) {
        if (l->status == WQE_LINE_STATUS_DISABLED) {
            l->status = WQE_LINE_STATUS_UP;
            l->health_flags |= WQE_LINE_HF_ONLINE;
        }
    } else {
        l->status = WQE_LINE_STATUS_DISABLED;
        l->health_flags &= ~WQE_LINE_HF_ONLINE;
    }

    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineManualUp(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (mgr->lines[i].id == line_id) {
            mgr->lines[i].health_flags |= WQE_LINE_HF_MANUAL_UP;
            mgr->lines[i].health_flags &= ~WQE_LINE_HF_MANUAL_DOWN;
            mgr->lines[i].status = WQE_LINE_STATUS_UP;
            mgr->lines[i].health_flags |= WQE_LINE_HF_ONLINE;
            wqe_srw_unexcl(&mgr->lock);
            return WQE_OK;
        }
    }
    wqe_srw_unexcl(&mgr->lock);
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeLineManualDown(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (mgr->lines[i].id == line_id) {
            mgr->lines[i].health_flags |= WQE_LINE_HF_MANUAL_DOWN;
            mgr->lines[i].health_flags &= ~WQE_LINE_HF_MANUAL_UP;
            mgr->lines[i].status = WQE_LINE_STATUS_DOWN;
            mgr->lines[i].health_flags &= ~WQE_LINE_HF_ONLINE;
            wqe_srw_unexcl(&mgr->lock);
            return WQE_OK;
        }
    }
    wqe_srw_unexcl(&mgr->lock);
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeLineManualClear(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (mgr->lines[i].id == line_id) {
            mgr->lines[i].health_flags &= ~(WQE_LINE_HF_MANUAL_UP |
                                              WQE_LINE_HF_MANUAL_DOWN);
            mgr->lines[i].status = WQE_LINE_STATUS_UP;
            mgr->lines[i].health_flags |= WQE_LINE_HF_ONLINE;
            wqe_srw_unexcl(&mgr->lock);
            return WQE_OK;
        }
    }
    wqe_srw_unexcl(&mgr->lock);
    return WQE_ERR_NOTFOUND;
}

WQE_LINE_STATE *WqeLineGet(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return NULL;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (mgr->lines[i].id == line_id) return &mgr->lines[i];
    }
    return NULL;
}

WQE_LINE_STATE *WqeLineFindByName(WQE_LINE_MGR *mgr, const char *name) {
    if (!mgr || !name) return NULL;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (WqeStrCaseCmp(mgr->lines[i].name, name) == 0) {
            return &mgr->lines[i];
        }
    }
    return NULL;
}

uint32_t WqeLineList(WQE_LINE_MGR *mgr, WQE_LINE_STATE **out,
                       uint32_t max)
{
    if (!mgr || !out || max == 0) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < mgr->line_count && n < max; i++) {
        out[n++] = &mgr->lines[i];
    }
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Flow affinity
 * ═══════════════════════════════════════════════════════════════════════ */

static AFFINITY_ENTRY *affinity_lookup(WQE_LINE_MGR *mgr,
                                         uint32_t flow_hash,
                                         WQE_TIME_MS now_ms)
{
    if (!mgr->affinity) return NULL;

    uint32_t idx = flow_hash & LINE_FLOW_AFFINITY_MASK;
    AFFINITY_ENTRY *e = &mgr->affinity[idx];

    if (!e->in_use) return NULL;
    if (e->flow_hash != flow_hash) return NULL;
    if (e->expires_at_ms <= now_ms) {
        e->in_use = 0;
        return NULL;
    }
    return e;
}

static void affinity_store(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                             uint32_t line_id, WQE_TIME_MS now_ms,
                             uint32_t affinity_ms)
{
    if (!mgr->affinity) return;

    uint32_t idx = flow_hash & LINE_FLOW_AFFINITY_MASK;
    AFFINITY_ENTRY *e = &mgr->affinity[idx];

    e->flow_hash = flow_hash;
    e->line_id = line_id;
    e->expires_at_ms = now_ms + affinity_ms;
    e->in_use = 1;
}

WQE_STATUS WqeLineRecordFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                                uint32_t line_id, WQE_TIME_MS now_ms,
                                uint32_t affinity_ms)
{
    if (!mgr) return WQE_ERR_PARAM;
    if (affinity_ms == 0) affinity_ms = mgr->cfg.sticky_ms;

    wqe_srw_excl(&mgr->lock);
    affinity_store(mgr, flow_hash, line_id, now_ms, affinity_ms);
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

uint32_t WqeLineLookupFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                             WQE_TIME_MS now_ms)
{
    if (!mgr) return 0;

    wqe_srw_shared(&mgr->lock);
    AFFINITY_ENTRY *e = affinity_lookup(mgr, flow_hash, now_ms);
    uint32_t line = e ? e->line_id : UINT32_MAX;
    wqe_srw_unshared(&mgr->lock);

    if (line != UINT32_MAX) {
        InterlockedIncrement64(&mgr->total_sticky_hits);
    }
    return line;
}

VOID WqeLineReleaseFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash) {
    if (!mgr || !mgr->affinity) return;
    wqe_srw_excl(&mgr->lock);
    uint32_t idx = flow_hash & LINE_FLOW_AFFINITY_MASK;
    if (mgr->affinity[idx].in_use &&
        mgr->affinity[idx].flow_hash == flow_hash) {
        mgr->affinity[idx].in_use = 0;
    }
    wqe_srw_unexcl(&mgr->lock);
}

WQE_STATUS WqeLineAssignFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                               uint32_t line_id, uint32_t affinity_ms)
{
    if (!mgr) return WQE_ERR_PARAM;
    return WqeLineRecordFlow(mgr, flow_hash, line_id, wqe_now_ms(),
                              affinity_ms);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Selection policies
 * ═══════════════════════════════════════════════════════════════════════ */

/* Helper: is this line usable? */
static int line_usable(const WQE_LINE_STATE *l) {
    if (!l->enabled) return 0;
    if (l->status == WQE_LINE_STATUS_DOWN) return 0;
    if (l->status == WQE_LINE_STATUS_DISABLED) return 0;
    if (l->health_flags & WQE_LINE_HF_MANUAL_DOWN) return 0;
    return 1;
}

int WqeLineCanAccept(const WQE_LINE_STATE *line, uint32_t bytes) {
    (VOID)bytes;
    if (!line) return 0;
    if (!line_usable(line)) return 0;

    uint32_t util = wqe_line_total_util_pct(line);
    if (util >= line->util_congested_pct) return 0;
    return 1;
}

/*
 * Least loaded: pick line with lowest utilization
 */
uint32_t WqeLineSelectLeastLoaded(WQE_LINE_MGR *mgr,
                                    const WQE_LINE_REQ *req)
{
    (VOID)req;
    uint32_t best = UINT32_MAX;
    uint32_t best_util = 1000;

    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WQE_LINE_STATE *l = &mgr->lines[i];
        if (!line_usable(l)) continue;
        uint32_t util = wqe_line_total_util_pct(l);
        /* Weight by cost/weight */
        uint32_t eff = util * 100 / (l->weight ? l->weight : 1);
        if (eff < best_util) {
            best_util = eff;
            best = l->id;
        }
    }
    return best;
}

/*
 * Weighted: pick using weights and utilization
 */
uint32_t WqeLineSelectWeighted(WQE_LINE_MGR *mgr,
                                 const WQE_LINE_REQ *req)
{
    (VOID)req;
    uint32_t total_weight = 0;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (line_usable(&mgr->lines[i])) {
            total_weight += mgr->lines[i].weight;
        }
    }
    if (total_weight == 0) return UINT32_MAX;

    /* Weighted selection using deterministic hash of flow if avail */
    uint32_t pick;
    if (req && req->flow_hash) {
        pick = (req->flow_hash ^ mgr->cfg.hash_seed) % total_weight;
    } else {
        pick = mgr->rr_offset % total_weight;
        mgr->rr_offset++;
    }

    uint32_t acc = 0;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WQE_LINE_STATE *l = &mgr->lines[i];
        if (!line_usable(l)) continue;
        acc += l->weight;
        if (pick < acc) return l->id;
    }
    return UINT32_MAX;
}

/*
 * Hash-based: deterministic per flow
 */
uint32_t WqeLineSelectHash(WQE_LINE_MGR *mgr,
                             const WQE_LINE_REQ *req)
{
    if (!req) return UINT32_MAX;

    /* Count usable lines */
    uint32_t ids[WQE_MAX_LINES];
    uint32_t n = 0;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (line_usable(&mgr->lines[i])) {
            ids[n++] = mgr->lines[i].id;
        }
    }
    if (n == 0) return UINT32_MAX;

    uint32_t h = wqe_line_hash_flow(req->flow_hash, n,
                                      mgr->cfg.hash_seed);
    return ids[h];
}

/*
 * Sticky: honor flow affinity if present
 */
uint32_t WqeLineSelectSticky(WQE_LINE_MGR *mgr,
                               const WQE_LINE_REQ *req)
{
    if (!req) return UINT32_MAX;

    WQE_TIME_MS now = req->now_ms ? req->now_ms : wqe_now_ms();
    AFFINITY_ENTRY *e = affinity_lookup(mgr, req->flow_hash, now);
    if (e) {
        /* Verify line still usable */
        WQE_LINE_STATE *l = WqeLineGet(mgr, e->line_id);
        if (l && line_usable(l)) {
            return e->line_id;
        }
        /* Line went down — clear affinity */
        e->in_use = 0;
    }
    return UINT32_MAX;
}

/*
 * Lowest RTT
 */
uint32_t WqeLineSelectLowestRtt(WQE_LINE_MGR *mgr,
                                  const WQE_LINE_REQ *req)
{
    (VOID)req;
    uint32_t best = UINT32_MAX;
    uint32_t best_rtt = UINT32_MAX;

    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WQE_LINE_STATE *l = &mgr->lines[i];
        if (!line_usable(l)) continue;
        if (!wqe_line_has_rtt(l)) continue;

        uint32_t rtt = l->rtt_ms ? l->rtt_ms : l->rtt_min_ms;
        if (rtt == 0) rtt = 1000;

        /* Penalize congested lines */
        if (wqe_line_is_congested(l)) rtt += rtt / 2;

        if (rtt < best_rtt) {
            best_rtt = rtt;
            best = l->id;
        }
    }
    if (best == UINT32_MAX) {
        /* Fallback to least loaded */
        return WqeLineSelectLeastLoaded(mgr, req);
    }
    return best;
}

/*
 * Round robin
 */
uint32_t WqeLineSelectRoundRobin(WQE_LINE_MGR *mgr,
                                   const WQE_LINE_REQ *req)
{
    (VOID)req;
    if (mgr->line_count == 0) return UINT32_MAX;

    /* Collect usable line IDs */
    uint32_t ids[WQE_MAX_LINES];
    uint32_t n = 0;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (line_usable(&mgr->lines[i])) {
            ids[n++] = mgr->lines[i].id;
        }
    }
    if (n == 0) return UINT32_MAX;

    uint32_t pick = ids[mgr->rr_offset % n];
    mgr->rr_offset++;
    return pick;
}

/*
 * Priority: primary first, then backup
 */
uint32_t WqeLineSelectPriority(WQE_LINE_MGR *mgr,
                                 const WQE_LINE_REQ *req)
{
    (VOID)req;
    uint32_t primary = UINT32_MAX;
    uint32_t backup = UINT32_MAX;

    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WQE_LINE_STATE *l = &mgr->lines[i];
        if (!line_usable(l)) continue;

        if (l->role == WQE_LINE_ROLE_PRIMARY && primary == UINT32_MAX) {
            primary = l->id;
        } else if (l->role == WQE_LINE_ROLE_BACKUP && backup == UINT32_MAX) {
            backup = l->id;
        }
    }

    if (primary != UINT32_MAX) return primary;
    if (backup != UINT32_MAX) return backup;

    /* Any usable */
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        if (line_usable(&mgr->lines[i])) return mgr->lines[i].id;
    }
    return UINT32_MAX;
}

/*
 * Adaptive: combines RTT, loss, load with weights
 */
uint32_t WqeLineSelectAdaptive(WQE_LINE_MGR *mgr,
                                 const WQE_LINE_REQ *req)
{
    (VOID)req;
    uint32_t best = UINT32_MAX;
    double best_score = 1e30;

    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WQE_LINE_STATE *l = &mgr->lines[i];
        if (!line_usable(l)) continue;

        /* Score = w1×RTT + w2×loss + w3×util + w4×cost */
        double rtt_score = l->rtt_ms ? (double)l->rtt_ms : 100.0;
        double loss_score = (double)l->loss_ppm / 1000.0;   /* % */
        double util_score = (double)wqe_line_total_util_pct(l);
        double cost_score = (double)l->cost;

        double score = rtt_score * 0.4
                     + loss_score * 5.0
                     + util_score * 0.5
                     + cost_score * 2.0;

        if (score < best_score) {
            best_score = score;
            best = l->id;
        }
    }
    return best;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Main selection
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeLineSelect(WQE_LINE_MGR *mgr, const WQE_LINE_REQ *req,
                           WQE_LINE_DECISION *out)
{
    if (!mgr || !req || !out) return WQE_ERR_PARAM;

    WQE_TIME_MS now = req->now_ms ? req->now_ms : wqe_now_ms();

    wqe_srw_excl(&mgr->lock);

    memset(out, 0, sizeof(*out));
    out->line_id = UINT32_MAX;
    out->fallback_line_id = UINT32_MAX;
    out->policy_used = (uint32_t)mgr->cfg.selector;

    mgr->total_selections++;

    uint32_t selected = UINT32_MAX;
    uint32_t fallback = UINT32_MAX;

    /* ─── 1. Explicit prefer/fallback from request ─── */
    if (req->prefer_name && req->prefer_name[0]) {
        WQE_LINE_STATE *p = NULL;
        for (uint32_t i = 0; i < mgr->line_count; i++) {
            if (WqeStrCaseCmp(mgr->lines[i].name,
                                req->prefer_name) == 0) {
                p = &mgr->lines[i];
                break;
            }
        }
        if (p && line_usable(p)) {
            selected = p->id;
            out->flags |= WQE_LINE_SF_FORCED;
        }
    }

    if (req->fallback_name && req->fallback_name[0]) {
        for (uint32_t i = 0; i < mgr->line_count; i++) {
            if (WqeStrCaseCmp(mgr->lines[i].name,
                                req->fallback_name) == 0) {
                if (line_usable(&mgr->lines[i])) {
                    fallback = mgr->lines[i].id;
                }
                break;
            }
        }
    }

    /* ─── 2. Class preference ─── */
    if (selected == UINT32_MAX && req->class_id < WQE_MAX_CLASSES) {
        int32_t pref = mgr->class_prefer[req->class_id];
        int32_t fb = mgr->class_fallback[req->class_id];

        if (pref >= 0) {
            WQE_LINE_STATE *p = WqeLineGet(mgr, (uint32_t)pref);
            if (p && line_usable(p)) {
                selected = p->id;
                out->flags |= WQE_LINE_SF_POLICY;
            }
        }
        if (selected == UINT32_MAX && fb >= 0) {
            WQE_LINE_STATE *f = WqeLineGet(mgr, (uint32_t)fb);
            if (f && line_usable(f)) {
                selected = f->id;
                out->flags |= WQE_LINE_SF_FALLBACK;
            }
        }
    }

    /* ─── 3. Sticky (flow affinity) ─── */
    if (selected == UINT32_MAX && req->sticky) {
        AFFINITY_ENTRY *e = affinity_lookup(mgr, req->flow_hash, now);
        if (e) {
            WQE_LINE_STATE *l = WqeLineGet(mgr, e->line_id);
            if (l && line_usable(l)) {
                selected = e->line_id;
                out->flags |= WQE_LINE_SF_STICKY;
            }
        }
    }

    /* ─── 4. Policy-based selection ─── */
    if (selected == UINT32_MAX) {
        switch (mgr->cfg.selector) {
        case WQE_SELECT_LEAST_LOAD:
            selected = WqeLineSelectLeastLoaded(mgr, req);
            break;
        case WQE_SELECT_WEIGHTED:
            selected = WqeLineSelectWeighted(mgr, req);
            break;
        case WQE_SELECT_HASH:
            selected = WqeLineSelectHash(mgr, req);
            break;
        case WQE_SELECT_STICKY:
            selected = WqeLineSelectSticky(mgr, req);
            if (selected == UINT32_MAX) {
                selected = WqeLineSelectLeastLoaded(mgr, req);
            }
            break;
        case WQE_SELECT_LOWEST_RTT:
            selected = WqeLineSelectLowestRtt(mgr, req);
            break;
        case WQE_SELECT_ROUND_ROBIN:
            selected = WqeLineSelectRoundRobin(mgr, req);
            break;
        case WQE_SELECT_MAX:
            selected = WqeLineSelectAdaptive(mgr, req);
            break;
        default:
            selected = WqeLineSelectAdaptive(mgr, req);
            break;
        }
        if (selected != UINT32_MAX) {
            out->flags |= WQE_LINE_SF_POLICY;
        }
    }

    /* ─── 5. No line available ─── */
    if (selected == UINT32_MAX) {
        mgr->total_no_line++;
        out->status = WQE_LINE_RC_NO_LINE;
        WqeStrCopy(out->reason, sizeof(out->reason),
                    "no_usable_line");
        wqe_srw_unexcl(&mgr->lock);
        return WQE_LINE_RC_NO_LINE;
    }

    /* ─── 6. Record selection & stickiness ─── */
    WQE_LINE_STATE *chosen = WqeLineGet(mgr, selected);
    if (chosen) {
        chosen->selected_count++;
        chosen->last_activity_ms = now;

        if (out->flags & WQE_LINE_SF_STICKY) chosen->selected_sticky++;
    }

    if (req->sticky && req->flow_hash && chosen) {
        uint32_t aff_ms = req->affinity_ms
                        ? req->affinity_ms
                        : mgr->cfg.sticky_ms;
        affinity_store(mgr, req->flow_hash, selected, now, aff_ms);
    }

    /* ─── 7. Fill result ─── */
    out->line_id = selected;
    out->fallback_line_id = (fallback != UINT32_MAX)
                          ? fallback : UINT32_MAX;
    out->status = WQE_LINE_RC_OK;
    out->candidate_count = mgr->line_count;

    /* Reason */
    if (out->flags & WQE_LINE_SF_FORCED) {
        _snprintf_s(out->reason, sizeof(out->reason), _TRUNCATE,
                     "forced:%s", req->prefer_name);
    } else if (out->flags & WQE_LINE_SF_STICKY) {
        WqeStrCopy(out->reason, sizeof(out->reason), "sticky");
    } else if (out->flags & WQE_LINE_SF_FALLBACK) {
        WqeStrCopy(out->reason, sizeof(out->reason), "class_fallback");
    } else {
        _snprintf_s(out->reason, sizeof(out->reason), _TRUNCATE,
                     "policy:%d", (int)mgr->cfg.selector);
    }

    wqe_srw_unexcl(&mgr->lock);
    return WQE_LINE_RC_OK;
}

WQE_STATUS WqeLineForce(WQE_LINE_MGR *mgr, uint32_t line_id,
                          WQE_LINE_DECISION *out)
{
    if (!mgr || !out) return WQE_ERR_PARAM;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (!l) {
        wqe_srw_unexcl(&mgr->lock);
        return WQE_ERR_NOTFOUND;
    }

    memset(out, 0, sizeof(*out));
    out->line_id = line_id;
    out->fallback_line_id = UINT32_MAX;
    out->status = WQE_LINE_RC_OK;
    out->flags = WQE_LINE_SF_FORCED;
    WqeStrCopy(out->reason, sizeof(out->reason), "forced");

    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

uint32_t WqeLinePreferredForClass(WQE_LINE_MGR *mgr, WQE_CLASS cls) {
    if (!mgr || (uint32_t)cls >= WQE_MAX_CLASSES) return UINT32_MAX;
    int32_t pref = mgr->class_prefer[cls];
    if (pref < 0) return UINT32_MAX;
    return (uint32_t)pref;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Per-packet observation
 * ═══════════════════════════════════════════════════════════════════════ */

static void line_rate_rollover(WQE_LINE_STATE *l, WQE_TIME_MS now_ms) {
    if (now_ms - l->rate_window_start_ms < 1000) return;

    uint32_t elapsed = (uint32_t)(now_ms - l->rate_window_start_ms);
    if (elapsed == 0) elapsed = 1;

    l->pps_in  = (uint32_t)((l->pkts_in_window * 1000ULL) / elapsed);
    l->pps_out = (uint32_t)((l->pkts_out_window * 1000ULL) / elapsed);
    l->bps_in  = (uint32_t)((l->bytes_in_window * 8000ULL) / elapsed);
    l->bps_out = (uint32_t)((l->bytes_out_window * 8000ULL) / elapsed);

    if (l->bps_in > l->bps_in_peak) l->bps_in_peak = l->bps_in;
    if (l->bps_out > l->bps_out_peak) l->bps_out_peak = l->bps_out;

    /* Update utilization */
    uint32_t up_kbps = l->up_kbps;
    uint32_t down_kbps = l->down_kbps;
    l->util_in_pct = down_kbps
                   ? (uint8_t)((l->bps_in / 1000ULL * 100ULL)
                               / down_kbps)
                   : 0;
    if (l->util_in_pct > 100) l->util_in_pct = 100;
    l->util_out_pct = up_kbps
                    ? (uint8_t)((l->bps_out / 1000ULL * 100ULL)
                                / up_kbps)
                    : 0;
    if (l->util_out_pct > 100) l->util_out_pct = 100;

    l->rate_window_start_ms = now_ms;
    l->pkts_in_window = 0;
    l->pkts_out_window = 0;
    l->bytes_in_window = 0;
    l->bytes_out_window = 0;
}

VOID WqeLineOnIngress(WQE_LINE_MGR *mgr, uint32_t line_id,
                        uint32_t bytes, WQE_TIME_MS now_ms)
{
    if (!mgr) return;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        l->bytes_in += bytes;
        l->pkts_in++;
        l->bytes_in_window += bytes;
        l->pkts_in_window++;
        l->last_activity_ms = now_ms;
        line_rate_rollover(l, now_ms);
    }
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnEgress(WQE_LINE_MGR *mgr, uint32_t line_id,
                       uint32_t bytes, WQE_TIME_MS now_ms)
{
    if (!mgr) return;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        l->bytes_out += bytes;
        l->pkts_out++;
        l->bytes_out_window += bytes;
        l->pkts_out_window++;
        l->last_activity_ms = now_ms;
        line_rate_rollover(l, now_ms);
    }
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnRtt(WQE_LINE_MGR *mgr, uint32_t line_id,
                    uint32_t rtt_ms, WQE_TIME_MS now_ms)
{
    if (!mgr || rtt_ms == 0) return;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        if (l->rtt_min_ms == 0 || rtt_ms < l->rtt_min_ms)
            l->rtt_min_ms = rtt_ms;
        if (rtt_ms > l->rtt_max_ms) l->rtt_max_ms = rtt_ms;

        if (l->rtt_ms == 0) l->rtt_ms = rtt_ms;
        else l->rtt_ms = (l->rtt_ms * 7 + rtt_ms) / 8;

        /* Variance */
        int32_t diff = (int32_t)rtt_ms - (int32_t)l->rtt_ms;
        if (diff < 0) diff = -diff;
        l->rtt_var_ms = (l->rtt_var_ms * 7 + (uint32_t)diff) / 8;

        l->rtt_samples++;
        l->last_rtt_sample_ms = now_ms;
        l->health_flags |= WQE_LINE_HF_HAS_RTT_SAMPLE;

        /* Threshold check */
        if (rtt_ms >= mgr->cfg.rtt_high_ms) {
            l->health_flags |= WQE_LINE_HF_HIGH_RTT;
        } else {
            l->health_flags &= ~WQE_LINE_HF_HIGH_RTT;
        }
    }
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnLoss(WQE_LINE_MGR *mgr, uint32_t line_id,
                     uint32_t loss_ppm, WQE_TIME_MS now_ms)
{
    if (!mgr) return;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        if (l->loss_samples == 0) l->loss_ppm = loss_ppm;
        else l->loss_ppm = (l->loss_ppm * 7 + loss_ppm) / 8;
        l->loss_samples++;
        l->last_activity_ms = now_ms;

        if (loss_ppm >= mgr->cfg.loss_high_ppm) {
            l->health_flags |= WQE_LINE_HF_HIGH_LOSS;
        } else {
            l->health_flags &= ~WQE_LINE_HF_HIGH_LOSS;
        }
    }
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnRetrans(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) l->retrans_count++;
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnTimeout(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) l->timeouts++;
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnFlowAdd(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        l->flows_active++;
        l->flows_total++;
        if (l->flows_active > l->flows_peak) {
            l->flows_peak = l->flows_active;
        }
    }
    wqe_srw_unexcl(&mgr->lock);
}

VOID WqeLineOnFlowRemove(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr) return;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l && l->flows_active > 0) l->flows_active--;
    wqe_srw_unexcl(&mgr->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Reevaluate / status transitions
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeLineReevaluate(WQE_LINE_MGR *mgr, WQE_LINE_STATE *l,
                         WQE_TIME_MS now_ms)
{
    if (!mgr || !l) return;
    if (!l->enabled) {
        l->status = WQE_LINE_STATUS_DISABLED;
        return;
    }
    if (l->health_flags & WQE_LINE_HF_MANUAL_DOWN) {
        l->status = WQE_LINE_STATUS_DOWN;
        return;
    }
    if (l->health_flags & WQE_LINE_HF_MANUAL_UP) {
        l->status = WQE_LINE_STATUS_UP;
        return;
    }

    uint8_t old_status = l->status;
    uint8_t new_status = WQE_LINE_STATUS_UP;

    /* Congestion check */
    uint32_t util = wqe_line_total_util_pct(l);
    if (util >= mgr->cfg.util_congested_pct) {
        l->health_flags |= WQE_LINE_HF_CONGESTED;
        new_status = WQE_LINE_STATUS_CONGESTED;
    } else {
        l->health_flags &= ~WQE_LINE_HF_CONGESTED;
    }

    /* Degraded check */
    if (l->health_flags & WQE_LINE_HF_HIGH_LOSS) {
        l->health_flags |= WQE_LINE_HF_DEGRADED;
        if (new_status == WQE_LINE_STATUS_UP)
            new_status = WQE_LINE_STATUS_DEGRADED;
    } else if (l->health_flags & WQE_LINE_HF_HIGH_RTT) {
        l->health_flags |= WQE_LINE_HF_DEGRADED;
        if (new_status == WQE_LINE_STATUS_UP)
            new_status = WQE_LINE_STATUS_DEGRADED;
    } else {
        l->health_flags &= ~WQE_LINE_HF_DEGRADED;
    }

    /* Down check (from repeated probe failures) */
    if (l->probe_consecutive_fails >= mgr->cfg.probe_fail_threshold) {
        new_status = WQE_LINE_STATUS_DOWN;
        l->health_flags &= ~WQE_LINE_HF_ONLINE;
    } else if (l->probe_consecutive_successes >=
                mgr->cfg.probe_success_threshold) {
        l->health_flags |= WQE_LINE_HF_ONLINE;
    }

    if (new_status != old_status) {
        l->status = new_status;
        l->last_status_change_ms = now_ms;

        if (old_status != WQE_LINE_STATUS_DOWN &&
            new_status == WQE_LINE_STATUS_DOWN) {
            mgr->line_down_events++;
        } else if (old_status == WQE_LINE_STATUS_DOWN &&
                    new_status != WQE_LINE_STATUS_DOWN) {
            mgr->line_up_events++;
        }
    }
}

uint32_t WqeLineTriggerFailover(WQE_LINE_MGR *mgr, uint32_t down_line_id,
                                  WQE_TIME_MS now_ms)
{
    if (!mgr) return 0;

    uint32_t reassigned = 0;

    wqe_srw_excl(&mgr->lock);

    /* Clear affinity entries for the down line */
    if (mgr->affinity) {
        for (uint32_t i = 0; i < LINE_FLOW_AFFINITY_SLOTS; i++) {
            if (mgr->affinity[i].in_use &&
                mgr->affinity[i].line_id == down_line_id) {
                mgr->affinity[i].in_use = 0;
                reassigned++;
            }
        }
    }

    mgr->failover_events++;
    mgr->last_failover_ms = now_ms;

    wqe_srw_unexcl(&mgr->lock);
    return reassigned;
}

uint32_t WqeLineTriggerRebalance(WQE_LINE_MGR *mgr, WQE_TIME_MS now_ms) {
    if (!mgr) return 0;

    wqe_srw_excl(&mgr->lock);
    mgr->rebalance_events++;
    mgr->last_rebalance_ms = now_ms;
    wqe_srw_unexcl(&mgr->lock);
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Probes
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeLineSetProbeFn(WQE_LINE_MGR *mgr, WQE_LINE_PROBE_FN fn,
                                void *user)
{
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    mgr->probe_fn = fn;
    mgr->probe_user = user;
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

VOID WqeLineOnProbeResult(WQE_LINE_MGR *mgr, uint32_t line_id,
                            int success, uint32_t rtt_ms,
                            WQE_TIME_MS now_ms)
{
    if (!mgr) return;

    wqe_srw_excl(&mgr->lock);

    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        l->last_probe_ms = now_ms;
        if (success) {
            l->probe_success_count++;
            l->probe_consecutive_successes++;
            l->probe_consecutive_fails = 0;
            l->last_probe_success_ms = now_ms;
            l->health_flags |= WQE_LINE_HF_ONLINE;
            l->health_flags &= ~WQE_LINE_HF_PROBE_FAILED;

            if (rtt_ms > 0) {
                /* Feed into RTT estimator */
                WqeLineOnRtt(mgr, line_id, rtt_ms, now_ms);
            }
        } else {
            l->probe_failure_count++;
            l->probe_consecutive_fails++;
            l->probe_consecutive_successes = 0;
            l->last_probe_failure_ms = now_ms;
            l->health_flags |= WQE_LINE_HF_PROBE_FAILED;
        }

        /* Immediate reevaluate */
        WqeLineReevaluate(mgr, l, now_ms);
    }

    wqe_srw_unexcl(&mgr->lock);
}

uint32_t WqeLineProbeTarget(WQE_LINE_MGR *mgr, uint32_t line_id) {
    if (!mgr || line_id >= WQE_MAX_LINES) return 0;
    return mgr->probe_target[line_id];
}

WQE_STATUS WqeLineSetProbeTarget(WQE_LINE_MGR *mgr, uint32_t line_id,
                                   uint32_t dst_ip)
{
    if (!mgr || line_id >= WQE_MAX_LINES) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    mgr->probe_target[line_id] = dst_ip;
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Tick
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeLineTick(WQE_LINE_MGR *mgr, WQE_TIME_MS now_ms) {
    if (!mgr) return;

    wqe_srw_excl(&mgr->lock);

    mgr->last_tick_ms = now_ms;

    /* ─── Expire flow affinity entries ─── */
    if (mgr->affinity) {
        for (uint32_t i = 0; i < LINE_FLOW_AFFINITY_SLOTS; i++) {
            if (mgr->affinity[i].in_use &&
                mgr->affinity[i].expires_at_ms <= now_ms) {
                mgr->affinity[i].in_use = 0;
            }
        }
    }

    /* ─── Rate rollover for all lines ─── */
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        line_rate_rollover(&mgr->lines[i], now_ms);
    }

    /* ─── Reevaluate lines ─── */
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WQE_LINE_STATE *l = &mgr->lines[i];
        uint8_t old_status = l->status;
        WqeLineReevaluate(mgr, l, now_ms);

        /* Trigger failover if line went down */
        if (old_status != WQE_LINE_STATUS_DOWN &&
            l->status == WQE_LINE_STATUS_DOWN) {
            /* Can't call WqeLineTriggerFailover while holding lock */
        }
    }

    /* ─── Send probes if enabled ─── */
    if ((mgr->cfg.flags & WQE_LINE_F_PROBE_ENABLED) && mgr->probe_fn) {
        if (now_ms - mgr->last_probe_ms >= mgr->cfg.probe_interval_ms) {
            mgr->last_probe_ms = now_ms;
            for (uint32_t i = 0; i < mgr->line_count; i++) {
                WQE_LINE_STATE *l = &mgr->lines[i];
                if (!l->enabled) continue;
                if (l->health_flags & WQE_LINE_HF_MANUAL_DOWN) continue;

                /* Call probe fn (outside lock later — for now, just mark) */
                if (mgr->probe_fn) {
                    mgr->probe_fn(l->id, l->ifindex,
                                   mgr->probe_target[l->id],
                                   mgr->probe_user);
                }
            }
        }
    }

    wqe_srw_unexcl(&mgr->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Per-class preference
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeLineSetClassPreference(WQE_LINE_MGR *mgr, WQE_CLASS cls,
                                       uint32_t prefer_id,
                                       uint32_t fallback_id)
{
    if (!mgr || (uint32_t)cls >= WQE_MAX_CLASSES) return WQE_ERR_PARAM;

    wqe_srw_excl(&mgr->lock);
    mgr->class_prefer[cls] = (prefer_id == UINT32_MAX)
                            ? -1 : (int32_t)prefer_id;
    mgr->class_fallback[cls] = (fallback_id == UINT32_MAX)
                              ? -1 : (int32_t)fallback_id;
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineGetClassPreference(WQE_LINE_MGR *mgr, WQE_CLASS cls,
                                       uint32_t *prefer_id,
                                       uint32_t *fallback_id)
{
    if (!mgr || (uint32_t)cls >= WQE_MAX_CLASSES) return WQE_ERR_PARAM;

    wqe_srw_shared(&mgr->lock);
    if (prefer_id) {
        *prefer_id = mgr->class_prefer[cls] < 0
                   ? UINT32_MAX : (uint32_t)mgr->class_prefer[cls];
    }
    if (fallback_id) {
        *fallback_id = mgr->class_fallback[cls] < 0
                     ? UINT32_MAX : (uint32_t)mgr->class_fallback[cls];
    }
    wqe_srw_unshared(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineLoadClassPreferences(WQE_LINE_MGR *mgr,
                                          const char *ini_path,
                                          const char *section)
{
    if (!mgr || !ini_path || !section) return WQE_ERR_PARAM;
    if (GetFileAttributesA(ini_path) == INVALID_FILE_ATTRIBUTES) {
        return WQE_ERR_NOTFOUND;
    }

    static const char *class_names[WQE_CLASS_MAX] = {
        "unknown", "game", "voip", "stream", "update",
        "browsing", "bulk", "dns", "interactive", "scavenger",
        "control", "background", "mail", "p2p", "malware", "custom"
    };

    for (uint32_t i = 0; i < WQE_CLASS_MAX; i++) {
        char key[64];
        char buf[64];

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "%s_prefer", class_names[i]);
        buf[0] = 0;
        GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), ini_path);
        WqeStrTrim(buf);

        uint32_t pref = UINT32_MAX;
        uint32_t fb = UINT32_MAX;

        if (buf[0]) {
            WQE_LINE_STATE *l = WqeLineFindByName(mgr, buf);
            if (l) pref = l->id;
        }

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "%s_fallback", class_names[i]);
        buf[0] = 0;
        GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), ini_path);
        WqeStrTrim(buf);

        if (buf[0]) {
            WQE_LINE_STATE *l = WqeLineFindByName(mgr, buf);
            if (l) fb = l->id;
        }

        if (pref != UINT32_MAX || fb != UINT32_MAX) {
            WqeLineSetClassPreference(mgr, (WQE_CLASS)i, pref, fb);
        }
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeLineGetStats(WQE_LINE_MGR *mgr, WQE_LINE_STATS *out) {
    if (!mgr || !out) return;
    memset(out, 0, sizeof(*out));

    wqe_srw_shared(&mgr->lock);

    out->lines_total = mgr->line_count;
    for (uint32_t i = 0; i < mgr->line_count; i++) {
        const WQE_LINE_STATE *l = &mgr->lines[i];
        switch (l->status) {
        case WQE_LINE_STATUS_UP:        out->lines_up++; break;
        case WQE_LINE_STATUS_DEGRADED:  out->lines_degraded++; break;
        case WQE_LINE_STATUS_CONGESTED: out->lines_congested++; break;
        case WQE_LINE_STATUS_DOWN:      out->lines_down++; break;
        case WQE_LINE_STATUS_DISABLED:  out->lines_disabled++; break;
        default: break;
        }
        out->total_bps_in += l->bps_in;
        out->total_bps_out += l->bps_out;
        out->total_pps_in += l->pps_in;
        out->total_pps_out += l->pps_out;
    }

    out->total_selections = mgr->total_selections;
    out->total_failovers = mgr->total_failovers;
    out->total_rebalances = mgr->total_rebalances;
    out->total_sticky_hits = mgr->total_sticky_hits;
    out->total_no_line = mgr->total_no_line;

    out->failover_events = mgr->failover_events;
    out->rebalance_events = mgr->rebalance_events;
    out->line_up_events = mgr->line_up_events;
    out->line_down_events = mgr->line_down_events;

    out->last_failover_ms = mgr->last_failover_ms;
    out->last_rebalance_ms = mgr->last_rebalance_ms;
    out->last_probe_ms = mgr->last_probe_ms;

    wqe_srw_unshared(&mgr->lock);
}

VOID WqeLineResetStats(WQE_LINE_MGR *mgr) {
    if (!mgr) return;
    wqe_srw_excl(&mgr->lock);
    mgr->total_selections = 0;
    mgr->total_failovers = 0;
    mgr->total_rebalances = 0;
    mgr->total_sticky_hits = 0;
    mgr->total_no_line = 0;
    mgr->failover_events = 0;
    mgr->rebalance_events = 0;
    mgr->line_up_events = 0;
    mgr->line_down_events = 0;
    wqe_srw_unexcl(&mgr->lock);
}

uint32_t WqeLineSnapshot(WQE_LINE_MGR *mgr, WQE_LINE_SNAPSHOT *out,
                           uint32_t max)
{
    if (!mgr || !out || max == 0) return 0;

    wqe_srw_shared(&mgr->lock);
    uint32_t n = 0;
    for (uint32_t i = 0; i < mgr->line_count && n < max; i++) {
        const WQE_LINE_STATE *l = &mgr->lines[i];
        out[n].id = l->id;
        WqeStrCopy(out[n].name, sizeof(out[n].name), l->name);
        out[n].role = (uint8_t)l->role;
        out[n].status = l->status;
        out[n].flags = l->health_flags;
        out[n].rtt_ms = l->rtt_ms;
        out[n].loss_ppm = l->loss_ppm;
        out[n].util_in_pct = l->util_in_pct;
        out[n].util_out_pct = l->util_out_pct;
        out[n].bps_in = l->bps_in;
        out[n].bps_out = l->bps_out;
        out[n].pps_in = l->pps_in;
        out[n].pps_out = l->pps_out;
        out[n].flows_active = l->flows_active;
        out[n].weight_effective = l->weight_effective;
        out[n].bytes_in = l->bytes_in;
        out[n].bytes_out = l->bytes_out;
        out[n].last_status_change_ms = l->last_status_change_ms;
        out[n].last_activity_ms = l->last_activity_ms;
        n++;
    }
    wqe_srw_unshared(&mgr->lock);
    return n;
}

VOID WqeLineGetGlobalStats(WQE_LINE_GLOBAL_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    if (!g_line_reg.initialized) return;

    EnterCriticalSection(&g_line_reg.lock);
    struct WQE_LINE_MGR_S *mgr = g_line_reg.head;
    while (mgr) {
        out->mgrs_live++;
        out->lines_live += mgr->line_count;
        out->total_selections += mgr->total_selections;
        out->total_failovers += mgr->total_failovers;
        out->total_rebalances += mgr->total_rebalances;
        out->total_no_line += mgr->total_no_line;
        mgr = mgr->reg_next;
    }
    LeaveCriticalSection(&g_line_reg.lock);
}

VOID WqeLineResetGlobalStats(VOID) {
    if (!g_line_reg.initialized) return;

    EnterCriticalSection(&g_line_reg.lock);
    struct WQE_LINE_MGR_S *mgr = g_line_reg.head;
    while (mgr) {
        mgr->total_selections = 0;
        mgr->total_failovers = 0;
        mgr->total_rebalances = 0;
        mgr->total_no_line = 0;
        mgr = mgr->reg_next;
    }
    LeaveCriticalSection(&g_line_reg.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Runtime config
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeLineSetCfg(WQE_LINE_MGR *mgr, const WQE_LINE_CFG *cfg) {
    if (!mgr || !cfg) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    mgr->cfg = *cfg;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        mgr->class_prefer[i] = cfg->class_prefer[i];
        mgr->class_fallback[i] = cfg->class_fallback[i];
    }
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineGetCfg(WQE_LINE_MGR *mgr, WQE_LINE_CFG *out) {
    if (!mgr || !out) return WQE_ERR_PARAM;
    *out = mgr->cfg;
    return WQE_OK;
}

WQE_STATUS WqeLineSetSelector(WQE_LINE_MGR *mgr, WQE_SELECTOR selector) {
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    mgr->cfg.selector = selector;
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineSetStickyMs(WQE_LINE_MGR *mgr, uint32_t ms) {
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    mgr->cfg.sticky_ms = ms;
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineSetFlags(WQE_LINE_MGR *mgr, uint32_t flags) {
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    mgr->cfg.flags = flags;
    wqe_srw_unexcl(&mgr->lock);
    return WQE_OK;
}

WQE_STATUS WqeLineUpdate(WQE_LINE_MGR *mgr, uint32_t line_id,
                           const WQE_LINE *new_def)
{
    if (!mgr || !new_def) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        if (new_def->name[0]) {
            WqeStrCopy(l->name, sizeof(l->name), new_def->name);
        }
        l->up_kbps = new_def->up_kbps;
        l->down_kbps = new_def->down_kbps;
        l->rtt_ms = new_def->rtt_ms;
        l->cost = new_def->cost;
        l->weight = new_def->weight ? new_def->weight : 100;
        l->role = new_def->role;
    }
    wqe_srw_unexcl(&mgr->lock);
    return l ? WQE_OK : WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeLineSetWeight(WQE_LINE_MGR *mgr, uint32_t line_id,
                              uint32_t weight)
{
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        l->weight = weight ? weight : 1;
        l->weight_effective = l->weight;
    }
    wqe_srw_unexcl(&mgr->lock);
    return l ? WQE_OK : WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeLineSetRates(WQE_LINE_MGR *mgr, uint32_t line_id,
                             uint32_t up_kbps, uint32_t down_kbps)
{
    if (!mgr) return WQE_ERR_PARAM;
    wqe_srw_excl(&mgr->lock);
    WQE_LINE_STATE *l = WqeLineGet(mgr, line_id);
    if (l) {
        l->up_kbps = up_kbps;
        l->down_kbps = down_kbps;
    }
    wqe_srw_unexcl(&mgr->lock);
    return l ? WQE_OK : WQE_ERR_NOTFOUND;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Debug / JSON
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeLineDumpState(WQE_LINE_MGR *mgr, WQE_LOG_LEVEL level) {
    if (!mgr) return;

    WqeLog(level, "Line manager state:");
    WqeLog(level, "  lines=%u selector=%d", mgr->line_count,
            (int)mgr->cfg.selector);
    WqeLog(level, "  selections=%llu failovers=%llu rebalances=%llu "
            "no_line=%llu sticky_hits=%llu",
            (unsigned long long)mgr->total_selections,
            (unsigned long long)mgr->total_failovers,
            (unsigned long long)mgr->total_rebalances,
            (unsigned long long)mgr->total_no_line,
            (unsigned long long)mgr->total_sticky_hits);

    for (uint32_t i = 0; i < mgr->line_count; i++) {
        WqeLineDumpLine(&mgr->lines[i], level);
    }
}

VOID WqeLineDumpLine(const WQE_LINE_STATE *l, WQE_LOG_LEVEL level) {
    if (!l) return;

    WqeLog(level,
            "  Line[%u] '%s' status=%s role=%u "
            "rtt=%ums loss=%uppm util=%u%%/%u%% "
            "bps=%u/%u flows=%u weight=%u",
            l->id, l->name,
            wqe_line_status_name(l->status),
            (unsigned)l->role,
            l->rtt_ms, l->loss_ppm,
            l->util_in_pct, l->util_out_pct,
            l->bps_in, l->bps_out,
            l->flows_active, l->weight);
}

VOID WqeLineDumpDecision(const WQE_LINE_DECISION *d, WQE_LOG_LEVEL level) {
    if (!d) return;
    WqeLog(level, "Decision: line_id=%u fallback=%u status=%u flags=0x%X "
            "policy=%u reason='%s'",
            d->line_id, d->fallback_line_id, d->status, d->flags,
            d->policy_used, d->reason);
}

WQE_STATUS WqeLineStatsToJson(WQE_LINE_MGR *mgr, char *buf,
                                uint32_t buf_sz)
{
    if (!mgr || !buf) return WQE_ERR_PARAM;

    WQE_LINE_STATS s;
    WqeLineGetStats(mgr, &s);

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"lines_total\":%u,\"lines_up\":%u,\"lines_degraded\":%u,"
        "\"lines_congested\":%u,\"lines_down\":%u,\"lines_disabled\":%u,"
        "\"total_selections\":%llu,\"total_failovers\":%llu,"
        "\"total_rebalances\":%llu,\"total_sticky_hits\":%llu,"
        "\"total_no_line\":%llu,"
        "\"failover_events\":%llu,\"rebalance_events\":%llu,"
        "\"line_up_events\":%llu,\"line_down_events\":%llu,"
        "\"total_bps_in\":%llu,\"total_bps_out\":%llu,"
        "\"total_pps_in\":%llu,\"total_pps_out\":%llu}",
        s.lines_total, s.lines_up, s.lines_degraded,
        s.lines_congested, s.lines_down, s.lines_disabled,
        (unsigned long long)s.total_selections,
        (unsigned long long)s.total_failovers,
        (unsigned long long)s.total_rebalances,
        (unsigned long long)s.total_sticky_hits,
        (unsigned long long)s.total_no_line,
        (unsigned long long)s.failover_events,
        (unsigned long long)s.rebalance_events,
        (unsigned long long)s.line_up_events,
        (unsigned long long)s.line_down_events,
        (unsigned long long)s.total_bps_in,
        (unsigned long long)s.total_bps_out,
        (unsigned long long)s.total_pps_in,
        (unsigned long long)s.total_pps_out);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeLineStateToJson(const WQE_LINE_STATE *l, char *buf,
                                uint32_t buf_sz)
{
    if (!l || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"id\":%u,\"name\":\"%s\",\"status\":\"%s\",\"role\":%u,"
        "\"rtt_ms\":%u,\"rtt_min_ms\":%u,\"rtt_max_ms\":%u,"
        "\"loss_ppm\":%u,\"util_in_pct\":%u,\"util_out_pct\":%u,"
        "\"bps_in\":%u,\"bps_out\":%u,\"pps_in\":%u,\"pps_out\":%u,"
        "\"bytes_in\":%llu,\"bytes_out\":%llu,"
        "\"flows_active\":%u,\"weight\":%u,\"flags\":%u}",
        l->id, l->name, wqe_line_status_name(l->status),
        (unsigned)l->role,
        l->rtt_ms, l->rtt_min_ms, l->rtt_max_ms,
        l->loss_ppm, l->util_in_pct, l->util_out_pct,
        l->bps_in, l->bps_out, l->pps_in, l->pps_out,
        (unsigned long long)l->bytes_in,
        (unsigned long long)l->bytes_out,
        l->flows_active, l->weight, l->health_flags);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeLineDecisionToJson(const WQE_LINE_DECISION *d, char *buf,
                                   uint32_t buf_sz)
{
    if (!d || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"line_id\":%u,\"fallback_line_id\":%u,"
        "\"status\":%u,\"flags\":%u,\"policy\":%u,"
        "\"candidate_count\":%u,\"reason\":\"%s\"}",
        d->line_id, d->fallback_line_id,
        d->status, d->flags, d->policy_used,
        d->candidate_count, d->reason);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeLineExplain(WQE_LINE_MGR *mgr, const WQE_LINE_REQ *req,
                            char *buf, uint32_t buf_sz)
{
    if (!mgr || !req || !buf) return WQE_ERR_PARAM;

    WQE_LINE_DECISION dec;
    WqeLineSelect(mgr, req, &dec);

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Line selection: line_id=%u (fallback=%u)\n"
        "Reason: %s\nPolicy: %d\n",
        dec.line_id, dec.fallback_line_id, dec.reason,
        (int)dec.policy_used);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\nCandidates:\n");
    if (n > 0) pos += (uint32_t)n;

    for (uint32_t i = 0; i < mgr->line_count && pos + 128 < buf_sz; i++) {
        const WQE_LINE_STATE *l = &mgr->lines[i];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "  [%u] %-12s status=%-10s rtt=%ums loss=%uppm util=%u%%\n",
            l->id, l->name, wqe_line_status_name(l->status),
            l->rtt_ms, l->loss_ppm, wqe_line_total_util_pct(l));
        if (n < 0) break;
        pos += (uint32_t)n;
    }
    return WQE_OK;
}