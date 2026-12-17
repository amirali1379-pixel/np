/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_line.h
 *
 *  QoS Engine — Multi-WAN line selection.
 *
 *  این فایل مسئول مدیریت چند خط اینترنت است. برای سناریوی کاربر
 *  (۲ خط اینترنت: WAN_A و WAN_B) حیاتی است. تصمیم می‌گیرد که هر
 *  بسته یا flow از کدام خط برود.
 *
 *  قابلیت‌ها:
 *      1. Line state tracking (RTT، loss، congestion، online)
 *      2. Selection policies (least-loaded / weighted / sticky / lowest-RTT)
 *      3. Failover (خط down → خط backup)
 *      4. Rebalancing (توزیع مجدد بار)
 *      5. Per-flow affinity (sticky برای یک flow خاص)
 *      6. Per-class preference (بازی روی خط A، bulk روی B)
 *      7. Line health monitoring
 *      8. Probes / heartbeats
 *
 *  سیاست‌های انتخاب:
 *      LEAST_LOADED   — خطی که کم‌ترین بار را دارد
 *      WEIGHTED       — بر اساس وزن (capacity)
 *      HASH           — hash-based (consistent for flows)
 *      STICKY         — خط قبلی flow حفظ شود
 *      LOWEST_RTT     — خط با کم‌ترین RTT
 *      ROUND_ROBIN    — به ترتیب
 *      PRIORITY       — خط primary اول، بعد backup
 *      ADAPTIVE       — ترکیبی از RTT + load + loss
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_LINE_H
#define WQE_LINE_H

#include "wqe_types.h"
#include "wqe_config.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Line status ─── */
#define WQE_LINE_STATUS_UNKNOWN         0
#define WQE_LINE_STATUS_UP              1
#define WQE_LINE_STATUS_DEGRADED        2   /* high loss / RTT */
#define WQE_LINE_STATUS_CONGESTED       3   /* util > threshold */
#define WQE_LINE_STATUS_DOWN            4
#define WQE_LINE_STATUS_PROBING         5
#define WQE_LINE_STATUS_DISABLED        6

/* ─── Health flags ─── */
#define WQE_LINE_HF_ONLINE              (1u << 0)
#define WQE_LINE_HF_HAS_RTT_SAMPLE      (1u << 1)
#define WQE_LINE_HF_HIGH_LOSS           (1u << 2)
#define WQE_LINE_HF_HIGH_RTT            (1u << 3)
#define WQE_LINE_HF_CONGESTED           (1u << 4)
#define WQE_LINE_HF_DEGRADED            (1u << 5)
#define WQE_LINE_HF_PROBE_FAILED        (1u << 6)
#define WQE_LINE_HF_MANUAL_DOWN         (1u << 7)
#define WQE_LINE_HF_MANUAL_UP           (1u << 8)

/* ─── Selection flags (per decision) ─── */
#define WQE_LINE_SF_STICKY              (1u << 0)
#define WQE_LINE_SF_FAILOVER            (1u << 1)
#define WQE_LINE_SF_REBALANCE           (1u << 2)
#define WQE_LINE_SF_POLICY              (1u << 3)
#define WQE_LINE_SF_FORCED              (1u << 4)
#define WQE_LINE_SF_FALLBACK            (1u << 5)

/* ─── Default thresholds ─── */
#define WQE_LINE_DEFAULT_RTT_DEGRADED_MS    150
#define WQE_LINE_DEFAULT_RTT_HIGH_MS        300
#define WQE_LINE_DEFAULT_LOSS_DEGRADED_PPM  10000    /* 1% */
#define WQE_LINE_DEFAULT_LOSS_HIGH_PPM      50000    /* 5% */
#define WQE_LINE_DEFAULT_UTIL_CONGESTED_PCT 85
#define WQE_LINE_DEFAULT_PROBE_INTERVAL_MS  1000
#define WQE_LINE_DEFAULT_PROBE_TIMEOUT_MS   3000
#define WQE_LINE_DEFAULT_PROBE_FAIL_THRESH  3
#define WQE_LINE_DEFAULT_PROBE_SUCCESS_TH   2
#define WQE_LINE_DEFAULT_STICKY_MS          30000
#define WQE_LINE_DEFAULT_REBALANCE_MS       5000
#define WQE_LINE_DEFAULT_FAILOVER_RTT_RATIO 2.0
#define WQE_LINE_DEFAULT_FAILOVER_LOSS_PPM  100000   /* 10% */
#define WQE_LINE_DEFAULT_HYSTERESIS_MS      1000

/* ─── Rate estimation window ─── */
#define WQE_LINE_RATE_WINDOW_MS             1000
#define WQE_LINE_RTT_SAMPLES                16
#define WQE_LINE_STATS_WINDOW               60       /* seconds */

/* ─── Modes ─── */
#define WQE_LINE_MODE_ACTIVE_PASSIVE        0   /* probe only if needed */
#define WQE_LINE_MODE_ACTIVE                1   /* always probe */
#define WQE_LINE_MODE_PASSIVE               2   /* no probes */

/* ─── Flags (global) ─── */
#define WQE_LINE_F_INITIALIZED              (1u << 0)
#define WQE_LINE_F_AUTO_FAILOVER            (1u << 1)
#define WQE_LINE_F_AUTO_REBALANCE           (1u << 2)
#define WQE_LINE_F_PROBE_ENABLED            (1u << 3)
#define WQE_LINE_F_STICKY_ENABLED           (1u << 4)
#define WQE_LINE_F_HASH_ENABLED             (1u << 5)
#define WQE_LINE_F_PER_CLASS_PREF           (1u << 6)  /* class → line map */
#define WQE_LINE_F_DSCP_AWARE               (1u << 7)
#define WQE_LINE_F_TRACK_BW                 (1u << 8)  /* track bandwidth */

/* ─── Result codes ─── */
#define WQE_LINE_RC_OK                      0
#define WQE_LINE_RC_NO_LINE                 1   /* no line available */
#define WQE_LINE_RC_FALLBACK_USED           2
#define WQE_LINE_RC_ERR                    -1

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Per-line state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_STATE_S {
    /* ─── Identity (mirror of WQE_LINE config) ─── */
    uint32_t         id;
    char             name[WQE_MAX_LINE_NAME];
    uint32_t         ifindex;
    uint8_t          role;             /* WQE_LINE_ROLE_* */
    uint8_t          status;           /* WQE_LINE_STATUS_* */
    uint8_t          _pad0[2];

    /* ─── Config snapshot ─── */
    uint32_t         up_kbps;
    uint32_t         down_kbps;
    uint32_t         cost;
    uint32_t         weight;
    int              enabled;

    /* ─── Health flags ─── */
    uint32_t         health_flags;     /* WQE_LINE_HF_* */

    /* ─── Live rate estimation (1 s window) ─── */
    uint32_t         bps_in;
    uint32_t         bps_out;
    uint32_t         pps_in;
    uint32_t         pps_out;
    uint32_t         bps_in_peak;
    uint32_t         bps_out_peak;
    WQE_TIME_MS      rate_window_start_ms;
    uint64_t         bytes_in_window;
    uint64_t         bytes_out_window;
    uint32_t         pkts_in_window;
    uint32_t         pkts_out_window;

    /* ─── Cumulative ─── */
    uint64_t         bytes_in;
    uint64_t         bytes_out;
    uint64_t         pkts_in;
    uint64_t         pkts_out;

    /* ─── RTT / jitter ─── */
    uint32_t         rtt_ms;           /* smoothed */
    uint32_t         rtt_min_ms;
    uint32_t         rtt_max_ms;
    uint32_t         rtt_var_ms;       /* jitter */
    uint32_t         rtt_samples;
    WQE_TIME_MS      last_rtt_sample_ms;

    /* ─── Loss ─── */
    uint32_t         loss_ppm;         /* parts per million */
    uint32_t         loss_samples;
    uint32_t         retrans_count;
    uint32_t         timeouts;

    /* ─── Utilization (0..100) ─── */
    uint8_t          util_in_pct;
    uint8_t          util_out_pct;
    /* Per-line congestion threshold (snapshot of mgr->cfg.util_congested_pct
     * at line-add time, so WqeLineCanAccept doesn't need to walk back to
     * the manager for every packet). */
    uint32_t         util_congested_pct;
    uint8_t          _pad1[2];

    /* ─── Probes ─── */
    WQE_TIME_MS      last_probe_ms;
    WQE_TIME_MS      last_probe_success_ms;
    WQE_TIME_MS      last_probe_failure_ms;
    uint32_t         probe_success_count;
    uint32_t         probe_failure_count;
    uint32_t         probe_consecutive_fails;
    uint32_t         probe_consecutive_successes;

    /* ─── Scheduling state ─── */
    uint32_t         flows_active;
    uint32_t         flows_peak;
    uint64_t         flows_total;
    uint32_t         bytes_queued;     /* pending in scheduler for this line */
    uint32_t         pkts_queued;

    /* ─── Timing ─── */
    WQE_TIME_MS      first_seen_ms;
    WQE_TIME_MS      last_activity_ms;
    WQE_TIME_MS      last_status_change_ms;
    WQE_TIME_MS      last_rebalance_ms;

    /* ─── Selection counters ─── */
    uint64_t         selected_count;
    uint64_t         selected_failover;
    uint64_t         selected_rebalance;
    uint64_t         selected_sticky;

    /* ─── Weighted scheduling --- */
    uint32_t         weight_effective;
    uint64_t         bytes_scheduled;
} WQE_LINE_STATE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Line manager (opaque)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_MGR_S WQE_LINE_MGR;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Selection request
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_REQ_S {
    /* ─── Flow identity ─── */
    uint32_t         flow_hash;        /* for hash / sticky */
    uint32_t         src_ip;
    uint32_t         dst_ip;
    uint16_t         src_port;
    uint16_t         dst_port;
    uint8_t          proto;
    uint8_t          dscp;             /* for DSCP-aware */
    uint16_t         class_id;         /* WQE_CLASS */

    /* ─── Packet ─── */
    uint32_t         bytes;            /* wire length */
    uint8_t          is_outbound;      /* 0 = in, 1 = out */
    uint8_t          _pad[3];

    /* ─── Preferences (from rule / flow) ─── */
    const char      *prefer_name;      /* e.g. "WAN_A" (may be NULL) */
    const char      *fallback_name;    /* e.g. "WAN_B" (may be NULL) */
    int              sticky;           /* 1 = honor affinity */
    uint32_t         affinity_ms;      /* how long to keep affinity */

    /* ─── Time ─── */
    WQE_TIME_MS      now_ms;
} WQE_LINE_REQ;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Selection decision
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_DECISION_S {
    /* ─── Chosen line ─── */
    uint32_t         line_id;
    uint32_t         fallback_line_id; /* if main fails at send */
    uint8_t          status;           /* WQE_LINE_RC_* */
    uint8_t          flags;            /* WQE_LINE_SF_* */
    uint8_t          _pad[2];

    /* ─── Reason ─── */
    char             reason[64];
    uint32_t         policy_used;      /* WQE_SELECTOR_* */
    uint32_t         candidate_count;  /* how many were considered */

    /* ─── Per-line scores (for debug) ─── */
    uint32_t         scores[WQE_MAX_LINES];
    uint8_t          score_count;
    uint8_t          _pad2[3];
} WQE_LINE_DECISION;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Line statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_STATS_S {
    /* ─── Global ─── */
    uint32_t         lines_total;
    uint32_t         lines_up;
    uint32_t         lines_degraded;
    uint32_t         lines_congested;
    uint32_t         lines_down;
    uint32_t         lines_disabled;

    /* ─── Selections ─── */
    uint64_t         total_selections;
    uint64_t         total_failovers;
    uint64_t         total_rebalances;
    uint64_t         total_sticky_hits;
    uint64_t         total_no_line;

    /* ─── Aggregate rates ─── */
    uint64_t         total_bps_in;
    uint64_t         total_bps_out;
    uint64_t         total_pps_in;
    uint64_t         total_pps_out;

    /* ─── Failover events ─── */
    uint64_t         failover_events;
    uint64_t         rebalance_events;
    uint64_t         line_up_events;
    uint64_t         line_down_events;

    /* ─── Timestamps ─── */
    WQE_TIME_MS      last_failover_ms;
    WQE_TIME_MS      last_rebalance_ms;
    WQE_TIME_MS      last_probe_ms;
} WQE_LINE_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Line configuration
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_CFG_S {
    /* ─── Core ─── */
    uint32_t         flags;            /* WQE_LINE_F_* */
    WQE_SELECTOR     selector;
    uint8_t          mode;             /* WQE_LINE_MODE_* */
    uint8_t          _pad0[3];

    /* ─── Timing ─── */
    uint32_t         sticky_ms;
    uint32_t         rebalance_interval_ms;
    uint32_t         hysteresis_ms;
    uint32_t         probe_interval_ms;
    uint32_t         probe_timeout_ms;
    uint32_t         probe_fail_threshold;
    uint32_t         probe_success_threshold;

    /* ─── Thresholds ─── */
    uint32_t         rtt_degraded_ms;
    uint32_t         rtt_high_ms;
    uint32_t         loss_degraded_ppm;
    uint32_t         loss_high_ppm;
    uint32_t         util_congested_pct;

    /* ─── Failover ─── */
    double           failover_rtt_ratio;
    uint32_t         failover_loss_ppm;

    /* ─── Per-class preference (8 classes max) ─── */
    int32_t          class_prefer[WQE_MAX_CLASSES];   /* line_id, -1 = any */
    int32_t          class_fallback[WQE_MAX_CLASSES];

    /* ─── Policy-specific ─── */
    uint32_t         hash_seed;
    uint32_t         rebalance_band_pct;    /* hysteresis for rebalancing */
} WQE_LINE_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS        WqeLineInit(void);
VOID              WqeLineShutdown(void);

/*
 * Create a line manager with config.
 */
WQE_LINE_MGR     *WqeLineMgrCreate(const WQE_LINE_CFG *cfg);

VOID              WqeLineMgrDestroy(WQE_LINE_MGR *mgr);

/*
 * Get the default (global) manager.
 */
WQE_LINE_MGR     *WqeLineMgrGlobal(void);

/*
 * Reset (drop all lines).
 */
WQE_STATUS        WqeLineMgrReset(WQE_LINE_MGR *mgr);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Line registration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Add a line.
 */
WQE_STATUS        WqeLineAdd(WQE_LINE_MGR *mgr, const WQE_LINE *line_def);

/*
 * Remove a line.
 */
WQE_STATUS        WqeLineRemove(WQE_LINE_MGR *mgr, uint32_t line_id);

/*
 * Enable / disable a line.
 */
WQE_STATUS        WqeLineEnable(WQE_LINE_MGR *mgr, uint32_t line_id,
                                  int enable);

/*
 * Manual override: mark up or down.
 */
WQE_STATUS        WqeLineManualUp(WQE_LINE_MGR *mgr, uint32_t line_id);
WQE_STATUS        WqeLineManualDown(WQE_LINE_MGR *mgr, uint32_t line_id);
WQE_STATUS        WqeLineManualClear(WQE_LINE_MGR *mgr, uint32_t line_id);

/*
 * Lookup.
 */
WQE_LINE_STATE   *WqeLineGet(WQE_LINE_MGR *mgr, uint32_t line_id);
WQE_LINE_STATE   *WqeLineFindByName(WQE_LINE_MGR *mgr, const char *name);

/*
 * Enumerate all lines. Returns count.
 */
uint32_t          WqeLineList(WQE_LINE_MGR *mgr, WQE_LINE_STATE **out,
                                uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Selection API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Select a line for a packet.
 *
 *   mgr  : line manager
 *   req  : request
 *   out  : decision
 *
 * Returns:
 *   WQE_LINE_RC_OK            — selected successfully
 *   WQE_LINE_RC_NO_LINE       — no line available (all down)
 *   WQE_LINE_RC_FALLBACK_USED — primary unavailable, fallback used
 */
WQE_STATUS  WqeLineSelect(WQE_LINE_MGR *mgr, const WQE_LINE_REQ *req,
                            WQE_LINE_DECISION *out);

/*
 * Check if a line can accept a packet of size len right now.
 * (util not saturated)
 */
int         WqeLineCanAccept(const WQE_LINE_STATE *line, uint32_t bytes);

/*
 * Force a specific line (bypasses policy).
 */
WQE_STATUS  WqeLineForce(WQE_LINE_MGR *mgr, uint32_t line_id,
                            WQE_LINE_DECISION *out);

/*
 * Get current preferred line for a class.
 */
uint32_t    WqeLinePreferredForClass(WQE_LINE_MGR *mgr, WQE_CLASS cls);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Flow affinity
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Record that a flow was assigned to a line (for stickiness).
 */
WQE_STATUS  WqeLineRecordFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                                uint32_t line_id, WQE_TIME_MS now_ms,
                                uint32_t affinity_ms);

/*
 * Look up which line a flow was assigned to.
 * Returns 0 if no assignment or expired.
 */
uint32_t    WqeLineLookupFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                                WQE_TIME_MS now_ms);

/*
 * Release a flow assignment.
 */
VOID        WqeLineReleaseFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash);

/*
 * Force a flow onto a line.
 */
WQE_STATUS  WqeLineAssignFlow(WQE_LINE_MGR *mgr, uint32_t flow_hash,
                                uint32_t line_id, uint32_t affinity_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Per-packet observation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Notify line of an ingress packet.
 */
VOID        WqeLineOnIngress(WQE_LINE_MGR *mgr, uint32_t line_id,
                               uint32_t bytes, WQE_TIME_MS now_ms);

/*
 * Notify line of an egress packet.
 */
VOID        WqeLineOnEgress(WQE_LINE_MGR *mgr, uint32_t line_id,
                              uint32_t bytes, WQE_TIME_MS now_ms);

/*
 * Feed RTT sample (e.g., from TCP TS echo).
 */
VOID        WqeLineOnRtt(WQE_LINE_MGR *mgr, uint32_t line_id,
                           uint32_t rtt_ms, WQE_TIME_MS now_ms);

/*
 * Feed loss event.
 */
VOID        WqeLineOnLoss(WQE_LINE_MGR *mgr, uint32_t line_id,
                            uint32_t loss_ppm, WQE_TIME_MS now_ms);

/*
 * Feed retransmission.
 */
VOID        WqeLineOnRetrans(WQE_LINE_MGR *mgr, uint32_t line_id);

/*
 * Feed timeout.
 */
VOID        WqeLineOnTimeout(WQE_LINE_MGR *mgr, uint32_t line_id);

/*
 * Notify that a flow was created on this line.
 */
VOID        WqeLineOnFlowAdd(WQE_LINE_MGR *mgr, uint32_t line_id);

/*
 * Notify that a flow expired from this line.
 */
VOID        WqeLineOnFlowRemove(WQE_LINE_MGR *mgr, uint32_t line_id);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Tick / health management
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Periodic tick (recommended: 1 Hz).
 *   - recomputes rate windows
 *   - updates utilization
 *   - checks status transitions
 *   - triggers failover / rebalance if needed
 */
VOID        WqeLineTick(WQE_LINE_MGR *mgr, WQE_TIME_MS now_ms);

/*
 * Re-evaluate a line's status from current metrics.
 */
VOID        WqeLineReevaluate(WQE_LINE_MGR *mgr, WQE_LINE_STATE *line,
                                WQE_TIME_MS now_ms);

/*
 * Trigger failover for all flows on a down line.
 * Returns number of flows reassigned.
 */
uint32_t    WqeLineTriggerFailover(WQE_LINE_MGR *mgr, uint32_t down_line_id,
                                     WQE_TIME_MS now_ms);

/*
 * Trigger rebalance across active lines.
 */
uint32_t    WqeLineTriggerRebalance(WQE_LINE_MGR *mgr, WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Probes (health check)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Send a probe on a line (ping / TCP SYN / ICMP).
 * Implementation delegated to a callback registered by the caller.
 */
typedef int (*WQE_LINE_PROBE_FN)(uint32_t line_id, uint32_t ifindex,
                                   uint32_t dst_ip, void *user);

/* Path-change notification: called when the active line for a flow
 * changes (e.g. failover, rebalance, sticky hit). */
typedef void (*WQE_PATH_CHANGE_FN_A)(uint32_t old_line_id,
                                       uint32_t new_line_id,
                                       void *user);

/* Congestion-change notification: called when a line transitions
 * between congested / clear state. */
typedef void (*WQE_CONG_CHANGE_FN_A)(uint32_t line_id,
                                        int is_congested,
                                        void *user);

WQE_STATUS  WqeLineSetProbeFn(WQE_LINE_MGR *mgr, WQE_LINE_PROBE_FN fn,
                                void *user);

/*
 * Report probe result.
 *   success : 1 if probe succeeded, 0 if failed
 */
VOID        WqeLineOnProbeResult(WQE_LINE_MGR *mgr, uint32_t line_id,
                                   int success, uint32_t rtt_ms,
                                   WQE_TIME_MS now_ms);

/*
 * Get the destination IP used for probes.
 */
uint32_t    WqeLineProbeTarget(WQE_LINE_MGR *mgr, uint32_t line_id);

WQE_STATUS  WqeLineSetProbeTarget(WQE_LINE_MGR *mgr, uint32_t line_id,
                                    uint32_t dst_ip);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Selection policies (individual)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * These are exposed so the caller can force a specific policy per call.
 * Otherwise, use WqeLineSelect which uses the manager's policy.
 */

uint32_t    WqeLineSelectLeastLoaded(WQE_LINE_MGR *mgr,
                                       const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectWeighted(WQE_LINE_MGR *mgr,
                                    const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectHash(WQE_LINE_MGR *mgr,
                                const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectSticky(WQE_LINE_MGR *mgr,
                                  const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectLowestRtt(WQE_LINE_MGR *mgr,
                                     const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectRoundRobin(WQE_LINE_MGR *mgr,
                                      const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectPriority(WQE_LINE_MGR *mgr,
                                    const WQE_LINE_REQ *req);
uint32_t    WqeLineSelectAdaptive(WQE_LINE_MGR *mgr,
                                    const WQE_LINE_REQ *req);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Per-class preference
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Set preferred and fallback line for a class.
 *   prefer_id   : line id, or UINT32_MAX for "any"
 *   fallback_id : line id, or UINT32_MAX
 */
WQE_STATUS  WqeLineSetClassPreference(WQE_LINE_MGR *mgr, WQE_CLASS cls,
                                        uint32_t prefer_id,
                                        uint32_t fallback_id);

WQE_STATUS  WqeLineGetClassPreference(WQE_LINE_MGR *mgr, WQE_CLASS cls,
                                        uint32_t *prefer_id,
                                        uint32_t *fallback_id);

/*
 * Convenience: map a whole profile.
 *   class → line id
 */
WQE_STATUS  WqeLineLoadClassPreferences(WQE_LINE_MGR *mgr,
                                          const char *ini_path,
                                          const char *section);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeLineGetStats(WQE_LINE_MGR *mgr, WQE_LINE_STATS *out);
VOID        WqeLineResetStats(WQE_LINE_MGR *mgr);

/*
 * Get a line's snapshot (safe copy).
 */
typedef struct WQE_LINE_SNAPSHOT_S {
    uint32_t  id;
    char      name[WQE_MAX_LINE_NAME];
    uint8_t   role;
    uint8_t   status;
    uint16_t  _pad;
    uint32_t  flags;              /* health flags */
    uint32_t  rtt_ms;
    uint32_t  loss_ppm;
    uint8_t   util_in_pct;
    uint8_t   util_out_pct;
    uint16_t  _pad2;
    uint32_t  bps_in;
    uint32_t  bps_out;
    uint32_t  pps_in;
    uint32_t  pps_out;
    uint32_t  flows_active;
    uint32_t  weight_effective;
    uint64_t  bytes_in;
    uint64_t  bytes_out;
    WQE_TIME_MS last_status_change_ms;
    WQE_TIME_MS last_activity_ms;
} WQE_LINE_SNAPSHOT;

uint32_t    WqeLineSnapshot(WQE_LINE_MGR *mgr, WQE_LINE_SNAPSHOT *out,
                              uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Global stats
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_LINE_GLOBAL_STATS_S {
    uint32_t  mgrs_live;
    uint32_t  lines_live;
    uint64_t  total_selections;
    uint64_t  total_failovers;
    uint64_t  total_rebalances;
    uint64_t  total_no_line;
} WQE_LINE_GLOBAL_STATS;

VOID        WqeLineGetGlobalStats(WQE_LINE_GLOBAL_STATS *out);
VOID        WqeLineResetGlobalStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Runtime configuration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeLineSetCfg(WQE_LINE_MGR *mgr, const WQE_LINE_CFG *cfg);
WQE_STATUS  WqeLineGetCfg(WQE_LINE_MGR *mgr, WQE_LINE_CFG *out);

WQE_STATUS  WqeLineSetSelector(WQE_LINE_MGR *mgr, WQE_SELECTOR selector);
WQE_STATUS  WqeLineSetStickyMs(WQE_LINE_MGR *mgr, uint32_t ms);
WQE_STATUS  WqeLineSetFlags(WQE_LINE_MGR *mgr, uint32_t flags);

/*
 * Update a line's config at runtime.
 */
WQE_STATUS  WqeLineUpdate(WQE_LINE_MGR *mgr, uint32_t line_id,
                            const WQE_LINE *new_def);

WQE_STATUS  WqeLineSetWeight(WQE_LINE_MGR *mgr, uint32_t line_id,
                               uint32_t weight);

WQE_STATUS  WqeLineSetRates(WQE_LINE_MGR *mgr, uint32_t line_id,
                              uint32_t up_kbps, uint32_t down_kbps);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeLineDumpState(WQE_LINE_MGR *mgr, WQE_LOG_LEVEL level);
VOID        WqeLineDumpLine(const WQE_LINE_STATE *line,
                              WQE_LOG_LEVEL level);
VOID        WqeLineDumpDecision(const WQE_LINE_DECISION *d,
                                  WQE_LOG_LEVEL level);

WQE_STATUS  WqeLineStatsToJson(WQE_LINE_MGR *mgr, char *buf,
                                 uint32_t buf_sz);
WQE_STATUS  WqeLineStateToJson(const WQE_LINE_STATE *line, char *buf,
                                 uint32_t buf_sz);
WQE_STATUS  WqeLineDecisionToJson(const WQE_LINE_DECISION *d, char *buf,
                                    uint32_t buf_sz);

/*
 * Explain why a line was selected for a request.
 */
WQE_STATUS  WqeLineExplain(WQE_LINE_MGR *mgr, const WQE_LINE_REQ *req,
                             char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Presets and defaults
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeLineDefaultCfg(WQE_LINE_CFG *out);

/*
 * Preset for dual-WAN home (primary + backup).
 */
VOID        WqeLinePresetDualWan(WQE_LINE_CFG *out);

/*
 * Preset for load-balanced (weighted).
 */
VOID        WqeLinePresetBalanced(WQE_LINE_CFG *out);

/*
 * Preset for failover-only.
 */
VOID        WqeLinePresetFailover(WQE_LINE_CFG *out);

/*
 * Preset for gaming (lowest-RTT + sticky).
 */
VOID        WqeLinePresetGaming(WQE_LINE_CFG *out);

/*
 * Preset for bulk (least-loaded + rebalance).
 */
VOID        WqeLinePresetBulk(WQE_LINE_CFG *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_line_is_up(const WQE_LINE_STATE *l) {
    return l->status == WQE_LINE_STATUS_UP;
}

WQE_INLINE int wqe_line_is_usable(const WQE_LINE_STATE *l) {
    return l->status == WQE_LINE_STATUS_UP
        || l->status == WQE_LINE_STATUS_DEGRADED
        || l->status == WQE_LINE_STATUS_CONGESTED;
}

WQE_INLINE int wqe_line_is_down(const WQE_LINE_STATE *l) {
    return l->status == WQE_LINE_STATUS_DOWN
        || l->status == WQE_LINE_STATUS_DISABLED;
}

WQE_INLINE int wqe_line_is_congested(const WQE_LINE_STATE *l) {
    return (l->health_flags & WQE_LINE_HF_CONGESTED) != 0;
}

WQE_INLINE int wqe_line_has_rtt(const WQE_LINE_STATE *l) {
    return (l->health_flags & WQE_LINE_HF_HAS_RTT_SAMPLE) != 0;
}

WQE_INLINE int wqe_line_is_degraded(const WQE_LINE_STATE *l) {
    return (l->health_flags & WQE_LINE_HF_DEGRADED) != 0;
}

WQE_INLINE uint32_t wqe_line_total_bps(const WQE_LINE_STATE *l) {
    return l->bps_in + l->bps_out;
}

WQE_INLINE uint32_t wqe_line_total_util_pct(const WQE_LINE_STATE *l) {
    uint32_t a = l->util_in_pct;
    uint32_t b = l->util_out_pct;
    return (a > b) ? a : b;
}

WQE_INLINE int wqe_line_online(const WQE_LINE_STATE *l) {
    return (l->health_flags & WQE_LINE_HF_ONLINE) != 0;
}

WQE_INLINE const char *wqe_line_status_name(uint8_t s) {
    switch (s) {
    case WQE_LINE_STATUS_UNKNOWN:   return "unknown";
    case WQE_LINE_STATUS_UP:        return "up";
    case WQE_LINE_STATUS_DEGRADED:  return "degraded";
    case WQE_LINE_STATUS_CONGESTED: return "congested";
    case WQE_LINE_STATUS_DOWN:      return "down";
    case WQE_LINE_STATUS_PROBING:   return "probing";
    case WQE_LINE_STATUS_DISABLED:  return "disabled";
    default: return "?";
    }
}

WQE_INLINE uint32_t wqe_line_loss_pct(const WQE_LINE_STATE *l) {
    return l->loss_ppm / 10000;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 23 — Hash helper for consistent flow → line
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE uint32_t wqe_line_hash_flow(uint32_t flow_hash,
                                         uint32_t line_count,
                                         uint32_t seed) {
    if (line_count == 0) return 0;
    uint32_t h = flow_hash ^ seed;
    h *= 0x9E3779B1u;
    h ^= h >> 13;
    return h % line_count;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 24 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeLineRegistryAdd(WQE_LINE_MGR *mgr);
VOID        WqeLineRegistryRemove(WQE_LINE_MGR *mgr);

typedef int (*WQE_LINE_ITER_FN)(WQE_LINE_MGR *mgr, void *user);
uint32_t    WqeLineRegistryIterate(WQE_LINE_ITER_FN fn, void *user);
uint32_t    WqeLineRegistryCount(VOID);

/*
 * Tick all registered managers.
 */
VOID        WqeLineTickAll(WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_line.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_LINE_H */