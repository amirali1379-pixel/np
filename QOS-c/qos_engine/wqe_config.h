/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_config.h
 *
 *  QoS Engine — Configuration schema.
 *
 *  این فایل schema کامل تنظیمات را تعریف می‌کند:
 *      - بخش‌های Global / Detection / Classifier / Classes
 *      - بخش‌های Scheduler / AQM / Shaper / Lines
 *      - بخش‌های Stealth / Adaptive / Stats / Profiles
 *      - WQE_RULE — قلب سیستم با ۱۵۰+ کلید
 *
 *  منبع تنظیمات INI است (qos_rules.ini). ولی همین schema
 *  می‌تواند از JSON، runtime API، یا defaults هم پر شود.
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_CONFIG_H
#define WQE_CONFIG_H

#include "wqe_types.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 0 — Forward typedefs shared with module headers
 * ═══════════════════════════════════════════════════════════════════════
 *
 *  wqe_stealth.h and wqe_stats.h include this file. To avoid a circular
 *  dependency, the canonical typedef + #define list for the stealth
 *  "profile" enum lives HERE (in wqe_config.h). The matching preset
 *  functions are still implemented in wqe_stealth.c.
 *
 *  WQE_STEALTH_CFG (the engine config, owned by wqe_stealth.h) is a
 *  different type from WQE_STEALTH_CFG_INI (the INI-schema view used
 *  inside WQE_CONFIG).
 * ═══════════════════════════════════════════════════════════════════════ */

typedef uint32_t WQE_STEALTH_PROFILE;

#define WQE_STEALTH_PROFILE_NONE          0
#define WQE_STEALTH_PROFILE_ANTI_DPI      1
#define WQE_STEALTH_PROFILE_ANTI_QOS      2
#define WQE_STEALTH_PROFILE_SILENT_KILL   3
#define WQE_STEALTH_PROFILE_GAMING        4
#define WQE_STEALTH_PROFILE_BALANCED       5
#define WQE_STEALTH_PROFILE_AGGRESSIVE    6
#define WQE_STEALTH_PROFILE_CUSTOM        255

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Global section
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Global]
 *   version              = 2.0
 *   enabled              = 1
 *   log_level            = 3
 *   log_path             = ./wqe.log
 *   latency_budget_ms    = 20
 *   tick_interval_us     = 500
 *   timebeginperiod      = 1
 *   worker_threads       = 2
 *   parse_cache_size     = 4096
 *   fail_open            = 1
 *   hot_reload_ms        = 500
 *   aqm_drain_batch      = 32
 *   sched_max_batch      = 64
 *   queue_max_packets    = 65536
 *   queue_max_bytes      = 134217728
 *   shutdown_grace_ms    = 2000
 */

typedef struct WQE_GLOBAL_CFG_S {
    char        version[16];
    int         enabled;
    WQE_LOG_LEVEL log_level;
    char        log_path[260];
    uint32_t    latency_budget_ms;
    uint32_t    tick_interval_us;
    int         timebeginperiod;
    uint32_t    worker_threads;
    uint32_t    parse_cache_size;
    int         fail_open;
    uint32_t    hot_reload_ms;
    uint32_t    aqm_drain_batch;
    uint32_t    sched_max_batch;
    uint32_t    queue_max_packets;
    uint64_t    queue_max_bytes;
    uint32_t    shutdown_grace_ms;
} WQE_GLOBAL_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Detection section (109 flags)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Detection]
 *   109 boolean flags: det_size, det_pps, det_tls_sni, ...
 *
 *   We keep a bitset + per-flag weights.
 *   Weights let the user say "size matters 2x more than TTL"
 *   without touching code.
 *
 *   Setting weight to 0 disables that signal effectively.
 *   Setting weight negative inverts the signal (rare).
 */

typedef struct WQE_DETECT_CFG_S {
    WQE_DETECT_MASK  enabled;                          /* bit per feature */
    double           weight[WQE_FEATURE_COUNT];        /* 0.0 = ignore     */
    double           bias[WQE_FEATURE_COUNT];          /* additive bias    */
    uint32_t         window_ms;                        /* feature window   */
    uint32_t         min_samples;                      /* before classify  */
} WQE_DETECT_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Classifier section
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Classifier]
 *   min_confidence       = 0.55
 *   require_agreement    = 0.65
 *   fallback_class       = unknown
 *   fallback_action      = forward
 *   hysteresis_ms        = 500
 *   score_weights_path   = weights.ini
 *   ml_enable            = 0
 *   ml_model_path        = models/rf.bin
 *   top_k                = 3
 *   vote_min_methods     = 2
 *   default_class_min    = 15
 *   unknown_class_max    = 5
 */

typedef struct WQE_CLASSIFIER_CFG_S {
    double      min_confidence;
    double      require_agreement;
    WQE_CLASS   fallback_class;
    WQE_RESULT  fallback_action;
    uint32_t    hysteresis_ms;
    char        weights_path[260];
    int         ml_enable;
    char        ml_model_path[260];
    uint32_t    top_k;
    uint32_t    vote_min_methods;
    double      default_class_min;
    double      unknown_class_max;
} WQE_CLASSIFIER_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Class definition
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Classes]
 *   class_count        = 8
 *   class_0_name       = game
 *   class_0_score_min  = 15
 *   class_0_score_max  = 100
 *   class_0_policy     = fast_lane
 *   class_0_sched      = 7
 *   class_0_weight     = 128
 *   ...
 */

struct WQE_CLASS_DEF_S {
    uint32_t        id;
    char            name[WQE_MAX_CLASS_NAME];
    double          score_min;
    double          score_max;
    WQE_POLICY_KIND policy;
    uint32_t        sched_level;
    uint32_t        sched_weight;
    WQE_AQM_KIND    aqm_kind;              /* 0 = use global */
    uint8_t         dscp;                  /* 0 = no marking */
    int             dscp_set;
    uint32_t        cir_kbps;
    uint32_t        pir_kbps;
    WQE_DIRECTION   direction;            /* informational */
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Scheduler config
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Scheduler]
 *   algo                  = drr_strict
 *   levels                = 8
 *   level_0_weight        = 1
 *   level_0_strict        = 0
 *   ...
 *   level_7_weight        = 128
 *   level_7_strict        = 1
 *   fast_lane_max_bytes   = 256
 *   fast_lane_min_pps     = 20
 *   deadline_slack_ms     = 5
 *   quantum_default       = 1514
 *   deficit_rollover      = 1
 *   round_robin_granularity = 1
 */

typedef struct WQE_SCHED_CFG_S {
    WQE_SCHED_KIND kind;
    uint32_t       levels;
    uint32_t       level_weight[WQE_MAX_SCHED_LEVELS];
    uint32_t       level_strict[WQE_MAX_SCHED_LEVELS];
    uint32_t       fast_lane_max_bytes;
    uint32_t       fast_lane_min_pps;
    uint32_t       deadline_slack_ms;
    uint32_t       quantum_default;
    int            deficit_rollover;
    uint32_t       round_robin_granularity;
} WQE_SCHED_CFG;





/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Lines (multi-WAN)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Lines]
 *   line_count               = 2
 *   line_0_name              = WAN_A
 *   line_0_ifindex           = 12
 *   line_0_role              = primary
 *   line_0_up_kbps           = 50000
 *   line_0_down_kbps         = 200000
 *   line_0_rtt_ms            = 15
 *   line_0_cost              = 1
 *   line_0_weight            = 100
 *   line_0_enabled           = 1
 *   line_1_name              = WAN_B
 *   ...
 *   selector                 = least_loaded
 *   sticky_ms                = 30000
 *   rebalance_interval_ms    = 5000
 *   failover_rtt_ratio       = 2.0
 *   failover_loss_ppm        = 50000
 *   congestion_util_pct      = 90
 *   probe_interval_ms        = 1000
 *   probe_count              = 8
 */

struct WQE_LINE_S {
    uint32_t        id;
    char            name[WQE_MAX_LINE_NAME];
    uint32_t        ifindex;
    WQE_LINE_ROLE   role;
    uint32_t        up_kbps;
    uint32_t        down_kbps;
    uint32_t        rtt_ms;
    uint32_t        cost;
    uint32_t        weight;
    int             enabled;
};

typedef struct WQE_LINES_CFG_S {
    uint32_t        line_count;
    WQE_LINE        lines[WQE_MAX_LINES];
    WQE_SELECTOR    selector;
    uint32_t        sticky_ms;
    uint32_t        rebalance_interval_ms;
    double          failover_rtt_ratio;
    uint32_t        failover_loss_ppm;
    uint32_t        congestion_util_pct;
    uint32_t        probe_interval_ms;
    uint32_t        probe_count;
} WQE_LINES_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Stealth config
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Stealth]
 *   enable              = 0
 *   profile             = none
 *   desync_split        = 0
 *   desync_overlap      = 0
 *   desync_fake_ttl     = 0
 *   desync_frag         = 0
 *   fake_ttl_value      = 5
 *   sni_chunk_size      = 1
 *   sni_split_at        = 1
 *   tcp_ts_perturb      = 0
 *   tcp_ts_jitter_ms    = 0
 *   win_size_flip       = 0
 *   win_size_floor      = 0
 *   win_size_ceiling    = 65535
 *   ip_id_random        = 0
 *   ip_id_zero          = 0
 *   ip_id_seq           = 0
 *   corrupt_pct_default = 0
 *   reorder_prob_default= 40
 *   reorder_ms_default  = 0
 *   ramp_up_ms_default  = 3000
 *   frag_drop_default   = 0
 */

typedef struct WQE_STEALTH_CFG_INI_S {
    int                 enable;
    WQE_STEALTH_PROFILE profile;
    char                profile_name[WQE_MAX_DESYNC_PROFILE_LEN];

    int                 desync_split;
    int                 desync_overlap;
    int                 desync_fake_ttl;
    int                 desync_frag;

    uint8_t             fake_ttl_value;

    uint32_t            sni_chunk_size;
    uint32_t            sni_split_at;

    int                 tcp_ts_perturb;
    uint32_t            tcp_ts_jitter_ms;

    int                 win_size_flip;
    uint32_t            win_size_floor;
    uint32_t            win_size_ceiling;

    int                 ip_id_random;
    int                 ip_id_zero;
    int                 ip_id_seq;

    uint32_t            corrupt_pct_default;
    uint32_t            reorder_prob_default;
    uint32_t            reorder_ms_default;
    uint32_t            ramp_up_ms_default;
    int                 frag_drop_default;
} WQE_STEALTH_CFG_INI;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Adaptive config
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Adaptive]
 *   enable                = 1
 *   learning_rate         = 0.1
 *   history_s             = 60
 *   path_detect           = 1
 *   auto_tune_rules       = 0
 *   auto_tune_interval_s  = 30
 *   feedback_source       = local
 *   target_latency_ms     = 15
 *   target_loss_pct       = 0.5
 *   target_jitter_ms      = 5
 *   max_tuning_step       = 10
 *   min_samples_for_adapt = 50
 *   adapt_cooldown_s      = 60
 */

typedef struct WQE_ADAPT_CFG_S {
    int         enable;
    double      learning_rate;
    uint32_t    history_s;
    int         path_detect;
    int         auto_tune_rules;
    uint32_t    auto_tune_interval_s;
    int         feedback_source;      /* 0=local 1=remote 2=external */
    uint32_t    target_latency_ms;
    double      target_loss_pct;
    uint32_t    target_jitter_ms;
    uint32_t    max_tuning_step;
    uint32_t    min_samples_for_adapt;
    uint32_t    adapt_cooldown_s;
    /* Path-quality thresholds used by wqe_profiles.c (Mobile profile).
     * These were referenced before but not declared; added here so the
     * profile preset can store them. */
    double      path_rtt_ratio;      /* acceptable RTT degradation */
    double      path_loss_ratio;     /* acceptable loss ratio     */
    uint32_t    interval_s;          /* re-evaluation interval    */
} WQE_ADAPT_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Stats config
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Stats]
 *   sample_rate          = 1
 *   histogram_buckets    = 16
 *   rolling_window_s     = 60
 *   export               = json
 *   export_interval_s    = 10
 *   export_path          = ./stats
 *   per_flow_stats       = 1
 *   dump_feature_vectors = 0
 *   dump_dpi             = 0
 *   dump_matched_rules   = 0
 *   max_flow_snapshots   = 256
 *   histogram_lo_ns      = 0
 *   histogram_hi_ns      = 10000000
 */

typedef struct WQE_STATS_CFG_INI_S {
    uint32_t    sample_rate;
    uint32_t    histogram_buckets;
    uint32_t    rolling_window_s;
    int         export_kind;        /* 0=none 1=json 2=prom 3=csv */
    uint32_t    export_interval_s;
    char        export_path[260];
    int         per_flow_stats;
    int         dump_feature_vectors;
    int         dump_dpi;
    int         dump_matched_rules;
    uint32_t    max_flow_snapshots;
    uint64_t    histogram_lo_ns;
    uint64_t    histogram_hi_ns;
} WQE_STATS_CFG_INI;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Rule (the big one — 150+ keys)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * هر rule کامل شامل این اجزاست:
 *
 *   [RuleN]
 *     ─ Identity ─
 *     name, desc, enabled, priority, class, direction, tags
 *
 *     ─ Simple criteria ─
 *     proto, src_port_min/max, dst_port_min/max,
 *     size_min/max, src_cidr, dst_cidr, tcp_flags_set/not
 *
 *     ─ Advanced detection ─
 *     detect_* (40+ signal thresholds)
 *     detect_sni_patterns, detect_dns_qname
 *     detect_ja3_hash, detect_cert_cn
 *     detect_score_min
 *
 *     ─ Timing ─
 *     delay_ms, jitter_ms, jitter_dist, pacing_ms,
 *     burst, burst_cap, ramp_up_ms
 *
 *     ─ Reliability ─
 *     duplicate, fec_ratio, sample_rate
 *
 *     ─ Shaping ─
 *     rate_limit_pps, rate_limit_bps, cir_kbps, pir_kbps,
 *     burst_kb, cbs_bytes, pbs_bytes, tcm_mode
 *
 *     ─ QoS / Scheduling ─
 *     sched_level, sched_weight, aqm_override, dscp_mark
 *
 *     ─ Packet modification ─
 *     ttl_override, tos_override, mss_clamp, ip_id_random,
 *     win_size_override, tcp_ts_jitter, ecn_set
 *
 *     ─ Stealth ─
 *     frag_drop, reorder_ms, reorder_prob, corrupt_percent,
 *     desync_mode, sni_split, fake_ttl
 *
 *     ─ Line selection ─
 *     line_prefer, line_fallback, line_sticky
 *
 *     ─ Drop ─
 *     block, drop_percent, drop_burst_aware
 *
 *     ─ Stats / debug ─
 *     count, log_matches, log_reason
 *
 *     ─ Runtime counters (read-only) ─
 *     matched, dropped, duplicated, queued,
 *     shaped, corrupted, reordered, bytes_io
 */

struct WQE_RULE_S {
    /* ─── Identity ─── */
    WQE_RULE_ID   id;
    char          name[WQE_MAX_RULE_NAME];
    char          desc[WQE_MAX_RULE_DESC];
    int           enabled;
    uint32_t      priority;              /* 0..7, higher = first */
    WQE_CLASS     cls;
    WQE_DIRECTION direction;
    char          tags[WQE_MAX_RULE_TAGS][WQE_MAX_RULE_TAG_LEN];
    uint32_t      tag_count;

    /* ─── Simple criteria ─── */
    uint8_t       proto;                 /* 0=any, 6, 17, 1, 58 */
    uint16_t      src_port_min;
    uint16_t      src_port_max;
    uint16_t      dst_port_min;
    uint16_t      dst_port_max;
    uint32_t      size_min;
    uint32_t      size_max;
    uint32_t      src_ip;                /* 0 = any */
    uint32_t      src_ip_mask;
    uint32_t      dst_ip;
    uint32_t      dst_ip_mask;
    uint8_t       tcp_flags_set;         /* must be present */
    uint8_t       tcp_flags_not;         /* must NOT be present */
    uint8_t       tcp_flags_mask;
    int           fragment_require;      /* 0=any 1=only frag 2=no frag */

    /* ─── Advanced detection — signal mask + thresholds ─── */
    WQE_DETECT_MASK detect_mask;         /* which signals to evaluate */
    double        detect_score_min;      /* 0..100 */
    double        detect_score_max;

    /* rate / timing */
    uint32_t      detect_pps_min;
    uint32_t      detect_pps_max;
    uint32_t      detect_bps_min;
    uint32_t      detect_bps_max;
    uint32_t      detect_interval_min_ms;
    uint32_t      detect_interval_max_ms;

    /* flow shape */
    double        detect_symmetry_min;   /* 0..1 */
    double        detect_uldl_ratio_max; /* 0..∞ */
    double        detect_periodicity_min;/* 0..1 */
    double        detect_bimodality_min; /* 0..1 */
    double        detect_rate_stability_min; /* 0..1 */
    double        detect_ack_data_ratio_min; /* 0..1 */
    double        detect_retrans_max;    /* 0..1 */
    double        detect_ooo_max;        /* 0..1 */
    double        detect_slowstart_max;  /* 0..1 */
    uint32_t      detect_duration_min_s;
    uint32_t      detect_duration_max_s;
    uint32_t      detect_rtt_min_ms;
    uint32_t      detect_rtt_max_ms;
    uint32_t      detect_jitter_max_ms;
    uint32_t      detect_flow_count_host_min;
    uint32_t      detect_flow_count_host_max;
    uint32_t      detect_parallel_streams_min;
    uint32_t      detect_bytes_io_min;
    uint32_t      detect_bytes_io_max;
    uint32_t      detect_pktsize_min;
    uint32_t      detect_pktsize_max;
    uint32_t      detect_entropy_x100_min;
    uint32_t      detect_entropy_x100_max;

    /* DPI patterns */
    char          detect_sni_patterns[WQE_MAX_PATTERNS][WQE_MAX_PATTERN_LEN];
    uint32_t      detect_sni_pattern_count;
    char          detect_dns_qname[WQE_MAX_PATTERNS][WQE_MAX_PATTERN_LEN];
    uint32_t      detect_dns_qname_count;
    char          detect_ja3_hash[WQE_MAX_JA3_HASH_LEN + 1];
    char          detect_cert_cn[WQE_MAX_PATTERN_LEN];
    char          detect_cert_issuer[WQE_MAX_PATTERN_LEN];
    char          detect_alpn[WQE_MAX_ALPN_LEN];
    WQE_SNI_CATEGORY detect_sni_category;
    int           detect_sni_category_set;

    /* ─── Timing ─── */
    uint32_t      delay_ms;
    uint32_t      jitter_ms;
    WQE_JITTER_DIST jitter_dist;
    uint32_t      pacing_ms;
    uint32_t      burst;
    uint32_t      burst_cap;
    uint32_t      ramp_up_ms;

    /* ─── Reliability ─── */
    uint32_t      duplicate;             /* 0..N extra copies */
    uint32_t      fec_ratio;             /* 0=off, N=every Nth dup */
    uint32_t      sample_rate;           /* 1=all, N=1 in N */

    /* ─── Shaping ─── */
    uint32_t      rate_limit_pps;
    uint32_t      rate_limit_bps;
    uint32_t      cir_kbps;              /* committed information rate */
    uint32_t      pir_kbps;              /* peak information rate */
    uint32_t      burst_kb;
    uint32_t      cbs_bytes;
    uint32_t      pbs_bytes;
    WQE_TCM_MODE  tcm_mode;
    int           tcm_mode_set;

    /* ─── QoS / Scheduling ─── */
    uint32_t      sched_level;
    uint32_t      sched_weight;
    int           sched_level_set;
    int           sched_weight_set;
    WQE_AQM_KIND  aqm_override;          /* 0 = use class/global */
    uint8_t       dscp_mark;
    int           dscp_mark_set;

    /* ─── Packet modification ─── */
    uint8_t       ttl_override;
    int           ttl_override_set;
    uint8_t       tos_override;
    int           tos_override_set;
    uint16_t      mss_clamp;
    int           ip_id_random;
    int           ip_id_zero;
    int           ip_id_seq;
    uint32_t      win_size_override;
    int           win_size_override_set;
    uint32_t      tcp_ts_jitter;
    uint8_t       ecn_set;               /* 0=no, else ECN value */
    int           ecn_set_enable;

    /* ─── Stealth ─── */
    int             frag_drop;
    uint32_t        reorder_ms;
    uint32_t        reorder_prob;        /* 0..100, 0 disables */
    uint32_t        corrupt_percent;     /* 0..100 */
    uint32_t        corrupt_bytes;       /* how many bytes */
    WQE_DESYNC_MODE desync_mode;
    uint32_t        sni_split;           /* 0=off */
    uint32_t        fake_ttl;            /* 0=off */

    /* ─── Line selection ─── */
    char            line_prefer[WQE_MAX_LINE_NAME];
    char            line_fallback[WQE_MAX_LINE_NAME];
    int             line_sticky;

    /* ─── Drop ─── */
    int             block;
    uint32_t        drop_percent;        /* 0..100 */
    int             drop_burst_aware;
    /* PATCH 18: Aggressive Reaction Priority Mode.
     * When set, packets matching this rule are dropped UNCONDITIONALLY
     * whenever game traffic is currently active on the engine (i.e.
     * a game packet has been seen in the last game_active_window_ms
     * milliseconds). This is more aggressive than drop_burst_aware,
     * which only drops during actual game bursts. drop_during_gaming
     * drops for the entire duration of the gaming session.
     *
     * Use case: bulk OUT traffic (OneDrive sync, Telegram send,
     * Windows telemetry) should be silenced entirely while you're
     * in a game — not just throttled, DROPPED. This frees up upload
     * bandwidth for game packets and removes any chance of jitter
     * from background traffic competing for the queue.
     *
     * Default: 0 (off). Recommended for bulk_out_throttle rule
     * during competitive gaming sessions. */
    int             drop_during_gaming;

    /* ─── Stats / debug ─── */
    int             count;
    int             log_matches;
    int             log_reason;

    /* ─── Runtime counters (not loaded from config) ─── */
    volatile LONG64 matched;
    volatile LONG64 dropped;
    volatile LONG64 duplicated;
    volatile LONG64 queued;
    volatile LONG64 shaped;
    volatile LONG64 corrupted;
    volatile LONG64 reordered;
    volatile LONG64 modified;
    volatile LONG64 bytes_matched;

    /* ─── Rate-limit runtime state (1s window) ─── */
    volatile LONG64 rl_window_start_ms;
    volatile LONG64 rl_count_pps;
    volatile LONG64 rl_count_bps;

    /* ─── Sequence counter for FEC ─── */
    volatile LONG64 fec_counter;

    /* ─── Flow Controller (Smart Duplicate & HitReg) ─── */
    /* اگه 1 باشه، موتور فقط زمانی duplicate می‌کنه که شبکه سالم باشه */
    int             smart_duplicate;
    /* حداکثر پکت ارسالی در هر ثانیه (0 = نامحدود) */
    uint32_t        tx_rate_cap;
    /* آستانه‌ی packet loss (درصد) که اگه از این بیشتر بشه، duplicate قطع می‌شه */
    uint32_t        loss_threshold_pct;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Profile
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * [Profiles]
 *   active                = gaming
 *   profile_0_name        = balanced
 *   profile_0_path        = profiles/balanced.ini
 *   profile_1_name        = gaming
 *   profile_1_path        = profiles/gaming.ini
 *   ...
 *   auto_switch           = 1
 *   switch_trigger        = game_detected
 *   switch_cooldown_s     = 30
 */

typedef struct WQE_PROFILE_DEF_S {
    char          name[WQE_MAX_PROFILE_NAME];
    char          path[260];
    WQE_TIME_MS   last_activated_ms;
    int           active;
} WQE_PROFILE_DEF;

typedef struct WQE_PROFILES_CFG_INI_S {
    char              active_name[WQE_MAX_PROFILE_NAME];
    uint32_t          profile_count;
    WQE_PROFILE_DEF   profiles[WQE_MAX_PROFILES];
    int               auto_switch;
    char              switch_trigger[32];
    uint32_t          switch_cooldown_s;
} WQE_PROFILES_CFG_INI;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Master config
 * ═══════════════════════════════════════════════════════════════════════ */

struct WQE_CONFIG_S {
    /* Sections */
    WQE_GLOBAL_CFG       global;
    WQE_DETECT_CFG       detect;
    WQE_CLASSIFIER_CFG   classifier;
    WQE_SCHED_CFG        sched;

    WQE_LINES_CFG        lines;
    WQE_STEALTH_CFG_INI  stealth;    /* ← قبلاً WQE_STEALTH_CFG بود */

    WQE_STATS_CFG_INI    stats;      /* ← قبلاً WQE_STATS_CFG بود */
    WQE_PROFILES_CFG_INI profiles;   /* ← قبلاً WQE_PROFILES_CFG بود */

    /* Classes */
    uint32_t             class_count;
    WQE_CLASS_DEF        classes[WQE_MAX_CLASSES];

    /* Rules */
    uint32_t             rule_count;
    WQE_RULE             rules[WQE_MAX_RULES];

    /* Meta */
    WQE_TIME_MS          loaded_at_ms;
    char                 source_path[260];
    uint32_t             schema_version;
    uint64_t             content_hash;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Public API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Lifecycle:
 *   1. WqeConfigInit()
 *   2. WqeConfigLoad(path)        — loads + validates + installs
 *   3. ... use config via getters ...
 *   4. WqeConfigReload(path)      — hot reload (atomic swap)
 *   5. WqeConfigShutdown()
 *
 * All getters return internal pointers. They remain valid until the
 * next reload. Callers must NOT hold pointers across reload boundaries
 * unless they take a snapshot via WqeConfigSnapshot().
 */

WQE_STATUS  WqeConfigInit(void);
VOID        WqeConfigShutdown(void);

/* Load a config file from disk. Returns WQE_OK on success. */
WQE_STATUS  WqeConfigLoad(const char *path);

/* Hot reload — atomically swaps in a new config. Any in-flight packet
 * processing sees a consistent view (old or new, never mixed). */
WQE_STATUS  WqeConfigReload(const char *path);

/* Parse from a memory buffer (used by tests and IPC). */
WQE_STATUS  WqeConfigLoadBuffer(const char *buf, size_t len,
                                 const char *origin_hint);

/* Current config (read-only). Never NULL after successful Init. */
const WQE_CONFIG *WqeConfigGet(void);

/* Snapshot — copies entire config into caller-provided storage.
 * Returns WQE_OK, or WQE_ERR_NOMEM if *out is NULL and needs alloc. */
WQE_STATUS  WqeConfigSnapshot(WQE_CONFIG *out);
WQE_STATUS  WqeConfigSnapshotAlloc(WQE_CONFIG **out);
VOID        WqeConfigSnapshotFree(WQE_CONFIG *snap);

/* Locking — acquire for consistent multi-field reads. */
VOID        WqeConfigLock(void);
VOID        WqeConfigUnlock(void);

/* ─── Lookup helpers ─── */
WQE_RULE       *WqeConfigRuleById(uint32_t id);
WQE_RULE       *WqeConfigRuleByName(const char *name);
WQE_CLASS_DEF  *WqeConfigClassById(WQE_CLASS cls);
WQE_CLASS_DEF  *WqeConfigClassByName(const char *name);
WQE_LINE       *WqeConfigLineById(uint32_t id);
WQE_LINE       *WqeConfigLineByName(const char *name);

/* ─── Defaults ─── */
VOID        WqeConfigDefaults(WQE_CONFIG *cfg);
VOID        WqeConfigRuleDefaults(WQE_RULE *r);
VOID        WqeConfigClassDefaults(WQE_CLASS_DEF *c, WQE_CLASS cls);
VOID        WqeConfigLineDefaults(WQE_LINE *l, uint32_t id);

/* ─── Validation ─── */
typedef struct WQE_CONFIG_DIAG_S {
    uint32_t  errors;
    uint32_t  warnings;
    uint32_t  rules_checked;        /* ← اضافه شد */
    uint32_t  rules_unreachable;    /* ← اضافه شد */
    char      messages[64][256];
    uint32_t  msg_count;
} WQE_CONFIG_DIAG;

WQE_STATUS  WqeConfigValidate(const WQE_CONFIG *cfg,
                               WQE_CONFIG_DIAG *diag);

VOID        WqeConfigDiagPrint(const WQE_CONFIG_DIAG *diag);

/* ─── Field update (runtime) ─── */
/*
 * Hot-patch a single field in the live config without full reload.
 * `rule_id` is 0 for global-scope fields.
 * `key` is the INI key name (e.g. "delay_ms", "jitter_ms").
 * Returns WQE_OK on success, WQE_ERR_NOTFOUND for unknown key.
 */
WQE_STATUS  WqeConfigSetField(uint32_t rule_id, const char *key,
                               const char *value);

WQE_STATUS  WqeConfigSetRuleField(uint32_t rule_id, const char *key,
                                   const char *value);
WQE_STATUS  WqeConfigSetGlobalField(const char *key, const char *value);
WQE_STATUS  WqeConfigSetDetectionFlag(const char *flag, int value);
WQE_STATUS  WqeConfigSetAqmField(const char *key, const char *value);
WQE_STATUS  WqeConfigSetSchedField(const char *key, const char *value);
WQE_STATUS  WqeConfigSetLineField(uint32_t line_id, const char *key,
                                    const char *value);

/* ─── Rule enable / disable / priority reorder at runtime ─── */
WQE_STATUS  WqeConfigRuleEnable(uint32_t rule_id, int enable);
WQE_STATUS  WqeConfigRuleMove(uint32_t rule_id, uint32_t new_index);
WQE_STATUS  WqeConfigRuleSetPriority(uint32_t rule_id, uint32_t priority);

/* ─── Runtime rule add / remove (advanced) ─── */
WQE_STATUS  WqeConfigRuleAdd(const WQE_RULE *r, uint32_t *out_id);
WQE_STATUS  WqeConfigRuleRemove(uint32_t rule_id);

/* ─── Enumerate ─── */
uint32_t    WqeConfigRuleCount(void);
uint32_t    WqeConfigClassCount(void);
uint32_t    WqeConfigLineCount(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Key name registry
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Canonical INI key names. Config loader and runtime API both use
 * these strings to identify fields. Adding a new field means:
 *   1. add struct member
 *   2. add WQE_KEY_* constant
 *   3. add binding entry in wqe_config.c table
 */

#define WQE_KEY_NAME              "name"
#define WQE_KEY_DESC              "desc"
#define WQE_KEY_ENABLED           "enabled"
#define WQE_KEY_PRIORITY          "priority"
#define WQE_KEY_CLASS             "class"
#define WQE_KEY_DIRECTION         "direction"
#define WQE_KEY_TAGS              "tags"

#define WQE_KEY_PROTO             "proto"
#define WQE_KEY_SRC_PORT_MIN      "src_port_min"
#define WQE_KEY_SRC_PORT_MAX      "src_port_max"
#define WQE_KEY_DST_PORT_MIN      "dst_port_min"
#define WQE_KEY_DST_PORT_MAX      "dst_port_max"
#define WQE_KEY_SIZE_MIN          "size_min"
#define WQE_KEY_SIZE_MAX          "size_max"
#define WQE_KEY_SRC_CIDR          "src_cidr"
#define WQE_KEY_DST_CIDR          "dst_cidr"
#define WQE_KEY_TCP_FLAGS_SET     "tcp_flags_set"
#define WQE_KEY_TCP_FLAGS_NOT     "tcp_flags_not"

#define WQE_KEY_DETECT_SCORE_MIN  "detect_score_min"
#define WQE_KEY_DETECT_SCORE_MAX  "detect_score_max"
#define WQE_KEY_DETECT_PPS_MIN    "detect_pps_min"
#define WQE_KEY_DETECT_PPS_MAX    "detect_pps_max"
#define WQE_KEY_DETECT_BPS_MIN    "detect_bps_min"
#define WQE_KEY_DETECT_BPS_MAX    "detect_bps_max"
#define WQE_KEY_DETECT_SNI        "detect_sni_pattern"
#define WQE_KEY_DETECT_DNS        "detect_dns_qname"
#define WQE_KEY_DETECT_JA3        "detect_ja3_hash"
#define WQE_KEY_DETECT_CERT_CN    "detect_cert_cn"

#define WQE_KEY_DELAY_MS          "delay_ms"
#define WQE_KEY_JITTER_MS         "jitter_ms"
#define WQE_KEY_JITTER_DIST       "jitter_dist"
#define WQE_KEY_PACING_MS         "pacing_ms"
#define WQE_KEY_BURST             "burst"
#define WQE_KEY_BURST_CAP         "burst_cap"
#define WQE_KEY_RAMP_UP_MS        "ramp_up_ms"

#define WQE_KEY_DUPLICATE         "duplicate"
#define WQE_KEY_FEC_RATIO         "fec_ratio"
#define WQE_KEY_SAMPLE_RATE       "sample_rate"

#define WQE_KEY_RATE_LIMIT_PPS    "rate_limit_pps"
#define WQE_KEY_RATE_LIMIT_BPS    "rate_limit_bps"
#define WQE_KEY_CIR_KBPS          "cir_kbps"
#define WQE_KEY_PIR_KBPS          "pir_kbps"

#define WQE_KEY_SCHED_LEVEL       "sched_level"
#define WQE_KEY_SCHED_WEIGHT      "sched_weight"
#define WQE_KEY_AQM_OVERRIDE      "aqm_override"
#define WQE_KEY_DSCP_MARK         "dscp_mark"

#define WQE_KEY_TTL_OVERRIDE      "ttl_override"
#define WQE_KEY_TOS_OVERRIDE      "tos_override"
#define WQE_KEY_MSS_CLAMP         "mss_clamp"
#define WQE_KEY_IP_ID_RANDOM      "ip_id_random"
#define WQE_KEY_WIN_SIZE_OVERRIDE "win_size_override"
#define WQE_KEY_TCP_TS_JITTER     "tcp_ts_jitter"

#define WQE_KEY_FRAG_DROP         "frag_drop"
#define WQE_KEY_REORDER_MS        "reorder_ms"
#define WQE_KEY_REORDER_PROB      "reorder_prob"
#define WQE_KEY_CORRUPT_PERCENT   "corrupt_percent"
#define WQE_KEY_DESYNC_MODE       "desync_mode"
#define WQE_KEY_SNI_SPLIT         "sni_split"
#define WQE_KEY_FAKE_TTL          "fake_ttl"

#define WQE_KEY_LINE_PREFER       "line_prefer"
#define WQE_KEY_LINE_FALLBACK     "line_fallback"
#define WQE_KEY_LINE_STICKY       "line_sticky"

#define WQE_KEY_BLOCK             "block"
#define WQE_KEY_DROP_PERCENT      "drop_percent"
#define WQE_KEY_DROP_BURST_AWARE  "drop_burst_aware"

#define WQE_KEY_COUNT             "count"
#define WQE_KEY_LOG_MATCHES       "log_matches"
#define WQE_KEY_LOG_REASON        "log_reason"

/* ─── Flow Controller (Smart Duplicate & HitReg) ─── */
#define WQE_KEY_SMART_DUPLICATE   "smart_duplicate"
#define WQE_KEY_TX_RATE_CAP       "tx_rate_cap"
#define WQE_KEY_LOSS_THRESHOLD    "loss_threshold_pct"

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_config.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_CONFIG_H */