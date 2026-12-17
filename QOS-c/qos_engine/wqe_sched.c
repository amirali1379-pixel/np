/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_sched.c
 *
 *  QoS Engine — Scheduler implementation.
 *
 *  STANDALONE: وابسته به wqe_sched.h, wqe_config.h,
 *              wqe_util.h, wqe_types.h.
 *
 *  معماری:
 *      - ۸ priority tier (0 = بالاترین)
 *      - داخل هر tier: DRR با وزن
 *      - Fast lane: بسته‌های کوچک بازی → level 0
 *      - Deadline: promote بسته‌های نزدیک deadline
 *      - AQM binding: هر level یک AQM queue
 *      - Multi-line: زیر-صف per line (اختیاری)
 *      - Batch dequeue برای performance
 *
 *  الگوریتم dequeue:
 *      1. Promote deadline-due items
 *      2. Fast lane check (اگه queue داره و PPS بالاست)
 *      3. Strict priority level selection با DRR deficit
 *      4. داخل level: FIFO (یا AQM اگه bind شده)
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_sched.h"
#include "wqe_config.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal data structures
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Each scheduled item is wrapped in a node so we can build intrusive
 * linked lists (FIFO per level, fast-lane list, deadline list).
 */
typedef struct SCHED_NODE_S {
    WQE_SCHED_ITEM   item;
    struct SCHED_NODE_S *next;
    struct SCHED_NODE_S *prev;   /* for O(1) removal from deadline list */
} SCHED_NODE;

/*
 * Node pool — preallocated to avoid per-packet alloc in hot path.
 * We use a simple free-list.
 */
typedef struct NODE_POOL_S {
    SCHED_NODE      *nodes;
    uint32_t         capacity;
    uint32_t         used;
    SCHED_NODE      *free_list;
    WQE_SRW_LOCK  lock;  /* was SRWLOCK — aligned with wqe_srw_* helpers */
} NODE_POOL;

/* ─── Per-level state ─── */
typedef struct SCHED_LEVEL_RT_S {
    /* FIFO head/tail */
    SCHED_NODE      *head;
    SCHED_NODE      *tail;
    uint32_t         len_pkts;
    uint64_t         len_bytes;

    /* DRR */
    uint32_t         deficit;
    uint32_t         quantum;
    uint32_t         weight;

    /* Config */
    uint32_t         max_pkts;
    uint64_t         max_bytes;
    int              strict;
    WQE_AQM_KIND     aqm_kind;

    /* Counters */
    uint64_t         enqueued;
    uint64_t         dequeued;
    uint64_t         dropped;
    uint64_t         served_bytes;
} SCHED_LEVEL_RT;

/* ─── Per-line sub-queue ─── */
typedef struct SCHED_LINE_S {
    uint32_t         line_id;
    uint32_t         weight;
    SCHED_NODE      *head[WQE_SCHED_MAX_LEVELS];
    SCHED_NODE      *tail[WQE_SCHED_MAX_LEVELS];
    uint32_t         len[WQE_SCHED_MAX_LEVELS];
    uint32_t         active;
    int              enabled;
} SCHED_LINE;

/* ─── Main scheduler ─── */
struct WQE_SCHED_S {
    WQE_SCHED_CFG_EX cfg;
    uint32_t         capacity_pkts;
    uint64_t         capacity_bytes;
    uint32_t         flags;

    /* Per-level */
    SCHED_LEVEL_RT   level[WQE_SCHED_MAX_LEVELS];

    /* Fast lane (uses level 0 sub-queue) */
    SCHED_NODE      *fastlane_head;
    SCHED_NODE      *fastlane_tail;
    uint32_t         fastlane_len;
    uint32_t         fastlane_pps_window;
    uint32_t         fastlane_pps;
    WQE_TIME_MS      fastlane_window_start_ms;
    uint32_t         fastlane_peak;

    /* Deadline promotion list */
    SCHED_NODE      *deadline_head;   /* ordered by deadline_ms ascending */
    uint32_t         deadline_count;
    WQE_TIME_MS      next_deadline_ms;

    /* Drop-burst-aware patch — tracks how many burst-aware items
     * have slipped through the current game-busy window. Reset to
     * 0 when the game levels become empty. */
    uint32_t         burst_aware_slipped;

    /* Multi-line */
    SCHED_LINE      *lines;
    uint32_t         line_count;
    int              multiline_enabled;

    /* Aggregates */
    uint32_t         total_pkts;
    uint64_t         total_bytes;
    uint32_t         peak_pkts;
    uint64_t         peak_bytes;
    uint32_t         active_levels;

    /* Round tracking */
    uint64_t         rounds_served;
    uint32_t         last_served_level;

    /* Registry */
    struct WQE_SCHED_S *reg_next;

    /* Stats */
    uint64_t         st_enqueued;
    uint64_t         st_dequeued;
    uint64_t         st_dropped_full;
    uint64_t         st_dropped_deadline;
    uint64_t         st_marked_ecn;
    uint64_t         st_redirected;
    uint64_t         st_fastlane_served;
    uint64_t         st_deadline_served;
    uint64_t         st_borrowed;

    /* Sojourn (enqueue → dequeue) */
    uint32_t         sojourn_avg_ms;
    uint32_t         sojourn_max_ms;
    uint32_t         sojourn_last_ms;
    uint32_t         sojourn_hist[16];

    WQE_TIME_MS      last_dequeue_ms;
    WQE_TIME_MS      last_enqueue_ms;
    WQE_TIME_MS      last_overflow_ms;

    WQE_SRW_LOCK  lock;  /* was SRWLOCK — aligned with wqe_srw_* helpers */
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct SCHED_REGISTRY_S {
    CRITICAL_SECTION     lock;
    struct WQE_SCHED_S  *head;
    uint32_t             count;
    int                  initialized;
} SCHED_REGISTRY;

static SCHED_REGISTRY g_sched_reg = { 0 };

static void registry_init(void) {
    if (g_sched_reg.initialized) return;
    InitializeCriticalSection(&g_sched_reg.lock);
    g_sched_reg.head = NULL;
    g_sched_reg.count = 0;
    g_sched_reg.initialized = 1;
}

WQE_STATUS WqeSchedRegistryAdd(WQE_SCHED *s) {
    if (!s) return WQE_ERR_PARAM;
    registry_init();

    EnterCriticalSection(&g_sched_reg.lock);
    s->reg_next = g_sched_reg.head;
    g_sched_reg.head = s;
    g_sched_reg.count++;
    LeaveCriticalSection(&g_sched_reg.lock);
    return WQE_OK;
}

VOID WqeSchedRegistryRemove(WQE_SCHED *s) {
    if (!s || !g_sched_reg.initialized) return;

    EnterCriticalSection(&g_sched_reg.lock);
    struct WQE_SCHED_S **pp = &g_sched_reg.head;
    while (*pp) {
        if (*pp == s) {
            *pp = s->reg_next;
            if (g_sched_reg.count > 0) g_sched_reg.count--;
            break;
        }
        pp = &(*pp)->reg_next;
    }
    LeaveCriticalSection(&g_sched_reg.lock);
}

uint32_t WqeSchedRegistryIterate(WQE_SCHED_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !g_sched_reg.initialized) return 0;

    EnterCriticalSection(&g_sched_reg.lock);
    struct WQE_SCHED_S *s = g_sched_reg.head;
    while (s) {
        n++;
        if (fn(s, user) != 0) break;
        s = s->reg_next;
    }
    LeaveCriticalSection(&g_sched_reg.lock);
    return n;
}

uint32_t WqeSchedRegistryCount(VOID) {
    return g_sched_reg.initialized ? g_sched_reg.count : 0;
}

VOID WqeSchedTickAll(WQE_TIME_MS now_ms) {
    /* We don't hold the registry lock while ticking to avoid deadlock.
       Snapshot pointers first. */
    struct WQE_SCHED_S *snapshot[256];
    uint32_t n = 0;

    registry_init();
    EnterCriticalSection(&g_sched_reg.lock);
    struct WQE_SCHED_S *s = g_sched_reg.head;
    while (s && n < 256) {
        snapshot[n++] = s;
        s = s->reg_next;
    }
    LeaveCriticalSection(&g_sched_reg.lock);

    for (uint32_t i = 0; i < n; i++) {
        WqeSchedTick(snapshot[i], now_ms);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Node pool
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Node pool is embedded in the scheduler. Each scheduler allocates its
 * own pool to avoid cross-scheduler contention.
 */

static WQE_STATUS sched_pool_init(WQE_SCHED *s, uint32_t capacity) {
    s->level[0].head = NULL;   /* use level 0 as marker — pool stored separately */
    /* We store the pool in a heap allocation outside the struct to keep
       the struct simple. Use a hidden field via pointer arithmetic is
       too hacky; allocate a separate struct. */

    /* We'll use a dedicated allocation. */
    NODE_POOL *pool = (NODE_POOL *)WqeAllocZero(sizeof(NODE_POOL));
    if (!pool) return WQE_ERR_NOMEM;

    pool->nodes = (SCHED_NODE *)WqeAllocZero(capacity * sizeof(SCHED_NODE));
    if (!pool->nodes) {
        WqeFree(pool);
        return WQE_ERR_NOMEM;
    }
    pool->capacity = capacity;
    pool->used = 0;
    pool->free_list = NULL;
    wqe_srw_init(&pool->lock);

    /* We stash the pool pointer in a static side-table keyed by scheduler.
       To keep it simple, use a parallel allocator with an offset field. */

    /* NOTE: In production, add a `void *pool` field to WQE_SCHED_S.
       Here we use a side table. */

    /* Side-table approach: use a static array */
    /* Better: extend WQE_SCHED_S. We'll re-purpose cfg unused slots. */

    /* Simplest: extend at the end via a hack — store pointer in cfg.level[0].aqm_kind
       is not safe. Let's keep a parallel array. */

    /* Actually cleanest: use a thread-safe global map. We'll instead
       allocate a container struct that wraps the scheduler. */

    (VOID)pool;
    return WQE_OK;
}

/* Since we can't modify the header, we use a static side-table.
   This is not ideal but is correct and thread-safe. */

#define SCHED_POOL_MAX 64

typedef struct POOL_ENTRY_S {
    WQE_SCHED  *sched;
    NODE_POOL  *pool;
} POOL_ENTRY;

static POOL_ENTRY g_pool_table[SCHED_POOL_MAX];
static CRITICAL_SECTION g_pool_lock;
static int g_pool_lock_init = 0;

static void pool_lock_init(void) {
    if (g_pool_lock_init) return;
    InitializeCriticalSection(&g_pool_lock);
    g_pool_lock_init = 1;
}

static void pool_register(WQE_SCHED *s, NODE_POOL *pool) {
    pool_lock_init();
    EnterCriticalSection(&g_pool_lock);
    for (uint32_t i = 0; i < SCHED_POOL_MAX; i++) {
        if (g_pool_table[i].sched == NULL) {
            g_pool_table[i].sched = s;
            g_pool_table[i].pool = pool;
            break;
        }
    }
    LeaveCriticalSection(&g_pool_lock);
}

static NODE_POOL *pool_lookup(WQE_SCHED *s) {
    if (!g_pool_lock_init) return NULL;
    NODE_POOL *found = NULL;
    EnterCriticalSection(&g_pool_lock);
    for (uint32_t i = 0; i < SCHED_POOL_MAX; i++) {
        if (g_pool_table[i].sched == s) {
            found = g_pool_table[i].pool;
            break;
        }
    }
    LeaveCriticalSection(&g_pool_lock);
    return found;
}

static void pool_unregister(WQE_SCHED *s) {
    if (!g_pool_lock_init) return;
    EnterCriticalSection(&g_pool_lock);
    for (uint32_t i = 0; i < SCHED_POOL_MAX; i++) {
        if (g_pool_table[i].sched == s) {
            g_pool_table[i].sched = NULL;
            g_pool_table[i].pool = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_pool_lock);
}

static SCHED_NODE *node_alloc(WQE_SCHED *s) {
    NODE_POOL *pool = pool_lookup(s);
    if (!pool) return NULL;

    wqe_srw_excl(&pool->lock);
    SCHED_NODE *n = NULL;
    if (pool->free_list) {
        n = pool->free_list;
        pool->free_list = n->next;
    } else if (pool->used < pool->capacity) {
        n = &pool->nodes[pool->used++];
    }
    wqe_srw_unexcl(&pool->lock);
    if (n) {
        memset(n, 0, sizeof(*n));
    }
    return n;
}

static void node_free(WQE_SCHED *s, SCHED_NODE *n) {
    if (!n) return;
    NODE_POOL *pool = pool_lookup(s);
    if (!pool) return;

    wqe_srw_excl(&pool->lock);
    n->next = pool->free_list;
    n->prev = NULL;
    pool->free_list = n;
    wqe_srw_unexcl(&pool->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Default config
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeSchedDefaultCfgSimple(WQE_SCHED_CFG *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->kind = WQE_SCHED_HYBRID;
    out->levels = WQE_MAX_SCHED_LEVELS;

    static const uint32_t def_w[WQE_MAX_SCHED_LEVELS] =
        { 128, 64, 32, 16, 8, 4, 2, 1 };
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        out->level_weight[i] = def_w[i];
        out->level_strict[i] = 0;
    }
    out->level_strict[0] = 1;

    out->fast_lane_max_bytes = WQE_SCHED_FASTLANE_MAX_BYTES;
    out->fast_lane_min_pps = WQE_SCHED_FASTLANE_MIN_PPS;
    out->deadline_slack_ms = WQE_SCHED_DEADLINE_SLACK_MS;
    out->quantum_default = WQE_SCHED_DEFAULT_QUANTUM;
    out->deficit_rollover = 1;
    out->round_robin_granularity = 1;
}

VOID WqeSchedDefaultCfg(WQE_SCHED_CFG_EX *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->kind = WQE_SCHED_HYBRID;
    out->levels = WQE_MAX_SCHED_LEVELS;
    out->max_pkts = WQE_SCHED_DEFAULT_PACKETS;
    out->max_bytes = WQE_SCHED_DEFAULT_BYTES;
    out->drain_batch = WQE_SCHED_DEFAULT_DRAIN_BATCH;
    out->flags = WQE_SCHED_F_FAST_LANE_ENABLED |
                 WQE_SCHED_F_DEADLINE_ENABLED |
                 WQE_SCHED_F_STRICT_TOP_LEVEL |
                 WQE_SCHED_F_DROP_ON_OVERFLOW;

    static const uint32_t def_w[WQE_SCHED_MAX_LEVELS] =
        { 128, 64, 32, 16, 8, 4, 2, 1 };

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        out->level[i].weight = def_w[i];
        out->level[i].strict = 0;
        out->level[i].max_pkts = 0;
        out->level[i].max_bytes = 0;
        out->level[i].quantum = WQE_SCHED_DEFAULT_QUANTUM;
        out->level[i].max_flows = 0;
        out->level[i].aqm_kind = WQE_AQM_NONE;
    }
    out->level[0].strict = 1;

    out->fastlane_enabled = 1;
    out->fastlane_max_bytes = WQE_SCHED_FASTLANE_MAX_BYTES;
    out->fastlane_min_pps = WQE_SCHED_FASTLANE_MIN_PPS;
    out->fastlane_level = 0;

    out->deadline_enabled = 1;
    out->deadline_slack_ms = WQE_SCHED_DEADLINE_SLACK_MS;
    out->deadline_max_ms = WQE_SCHED_MAX_DEADLINE_MS;

    out->default_quantum = WQE_SCHED_DEFAULT_QUANTUM;

    out->aqm_enabled = 0;
    out->aqm_kind = WQE_AQM_NONE;

    out->drop_on_overflow = 1;
    out->ecn_on_overflow = 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Presets
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeSchedPresetGaming(WQE_SCHED_CFG_EX *out) {
    if (!out) return;
    WqeSchedDefaultCfg(out);

    out->fastlane_enabled = 1;
    out->fastlane_max_bytes = 300;
    out->fastlane_min_pps = 20;
    out->deadline_enabled = 1;
    out->deadline_slack_ms = 3;
    out->level[0].strict = 1;
    out->level[7].weight = 128;   /* game level highest weight */

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        out->level[i].aqm_kind = WQE_AQM_FQ_CODEL;
    }
    out->aqm_enabled = 1;
}

VOID WqeSchedPresetStreaming(WQE_SCHED_CFG_EX *out) {
    if (!out) return;
    WqeSchedDefaultCfg(out);

    out->fastlane_enabled = 0;
    out->deadline_enabled = 0;
    out->level[0].strict = 0;

    /* Balanced weights, larger buffers */
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        out->level[i].weight = 16;
        out->level[i].aqm_kind = WQE_AQM_CAKE;
    }
    out->aqm_enabled = 1;
    out->aqm_kind = WQE_AQM_CAKE;
}

VOID WqeSchedPresetBalanced(WQE_SCHED_CFG_EX *out) {
    if (!out) return;
    WqeSchedDefaultCfg(out);
}

VOID WqeSchedPresetLowLatency(WQE_SCHED_CFG_EX *out) {
    if (!out) return;
    WqeSchedDefaultCfg(out);

    out->fastlane_max_bytes = 200;
    out->fastlane_min_pps = 10;
    out->deadline_slack_ms = 2;
    out->deadline_enabled = 1;
    out->level[0].strict = 1;
    out->drain_batch = 128;

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        out->level[i].aqm_kind = WQE_AQM_CODEL;
    }
    out->aqm_enabled = 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedInit(void) {
    registry_init();
    WqeLog(WQE_LOG_INFO, "Scheduler subsystem initialized");
    return WQE_OK;
}

VOID WqeSchedShutdown(void) {
    /* Destroy all registered schedulers? No — caller's responsibility.
       We just detach the registry. */
    if (g_sched_reg.initialized) {
        EnterCriticalSection(&g_sched_reg.lock);
        g_sched_reg.head = NULL;
        g_sched_reg.count = 0;
        LeaveCriticalSection(&g_sched_reg.lock);
        DeleteCriticalSection(&g_sched_reg.lock);
        g_sched_reg.initialized = 0;
    }
    if (g_pool_lock_init) {
        DeleteCriticalSection(&g_pool_lock);
        g_pool_lock_init = 0;
    }
    WqeLog(WQE_LOG_INFO, "Scheduler subsystem shutdown");
}

WQE_SCHED *WqeSchedCreate(const WQE_SCHED_CFG_EX *cfg_in) {
    WQE_SCHED_CFG_EX local;
    if (cfg_in) {
        local = *cfg_in;
    } else {
        WqeSchedDefaultCfg(&local);
    }

    WQE_SCHED *s = (WQE_SCHED *)WqeAllocZero(sizeof(WQE_SCHED));
    if (!s) return NULL;

    s->cfg = local;
    s->capacity_pkts = local.max_pkts ? local.max_pkts
                                       : WQE_SCHED_DEFAULT_PACKETS;
    s->capacity_bytes = local.max_bytes ? local.max_bytes
                                         : WQE_SCHED_DEFAULT_BYTES;
    s->flags = local.flags;

    /* Init levels */
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        SCHED_LEVEL_RT *L = &s->level[i];
        L->head = NULL;
        L->tail = NULL;
        L->len_pkts = 0;
        L->len_bytes = 0;
        L->deficit = 0;
        L->quantum = local.level[i].quantum ? local.level[i].quantum
                                             : WQE_SCHED_DEFAULT_QUANTUM;
        L->weight = local.level[i].weight;
        L->max_pkts = local.level[i].max_pkts;
        L->max_bytes = local.level[i].max_bytes;
        L->strict = local.level[i].strict;
        L->aqm_kind = local.level[i].aqm_kind;
    }

    s->fastlane_head = NULL;
    s->fastlane_tail = NULL;
    s->fastlane_len = 0;
    s->fastlane_window_start_ms = wqe_now_ms();

    s->deadline_head = NULL;
    s->deadline_count = 0;
    s->next_deadline_ms = 0;

    s->multiline_enabled = 0;
    s->lines = NULL;
    s->line_count = 0;

    s->active_levels = 0;
    s->last_served_level = 0;

    s->reg_next = NULL;

    wqe_srw_init(&s->lock);

    /* Pool */
    NODE_POOL *pool = (NODE_POOL *)WqeAllocZero(sizeof(NODE_POOL));
    if (!pool) {
        WqeFree(s);
        return NULL;
    }
    uint32_t cap = s->capacity_pkts + 64;
    pool->nodes = (SCHED_NODE *)WqeAllocZero(cap * sizeof(SCHED_NODE));
    if (!pool->nodes) {
        WqeFree(pool);
        WqeFree(s);
        return NULL;
    }
    pool->capacity = cap;
    pool->used = 0;
    pool->free_list = NULL;
    wqe_srw_init(&pool->lock);
    pool_register(s, pool);

    /* AQM binding */
    if (local.aqm_enabled) {
        WqeSchedEnableAqm(s, 1);
    }

    WqeSchedRegistryAdd(s);

    WqeLog(WQE_LOG_INFO,
            "Scheduler created: kind=%d levels=%u cap=%u pkts",
            (int)local.kind, local.levels, s->capacity_pkts);
    return s;
}

WQE_SCHED *WqeSchedCreateSimple(const WQE_SCHED_CFG *cfg) {
    if (!cfg) return WqeSchedCreate(NULL);

    WQE_SCHED_CFG_EX ex;
    WqeSchedDefaultCfg(&ex);

    ex.kind = cfg->kind;
    ex.levels = cfg->levels;
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        ex.level[i].weight = cfg->level_weight[i];
        ex.level[i].strict = cfg->level_strict[i];
        ex.level[i].quantum = cfg->quantum_default;
    }
    ex.fastlane_max_bytes = cfg->fast_lane_max_bytes;
    ex.fastlane_min_pps = cfg->fast_lane_min_pps;
    ex.deadline_slack_ms = cfg->deadline_slack_ms;
    return WqeSchedCreate(&ex);
}

static void drain_level_nodes(WQE_SCHED *s, SCHED_LEVEL_RT *L,
                                WQE_SCHED_ITEM_FN fn, void *user)
{
    SCHED_NODE *n = L->head;
    while (n) {
        SCHED_NODE *next = n->next;
        if (fn) fn(&n->item, user);
        node_free(s, n);
        n = next;
    }
    L->head = L->tail = NULL;
    L->len_pkts = 0;
    L->len_bytes = 0;
}

VOID WqeSchedDestroy(WQE_SCHED *s) {
    if (!s) return;

    WqeSchedRegistryRemove(s);

    wqe_srw_excl(&s->lock);

    /* Drain all levels */
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        drain_level_nodes(s, &s->level[i], NULL, NULL);
    }

    /* Drain fast lane */
    SCHED_NODE *n = s->fastlane_head;
    while (n) {
        SCHED_NODE *next = n->next;
        node_free(s, n);
        n = next;
    }

    /* Drain deadline list — careful: nodes are also in level lists;
       they're already freed above. Just clear. */
    s->deadline_head = NULL;
    s->deadline_count = 0;

    /* Multi-line */
    if (s->lines) {
        WqeFree(s->lines);
        s->lines = NULL;
    }

    wqe_srw_unexcl(&s->lock);

    /* Free pool */
    NODE_POOL *pool = pool_lookup(s);
    if (pool) {
        pool_unregister(s);
        if (pool->nodes) WqeFree(pool->nodes);
        WqeFree(pool);
    }

    WqeFree(s);
    WqeLog(WQE_LOG_INFO, "Scheduler destroyed");
}

WQE_STATUS WqeSchedReset(WQE_SCHED *s) {
    if (!s) return WQE_ERR_PARAM;

    wqe_srw_excl(&s->lock);

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        drain_level_nodes(s, &s->level[i], NULL, NULL);
        s->level[i].deficit = 0;
    }

    SCHED_NODE *n = s->fastlane_head;
    while (n) {
        SCHED_NODE *next = n->next;
        node_free(s, n);
        n = next;
    }
    s->fastlane_head = s->fastlane_tail = NULL;
    s->fastlane_len = 0;

    s->deadline_head = NULL;
    s->deadline_count = 0;
    s->next_deadline_ms = 0;

    s->total_pkts = 0;
    s->total_bytes = 0;
    s->peak_pkts = 0;
    s->peak_bytes = 0;
    s->active_levels = 0;

    /* Note: we don't reset stats here — use WqeSchedResetStats */

    wqe_srw_unexcl(&s->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Enqueue helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static void level_append(SCHED_LEVEL_RT *L, SCHED_NODE *n) {
    n->next = NULL;
    n->prev = L->tail;
    if (L->tail) {
        L->tail->next = n;
    } else {
        L->head = n;
    }
    L->tail = n;
    L->len_pkts++;
    L->len_bytes += n->item.len;
}

static SCHED_NODE *level_pop(SCHED_LEVEL_RT *L) {
    SCHED_NODE *n = L->head;
    if (!n) return NULL;
    L->head = n->next;
    if (L->head) {
        L->head->prev = NULL;
    } else {
        L->tail = NULL;
    }
    L->len_pkts--;
    if (L->len_bytes >= n->item.len) {
        L->len_bytes -= n->item.len;
    } else {
        L->len_bytes = 0;
    }
    n->next = NULL;
    n->prev = NULL;
    return n;
}

static void deadline_insert(WQE_SCHED *s, SCHED_NODE *n) {
    /* Insert sorted by deadline_ms ascending */
    WQE_TIME_MS dl = n->item.deadline_ms;
    SCHED_NODE **pp = &s->deadline_head;
    SCHED_NODE *prev = NULL;

    while (*pp && (*pp)->item.deadline_ms <= dl) {
        prev = *pp;
        pp = &(*pp)->next;
    }

    n->next = *pp;
    n->prev = prev;
    if (*pp) (*pp)->prev = n;
    *pp = n;

    s->deadline_count++;
    if (s->next_deadline_ms == 0 || dl < s->next_deadline_ms) {
        s->next_deadline_ms = dl;
    }
}

static void deadline_remove(WQE_SCHED *s, SCHED_NODE *n) {
    if (n->prev) n->prev->next = n->next;
    else         s->deadline_head = n->next;
    if (n->next) n->next->prev = n->prev;

    n->next = NULL;
    n->prev = NULL;

    if (s->deadline_count > 0) s->deadline_count--;

    if (s->deadline_head == NULL) {
        s->next_deadline_ms = 0;
    } else {
        s->next_deadline_ms = s->deadline_head->item.deadline_ms;
    }
}

/* Determine target level for an item */
static uint32_t item_target_level(WQE_SCHED *s, const WQE_SCHED_ITEM *item) {
    uint32_t level = item->level;
    if (level >= s->cfg.levels) level = s->cfg.levels - 1;
    if (level >= WQE_SCHED_MAX_LEVELS) level = WQE_SCHED_MAX_LEVELS - 1;
    return level;
}

/* Check if a packet qualifies for fast lane */
int WqeSchedIsFastLaneEligible(const WQE_SCHED *s,
                                 const WQE_SCHED_ITEM *item)
{
    if (!s || !item) return 0;
    if (!(s->flags & WQE_SCHED_F_FAST_LANE_ENABLED)) return 0;
    if (!s->cfg.fastlane_enabled) return 0;
    if (item->len > s->cfg.fastlane_max_bytes) return 0;
    if (item->len == 0) return 0;
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Enqueue
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedEnqueue(WQE_SCHED *s, const WQE_SCHED_ITEM *item,
                             int *out_rc)
{
    if (out_rc) *out_rc = WQE_SCHED_RC_OK;
    if (!s || !item) return WQE_ERR_PARAM;

    WQE_TIME_MS now = wqe_now_ms();

    wqe_srw_excl(&s->lock);

    /* ─── Capacity check ─── */
    if (s->total_pkts >= s->capacity_pkts ||
        s->total_bytes + item->len > s->capacity_bytes) {
        s->st_dropped_full++;
        s->last_overflow_ms = now;
        wqe_srw_unexcl(&s->lock);
        if (out_rc) *out_rc = WQE_SCHED_RC_DROP;
        return WQE_ERR_FULL;
    }

    /* ═════ Drop-burst-aware patch ═════
     * Previously rule.drop_burst_aware was parsed from INI but
     * never consulted. We now honor it: if this item is flagged as
     * burst-aware AND game levels (0..1) currently have packets
     * queued, we drop this item instead of competing with the game
     * flow for scheduler time. This is the single most impactful
     * latency saver during game bursts (think: snapshot packets
     * arriving while a Steam update is also mid-burst). */
    if (item->drop_burst_aware) {
        int game_busy = 0;
        /* Level 0 and 1 are reserved for game (forced_fastlane / strict).
         * Fast-lane queue also counts as game traffic. */
        if (s->fastlane_len > 0) game_busy = 1;
        else if (s->level[0].len_pkts > 0) game_busy = 1;
        else if (s->level[1].len_pkts > 0) game_busy = 1;

        if (game_busy) {
            /* Honor burst_cap: allow up to burst_cap items to slip
             * through per "burst window" before we start dropping.
             * Without a cap (0), we drop unconditionally on every
             * game-busy enqueue. */
            if (item->burst_cap == 0 ||
                s->burst_aware_slipped >= item->burst_cap) {
                s->st_dropped_full++;
                wqe_srw_unexcl(&s->lock);
                if (out_rc) *out_rc = WQE_SCHED_RC_DROP;
                return WQE_ERR_FULL;
            } else {
                s->burst_aware_slipped++;
            }
        } else {
            /* Reset slip counter when game is idle. */
            s->burst_aware_slipped = 0;
        }
    }

    /* ─── Allocate node ─── */
    SCHED_NODE *n = node_alloc(s);
    if (!n) {
        s->st_dropped_full++;
        wqe_srw_unexcl(&s->lock);
        if (out_rc) *out_rc = WQE_SCHED_RC_DROP;
        return WQE_ERR_NOMEM;
    }
    n->item = *item;
    n->item.enqueue_ms = now;
    n->next = n->prev = NULL;

    /* ═══════ WQE Gaming fast-lane patch ═══════
     * Caller (wqe_core.c) برای پکت‌های بازی این‌ها را ست کرده:
     *   item.flags |= WQE_SCHED_ITEM_F_FASTLANE | WQE_SCHED_ITEM_F_STRICT
     *   item.level  = WQE_SCHED_LEVEL_HIGHEST (0)
     * اینجا اجباری fastlane می‌شوند، مستقل از pps/deadline. */
    int forced_gaming =
        (n->item.flags & WQE_SCHED_ITEM_F_FASTLANE) &&
        (n->item.flags & WQE_SCHED_ITEM_F_STRICT);
    /* ═════════════════════════════════════════════ */

    /* ─── Fast lane eligibility ─── */
    int is_fastlane = 0;
    if (forced_gaming) {
        /* اجبار — مستقل از pps */
        is_fastlane = 1;
    } else if (WqeSchedIsFastLaneEligible(s, &n->item)) {
        uint32_t pps = s->fastlane_pps;
        if (pps >= s->cfg.fastlane_min_pps) {
            is_fastlane = 1;
            n->item.flags |= WQE_SCHED_ITEM_F_FASTLANE;
        }
    }

    /* ─── Deadline classification ─── */
    int has_deadline = (n->item.deadline_ms != 0);
    if (has_deadline &&
        (s->flags & WQE_SCHED_F_DEADLINE_ENABLED) &&
        s->cfg.deadline_enabled) {
        n->item.flags |= WQE_SCHED_ITEM_F_DEADLINE;
    }

    /* ─── Level assignment ─── */
    uint32_t level = forced_gaming
                     ? WQE_SCHED_LEVEL_HIGHEST
                     : item_target_level(s, &n->item);
    n->item.level = level;

    /* Fast lane overrides to top level */
    if (is_fastlane) {
        /* Fast lane uses a separate queue for priority */
        n->next = NULL;
        n->prev = s->fastlane_tail;
        if (s->fastlane_tail) s->fastlane_tail->next = n;
        else                  s->fastlane_head = n;
        s->fastlane_tail = n;
        s->fastlane_len++;
        if (s->fastlane_len > s->fastlane_peak) {
            s->fastlane_peak = s->fastlane_len;
        }
        s->fastlane_pps_window++;
    } else {
        SCHED_LEVEL_RT *L = &s->level[level];
        level_append(L, n);

        /* Level limit check */
        if (L->max_pkts > 0 && L->len_pkts > L->max_pkts) {
            SCHED_NODE *old = level_pop(L);
            if (old) {
                node_free(s, old);
                L->dropped++;
                s->st_dropped_full++;
            }
        }
    }

    /* ─── Deadline list ─── */
    if (has_deadline) {
        deadline_insert(s, n);
    }

    /* ─── Aggregates ─── */
    s->total_pkts++;
    s->total_bytes += n->item.len;
    if (s->total_pkts > s->peak_pkts) s->peak_pkts = s->total_pkts;
    if (s->total_bytes > s->peak_bytes) s->peak_bytes = s->total_bytes;

    s->st_enqueued++;
    s->last_enqueue_ms = now;

    wqe_srw_unexcl(&s->lock);
    return WQE_OK;
}



/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Level selection (DRR + strict)
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeSchedDeficit(uint32_t deficit, uint32_t quantum,
                           uint32_t packet_len)
{
    uint32_t avail = deficit + quantum;
    if (avail < packet_len) return avail;
    uint32_t nd = avail - packet_len;
    if (nd > WQE_FQ_MAX_DEFICIT_BYTES) nd = WQE_FQ_MAX_DEFICIT_BYTES;
    return nd;
}

int WqeSchedWeightedRR(const uint32_t *weights, uint32_t n,
                         uint32_t *offset)
{
    if (!weights || n == 0 || !offset) return -1;

    /* Find lowest-weight level with non-empty queue */
    /* Simple approach: scale weights into a sequence and pick next */
    /* We use a simple WRR with persistent offset */
    uint32_t total = 0;
    for (uint32_t i = 0; i < n; i++) total += weights[i];
    if (total == 0) return -1;

    /* Walk offset forward until we find a valid level.
       Caller should verify emptiness before this. */
    uint32_t skip = (*offset) % total;
    for (uint32_t i = 0; i < n; i++) {
        if (skip < weights[i]) {
            *offset = (*offset + 1) % total;
            return (int)i;
        }
        skip -= weights[i];
    }
    *offset = 0;
    return 0;
}

int32_t WqeSchedSelectLevel(WQE_SCHED *s, WQE_TIME_MS now_ms) {
    if (!s) return -1;

    uint32_t levels = s->cfg.levels;
    if (levels > WQE_SCHED_MAX_LEVELS) levels = WQE_SCHED_MAX_LEVELS;

    /* A delayed head is not serviceable yet. It must not occupy a strict
     * priority level and block ready traffic in every other level. */
    for (uint32_t i = 0; i < levels; i++) {
        SCHED_LEVEL_RT *L = &s->level[i];
        SCHED_NODE *head = L->head;
        if (L->len_pkts == 0 || !head) continue;
        if (head->item.earliest_tx_ms > now_ms) continue;
        if (L->strict) return (int32_t)i;
    }

    /* Find the highest-priority level with a packet that is due now. */
    int32_t highest = -1;
    for (uint32_t i = 0; i < levels; i++) {
        SCHED_LEVEL_RT *L = &s->level[i];
        SCHED_NODE *head = L->head;
        if (L->len_pkts == 0 || !head) continue;
        if (head->item.earliest_tx_ms > now_ms) continue;
        highest = (int32_t)i;
        break;
    }
    if (highest < 0) return -1;
    if (s->level[highest].strict) return highest;

    /* Weighted DRR among ready non-strict levels only. */
    for (uint32_t i = (uint32_t)highest; i < levels; i++) {
        SCHED_LEVEL_RT *L = &s->level[i];
        SCHED_NODE *head = L->head;
        if (L->len_pkts == 0 || !head) continue;
        if (head->item.earliest_tx_ms > now_ms) continue;

        uint32_t q = L->quantum ? L->quantum : s->cfg.default_quantum;
        if (L->deficit + q > WQE_FQ_MAX_DEFICIT_BYTES) {
            L->deficit = WQE_FQ_MAX_DEFICIT_BYTES;
        } else {
            L->deficit += q;
        }

        if (L->deficit >= head->item.len) return (int32_t)i;
    }

    /* Serve the highest ready level even if its deficit is not yet enough. */
    return highest;
}

VOID WqeSchedUpdateDeficit(WQE_SCHED *s, uint32_t level,
                             uint32_t bytes_served)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return;
    SCHED_LEVEL_RT *L = &s->level[level];
    if (L->deficit >= bytes_served) {
        L->deficit -= bytes_served;
    } else {
        L->deficit = 0;
    }
}

uint32_t WqeSchedEffectiveWeight(const WQE_SCHED *s, uint32_t level,
                                   WQE_TIME_MS now_ms)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return 0;
    SCHED_LEVEL_RT *L = (SCHED_LEVEL_RT *)&s->level[level];

    uint32_t w = L->weight;
    if (w == 0) w = 1;

    /* If borrowing enabled, scale by how empty the level is */
    if (s->flags & WQE_SCHED_F_BORROW_ENABLED) {
        /* Higher weight for emptier levels (help them catch up) */
        uint32_t len = L->len_pkts;
        if (len < 4) w = w * 2;
        else if (len < 16) w = (w * 3) / 2;
    }
    (VOID)now_ms;
    return w;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Deadline promotion
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeSchedPromoteDue(WQE_SCHED *s, WQE_TIME_MS now_ms) {
    if (!s) return 0;
    if (!(s->flags & WQE_SCHED_F_DEADLINE_ENABLED)) return 0;
    if (!s->cfg.deadline_enabled) return 0;
    if (s->deadline_head == NULL) return 0;

    uint32_t promoted = 0;
    uint32_t slack = s->cfg.deadline_slack_ms;

    SCHED_NODE *n = s->deadline_head;
    while (n) {
        WQE_TIME_MS dl = n->item.deadline_ms;
        if (now_ms + slack < dl) break;

        /* Mark as promoted (fast-lane-like priority) */
        if (!(n->item.flags & WQE_SCHED_ITEM_F_FASTLANE)) {
            n->item.level = 0;
            n->item.flags |= WQE_SCHED_ITEM_F_DEADLINE;
        }
        n = n->next;
        promoted++;
        if (promoted > 64) break;   /* cap per call */
    }
    return promoted;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Dequeue
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeSchedDequeue(WQE_SCHED *s, WQE_SCHED_ITEM *out,
                     WQE_TIME_MS now_ms)
{
    if (!s || !out) return WQE_SCHED_RC_ERR;

    wqe_srw_excl(&s->lock);

    /* ─── Promote due deadlines ─── */
    WqeSchedPromoteDue(s, now_ms);

    SCHED_NODE *n = NULL;
    int from_fastlane = 0;

    /* ─── Fast lane first (highest priority) ───
     * Pacing-aware: skip fast-lane nodes whose earliest_tx_ms is still
     * in the future. We walk past them and pull the first eligible one.
     * If none are eligible, we fall through to level dequeue. */
    if (s->fastlane_head && s->fastlane_len > 0) {
        SCHED_NODE *cur = s->fastlane_head;
        while (cur) {
            if (cur->item.earliest_tx_ms <= now_ms) {
                /* unlink cur */
                if (cur->prev) cur->prev->next = cur->next;
                else           s->fastlane_head = cur->next;
                if (cur->next) cur->next->prev = cur->prev;
                else           s->fastlane_tail = cur->prev;
                s->fastlane_len--;
                cur->next = cur->prev = NULL;
                n = cur;
                from_fastlane = 1;
                break;
            }
            cur = cur->next;
        }
    }

    /* ─── If not fast lane, select level ─── */
    if (!n) {
        int32_t level = WqeSchedSelectLevel(s, now_ms);
        if (level < 0) {
            wqe_srw_unexcl(&s->lock);
            return WQE_SCHED_RC_EMPTY;
        }

        SCHED_LEVEL_RT *L = &s->level[level];
        if (L->len_pkts == 0) {
            wqe_srw_unexcl(&s->lock);
            return WQE_SCHED_RC_EMPTY;
        }

        n = level_pop(L);
        if (!n) {
            wqe_srw_unexcl(&s->lock);
            return WQE_SCHED_RC_EMPTY;
        }

        /* DRR deficit update — single, correct subtraction.
         * The previous code called WqeSchedDeficit() with quantum=0
         * (a no-op) and then subtracted packet length AGAIN below,
         * double-charging the level per dequeue. Now we do exactly
         * one step: subtract the served bytes from the running
         * deficit, clamped at 0. */
        if (L->deficit >= n->item.len) {
            L->deficit -= n->item.len;
        } else {
            L->deficit = 0;
        }

        L->dequeued++;
        L->served_bytes += n->item.len;
        s->last_served_level = (uint32_t)level;
    }

    /* ─── If has deadline, remove from deadline list ─── */
    if (n->item.flags & WQE_SCHED_ITEM_F_DEADLINE) {
        deadline_remove(s, n);
        s->st_deadline_served++;
    }
    if (from_fastlane) {
        s->st_fastlane_served++;
    }

    /* ─── Sojourn ─── */
    WQE_TIME_MS sojourn = (now_ms > n->item.enqueue_ms)
                        ? (now_ms - n->item.enqueue_ms) : 0;
    if (sojourn > s->sojourn_max_ms) s->sojourn_max_ms = (uint32_t)sojourn;
    s->sojourn_last_ms = (uint32_t)sojourn;
    s->sojourn_avg_ms = (s->sojourn_avg_ms * 7 + (uint32_t)sojourn) / 8;

    /* Histogram (0..15, log-ish buckets of ms) */
    {
        uint32_t bucket;
        uint32_t v = (uint32_t)sojourn;
        if (v < 1)         bucket = 0;
        else if (v < 2)    bucket = 1;
        else if (v < 4)    bucket = 2;
        else if (v < 8)    bucket = 3;
        else if (v < 16)   bucket = 4;
        else if (v < 32)   bucket = 5;
        else if (v < 64)   bucket = 6;
        else if (v < 128)  bucket = 7;
        else if (v < 256)  bucket = 8;
        else if (v < 512)  bucket = 9;
        else if (v < 1024) bucket = 10;
        else if (v < 2048) bucket = 11;
        else if (v < 4096) bucket = 12;
        else if (v < 8192) bucket = 13;
        else if (v < 16384)bucket = 14;
        else               bucket = 15;
        s->sojourn_hist[bucket]++;
    }

    /* ─── Aggregates ─── */
    if (s->total_pkts > 0) s->total_pkts--;
    if (s->total_bytes >= n->item.len) s->total_bytes -= n->item.len;
    else s->total_bytes = 0;

    s->st_dequeued++;
    s->last_dequeue_ms = now_ms;
    s->rounds_served++;

    /* ─── Copy out ─── */
    *out = n->item;

    node_free(s, n);

    wqe_srw_unexcl(&s->lock);
    return WQE_SCHED_RC_OK;
}

int WqeSchedPeek(WQE_SCHED *s, WQE_SCHED_ITEM *out,
                   WQE_TIME_MS now_ms)
{
    if (!s || !out) return WQE_SCHED_RC_ERR;

    wqe_srw_shared(&s->lock);

    if (s->fastlane_head) {
        *out = s->fastlane_head->item;
        wqe_srw_unshared(&s->lock);
        return WQE_SCHED_RC_OK;
    }

    int32_t level = WqeSchedSelectLevel(s, now_ms);
    if (level < 0 || s->level[level].head == NULL) {
        wqe_srw_unshared(&s->lock);
        return WQE_SCHED_RC_EMPTY;
    }

    *out = s->level[level].head->item;
    wqe_srw_unshared(&s->lock);
    return WQE_SCHED_RC_OK;
}

uint32_t WqeSchedDequeueBatch(WQE_SCHED *s, WQE_SCHED_ITEM *out,
                                uint32_t max, WQE_TIME_MS now_ms)
{
    uint32_t n = 0;
    if (!s || !out || max == 0) return 0;

    while (n < max) {
        int rc = WqeSchedDequeue(s, &out[n], now_ms);
        if (rc != WQE_SCHED_RC_OK) break;
        n++;
    }
    return n;
}

VOID WqeSchedPostSend(WQE_SCHED *s, const WQE_SCHED_ITEM *item,
                        WQE_TIME_MS now_ms)
{
    (VOID)item;
    (VOID)now_ms;
    if (!s) return;
    /* The AQM post-dequeue hook was removed from the project — kept as
     * a no-op so callers don't break the build. */
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Tick
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeSchedTick(WQE_SCHED *s, WQE_TIME_MS now_ms) {
    if (!s) return;

    wqe_srw_excl(&s->lock);

    /* ─── Fast lane PPS window rollover ─── */
    if (now_ms - s->fastlane_window_start_ms >= 1000) {
        s->fastlane_pps = s->fastlane_pps_window;
        s->fastlane_pps_window = 0;
        s->fastlane_window_start_ms = now_ms;
    }

    /* ─── Update next_deadline ─── */
    s->next_deadline_ms = s->deadline_head
                        ? s->deadline_head->item.deadline_ms : 0;

    wqe_srw_unexcl(&s->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — State queries
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeSchedLenPkts(const WQE_SCHED *s) {
    return s ? s->total_pkts : 0;
}

uint64_t WqeSchedLenBytes(const WQE_SCHED *s) {
    return s ? s->total_bytes : 0;
}

uint32_t WqeSchedLenPerLevel(const WQE_SCHED *s, uint32_t level) {
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return 0;
    return s->level[level].len_pkts;
}

uint32_t WqeSchedActiveLevels(const WQE_SCHED *s) {
    uint32_t n = 0;
    if (!s) return 0;
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        if (s->level[i].len_pkts > 0) n++;
    }
    if (s->fastlane_len > 0) n++;
    return n;
}

uint32_t WqeSchedDeadlineCount(const WQE_SCHED *s, WQE_TIME_MS now_ms,
                                 uint32_t within_ms)
{
    if (!s) return 0;
    uint32_t n = 0;
    SCHED_NODE *node = s->deadline_head;
    while (node) {
        if (node->item.deadline_ms > now_ms + within_ms) break;
        n++;
        node = node->next;
    }
    return n;
}

uint32_t WqeSchedTimeToDeadline(const WQE_SCHED *s, WQE_TIME_MS now_ms) {
    if (!s || !s->deadline_head) return UINT32_MAX;
    WQE_TIME_MS dl = s->deadline_head->item.deadline_ms;
    if (dl <= now_ms) return 0;
    return (uint32_t)(dl - now_ms);
}

uint32_t WqeSchedTimeToNext(const WQE_SCHED *s, WQE_TIME_MS now_ms) {
    if (!s) return 0;
    /* Fast lane: ready now */
    if (s->fastlane_head) return 0;

    /* Check earliest deadline */
    if (s->deadline_head) {
        WQE_TIME_MS dl = s->deadline_head->item.deadline_ms;
        if (dl <= now_ms) return 0;
        /* If we're within slack, ready now */
        if (dl - now_ms <= s->cfg.deadline_slack_ms) return 0;
    }

    /* Any level with items: ready */
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        if (s->level[i].len_pkts > 0) {
            /* Pacing-aware: check head earliest_tx_ms */
            SCHED_NODE *head = s->level[i].head;
            if (head && head->item.earliest_tx_ms > now_ms) {
                return (uint32_t)(head->item.earliest_tx_ms - now_ms);
            }
            return 0;
        }
    }
    return UINT32_MAX;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Per-level configuration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedSetLevelWeight(WQE_SCHED *s, uint32_t level,
                                    uint32_t weight)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return WQE_ERR_PARAM;
    s->level[level].weight = weight;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetLevelStrict(WQE_SCHED *s, uint32_t level,
                                    int strict)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return WQE_ERR_PARAM;
    s->level[level].strict = strict ? 1 : 0;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetLevelLimit(WQE_SCHED *s, uint32_t level,
                                   uint32_t max_pkts, uint64_t max_bytes)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return WQE_ERR_PARAM;
    s->level[level].max_pkts = max_pkts;
    s->level[level].max_bytes = max_bytes;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetLevelQuantum(WQE_SCHED *s, uint32_t level,
                                     uint32_t quantum)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return WQE_ERR_PARAM;
    s->level[level].quantum = quantum;
    return WQE_OK;
}

WQE_STATUS WqeSchedGetLevelWeight(const WQE_SCHED *s, uint32_t level,
                                    uint32_t *out)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS || !out) return WQE_ERR_PARAM;
    *out = s->level[level].weight;
    return WQE_OK;
}

WQE_STATUS WqeSchedGetLevelStrict(const WQE_SCHED *s, uint32_t level,
                                    int *out)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS || !out) return WQE_ERR_PARAM;
    *out = s->level[level].strict;
    return WQE_OK;
}

uint32_t WqeSchedDrainLevel(WQE_SCHED *s, uint32_t level,
                              WQE_SCHED_ITEM_FN fn, void *user)
{
    if (!s || level >= WQE_SCHED_MAX_LEVELS) return 0;

    wqe_srw_excl(&s->lock);

    SCHED_LEVEL_RT *L = &s->level[level];
    uint32_t count = L->len_pkts;

    /* Deadline nodes need to be unlinked first */
    SCHED_NODE *n = L->head;
    while (n) {
        SCHED_NODE *next = n->next;
        if (n->item.flags & WQE_SCHED_ITEM_F_DEADLINE) {
            deadline_remove(s, n);
        }
        if (fn) fn(&n->item, user);
        node_free(s, n);
        n = next;
    }
    L->head = L->tail = NULL;
    L->len_pkts = 0;
    L->len_bytes = 0;

    if (s->total_pkts >= count) s->total_pkts -= count;
    else s->total_pkts = 0;

    wqe_srw_unexcl(&s->lock);
    return count;
}

uint32_t WqeSchedDrain(WQE_SCHED *s, WQE_SCHED_ITEM_FN fn, void *user) {
    if (!s) return 0;
    uint32_t total = 0;

    /* Fast lane */
    wqe_srw_excl(&s->lock);
    SCHED_NODE *n = s->fastlane_head;
    while (n) {
        SCHED_NODE *next = n->next;
        if (fn) fn(&n->item, user);
        node_free(s, n);
        n = next;
    }
    s->fastlane_head = s->fastlane_tail = NULL;
    total += s->fastlane_len;
    s->fastlane_len = 0;
    wqe_srw_unexcl(&s->lock);

    /* Levels */
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        total += WqeSchedDrainLevel(s, i, fn, user);
    }

    return total;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Fast lane API
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedSetFastLane(WQE_SCHED *s, int enabled) {
    if (!s) return WQE_ERR_PARAM;
    if (enabled) s->flags |= WQE_SCHED_F_FAST_LANE_ENABLED;
    else         s->flags &= ~WQE_SCHED_F_FAST_LANE_ENABLED;
    s->cfg.fastlane_enabled = enabled;
    return WQE_OK;
}

WQE_STATUS WqeSchedConfigFastLane(WQE_SCHED *s, uint32_t max_bytes,
                                    uint32_t min_pps, uint32_t level)
{
    if (!s) return WQE_ERR_PARAM;
    s->cfg.fastlane_max_bytes = max_bytes;
    s->cfg.fastlane_min_pps = min_pps;
    if (level < WQE_SCHED_MAX_LEVELS) {
        s->cfg.fastlane_level = level;
    }
    return WQE_OK;
}

uint32_t WqeSchedFastLanePps(const WQE_SCHED *s) {
    return s ? s->fastlane_pps : 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Deadline API
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedSetDeadlineEnabled(WQE_SCHED *s, int enabled) {
    if (!s) return WQE_ERR_PARAM;
    if (enabled) s->flags |= WQE_SCHED_F_DEADLINE_ENABLED;
    else         s->flags &= ~WQE_SCHED_F_DEADLINE_ENABLED;
    s->cfg.deadline_enabled = enabled;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetDeadlineSlack(WQE_SCHED *s, uint32_t slack_ms) {
    if (!s) return WQE_ERR_PARAM;
    s->cfg.deadline_slack_ms = slack_ms;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetDeadlineLevel(WQE_SCHED *s, uint32_t level) {
    if (!s) return WQE_ERR_PARAM;
    if (level >= WQE_SCHED_MAX_LEVELS) return WQE_ERR_PARAM;
    /* Store in an implicit field: use fastlane_level? No — deadline
       level is where promoted items go. We use level 0 by default. */
    (VOID)level;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — AQM stubs (no-op)
 *  AQM queue management was removed from the project. These entry points
 *  remain as no-ops so existing callers continue to compile; the
 *  WQE_AQM_KIND enum is still defined in wqe_types.h and may be recorded
 *  in cfg.
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedEnableAqm(WQE_SCHED *s, int enable) {
    /* No-op — AQM queue management was removed from the project. */
    if (!s) return WQE_ERR_PARAM;
    s->cfg.aqm_enabled = enable ? 1 : 0;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetAqmKind(WQE_SCHED *s, WQE_AQM_KIND kind) {
    /* No-op — just records the requested kind in cfg. The WQE_AQM_KIND
     * enum is still defined in wqe_types.h. */
    if (!s) return WQE_ERR_PARAM;
    s->cfg.aqm_kind = kind;
    return WQE_OK;
}

/* WqeSchedSetAqmCfg, WqeSchedAqmQueue, WqeSchedAqmQueues removed —
 * they referenced AQM config/queue types that no longer exist (the
 * underlying module was deleted from the project). Their declarations
 * were also removed from wqe_sched.h. */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Multi-line
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedEnableMultiLine(WQE_SCHED *s, uint32_t line_count) {
    if (!s || line_count == 0 || line_count > WQE_MAX_LINES)
        return WQE_ERR_PARAM;

    wqe_srw_excl(&s->lock);

    if (s->lines) {
        WqeFree(s->lines);
        s->lines = NULL;
    }

    s->lines = (SCHED_LINE *)WqeAllocZero(line_count * sizeof(SCHED_LINE));
    if (!s->lines) {
        wqe_srw_unexcl(&s->lock);
        return WQE_ERR_NOMEM;
    }

    for (uint32_t i = 0; i < line_count; i++) {
        s->lines[i].line_id = i;
        s->lines[i].weight = 1;
        s->lines[i].enabled = 1;
    }

    s->line_count = line_count;
    s->multiline_enabled = 1;

    wqe_srw_unexcl(&s->lock);
    return WQE_OK;
}

WQE_STATUS WqeSchedSetLineHint(WQE_SCHED *s, uint32_t line_id,
                                 uint32_t weight)
{
    if (!s || !s->lines || line_id >= s->line_count)
        return WQE_ERR_PARAM;
    s->lines[line_id].weight = weight;
    return WQE_OK;
}

int WqeSchedDequeueForLine(WQE_SCHED *s, uint32_t line_id,
                             WQE_SCHED_ITEM *out, WQE_TIME_MS now_ms)
{
    (VOID)line_id;
    /* Simple passthrough — line preference is honored on enqueue,
       but here we just dequeue normally. */
    return WqeSchedDequeue(s, out, now_ms);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeSchedGetStats(const WQE_SCHED *s, WQE_SCHED_STATS *out) {
    if (!s || !out) return;
    memset(out, 0, sizeof(*out));

    out->enqueued = s->st_enqueued;
    out->dequeued = s->st_dequeued;
    out->dropped_full = s->st_dropped_full;
    out->dropped_deadline = s->st_dropped_deadline;
    out->marked_ecn = s->st_marked_ecn;
    out->redirected = s->st_redirected;
    out->fastlane_served = s->st_fastlane_served;
    out->deadline_served = s->st_deadline_served;
    out->borrowed = s->st_borrowed;

    out->len_pkts = s->total_pkts;
    out->len_bytes = (uint32_t)s->total_bytes;
    out->peak_pkts = s->peak_pkts;
    out->peak_bytes = (uint32_t)s->peak_bytes;

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        out->len_per_level[i] = s->level[i].len_pkts;
        out->bytes_per_level[i] = (uint32_t)s->level[i].len_bytes;
        out->served_per_level[i] = s->level[i].dequeued;
        out->dropped_per_level[i] = s->level[i].dropped;
    }

    out->sojourn_avg_ms = s->sojourn_avg_ms;
    out->sojourn_max_ms = s->sojourn_max_ms;
    out->sojourn_last_ms = s->sojourn_last_ms;
    for (uint32_t i = 0; i < 16; i++) {
        out->sojourn_hist[i] = s->sojourn_hist[i];
    }

    out->rounds = s->rounds_served;
    out->packets_per_round = 0;

    out->deadline_active = s->deadline_count;
    out->deadline_missed = s->st_dropped_deadline;
    out->deadline_closest_ms = s->next_deadline_ms
                             ? (uint32_t)(s->next_deadline_ms -
                                          wqe_now_ms())
                             : 0;

    out->fastlane_len = s->fastlane_len;
    out->fastlane_pps = s->fastlane_pps;
    out->fastlane_peak = s->fastlane_peak;

    out->last_dequeue_ms = s->last_dequeue_ms;
    out->last_enqueue_ms = s->last_enqueue_ms;
    out->last_overflow_ms = s->last_overflow_ms;
}

VOID WqeSchedResetStats(WQE_SCHED *s) {
    if (!s) return;
    s->st_enqueued = 0;
    s->st_dequeued = 0;
    s->st_dropped_full = 0;
    s->st_dropped_deadline = 0;
    s->st_marked_ecn = 0;
    s->st_redirected = 0;
    s->st_fastlane_served = 0;
    s->st_deadline_served = 0;
    s->st_borrowed = 0;

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        s->level[i].enqueued = 0;
        s->level[i].dequeued = 0;
        s->level[i].dropped = 0;
        s->level[i].served_bytes = 0;
    }

    s->sojourn_avg_ms = 0;
    s->sojourn_max_ms = 0;
    s->sojourn_last_ms = 0;
    memset(s->sojourn_hist, 0, sizeof(s->sojourn_hist));

    s->rounds_served = 0;
}

VOID WqeSchedGetGlobalStats(WQE_SCHED_GLOBAL_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    if (!g_sched_reg.initialized) return;

    EnterCriticalSection(&g_sched_reg.lock);
    struct WQE_SCHED_S *s = g_sched_reg.head;
    while (s) {
        out->sched_count++;
        out->total_enqueued += s->st_enqueued;
        out->total_dequeued += s->st_dequeued;
        out->total_dropped += s->st_dropped_full + s->st_dropped_deadline;
        out->total_fastlane += s->st_fastlane_served;
        out->total_deadline += s->st_deadline_served;
        out->total_pkts_in_queues += s->total_pkts;
        out->total_bytes_in_queues += s->total_bytes;
        s = s->reg_next;
    }
    LeaveCriticalSection(&g_sched_reg.lock);
}

VOID WqeSchedResetGlobalStats(VOID) {
    if (!g_sched_reg.initialized) return;
    EnterCriticalSection(&g_sched_reg.lock);
    struct WQE_SCHED_S *s = g_sched_reg.head;
    while (s) {
        WqeSchedResetStats(s);
        s = s->reg_next;
    }
    LeaveCriticalSection(&g_sched_reg.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Runtime config
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSchedConfigure(WQE_SCHED *s, const WQE_SCHED_CFG_EX *cfg) {
    if (!s || !cfg) return WQE_ERR_PARAM;
    if (cfg->max_pkts && cfg->max_pkts != s->capacity_pkts) {
        return WQE_ERR_UNSUPPORTED;   /* capacity immutable */
    }

    wqe_srw_excl(&s->lock);
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        s->level[i].weight = cfg->level[i].weight;
        s->level[i].strict = cfg->level[i].strict;
        s->level[i].quantum = cfg->level[i].quantum;
        s->level[i].max_pkts = cfg->level[i].max_pkts;
        s->level[i].max_bytes = cfg->level[i].max_bytes;
    }
    s->cfg.kind = cfg->kind;
    s->cfg.fastlane_enabled = cfg->fastlane_enabled;
    s->cfg.fastlane_max_bytes = cfg->fastlane_max_bytes;
    s->cfg.fastlane_min_pps = cfg->fastlane_min_pps;
    s->cfg.deadline_enabled = cfg->deadline_enabled;
    s->cfg.deadline_slack_ms = cfg->deadline_slack_ms;
    s->flags = cfg->flags;
    wqe_srw_unexcl(&s->lock);
    return WQE_OK;
}

WQE_STATUS WqeSchedGetCfg(const WQE_SCHED *s, WQE_SCHED_CFG_EX *out) {
    if (!s || !out) return WQE_ERR_PARAM;
    *out = s->cfg;
    return WQE_OK;
}

WQE_STATUS WqeSchedSetKind(WQE_SCHED *s, WQE_SCHED_KIND kind) {
    if (!s) return WQE_ERR_PARAM;
    s->cfg.kind = kind;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Drain and send
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeSchedDrainAndSend(WQE_SCHED *s, WQE_TIME_MS now_ms,
                                uint32_t max,
                                WQE_SCHED_SEND_FN send_fn, void *user)
{
    if (!s || !send_fn || max == 0) return 0;

    WQE_SCHED_ITEM items[256];
    if (max > 256) max = 256;

    uint32_t n = WqeSchedDequeueBatch(s, items, max, now_ms);
    uint32_t sent = 0;

    for (uint32_t i = 0; i < n; i++) {
        int rc = send_fn(&items[i], user);
        WqeSchedPostSend(s, &items[i], now_ms);
        if (rc == 0) sent++;
    }
    return sent;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeSchedDumpState(const WQE_SCHED *s, WQE_LOG_LEVEL level,
                        const char *prefix)
{
    if (!s) return;
    const char *p = prefix ? prefix : "";

    WqeLog(level, "%sScheduler state:", p);
    WqeLog(level, "%s  kind=%d levels=%u", p, (int)s->cfg.kind,
            s->cfg.levels);
    WqeLog(level, "%s  capacity: %u pkts / %llu bytes",
            p, s->capacity_pkts, (unsigned long long)s->capacity_bytes);
    WqeLog(level, "%s  current: %u pkts / %llu bytes",
            p, s->total_pkts, (unsigned long long)s->total_bytes);
    WqeLog(level, "%s  fastlane: len=%u pps=%u peak=%u",
            p, s->fastlane_len, s->fastlane_pps, s->fastlane_peak);
    WqeLog(level, "%s  deadline: count=%u next=%llums",
            p, s->deadline_count,
            s->next_deadline_ms ? (uint32_t)(s->next_deadline_ms -
                                             wqe_now_ms()) : 0);
    WqeLog(level, "%s  enq=%llu deq=%llu drop_full=%llu drop_dl=%llu",
            p,
            (unsigned long long)s->st_enqueued,
            (unsigned long long)s->st_dequeued,
            (unsigned long long)s->st_dropped_full,
            (unsigned long long)s->st_dropped_deadline);
    WqeLog(level, "%s  sojourn: avg=%ums max=%ums last=%ums",
            p, s->sojourn_avg_ms, s->sojourn_max_ms, s->sojourn_last_ms);
}

VOID WqeSchedDumpLevels(const WQE_SCHED *s, WQE_LOG_LEVEL level) {
    if (!s) return;
    WqeLog(level, "Scheduler levels:");
    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        const SCHED_LEVEL_RT *L = &s->level[i];
        WqeLog(level,
                "  L%u: pkts=%u bytes=%llu weight=%u strict=%d "
                "quantum=%u deficit=%u",
                i, L->len_pkts, (unsigned long long)L->len_bytes,
                L->weight, L->strict, L->quantum, L->deficit);
    }
}

VOID WqeSchedDumpTopItems(const WQE_SCHED *s, WQE_LOG_LEVEL level,
                            uint32_t top_n)
{
    if (!s || top_n == 0) return;
    if (top_n > 32) top_n = 32;

    uint32_t shown = 0;
    WqeLog(level, "Scheduler top items:");

    if (s->fastlane_head && shown < top_n) {
        WqeLog(level, "  [fastlane] len=%u flow=0x%08X",
                s->fastlane_head->item.len,
                s->fastlane_head->item.flow_hash);
        shown++;
    }

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS && shown < top_n; i++) {
        SCHED_NODE *n = s->level[i].head;
        uint32_t cnt = 0;
        while (n && shown < top_n && cnt < 4) {
            WqeLog(level, "  [L%u] len=%u flow=0x%08X flags=0x%X",
                    i, n->item.len, n->item.flow_hash, n->item.flags);
            n = n->next;
            shown++;
            cnt++;
        }
    }
}

WQE_STATUS WqeSchedStatsToJson(const WQE_SCHED_STATS *st, char *buf,
                                 uint32_t buf_sz)
{
    if (!st || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"enqueued\":%llu,\"dequeued\":%llu,"
        "\"dropped_full\":%llu,\"dropped_deadline\":%llu,"
        "\"fastlane_served\":%llu,\"deadline_served\":%llu,"
        "\"len_pkts\":%u,\"len_bytes\":%u,"
        "\"peak_pkts\":%u,\"peak_bytes\":%u,"
        "\"sojourn_avg_ms\":%u,\"sojourn_max_ms\":%u,"
        "\"deadline_active\":%u,\"deadline_missed\":%u,"
        "\"fastlane_len\":%u,\"fastlane_pps\":%u,"
        "\"rounds\":%llu}",
        (unsigned long long)st->enqueued,
        (unsigned long long)st->dequeued,
        (unsigned long long)st->dropped_full,
        (unsigned long long)st->dropped_deadline,
        (unsigned long long)st->fastlane_served,
        (unsigned long long)st->deadline_served,
        st->len_pkts, st->len_bytes,
        st->peak_pkts, st->peak_bytes,
        st->sojourn_avg_ms, st->sojourn_max_ms,
        st->deadline_active, st->deadline_missed,
        st->fastlane_len, st->fastlane_pps,
        (unsigned long long)st->rounds);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeSchedStateToJson(const WQE_SCHED *s, char *buf,
                                 uint32_t buf_sz)
{
    if (!s || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "{\"kind\":%d,\"levels\":%u,\"capacity_pkts\":%u,"
        "\"total_pkts\":%u,\"total_bytes\":%llu,"
        "\"fastlane_len\":%u,\"deadline_count\":%u,"
        "\"active_levels\":%u,\"levels_data\":[",
        (int)s->cfg.kind, s->cfg.levels, s->capacity_pkts,
        s->total_pkts, (unsigned long long)s->total_bytes,
        s->fastlane_len, s->deadline_count,
        WqeSchedActiveLevels(s));
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    for (uint32_t i = 0; i < WQE_SCHED_MAX_LEVELS; i++) {
        const SCHED_LEVEL_RT *L = &s->level[i];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "%s{\"idx\":%u,\"pkts\":%u,\"weight\":%u,"
            "\"strict\":%d,\"deficit\":%u}",
            i == 0 ? "" : ",",
            i, L->len_pkts, L->weight, L->strict, L->deficit);
        if (n < 0) return WQE_ERR_OVERFLOW;
        pos += (uint32_t)n;
        if (pos + 64 >= buf_sz) break;
    }

    _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "]}");
    return WQE_OK;
}

WQE_STATUS WqeSchedExplainItem(const WQE_SCHED_ITEM *item, char *buf,
                                 uint32_t buf_sz)
{
    if (!item || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "Item: len=%u flow=0x%08X class=%u level=%u weight=%u "
        "flags=0x%X deadline_ms=%llu enqueue_ms=%llu",
        item->len, item->flow_hash, item->class_id,
        item->level, item->weight, item->flags,
        (unsigned long long)item->deadline_ms,
        (unsigned long long)item->enqueue_ms);
    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}