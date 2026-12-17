/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_sched.h
 *
 *  QoS Engine — Scheduler.
 *
 *  این فایل قلب زمان‌بندی بسته‌هاست. مسئول انتخاب این است که
 *  کدام بسته در چه زمانی ارسال شود. scheduler از چند لایه تشکیل شده:
 *
 *      Layer 1 — Priority tiers (8 سطح، از 0=highest)
 *      Layer 2 — DRR/WFQ بین classها در هر tier
 *      Layer 3 — Fast lane (بسته‌های کوچک بازی)
 *      Layer 4 — Deadline (VoIP / control)
 *      Layer 5 — AQM (per-class queue)
 *
 *  الگوریتم کلی انتخاب:
 *      1. اگر fast lane فعال است و بسته‌ی کوچک هست → priority صف
 *      2. Strict priority tiers از بالا به پایین
 *      3. داخل هر tier: DRR بین classها
 *      4. داخل هر class: AQM
 *      5. Deadline-first override اگر نزدیک به deadline است
 *
 *  حالت‌های scheduler:
 *      FIFO       — یک صف ساده
 *      STRICT     — strict priority بدون fairness
 *      DRR        — deficit round robin بین classها
 *      WFQ        — weighted fair queueing
 *      HTB        — hierarchical token bucket
 *      HYBRID     — ترکیب strict + DRR (پیش‌فرض)
 *
 *  نکات مهم:
 *      - scheduler نمی‌داند بسته چه پروتکلی است — class را از policy می‌گیرد
 *      - AQM مسئول drop/mark است؛ scheduler فقط انتخاب می‌کند
 *      - Fast lane برای اطمینان از latency بازی حتی وقتی صف پر است
 *      - Deadline برای VoIP حیاتی است
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_SCHED_H
#define WQE_SCHED_H

#include "wqe_types.h"
#include "wqe_config.h"
/* wqe_aqm.h removed from project — AQM_* types/functions no longer exist.
 * The scheduler config struct still carries WQE_AQM_KIND (an enum from
 * wqe_types.h) so users can remember which AQM they wanted, but the
 * actual queue/state is gone. */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Priority levels ─── */
#define WQE_SCHED_MAX_LEVELS        WQE_MAX_SCHED_LEVELS       /* 8 */
#define WQE_SCHED_LEVEL_HIGHEST     0
#define WQE_SCHED_LEVEL_LOWEST      (WQE_SCHED_MAX_LEVELS - 1)

/* ─── Default weights per level ─── */
#define WQE_SCHED_DEFAULT_WEIGHTS   { 128, 64, 32, 16, 8, 4, 2, 1 }

/* ─── Scheduler capacity ─── */
#define WQE_SCHED_MAX_PACKETS       131072
#define WQE_SCHED_DEFAULT_PACKETS   65536
#define WQE_SCHED_MAX_BYTES         (256ULL * 1024 * 1024)
#define WQE_SCHED_DEFAULT_BYTES     (128ULL * 1024 * 1024)

/* ─── Batch sizes ─── */
#define WQE_SCHED_DEFAULT_DRAIN_BATCH  64
#define WQE_SCHED_MAX_DRAIN_BATCH      256

/* ─── Fast lane ─── */
#define WQE_SCHED_FASTLANE_MAX_BYTES   256
#define WQE_SCHED_FASTLANE_MIN_PPS     20
#define WQE_SCHED_FASTLANE_HISTORY_MS  1000

/* ─── Deadline ─── */
#define WQE_SCHED_DEADLINE_SLACK_MS    5
#define WQE_SCHED_MAX_DEADLINE_MS      100

/* ─── DRR ─── */
#define WQE_SCHED_MIN_QUANTUM          256
#define WQE_SCHED_MAX_QUANTUM          65536
#define WQE_SCHED_DEFAULT_QUANTUM      1514

/* ─── FQ / DRR deficit ceiling ───
 * Used by wqe_sched.c when capping accumulated deficit so a starved
 * level can't accumulate unbounded credit. */
#define WQE_FQ_MAX_DEFICIT_BYTES       (4u * 1024 * 1024)    /* 4 MB */

/* ─── Flags ─── */
#define WQE_SCHED_F_INITIALIZED        (1u << 0)
#define WQE_SCHED_F_FAST_LANE_ENABLED  (1u << 1)
#define WQE_SCHED_F_DEADLINE_ENABLED   (1u << 2)
#define WQE_SCHED_F_STRICT_TOP_LEVEL   (1u << 3)  /* top level strict */
#define WQE_SCHED_F_BORROW_ENABLED     (1u << 4)  /* allow borrowing */
#define WQE_SCHED_F_HIERARCHICAL       (1u << 5)
#define WQE_SCHED_F_DROP_ON_OVERFLOW    (1u << 6)
#define WQE_SCHED_F_ECN_ON_OVERFLOW     (1u << 7)

/* ─── Item flags (per packet) ─── */
#define WQE_SCHED_ITEM_F_FASTLANE      (1u << 0)
#define WQE_SCHED_ITEM_F_DEADLINE      (1u << 1)
#define WQE_SCHED_ITEM_F_STRICT        (1u << 2)
#define WQE_SCHED_ITEM_F_BORROWED     (1u << 3)
#define WQE_SCHED_ITEM_F_RETRY         (1u << 4)
#define WQE_SCHED_ITEM_F_REDIRECTED    (1u << 5)
#define WQE_SCHED_ITEM_F_BURST_AWARE   (1u << 6)  /* drop me if game levels are non-empty */

/* ─── Result codes ─── */
#define WQE_SCHED_RC_OK                0
#define WQE_SCHED_RC_EMPTY             1
#define WQE_SCHED_RC_DROP              2
#define WQE_SCHED_RC_MARK              3
#define WQE_SCHED_RC_REDIRECT          4
#define WQE_SCHED_RC_NOT_READY         5
#define WQE_SCHED_RC_ERR              -1

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Scheduled item
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * A scheduled item is a reference to a packet plus scheduling metadata.
 * The scheduler does NOT own the packet buffer — the caller does.
 *
 * item.opaque is passed back on dequeue; scheduler never inspects it.
 */

typedef struct WQE_SCHED_ITEM_S {
    /* ─── Opaque packet reference (owned by caller) ─── */
    void       *opaque;

    /* ─── Metadata ─── */
    uint32_t    len;                /* wire length */
    uint32_t    flow_hash;          /* 5-tuple hash */
    uint16_t    class_id;           /* WQE_CLASS */
    uint16_t    priority;           /* 0..7, 0 = highest */

    /* ─── Scheduling ─── */
    uint32_t    level;              /* target tier */
    uint32_t    weight;             /* relative weight within tier */
    uint32_t    quantum;            /* DRR quantum (0 = default) */
    uint32_t    flags;              /* WQE_SCHED_ITEM_F_* */

    /* ─── Timing ─── */
    WQE_TIME_MS enqueue_ms;         /* when enqueued */
    WQE_TIME_MS deadline_ms;        /* absolute deadline (0 = none) */
    WQE_TIME_MS earliest_tx_ms;     /* earliest allowed transmit (pacing) */

    /* ─── Routing ─── */
    uint32_t    line_id;            /* preferred egress line */
    uint32_t    line_fallback;      /* fallback line */

    /* ─── ECN ─── */
    uint8_t     ecn;                /* current ECN bits */
    uint8_t     dscp;               /* DSCP value (informational) */
    uint8_t     drop_burst_aware;   /* 1 = drop if game levels non-empty */
    uint8_t     _pad[1];

    /* ─── Burst budget (used when drop_burst_aware is set) ─── */
    uint32_t    burst_cap;           /* max packets per burst (0 = unlimited) */

    /* PATCH 14+15+16 — per-item shaping.
     * Previously rule.burst, rule.cir_kbps, rule.pir_kbps, rule.tcm_mode,
     * rule.cbs_bytes, rule.pbs_bytes were parsed from INI but the shaper
     * module that would have honored them was deleted from the project.
     * We now ship a tiny inline token-bucket in WQE_SCHED_ITEM so the
     * scheduler itself can drop/mark items that exceed their CIR/PIR.
     * This is per-item state because the bucket level is per-flow in
     * practice, but for simplicity we let the caller (wqe_core.c)
     * maintain the flow-side bucket and write the "tokens remaining"
     * snapshot here at enqueue time. */
    uint32_t    cir_kbps;            /* committed information rate (0 = none) */
    uint32_t    pir_kbps;            /* peak information rate (0 = none) */
    uint32_t    burst_bytes;          /* burst allowance for shaper (bytes) */
    uint32_t    burst_pkts;           /* PATCH 14: burst allowance (packets, 0 = none) */
    uint8_t     tcm_mode;            /* 0=off 1=srtcm 2=trtcm */
    uint8_t     _pad_shape[3];
} WQE_SCHED_ITEM;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Scheduler statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCHED_STATS_S {
    /* ─── Global counters ─── */
    uint64_t  enqueued;
    uint64_t  dequeued;
    uint64_t  dropped_full;
    uint64_t  dropped_deadline;
    uint64_t  marked_ecn;
    uint64_t  redirected;
    uint64_t  fastlane_served;
    uint64_t  deadline_served;
    uint64_t  borrowed;

    /* ─── Current state ─── */
    uint32_t  len_pkts;
    uint32_t  len_bytes;
    uint32_t  peak_pkts;
    uint32_t  peak_bytes;
    uint32_t  len_per_level[WQE_SCHED_MAX_LEVELS];
    uint32_t  bytes_per_level[WQE_SCHED_MAX_LEVELS];

    /* ─── Latency (enqueue → dequeue) ─── */
    uint32_t  sojourn_avg_ms;
    uint32_t  sojourn_max_ms;
    uint32_t  sojourn_p95_ms;
    uint32_t  sojourn_last_ms;
    uint32_t  sojourn_hist[16];

    /* ─── DRR / rounds ─── */
    uint64_t  rounds;
    uint64_t  packets_per_round;

    /* ─── Deadline ─── */
    uint32_t  deadline_active;
    uint32_t  deadline_missed;
    uint32_t  deadline_closest_ms;

    /* ─── Per-level counters ─── */
    uint64_t  served_per_level[WQE_SCHED_MAX_LEVELS];
    uint64_t  dropped_per_level[WQE_SCHED_MAX_LEVELS];

    /* ─── Fast lane ─── */
    uint32_t  fastlane_len;
    uint32_t  fastlane_pps;
    uint32_t  fastlane_peak;

    /* ─── Timing ─── */
    WQE_TIME_MS last_dequeue_ms;
    WQE_TIME_MS last_enqueue_ms;
    WQE_TIME_MS last_overflow_ms;
} WQE_SCHED_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Per-level configuration
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCHED_LEVEL_CFG_S {
    uint32_t  weight;               /* DRR weight */
    int       strict;               /* 1 = strict priority */
    uint32_t  max_pkts;             /* 0 = unlimited */
    uint64_t  max_bytes;            /* 0 = unlimited */
    uint32_t  quantum;              /* DRR quantum */
    uint32_t  max_flows;            /* FQ slots for this level */
    WQE_AQM_KIND aqm_kind;          /* 0 = inherit global */
} WQE_SCHED_LEVEL_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Scheduler configuration
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCHED_CFG_EX_S {
    /* ─── Core ─── */
    WQE_SCHED_KIND  kind;
    uint32_t        levels;
    uint32_t        max_pkts;
    uint64_t        max_bytes;
    uint32_t        drain_batch;
    uint32_t        flags;

    /* ─── Per-level ─── */
    WQE_SCHED_LEVEL_CFG level[WQE_SCHED_MAX_LEVELS];

    /* ─── Fast lane ─── */
    uint32_t        fastlane_max_bytes;
    uint32_t        fastlane_min_pps;
    uint32_t        fastlane_level;         /* which level to use */
    int             fastlane_enabled;

    /* ─── Deadline ─── */
    int             deadline_enabled;
    uint32_t        deadline_slack_ms;
    uint32_t        deadline_max_ms;

    /* ─── DRR ─── */
    uint32_t        default_quantum;

    /* ─── AQM binding ─── */
    int             aqm_enabled;
    WQE_AQM_KIND    aqm_kind;
    /* WQE_AQM_CFG aqm_cfg removed — wqe_aqm.h was deleted from the project.
     * aqm_kind above is kept (it's just an enum) so config files can still
     * specify "codel" / "fq_codel" / etc. without errors, but the
     * parameters that used to live in aqm_cfg are gone. */

    /* ─── Backpressure ─── */
    int             drop_on_overflow;
    int             ecn_on_overflow;
} WQE_SCHED_CFG_EX;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Opaque handles
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCHED_S WQE_SCHED;
typedef struct WQE_SCHED_LEVEL_S WQE_SCHED_LEVEL;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeSchedInit(void);
VOID        WqeSchedShutdown(void);

/*
 * Create a scheduler with config.
 *   cfg : full config; NULL = use defaults
 */
WQE_SCHED  *WqeSchedCreate(const WQE_SCHED_CFG_EX *cfg);

/*
 * Create with a simple config (uses legacy WQE_SCHED_CFG).
 */
WQE_SCHED  *WqeSchedCreateSimple(const WQE_SCHED_CFG *cfg);

VOID        WqeSchedDestroy(WQE_SCHED *s);

/*
 * Reset scheduler (empty queues, keep config).
 */
WQE_STATUS  WqeSchedReset(WQE_SCHED *s);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Enqueue / Dequeue
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Enqueue an item.
 *
 *   s      : scheduler
 *   item   : item (must be initialized; opaque is caller's)
 *   out_rc : optional; receives WQE_SCHED_RC_*
 *
 * Returns WQE_OK on success, error code on failure.
 * On success, ownership of `item` passes to the scheduler until dequeued.
 * The caller retains ownership of item->opaque.
 */
WQE_STATUS  WqeSchedEnqueue(WQE_SCHED *s, const WQE_SCHED_ITEM *item,
                              int *out_rc);

/*
 * Dequeue the next item selected by the scheduler.
 *
 *   s      : scheduler
 *   out    : filled on success
 *   now_ms : current time (for deadline / pacing decisions)
 *
 * Returns WQE_SCHED_RC_OK on success.
 * Returns WQE_SCHED_RC_EMPTY if no eligible item.
 * Returns WQE_SCHED_RC_NOT_READY if next item is pacing-limited.
 */
int         WqeSchedDequeue(WQE_SCHED *s, WQE_SCHED_ITEM *out,
                              WQE_TIME_MS now_ms);

/*
 * Peek the next item without removing.
 */
int         WqeSchedPeek(WQE_SCHED *s, WQE_SCHED_ITEM *out,
                           WQE_TIME_MS now_ms);

/*
 * Batch dequeue: fills up to `max` items.
 * Returns number of items dequeued (0 if empty).
 */
uint32_t    WqeSchedDequeueBatch(WQE_SCHED *s, WQE_SCHED_ITEM *out,
                                   uint32_t max, WQE_TIME_MS now_ms);

/*
 * After sending a dequeued item, call this to finalize accounting.
 * (Required only if scheduler uses post-dequeue hooks like CoDel).
 */
VOID        WqeSchedPostSend(WQE_SCHED *s, const WQE_SCHED_ITEM *item,
                               WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Tick
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Periodic tick (recommended: every 1-10 ms).
 *   - advances DRR rounds
 *   - checks deadline violations
 *   - updates fast lane PPS
 *   - ticks bound AQM queues
 */
VOID        WqeSchedTick(WQE_SCHED *s, WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — State queries
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int WqeSchedIsEmpty(const WQE_SCHED *s);
uint32_t    WqeSchedLenPkts(const WQE_SCHED *s);
uint64_t    WqeSchedLenBytes(const WQE_SCHED *s);
uint32_t    WqeSchedLenPerLevel(const WQE_SCHED *s, uint32_t level);
uint32_t    WqeSchedActiveLevels(const WQE_SCHED *s);

/*
 * Number of items with a deadline within N ms.
 */
uint32_t    WqeSchedDeadlineCount(const WQE_SCHED *s, WQE_TIME_MS now_ms,
                                    uint32_t within_ms);

/*
 * Time until next deadline (ms), or UINT32_MAX if none.
 */
uint32_t    WqeSchedTimeToDeadline(const WQE_SCHED *s, WQE_TIME_MS now_ms);

/*
 * Time until next eligible packet (pacing), ms. 0 if immediately eligible.
 */
uint32_t    WqeSchedTimeToNext(const WQE_SCHED *s, WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Per-level API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Set per-level weight and strict flag.
 */
WQE_STATUS  WqeSchedSetLevelWeight(WQE_SCHED *s, uint32_t level,
                                     uint32_t weight);
WQE_STATUS  WqeSchedSetLevelStrict(WQE_SCHED *s, uint32_t level,
                                     int strict);
WQE_STATUS  WqeSchedSetLevelLimit(WQE_SCHED *s, uint32_t level,
                                    uint32_t max_pkts, uint64_t max_bytes);
WQE_STATUS  WqeSchedSetLevelQuantum(WQE_SCHED *s, uint32_t level,
                                      uint32_t quantum);

WQE_STATUS  WqeSchedGetLevelWeight(const WQE_SCHED *s, uint32_t level,
                                     uint32_t *out);
WQE_STATUS  WqeSchedGetLevelStrict(const WQE_SCHED *s, uint32_t level,
                                     int *out);

/*
 * Drain all items from a level (used to abort or reclassify).
 * Calls `free_fn` for each item if provided.
 */
typedef void (*WQE_SCHED_ITEM_FN)(const WQE_SCHED_ITEM *item, void *user);
uint32_t    WqeSchedDrainLevel(WQE_SCHED *s, uint32_t level,
                                 WQE_SCHED_ITEM_FN fn, void *user);

/*
 * Drain entire scheduler.
 */
uint32_t    WqeSchedDrain(WQE_SCHED *s, WQE_SCHED_ITEM_FN fn, void *user);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Fast lane
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Enable / disable fast lane.
 */
WQE_STATUS  WqeSchedSetFastLane(WQE_SCHED *s, int enabled);

/*
 * Configure fast lane.
 *   max_bytes : packets larger than this don't get fast-laned
 *   min_pps   : minimum observed PPS to consider fast lane
 *   level     : priority level to use (default 0)
 */
WQE_STATUS  WqeSchedConfigFastLane(WQE_SCHED *s, uint32_t max_bytes,
                                     uint32_t min_pps, uint32_t level);

/*
 * Check if an item qualifies for fast lane.
 */
int         WqeSchedIsFastLaneEligible(const WQE_SCHED *s,
                                         const WQE_SCHED_ITEM *item);

/*
 * Current fast-lane PPS (packets per second).
 */
uint32_t    WqeSchedFastLanePps(const WQE_SCHED *s);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Deadline scheduling
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Enable / disable deadline scheduling.
 */
WQE_STATUS  WqeSchedSetDeadlineEnabled(WQE_SCHED *s, int enabled);

/*
 * Set deadline slack (ms). Items are considered "due" when
 * now_ms + slack >= deadline.
 */
WQE_STATUS  WqeSchedSetDeadlineSlack(WQE_SCHED *s, uint32_t slack_ms);

/*
 * Configure deadline level (which level to promote due items to).
 */
WQE_STATUS  WqeSchedSetDeadlineLevel(WQE_SCHED *s, uint32_t level);

/*
 * Force-promote items whose deadlines are within N ms.
 * Returns number promoted.
 */
uint32_t    WqeSchedPromoteDue(WQE_SCHED *s, WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — AQM binding
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Enable/disable AQM per scheduler. (AQm queue management itself was
 * removed from the project — these calls are no-ops now, kept only so
 * callers don't break the build.)
 */
WQE_STATUS  WqeSchedEnableAqm(WQE_SCHED *s, int enable);
WQE_STATUS  WqeSchedSetAqmKind(WQE_SCHED *s, WQE_AQM_KIND kind);
/* WqeSchedSetAqmCfg removed — WQE_AQM_CFG no longer exists. */

/* WqeSchedAqmQueue / WqeSchedAqmQueues removed — they returned
 * WQE_AQM_QUEUE* which no longer exists. Callers that wanted a
 * per-level queue should now talk to the scheduler directly. */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Multi-line integration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * If using multi-WAN, scheduler can route each item to a line.
 * The scheduler itself doesn't do line selection — it just records
 * the preferred line and the caller (line.c) resolves it.
 *
 * These helpers let the scheduler hold per-line sub-queues.
 */
WQE_STATUS  WqeSchedEnableMultiLine(WQE_SCHED *s, uint32_t line_count);
WQE_STATUS  WqeSchedSetLineHint(WQE_SCHED *s, uint32_t line_id,
                                  uint32_t weight);

/*
 * Dequeue for a specific line. Returns 0 on success.
 */
int         WqeSchedDequeueForLine(WQE_SCHED *s, uint32_t line_id,
                                     WQE_SCHED_ITEM *out,
                                     WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeSchedGetStats(const WQE_SCHED *s, WQE_SCHED_STATS *out);
VOID        WqeSchedResetStats(WQE_SCHED *s);

/*
 * Global (process-wide) scheduler stats, aggregated over all instances.
 */
typedef struct WQE_SCHED_GLOBAL_STATS_S {
    uint32_t  sched_count;
    uint64_t  total_enqueued;
    uint64_t  total_dequeued;
    uint64_t  total_dropped;
    uint64_t  total_fastlane;
    uint64_t  total_deadline;
    uint32_t  total_pkts_in_queues;
    uint64_t  total_bytes_in_queues;
} WQE_SCHED_GLOBAL_STATS;

VOID        WqeSchedGetGlobalStats(WQE_SCHED_GLOBAL_STATS *out);
VOID        WqeSchedResetGlobalStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Runtime configuration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Apply a new config to a live scheduler.
 * Only a subset of fields are changeable (level weights, strict flags,
 * fast lane, deadline). Capacity changes are rejected.
 */
WQE_STATUS  WqeSchedConfigure(WQE_SCHED *s, const WQE_SCHED_CFG_EX *cfg);

/*
 * Get current config (snapshot).
 */
WQE_STATUS  WqeSchedGetCfg(const WQE_SCHED *s, WQE_SCHED_CFG_EX *out);

/*
 * Hot-swap scheduler kind (e.g., DRR → HYBRID) without dropping items.
 * Only allowed if item format is compatible.
 */
WQE_STATUS  WqeSchedSetKind(WQE_SCHED *s, WQE_SCHED_KIND kind);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Algorithmic helpers (exposed for tests)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Select next level to serve based on strict priority + DRR weights.
 * Returns -1 if no level has items.
 *
 * Used internally; exposed for testing.
 */
int32_t     WqeSchedSelectLevel(WQE_SCHED *s, WQE_TIME_MS now_ms);

/*
 * Update DRR deficits after serving a level.
 */
VOID        WqeSchedUpdateDeficit(WQE_SCHED *s, uint32_t level,
                                    uint32_t bytes_served);

/*
 * DRR deficit helper.
 */
uint32_t    WqeSchedDeficit(uint32_t deficit, uint32_t quantum,
                              uint32_t packet_len);

/*
 * Weighted round-robin selection helper.
 *   weights : array of weights (n entries)
 *   n       : count
 *   offset  : pointer to persistent round counter (in/out)
 * Returns selected index, or -1 if all zero.
 */
int         WqeSchedWeightedRR(const uint32_t *weights, uint32_t n,
                                 uint32_t *offset);

/*
 * Compute effective weight for a level given current load.
 * Used when borrowing is enabled.
 */
uint32_t    WqeSchedEffectiveWeight(const WQE_SCHED *s, uint32_t level,
                                      WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeSchedDumpState(const WQE_SCHED *s, WQE_LOG_LEVEL level,
                                const char *prefix);

VOID        WqeSchedDumpLevels(const WQE_SCHED *s, WQE_LOG_LEVEL level);

VOID        WqeSchedDumpTopItems(const WQE_SCHED *s, WQE_LOG_LEVEL level,
                                   uint32_t top_n);

WQE_STATUS  WqeSchedStatsToJson(const WQE_SCHED_STATS *st, char *buf,
                                  uint32_t buf_sz);

WQE_STATUS  WqeSchedStateToJson(const WQE_SCHED *s, char *buf,
                                  uint32_t buf_sz);

/*
 * Explain why an item was enqueued at a certain level.
 */
WQE_STATUS  WqeSchedExplainItem(const WQE_SCHED_ITEM *item, char *buf,
                                  uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Default configuration
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeSchedDefaultCfg(WQE_SCHED_CFG_EX *out);
VOID        WqeSchedDefaultCfgSimple(WQE_SCHED_CFG *out);

/*
 * Preset configurations.
 */
VOID        WqeSchedPresetGaming(WQE_SCHED_CFG_EX *out);
VOID        WqeSchedPresetStreaming(WQE_SCHED_CFG_EX *out);
VOID        WqeSchedPresetBalanced(WQE_SCHED_CFG_EX *out);
VOID        WqeSchedPresetLowLatency(WQE_SCHED_CFG_EX *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_sched_rc_ok(int rc) {
    return rc == WQE_SCHED_RC_OK;
}
WQE_INLINE int wqe_sched_rc_empty(int rc) {
    return rc == WQE_SCHED_RC_EMPTY;
}
WQE_INLINE int wqe_sched_rc_not_ready(int rc) {
    return rc == WQE_SCHED_RC_NOT_READY;
}
WQE_INLINE int wqe_sched_rc_drop(int rc) {
    return rc == WQE_SCHED_RC_DROP;
}

WQE_INLINE int wqe_sched_item_is_fastlane(const WQE_SCHED_ITEM *item) {
    return (item->flags & WQE_SCHED_ITEM_F_FASTLANE) != 0;
}
WQE_INLINE int wqe_sched_item_is_deadline(const WQE_SCHED_ITEM *item) {
    return (item->flags & WQE_SCHED_ITEM_F_DEADLINE) != 0;
}
WQE_INLINE int wqe_sched_item_has_deadline(const WQE_SCHED_ITEM *item) {
    return item->deadline_ms != 0;
}
WQE_INLINE int wqe_sched_item_is_strict(const WQE_SCHED_ITEM *item) {
    return (item->flags & WQE_SCHED_ITEM_F_STRICT) != 0;
}

WQE_INLINE WQE_TIME_MS wqe_sched_item_sojourn_ms(const WQE_SCHED_ITEM *item,
                                                   WQE_TIME_MS now_ms) {
    if (now_ms <= item->enqueue_ms) return 0;
    return now_ms - item->enqueue_ms;
}

WQE_INLINE int wqe_sched_item_due(const WQE_SCHED_ITEM *item,
                                    WQE_TIME_MS now_ms,
                                    uint32_t slack_ms) {
    if (item->deadline_ms == 0) return 0;
    return (now_ms + slack_ms) >= item->deadline_ms;
}

WQE_INLINE int wqe_sched_item_overdue(const WQE_SCHED_ITEM *item,
                                        WQE_TIME_MS now_ms) {
    if (item->deadline_ms == 0) return 0;
    return now_ms > item->deadline_ms;
}

WQE_INLINE int wqe_sched_item_pacing_ready(const WQE_SCHED_ITEM *item,
                                             WQE_TIME_MS now_ms) {
    return now_ms >= item->earliest_tx_ms;
}

WQE_INLINE uint32_t wqe_sched_level_of_priority(uint32_t priority) {
    /* priority 0..7 → level 0..7 (same order) */
    if (priority >= WQE_SCHED_MAX_LEVELS) return WQE_SCHED_LEVEL_LOWEST;
    return priority;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Integration with core
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * The main process loop calls these in order:
 *   1. WqeSchedEnqueue for each incoming packet that needs queuing
 *   2. WqeSchedTick periodically
 *   3. WqeSchedDequeue in a drain loop
 *   4. WqeSchedPostSend after each send
 *
 * For simplicity, a helper can do drain + send:
 */
typedef int (*WQE_SCHED_SEND_FN)(const WQE_SCHED_ITEM *item, void *user);

/*
 * Drain and send up to `max` items.
 * Returns number sent.
 */
uint32_t    WqeSchedDrainAndSend(WQE_SCHED *s, WQE_TIME_MS now_ms,
                                   uint32_t max,
                                   WQE_SCHED_SEND_FN send_fn, void *user);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 23 — Scheduler registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeSchedRegistryAdd(WQE_SCHED *s);
VOID        WqeSchedRegistryRemove(WQE_SCHED *s);

typedef int (*WQE_SCHED_ITER_FN)(WQE_SCHED *s, void *user);
uint32_t    WqeSchedRegistryIterate(WQE_SCHED_ITER_FN fn, void *user);
uint32_t    WqeSchedRegistryCount(VOID);

/*
 * Tick all registered schedulers.
 */
VOID        WqeSchedTickAll(WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_sched.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_SCHED_H */