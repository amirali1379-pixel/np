/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_config.c
 *
 *  QoS Engine — Configuration loader / schema.
 *
 *  STANDALONE: وابسته به wqe_config.h, wqe_util.h, wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (اختیاری):
 *      - WqeConfigLoad از GetPrivateProfileString استفاده می‌کند
 *        (کاربر می‌تواند این را با parser اصلی برنامه جایگزین کند)
 *      - WqeConfigReload همان load را دوباره صدا می‌زند
 *      - WqeConfigSnapshot/GetField برای IPC استفاده می‌شود
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_config.h"
#include "wqe_util.h"
#include "wqe_types.h"
/* Pull in module constants used by the config loader:
 *   - WQE_EXPORT_NONE/JSON/PROMETHEUS/CSV, WQE_MAX_HISTOGRAM_BUCKETS  (wqe_stats.h)
 *   - WQE_STL_MAX_CORRUPT_BYTES                                        (wqe_stealth.h)
 *   - WQE_STEALTH_PROFILE_*                                            (via wqe_config.h)
 * Both headers include wqe_config.h — guards prevent re-include issues. */
#include "wqe_stats.h"
#include "wqe_stealth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CFG_STATE_S {
    CRITICAL_SECTION   lock;
    WQE_CONFIG        *current;          /* active config (heap) */
    WQE_CONFIG        *staging;          /* being loaded */
    int                initialized;
    uint32_t           generation;       /* increments on successful reload */
} WQE_CFG_STATE;

static WQE_CFG_STATE g_cfg = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Small helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static int cfg_bool(const char *s, int def) {
    int v;
    if (!s || !s[0]) return def;
    if (WqeParseBool(s, &v) == 0) return v;
    return def;
}

static uint32_t cfg_u32(const char *s, uint32_t def) {
    uint32_t v;
    if (!s || !s[0]) return def;
    if (WqeParseUint32(s, &v) == 0) return v;
    return def;
}

static uint64_t cfg_u64(const char *s, uint64_t def) {
    uint64_t v;
    if (!s || !s[0]) return def;
    if (WqeParseUint64(s, &v) == 0) return v;
    return def;
}

static double cfg_double(const char *s, double def) {
    char *end;
    double v;
    if (!s || !s[0]) return def;
    v = strtod(s, &end);
    if (end == s) return def;
    return v;
}

static uint32_t cfg_duration(const char *s, uint32_t def_ms) {
    uint32_t v;
    if (!s || !s[0]) return def_ms;
    if (WqeParseDuration(s, &v) == 0) return v;
    return def_ms;
}

static uint32_t cfg_rate(const char *s, uint32_t def_kbps) {
    uint32_t v;
    if (!s || !s[0]) return def_kbps;
    if (WqeParseRate(s, &v) == 0) return v;
    return def_kbps;
}

static uint32_t cfg_bytes(const char *s, uint32_t def) {
    uint32_t v;
    if (!s || !s[0]) return def;
    if (WqeParseBytes(s, &v) == 0) return v;
    return def;
}

static uint32_t cfg_percent(const char *s, uint32_t def) {
    uint32_t v;
    if (!s || !s[0]) return def;
    if (WqeParsePercent(s, &v) == 0) return v;
    return def;
}

/* ─── INI string getter wrapper ─── */
static void ini_get(const char *path, const char *section,
                    const char *key, const char *def,
                    char *out, uint32_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = 0;
    if (!path || !section || !key) {
        if (def) WqeStrCopy(out, out_sz, def);
        return;
    }
    GetPrivateProfileStringA(section, key, def ? def : "",
                              out, out_sz, path);
    /* Trim */
    WqeStrTrim(out);
}

static uint32_t ini_get_u32(const char *path, const char *section,
                             const char *key, uint32_t def)
{
    return (uint32_t)GetPrivateProfileIntA(section, key, (INT)def, path);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Defaults
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeConfigRuleDefaults(WQE_RULE *r) {
    if (!r) return;
    memset(r, 0, sizeof(*r));

    r->enabled = 1;
    r->cls = WQE_CLASS_UNKNOWN;
    r->direction = WQE_DIR_BOTH;

    /* port ranges default to full */
    r->src_port_min = 0;
    r->src_port_max = 0xFFFF;
    r->dst_port_min = 0;
    r->dst_port_max = 0xFFFF;

    /* size default unlimited */
    r->size_min = 0;
    r->size_max = 0;

    /* IP CIDR default any */
    r->src_ip = 0; r->src_ip_mask = 0;
    r->dst_ip = 0; r->dst_ip_mask = 0;

    /* timing defaults */
    r->delay_ms = 0;
    r->jitter_ms = 0;
    r->jitter_dist = WQE_JITTER_NONE;
    r->pacing_ms = 0;
    r->ramp_up_ms = 0;

    /* reliability */
    r->duplicate = 0;
    r->fec_ratio = 0;
    r->sample_rate = 0;

    /* shaping */
    r->rate_limit_pps = 0;
    r->rate_limit_bps = 0;
    r->cir_kbps = 0;
    r->pir_kbps = 0;
    r->burst_kb = 0;
    r->tcm_mode = WQE_TCM_TRTCM;

    /* scheduling */
    r->sched_level = 4;          /* middle */
    r->sched_weight = 16;
    r->aqm_override = WQE_AQM_NONE;
    r->dscp_mark = 0;
    r->dscp_mark_set = 0;
    r->sched_level_set = 0;
    r->sched_weight_set = 0;

    /* packet modification */
    r->ttl_override = 0;
    r->tos_override = 0;
    r->mss_clamp = 0;
    r->ip_id_random = 0;
    r->win_size_override = 0;
    r->win_size_override_set = 0;
    r->tcp_ts_jitter = 0;
    r->ecn_set = 0;
    r->ecn_set_enable = 0;

    /* stealth */
    r->frag_drop = 0;
    r->reorder_ms = 0;
    r->reorder_prob = 0;
    r->corrupt_percent = 0;
    r->corrupt_bytes = 1;
    r->desync_mode = WQE_DESYNC_NONE;
    r->sni_split = 0;
    r->fake_ttl = 0;

    /* Flow Controller (Smart Duplicate & HitReg) */
    r->smart_duplicate = 1;          /* ON by default */
    r->tx_rate_cap = 0;              /* 0 = unlimited */
    r->loss_threshold_pct = 20;      /* 20% loss → stop duplicate */

    /* line */
    r->line_prefer[0] = 0;
    r->line_fallback[0] = 0;
    r->line_sticky = 0;

    /* drop */
    r->block = 0;
    r->drop_percent = 0;
    r->drop_burst_aware = 0;
    r->drop_during_gaming = 0;

    /* stats */
    r->count = 0;
    r->log_matches = 0;
    r->log_reason = 0;

    /* detection */
    wqe_det_clear(&r->detect_mask);
    r->detect_score_min = 0.0;
    r->detect_score_max = 0.0;
    r->detect_sni_pattern_count = 0;
    r->detect_dns_qname_count = 0;
    r->detect_ja3_hash[0] = 0;
    r->detect_cert_cn[0] = 0;
    r->detect_cert_issuer[0] = 0;
    r->detect_alpn[0] = 0;
    r->detect_sni_category = WQE_SNI_UNKNOWN;
    r->detect_sni_category_set = 0;
    r->fragment_require = 0;
    r->tag_count = 0;
}

VOID WqeConfigClassDefaults(WQE_CLASS_DEF *c, WQE_CLASS cls) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->id = (uint32_t)cls;
    c->name[0] = 0;
    c->score_min = 0.0;
    c->score_max = 100.0;
    c->policy = WQE_POLICY_DEFAULT;
    c->sched_level = 4;
    c->sched_weight = 16;
    c->aqm_kind = WQE_AQM_NONE;
    c->dscp = 0;
    c->dscp_set = 0;
    c->cir_kbps = 0;
    c->pir_kbps = 0;
    c->direction = WQE_DIR_BOTH;

    /* builtin names */
    static const char *names[WQE_CLASS_MAX] = {
        "unknown", "game", "voip", "stream", "update",
        "browsing", "bulk", "dns", "interactive", "scavenger",
        "control", "background", "mail", "p2p", "malware", "custom"
    };
    if ((uint32_t)cls < WQE_CLASS_MAX) {
        WqeStrCopy(c->name, sizeof(c->name), names[cls]);
    }
}

VOID WqeConfigLineDefaults(WQE_LINE *l, uint32_t id) {
    if (!l) return;
    memset(l, 0, sizeof(*l));
    l->id = id;
    l->name[0] = 0;
    l->ifindex = 0;
    l->role = WQE_LINE_ROLE_PRIMARY;
    l->up_kbps = 0;
    l->down_kbps = 0;
    l->rtt_ms = 0;
    l->cost = 1;
    l->weight = 100;
    l->enabled = 1;
}

VOID WqeConfigDefaults(WQE_CONFIG *cfg) {
    uint32_t i;
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));

    cfg->schema_version = WQE_VERSION_NUMBER;

    /* ─── Global ─── */
    WqeStrCopy(cfg->global.version, sizeof(cfg->global.version),
                WQE_VERSION_STRING);
    cfg->global.enabled = 1;
    cfg->global.log_level = WQE_LOG_INFO;
    WqeStrCopy(cfg->global.log_path, sizeof(cfg->global.log_path),
                "wqe.log");
    cfg->global.latency_budget_ms = 20;
    cfg->global.tick_interval_us = 500;
    cfg->global.timebeginperiod = 1;
    cfg->global.worker_threads = 1;
    cfg->global.parse_cache_size = 4096;
    cfg->global.fail_open = 1;
    cfg->global.hot_reload_ms = 500;
    cfg->global.aqm_drain_batch = 32;
    cfg->global.sched_max_batch = 64;
    cfg->global.queue_max_packets = 65536;
    cfg->global.queue_max_bytes = 128ULL * 1024 * 1024;
    cfg->global.shutdown_grace_ms = 2000;

    /* ─── Detection ─── */
    wqe_det_clear(&cfg->detect.enabled);
    for (i = 0; i < WQE_FEATURE_COUNT; i++) {
        cfg->detect.weight[i] = 1.0;
        cfg->detect.bias[i] = 0.0;
    }
    cfg->detect.window_ms = 2000;
    cfg->detect.min_samples = 8;

    /* ─── Classifier ─── */
    cfg->classifier.min_confidence = 0.55;
    cfg->classifier.require_agreement = 0.65;
    cfg->classifier.fallback_class = WQE_CLASS_UNKNOWN;
    cfg->classifier.fallback_action = WQE_RESULT_PASS;
    cfg->classifier.hysteresis_ms = 500;
    WqeStrCopy(cfg->classifier.weights_path,
                sizeof(cfg->classifier.weights_path), "weights.ini");
    cfg->classifier.ml_enable = 0;
    cfg->classifier.ml_model_path[0] = 0;
    cfg->classifier.top_k = 3;
    cfg->classifier.vote_min_methods = 2;
    cfg->classifier.default_class_min = 15.0;
    cfg->classifier.unknown_class_max = 5.0;

    /* ─── Scheduler ─── */
    cfg->sched.kind = WQE_SCHED_HYBRID;
    cfg->sched.levels = WQE_MAX_SCHED_LEVELS;
    {
        static const uint32_t def_w[WQE_MAX_SCHED_LEVELS] =
            { 128, 64, 32, 16, 8, 4, 2, 1 };
        for (i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
            cfg->sched.level_weight[i] = def_w[i];
            cfg->sched.level_strict[i] = 0;
        }
        cfg->sched.level_strict[0] = 1;   /* top level strict */
    }
    cfg->sched.fast_lane_max_bytes = 256;
    cfg->sched.fast_lane_min_pps = 20;
    cfg->sched.deadline_slack_ms = 5;
    cfg->sched.quantum_default = 1514;
    cfg->sched.deficit_rollover = 1;
    cfg->sched.round_robin_granularity = 1;



    /* ─── Lines ─── */
    cfg->lines.line_count = 0;
    cfg->lines.selector = WQE_SELECT_LEAST_LOAD;
    cfg->lines.sticky_ms = 30000;
    cfg->lines.rebalance_interval_ms = 5000;
    cfg->lines.failover_rtt_ratio = 2.0;
    cfg->lines.failover_loss_ppm = 100000;
    cfg->lines.congestion_util_pct = 90;
    cfg->lines.probe_interval_ms = 1000;
    cfg->lines.probe_count = 8;

    /* ─── Stealth ─── */
    cfg->stealth.enable = 0;
    cfg->stealth.profile = WQE_STEALTH_PROFILE_NONE;
    WqeStrCopy(cfg->stealth.profile_name,
                sizeof(cfg->stealth.profile_name), "none");
    cfg->stealth.desync_split = 0;
    cfg->stealth.desync_overlap = 0;
    cfg->stealth.desync_fake_ttl = 0;
    cfg->stealth.desync_frag = 0;
    cfg->stealth.fake_ttl_value = 5;
    cfg->stealth.sni_chunk_size = 1;
    cfg->stealth.sni_split_at = 1;
    cfg->stealth.tcp_ts_perturb = 0;
    cfg->stealth.tcp_ts_jitter_ms = 0;
    cfg->stealth.win_size_flip = 0;
    cfg->stealth.win_size_floor = 0;
    cfg->stealth.win_size_ceiling = 65535;
    cfg->stealth.ip_id_random = 0;
    cfg->stealth.ip_id_zero = 0;
    cfg->stealth.ip_id_seq = 0;
    cfg->stealth.corrupt_pct_default = 0;
    cfg->stealth.reorder_prob_default = 40;
    cfg->stealth.reorder_ms_default = 0;
    cfg->stealth.ramp_up_ms_default = 3000;
    cfg->stealth.frag_drop_default = 0;


    /* ─── Stats ─── */
    cfg->stats.sample_rate = 1;
    cfg->stats.histogram_buckets = 16;
    cfg->stats.rolling_window_s = 60;
    cfg->stats.export_kind = WQE_EXPORT_NONE;
    cfg->stats.export_interval_s = 10;
    WqeStrCopy(cfg->stats.export_path,
                sizeof(cfg->stats.export_path), "./stats");
    cfg->stats.per_flow_stats = 0;
    cfg->stats.dump_feature_vectors = 0;
    cfg->stats.dump_dpi = 0;
    cfg->stats.dump_matched_rules = 0;
    cfg->stats.max_flow_snapshots = 256;
    cfg->stats.histogram_lo_ns = 0;
    cfg->stats.histogram_hi_ns = 10000000ULL;

    /* ─── Classes (builtin defaults) ─── */
    cfg->class_count = WQE_CLASS_MAX;
    for (i = 0; i < WQE_CLASS_MAX; i++) {
        WqeConfigClassDefaults(&cfg->classes[i], (WQE_CLASS)i);
    }

    /* ─── Rules: empty ─── */
    cfg->rule_count = 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Enum parsers (string → enum)
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_DIRECTION parse_direction(const char *s) {
    if (!s || !s[0]) return WQE_DIR_BOTH;
    if (WqeStrCaseCmp(s, "IN") == 0) return WQE_DIR_IN;
    if (WqeStrCaseCmp(s, "OUT") == 0) return WQE_DIR_OUT;
    if (WqeStrCaseCmp(s, "BOTH") == 0) return WQE_DIR_BOTH;
    if (WqeStrCaseCmp(s, "ANY") == 0) return WQE_DIR_ANY;
    if (WqeStrCaseCmp(s, "LOCAL") == 0) return WQE_DIR_LOCAL;
    return WQE_DIR_BOTH;
}

static const char *direction_to_str(WQE_DIRECTION d) {
    switch (d) {
    case WQE_DIR_IN:   return "IN";
    case WQE_DIR_OUT:  return "OUT";
    case WQE_DIR_BOTH: return "BOTH";
    case WQE_DIR_ANY:  return "ANY";
    case WQE_DIR_LOCAL:return "LOCAL";
    default:           return "BOTH";
    }
}

static uint8_t parse_proto(const char *s) {
    if (!s || !s[0]) return 0;
    if (WqeStrCaseCmp(s, "ANY") == 0)  return 0;
    if (WqeStrCaseCmp(s, "UDP") == 0)  return WQE_PROTO_UDP;
    if (WqeStrCaseCmp(s, "TCP") == 0)  return WQE_PROTO_TCP;
    if (WqeStrCaseCmp(s, "ICMP") == 0) return WQE_PROTO_ICMP;
    if (WqeStrCaseCmp(s, "ICMPV6") == 0) return WQE_PROTO_ICMPV6;
    if (WqeStrCaseCmp(s, "GRE") == 0)  return WQE_PROTO_GRE;
    if (WqeStrCaseCmp(s, "ESP") == 0)  return WQE_PROTO_ESP;
    if (WqeStrCaseCmp(s, "SCTP") == 0) return WQE_PROTO_SCTP;
    {
        uint32_t v;
        if (WqeParseUint32(s, &v) == 0 && v < 256) return (uint8_t)v;
    }
    return 0;
}

static const char *proto_to_str(uint8_t p) {
    switch (p) {
    case WQE_PROTO_TCP:    return "TCP";
    case WQE_PROTO_UDP:    return "UDP";
    case WQE_PROTO_ICMP:   return "ICMP";
    case WQE_PROTO_ICMPV6: return "ICMPv6";
    case WQE_PROTO_GRE:    return "GRE";
    case WQE_PROTO_ESP:    return "ESP";
    case WQE_PROTO_SCTP:   return "SCTP";
    case 0:                return "ANY";
    default:               return "?";
    }
}

static WQE_JITTER_DIST parse_jitter_dist(const char *s) {
    if (!s || !s[0]) return WQE_JITTER_NONE;
    if (WqeStrCaseCmp(s, "none") == 0)        return WQE_JITTER_NONE;
    if (WqeStrCaseCmp(s, "uniform") == 0)     return WQE_JITTER_UNIFORM;
    if (WqeStrCaseCmp(s, "gaussian") == 0)    return WQE_JITTER_GAUSSIAN;
    if (WqeStrCaseCmp(s, "normal") == 0)      return WQE_JITTER_GAUSSIAN;
    if (WqeStrCaseCmp(s, "pareto") == 0)      return WQE_JITTER_PARETO;
    if (WqeStrCaseCmp(s, "exponential") == 0) return WQE_JITTER_EXPONENTIAL;
    return WQE_JITTER_UNIFORM;
}

static const char *jitter_dist_to_str(WQE_JITTER_DIST d) {
    switch (d) {
    case WQE_JITTER_NONE:        return "none";
    case WQE_JITTER_UNIFORM:     return "uniform";
    case WQE_JITTER_GAUSSIAN:    return "gaussian";
    case WQE_JITTER_PARETO:      return "pareto";
    case WQE_JITTER_EXPONENTIAL: return "exponential";
    default:                     return "uniform";
    }
}

static WQE_CLASS parse_class(const char *s) {
    uint32_t i;
    if (!s || !s[0]) return WQE_CLASS_UNKNOWN;
    for (i = 0; i < WQE_CLASS_MAX; i++) {
        WQE_CLASS_DEF c;
        WqeConfigClassDefaults(&c, (WQE_CLASS)i);
        if (WqeStrCaseCmp(s, c.name) == 0) return (WQE_CLASS)i;
    }
    {
        uint32_t v;
        if (WqeParseUint32(s, &v) == 0 && v < WQE_CLASS_MAX)
            return (WQE_CLASS)v;
    }
    return WQE_CLASS_UNKNOWN;
}

static WQE_AQM_KIND parse_aqm_kind(const char *s) {
    if (!s || !s[0]) return WQE_AQM_NONE;
    if (WqeStrCaseCmp(s, "none") == 0)      return WQE_AQM_NONE;
    if (WqeStrCaseCmp(s, "codel") == 0)     return WQE_AQM_CODEL;
    if (WqeStrCaseCmp(s, "fq_codel") == 0)  return WQE_AQM_FQ_CODEL;
    if (WqeStrCaseCmp(s, "fq-codel") == 0)  return WQE_AQM_FQ_CODEL;
    if (WqeStrCaseCmp(s, "cake") == 0)      return WQE_AQM_CAKE;
    if (WqeStrCaseCmp(s, "pie") == 0)       return WQE_AQM_PIE;
    if (WqeStrCaseCmp(s, "sfq") == 0)       return WQE_AQM_SFQ;
    if (WqeStrCaseCmp(s, "blue") == 0)      return WQE_AQM_BLUE;
    if (WqeStrCaseCmp(s, "red") == 0)       return WQE_AQM_RED;
    if (WqeStrCaseCmp(s, "drr") == 0)       return WQE_AQM_DRR;
    return WQE_AQM_NONE;
}

static WQE_SCHED_KIND parse_sched_kind(const char *s) {
    if (!s || !s[0]) return WQE_SCHED_HYBRID;
    if (WqeStrCaseCmp(s, "fifo") == 0)   return WQE_SCHED_FIFO;
    if (WqeStrCaseCmp(s, "strict") == 0) return WQE_SCHED_STRICT;
    if (WqeStrCaseCmp(s, "drr") == 0)    return WQE_SCHED_DRR;
    if (WqeStrCaseCmp(s, "wfq") == 0)    return WQE_SCHED_WFQ;
    if (WqeStrCaseCmp(s, "htb") == 0)    return WQE_SCHED_HTB;
    if (WqeStrCaseCmp(s, "hybrid") == 0) return WQE_SCHED_HYBRID;
    return WQE_SCHED_HYBRID;
}

static WQE_SELECTOR parse_selector(const char *s) {
    if (!s || !s[0]) return WQE_SELECT_LEAST_LOAD;
    if (WqeStrCaseCmp(s, "least_loaded") == 0) return WQE_SELECT_LEAST_LOAD;
    if (WqeStrCaseCmp(s, "weighted") == 0)     return WQE_SELECT_WEIGHTED;
    if (WqeStrCaseCmp(s, "hash") == 0)         return WQE_SELECT_HASH;
    if (WqeStrCaseCmp(s, "sticky") == 0)       return WQE_SELECT_STICKY;
    if (WqeStrCaseCmp(s, "lowest_rtt") == 0)   return WQE_SELECT_LOWEST_RTT;
    if (WqeStrCaseCmp(s, "round_robin") == 0)  return WQE_SELECT_ROUND_ROBIN;
    return WQE_SELECT_LEAST_LOAD;
}

static WQE_LINE_ROLE parse_line_role(const char *s) {
    if (!s || !s[0]) return WQE_LINE_ROLE_PRIMARY;
    if (WqeStrCaseCmp(s, "primary") == 0) return WQE_LINE_ROLE_PRIMARY;
    if (WqeStrCaseCmp(s, "backup") == 0)  return WQE_LINE_ROLE_BACKUP;
    if (WqeStrCaseCmp(s, "weighted") == 0) return WQE_LINE_ROLE_WEIGHTED;
    if (WqeStrCaseCmp(s, "disabled") == 0) return WQE_LINE_ROLE_DISABLED;
    return WQE_LINE_ROLE_PRIMARY;
}

static WQE_TCM_MODE parse_tcm_mode(const char *s) {
    if (!s || !s[0]) return WQE_TCM_TRTCM;
    if (WqeStrCaseCmp(s, "srtcm") == 0) return WQE_TCM_SRTCM;
    if (WqeStrCaseCmp(s, "trtcm") == 0) return WQE_TCM_TRTCM;
    return WQE_TCM_TRTCM;
}

static WQE_DESYNC_MODE parse_desync(const char *s) {
    if (!s || !s[0]) return WQE_DESYNC_NONE;
    if (WqeStrCaseCmp(s, "none") == 0)     return WQE_DESYNC_NONE;
    if (WqeStrCaseCmp(s, "split") == 0)    return WQE_DESYNC_SPLIT;
    if (WqeStrCaseCmp(s, "overlap") == 0)  return WQE_DESYNC_OVERLAP;
    if (WqeStrCaseCmp(s, "fake_ttl") == 0) return WQE_DESYNC_FAKE_TTL;
    if (WqeStrCaseCmp(s, "frag") == 0)     return WQE_DESYNC_FRAG;
    if (WqeStrCaseCmp(s, "combo") == 0)    return WQE_DESYNC_COMBO;
    return WQE_DESYNC_NONE;
}

static uint8_t parse_dscp(const char *s) {
    if (!s || !s[0]) return 0;
    if (WqeStrCaseCmp(s, "EF") == 0)   return WQE_DSCP_EF;
    if (WqeStrCaseCmp(s, "CS0") == 0)  return WQE_DSCP_CS0;
    if (WqeStrCaseCmp(s, "CS1") == 0)  return WQE_DSCP_CS1;
    if (WqeStrCaseCmp(s, "CS2") == 0)  return WQE_DSCP_CS2;
    if (WqeStrCaseCmp(s, "CS3") == 0)  return WQE_DSCP_CS3;
    if (WqeStrCaseCmp(s, "CS4") == 0)  return WQE_DSCP_CS4;
    if (WqeStrCaseCmp(s, "CS5") == 0)  return WQE_DSCP_CS5;
    if (WqeStrCaseCmp(s, "CS6") == 0)  return WQE_DSCP_CS6;
    if (WqeStrCaseCmp(s, "CS7") == 0)  return WQE_DSCP_CS7;
    if (WqeStrCaseCmp(s, "AF11") == 0) return WQE_DSCP_AF11;
    if (WqeStrCaseCmp(s, "AF12") == 0) return WQE_DSCP_AF12;
    if (WqeStrCaseCmp(s, "AF13") == 0) return WQE_DSCP_AF13;
    if (WqeStrCaseCmp(s, "AF21") == 0) return WQE_DSCP_AF21;
    if (WqeStrCaseCmp(s, "AF22") == 0) return WQE_DSCP_AF22;
    if (WqeStrCaseCmp(s, "AF23") == 0) return WQE_DSCP_AF23;
    if (WqeStrCaseCmp(s, "AF31") == 0) return WQE_DSCP_AF31;
    if (WqeStrCaseCmp(s, "AF32") == 0) return WQE_DSCP_AF32;
    if (WqeStrCaseCmp(s, "AF33") == 0) return WQE_DSCP_AF33;
    if (WqeStrCaseCmp(s, "AF41") == 0) return WQE_DSCP_AF41;
    if (WqeStrCaseCmp(s, "AF42") == 0) return WQE_DSCP_AF42;
    if (WqeStrCaseCmp(s, "AF43") == 0) return WQE_DSCP_AF43;
    {
        uint32_t v;
        if (WqeParseUint32(s, &v) == 0 && v < 64) return (uint8_t)(v << 2);
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Load global / detection / classifier
 * ═══════════════════════════════════════════════════════════════════════ */

static void load_global(const char *path, WQE_GLOBAL_CFG *g) {
    char buf[512];
    ini_get(path, "Global", "version", WQE_VERSION_STRING,
             buf, sizeof(buf));
    WqeStrCopy(g->version, sizeof(g->version), buf);

    g->enabled = ini_get_u32(path, "Global", "enabled", 1) ? 1 : 0;

    ini_get(path, "Global", "log_level", "", buf, sizeof(buf));
    if (buf[0]) {
        if (WqeStrCaseCmp(buf, "off") == 0)   g->log_level = WQE_LOG_OFF;
        else if (WqeStrCaseCmp(buf, "err") == 0)   g->log_level = WQE_LOG_ERR;
        else if (WqeStrCaseCmp(buf, "warn") == 0)  g->log_level = WQE_LOG_WARN;
        else if (WqeStrCaseCmp(buf, "info") == 0)  g->log_level = WQE_LOG_INFO;
        else if (WqeStrCaseCmp(buf, "debug") == 0) g->log_level = WQE_LOG_DEBUG;
        else if (WqeStrCaseCmp(buf, "trace") == 0) g->log_level = WQE_LOG_TRACE;
        else g->log_level = (WQE_LOG_LEVEL)cfg_u32(buf, WQE_LOG_INFO);
    }

    ini_get(path, "Global", "log_path", "wqe.log", buf, sizeof(buf));
    WqeStrCopy(g->log_path, sizeof(g->log_path), buf);

    g->latency_budget_ms   = ini_get_u32(path, "Global", "latency_budget_ms", 20);
    g->tick_interval_us    = ini_get_u32(path, "Global", "tick_interval_us", 500);
    g->timebeginperiod     = ini_get_u32(path, "Global", "timebeginperiod", 1) ? 1 : 0;
    g->worker_threads      = ini_get_u32(path, "Global", "worker_threads", 1);
    g->parse_cache_size    = ini_get_u32(path, "Global", "parse_cache_size", 4096);
    g->fail_open           = ini_get_u32(path, "Global", "fail_open", 1) ? 1 : 0;
    g->hot_reload_ms       = ini_get_u32(path, "Global", "hot_reload_ms", 500);
    g->aqm_drain_batch     = ini_get_u32(path, "Global", "aqm_drain_batch", 32);
    g->sched_max_batch     = ini_get_u32(path, "Global", "sched_max_batch", 64);
    g->queue_max_packets   = ini_get_u32(path, "Global", "queue_max_packets", 65536);

    ini_get(path, "Global", "queue_max_bytes", "", buf, sizeof(buf));
    g->queue_max_bytes     = buf[0] ? cfg_bytes(buf, 128*1024*1024)
                                    : ini_get_u32(path, "Global",
                                                    "queue_max_bytes", 0);
    if (g->queue_max_bytes == 0) g->queue_max_bytes = 128ULL * 1024 * 1024;

    g->shutdown_grace_ms   = ini_get_u32(path, "Global",
                                            "shutdown_grace_ms", 2000);
}

/* Map: det_* name → WQE_FEATURE_IDX */
typedef struct { const char *name; int idx; } DET_MAP;

static const DET_MAP g_det_map[] = {
    { "det_size",           WQE_F_SIZE },
    { "det_size_dist",      WQE_F_SIZE_DIST },
    { "det_proto",          WQE_F_PROTO },
    { "det_srcport",        WQE_F_SRCPORT },
    { "det_dstport",        WQE_F_DSTPORT },
    { "det_srcip",          WQE_F_SRCIP },
    { "det_dstip",          WQE_F_DSTIP },
    { "det_ttl",            WQE_F_TTL },
    { "det_ipid",           WQE_F_IPID },
    { "det_ipflags",        WQE_F_IPFLAGS },
    { "det_fragoff",        WQE_F_FRAGOFF },
    { "det_tos",            WQE_F_TOS },
    { "det_ecn",            WQE_F_ECN },
    { "det_tcpflags",       WQE_F_TCPFLAGS },
    { "det_win",            WQE_F_WIN },
    { "det_tcpopt",         WQE_F_TCPOPT },
    { "det_tcpts",          WQE_F_TCPTS },
    { "det_tcphlen",        WQE_F_TCPHLEN },
    { "det_udplen",         WQE_F_UDPLEN },
    { "det_entropy",        WQE_F_ENTROPY },
    { "det_payload_magic",  WQE_F_PAYLOAD_MAGIC },
    { "det_payload_sig",    WQE_F_PAYLOAD_SIG },
    { "det_tls_sni",        WQE_F_TLS_SNI },
    { "det_quic_sni",       WQE_F_QUIC_SNI },
    { "det_tls_ver",        WQE_F_TLS_VER },
    { "det_tls_ciphers",    WQE_F_TLS_CIPHERS },
    { "det_http_host",      WQE_F_HTTP_HOST },
    { "det_http_ua",        WQE_F_HTTP_UA },
    { "det_dns_qname",      WQE_F_DNS_QNAME },
    { "det_dns_qtype",      WQE_F_DNS_QTYPE },
    { "det_quic_ver",       WQE_F_QUIC_VER },
    { "det_quic_cidlen",    WQE_F_QUIC_CIDLEN },

    { "det_pps",            WQE_F_PPS },
    { "det_bps",            WQE_F_BPS },
    { "det_interval_mean",  WQE_F_INTERVAL_MEAN },
    { "det_interval_var",   WQE_F_INTERVAL_VAR },
    { "det_tick_rate",      WQE_F_TICK_RATE },
    { "det_burst_len",      WQE_F_BURST_LEN },
    { "det_burst_gap",      WQE_F_BURST_GAP },
    { "det_symmetry",       WQE_F_SYMMETRY },
    { "det_uldl_ratio",     WQE_F_ULDL_RATIO },
    { "det_pktsize_mean",   WQE_F_PKTSIZE_MEAN },
    { "det_pktsize_std",    WQE_F_PKTSIZE_STD },
    { "det_pktsize_entropy",WQE_F_PKTSIZE_ENTROPY },
    { "det_flow_duration",  WQE_F_FLOW_DURATION },
    { "det_idle_periods",   WQE_F_IDLE_PERIODS },
    { "det_ack_data_ratio", WQE_F_ACK_DATA_RATIO },
    { "det_retrans",        WQE_F_RETRANS },
    { "det_ooo",            WQE_F_OOO },
    { "det_rtt",            WQE_F_RTT },
    { "det_rtt_var",        WQE_F_RTT_VAR },
    { "det_rtt_minmax",     WQE_F_RTT_MINMAX },
    { "det_win_dynamics",   WQE_F_WIN_DYNAMICS },
    { "det_slowstart",      WQE_F_SLOWSTART },
    { "det_cong_events",    WQE_F_CONG_EVENTS },
    { "det_seq_gaps",       WQE_F_SEQ_GAPS },
    { "det_rcvwin_growth",  WQE_F_RCVWIN_GROWTH },
    { "det_cwnd",           WQE_F_CWND },
    { "det_tcp_state",      WQE_F_TCP_STATE },
    { "det_conn_age",       WQE_F_CONN_AGE },
    { "det_since_last",     WQE_F_SINCE_LAST },
    { "det_bytes_io",       WQE_F_BYTES_IO },
    { "det_pktcount",       WQE_F_PKTCOUNT },
    { "det_peak_avg",       WQE_F_PEAK_AVG },
    { "det_rate_stability", WQE_F_RATE_STABILITY },
    { "det_periodicity",    WQE_F_PERIODICITY },
    { "det_spectral_entropy",WQE_F_SPECTRAL_ENTROPY },
    { "det_fractal",        WQE_F_FRACTAL },
    { "det_hurst",          WQE_F_HURST },
    { "det_bimodality",     WQE_F_BIMODALITY },

    { "det_flow_count_host",WQE_F_FLOW_COUNT_HOST },
    { "det_flow_count_subnet",WQE_F_FLOW_COUNT_SUBNET },
    { "det_corr_bursts",    WQE_F_CORR_BURSTS },
    { "det_parent_child",   WQE_F_PARENT_CHILD },
    { "det_bw_per_host",    WQE_F_BW_PER_HOST },
    { "det_asn_share",      WQE_F_ASN_SHARE },
    { "det_domain_share",   WQE_F_DOMAIN_SHARE },
    { "det_newflow_rate",   WQE_F_NEWFLOW_RATE },
    { "det_flow_churn",     WQE_F_FLOW_CHURN },
    { "det_parallel_streams",WQE_F_PARALLEL_STREAMS },
    { "det_crossflow_timing",WQE_F_CROSSFLOW_TIMING },
    { "det_host_profile",   WQE_F_HOST_PROFILE },

    { "det_ja3",            WQE_F_JA3 },
    { "det_ja3s",           WQE_F_JA3S },
    { "det_ja4",            WQE_F_JA4 },
    { "det_cert_cn",        WQE_F_CERT_CN },
    { "det_cert_issuer",    WQE_F_CERT_ISSUER },
    { "det_alpn",           WQE_F_ALPN },
    { "det_sni_category",   WQE_F_SNI_CATEGORY },
    { "det_dns_pattern",    WQE_F_DNS_PATTERN },
    { "det_quic_fp",        WQE_F_QUIC_FP },
    { "det_udp_sig",        WQE_F_UDP_SIG },

    { "det_line_id",        WQE_F_LINE_ID },
    { "det_line_congested", WQE_F_LINE_CONGESTED },
    { "det_time_of_day",    WQE_F_TIME_OF_DAY },
    { "det_day_of_week",    WQE_F_DAY_OF_WEEK },
    { "det_line_rtt",       WQE_F_LINE_RTT },
    { "det_total_bw",       WQE_F_TOTAL_BW },
    { "det_headroom",       WQE_F_HEADROOM },
    { "det_history_class",  WQE_F_HISTORY_CLASS },

    { "det_cosine",         WQE_F_COSINE },
    { "det_mahalanobis",    WQE_F_MAHALANOBIS },
    { "det_hmm",            WQE_F_HMM },
    { "det_gmm",            WQE_F_GMM },
    { "det_rf",             WQE_F_RF },
    { "det_kalman",         WQE_F_KALMAN },
    { "det_wavelet",        WQE_F_WAVELET },
    { "det_changepoint",    WQE_F_CHANGEPOINT },
    { "det_novelty",        WQE_F_NOVELTY },

    { NULL, -1 }
};

static void load_detection(const char *path, WQE_DETECT_CFG *d) {
    int i;
    char buf[128];

    /* reset mask to none; set enabled for those with value 1 */
    wqe_det_clear(&d->enabled);

    for (i = 0; g_det_map[i].name; i++) {
        ini_get(path, "Detection", g_det_map[i].name, "",
                 buf, sizeof(buf));
        if (!buf[0]) continue;
        if (buf[0] == '0' || buf[0] == 'n' || buf[0] == 'N' ||
            buf[0] == 'f' || buf[0] == 'F') {
            /* disabled */
            continue;
        }
        wqe_det_set(&d->enabled, (uint32_t)g_det_map[i].idx);

        /* optional per-feature weight: det_<name>_weight */
        char wkey[96];
        _snprintf_s(wkey, sizeof(wkey), _TRUNCATE,
                     "%s_weight", g_det_map[i].name);
        ini_get(path, "Detection", wkey, "", buf, sizeof(buf));
        if (buf[0]) d->weight[g_det_map[i].idx] = cfg_double(buf, 1.0);
    }

    d->window_ms = ini_get_u32(path, "Detection", "window_ms", 2000);
    d->min_samples = ini_get_u32(path, "Detection", "min_samples", 8);
}

static void load_classifier(const char *path, WQE_CLASSIFIER_CFG *c) {
    char buf[512];

    ini_get(path, "Classifier", "min_confidence", "",
             buf, sizeof(buf));
    if (buf[0]) c->min_confidence = cfg_double(buf, 0.55);

    ini_get(path, "Classifier", "require_agreement", "",
             buf, sizeof(buf));
    if (buf[0]) c->require_agreement = cfg_double(buf, 0.65);

    ini_get(path, "Classifier", "fallback_class", "", buf, sizeof(buf));
    if (buf[0]) c->fallback_class = parse_class(buf);

    ini_get(path, "Classifier", "fallback_action", "", buf, sizeof(buf));
    if (buf[0]) {
        if (WqeStrCaseCmp(buf, "forward") == 0) c->fallback_action = WQE_RESULT_PASS;
        else if (WqeStrCaseCmp(buf, "drop") == 0) c->fallback_action = WQE_RESULT_DROP;
    }

    c->hysteresis_ms = ini_get_u32(path, "Classifier", "hysteresis_ms", 500);

    ini_get(path, "Classifier", "score_weights_path", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(c->weights_path, sizeof(c->weights_path), buf);

    c->ml_enable = ini_get_u32(path, "Classifier", "ml_enable", 0) ? 1 : 0;

    ini_get(path, "Classifier", "ml_model_path", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(c->ml_model_path, sizeof(c->ml_model_path), buf);

    c->top_k = ini_get_u32(path, "Classifier", "top_k", 3);
    if (c->top_k < 1) c->top_k = 1;
    if (c->top_k > WQE_MAX_CLASSES) c->top_k = WQE_MAX_CLASSES;

    c->vote_min_methods = ini_get_u32(path, "Classifier", "vote_min_methods", 2);

    ini_get(path, "Classifier", "default_class_min", "", buf, sizeof(buf));
    if (buf[0]) c->default_class_min = cfg_double(buf, 15.0);

    ini_get(path, "Classifier", "unknown_class_max", "", buf, sizeof(buf));
    if (buf[0]) c->unknown_class_max = cfg_double(buf, 5.0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Load classes
 * ═══════════════════════════════════════════════════════════════════════ */

static void load_classes(const char *path, WQE_CONFIG *cfg) {
    uint32_t i, n;
    char key[64];
    char buf[256];

    /* first reset all */
    for (i = 0; i < WQE_CLASS_MAX; i++) {
        WqeConfigClassDefaults(&cfg->classes[i], (WQE_CLASS)i);
    }

    n = ini_get_u32(path, "Classes", "class_count", WQE_CLASS_MAX);
    if (n > WQE_CLASS_MAX) n = WQE_CLASS_MAX;
    cfg->class_count = n;

    for (i = 0; i < n; i++) {
        WQE_CLASS_DEF *c = &cfg->classes[i];
        c->id = i;

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_name", i);
        ini_get(path, "Classes", key, c->name, buf, sizeof(buf));
        if (buf[0]) WqeStrCopy(c->name, sizeof(c->name), buf);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_score_min", i);
        ini_get(path, "Classes", key, "", buf, sizeof(buf));
        if (buf[0]) c->score_min = cfg_double(buf, 0.0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_score_max", i);
        ini_get(path, "Classes", key, "", buf, sizeof(buf));
        if (buf[0]) c->score_max = cfg_double(buf, 100.0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_policy", i);
        ini_get(path, "Classes", key, "", buf, sizeof(buf));
        if (buf[0]) {
            if (WqeStrCaseCmp(buf, "fast_lane") == 0)
                c->policy = WQE_POLICY_FAST_LANE;
            else if (WqeStrCaseCmp(buf, "deadline") == 0)
                c->policy = WQE_POLICY_DEADLINE;
            else if (WqeStrCaseCmp(buf, "bulk_soft") == 0)
                c->policy = WQE_POLICY_BULK_SOFT;
            else if (WqeStrCaseCmp(buf, "bulk_throttle") == 0)
                c->policy = WQE_POLICY_BULK_THROTTLE;
            else if (WqeStrCaseCmp(buf, "interactive") == 0)
                c->policy = WQE_POLICY_INTERACTIVE;
            else if (WqeStrCaseCmp(buf, "scavenger") == 0)
                c->policy = WQE_POLICY_SCAVENGER;
            else if (WqeStrCaseCmp(buf, "priority_high") == 0)
                c->policy = WQE_POLICY_PRIORITY_HIGH;
            else if (WqeStrCaseCmp(buf, "drop") == 0)
                c->policy = WQE_POLICY_DROP_ALL;
            else
                c->policy = WQE_POLICY_DEFAULT;
        }

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_sched", i);
        c->sched_level = ini_get_u32(path, "Classes", key, 4);
        if (c->sched_level >= WQE_MAX_SCHED_LEVELS)
            c->sched_level = WQE_MAX_SCHED_LEVELS - 1;

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_weight", i);
        c->sched_weight = ini_get_u32(path, "Classes", key, 16);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_aqm", i);
        ini_get(path, "Classes", key, "", buf, sizeof(buf));
        if (buf[0]) c->aqm_kind = parse_aqm_kind(buf);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_dscp", i);
        ini_get(path, "Classes", key, "", buf, sizeof(buf));
        if (buf[0]) {
            c->dscp = parse_dscp(buf);
            c->dscp_set = 1;
        }

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_cir_kbps", i);
        c->cir_kbps = ini_get_u32(path, "Classes", key, 0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_pir_kbps", i);
        c->pir_kbps = ini_get_u32(path, "Classes", key, 0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "class_%u_direction", i);
        ini_get(path, "Classes", key, "", buf, sizeof(buf));
        if (buf[0]) c->direction = parse_direction(buf);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Load scheduler / aqm / shaper
 * ═══════════════════════════════════════════════════════════════════════ */

static void load_sched(const char *path, WQE_SCHED_CFG *s) {
    char buf[128];
    uint32_t i;

    ini_get(path, "Scheduler", "algo", "", buf, sizeof(buf));
    if (buf[0]) s->kind = parse_sched_kind(buf);

    s->levels = ini_get_u32(path, "Scheduler", "levels", WQE_MAX_SCHED_LEVELS);
    if (s->levels == 0 || s->levels > WQE_MAX_SCHED_LEVELS)
        s->levels = WQE_MAX_SCHED_LEVELS;

    for (i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        char key[64];

        _snprintf_s(key, sizeof(key), _TRUNCATE, "level_%u_weight", i);
        s->level_weight[i] = ini_get_u32(path, "Scheduler", key,
                                            s->level_weight[i]);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "level_%u_strict", i);
        s->level_strict[i] = ini_get_u32(path, "Scheduler", key,
                                            s->level_strict[i]) ? 1 : 0;
    }

    s->fast_lane_max_bytes = ini_get_u32(path, "Scheduler",
                                            "fast_lane_max_bytes", 256);
    s->fast_lane_min_pps   = ini_get_u32(path, "Scheduler",
                                            "fast_lane_min_pps", 20);
    s->deadline_slack_ms   = ini_get_u32(path, "Scheduler",
                                            "deadline_slack_ms", 5);
    s->quantum_default     = ini_get_u32(path, "Scheduler",
                                            "quantum_default", 1514);
    s->deficit_rollover    = ini_get_u32(path, "Scheduler",
                                            "deficit_rollover", 1) ? 1 : 0;
    s->round_robin_granularity = ini_get_u32(path, "Scheduler",
                                                "round_robin_granularity", 1);
}





/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Load lines
 * ═══════════════════════════════════════════════════════════════════════ */

static void load_lines(const char *path, WQE_LINES_CFG *L) {
    uint32_t i, n;
    char key[96];
    char buf[128];

    n = ini_get_u32(path, "Lines", "line_count", 0);
    if (n > WQE_MAX_LINES) n = WQE_MAX_LINES;
    L->line_count = n;

    for (i = 0; i < n; i++) {
        WQE_LINE *l = &L->lines[i];
        WqeConfigLineDefaults(l, i);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_name", i);
        ini_get(path, "Lines", key, "", buf, sizeof(buf));
        if (buf[0]) WqeStrCopy(l->name, sizeof(l->name), buf);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_ifindex", i);
        l->ifindex = ini_get_u32(path, "Lines", key, 0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_role", i);
        ini_get(path, "Lines", key, "", buf, sizeof(buf));
        if (buf[0]) l->role = parse_line_role(buf);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_up_kbps", i);
        l->up_kbps = ini_get_u32(path, "Lines", key, 0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_down_kbps", i);
        l->down_kbps = ini_get_u32(path, "Lines", key, 0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_rtt_ms", i);
        l->rtt_ms = ini_get_u32(path, "Lines", key, 0);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_cost", i);
        l->cost = ini_get_u32(path, "Lines", key, 1);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_weight", i);
        l->weight = ini_get_u32(path, "Lines", key, 100);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "line_%u_enabled", i);
        l->enabled = ini_get_u32(path, "Lines", key, 1) ? 1 : 0;
    }

    ini_get(path, "Lines", "selector", "", buf, sizeof(buf));
    if (buf[0]) L->selector = parse_selector(buf);

    L->sticky_ms = ini_get_u32(path, "Lines", "sticky_ms", 30000);
    L->rebalance_interval_ms = ini_get_u32(path, "Lines",
                                             "rebalance_interval_ms", 5000);

    ini_get(path, "Lines", "failover_rtt_ratio", "", buf, sizeof(buf));
    if (buf[0]) L->failover_rtt_ratio = cfg_double(buf, 2.0);

    L->failover_loss_ppm = ini_get_u32(path, "Lines", "failover_loss_ppm", 100000);
    L->congestion_util_pct = ini_get_u32(path, "Lines", "congestion_util_pct", 90);
    L->probe_interval_ms = ini_get_u32(path, "Lines", "probe_interval_ms", 1000);
    L->probe_count = ini_get_u32(path, "Lines", "probe_count", 8);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Load stealth / adaptive / stats / profiles
 * ═══════════════════════════════════════════════════════════════════════ */

static void load_stealth(const char *path, WQE_STEALTH_CFG_INI *s) {
    char buf[128];

    s->enable = ini_get_u32(path, "Stealth", "enable", 0) ? 1 : 0;

    ini_get(path, "Stealth", "profile", "", buf, sizeof(buf));
    if (buf[0]) {
        WqeStrCopy(s->profile_name, sizeof(s->profile_name), buf);
        if (WqeStrCaseCmp(buf, "none") == 0)
            s->profile = WQE_STEALTH_PROFILE_NONE;
        else if (WqeStrCaseCmp(buf, "anti_dpi") == 0)
            s->profile = WQE_STEALTH_PROFILE_ANTI_DPI;
        else if (WqeStrCaseCmp(buf, "anti_qos") == 0)
            s->profile = WQE_STEALTH_PROFILE_ANTI_QOS;
        else
            s->profile = WQE_STEALTH_PROFILE_CUSTOM;
    }

    s->desync_split    = ini_get_u32(path, "Stealth", "desync_split", 0) ? 1 : 0;
    s->desync_overlap  = ini_get_u32(path, "Stealth", "desync_overlap", 0) ? 1 : 0;
    s->desync_fake_ttl = ini_get_u32(path, "Stealth", "desync_fake_ttl", 0) ? 1 : 0;
    s->desync_frag     = ini_get_u32(path, "Stealth", "desync_frag", 0) ? 1 : 0;

    s->fake_ttl_value = (uint8_t)ini_get_u32(path, "Stealth",
                                                "fake_ttl_value", 5);

    s->sni_chunk_size = ini_get_u32(path, "Stealth", "sni_chunk_size", 1);
    s->sni_split_at   = ini_get_u32(path, "Stealth", "sni_split_at", 1);

    s->tcp_ts_perturb   = ini_get_u32(path, "Stealth", "tcp_ts_perturb", 0) ? 1 : 0;
    s->tcp_ts_jitter_ms = ini_get_u32(path, "Stealth", "tcp_ts_jitter_ms", 0);

    s->win_size_flip     = ini_get_u32(path, "Stealth", "win_size_flip", 0) ? 1 : 0;
    s->win_size_floor    = ini_get_u32(path, "Stealth", "win_size_floor", 0);
    s->win_size_ceiling  = ini_get_u32(path, "Stealth", "win_size_ceiling", 65535);

    s->ip_id_random = ini_get_u32(path, "Stealth", "ip_id_random", 0) ? 1 : 0;
    s->ip_id_zero   = ini_get_u32(path, "Stealth", "ip_id_zero", 0) ? 1 : 0;
    s->ip_id_seq    = ini_get_u32(path, "Stealth", "ip_id_seq", 0) ? 1 : 0;

    s->corrupt_pct_default = ini_get_u32(path, "Stealth",
                                            "corrupt_pct_default", 0);
    if (s->corrupt_pct_default > 100) s->corrupt_pct_default = 100;

    s->reorder_prob_default = ini_get_u32(path, "Stealth",
                                            "reorder_prob_default", 40);
    if (s->reorder_prob_default > 100) s->reorder_prob_default = 100;

    s->reorder_ms_default = ini_get_u32(path, "Stealth",
                                            "reorder_ms_default", 0);
    s->ramp_up_ms_default = ini_get_u32(path, "Stealth",
                                            "ramp_up_ms_default", 3000);
    s->frag_drop_default  = ini_get_u32(path, "Stealth",
                                            "frag_drop_default", 0) ? 1 : 0;
}



static void load_stats(const char *path, WQE_STATS_CFG_INI *s) {
    char buf[128];

    s->sample_rate = ini_get_u32(path, "Stats", "sample_rate", 1);
    if (s->sample_rate == 0) s->sample_rate = 1;

    s->histogram_buckets = ini_get_u32(path, "Stats", "histogram_buckets", 16);
    if (s->histogram_buckets > WQE_MAX_HISTOGRAM_BUCKETS)
        s->histogram_buckets = WQE_MAX_HISTOGRAM_BUCKETS;

    s->rolling_window_s = ini_get_u32(path, "Stats", "rolling_window_s", 60);

    ini_get(path, "Stats", "export", "", buf, sizeof(buf));
    if (buf[0]) {
        if (WqeStrCaseCmp(buf, "none") == 0) s->export_kind = WQE_EXPORT_NONE;
        else if (WqeStrCaseCmp(buf, "json") == 0) s->export_kind = WQE_EXPORT_JSON;
        else if (WqeStrCaseCmp(buf, "prometheus") == 0) s->export_kind = WQE_EXPORT_PROMETHEUS;
        else if (WqeStrCaseCmp(buf, "csv") == 0) s->export_kind = WQE_EXPORT_CSV;
    }

    s->export_interval_s = ini_get_u32(path, "Stats", "export_interval_s", 10);

    ini_get(path, "Stats", "export_path", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(s->export_path, sizeof(s->export_path), buf);

    s->per_flow_stats = ini_get_u32(path, "Stats", "per_flow_stats", 0) ? 1 : 0;
    s->dump_feature_vectors = ini_get_u32(path, "Stats",
                                            "dump_feature_vectors", 0) ? 1 : 0;
    s->dump_dpi = ini_get_u32(path, "Stats", "dump_dpi", 0) ? 1 : 0;
    s->dump_matched_rules = ini_get_u32(path, "Stats",
                                        "dump_matched_rules", 0) ? 1 : 0;
    s->max_flow_snapshots = ini_get_u32(path, "Stats",
                                        "max_flow_snapshots", 256);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Load one rule
 * ═══════════════════════════════════════════════════════════════════════ */

static void split_csv_into(const char *csv, char out[][WQE_MAX_PATTERN_LEN],
                            uint32_t max, uint32_t *out_count)
{
    char buf[2048];
    char *parts[WQE_MAX_PATTERNS];
    uint32_t n, i;

    *out_count = 0;
    if (!csv || !csv[0]) return;

    WqeStrCopy(buf, sizeof(buf), csv);
    n = WqeStrSplit(buf, ',', parts, max);
    for (i = 0; i < n && i < max; i++) {
        WqeStrTrim(parts[i]);
        if (parts[i][0] == 0) continue;
        WqeStrCopy(out[*out_count], WQE_MAX_PATTERN_LEN, parts[i]);
        (*out_count)++;
    }
}

static int load_rule(const char *path, uint32_t idx, WQE_RULE *r) {
    char section[32];
    char buf[2048];
    char tmp[128];

    _snprintf_s(section, sizeof(section), _TRUNCATE, "Rule%u", idx + 1);

    ini_get(path, section, "name", "", buf, sizeof(buf));
    if (!buf[0]) return 0;   /* no such section */

    WqeConfigRuleDefaults(r);
    r->id = idx + 1;
    WqeStrCopy(r->name, sizeof(r->name), buf);

    ini_get(path, section, "desc", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->desc, sizeof(r->desc), buf);

    r->enabled = ini_get_u32(path, section, "enabled", 1) ? 1 : 0;

    ini_get(path, section, "direction", "", buf, sizeof(buf));
    r->direction = parse_direction(buf);

    ini_get(path, section, "class", "", buf, sizeof(buf));
    if (buf[0]) r->cls = parse_class(buf);

    r->priority = ini_get_u32(path, section, "priority", 0);

    /* ─── Simple criteria ─── */
    ini_get(path, section, "proto", "", buf, sizeof(buf));
    r->proto = parse_proto(buf);

    r->src_port_min = (uint16_t)ini_get_u32(path, section, "src_port_min", 0);
    r->src_port_max = (uint16_t)ini_get_u32(path, section, "src_port_max", 0xFFFF);
    r->dst_port_min = (uint16_t)ini_get_u32(path, section, "dst_port_min", 0);
    r->dst_port_max = (uint16_t)ini_get_u32(path, section, "dst_port_max", 0xFFFF);
    r->size_min     = ini_get_u32(path, section, "size_min", 0);
    r->size_max     = ini_get_u32(path, section, "size_max", 0);

    ini_get(path, section, "src_cidr", "", buf, sizeof(buf));
    if (buf[0]) WqeParseCidr(buf, &r->src_ip, &r->src_ip_mask);

    ini_get(path, section, "dst_cidr", "", buf, sizeof(buf));
    if (buf[0]) WqeParseCidr(buf, &r->dst_ip, &r->dst_ip_mask);

    ini_get(path, section, "tcp_flags_set", "", buf, sizeof(buf));
    if (buf[0]) {
        if (WqeStrCaseStr(buf, "SYN")) r->tcp_flags_set |= WQE_TCP_SYN;
        if (WqeStrCaseStr(buf, "ACK")) r->tcp_flags_set |= WQE_TCP_ACK;
        if (WqeStrCaseStr(buf, "FIN")) r->tcp_flags_set |= WQE_TCP_FIN;
        if (WqeStrCaseStr(buf, "RST")) r->tcp_flags_set |= WQE_TCP_RST;
        if (WqeStrCaseStr(buf, "PSH")) r->tcp_flags_set |= WQE_TCP_PSH;
        if (WqeStrCaseStr(buf, "URG")) r->tcp_flags_set |= WQE_TCP_URG;
    }

    ini_get(path, section, "tcp_flags_not", "", buf, sizeof(buf));
    if (buf[0]) {
        if (WqeStrCaseStr(buf, "SYN")) r->tcp_flags_not |= WQE_TCP_SYN;
        if (WqeStrCaseStr(buf, "ACK")) r->tcp_flags_not |= WQE_TCP_ACK;
        if (WqeStrCaseStr(buf, "FIN")) r->tcp_flags_not |= WQE_TCP_FIN;
        if (WqeStrCaseStr(buf, "RST")) r->tcp_flags_not |= WQE_TCP_RST;
    }

    /* ─── Detection score ─── */
    ini_get(path, section, "detect_score_min", "", buf, sizeof(buf));
    if (buf[0]) r->detect_score_min = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_score_max", "", buf, sizeof(buf));
    if (buf[0]) r->detect_score_max = cfg_double(buf, 0.0);

    /* ─── Rate / timing detection ─── */
    r->detect_pps_min = ini_get_u32(path, section, "detect_pps_min", 0);
    r->detect_pps_max = ini_get_u32(path, section, "detect_pps_max", 0);
    r->detect_bps_min = ini_get_u32(path, section, "detect_bps_min", 0);
    r->detect_bps_max = ini_get_u32(path, section, "detect_bps_max", 0);
    r->detect_interval_min_ms = ini_get_u32(path, section,
                                             "detect_interval_min_ms", 0);
    r->detect_interval_max_ms = ini_get_u32(path, section,
                                             "detect_interval_max_ms", 0);

    ini_get(path, section, "detect_symmetry_min", "", buf, sizeof(buf));
    if (buf[0]) r->detect_symmetry_min = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_uldl_ratio_max", "", buf, sizeof(buf));
    if (buf[0]) r->detect_uldl_ratio_max = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_periodicity_min", "", buf, sizeof(buf));
    if (buf[0]) r->detect_periodicity_min = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_bimodality_min", "", buf, sizeof(buf));
    if (buf[0]) r->detect_bimodality_min = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_rate_stability_min", "", buf, sizeof(buf));
    if (buf[0]) r->detect_rate_stability_min = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_ack_data_ratio_min", "", buf, sizeof(buf));
    if (buf[0]) r->detect_ack_data_ratio_min = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_retrans_max", "", buf, sizeof(buf));
    if (buf[0]) r->detect_retrans_max = cfg_double(buf, 0.0);

    ini_get(path, section, "detect_ooo_max", "", buf, sizeof(buf));
    if (buf[0]) r->detect_ooo_max = cfg_double(buf, 0.0);

    r->detect_duration_min_s = ini_get_u32(path, section,
                                            "detect_duration_min_s", 0);
    r->detect_duration_max_s = ini_get_u32(path, section,
                                            "detect_duration_max_s", 0);
    r->detect_rtt_min_ms = ini_get_u32(path, section, "detect_rtt_min_ms", 0);
    r->detect_rtt_max_ms = ini_get_u32(path, section, "detect_rtt_max_ms", 0);
    r->detect_jitter_max_ms = ini_get_u32(path, section,
                                            "detect_jitter_max_ms", 0);
    r->detect_flow_count_host_min = ini_get_u32(path, section,
                                                 "detect_flow_count_host_min", 0);
    r->detect_flow_count_host_max = ini_get_u32(path, section,
                                                 "detect_flow_count_host_max", 0);
    r->detect_parallel_streams_min = ini_get_u32(path, section,
                                                  "detect_parallel_streams_min", 0);
    r->detect_bytes_io_min = ini_get_u32(path, section,
                                          "detect_bytes_io_min", 0);
    r->detect_bytes_io_max = ini_get_u32(path, section,
                                          "detect_bytes_io_max", 0);
    r->detect_pktsize_min = ini_get_u32(path, section,
                                         "detect_pktsize_min", 0);
    r->detect_pktsize_max = ini_get_u32(path, section,
                                         "detect_pktsize_max", 0);
    r->detect_entropy_x100_min = ini_get_u32(path, section,
                                              "detect_entropy_x100_min", 0);
    r->detect_entropy_x100_max = ini_get_u32(path, section,
                                              "detect_entropy_x100_max", 0);

    /* ─── DPI patterns ─── */
    ini_get(path, section, "detect_sni_pattern", "", buf, sizeof(buf));
    if (buf[0]) {
        split_csv_into(buf, r->detect_sni_patterns,
                        WQE_MAX_PATTERNS,
                        &r->detect_sni_pattern_count);
    }

    ini_get(path, section, "detect_dns_qname", "", buf, sizeof(buf));
    if (buf[0]) {
        split_csv_into(buf, r->detect_dns_qname,
                        WQE_MAX_PATTERNS,
                        &r->detect_dns_qname_count);
    }

    ini_get(path, section, "detect_ja3_hash", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->detect_ja3_hash,
                            sizeof(r->detect_ja3_hash), buf);

    ini_get(path, section, "detect_cert_cn", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->detect_cert_cn,
                            sizeof(r->detect_cert_cn), buf);

    ini_get(path, section, "detect_cert_issuer", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->detect_cert_issuer,
                            sizeof(r->detect_cert_issuer), buf);

    ini_get(path, section, "detect_alpn", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->detect_alpn,
                            sizeof(r->detect_alpn), buf);

    ini_get(path, section, "detect_sni_category", "", buf, sizeof(buf));
    if (buf[0]) {
        /* map string → enum */
        if (WqeStrCaseCmp(buf, "game") == 0) r->detect_sni_category = WQE_SNI_GAME;
        else if (WqeStrCaseCmp(buf, "stream") == 0) r->detect_sni_category = WQE_SNI_STREAM;
        else if (WqeStrCaseCmp(buf, "update") == 0) r->detect_sni_category = WQE_SNI_UPDATE;
        else if (WqeStrCaseCmp(buf, "voip") == 0) r->detect_sni_category = WQE_SNI_VOIP;
        else if (WqeStrCaseCmp(buf, "cdn") == 0) r->detect_sni_category = WQE_SNI_CDN;
        else if (WqeStrCaseCmp(buf, "cloud") == 0) r->detect_sni_category = WQE_SNI_CLOUD;
        else if (WqeStrCaseCmp(buf, "social") == 0) r->detect_sni_category = WQE_SNI_SOCIAL;
        else if (WqeStrCaseCmp(buf, "browsing") == 0) r->detect_sni_category = WQE_SNI_BROWSING;
        else if (WqeStrCaseCmp(buf, "vpn") == 0) r->detect_sni_category = WQE_SNI_VPN;
        else if (WqeStrCaseCmp(buf, "p2p") == 0) r->detect_sni_category = WQE_SNI_P2P;
        r->detect_sni_category_set = 1;
    }

    /* ─── Timing actions ─── */
    r->delay_ms = ini_get_u32(path, section, "delay_ms", 0);
    r->jitter_ms = ini_get_u32(path, section, "jitter_ms", 0);

    ini_get(path, section, "jitter_dist", "", buf, sizeof(buf));
    if (buf[0]) r->jitter_dist = parse_jitter_dist(buf);
    else if (r->jitter_ms > 0) r->jitter_dist = WQE_JITTER_UNIFORM;

    r->pacing_ms = ini_get_u32(path, section, "pacing_ms", 0);
    r->burst = ini_get_u32(path, section, "burst", 0);
    r->burst_cap = ini_get_u32(path, section, "burst_cap", 0);
    r->ramp_up_ms = ini_get_u32(path, section, "ramp_up_ms", 0);

    /* ─── Reliability ─── */
    r->duplicate = ini_get_u32(path, section, "duplicate", 0);
    if (r->duplicate > 16) r->duplicate = 16;

    r->fec_ratio = ini_get_u32(path, section, "fec_ratio", 0);
    r->sample_rate = ini_get_u32(path, section, "sample_rate", 0);

    /* ─── Shaping ─── */
    r->rate_limit_pps = ini_get_u32(path, section, "rate_limit_pps", 0);
    r->rate_limit_bps = ini_get_u32(path, section, "rate_limit_bps", 0);

    ini_get(path, section, "rate_limit", "", buf, sizeof(buf));
    if (buf[0]) r->rate_limit_pps = cfg_rate(buf, r->rate_limit_pps);

    r->cir_kbps = ini_get_u32(path, section, "cir_kbps", 0);
    r->pir_kbps = ini_get_u32(path, section, "pir_kbps", 0);
    r->burst_kb = ini_get_u32(path, section, "burst_kb", 0);
    r->cbs_bytes = ini_get_u32(path, section, "cbs_bytes", 0);
    r->pbs_bytes = ini_get_u32(path, section, "pbs_bytes", 0);

    ini_get(path, section, "tcm_mode", "", buf, sizeof(buf));
    if (buf[0]) {
        r->tcm_mode = parse_tcm_mode(buf);
        r->tcm_mode_set = 1;
    }

    /* ─── Scheduling ─── */
    {
        uint32_t v = ini_get_u32(path, section, "priority", 0xFFFFFFFFu);
        if (v != 0xFFFFFFFFu) {
            /* legacy "priority" — map to sched_level */
            r->sched_level = v;
            if (r->sched_level >= WQE_MAX_SCHED_LEVELS)
                r->sched_level = WQE_MAX_SCHED_LEVELS - 1;
            r->sched_level_set = 1;
        }
    }

    ini_get(path, section, "sched_level", "", buf, sizeof(buf));
    if (buf[0]) {
        r->sched_level = cfg_u32(buf, r->sched_level);
        if (r->sched_level >= WQE_MAX_SCHED_LEVELS)
            r->sched_level = WQE_MAX_SCHED_LEVELS - 1;
        r->sched_level_set = 1;
    }

    ini_get(path, section, "sched_weight", "", buf, sizeof(buf));
    if (buf[0]) {
        r->sched_weight = cfg_u32(buf, r->sched_weight);
        r->sched_weight_set = 1;
    }

    ini_get(path, section, "aqm_override", "", buf, sizeof(buf));
    if (buf[0]) r->aqm_override = parse_aqm_kind(buf);

    ini_get(path, section, "dscp_mark", "", buf, sizeof(buf));
    if (buf[0]) {
        r->dscp_mark = parse_dscp(buf);
        r->dscp_mark_set = 1;
    }

    /* ─── Packet modification ─── */
    ini_get(path, section, "ttl_override", "", buf, sizeof(buf));
    if (buf[0]) {
        r->ttl_override = (uint8_t)cfg_u32(buf, 0);
        r->ttl_override_set = 1;
    }

    ini_get(path, section, "tos_override", "", buf, sizeof(buf));
    if (buf[0]) {
        r->tos_override = (uint8_t)cfg_u32(buf, 0);
        r->tos_override_set = 1;
    }

    ini_get(path, section, "mss_clamp", "", buf, sizeof(buf));
    if (buf[0]) r->mss_clamp = (uint16_t)cfg_u32(buf, 0);

    r->ip_id_random = ini_get_u32(path, section, "ip_id_random", 0) ? 1 : 0;
    r->ip_id_zero   = ini_get_u32(path, section, "ip_id_zero", 0) ? 1 : 0;
    r->ip_id_seq    = ini_get_u32(path, section, "ip_id_seq", 0) ? 1 : 0;

    ini_get(path, section, "win_size_override", "", buf, sizeof(buf));
    if (buf[0]) {
        r->win_size_override = cfg_u32(buf, 0);
        r->win_size_override_set = 1;
    }

    r->tcp_ts_jitter = ini_get_u32(path, section, "tcp_ts_jitter", 0);

    ini_get(path, section, "ecn_set", "", buf, sizeof(buf));
    if (buf[0]) {
        r->ecn_set = (uint8_t)cfg_u32(buf, 0);
        r->ecn_set_enable = 1;
    }

    /* ─── Stealth ─── */
    r->frag_drop = ini_get_u32(path, section, "frag_drop", 0) ? 1 : 0;
    r->reorder_ms = ini_get_u32(path, section, "reorder_ms", 0);
    r->reorder_prob = ini_get_u32(path, section, "reorder_prob", 0);
    if (r->reorder_prob > 100) r->reorder_prob = 100;
    r->corrupt_percent = ini_get_u32(path, section, "corrupt_percent", 0);
    if (r->corrupt_percent > 100) r->corrupt_percent = 100;
    r->corrupt_bytes = ini_get_u32(path, section, "corrupt_bytes", 1);
    if (r->corrupt_bytes > WQE_STL_MAX_CORRUPT_BYTES) r->corrupt_bytes = 64;

    ini_get(path, section, "desync_mode", "", buf, sizeof(buf));
    if (buf[0]) r->desync_mode = parse_desync(buf);

    r->sni_split = ini_get_u32(path, section, "sni_split", 0);
    r->fake_ttl  = ini_get_u32(path, section, "fake_ttl", 0);

    /* ─── Flow Controller (Smart Duplicate & HitReg) ─── */
    r->smart_duplicate = ini_get_u32(path, section, "smart_duplicate", 1) ? 1 : 0;
    r->tx_rate_cap     = ini_get_u32(path, section, "tx_rate_cap", 0);
    r->loss_threshold_pct = ini_get_u32(path, section, "loss_threshold_pct", 20);
    if (r->loss_threshold_pct > 100) r->loss_threshold_pct = 100;

    /* ─── Line ─── */
    ini_get(path, section, "line_prefer", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->line_prefer, sizeof(r->line_prefer), buf);

    ini_get(path, section, "line_fallback", "", buf, sizeof(buf));
    if (buf[0]) WqeStrCopy(r->line_fallback, sizeof(r->line_fallback), buf);

    r->line_sticky = ini_get_u32(path, section, "line_sticky", 0) ? 1 : 0;

    /* ─── Drop ─── */
    r->block = ini_get_u32(path, section, "block", 0) ? 1 : 0;

    r->drop_percent = ini_get_u32(path, section, "drop_percent", 0);
    if (r->drop_percent > 100) r->drop_percent = 100;

    r->drop_burst_aware = ini_get_u32(path, section,
                                       "drop_burst_aware", 0) ? 1 : 0;

    /* PATCH 18 — Aggressive Reaction Priority Mode */
    r->drop_during_gaming = ini_get_u32(path, section,
                                          "drop_during_gaming", 0) ? 1 : 0;

    /* ─── Stats ─── */
    r->count = ini_get_u32(path, section, "count", 0) ? 1 : 0;
    r->log_matches = ini_get_u32(path, section, "log_matches", 0) ? 1 : 0;
    r->log_reason = ini_get_u32(path, section, "log_reason", 0) ? 1 : 0;

    /* ─── Tags ─── */
    ini_get(path, section, "tags", "", buf, sizeof(buf));
    if (buf[0]) {
        char *parts[WQE_MAX_RULE_TAGS];
        uint32_t n = WqeStrSplit(buf, ',', parts, WQE_MAX_RULE_TAGS);
        for (uint32_t i = 0; i < n; i++) {
            WqeStrTrim(parts[i]);
            if (!parts[i][0]) continue;
            WqeStrCopy(r->tags[r->tag_count],
                        WQE_MAX_RULE_TAG_LEN, parts[i]);
            r->tag_count++;
        }
    }

    /* ─── Detect mask: aggregate from criteria presence ─── */
    wqe_det_clear(&r->detect_mask);
    if (r->detect_pps_min || r->detect_pps_max) wqe_det_set(&r->detect_mask, WQE_F_PPS);
    if (r->detect_bps_min || r->detect_bps_max) wqe_det_set(&r->detect_mask, WQE_F_BPS);
    if (r->detect_symmetry_min > 0.0) wqe_det_set(&r->detect_mask, WQE_F_SYMMETRY);
    if (r->detect_periodicity_min > 0.0) wqe_det_set(&r->detect_mask, WQE_F_PERIODICITY);
    if (r->detect_bimodality_min > 0.0) wqe_det_set(&r->detect_mask, WQE_F_BIMODALITY);
    if (r->detect_ack_data_ratio_min > 0.0) wqe_det_set(&r->detect_mask, WQE_F_ACK_DATA_RATIO);
    if (r->detect_sni_pattern_count) wqe_det_set(&r->detect_mask, WQE_F_TLS_SNI);
    if (r->detect_dns_qname_count) wqe_det_set(&r->detect_mask, WQE_F_DNS_QNAME);
    if (r->detect_ja3_hash[0]) wqe_det_set(&r->detect_mask, WQE_F_JA3);
    if (r->detect_cert_cn[0]) wqe_det_set(&r->detect_mask, WQE_F_CERT_CN);
    if (r->detect_alpn[0]) wqe_det_set(&r->detect_mask, WQE_F_ALPN);
    if (r->detect_flow_count_host_min) wqe_det_set(&r->detect_mask, WQE_F_FLOW_COUNT_HOST);
    if (r->detect_parallel_streams_min) wqe_det_set(&r->detect_mask, WQE_F_PARALLEL_STREAMS);
    if (r->detect_duration_min_s || r->detect_duration_max_s)
        wqe_det_set(&r->detect_mask, WQE_F_FLOW_DURATION);
    if (r->detect_rtt_min_ms || r->detect_rtt_max_ms)
        wqe_det_set(&r->detect_mask, WQE_F_RTT);
    if (r->detect_jitter_max_ms) wqe_det_set(&r->detect_mask, WQE_F_RTT_VAR);
    if (r->detect_retrans_max > 0.0) wqe_det_set(&r->detect_mask, WQE_F_RETRANS);
    if (r->detect_ooo_max > 0.0) wqe_det_set(&r->detect_mask, WQE_F_OOO);
    if (r->detect_entropy_x100_min || r->detect_entropy_x100_max)
        wqe_det_set(&r->detect_mask, WQE_F_ENTROPY);

    /* keep tmp for silencing unused warnings */
    (void)tmp;

    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Load whole config
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_STATUS load_config_from_path(const char *path, WQE_CONFIG *cfg) {
    uint32_t i;

    if (!path || !cfg) return WQE_ERR_PARAM;

    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return WQE_ERR_NOTFOUND;

    WqeConfigDefaults(cfg);

    load_global(path, &cfg->global);
    load_detection(path, &cfg->detect);
    load_classifier(path, &cfg->classifier);
    load_classes(path, cfg);
    load_sched(path, &cfg->sched);


    load_lines(path, &cfg->lines);
    load_stealth(path, &cfg->stealth);

    load_stats(path, &cfg->stats);

    /* Rules */
    cfg->rule_count = 0;
    for (i = 0; i < WQE_MAX_RULES; i++) {
        WQE_RULE r;
        if (!load_rule(path, i, &r)) break;
        cfg->rules[cfg->rule_count++] = r;
    }

    WqeStrCopy(cfg->source_path, sizeof(cfg->source_path), path);
    cfg->loaded_at_ms = wqe_now_ms();
    cfg->content_hash = WqeHashFnv1a64(path, strlen(path), 0);
    cfg->schema_version = WQE_VERSION_NUMBER;

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Validation
 * ═══════════════════════════════════════════════════════════════════════ */

static void diag_add(WQE_CONFIG_DIAG *d, const char *fmt, ...) {
    va_list ap;
    char buf[256];
    if (!d) return;
    if (d->msg_count >= 64) return;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    WqeStrCopy(d->messages[d->msg_count], 256, buf);
    d->msg_count++;
}

WQE_STATUS WqeConfigValidate(const WQE_CONFIG *cfg, WQE_CONFIG_DIAG *diag) {
    uint32_t i, j;
    if (!cfg) return WQE_ERR_PARAM;

    if (diag) {
        memset(diag, 0, sizeof(*diag));
    }

    /* Global sanity */
    if (cfg->global.tick_interval_us == 0) {
        if (diag) { diag->warnings++; diag_add(diag, "tick_interval_us=0, using 500"); }
    }

    /* Rules */
    for (i = 0; i < cfg->rule_count; i++) {
        const WQE_RULE *r = &cfg->rules[i];

        if (diag) diag->rules_checked++;

        if (r->name[0] == 0) {
            if (diag) { diag->warnings++;
                diag_add(diag, "Rule %u: empty name", r->id); }
        }

        if (r->src_port_min > r->src_port_max) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: src_port_min > src_port_max", r->id); }
        }
        if (r->dst_port_min > r->dst_port_max) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: dst_port_min > dst_port_max", r->id); }
        }
        if (r->size_max != 0 && r->size_min > r->size_max) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: size_min > size_max", r->id); }
        }

        if (r->detect_score_min > 100.0 || r->detect_score_max > 100.0) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: detect_score out of 0..100", r->id); }
        }

        if (r->sched_level >= WQE_MAX_SCHED_LEVELS) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: sched_level >= %u", r->id,
                        (unsigned)WQE_MAX_SCHED_LEVELS); }
        }

        if (r->jitter_dist >= WQE_JITTER_MAX) {
            if (diag) { diag->warnings++;
                diag_add(diag, "Rule %u: invalid jitter_dist", r->id); }
        }

        if (r->drop_percent > 100) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: drop_percent > 100", r->id); }
        }

        if (r->corrupt_percent > 100) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: corrupt_percent > 100", r->id); }
        }

        if (r->reorder_prob > 100) {
            if (diag) { diag->errors++;
                diag_add(diag, "Rule %u: reorder_prob > 100", r->id); }
        }

        /* Duplicate name check */
        for (j = i + 1; j < cfg->rule_count; j++) {
            if (WqeStrCaseCmp(r->name, cfg->rules[j].name) == 0 &&
                r->name[0]) {
                if (diag) { diag->warnings++;
                    diag_add(diag, "Duplicate rule name: %s", r->name); }
                break;
            }
        }

        /* unreachable check: an earlier rule matches all and has block */
        /* (simplified heuristic) */
        if (i > 0) {
            const WQE_RULE *prev = &cfg->rules[i - 1];
            if (prev->enabled && prev->block && !prev->proto &&
                prev->size_min == 0 && prev->size_max == 0 &&
                prev->src_port_min == 0 && prev->src_port_max == 0xFFFF &&
                prev->dst_port_min == 0 && prev->dst_port_max == 0xFFFF &&
                !wqe_det_any(&prev->detect_mask) &&
                prev->detect_sni_pattern_count == 0 &&
                prev->detect_dns_qname_count == 0) {
                if (diag) { diag->warnings++;
                    diag->rules_unreachable++;
                    diag_add(diag, "Rule %u is unreachable (blocked by rule %u)",
                            r->id, prev->id); }
            }
        }
    }

    /* Classes */
    for (i = 0; i < cfg->class_count; i++) {
        if (cfg->classes[i].score_min > cfg->classes[i].score_max) {
            if (diag) { diag->errors++;
                diag_add(diag, "Class %u: score_min > score_max", i); }
        }
    }

    /* Lines */
    if (cfg->lines.line_count > WQE_MAX_LINES) {
        if (diag) { diag->errors++;
            diag_add(diag, "line_count exceeds %u",
                    (unsigned)WQE_MAX_LINES); }
    }

    return (diag && diag->errors > 0) ? WQE_ERR_CONFIG : WQE_OK;
}

VOID WqeConfigDiagPrint(const WQE_CONFIG_DIAG *d) {
    uint32_t i;
    if (!d) return;
    WqeLog(WQE_LOG_INFO, "Config validation: errors=%u warnings=%u rules=%u unreachable=%u",
            d->errors, d->warnings, d->rules_checked, d->rules_unreachable);
    for (i = 0; i < d->msg_count; i++) {
        WqeLog(WQE_LOG_INFO, "  %s", d->messages[i]);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Public lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeConfigInit(VOID) {
    if (g_cfg.initialized) return WQE_OK;
    memset(&g_cfg, 0, sizeof(g_cfg));
    InitializeCriticalSection(&g_cfg.lock);
    g_cfg.current = NULL;
    g_cfg.staging = NULL;
    g_cfg.generation = 0;

    /* install default config so Get() never returns NULL.
     * ★★ BUG FIX: default را با enabled=0 بساز تا اگر config file
     *     بارگذاری نشود، QoS خودش را روشن نکند. قبلاً default
     *     enabled=1 داشت که باعث می‌شد disabled کردن QoS از config
     *     بی‌اثر باشد. حالا default = disabled؛ فقط اگر
     *     WqeConfigLoad موفق شود و enabled=1 داشته باشد، QoS روشن
     *     می‌شود. */
    g_cfg.current = (WQE_CONFIG *)WqeAllocZero(sizeof(WQE_CONFIG));
    if (!g_cfg.current) {
        DeleteCriticalSection(&g_cfg.lock);
        return WQE_ERR_NOMEM;
    }
    WqeConfigDefaults(g_cfg.current);
    g_cfg.current->global.enabled = 0;   /* ★ default = disabled */

    g_cfg.initialized = 1;
    return WQE_OK;
}

VOID WqeConfigShutdown(VOID) {
    if (!g_cfg.initialized) return;
    EnterCriticalSection(&g_cfg.lock);
    if (g_cfg.current) { WqeFree(g_cfg.current); g_cfg.current = NULL; }
    if (g_cfg.staging) { WqeFree(g_cfg.staging); g_cfg.staging = NULL; }
    LeaveCriticalSection(&g_cfg.lock);
    DeleteCriticalSection(&g_cfg.lock);
    g_cfg.initialized = 0;
}

const WQE_CONFIG *WqeConfigGet(VOID) {
    if (!g_cfg.initialized) WqeConfigInit();
    return g_cfg.current;
}

VOID WqeConfigLock(VOID) {
    if (g_cfg.initialized) EnterCriticalSection(&g_cfg.lock);
}

VOID WqeConfigUnlock(VOID) {
    if (g_cfg.initialized) LeaveCriticalSection(&g_cfg.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Load / reload
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeConfigLoad(const char *path) {
    WQE_CONFIG *staging;
    WQE_CONFIG_DIAG *diag;  /* moved to heap — 16 KB was too big for stack */
    WQE_STATUS rc;

    if (!g_cfg.initialized) WqeConfigInit();
    if (!path) return WQE_ERR_PARAM;

    staging = (WQE_CONFIG *)WqeAllocZero(sizeof(WQE_CONFIG));
    if (!staging) return WQE_ERR_NOMEM;

    diag = (WQE_CONFIG_DIAG *)WqeAllocZero(sizeof(WQE_CONFIG_DIAG));
    if (!diag) {
        WqeFree(staging);
        return WQE_ERR_NOMEM;
    }

    rc = load_config_from_path(path, staging);
    if (rc != WQE_OK) {
        WqeFree(staging);
        WqeFree(diag);
        return rc;
    }

    /* Validate */
    rc = WqeConfigValidate(staging, diag);
    if (diag->errors > 0) {
        WqeConfigDiagPrint(diag);
    }
    if (rc != WQE_OK) {
        /* keep previous config; report errors */
        WqeFree(staging);
        WqeFree(diag);
        return rc;
    }

    WqeFree(diag);  /* validation done */

    /* atomic swap */
    EnterCriticalSection(&g_cfg.lock);
    if (g_cfg.current) WqeFree(g_cfg.current);
    g_cfg.current = staging;
    g_cfg.generation++;
    LeaveCriticalSection(&g_cfg.lock);

    WqeLog(WQE_LOG_INFO,
           "Config loaded: %s (rules=%u, classes=%u, lines=%u)",
           path, staging->rule_count, staging->class_count,
           staging->lines.line_count);
    return WQE_OK;
}

WQE_STATUS WqeConfigReload(const char *path) {
    /* simply re-load */
    return WqeConfigLoad(path);
}

WQE_STATUS WqeConfigLoadBuffer(const char *buf, size_t len,
                                const char *origin_hint)
{
    WQE_CONFIG *staging;
    WQE_CONFIG_DIAG diag;
    WQE_STATUS rc = WQE_OK;

    if (!g_cfg.initialized) WqeConfigInit();
    if (!buf) return WQE_ERR_PARAM;

    /* Write to a temp file and load from it (simplest portable path). */
    char tmp_path[MAX_PATH];
    DWORD tid = GetCurrentThreadId();
    DWORD pid = GetCurrentProcessId();
    _snprintf_s(tmp_path, sizeof(tmp_path), _TRUNCATE,
                 "%s\\wqe_cfg_%lu_%lu.ini",
                 getenv("TEMP") ? getenv("TEMP") : ".",
                 (unsigned long)pid, (unsigned long)tid);

    if (WqeWriteFile(tmp_path, buf, len) != WQE_OK) return WQE_ERR_IO;

    staging = (WQE_CONFIG *)WqeAllocZero(sizeof(WQE_CONFIG));
    if (!staging) { DeleteFileA(tmp_path); return WQE_ERR_NOMEM; }

    rc = load_config_from_path(tmp_path, staging);
    DeleteFileA(tmp_path);
    if (rc != WQE_OK) { WqeFree(staging); return rc; }

    if (origin_hint) {
        WqeStrCopy(staging->source_path, sizeof(staging->source_path),
                    origin_hint);
    }

    memset(&diag, 0, sizeof(diag));
    rc = WqeConfigValidate(staging, &diag);
    if (rc != WQE_OK) { WqeFree(staging); return rc; }

    EnterCriticalSection(&g_cfg.lock);
    if (g_cfg.current) WqeFree(g_cfg.current);
    g_cfg.current = staging;
    g_cfg.generation++;
    LeaveCriticalSection(&g_cfg.lock);

    return WQE_OK;
}

WQE_STATUS WqeConfigLoadSection(const char *path, const char *section,
                                 void *out, size_t out_sz)
{
    (VOID)path; (VOID)section; (VOID)out; (VOID)out_sz;
    return WQE_ERR_UNSUPPORTED;
}

/* Stub: not yet implemented. Declared in wqe_config.h to keep the
 * engine API surface stable; once per-AQM tunables land, fill this in
 * by mirroring WqeConfigSetSchedField(). */
WQE_STATUS WqeConfigSetAqmField(const char *key, const char *value) {
    (VOID)key; (VOID)value;
    return WQE_ERR_UNSUPPORTED;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Snapshot
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeConfigSnapshot(WQE_CONFIG *out) {
    if (!out) return WQE_ERR_PARAM;
    if (!g_cfg.initialized) WqeConfigInit();
    EnterCriticalSection(&g_cfg.lock);
    memcpy(out, g_cfg.current, sizeof(WQE_CONFIG));
    LeaveCriticalSection(&g_cfg.lock);
    return WQE_OK;
}

WQE_STATUS WqeConfigSnapshotAlloc(WQE_CONFIG **out) {
    WQE_CONFIG *s;
    if (!out) return WQE_ERR_PARAM;
    s = (WQE_CONFIG *)WqeAlloc(sizeof(WQE_CONFIG));
    if (!s) return WQE_ERR_NOMEM;
    if (WqeConfigSnapshot(s) != WQE_OK) { WqeFree(s); return WQE_ERR_STATE; }
    *out = s;
    return WQE_OK;
}

VOID WqeConfigSnapshotFree(WQE_CONFIG *snap) {
    if (snap) WqeFree(snap);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Lookup
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_RULE *WqeConfigRuleById(uint32_t id) {
    const WQE_CONFIG *c = WqeConfigGet();
    uint32_t i;
    if (!c) return NULL;
    for (i = 0; i < c->rule_count; i++) {
        if (c->rules[i].id == id) return (WQE_RULE *)&c->rules[i];
    }
    return NULL;
}

WQE_RULE *WqeConfigRuleByName(const char *name) {
    const WQE_CONFIG *c = WqeConfigGet();
    uint32_t i;
    if (!c || !name) return NULL;
    for (i = 0; i < c->rule_count; i++) {
        if (WqeStrCaseCmp(c->rules[i].name, name) == 0) {
            return (WQE_RULE *)&c->rules[i];
        }
    }
    return NULL;
}

WQE_CLASS_DEF *WqeConfigClassById(WQE_CLASS cls) {
    const WQE_CONFIG *c = WqeConfigGet();
    if (!c) return NULL;
    if ((uint32_t)cls >= c->class_count) return NULL;
    return (WQE_CLASS_DEF *)&c->classes[cls];
}

WQE_CLASS_DEF *WqeConfigClassByName(const char *name) {
    const WQE_CONFIG *c = WqeConfigGet();
    uint32_t i;
    if (!c || !name) return NULL;
    for (i = 0; i < c->class_count; i++) {
        if (WqeStrCaseCmp(c->classes[i].name, name) == 0) {
            return (WQE_CLASS_DEF *)&c->classes[i];
        }
    }
    return NULL;
}

WQE_LINE *WqeConfigLineById(uint32_t id) {
    const WQE_CONFIG *c = WqeConfigGet();
    if (!c) return NULL;
    if (id >= c->lines.line_count) return NULL;
    return (WQE_LINE *)&c->lines.lines[id];
}

WQE_LINE *WqeConfigLineByName(const char *name) {
    const WQE_CONFIG *c = WqeConfigGet();
    uint32_t i;
    if (!c || !name) return NULL;
    for (i = 0; i < c->lines.line_count; i++) {
        if (WqeStrCaseCmp(c->lines.lines[i].name, name) == 0) {
            return (WQE_LINE *)&c->lines.lines[i];
        }
    }
    return NULL;
}

uint32_t WqeConfigRuleCount(void) {
    const WQE_CONFIG *c = WqeConfigGet();
    return c ? c->rule_count : 0;
}

uint32_t WqeConfigClassCount(void) {
    const WQE_CONFIG *c = WqeConfigGet();
    return c ? c->class_count : 0;
}

uint32_t WqeConfigLineCount(void) {
    const WQE_CONFIG *c = WqeConfigGet();
    return c ? c->lines.line_count : 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Field setter (runtime)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * NOTE: For simplicity, only a limited set of key strings is supported.
 * The engine core may expand this by calling specific setters directly.
 */

static int set_rule_field(WQE_RULE *r, const char *key, const char *value) {
    int bv;
    uint32_t uv;
    double dv;

    if (!r || !key || !value) return 0;

    /* name */
    if (WqeStrCaseCmp(key, WQE_KEY_NAME) == 0) {
        WqeStrCopy(r->name, sizeof(r->name), value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_ENABLED) == 0) {
        if (WqeParseBool(value, &bv) == 0) { r->enabled = bv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_PRIORITY) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->priority = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_PROTO) == 0) {
        r->proto = parse_proto(value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_DIRECTION) == 0) {
        r->direction = parse_direction(value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_CLASS) == 0) {
        r->cls = parse_class(value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_DELAY_MS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->delay_ms = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_JITTER_MS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->jitter_ms = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_JITTER_DIST) == 0) {
        r->jitter_dist = parse_jitter_dist(value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_PACING_MS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->pacing_ms = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_RAMP_UP_MS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->ramp_up_ms = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_DUPLICATE) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->duplicate = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_FEC_RATIO) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->fec_ratio = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_RATE_LIMIT_PPS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->rate_limit_pps = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_RATE_LIMIT_BPS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->rate_limit_bps = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_CIR_KBPS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->cir_kbps = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_PIR_KBPS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->pir_kbps = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_SCHED_LEVEL) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            r->sched_level = uv; r->sched_level_set = 1; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_SCHED_WEIGHT) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            r->sched_weight = uv; r->sched_weight_set = 1; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_AQM_OVERRIDE) == 0) {
        r->aqm_override = parse_aqm_kind(value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_DSCP_MARK) == 0) {
        r->dscp_mark = parse_dscp(value); r->dscp_mark_set = 1; return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_TTL_OVERRIDE) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            r->ttl_override = (uint8_t)uv; r->ttl_override_set = 1; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_TOS_OVERRIDE) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            r->tos_override = (uint8_t)uv; r->tos_override_set = 1; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_MSS_CLAMP) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            r->mss_clamp = (uint16_t)uv; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_IP_ID_RANDOM) == 0) {
        if (WqeParseBool(value, &bv) == 0) { r->ip_id_random = bv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_FRAG_DROP) == 0) {
        if (WqeParseBool(value, &bv) == 0) { r->frag_drop = bv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_REORDER_MS) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->reorder_ms = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_REORDER_PROB) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            if (uv > 100) uv = 100;
            r->reorder_prob = uv; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_CORRUPT_PERCENT) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            if (uv > 100) uv = 100;
            r->corrupt_percent = uv; return 1;
        }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_DESYNC_MODE) == 0) {
        r->desync_mode = parse_desync(value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_SNI_SPLIT) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->sni_split = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_FAKE_TTL) == 0) {
        if (WqeParseUint32(value, &uv) == 0) { r->fake_ttl = uv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_LINE_PREFER) == 0) {
        WqeStrCopy(r->line_prefer, sizeof(r->line_prefer), value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_LINE_FALLBACK) == 0) {
        WqeStrCopy(r->line_fallback, sizeof(r->line_fallback), value); return 1;
    }
    if (WqeStrCaseCmp(key, WQE_KEY_LINE_STICKY) == 0) {
        if (WqeParseBool(value, &bv) == 0) { r->line_sticky = bv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_BLOCK) == 0) {
        if (WqeParseBool(value, &bv) == 0) { r->block = bv; return 1; }
    }
    if (WqeStrCaseCmp(key, WQE_KEY_DROP_PERCENT) == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            if (uv > 100) uv = 100;
            r->drop_percent = uv; return 1;
        }
    }

    /* double fields */
    if (WqeStrCaseCmp(key, "detect_score_min") == 0) {
        char *end; dv = strtod(value, &end);
        if (end != value) { r->detect_score_min = dv; return 1; }
    }
    if (WqeStrCaseCmp(key, "detect_symmetry_min") == 0) {
        char *end; dv = strtod(value, &end);
        if (end != value) { r->detect_symmetry_min = dv; return 1; }
    }

    return 0;
}

WQE_STATUS WqeConfigSetField(uint32_t rule_id, const char *key,
                               const char *value)
{
    WQE_RULE *r;
    if (!key || !value) return WQE_ERR_PARAM;

    if (rule_id == 0) {
        /* global — dispatch */
        return WqeConfigSetGlobalField(key, value);
    }

    r = WqeConfigRuleById(rule_id);
    if (!r) return WQE_ERR_NOTFOUND;

    if (!set_rule_field(r, key, value)) return WQE_ERR_NOTFOUND;
    return WQE_OK;
}

WQE_STATUS WqeConfigSetRuleField(uint32_t rule_id, const char *key,
                                   const char *value)
{
    return WqeConfigSetField(rule_id, key, value);
}

WQE_STATUS WqeConfigSetGlobalField(const char *key, const char *value) {
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    uint32_t uv;
    int bv;
    if (!cfg || !key || !value) return WQE_ERR_PARAM;

    if (WqeStrCaseCmp(key, "enabled") == 0) {
        if (WqeParseBool(value, &bv) == 0) { cfg->global.enabled = bv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "latency_budget_ms") == 0) {
        if (WqeParseUint32(value, &uv) == 0) { cfg->global.latency_budget_ms = uv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "tick_interval_us") == 0) {
        if (WqeParseUint32(value, &uv) == 0) { cfg->global.tick_interval_us = uv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "worker_threads") == 0) {
        if (WqeParseUint32(value, &uv) == 0) { cfg->global.worker_threads = uv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "fail_open") == 0) {
        if (WqeParseBool(value, &bv) == 0) { cfg->global.fail_open = bv; return WQE_OK; }
    }
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeConfigSetDetectionFlag(const char *flag, int value) {
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    int i;
    if (!cfg || !flag) return WQE_ERR_PARAM;
    for (i = 0; g_det_map[i].name; i++) {
        if (WqeStrCaseCmp(flag, g_det_map[i].name) == 0) {
            if (value) wqe_det_set(&cfg->detect.enabled,
                                    (uint32_t)g_det_map[i].idx);
            else       wqe_det_clr(&cfg->detect.enabled,
                                    (uint32_t)g_det_map[i].idx);
            return WQE_OK;
        }
    }
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeConfigSetSchedField(const char *key, const char *value) {
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    uint32_t uv;
    if (!cfg || !key || !value) return WQE_ERR_PARAM;
    if (WqeStrCaseCmp(key, "algo") == 0) {
        cfg->sched.kind = parse_sched_kind(value); return WQE_OK;
    }
    if (WqeStrCaseCmp(key, "fast_lane_max_bytes") == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            cfg->sched.fast_lane_max_bytes = uv; return WQE_OK;
        }
    }
    if (WqeStrCaseCmp(key, "deadline_slack_ms") == 0) {
        if (WqeParseUint32(value, &uv) == 0) {
            cfg->sched.deadline_slack_ms = uv; return WQE_OK;
        }
    }
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeConfigSetLineField(uint32_t line_id, const char *key,
                                   const char *value)
{
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    WQE_LINE *l;
    uint32_t uv;
    if (!cfg || !key || !value) return WQE_ERR_PARAM;
    if (line_id >= cfg->lines.line_count) return WQE_ERR_NOTFOUND;
    l = &cfg->lines.lines[line_id];

    if (WqeStrCaseCmp(key, "name") == 0) {
        WqeStrCopy(l->name, sizeof(l->name), value); return WQE_OK;
    }
    if (WqeStrCaseCmp(key, "up_kbps") == 0) {
        if (WqeParseUint32(value, &uv) == 0) { l->up_kbps = uv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "down_kbps") == 0) {
        if (WqeParseUint32(value, &uv) == 0) { l->down_kbps = uv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "enabled") == 0) {
        int bv;
        if (WqeParseBool(value, &bv) == 0) { l->enabled = bv; return WQE_OK; }
    }
    if (WqeStrCaseCmp(key, "role") == 0) {
        l->role = parse_line_role(value); return WQE_OK;
    }
    if (WqeStrCaseCmp(key, "weight") == 0) {
        if (WqeParseUint32(value, &uv) == 0) { l->weight = uv; return WQE_OK; }
    }
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeConfigRuleEnable(uint32_t rule_id, int enable) {
    WQE_RULE *r = WqeConfigRuleById(rule_id);
    if (!r) return WQE_ERR_NOTFOUND;
    r->enabled = enable ? 1 : 0;
    return WQE_OK;
}

WQE_STATUS WqeConfigRuleMove(uint32_t rule_id, uint32_t new_index) {
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    uint32_t i, cur = UINT32_MAX;
    WQE_RULE tmp;
    if (!cfg) return WQE_ERR_STATE;
    if (new_index >= cfg->rule_count) return WQE_ERR_PARAM;
    for (i = 0; i < cfg->rule_count; i++) {
        if (cfg->rules[i].id == rule_id) { cur = i; break; }
    }
    if (cur == UINT32_MAX) return WQE_ERR_NOTFOUND;

    tmp = cfg->rules[cur];
    if (cur < new_index) {
        for (i = cur; i < new_index; i++) cfg->rules[i] = cfg->rules[i+1];
    } else {
        for (i = cur; i > new_index; i--) cfg->rules[i] = cfg->rules[i-1];
    }
    cfg->rules[new_index] = tmp;
    return WQE_OK;
}

WQE_STATUS WqeConfigRuleSetPriority(uint32_t rule_id, uint32_t priority) {
    WQE_RULE *r = WqeConfigRuleById(rule_id);
    if (!r) return WQE_ERR_NOTFOUND;
    r->priority = priority;
    return WQE_OK;
}

WQE_STATUS WqeConfigRuleAdd(const WQE_RULE *r, uint32_t *out_id) {
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    if (!cfg || !r) return WQE_ERR_PARAM;
    if (cfg->rule_count >= WQE_MAX_RULES) return WQE_ERR_FULL;
    cfg->rules[cfg->rule_count] = *r;
    if (out_id) *out_id = cfg->rules[cfg->rule_count].id;
    cfg->rule_count++;
    return WQE_OK;
}

WQE_STATUS WqeConfigRuleRemove(uint32_t rule_id) {
    WQE_CONFIG *cfg = (WQE_CONFIG *)WqeConfigGet();
    uint32_t i, cur = UINT32_MAX;
    if (!cfg) return WQE_ERR_STATE;
    for (i = 0; i < cfg->rule_count; i++) {
        if (cfg->rules[i].id == rule_id) { cur = i; break; }
    }
    if (cur == UINT32_MAX) return WQE_ERR_NOTFOUND;
    for (i = cur; i + 1 < cfg->rule_count; i++) {
        cfg->rules[i] = cfg->rules[i+1];
    }
    cfg->rule_count--;
    return WQE_OK;
}