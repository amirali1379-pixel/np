/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_stats.h
 *
 *  QoS Engine — Statistics and observability.
 *
 *  این فایل مسئول جمع‌آوری، ذخیره، و export کردن آمار از همه‌ی بخش‌های
 *  QoS Engine است. هدف: دید کامل به عملکرد سیستم برای debugging و tuning.
 *
 *  قابلیت‌ها:
 *
 *      1. Global counters
 *         - packets processed / dropped / duplicated / modified
 *         - total bytes in/out
 *         - active flows / rules / queues
 *
 *      2. Per-rule stats
 *         - matched / dropped / queued / modified
 *         - bytes matched
 *         - pps / bps per rule
 *
 *      3. Per-class stats
 *         - packets / bytes per class
 *         - latency avg / p95 / max
 *
 *      4. Per-line stats (aggregated from wqe_line)
 *
 *      5. Histograms
 *         - packet size distribution
 *         - sojourn time (queue latency)
 *         - RTT distribution
 *         - jitter distribution
 *
 *      6. Time series (rolling windows)
 *         - 60s / 5m / 1h windows
 *         - pps / bps / drops over time
 *
 *      7. Export formats
 *         - JSON
 *         - Prometheus
 *         - CSV
 *         - stdout (for debugging)
 *
 *      8. Trace (recent events)
 *         - packet path through system
 *         - rule match trail
 *         - action decision
 *
 *      9. Aggregation
 *         - merge across threads
 *         - merge across engines
 *
 *  نکات مهم:
 *      - همه‌ی counters atomic (بدون lock در hot path)
 *      - snapshot API برای read consistency
 *      - export غیر-blocking
 *      - ring buffer برای time series
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_STATS_H
#define WQE_STATS_H

#include "wqe_types.h"
#include "wqe_util.h"   /* WQE_SRW_LOCK, wqe_srw_* (used by struct WQE_STATS_S) */
#include "wqe_config.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Histogram ─── */
#define WQE_HIST_DEFAULT_BUCKETS       16
#define WQE_HIST_MAX_BUCKETS           32
#define WQE_HIST_PKT_SIZE_LO           0
#define WQE_HIST_PKT_SIZE_HI           1500
#define WQE_HIST_SOJOUN_LO             0
#define WQE_HIST_SOJOUN_HI             500      /* ms */
#define WQE_HIST_RTT_LO                0
#define WQE_HIST_RTT_HI                500      /* ms */
#define WQE_HIST_JITTER_LO             0
#define WQE_HIST_JITTER_HI             100      /* ms */

/* ─── Time series ─── */
#define WQE_TS_MAX_SLOTS               3600     /* 1 hour at 1 Hz */
#define WQE_TS_DEFAULT_RESOLUTION_MS   1000     /* 1 s */

/* ─── Trace ─── */
#define WQE_TRACE_MAX_ENTRIES          4096
#define WQE_TRACE_ENTRY_MAX_HINTS      8

/* ─── Global stats snapshot size ─── */
#define WQE_STATS_MAX_RULES            WQE_MAX_RULES
#define WQE_STATS_MAX_CLASSES          WQE_MAX_CLASSES
#define WQE_STATS_MAX_LINES            WQE_MAX_LINES

/* ─── Windows ─── */
#define WQE_WINDOW_INSTANT             0
#define WQE_WINDOW_1S                  1
#define WQE_WINDOW_10S                 2
#define WQE_WINDOW_60S                 3
#define WQE_WINDOW_5M                  4
#define WQE_WINDOW_15M                 5
#define WQE_WINDOW_1H                  6
#define WQE_WINDOW_MAX                 7

/* ─── Export formats ─── */
#define WQE_EXPORT_NONE                0
#define WQE_EXPORT_JSON                1
#define WQE_EXPORT_PROMETHEUS          2
#define WQE_EXPORT_CSV                 3
#define WQE_EXPORT_STDOUT              4

/* ─── Flags ─── */
#define WQE_STATS_F_INITIALIZED        (1u << 0)
#define WQE_STATS_F_ENABLED            (1u << 1)
#define WQE_STATS_F_PER_RULE           (1u << 2)
#define WQE_STATS_F_PER_CLASS          (1u << 3)
#define WQE_STATS_F_PER_LINE           (1u << 4)
#define WQE_STATS_F_PER_FLOW           (1u << 5)
#define WQE_STATS_F_HISTOGRAMS         (1u << 6)
#define WQE_STATS_F_TIME_SERIES        (1u << 7)
#define WQE_STATS_F_TRACE              (1u << 8)
#define WQE_STATS_F_EXPORT_ENABLED     (1u << 9)
#define WQE_STATS_F_LOW_OVERHEAD       (1u << 10)  /* only essential counters */

/* ─── Result codes ─── */
#define WQE_STATS_RC_OK                0
#define WQE_STATS_RC_EMPTY             1
#define WQE_STATS_RC_NOT_READY         2
#define WQE_STATS_RC_ERR              -1

/* ─── Event kinds (for trace) ─── */
#define WQE_TRACE_EV_PACKET_IN         0
#define WQE_TRACE_EV_PARSED            1
#define WQE_TRACE_EV_FLOW_HIT          2
#define WQE_TRACE_EV_CLASSIFIED        3
#define WQE_TRACE_EV_RULE_MATCHED      4
#define WQE_TRACE_EV_ACTION_CHOSEN     5
#define WQE_TRACE_EV_SCHEDULED         6
#define WQE_TRACE_EV_SHAPED            7
#define WQE_TRACE_EV_PACED             8
#define WQE_TRACE_EV_LINE_SELECTED     9
#define WQE_TRACE_EV_MODIFIED         10
#define WQE_TRACE_EV_DROPPED          11
#define WQE_TRACE_EV_QUEUED           12
#define WQE_TRACE_EV_SENT             13
#define WQE_TRACE_EV_ERROR            14
#define WQE_TRACE_EV_MAX              15

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Histogram
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STATS_HIST_S {
    uint32_t  bucket_count;
    uint32_t  bucket_edges[WQE_HIST_MAX_BUCKETS + 1];   /* edges[i] <= v < edges[i+1] */
    uint64_t  buckets[WQE_HIST_MAX_BUCKETS];
    uint64_t  total;
    uint64_t  sum;
    uint32_t  min;
    uint32_t  max;
    uint32_t  p50;
    uint32_t  p95;
    uint32_t  p99;
    uint32_t  _pad;
} WQE_STATS_HIST;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Global counters
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STATS_GLOBAL_S {
    /* ─── Packets ─── */
    volatile LONG64  packets_in;
    volatile LONG64  packets_parsed;
    volatile LONG64  packets_modified;
    volatile LONG64  packets_dropped;
    volatile LONG64  packets_blocked;
    volatile LONG64  packets_duplicated;
    volatile LONG64  packets_queued;
    volatile LONG64  packets_sent;
    volatile LONG64  packets_redirected;
    volatile LONG64  packets_reordered;
    volatile LONG64  packets_corrupted;
    volatile LONG64  packets_sampled_drop;

    /* ─── Bytes ─── */
    volatile LONG64  bytes_in;
    volatile LONG64  bytes_out;
    volatile LONG64  bytes_dropped;
    volatile LONG64  bytes_duplicated;

    /* ─── Active ─── */
    volatile LONG    flows_active;
    volatile LONG    flows_created;
    volatile LONG    flows_expired;
    volatile LONG    rules_active;
    volatile LONG    queues_active;
    volatile LONG    lines_active;

    /* ─── Time ─── */
    WQE_TIME_MS      start_ms;
    WQE_TIME_MS      last_reset_ms;
    WQE_TIME_MS      last_packet_ms;
} WQE_STATS_GLOBAL;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Per-rule stats
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STATS_RULE_S {
    uint32_t         rule_id;
    char             name[WQE_MAX_RULE_NAME];
    WQE_CLASS        cls;
    uint32_t         enabled;
    uint32_t         priority;

    /* ─── Matches ─── */
    uint64_t         matched;
    uint64_t         dropped;
    uint64_t         blocked;
    uint64_t         duplicated;
    uint64_t         queued;
    uint64_t         modified;
    uint64_t         reordered;
    uint64_t         corrupted;
    uint64_t         shaped;
    uint64_t         sampled_drop;

    /* ─── Bytes ─── */
    uint64_t         bytes_matched;
    uint64_t         bytes_dropped;

    /* ─── Rates (last window) ─── */
    uint32_t         pps;
    uint32_t         bps;
    uint32_t         pps_peak;
    uint32_t         bps_peak;

    /* ─── Timing ─── */
    WQE_TIME_MS      last_match_ms;
    uint64_t         total_eval_us;
    uint64_t         avg_eval_us;
} WQE_STATS_RULE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Per-class stats
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STATS_CLASS_S {
    WQE_CLASS        cls;
    char             name[WQE_MAX_CLASS_NAME];
    uint64_t         flows;
    uint64_t         packets;
    uint64_t         bytes;
    uint32_t         pps;
    uint32_t         bps;

    /* ─── Latency ─── */
    uint32_t         latency_avg_ms;
    uint32_t         latency_p95_ms;
    uint32_t         latency_max_ms;

    /* ─── Actions ─── */
    uint64_t         dropped;
    uint64_t         marked;
    uint64_t         delayed;
} WQE_STATS_CLASS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Per-line stats (aggregated)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STATS_LINE_S {
    uint32_t         line_id;
    char             name[WQE_MAX_LINE_NAME];
    uint8_t          status;
    uint8_t          role;
    uint16_t         _pad;

    uint64_t         packets;
    uint64_t         bytes;
    uint32_t         pps;
    uint32_t         bps;
    uint32_t         rtt_ms;
    uint32_t         loss_ppm;
    uint8_t          util_pct;

    uint64_t         flows_total;
    uint32_t         flows_active;
    uint64_t         failover_count;
} WQE_STATS_LINE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Time series slot
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_TS_SLOT_S {
    WQE_TIME_MS      timestamp_ms;
    uint32_t         pps;
    uint32_t         bps;
    uint32_t         drops;
    uint32_t         queued;
    uint32_t         active_flows;
    uint32_t         avg_latency_us;
    uint32_t         peak_latency_us;
} WQE_TS_SLOT;

typedef struct WQE_TS_SERIES_S {
    WQE_TS_SLOT      slots[WQE_TS_MAX_SLOTS];
    uint32_t         head;
    uint32_t         count;
    uint32_t         capacity;
    uint32_t         resolution_ms;
    WQE_TIME_MS      last_slot_ms;
} WQE_TS_SERIES;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Trace
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_TRACE_ENTRY_S {
    /* ─── Identity ─── */
    WQE_TIME_MS      timestamp_ms;
    uint32_t         seq;               /* global sequence */
    uint32_t         flow_hash;
    uint32_t         pkt_len;
    uint32_t         _pad0;

    /* ─── Path ─── */
    uint8_t          event;             /* WQE_TRACE_EV_* */
    uint8_t          is_outbound;
    uint8_t          _pad1[2];

    /* ─── Decision ─── */
    uint32_t         rule_id;
    uint32_t         class_id;
    uint32_t         action_rc;
    uint32_t         line_id;

    /* ─── Timing ─── */
    uint32_t         sojourn_us;
    uint32_t         delay_us;
    uint32_t         eval_us;

    /* ─── Hints ─── */
    char             hints[WQE_TRACE_ENTRY_MAX_HINTS][64];
    uint8_t          hint_count;
    uint8_t          _pad2[3];
} WQE_TRACE_ENTRY;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Configuration + Stats engine
 * ═══════════════════════════════════════════════════════════════════════
 *
 *  NOTE: WQE_STATS_CFG, WQE_ALERT, ALERT_RING and the full WQE_STATS_S
 *  struct are declared here (before the inline helpers) because the
 *  inline helpers in this header need direct access to st->cfg.flags
 *  and st->global.*. Moving the full struct here also removes the
 *  previous redefinition in wqe_stats.c that broke MSVC
 *  ("struct type redefinition", C2011).
 *
 *  Previously this section only declared a partial struct and relied on
 *  wqe_stats.c to redefine it with more fields — that is illegal in C
 *  and produced the long cascade of C2039 "is not a member" errors.
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Stats configuration (moved from old Section 10) ─── */
typedef struct WQE_STATS_CFG_S {
    uint32_t         flags;
    uint32_t         sample_rate;       /* 1 = all, N = 1 in N */
    uint32_t         histogram_buckets;
    uint32_t         rolling_window_s;
    uint32_t         time_series_resolution_ms;
    uint32_t         time_series_capacity;
    uint32_t         trace_capacity;

    /* ─── Export ─── */
    int              export_format;     /* WQE_EXPORT_* */
    uint32_t         export_interval_s;
    char             export_path[260];
    int              export_enabled;

    /* ─── Selective ─── */
    int              per_flow_stats;
    int              dump_feature_vectors;
    int              dump_dpi;
    int              dump_matched_rules;

    /* ─── Thresholds for alerts ─── */
    uint32_t         alert_latency_ms;
    uint32_t         alert_drop_pct;
    uint32_t         alert_queue_len;

    /* ─── Histogram ranges ─── */
    uint32_t         pkt_size_lo;
    uint32_t         pkt_size_hi;
    uint32_t         sojourn_lo;
    uint32_t         sojourn_hi;
    uint32_t         rtt_lo;
    uint32_t         rtt_hi;
} WQE_STATS_CFG;

/* ─── Alert (moved from old Section 20 so ALERT_RING can use it) ─── */
typedef struct WQE_ALERT_S {
    WQE_TIME_MS  timestamp_ms;
    uint32_t     type;              /* 0=latency 1=drop 2=queue 3=other */
    uint32_t     severity;          /* 0..100 */
    uint32_t     rule_id;
    uint32_t     line_id;
    uint32_t     value;
    uint32_t     threshold;
    char         message[128];
} WQE_ALERT;

typedef void (*WQE_ALERT_FN)(const WQE_ALERT *alert, void *user);

/* ─── Internal alert ring buffer ───
 * Exposed here only because WQE_STATS_S contains one. Do NOT rely on
 * this type outside of the stats module.
 */
#define WQE_STATS_MAX_ALERTS  64

typedef struct WQE_STATS_ALERT_RING_S {
    WQE_ALERT        entries[WQE_STATS_MAX_ALERTS];
    uint32_t         head;
    uint32_t         count;
    CRITICAL_SECTION lock;
} WQE_STATS_ALERT_RING;

/* ─── Stats engine (full definition; required by inline helpers) ───
 * This used to be opaque + a partial struct. Now it is the complete
 * struct so the inline helpers below can reach st->cfg / st->global
 * and so wqe_stats.c no longer redefines it.
 */
typedef struct WQE_STATS_S {
    WQE_STATS_CFG    cfg;

    /* Global counters */
    WQE_STATS_GLOBAL global;

    /* Per-rule */
    WQE_STATS_RULE   rules[WQE_MAX_RULES];

    /* Per-class */
    WQE_STATS_CLASS  classes[WQE_MAX_CLASSES];

    /* Per-line */
    WQE_STATS_LINE   lines[WQE_MAX_LINES];
    uint32_t         line_count;

    /* Histograms */
    WQE_STATS_HIST   hist_pkt_size;
    WQE_STATS_HIST   hist_sojourn;
    WQE_STATS_HIST   hist_rtt;
    WQE_STATS_HIST   hist_jitter;

    /* Time series */
    WQE_TS_SERIES    ts;
    WQE_TS_SLOT      current_slot;
    WQE_TIME_MS      current_slot_start_ms;

    /* Trace */
    WQE_TRACE_ENTRY *trace;
    uint32_t         trace_capacity;
    uint32_t         trace_head;
    uint32_t         trace_count;
    CRITICAL_SECTION trace_lock;

    /* Alerts */
    WQE_STATS_ALERT_RING  alerts;
    WQE_ALERT_FN          alert_fn;
    void                 *alert_user;

    /* Rates (computed per window) */
    uint32_t         prev_pps_snapshot;
    uint32_t         prev_bps_snapshot;
    uint64_t         last_rate_calc_ms;
    uint32_t         pps_instant;
    uint32_t         bps_instant;

    /* Export */
    WQE_TIME_MS      last_export_ms;
    char             export_path[260];

    /* Flags */
    uint32_t         flags;

    /* Lock (برای snapshot) */
    WQE_SRW_LOCK     lock;

    /* Registry */
    struct WQE_STATS_S *reg_next;
} WQE_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Configuration presets (typedef moved to Section 9)
 * ═══════════════════════════════════════════════════════════════════════ */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Statistics snapshot (consistent read)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STATS_SNAPSHOT_S {
    /* ─── Timestamp ─── */
    WQE_TIME_MS      snapshot_ms;
    uint64_t         uptime_ms;

    /* ─── Global ─── */
    WQE_STATS_GLOBAL global;

    /* ─── Rules ─── */
    uint32_t         rule_count;
    WQE_STATS_RULE   rules[WQE_STATS_MAX_RULES];

    /* ─── Classes ─── */
    uint32_t         class_count;
    WQE_STATS_CLASS  classes[WQE_STATS_MAX_CLASSES];

    /* ─── Lines ─── */
    uint32_t         line_count;
    WQE_STATS_LINE   lines[WQE_STATS_MAX_LINES];

    /* ─── Rates (computed) ─── */
    uint32_t         pps_instant;
    uint32_t         bps_instant;
    uint32_t         pps_1s;
    uint32_t         bps_1s;
    uint32_t         pps_10s;
    uint32_t         bps_10s;
    uint32_t         pps_60s;
    uint32_t         bps_60s;

    /* ─── Percentiles ─── */
    uint32_t         latency_p50_ms;
    uint32_t         latency_p95_ms;
    uint32_t         latency_p99_ms;
    uint32_t         latency_max_ms;

    /* ─── Histograms ─── */
    WQE_STATS_HIST   hist_pkt_size;
    WQE_STATS_HIST   hist_sojourn;
    WQE_STATS_HIST   hist_rtt;
    WQE_STATS_HIST   hist_jitter;
} WQE_STATS_SNAPSHOT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStatsInit(void);
VOID        WqeStatsShutdown(void);

WQE_STATS  *WqeStatsCreate(const WQE_STATS_CFG *cfg);
VOID        WqeStatsDestroy(WQE_STATS *st);

WQE_STATUS  WqeStatsConfigure(WQE_STATS *st, const WQE_STATS_CFG *cfg);
WQE_STATUS  WqeStatsGetCfg(const WQE_STATS *st, WQE_STATS_CFG *out);

WQE_STATS  *WqeStatsGlobal(void);

WQE_STATUS  WqeStatsReset(WQE_STATS *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Counter updates (hot path)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * These are designed to be called from the packet processing path.
 * All are lock-free using atomic increments.
 */

WQE_INLINE VOID WqeStatsIncPacketIn(WQE_STATS *st, uint32_t bytes) {
    if (!st || !(st->cfg.flags & WQE_STATS_F_ENABLED)) return;
    InterlockedIncrement64(&st->global.packets_in);
    InterlockedExchangeAdd64(&st->global.bytes_in, bytes);
    st->global.last_packet_ms = wqe_now_ms();
}

WQE_INLINE VOID WqeStatsIncPacketOut(WQE_STATS *st, uint32_t bytes) {
    if (!st || !(st->cfg.flags & WQE_STATS_F_ENABLED)) return;
    InterlockedIncrement64(&st->global.packets_sent);
    InterlockedExchangeAdd64(&st->global.bytes_out, bytes);
}

WQE_INLINE VOID WqeStatsIncDrop(WQE_STATS *st, uint32_t bytes) {
    if (!st || !(st->cfg.flags & WQE_STATS_F_ENABLED)) return;
    InterlockedIncrement64(&st->global.packets_dropped);
    InterlockedExchangeAdd64(&st->global.bytes_dropped, bytes);
}

WQE_INLINE VOID WqeStatsIncQueue(WQE_STATS *st) {
    if (!st) return;
    InterlockedIncrement64(&st->global.packets_queued);
}

WQE_INLINE VOID WqeStatsIncModify(WQE_STATS *st) {
    if (!st) return;
    InterlockedIncrement64(&st->global.packets_modified);
}

/* High-level helpers that update multiple counters */
VOID        WqeStatsOnPacket(WQE_STATS *st, uint32_t bytes,
                               int is_outbound, WQE_TIME_MS now_ms);
VOID        WqeStatsOnDrop(WQE_STATS *st, uint32_t rule_id,
                             WQE_CLASS cls, uint32_t bytes);
VOID        WqeStatsOnModify(WQE_STATS *st, uint32_t rule_id);
VOID        WqeStatsOnDuplicate(WQE_STATS *st, uint32_t rule_id,
                                  uint32_t copies);
VOID        WqeStatsOnRuleMatch(WQE_STATS *st, uint32_t rule_id,
                                  uint32_t bytes, WQE_TIME_MS now_ms);
VOID        WqeStatsOnClassMatch(WQE_STATS *st, WQE_CLASS cls,
                                   uint32_t bytes);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Histogram API
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStatsHistInit(WQE_STATS_HIST *h, uint32_t buckets,
                               uint32_t lo, uint32_t hi);
VOID        WqeStatsHistReset(WQE_STATS_HIST *h);
VOID        WqeStatsHistAdd(WQE_STATS_HIST *h, uint32_t value);
uint64_t    WqeStatsHistCount(const WQE_STATS_HIST *h);
double      WqeStatsHistMean(const WQE_STATS_HIST *h);
uint32_t    WqeStatsHistPercentile(const WQE_STATS_HIST *h, double pct);
uint32_t    WqeStatsHistMax(const WQE_STATS_HIST *h);
uint32_t    WqeStatsHistMin(const WQE_STATS_HIST *h);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Time series API
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStatsTsInit(WQE_TS_SERIES *ts, uint32_t capacity,
                             uint32_t resolution_ms);
VOID        WqeStatsTsReset(WQE_TS_SERIES *ts);
VOID        WqeStatsTsTick(WQE_TS_SERIES *ts, WQE_TIME_MS now_ms);
VOID        WqeStatsTsPush(WQE_TS_SERIES *ts, const WQE_TS_SLOT *slot);

/*
 * Query time series.
 *   window_s : how many seconds back
 *   out      : array to fill (chronological order)
 *   max      : capacity of out
 * Returns number of slots written.
 */
uint32_t    WqeStatsTsQuery(const WQE_TS_SERIES *ts, uint32_t window_s,
                              WQE_TS_SLOT *out, uint32_t max);

/*
 * Compute average rate over a window.
 */
VOID        WqeStatsTsAvg(const WQE_TS_SERIES *ts, uint32_t window_s,
                            uint32_t *out_pps, uint32_t *out_bps);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Snapshot / query API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Take a consistent snapshot of all stats.
 * Caller provides storage; function fills it.
 */
WQE_STATUS  WqeStatsSnapshot(WQE_STATS *st, WQE_STATS_SNAPSHOT *out);

/*
 * Allocate snapshot on heap (caller frees with WqeStatsSnapshotFree).
 */
WQE_STATUS  WqeStatsSnapshotAlloc(WQE_STATS *st,
                                    WQE_STATS_SNAPSHOT **out);
VOID        WqeStatsSnapshotFree(WQE_STATS_SNAPSHOT *snap);

/*
 * Get global counters only (fast).
 */
VOID        WqeStatsGetGlobal(WQE_STATS *st, WQE_STATS_GLOBAL *out);

/*
 * Get per-rule stats (up to max).
 */
uint32_t    WqeStatsGetRules(WQE_STATS *st, WQE_STATS_RULE *out,
                               uint32_t max);

/*
 * Get per-class stats.
 */
uint32_t    WqeStatsGetClasses(WQE_STATS *st, WQE_STATS_CLASS *out,
                                 uint32_t max);

/*
 * Get per-line stats.
 */
uint32_t    WqeStatsGetLines(WQE_STATS *st, WQE_STATS_LINE *out,
                               uint32_t max);

/*
 * Query a single rule by id.
 */
WQE_STATUS  WqeStatsGetRule(WQE_STATS *st, uint32_t rule_id,
                              WQE_STATS_RULE *out);

/*
 * Query a single class.
 */
WQE_STATUS  WqeStatsGetClass(WQE_STATS *st, WQE_CLASS cls,
                               WQE_STATS_CLASS *out);

/*
 * Query a single line.
 */
WQE_STATUS  WqeStatsGetLine(WQE_STATS *st, uint32_t line_id,
                              WQE_STATS_LINE *out);

/*
 * Top-N rules by packets / bytes.
 */
uint32_t    WqeStatsTopRulesByPackets(WQE_STATS *st, WQE_STATS_RULE *out,
                                        uint32_t n);
uint32_t    WqeStatsTopRulesByBytes(WQE_STATS *st, WQE_STATS_RULE *out,
                                      uint32_t n);
uint32_t    WqeStatsTopRulesByDrops(WQE_STATS *st, WQE_STATS_RULE *out,
                                      uint32_t n);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Trace API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Record a trace entry. Called from packet processing path.
 * Only records if WQE_STATS_F_TRACE is enabled.
 */
VOID        WqeStatsTrace(WQE_STATS *st, const WQE_TRACE_ENTRY *entry);

/*
 * Convenience: begin a trace for a packet.
 * Returns a sequence number, or 0 if tracing is off.
 */
uint32_t    WqeStatsTraceBegin(WQE_STATS *st, uint32_t flow_hash,
                                 uint32_t pkt_len);

/*
 * Add event to an ongoing trace.
 */
VOID        WqeStatsTraceEvent(WQE_STATS *st, uint32_t seq,
                                 uint8_t event, uint32_t rule_id,
                                 uint32_t class_id, const char *hint);

/*
 * Get recent trace entries.
 *   out  : array to fill
 *   max  : capacity
 *   filter_flow : only this flow (0 = all)
 * Returns number written.
 */
uint32_t    WqeStatsTraceGet(WQE_STATS *st, WQE_TRACE_ENTRY *out,
                               uint32_t max, uint32_t filter_flow);

/*
 * Clear trace buffer.
 */
VOID        WqeStatsTraceClear(WQE_STATS *st);

/*
 * Enable/disable tracing.
 */
VOID        WqeStatsTraceEnable(WQE_STATS *st, int enable);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Export API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Export stats to buffer (JSON/Prometheus/CSV).
 */
WQE_STATUS  WqeStatsExportJson(WQE_STATS *st, char *buf,
                                 uint32_t buf_sz);
WQE_STATUS  WqeStatsExportPrometheus(WQE_STATS *st, char *buf,
                                       uint32_t buf_sz);
WQE_STATUS  WqeStatsExportCsv(WQE_STATS *st, char *buf,
                                uint32_t buf_sz);

/*
 * Export from a snapshot (no lock needed).
 */
WQE_STATUS  WqeStatsSnapshotToJson(const WQE_STATS_SNAPSHOT *snap,
                                     char *buf, uint32_t buf_sz);
WQE_STATUS  WqeStatsSnapshotToPrometheus(const WQE_STATS_SNAPSHOT *snap,
                                           char *buf, uint32_t buf_sz);
WQE_STATUS  WqeStatsSnapshotToCsv(const WQE_STATS_SNAPSHOT *snap,
                                    char *buf, uint32_t buf_sz);

/*
 * Write export to file.
 */
WQE_STATUS  WqeStatsExportToFile(WQE_STATS *st, int format,
                                   const char *path);

/*
 * Auto-export tick (called periodically by the engine).
 */
VOID        WqeStatsExportTick(WQE_STATS *st, WQE_TIME_MS now_ms);

/* Periodic tick (recommended 1 Hz) — rate rollover + time-series push */
VOID        WqeStatsTick(WQE_STATS *st, WQE_TIME_MS now_ms);

/*
 * Dump stats to log at given level.
 */
VOID        WqeStatsDump(WQE_STATS *st, WQE_LOG_LEVEL level);
VOID        WqeStatsDumpRules(WQE_STATS *st, WQE_LOG_LEVEL level);
VOID        WqeStatsDumpClasses(WQE_STATS *st, WQE_LOG_LEVEL level);
VOID        WqeStatsDumpLines(WQE_STATS *st, WQE_LOG_LEVEL level);
VOID        WqeStatsDumpHistograms(WQE_STATS *st, WQE_LOG_LEVEL level);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Rate computation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Compute current PPS / BPS over a given window.
 *   window : WQE_WINDOW_*
 */
VOID        WqeStatsRate(WQE_STATS *st, uint32_t window,
                           uint32_t *out_pps, uint32_t *out_bps);

/*
 * Same for a specific rule.
 */
VOID        WqeStatsRuleRate(WQE_STATS *st, uint32_t rule_id,
                               uint32_t window,
                               uint32_t *out_pps, uint32_t *out_bps);

/*
 * Same for a class.
 */
VOID        WqeStatsClassRate(WQE_STATS *st, WQE_CLASS cls,
                                uint32_t window,
                                uint32_t *out_pps, uint32_t *out_bps);

/*
 * Same for a line.
 */
VOID        WqeStatsLineRate(WQE_STATS *st, uint32_t line_id,
                               uint32_t window,
                               uint32_t *out_pps, uint32_t *out_bps);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Alerts / thresholds
 *  (WQE_ALERT / WQE_ALERT_FN typedefs moved to Section 9 so the
 *   WQE_STATS_S struct can reference WQE_STATS_ALERT_RING.)
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeStatsSetAlertFn(WQE_STATS *st, WQE_ALERT_FN fn, void *user);

/*
 * Check thresholds and emit alerts. Called periodically.
 */
VOID        WqeStatsCheckAlerts(WQE_STATS *st, WQE_TIME_MS now_ms);

/*
 * Get recent alerts.
 */
uint32_t    WqeStatsGetAlerts(WQE_STATS *st, WQE_ALERT *out, uint32_t max);

VOID        WqeStatsClearAlerts(WQE_STATS *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Aggregation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Merge stats from another engine into this one.
 * Useful for aggregating across multiple workers.
 */
WQE_STATUS  WqeStatsMerge(WQE_STATS *dst, const WQE_STATS *src);

/*
 * Reset per-window counters (keep cumulative).
 */
VOID        WqeStatsResetWindows(WQE_STATS *st);

/*
 * Reset everything (keep config).
 */
VOID        WqeStatsResetAll(WQE_STATS *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Presets
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeStatsDefaultCfg(WQE_STATS_CFG *out);

/*
 * Low-overhead: only essential counters.
 */
VOID        WqeStatsPresetLowOverhead(WQE_STATS_CFG *out);

/*
 * Standard: counters + rule stats + histogram.
 */
VOID        WqeStatsPresetStandard(WQE_STATS_CFG *out);

/*
 * Full: everything including per-flow + trace.
 */
VOID        WqeStatsPresetFull(WQE_STATS_CFG *out);

/*
 * Debug: everything + stdout dump.
 */
VOID        WqeStatsPresetDebug(WQE_STATS_CFG *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 23 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_stats_enabled(const WQE_STATS *st) {
    return st && (st->cfg.flags & WQE_STATS_F_ENABLED);
}

WQE_INLINE uint64_t wqe_stats_get64(const volatile LONG64 *p) {
    return (uint64_t)InterlockedCompareExchange64(
        (volatile LONG64 *)p, 0, 0);
}

WQE_INLINE uint32_t wqe_stats_get32(const volatile LONG *p) {
    return (uint32_t)InterlockedCompareExchange(
        (volatile LONG *)p, 0, 0);
}

WQE_INLINE double wqe_stats_pct_u64(uint64_t part, uint64_t total) {
    if (total == 0) return 0.0;
    return ((double)part / (double)total) * 100.0;
}

WQE_INLINE int wqe_stats_hist_valid(const WQE_STATS_HIST *h) {
    return h && h->bucket_count > 0 && h->bucket_count <= WQE_HIST_MAX_BUCKETS;
}

WQE_INLINE uint32_t wqe_stats_ts_count(const WQE_TS_SERIES *ts) {
    return ts->count;
}

WQE_INLINE int wqe_stats_trace_on(const WQE_STATS *st) {
    return st && (st->cfg.flags & WQE_STATS_F_TRACE);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 24 — Snapshot helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Diff between two snapshots.
 */
typedef struct WQE_STATS_DIFF_S {
    uint64_t  packets_delta;
    uint64_t  bytes_delta;
    uint64_t  drops_delta;
    uint64_t  pps_delta;
    uint64_t  bps_delta;
    uint32_t  latency_delta_ms;
    WQE_TIME_MS elapsed_ms;
} WQE_STATS_DIFF;

WQE_STATUS  WqeStatsDiff(const WQE_STATS_SNAPSHOT *before,
                            const WQE_STATS_SNAPSHOT *after,
                            WQE_STATS_DIFF *out);

/*
 * Format a snapshot as human-readable summary.
 */
WQE_STATUS  WqeStatsSummary(const WQE_STATS_SNAPSHOT *snap,
                              char *buf, uint32_t buf_sz);

/*
 * Compare with previous snapshot and highlight changes.
 */
WQE_STATUS  WqeStatsSummaryDiff(const WQE_STATS_DIFF *diff,
                                  char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 25 — Integration hooks
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * These are called by other modules to record their activity.
 */

VOID        WqeStatsOnClassifier(WQE_STATS *st, WQE_CLASS cls,
                                   double confidence);
VOID        WqeStatsOnLineChange(WQE_STATS *st, uint32_t line_id,
                                   uint8_t new_status);
VOID        WqeStatsOnAqmDrop(WQE_STATS *st, uint32_t class_id,
                                uint32_t bytes);
VOID        WqeStatsOnAqmMark(WQE_STATS *st, uint32_t class_id);
VOID        WqeStatsOnShaperDrop(WQE_STATS *st, uint32_t rule_id);
VOID        WqeStatsOnShaperDelay(WQE_STATS *st, uint32_t rule_id,
                                    uint32_t delay_ms);
VOID        WqeStatsOnSchedEnqueue(WQE_STATS *st, uint32_t level);
VOID        WqeStatsOnSchedDequeue(WQE_STATS *st, uint32_t level,
                                     uint32_t sojourn_us);
VOID        WqeStatsOnPacingDelay(WQE_STATS *st, uint32_t rule_id,
                                    uint32_t delay_us);
VOID        WqeStatsOnStealth(WQE_STATS *st, uint32_t rule_id,
                                uint32_t technique);
VOID        WqeStatsOnAdaptChange(WQE_STATS *st, uint32_t rule_id,
                                    const char *key);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 26 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStatsRegistryAdd(WQE_STATS *st);
VOID        WqeStatsRegistryRemove(WQE_STATS *st);

typedef int (*WQE_STATS_ITER_FN)(WQE_STATS *st, void *user);
uint32_t    WqeStatsRegistryIterate(WQE_STATS_ITER_FN fn, void *user);
uint32_t    WqeStatsRegistryCount(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_stats.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_STATS_H */