/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_policy.c
 *
 *  QoS Engine — Rule engine and policy enforcement implementation.
 *
 *  STANDALONE: وابسته به wqe_policy.h, wqe_config.h, wqe_parser.h,
 *              wqe_flow.h, wqe_dpi.h, wqe_features.h, wqe_classify.h,
 *              wqe_line.h, wqe_util.h, wqe_types.h.
 *
 *  پیاده‌سازی شامل:
 *      - Rule matching: simple/advanced/class/dpi/pattern
 *      - First-match-wins evaluation
 *      - Action merging از rule به WQE_ACTION
 *      - Packet modification apply (TTL/TOS/DSCP/MSS/IP-ID/Win)
 *      - Stealth apply (frag/reorder/corrupt/desync)
 *      - Runtime rule editing (add/remove/patch/move/enable)
 *      - Default action
 *      - Trace API (rule-by-rule log)
 *      - Validation + shadowing detection
 *      - Snapshot/diff
 *      - Statistics
 *      - Debug / JSON / explain
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqePolicyInit: از WqeCoreInit
 *      - WqePolicyCreate: از WqeCoreInit (بعد از flow/classify/dpi)
 *      - WqePolicyEvaluate: از hot path (بعد از classify)
 *      - WqePolicyApplyModifications/Stealth: از hot path (بعد از evaluate)
 *      - WqePolicyReload: از config reload
 *      - WqePolicyPatchRule: از runtime API
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_policy.h"
#include "wqe_config.h"
#include "wqe_parser.h"
#include "wqe_flow.h"
#include "wqe_dpi.h"
#include "wqe_features.h"
#include "wqe_classify.h"
#include "wqe_line.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal structures
 * ═══════════════════════════════════════════════════════════════════════ */

#define POLICY_TRACE_MAX_ENTRIES   256
#define POLICY_MAX_RULES_HARD      512

/* Trace entry */
typedef struct POLICY_TRACE_S {
    WQE_POLICY_TRACE_ENTRY entries[POLICY_TRACE_MAX_ENTRIES];
    uint32_t               count;
    int                    enabled;
    CRITICAL_SECTION       lock;
} POLICY_TRACE_STATE;

/* Main policy engine */
struct WQE_POLICY_S {
    WQE_RULE        rules[WQE_POLICY_MAX_RULES];
    uint32_t        rule_count;

    /* Default action for no-match */
    WQE_ACTION      default_action;

    /* Providers (for building context) */
    WQE_POLICY_PROVIDERS providers;

    /* Flags */
    uint32_t        flags;

    /* Runtime counters */
    uint64_t        evaluations;
    uint64_t        matched_simple;
    uint64_t        matched_advanced;
    uint64_t        matched_class;
    uint64_t        matched_dpi;
    uint64_t        matched_pattern;
    uint64_t        matched_override;

    uint64_t        rule_hits[POLICY_MAX_RULES_HARD];
    uint64_t        rule_misses[POLICY_MAX_RULES_HARD];

    uint64_t        eval_time_total_us;
    uint64_t        eval_time_max_us;

    WQE_TIME_MS     last_eval_ms;
    WQE_TIME_MS     last_match_ms;
    WQE_TIME_MS     last_action_ms;

    /* Trace */
    POLICY_TRACE_STATE trace;

    /* Lock */
    WQE_SRW_LOCK    lock;   /* was SRWLOCK — aligned with wqe_srw_* helpers */

    /* Registry link */
    struct WQE_POLICY_S *reg_next;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct POLICY_REGISTRY_S {
    CRITICAL_SECTION        lock;
    struct WQE_POLICY_S    *head;
    uint32_t                count;
    int                     initialized;
} POLICY_REGISTRY;

static POLICY_REGISTRY g_policy_reg = { 0 };
static volatile LONG   g_policy_initialized = 0;

static void policy_registry_init(void) {
    if (g_policy_reg.initialized) return;
    InitializeCriticalSection(&g_policy_reg.lock);
    g_policy_reg.head = NULL;
    g_policy_reg.count = 0;
    g_policy_reg.initialized = 1;
}

WQE_STATUS WqePolicyRegistryAdd(WQE_POLICY *p) {
    if (!p) return WQE_ERR_PARAM;
    policy_registry_init();

    EnterCriticalSection(&g_policy_reg.lock);
    p->reg_next = g_policy_reg.head;
    g_policy_reg.head = p;
    g_policy_reg.count++;
    LeaveCriticalSection(&g_policy_reg.lock);
    return WQE_OK;
}

VOID WqePolicyRegistryRemove(WQE_POLICY *p) {
    if (!p || !g_policy_reg.initialized) return;

    EnterCriticalSection(&g_policy_reg.lock);
    struct WQE_POLICY_S **pp = &g_policy_reg.head;
    while (*pp) {
        if (*pp == p) {
            *pp = p->reg_next;
            if (g_policy_reg.count > 0) g_policy_reg.count--;
            break;
        }
        pp = &(*pp)->reg_next;
    }
    LeaveCriticalSection(&g_policy_reg.lock);
}

uint32_t WqePolicyRegistryIterate(WQE_POLICY_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !g_policy_reg.initialized) return 0;

    struct WQE_POLICY_S *snapshot[32];
    uint32_t count = 0;

    EnterCriticalSection(&g_policy_reg.lock);
    struct WQE_POLICY_S *p = g_policy_reg.head;
    while (p && count < 32) {
        snapshot[count++] = p;
        p = p->reg_next;
    }
    LeaveCriticalSection(&g_policy_reg.lock);

    for (uint32_t i = 0; i < count; i++) {
        n++;
        if (fn(snapshot[i], user) != 0) break;
    }
    return n;
}

uint32_t WqePolicyRegistryCount(VOID) {
    return g_policy_reg.initialized ? g_policy_reg.count : 0;
}

WQE_POLICY *WqePolicyGlobal(void) {
    if (!g_policy_reg.initialized) return NULL;
    WQE_POLICY *found = NULL;
    EnterCriticalSection(&g_policy_reg.lock);
    found = g_policy_reg.head;
    LeaveCriticalSection(&g_policy_reg.lock);
    return found;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicyInit(void) {
    if (InterlockedCompareExchange(&g_policy_initialized, 0, 0)) {
        return WQE_OK;
    }
    policy_registry_init();
    InterlockedExchange(&g_policy_initialized, 1);
    WqeLog(WQE_LOG_INFO, "Policy engine initialized");
    return WQE_OK;
}

VOID WqePolicyShutdown(void) {
    if (!InterlockedCompareExchange(&g_policy_initialized, 0, 0)) return;

    if (g_policy_reg.initialized) {
        EnterCriticalSection(&g_policy_reg.lock);
        g_policy_reg.head = NULL;
        g_policy_reg.count = 0;
        LeaveCriticalSection(&g_policy_reg.lock);
        DeleteCriticalSection(&g_policy_reg.lock);
        g_policy_reg.initialized = 0;
    }
    InterlockedExchange(&g_policy_initialized, 0);
    WqeLog(WQE_LOG_INFO, "Policy engine shutdown");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Action defaults & factories
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqePolicyActionDefaults(WQE_ACTION *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->line_id = UINT32_MAX;
    out->line_fallback_id = UINT32_MAX;
    out->copies = 1;
    out->rc = WQE_POLICY_RC_SEND_AS_IS;
    out->sched_level = 4;
    out->sched_weight = 16;
    out->aqm_kind = WQE_AQM_NONE;
    out->jitter_dist = WQE_JITTER_NONE;
}

VOID WqePolicyActionPass(WQE_ACTION *out) {
    if (!out) return;
    WqePolicyActionDefaults(out);
    out->rc = WQE_POLICY_RC_SEND_AS_IS;
}

VOID WqePolicyActionDrop(WQE_ACTION *out) {
    if (!out) return;
    WqePolicyActionDefaults(out);
    out->rc = WQE_POLICY_RC_DROP;
    out->action_flags |= WQE_ACTION_F_DROP;
}

VOID WqePolicyActionBlock(WQE_ACTION *out) {
    if (!out) return;
    WqePolicyActionDefaults(out);
    out->rc = WQE_POLICY_RC_BLOCK;
    out->block = 1;
    out->action_flags |= WQE_ACTION_F_BLOCK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Rule defaults
 * ═══════════════════════════════════════════════════════════════════════ */

static void policy_rule_defaults(WQE_RULE *r) {
    if (!r) return;
    memset(r, 0, sizeof(*r));
    r->enabled = 1;
    r->cls = WQE_CLASS_UNKNOWN;
    r->direction = WQE_DIR_BOTH;

    r->src_port_min = 0;
    r->src_port_max = 0xFFFF;
    r->dst_port_min = 0;
    r->dst_port_max = 0xFFFF;

    r->size_min = 0;
    r->size_max = 0;

    r->sched_level = 4;
    r->sched_weight = 16;

    r->jitter_dist = WQE_JITTER_NONE;
    r->desync_mode = WQE_DESYNC_NONE;
    r->aqm_override = WQE_AQM_NONE;
    r->tcm_mode = WQE_TCM_TRTCM;
    r->corrupt_bytes = 1;

    wqe_det_clear(&r->detect_mask);

    r->detect_sni_category = WQE_SNI_UNKNOWN;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Wildcard pattern matching
 * ═══════════════════════════════════════════════════════════════════════ */

int WqePolicyMatchWildcard(const char *pattern, const char *str) {
    return WqeWildcardMatchI(pattern, str);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Simple criteria matching
 * ═══════════════════════════════════════════════════════════════════════ */

int WqePolicyMatchSimple(const WQE_RULE *rule,
                           const WQE_MATCH_CTX *ctx)
{
    if (!rule || !ctx || !ctx->parsed) return 0;

    const WQE_PARSED *p = ctx->parsed;

    /* ─── Direction ─── */
    if (rule->direction != WQE_DIR_ANY) {
        if (rule->direction == WQE_DIR_OUT && !ctx->is_outbound) return 0;
        if (rule->direction == WQE_DIR_IN && ctx->is_outbound) return 0;
    }

    /* ─── Protocol ─── */
    if (rule->proto != 0 && rule->proto != p->view.proto) return 0;

    /* ─── Size ─── */
    if (ctx->pkt_len < rule->size_min) return 0;
    if (rule->size_max != 0 && ctx->pkt_len > rule->size_max) return 0;

    /* ─── Ports (TCP/UDP only) ─── */
    if (p->is_tcp || p->is_udp) {
        if (rule->src_port_min != 0 || rule->src_port_max != 0xFFFF) {
            if (p->view.src_port < rule->src_port_min) return 0;
            if (p->view.src_port > rule->src_port_max) return 0;
        }
        if (rule->dst_port_min != 0 || rule->dst_port_max != 0xFFFF) {
            if (p->view.dst_port < rule->dst_port_min) return 0;
            if (p->view.dst_port > rule->dst_port_max) return 0;
        }
    } else {
        /* Non TCP/UDP: only apply port-based rules if they are full range */
        if (rule->src_port_min != 0 || rule->src_port_max != 0xFFFF)
            return 0;
        if (rule->dst_port_min != 0 || rule->dst_port_max != 0xFFFF)
            return 0;
    }

    /* ─── CIDR (IPv4) ─── */
    if (p->is_ipv4) {
        if (rule->src_ip_mask != 0) {
            if ((p->view.src_ip & rule->src_ip_mask) !=
                (rule->src_ip & rule->src_ip_mask)) return 0;
        }
        if (rule->dst_ip_mask != 0) {
            if ((p->view.dst_ip & rule->dst_ip_mask) !=
                (rule->dst_ip & rule->dst_ip_mask)) return 0;
        }
    }

    /* ─── TCP flags ─── */
    if (p->is_tcp) {
        if (rule->tcp_flags_set != 0) {
            if ((p->view.tcp_flags & rule->tcp_flags_set) !=
                rule->tcp_flags_set) return 0;
        }
        if (rule->tcp_flags_not != 0) {
            if (p->view.tcp_flags & rule->tcp_flags_not) return 0;
        }
    } else {
        if (rule->tcp_flags_set != 0) return 0;
    }

    /* ─── Fragment require ─── */
    if (rule->fragment_require == 1 && !p->is_fragment) return 0;
    if (rule->fragment_require == 2 && p->is_fragment) return 0;

    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Advanced criteria matching (detect_*)
 * ═══════════════════════════════════════════════════════════════════════ */

static double feat_get(const WQE_FEATURE_VEC *v, uint32_t idx) {
    if (!v) return 0.0;
    if (!WqeFeatValid(v, idx)) return 0.0;
    return v->v[idx];
}

int WqePolicyMatchAdvanced(const WQE_RULE *rule,
                             const WQE_MATCH_CTX *ctx)
{
    if (!rule || !ctx) return 0;

    /* ═══════════════════════════════════════════════════════════════
     * PATCH: warmup bypass for game-class rules.
     *
     * pps/interval/symmetry/periodicity/bimodality need 100ms+ of
     * samples. During the first 250ms of a flow, pps=0 and symmetry=0,
     * so a `detect_pps_min=8` check fails → rule rejected → game
     * packets wait 200-400ms before fast-lane.
     *
     * We skip the "min" checks during warmup. The "max" checks stay
     * (they're safety caps, and 0 > max is false anyway).
     * ═══════════════════════════════════════════════════════════════ */
    int warmup = 0;
    if (ctx->flow && rule->cls == WQE_CLASS_GAME) {
        WQE_TIME_MS age = (ctx->now_ms > ctx->flow->first_seen_ms)
                        ? ctx->now_ms - ctx->flow->first_seen_ms : 0;
        if (age < 250) warmup = 1;
    }

    /* If rule has no advanced criteria → pass */
    int has_advanced = 0;

    if (rule->detect_score_min > 0.0 ||
        rule->detect_score_max > 0.0) has_advanced = 1;
    if (rule->detect_pps_min || rule->detect_pps_max) has_advanced = 1;
    if (rule->detect_bps_min || rule->detect_bps_max) has_advanced = 1;
    if (rule->detect_interval_min_ms || rule->detect_interval_max_ms)
        has_advanced = 1;
    if (rule->detect_symmetry_min > 0.0) has_advanced = 1;
    if (rule->detect_uldl_ratio_max > 0.0) has_advanced = 1;
    if (rule->detect_periodicity_min > 0.0) has_advanced = 1;
    if (rule->detect_bimodality_min > 0.0) has_advanced = 1;
    if (rule->detect_rate_stability_min > 0.0) has_advanced = 1;
    if (rule->detect_ack_data_ratio_min > 0.0) has_advanced = 1;
    if (rule->detect_retrans_max > 0.0) has_advanced = 1;
    if (rule->detect_ooo_max > 0.0) has_advanced = 1;
    if (rule->detect_duration_min_s || rule->detect_duration_max_s)
        has_advanced = 1;
    if (rule->detect_rtt_min_ms || rule->detect_rtt_max_ms) has_advanced = 1;
    if (rule->detect_jitter_max_ms) has_advanced = 1;
    if (rule->detect_flow_count_host_min ||
        rule->detect_flow_count_host_max) has_advanced = 1;
    if (rule->detect_parallel_streams_min) has_advanced = 1;
    if (rule->detect_bytes_io_min || rule->detect_bytes_io_max) has_advanced = 1;
    if (rule->detect_pktsize_min || rule->detect_pktsize_max) has_advanced = 1;
    if (rule->detect_entropy_x100_min || rule->detect_entropy_x100_max)
        has_advanced = 1;

    if (!has_advanced) return 1;   /* no advanced criteria → pass */

    const WQE_FEATURE_VEC *feat = ctx->feat;
    const WQE_FLOW        *flow = ctx->flow;
    const WQE_FEAT_CTX    *fc = ctx->ctx;

    /* ─── pps ─── */
    if (rule->detect_pps_min || rule->detect_pps_max) {
        double pps;
        if (flow && rule->direction == WQE_DIR_OUT) {
            pps = (double)flow->pps_out;
        } else if (flow && rule->direction == WQE_DIR_IN) {
            pps = (double)flow->pps_in;
        } else {
            pps = feat ? feat_get(feat, WQE_F_PPS)
                       : (flow ? WqeFeatPps(flow) : 0.0);
        }
        if (!warmup && rule->detect_pps_min && pps < rule->detect_pps_min) return 0;
        if (rule->detect_pps_max && pps > rule->detect_pps_max) return 0;
    }

    /* ─── bps ─── */
    if (rule->detect_bps_min || rule->detect_bps_max) {
        double bps = feat ? feat_get(feat, WQE_F_BPS)
                          : (flow ? WqeFeatBps(flow) : 0.0);
        if (rule->detect_bps_min && bps < rule->detect_bps_min) return 0;
        if (rule->detect_bps_max && bps > rule->detect_bps_max) return 0;
    }

    /* ─── interval ─── */
    if (rule->detect_interval_min_ms || rule->detect_interval_max_ms) {
        double im = feat ? feat_get(feat, WQE_F_INTERVAL_MEAN) : 0.0;
        if (rule->detect_interval_min_ms &&
            im < rule->detect_interval_min_ms) return 0;
        if (rule->detect_interval_max_ms &&
            im > rule->detect_interval_max_ms) return 0;
    }

    /* ─── symmetry ─── */
    if (!warmup && rule->detect_symmetry_min > 0.0) {
        double s = feat ? feat_get(feat, WQE_F_SYMMETRY)
                        : (flow ? WqeFeatSymmetry(flow) : 0.0);
        if (s < rule->detect_symmetry_min) return 0;
    }

    /* ─── uldl_ratio ─── */
    if (rule->detect_uldl_ratio_max > 0.0) {
        double r = feat ? feat_get(feat, WQE_F_ULDL_RATIO)
                        : (flow ? WqeFeatUlDlRatio(flow) : 0.0);
        if (r > rule->detect_uldl_ratio_max) return 0;
    }

    /* ─── periodicity ─── */
    if (!warmup && rule->detect_periodicity_min > 0.0) {
        double v = feat ? feat_get(feat, WQE_F_PERIODICITY) : 0.0;
        if (v < rule->detect_periodicity_min) return 0;
    }

    /* ─── bimodality ─── */
    if (!warmup && rule->detect_bimodality_min > 0.0) {
        double v = feat ? feat_get(feat, WQE_F_BIMODALITY) : 0.0;
        if (v < rule->detect_bimodality_min) return 0;
    }

    /* ─── rate stability ─── */
    if (!warmup && rule->detect_rate_stability_min > 0.0) {
        double v = feat ? feat_get(feat, WQE_F_RATE_STABILITY) : 0.0;
        if (v < rule->detect_rate_stability_min) return 0;
    }

    /* ─── ack_data_ratio ─── */
    if (rule->detect_ack_data_ratio_min > 0.0) {
        double v = feat ? feat_get(feat, WQE_F_ACK_DATA_RATIO) : 0.0;
        if (v < rule->detect_ack_data_ratio_min) return 0;
    }

    /* ─── retrans ─── */
    if (rule->detect_retrans_max > 0.0) {
        double v = feat ? feat_get(feat, WQE_F_RETRANS)
                        : (flow ? WqeFeatRetrans(flow) : 0.0);
        if (v > rule->detect_retrans_max) return 0;
    }

    /* ─── ooo ─── */
    if (rule->detect_ooo_max > 0.0) {
        double v = feat ? feat_get(feat, WQE_F_OOO)
                        : (flow ? WqeFeatOoo(flow) : 0.0);
        if (v > rule->detect_ooo_max) return 0;
    }

    /* ─── duration ─── */
    if (rule->detect_duration_min_s || rule->detect_duration_max_s) {
        double d = feat ? feat_get(feat, WQE_F_FLOW_DURATION) : 0.0;
        if (rule->detect_duration_min_s &&
            d < (double)rule->detect_duration_min_s) return 0;
        if (rule->detect_duration_max_s &&
            d > (double)rule->detect_duration_max_s) return 0;
    }

    /* ─── rtt ─── */
    if (rule->detect_rtt_min_ms || rule->detect_rtt_max_ms) {
        double v = feat ? feat_get(feat, WQE_F_RTT) : 0.0;
        if (rule->detect_rtt_min_ms &&
            v < (double)rule->detect_rtt_min_ms) return 0;
        if (rule->detect_rtt_max_ms &&
            v > (double)rule->detect_rtt_max_ms) return 0;
    }

    /* ─── jitter (rtt_var) ─── */
    if (rule->detect_jitter_max_ms) {
        double v = feat ? feat_get(feat, WQE_F_RTT_VAR) : 0.0;
        if (v > (double)rule->detect_jitter_max_ms) return 0;
    }

    /* ─── flow count host ─── */
    if (rule->detect_flow_count_host_min ||
        rule->detect_flow_count_host_max) {
        double v = fc ? (double)fc->flow_count_host : 0.0;
        if (rule->detect_flow_count_host_min &&
            v < (double)rule->detect_flow_count_host_min) return 0;
        if (rule->detect_flow_count_host_max &&
            v > (double)rule->detect_flow_count_host_max) return 0;
    }

    /* ─── parallel streams ─── */
    if (rule->detect_parallel_streams_min) {
        double v = fc ? (double)fc->parallel_streams : 0.0;
        if (v < (double)rule->detect_parallel_streams_min) return 0;
    }

    /* ─── bytes_io ─── */
    if (rule->detect_bytes_io_min || rule->detect_bytes_io_max) {
        double v = flow ? WqeFeatBytesIo(flow) : 0.0;
        if (rule->detect_bytes_io_min &&
            v < (double)rule->detect_bytes_io_min) return 0;
        if (rule->detect_bytes_io_max &&
            v > (double)rule->detect_bytes_io_max) return 0;
    }

    /* ─── pktsize mean ─── */
    if (rule->detect_pktsize_min || rule->detect_pktsize_max) {
        double v = feat ? feat_get(feat, WQE_F_PKTSIZE_MEAN) : 0.0;
        if (rule->detect_pktsize_min &&
            v < (double)rule->detect_pktsize_min) return 0;
        if (rule->detect_pktsize_max &&
            v > (double)rule->detect_pktsize_max) return 0;
    }

    /* ─── entropy ─── */
    if (rule->detect_entropy_x100_min || rule->detect_entropy_x100_max) {
        double v = feat ? feat_get(feat, WQE_F_ENTROPY) : 0.0;
        double vx100 = v * 100.0;
        if (rule->detect_entropy_x100_min &&
            vx100 < (double)rule->detect_entropy_x100_min) return 0;
        if (rule->detect_entropy_x100_max &&
            vx100 > (double)rule->detect_entropy_x100_max) return 0;
    }

    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Class-based matching
 * ═══════════════════════════════════════════════════════════════════════ */

int WqePolicyMatchClass(const WQE_RULE *rule,
                          const WQE_MATCH_CTX *ctx)
{
    if (!rule || !ctx) return 0;
    if (rule->cls == WQE_CLASS_UNKNOWN) return 1;

    WQE_CLASS actual = WQE_CLASS_UNKNOWN;
    if (ctx->cls)         actual = ctx->cls->cls;
    else if (ctx->flow)   actual = (WQE_CLASS)ctx->flow->cls;

    if (actual == rule->cls) return 1;

    /* ══════════════════════════════════════════════════════════════
     * در دوره‌ی warmup، classifier هنوز کلاس را انتخاب نکرده و
     * actual = UNKNOWN است. برای rulesی که معیارهای رفتاری قوی
     * دارند (pps/periodicity/bimodality/interval)، اجازه بده
     * WqePolicyMatchAdvanced تعیین تکلیف کند.
     *
     * این اجازه فقط برای rule.cls == GAME و actual == UNKNOWN است.
     * اگر classifier واقعاً چیز دیگری (stream/bulk) گفته، rule
     * رفتاری هم رد می‌شود — چون آن classification معتبر است.
     *
     * برای Rust که tick=20Hz است و classifier ~400ms اول نمی‌تواند
     * قطعی بگوید، این خیلی مهم است.
     * ══════════════════════════════════════════════════════════════ */
    if (rule->cls == WQE_CLASS_GAME &&
        actual == WQE_CLASS_UNKNOWN &&
        (rule->detect_pps_min > 0 ||
         rule->detect_pps_max > 0 ||
         rule->detect_periodicity_min > 0.0 ||
         rule->detect_bimodality_min > 0.0 ||
         rule->detect_interval_max_ms > 0 ||
         rule->detect_symmetry_min > 0.0)) {
        return 1;
    }

    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — DPI pattern matching
 * ═══════════════════════════════════════════════════════════════════════ */

int WqePolicyMatchDpi(const WQE_RULE *rule,
                        const WQE_MATCH_CTX *ctx)
{
    if (!rule || !ctx || !ctx->dpi) return 1;   /* no DPI criteria */

    const WQE_DPI_RESULT *dpi = ctx->dpi;

    int has_dpi = 0;

    /* ─── SNI patterns ─── */
    if (rule->detect_sni_pattern_count > 0) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_SNI)) return 0;
        int matched = 0;
        for (uint32_t i = 0; i < rule->detect_sni_pattern_count; i++) {
            if (WqeWildcardMatchI(rule->detect_sni_patterns[i],
                                    dpi->sni)) {
                matched = 1;
                break;
            }
        }
        if (!matched) return 0;
    }

    /* ─── DNS qname patterns ─── */
    if (rule->detect_dns_qname_count > 0) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_DNS_QNAME)) return 0;
        int matched = 0;
        for (uint32_t i = 0; i < rule->detect_dns_qname_count; i++) {
            if (WqeWildcardMatchI(rule->detect_dns_qname[i],
                                    dpi->dns_qname)) {
                matched = 1;
                break;
            }
        }
        if (!matched) return 0;
    }

    /* ─── JA3 hash ─── */
    if (rule->detect_ja3_hash[0]) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_JA3)) return 0;
        if (WqeStrCaseCmp(rule->detect_ja3_hash, dpi->ja3_hash) != 0)
            return 0;
    }

    /* ─── Cert CN ─── */
    if (rule->detect_cert_cn[0]) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_CERT_CN)) return 0;
        if (!WqeWildcardMatchI(rule->detect_cert_cn, dpi->cert_cn))
            return 0;
    }

    /* ─── Cert Issuer ─── */
    if (rule->detect_cert_issuer[0]) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_CERT_ISSUER)) return 0;
        if (!WqeWildcardMatchI(rule->detect_cert_issuer,
                                dpi->cert_issuer)) return 0;
    }

    /* ─── ALPN ─── */
    if (rule->detect_alpn[0]) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_ALPN)) return 0;
        if (WqeStrCaseCmp(rule->detect_alpn, dpi->alpn) != 0) return 0;
    }

    /* ─── SNI category ─── */
    if (rule->detect_sni_category_set) {
        has_dpi = 1;
        if (!(dpi->flags & WQE_DPI_F_CATEGORIZED)) return 0;
        if (dpi->sni_category != rule->detect_sni_category) return 0;
    }

    (VOID)has_dpi;
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Rule matching (aggregate)
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqePolicyMatchRule(const WQE_RULE *rule,
                              const WQE_MATCH_CTX *ctx,
                              char *reason, uint32_t reason_sz)
{
    if (reason && reason_sz > 0) reason[0] = 0;
    if (!rule || !ctx) return WQE_POLICY_MATCH_NONE;
    if (!rule->enabled) return WQE_POLICY_MATCH_NONE;

    /* ─── Simple criteria ─── */
    if (!WqePolicyMatchSimple(rule, ctx)) {
        if (reason) WqeStrCopy(reason, reason_sz, "simple_fail");
        return WQE_POLICY_MATCH_NONE;
    }

    /* ─── Advanced criteria ─── */
    if (!WqePolicyMatchAdvanced(rule, ctx)) {
        if (reason) WqeStrCopy(reason, reason_sz, "advanced_fail");
        return WQE_POLICY_MATCH_NONE;
    }

    /* ─── Class criteria ─── */
    if (!WqePolicyMatchClass(rule, ctx)) {
        if (reason) WqeStrCopy(reason, reason_sz, "class_fail");
        return WQE_POLICY_MATCH_NONE;
    }

    /* ─── DPI criteria ─── */
    if (!WqePolicyMatchDpi(rule, ctx)) {
        if (reason) WqeStrCopy(reason, reason_sz, "dpi_fail");
        return WQE_POLICY_MATCH_NONE;
    }

    /* ─── Determine match kind ─── */
    uint32_t kind = WQE_POLICY_MATCH_SIMPLE;

    if (rule->detect_score_min > 0.0 || rule->detect_pps_min ||
        rule->detect_bps_min || rule->detect_symmetry_min > 0.0 ||
        rule->detect_periodicity_min > 0.0 ||
        rule->detect_bimodality_min > 0.0 ||
        rule->detect_flow_count_host_min ||
        rule->detect_parallel_streams_min ||
        rule->detect_rtt_min_ms) {
        kind = WQE_POLICY_MATCH_ADVANCED;
    }

    if (rule->detect_sni_pattern_count > 0 ||
        rule->detect_dns_qname_count > 0 ||
        rule->detect_ja3_hash[0] || rule->detect_cert_cn[0] ||
        rule->detect_alpn[0] || rule->detect_sni_category_set) {
        kind = WQE_POLICY_MATCH_DPI;
    }

    if (rule->cls != WQE_CLASS_UNKNOWN &&
        ctx->cls && ctx->cls->cls == rule->cls) {
        kind = WQE_POLICY_MATCH_CLASS;
    }

    if (reason) WqeStrCopy(reason, reason_sz, "matched");
    return kind;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Action builder from rule
 * ═══════════════════════════════════════════════════════════════════════ */

static void action_from_rule(const WQE_RULE *r, WQE_ACTION *a,
                               uint32_t match_kind)
{
    WqePolicyActionDefaults(a);

    a->rule_id = r->id;
    a->rule_name = r->name;
    a->src_rule = r;
    a->match_kind = match_kind;

    /* ─── Base rc ─── */
    if (r->block) {
        a->rc = WQE_POLICY_RC_BLOCK;
        a->block = 1;
        a->action_flags |= WQE_ACTION_F_BLOCK;
    } else if (r->drop_percent > 0) {
        a->rc = WQE_POLICY_RC_DROP;
        a->drop_percent = r->drop_percent;
        a->action_flags |= WQE_ACTION_F_DROP;
    } else {
        a->rc = WQE_POLICY_RC_SEND_AS_IS;
    }

    /* ─── Timing ─── */
    if (r->delay_ms > 0) {
        a->delay_ms = r->delay_ms;
        a->action_flags |= WQE_ACTION_F_DELAY;
    }
    if (r->jitter_ms > 0) {
        a->jitter_ms = r->jitter_ms;
        a->jitter_dist = (uint8_t)r->jitter_dist;
        a->action_flags |= WQE_ACTION_F_JITTER;
    }
    if (r->pacing_ms > 0) {
        a->pacing_ms = r->pacing_ms;
        a->action_flags |= WQE_ACTION_F_PACE;
    }
    if (r->reorder_ms > 0) {
        a->reorder_ms = r->reorder_ms;
        a->reorder_prob = r->reorder_prob ? r->reorder_prob : 40;
        a->ramp_up_ms = r->ramp_up_ms;
        a->action_flags |= WQE_ACTION_F_REORDER;
    }

    /* ─── Reliability ─── */
    if (r->duplicate > 0) {
        a->copies = 1 + r->duplicate;
        a->action_flags |= WQE_ACTION_F_DUPLICATE;
    }
    if (r->fec_ratio > 0) {
        a->fec_ratio = r->fec_ratio;
        a->action_flags |= WQE_ACTION_F_FEC;
    }
    if (r->sample_rate > 1) {
        a->sample_rate = r->sample_rate;
        a->action_flags |= WQE_ACTION_F_SAMPLE;
    }

    /* ─── Shaping ─── */
    if (r->rate_limit_pps > 0) {
        a->rate_limit_pps = r->rate_limit_pps;
        a->action_flags |= WQE_ACTION_F_RATE_LIMIT;
    }
    if (r->rate_limit_bps > 0) {
        a->rate_limit_bps = r->rate_limit_bps;
        a->action_flags |= WQE_ACTION_F_RATE_LIMIT;
    }
    if (r->cir_kbps > 0 || r->pir_kbps > 0) {
        a->cir_kbps = r->cir_kbps;
        a->pir_kbps = r->pir_kbps;
        a->burst_kb = r->burst_kb;
        a->action_flags |= WQE_ACTION_F_SHAPE;
    }

    /* ─── Scheduling ─── */
    a->cls = (uint32_t)r->cls;
    a->sched_level = r->sched_level;
    a->sched_weight = r->sched_weight;
    a->aqm_kind = r->aqm_override;
    if (r->dscp_mark_set) {
        a->dscp = r->dscp_mark;
        a->dscp_set = 1;
    }
    a->action_flags |= WQE_ACTION_F_SCHEDULE;

    /* ─── Modification ─── */
    if (r->ttl_override_set) {
        a->ttl = r->ttl_override;
        a->action_flags |= WQE_ACTION_F_MODIFY_TTL;
    }
    if (r->tos_override_set) {
        a->tos = r->tos_override;
        a->action_flags |= WQE_ACTION_F_MODIFY_TOS;
    }
    if (r->mss_clamp != 0) {
        a->mss_clamp = r->mss_clamp;
        a->action_flags |= WQE_ACTION_F_MODIFY_MSS;
    }
    if (r->ip_id_random) {
        a->ip_id_random = 1;
        a->action_flags |= WQE_ACTION_F_MODIFY_IPID;
    }
    if (r->ip_id_zero) {
        a->ip_id_zero = 1;
        a->action_flags |= WQE_ACTION_F_MODIFY_IPID;
    }
    if (r->win_size_override_set) {
        a->win_size = r->win_size_override;
        a->action_flags |= WQE_ACTION_F_MODIFY_WIN;
    }

    /* ─── ECN marking (was dead config before) ───
     * Rule parser stores ecn_set/ecn_set_enable in wqe_config.c:1450;
     * we now propagate them into the action so WqePolicyApplyModifications
     * can actually write the bits to the IP header. */
    if (r->ecn_set_enable && r->ecn_set != 0) {
        a->ecn_set = r->ecn_set;
        a->ecn_set_enable = 1;
    }

    /* ─── TCP timestamp jitter (was dead config before) ───
     * Used to perturb TCP timestamps so an upstream QoS box cannot
     * fingerprint the flow's tick rate. We store the magnitude in ms;
     * the actual ±N perturbation is applied in
     * WqePolicyApplyModifications using WqeModifyTcpTs. */
    if (r->tcp_ts_jitter > 0) {
        a->tcp_ts_jitter = r->tcp_ts_jitter;
        a->action_flags |= WQE_ACTION_F_MODIFY_WIN;  /* reuse win flag group */
    }

    /* ─── Stealth ─── */
    if (r->frag_drop) {
        a->frag_drop = 1;
        a->action_flags |= WQE_ACTION_F_FRAG_DROP;
    }
    if (r->corrupt_percent > 0) {
        a->corrupt_percent = r->corrupt_percent;
        a->corrupt_bytes = r->corrupt_bytes;
        a->action_flags |= WQE_ACTION_F_CORRUPT;
    }
    if (r->desync_mode != WQE_DESYNC_NONE) {
        a->desync_mode = r->desync_mode;
        a->action_flags |= WQE_ACTION_F_DESYNC;
    }
    if (r->sni_split > 0) {
        a->sni_split = r->sni_split;
        a->action_flags |= WQE_ACTION_F_DESYNC;
    }

    /* ─── Drop burst-aware (was dead config before) ───
     * drop_burst_aware: when set on a bulk rule, the scheduler may
     * drop the packet instead of queueing if the (game) levels above
     * are currently non-empty. burst_cap is the upper bound on the
     * number of packets allowed to slip through during a game burst
     * before this rule starts dropping. */
    if (r->drop_burst_aware) {
        a->drop_burst_aware = 1;
        a->burst_cap = r->burst_cap;
    }

    /* ─── PATCH 14: Burst allowance (was dead config before) ───
     * rule.burst is the maximum number of packets allowed to be sent
     * back-to-back in a single burst, before the scheduler forces a
     * gap. Useful for game flows that emit short bursts of snapshot
     * packets. */
    if (r->burst > 0) {
        a->burst = r->burst;
    }

    /* ─── PATCH 18: Aggressive Reaction Priority Mode ───
     * rule.drop_during_gaming is propagated to the action so the
     * core engine can drop this packet when game traffic is active.
     * The actual "is game active?" check happens in
     * WqeCoreProcessInternal using a global timestamp updated by
     * every game-class packet. */
    if (r->drop_during_gaming) {
        a->drop_during_gaming = 1;
    }

    /* ─── Line ─── */
    if (r->line_prefer[0]) {
        WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
        if (mgr) {
            WQE_LINE_STATE *l = WqeLineFindByName(mgr, r->line_prefer);
            if (l) a->line_id = l->id;
        }
        a->line_sticky = r->line_sticky;
        a->action_flags |= WQE_ACTION_F_ROUTE_LINE;
    }
    if (r->line_fallback[0]) {
        WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
        if (mgr) {
            WQE_LINE_STATE *l = WqeLineFindByName(mgr, r->line_fallback);
            if (l) a->line_fallback_id = l->id;
        }
    }

    /* ─── Count ─── */
    if (r->count) a->action_flags |= WQE_ACTION_F_COUNT;

    /* ─── Modifications present → modified ─── */
    if (a->action_flags & (WQE_ACTION_F_MODIFY_TTL |
                            WQE_ACTION_F_MODIFY_TOS |
                            WQE_ACTION_F_MODIFY_DSCP |
                            WQE_ACTION_F_MODIFY_MSS |
                            WQE_ACTION_F_MODIFY_IPID |
                            WQE_ACTION_F_MODIFY_WIN)) {
        if (a->rc == WQE_POLICY_RC_SEND_AS_IS) {
            a->rc = WQE_POLICY_RC_SEND_MODIFIED;
        }
    }

    /* ─── Timing present → queue ─── */
    if (a->action_flags & (WQE_ACTION_F_DELAY |
                            WQE_ACTION_F_JITTER |
                            WQE_ACTION_F_PACE |
                            WQE_ACTION_F_REORDER)) {
        if (a->rc == WQE_POLICY_RC_SEND_AS_IS) {
            a->rc = WQE_POLICY_RC_QUEUE;
        }
    }

    /* ─── Duplicate present → duplicate ─── */
    if (a->copies > 1 || a->fec_ratio > 0) {
        if (a->rc == WQE_POLICY_RC_SEND_AS_IS) {
            a->rc = WQE_POLICY_RC_DUPLICATE;
        }
    }
}

WQE_STATUS WqePolicyActionFromRule(const WQE_RULE *rule,
                                     WQE_ACTION *out)
{
    if (!rule || !out) return WQE_ERR_PARAM;
    action_from_rule(rule, out, WQE_POLICY_MATCH_SIMPLE);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Trace
 * ═══════════════════════════════════════════════════════════════════════ */

static void trace_reset(WQE_POLICY *p) {
    EnterCriticalSection(&p->trace.lock);
    p->trace.count = 0;
    LeaveCriticalSection(&p->trace.lock);
}

static void trace_add(WQE_POLICY *p, uint32_t rule_id,
                       uint32_t rule_index, uint32_t match_result,
                       uint32_t reason_code, const char *reason)
{
    if (!p->trace.enabled) return;

    EnterCriticalSection(&p->trace.lock);
    if (p->trace.count < POLICY_TRACE_MAX_ENTRIES) {
        WQE_POLICY_TRACE_ENTRY *e =
            &p->trace.entries[p->trace.count];
        e->rule_id = rule_id;
        e->rule_index = rule_index;
        e->match_result = match_result;
        e->reason_code = reason_code;
        WqeStrCopy(e->reason, sizeof(e->reason),
                    reason ? reason : "");
        p->trace.count++;
    }
    LeaveCriticalSection(&p->trace.lock);
}

WQE_STATUS WqePolicySetTrace(WQE_POLICY *p, int enable) {
    if (!p) return WQE_ERR_PARAM;
    p->trace.enabled = enable ? 1 : 0;
    return WQE_OK;
}

uint32_t WqePolicyGetTrace(const WQE_POLICY *p,
                             WQE_POLICY_TRACE_ENTRY *out,
                             uint32_t max)
{
    if (!p || !out || max == 0) return 0;
    EnterCriticalSection((CRITICAL_SECTION *)&p->trace.lock);
    uint32_t n = p->trace.count < max ? p->trace.count : max;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = p->trace.entries[i];
    }
    LeaveCriticalSection((CRITICAL_SECTION *)&p->trace.lock);
    return n;
}

VOID WqePolicyClearTrace(WQE_POLICY *p) {
    if (!p) return;
    trace_reset(p);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Providers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicySetProviders(WQE_POLICY *p,
                                   const WQE_POLICY_PROVIDERS *providers)
{
    if (!p) return WQE_ERR_PARAM;
    if (providers) {
        p->providers = *providers;
    } else {
        memset(&p->providers, 0, sizeof(p->providers));
    }
    return WQE_OK;
}

const WQE_POLICY_PROVIDERS *WqePolicyGetProviders(const WQE_POLICY *p) {
    return p ? &p->providers : NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Main evaluation
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicyEvaluate(WQE_POLICY *p, const WQE_MATCH_CTX *ctx,
                               WQE_ACTION *out)
{
    if (!p || !ctx || !out) return WQE_ERR_PARAM;

    WQE_TIME_US t0 = WqeTimerNowUs();
    WQE_TIME_MS now = ctx->now_ms ? ctx->now_ms : wqe_now_ms();

    p->evaluations++;
    p->last_eval_ms = now;

    trace_reset(p);

    /* ─── Iterate rules in order ─── */
    WQE_RULE *matched = NULL;
    uint32_t match_kind = WQE_POLICY_MATCH_NONE;

    wqe_srw_shared(&p->lock);

    for (uint32_t i = 0; i < p->rule_count; i++) {
        WQE_RULE *r = &p->rules[i];
        if (!r->enabled) continue;

        char reason[64];
        uint32_t kind = WqePolicyMatchRule(r, ctx, reason, sizeof(reason));

        if (kind != WQE_POLICY_MATCH_NONE) {
            p->rule_hits[i]++;
            matched = r;
            match_kind = kind;
            trace_add(p, r->id, i, kind, 0, reason);
            break;
        } else {
            p->rule_misses[i]++;
            trace_add(p, r->id, i, 0, 0, reason);
        }
    }

    /* ─── Update stats ─── */
    switch (match_kind) {
    case WQE_POLICY_MATCH_SIMPLE:   p->matched_simple++; break;
    case WQE_POLICY_MATCH_ADVANCED: p->matched_advanced++; break;
    case WQE_POLICY_MATCH_CLASS:    p->matched_class++; break;
    case WQE_POLICY_MATCH_DPI:      p->matched_dpi++; break;
    case WQE_POLICY_MATCH_PATTERN:  p->matched_pattern++; break;
    case WQE_POLICY_MATCH_OVERRIDE: p->matched_override++; break;
    default: break;
    }

    wqe_srw_unshared(&p->lock);

    /* ─── Build action ─── */
    if (matched) {
        action_from_rule(matched, out, match_kind);
        p->last_match_ms = now;
    } else {
        *out = p->default_action;
        out->rule_id = 0;
        out->rule_name = NULL;
        out->match_kind = WQE_POLICY_MATCH_NONE;
    }

    p->last_action_ms = now;

    /* ─── Timing ─── */
    {
        WQE_TIME_US dt = WqeTimerNowUs() - t0;
        p->eval_time_total_us += dt;
        if (dt > p->eval_time_max_us) p->eval_time_max_us = dt;
        out->policy_time_us = (uint32_t)dt;
    }

    return WQE_OK;
}

WQE_STATUS WqePolicyEvaluateFast(WQE_POLICY *p, const WQE_MATCH_CTX *ctx,
                                   WQE_ACTION *out)
{
    if (!p || !ctx || !out) return WQE_ERR_PARAM;

    /* Same as Evaluate but only simple criteria */
    WqePolicyActionDefaults(out);

    wqe_srw_shared(&p->lock);

    for (uint32_t i = 0; i < p->rule_count; i++) {
        WQE_RULE *r = &p->rules[i];
        if (!r->enabled) continue;

        /* Only simple criteria */
        if (r->detect_sni_pattern_count > 0) continue;
        if (r->detect_dns_qname_count > 0) continue;
        if (r->detect_ja3_hash[0]) continue;

        if (WqePolicyMatchSimple(r, ctx)) {
            action_from_rule(r, out, WQE_POLICY_MATCH_SIMPLE);
            wqe_srw_unshared(&p->lock);
            return WQE_OK;
        }
    }

    wqe_srw_unshared(&p->lock);

    *out = p->default_action;
    return WQE_OK;
}

WQE_STATUS WqePolicyEvaluateRule(WQE_POLICY *p, uint32_t rule_id,
                                   const WQE_MATCH_CTX *ctx,
                                   WQE_ACTION *out)
{
    if (!p || !ctx || !out) return WQE_ERR_PARAM;

    wqe_srw_shared(&p->lock);
    WQE_RULE *r = NULL;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            r = &p->rules[i];
            break;
        }
    }
    if (!r) {
        wqe_srw_unshared(&p->lock);
        return WQE_ERR_NOTFOUND;
    }

    char reason[64];
    uint32_t kind = WqePolicyMatchRule(r, ctx, reason, sizeof(reason));
    if (kind == WQE_POLICY_MATCH_NONE) {
        wqe_srw_unshared(&p->lock);
        return WQE_ERR_NOTFOUND;
    }

    action_from_rule(r, out, kind);
    wqe_srw_unshared(&p->lock);
    return WQE_OK;
}

WQE_RULE *WqePolicyPeekMatch(WQE_POLICY *p, const WQE_MATCH_CTX *ctx) {
    if (!p || !ctx) return NULL;

    wqe_srw_shared(&p->lock);
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].enabled &&
            WqePolicyMatchRule(&p->rules[i], ctx, NULL, 0) !=
            WQE_POLICY_MATCH_NONE) {
            WQE_RULE *r = &p->rules[i];
            wqe_srw_unshared(&p->lock);
            return r;
        }
    }
    wqe_srw_unshared(&p->lock);
    return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Action apply (modifications)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicyApplyModifications(const WQE_ACTION *action,
                                         uint8_t *pkt, uint32_t *len,
                                         WQE_PARSED *parsed)
{
    if (!action || !pkt || !len || !parsed) return WQE_ERR_PARAM;

    uint32_t cur_len = *len;

    /* ─── TTL ─── */
    if (action->action_flags & WQE_ACTION_F_MODIFY_TTL) {
        if (action->ttl != 0) {
            WqeModifyTtl(pkt, cur_len, &parsed->view, action->ttl);
        }
    }

    /* ─── TOS ─── */
    if (action->action_flags & WQE_ACTION_F_MODIFY_TOS) {
        if (action->tos != 0) {
            WqeModifyTos(pkt, cur_len, &parsed->view, action->tos);
        }
    }

    /* ─── DSCP ─── */
    if (action->dscp_set) {
        WqeModifyDscp(pkt, cur_len, &parsed->view, action->dscp);
    }

    /* ─── IP ID ─── */
    if (action->action_flags & WQE_ACTION_F_MODIFY_IPID) {
        uint16_t new_id;
        if (action->ip_id_zero) {
            new_id = 0;
        } else if (action->ip_id_random) {
            new_id = (uint16_t)WqeRandNext();
        } else {
            new_id = wqe_be16(pkt + parsed->view.l3_off + 4) + 1;
        }
        WqeModifyIpId(pkt, cur_len, &parsed->view, new_id);
    }

    /* ─── MSS clamp ─── */
    if (action->action_flags & WQE_ACTION_F_MODIFY_MSS &&
        action->mss_clamp != 0) {
        WqeClampMss(pkt, cur_len, &parsed->view, action->mss_clamp);
    }

    /* ─── TCP window ─── */
    if (action->action_flags & WQE_ACTION_F_MODIFY_WIN &&
        action->win_size != 0) {
        WqeModifyTcpWin(pkt, cur_len, &parsed->view,
                         (uint16_t)action->win_size);
    }

    /* ─── ECN (Explicit Congestion Notification) ───
     * Previously the rule parser stored ecn_set / ecn_set_enable but
     * WqeModifyEcn was never invoked, so the marks never reached the
     * wire. Apply it here so bulk/background classes can signal
     * upstream routers to drop them first under congestion. */
    if (action->ecn_set_enable && action->ecn_set != 0) {
        WqeModifyEcn(pkt, cur_len, &parsed->view, action->ecn_set);
    }

    /* ─── TCP timestamp perturbation ───
     * Previously rule.tcp_ts_jitter was parsed but never applied.
     * We now perturb the TCP timestamp value by ±N ms (uniform) so
     * upstream middleboxes cannot lock onto the flow's true tick rate.
     * Only applies to TCP packets with TS option. */
    if (action->tcp_ts_jitter > 0 && parsed->view.has_ts &&
        parsed->view.proto == WQE_IPPROTO_TCP) {
        uint32_t jit = action->tcp_ts_jitter;
        /* uniform [-jit, +jit] */
        int32_t delta = (int32_t)WqeRandRange((uint32_t)(jit * 2)) - (int32_t)jit;
        int64_t new_ts = (int64_t)parsed->view.ts_val + delta;
        uint32_t new_ts_u32 = (new_ts < 0) ? 0u : (uint32_t)new_ts;
        WqeModifyTcpTs(pkt, cur_len, &parsed->view, new_ts_u32);
    }

    /* ─── Refresh view ─── */
    WqeRefreshView(pkt, cur_len, &parsed->view);

    return WQE_OK;
}

WQE_STATUS WqePolicyApplyStealth(const WQE_ACTION *action,
                                    uint8_t *pkt, uint32_t *len,
                                    const WQE_PARSED *parsed,
                                    WQE_FLOW *flow)
{
    if (!action || !pkt || !len || !parsed) return WQE_ERR_PARAM;

    (VOID)flow;

    /* ─── Frag drop (ghost fragment) ─── */
    if (action->action_flags & WQE_ACTION_F_FRAG_DROP) {
        uint32_t new_len = *len;
        if (WqeTruncateAsFragment(pkt, *len, 8, &new_len) == WQE_OK) {
            *len = new_len;
        }
    }

    /* ─── Corruption ─── */
    if (action->action_flags & WQE_ACTION_F_CORRUPT) {
        if (action->corrupt_percent > 0 &&
            (uint32_t)WqeRandRange(99) < action->corrupt_percent) {
            if (parsed->view.payload_len > 4) {
                uint32_t n = action->corrupt_bytes ? action->corrupt_bytes : 1;
                WqeCorruptPayload(pkt, *len, &parsed->view, n);
            }
        }
    }

    /* ─── Reorder ─── */
    /* Note: reorder is not applied in-place; the caller schedules the
       packet with a delay. We just signal it here. */

    /* ─── Desync (SNI split) ─── */
    if (action->action_flags & WQE_ACTION_F_DESYNC &&
        action->desync_mode == WQE_DESYNC_SPLIT) {
        /* SNI splitting requires a second packet buffer, handled
           by the caller (wqe_stealth). Skip here. */
    }

    return WQE_OK;
}

int WqePolicyActionIsPass(const WQE_ACTION *action) {
    if (!action) return 0;
    if (action->rc != WQE_POLICY_RC_SEND_AS_IS &&
        action->rc != WQE_POLICY_RC_SEND_MODIFIED) return 0;
    if (action->action_flags != 0) return 0;
    return 1;
}

int WqePolicyActionModifies(const WQE_ACTION *action) {
    if (!action) return 0;
    return (action->action_flags & (WQE_ACTION_F_MODIFY_TTL |
                                     WQE_ACTION_F_MODIFY_TOS |
                                     WQE_ACTION_F_MODIFY_DSCP |
                                     WQE_ACTION_F_MODIFY_MSS |
                                     WQE_ACTION_F_MODIFY_IPID |
                                     WQE_ACTION_F_MODIFY_WIN)) != 0;
}

WQE_STATUS WqePolicyActionToString(const WQE_ACTION *action,
                                     char *buf, uint32_t buf_sz)
{
    if (!action || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "Action[rc=%u rule=%u cls=%u sched=%u/%u",
        action->rc, action->rule_id, action->cls,
        action->sched_level, action->sched_weight);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    if (action->delay_ms) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                        " delay=%ums", action->delay_ms);
        if (n > 0) pos += (uint32_t)n;
    }
    if (action->jitter_ms) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                        " jitter=%ums", action->jitter_ms);
        if (n > 0) pos += (uint32_t)n;
    }
    if (action->copies > 1) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                        " copies=%u", action->copies);
        if (n > 0) pos += (uint32_t)n;
    }
    if (action->action_flags & WQE_ACTION_F_FRAG_DROP) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, " frag_drop");
        if (n > 0) pos += (uint32_t)n;
    }
    if (action->action_flags & WQE_ACTION_F_CORRUPT) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                        " corrupt=%u%%", action->corrupt_percent);
        if (n > 0) pos += (uint32_t)n;
    }
    if (action->line_id != UINT32_MAX) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                        " line=%u", action->line_id);
        if (n > 0) pos += (uint32_t)n;
    }

    _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "]");
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Lifecycle (create / destroy / reload)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_POLICY *WqePolicyCreate(const WQE_CONFIG *cfg) {
    if (!InterlockedCompareExchange(&g_policy_initialized, 0, 0)) {
        WqePolicyInit();
    }

    WQE_POLICY *p = (WQE_POLICY *)WqeAllocZero(sizeof(WQE_POLICY));
    if (!p) return NULL;

    p->rule_count = 0;
    WqePolicyActionPass(&p->default_action);
    p->flags = WQE_POLICY_F_INITIALIZED | WQE_POLICY_F_CLASSIFY_FIRST;

    InitializeCriticalSection(&p->trace.lock);
    p->trace.count = 0;
    p->trace.enabled = 0;

    wqe_srw_init(&p->lock);

    p->reg_next = NULL;

    /* ─── Load rules from config ─── */
    if (cfg) {
        uint32_t count = cfg->rule_count;
        if (count > WQE_POLICY_MAX_RULES) count = WQE_POLICY_MAX_RULES;
        for (uint32_t i = 0; i < count; i++) {
            p->rules[i] = cfg->rules[i];
        }
        p->rule_count = count;
    }

    /* Policy evaluation is first-match-wins. Apply the configured priority
     * before registering the policy so broad low-priority rules (especially
     * catch-all) cannot shadow specific game/voice/DNS rules. */
    WqePolicySortByPriority(p);

    WqePolicyRegistryAdd(p);

    WqeLog(WQE_LOG_INFO, "Policy created: %u rules", p->rule_count);
    return p;
}

VOID WqePolicyDestroy(WQE_POLICY *p) {
    if (!p) return;

    WqePolicyRegistryRemove(p);

    DeleteCriticalSection(&p->trace.lock);

    WqeFree(p);
}

WQE_STATUS WqePolicyReload(WQE_POLICY *p, const WQE_CONFIG *cfg) {
    if (!p || !cfg) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    p->rule_count = 0;
    uint32_t count = cfg->rule_count;
    if (count > WQE_POLICY_MAX_RULES) count = WQE_POLICY_MAX_RULES;
    for (uint32_t i = 0; i < count; i++) {
        p->rules[i] = cfg->rules[i];
    }
    p->rule_count = count;
    memset(p->rule_hits, 0, sizeof(p->rule_hits));
    memset(p->rule_misses, 0, sizeof(p->rule_misses));

    wqe_srw_unexcl(&p->lock);

    /* Reload follows the same first-match priority contract as creation. */
    WqePolicySortByPriority(p);

    WqeLog(WQE_LOG_INFO, "Policy reloaded: %u rules", p->rule_count);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Rule query API
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqePolicyRuleCount(const WQE_POLICY *p) {
    return p ? p->rule_count : 0;
}

const WQE_RULE *WqePolicyRuleById(const WQE_POLICY *p, uint32_t rule_id) {
    if (!p) return NULL;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) return &p->rules[i];
    }
    return NULL;
}

const WQE_RULE *WqePolicyRuleByIndex(const WQE_POLICY *p,
                                       uint32_t index)
{
    if (!p || index >= p->rule_count) return NULL;
    return &p->rules[index];
}

uint32_t WqePolicyListRules(const WQE_POLICY *p,
                              const WQE_RULE **out, uint32_t max)
{
    if (!p || !out || max == 0) return 0;
    uint32_t n = p->rule_count < max ? p->rule_count : max;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = &p->rules[i];
    }
    return n;
}

WQE_STATUS WqePolicyEnableRule(WQE_POLICY *p, uint32_t rule_id,
                                 int enable)
{
    if (!p) return WQE_ERR_PARAM;
    wqe_srw_excl(&p->lock);
    WQE_STATUS s = WQE_ERR_NOTFOUND;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            p->rules[i].enabled = enable ? 1 : 0;
            s = WQE_OK;
            break;
        }
    }
    wqe_srw_unexcl(&p->lock);
    return s;
}

WQE_STATUS WqePolicyMoveRule(WQE_POLICY *p, uint32_t rule_id,
                               uint32_t new_index)
{
    if (!p) return WQE_ERR_PARAM;
    if (new_index >= p->rule_count) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    uint32_t cur = UINT32_MAX;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) { cur = i; break; }
    }
    if (cur == UINT32_MAX) {
        wqe_srw_unexcl(&p->lock);
        return WQE_ERR_NOTFOUND;
    }

    WQE_RULE tmp = p->rules[cur];
    if (cur < new_index) {
        for (uint32_t i = cur; i < new_index; i++)
            p->rules[i] = p->rules[i + 1];
    } else {
        for (uint32_t i = cur; i > new_index; i--)
            p->rules[i] = p->rules[i - 1];
    }
    p->rules[new_index] = tmp;

    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

uint32_t WqePolicyFindByName(const WQE_POLICY *p, const char *name,
                               const WQE_RULE **out, uint32_t max)
{
    if (!p || !name || !out || max == 0) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->rule_count && n < max; i++) {
        if (WqeStrCaseCmp(p->rules[i].name, name) == 0 ||
            WqeStrCaseStr(p->rules[i].name, name) != NULL) {
            out[n++] = &p->rules[i];
        }
    }
    return n;
}

uint32_t WqePolicyRuleIndex(const WQE_POLICY *p, uint32_t rule_id) {
    if (!p) return UINT32_MAX;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) return i;
    }
    return UINT32_MAX;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Rule editing (runtime)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicyAddRule(WQE_POLICY *p, const WQE_RULE *rule,
                              uint32_t index, uint32_t *out_id)
{
    if (!p || !rule) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    if (p->rule_count >= WQE_POLICY_MAX_RULES) {
        wqe_srw_unexcl(&p->lock);
        return WQE_ERR_FULL;
    }

    uint32_t insert = (index == UINT32_MAX) ? p->rule_count : index;
    if (insert > p->rule_count) insert = p->rule_count;

    /* Shift right */
    for (uint32_t i = p->rule_count; i > insert; i--) {
        p->rules[i] = p->rules[i - 1];
    }

    p->rules[insert] = *rule;
    if (p->rules[insert].id == 0) {
        /* Assign new ID */
        uint32_t max_id = 0;
        for (uint32_t i = 0; i < p->rule_count; i++) {
            if (p->rules[i].id > max_id) max_id = p->rules[i].id;
        }
        p->rules[insert].id = max_id + 1;
    }
    p->rule_count++;

    if (out_id) *out_id = p->rules[insert].id;

    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

WQE_STATUS WqePolicyRemoveRule(WQE_POLICY *p, uint32_t rule_id) {
    if (!p) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    uint32_t idx = UINT32_MAX;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) { idx = i; break; }
    }
    if (idx == UINT32_MAX) {
        wqe_srw_unexcl(&p->lock);
        return WQE_ERR_NOTFOUND;
    }

    for (uint32_t i = idx; i + 1 < p->rule_count; i++) {
        p->rules[i] = p->rules[i + 1];
    }
    p->rule_count--;

    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

WQE_STATUS WqePolicyReplaceRule(WQE_POLICY *p, uint32_t rule_id,
                                  const WQE_RULE *new_rule)
{
    if (!p || !new_rule) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            p->rules[i] = *new_rule;
            p->rules[i].id = rule_id;
            wqe_srw_unexcl(&p->lock);
            return WQE_OK;
        }
    }
    wqe_srw_unexcl(&p->lock);
    return WQE_ERR_NOTFOUND;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Patch single field
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct FIELD_MAP_S {
    const char *key;
    uint32_t    offset;
    uint32_t    size;
} FIELD_MAP;

WQE_STATUS WqePolicyPatchRule(WQE_POLICY *p, uint32_t rule_id,
                                const char *key, const char *value)
{
    if (!p || !key || !value) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    WQE_RULE *r = NULL;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            r = &p->rules[i];
            break;
        }
    }
    if (!r) {
        wqe_srw_unexcl(&p->lock);
        return WQE_ERR_NOTFOUND;
    }

    /* Dispatch by key string */
    if (WqeStrCaseCmp(key, WQE_KEY_ENABLED) == 0) {
        int bv;
        if (WqeParseBool(value, &bv) == 0) r->enabled = bv;
    } else if (WqeStrCaseCmp(key, WQE_KEY_NAME) == 0) {
        WqeStrCopy(r->name, sizeof(r->name), value);
    } else if (WqeStrCaseCmp(key, WQE_KEY_DELAY_MS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->delay_ms = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_JITTER_MS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->jitter_ms = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_PACING_MS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->pacing_ms = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_DUPLICATE) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->duplicate = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_FEC_RATIO) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->fec_ratio = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_RATE_LIMIT_PPS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->rate_limit_pps = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_SCHED_LEVEL) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            r->sched_level = v;
            r->sched_level_set = 1;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_SCHED_WEIGHT) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            r->sched_weight = v;
            r->sched_weight_set = 1;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_TTL_OVERRIDE) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            r->ttl_override = (uint8_t)v;
            r->ttl_override_set = 1;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_TOS_OVERRIDE) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            r->tos_override = (uint8_t)v;
            r->tos_override_set = 1;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_MSS_CLAMP) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->mss_clamp = (uint16_t)v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_BLOCK) == 0) {
        int bv;
        if (WqeParseBool(value, &bv) == 0) r->block = bv;
    } else if (WqeStrCaseCmp(key, WQE_KEY_DROP_PERCENT) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            if (v > 100) v = 100;
            r->drop_percent = v;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_CORRUPT_PERCENT) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            if (v > 100) v = 100;
            r->corrupt_percent = v;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_REORDER_MS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->reorder_ms = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_REORDER_PROB) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) {
            if (v > 100) v = 100;
            r->reorder_prob = v;
        }
    } else if (WqeStrCaseCmp(key, WQE_KEY_FRAG_DROP) == 0) {
        int bv;
        if (WqeParseBool(value, &bv) == 0) r->frag_drop = bv;
    } else if (WqeStrCaseCmp(key, WQE_KEY_CIR_KBPS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->cir_kbps = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_PIR_KBPS) == 0) {
        uint32_t v;
        if (WqeParseUint32(value, &v) == 0) r->pir_kbps = v;
    } else if (WqeStrCaseCmp(key, WQE_KEY_LINE_PREFER) == 0) {
        WqeStrCopy(r->line_prefer, sizeof(r->line_prefer), value);
    } else if (WqeStrCaseCmp(key, WQE_KEY_LINE_FALLBACK) == 0) {
        WqeStrCopy(r->line_fallback, sizeof(r->line_fallback), value);
    } else {
        wqe_srw_unexcl(&p->lock);
        return WQE_ERR_NOTFOUND;
    }

    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Default action
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicySetDefaultAction(WQE_POLICY *p,
                                       const WQE_ACTION *action)
{
    if (!p || !action) return WQE_ERR_PARAM;
    wqe_srw_excl(&p->lock);
    p->default_action = *action;
    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

WQE_STATUS WqePolicyGetDefaultAction(const WQE_POLICY *p,
                                       WQE_ACTION *out)
{
    if (!p || !out) return WQE_ERR_PARAM;
    *out = p->default_action;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Flags
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicySetFlags(WQE_POLICY *p, uint32_t flags) {
    if (!p) return WQE_ERR_PARAM;
    p->flags = flags;
    return WQE_OK;
}

uint32_t WqePolicyGetFlags(const WQE_POLICY *p) {
    return p ? p->flags : 0;
}

WQE_STATUS WqePolicySetClassifyFirst(WQE_POLICY *p, int enable) {
    if (!p) return WQE_ERR_PARAM;
    if (enable) p->flags |= WQE_POLICY_F_CLASSIFY_FIRST;
    else        p->flags &= ~WQE_POLICY_F_CLASSIFY_FIRST;
    return WQE_OK;
}

WQE_STATUS WqePolicySetClassRules(WQE_POLICY *p, int enable) {
    if (!p) return WQE_ERR_PARAM;
    if (enable) p->flags |= WQE_POLICY_F_CLASS_RULES;
    else        p->flags &= ~WQE_POLICY_F_CLASS_RULES;
    return WQE_OK;
}

WQE_STATUS WqePolicySetFeaturesRequired(WQE_POLICY *p, int enable) {
    if (!p) return WQE_ERR_PARAM;
    if (enable) p->flags |= WQE_POLICY_F_FEATURES_REQUIRED;
    else        p->flags &= ~WQE_POLICY_F_FEATURES_REQUIRED;
    return WQE_OK;
}

WQE_STATUS WqePolicySetDpiRequired(WQE_POLICY *p, int enable) {
    if (!p) return WQE_ERR_PARAM;
    if (enable) p->flags |= WQE_POLICY_F_DPI_REQUIRED;
    else        p->flags &= ~WQE_POLICY_F_DPI_REQUIRED;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 23 — Bulk operations
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqePolicyDisableAll(WQE_POLICY *p) {
    if (!p) return;
    wqe_srw_excl(&p->lock);
    for (uint32_t i = 0; i < p->rule_count; i++) p->rules[i].enabled = 0;
    wqe_srw_unexcl(&p->lock);
}

VOID WqePolicyEnableAll(WQE_POLICY *p) {
    if (!p) return;
    wqe_srw_excl(&p->lock);
    for (uint32_t i = 0; i < p->rule_count; i++) p->rules[i].enabled = 1;
    wqe_srw_unexcl(&p->lock);
}

uint32_t WqePolicyEnabledCount(const WQE_POLICY *p) {
    if (!p) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].enabled) n++;
    }
    return n;
}

WQE_STATUS WqePolicySortByPriority(WQE_POLICY *p) {
    if (!p) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);

    /* Stable insertion sort by priority descending */
    for (uint32_t i = 1; i < p->rule_count; i++) {
        WQE_RULE key = p->rules[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && p->rules[j].priority < key.priority) {
            p->rules[j + 1] = p->rules[j];
            j--;
        }
        p->rules[j + 1] = key;
    }

    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 24 — Validation
 * ═══════════════════════════════════════════════════════════════════════ */

static void policy_diag_add(WQE_POLICY_DIAG *d, const char *fmt, ...) {
    va_list ap;
    if (!d || d->msg_count >= 64) return;
    va_start(ap, fmt);
    _vsnprintf_s(d->messages[d->msg_count], 160, _TRUNCATE, fmt, ap);
    va_end(ap);
    d->msg_count++;
}

WQE_STATUS WqePolicyValidate(WQE_POLICY *p, WQE_POLICY_DIAG *out) {
    if (!p) return WQE_ERR_PARAM;

    if (out) memset(out, 0, sizeof(*out));

    wqe_srw_shared(&p->lock);

    for (uint32_t i = 0; i < p->rule_count; i++) {
        const WQE_RULE *r = &p->rules[i];

        if (out) out->rules_checked++;

        if (r->name[0] == 0) {
            if (out) { out->warnings++;
                policy_diag_add(out, "Rule %u: empty name", r->id); }
        }

        if (r->src_port_min > r->src_port_max) {
            if (out) { out->errors++;
                policy_diag_add(out, "Rule %u: src_port_min > max", r->id); }
        }
        if (r->dst_port_min > r->dst_port_max) {
            if (out) { out->errors++;
                policy_diag_add(out, "Rule %u: dst_port_min > max", r->id); }
        }
        if (r->size_max && r->size_min > r->size_max) {
            if (out) { out->errors++;
                policy_diag_add(out, "Rule %u: size_min > max", r->id); }
        }

        /* Detect rules with no criteria at all */
        int has_criteria = 0;
        if (r->proto) has_criteria = 1;
        if (r->size_min || r->size_max) has_criteria = 1;
        if (r->src_port_min || r->src_port_max != 0xFFFF) has_criteria = 1;
        if (r->dst_port_min || r->dst_port_max != 0xFFFF) has_criteria = 1;
        if (r->src_ip_mask || r->dst_ip_mask) has_criteria = 1;
        if (r->cls != WQE_CLASS_UNKNOWN) has_criteria = 1;
        if (wqe_det_any(&r->detect_mask)) has_criteria = 1;
        if (r->detect_sni_pattern_count > 0) has_criteria = 1;
        if (r->detect_dns_qname_count > 0) has_criteria = 1;
        if (r->detect_ja3_hash[0]) has_criteria = 1;

        if (!has_criteria && r->enabled) {
            if (out) { out->warnings++;
                out->rules_empty++;
                policy_diag_add(out, "Rule %u: matches everything (no criteria)",
                                r->id); }
        }
    }

    wqe_srw_unshared(&p->lock);
    return (out && out->errors > 0) ? WQE_ERR_CONFIG : WQE_OK;
}

int WqePolicyRuleShadowed(WQE_POLICY *p, uint32_t rule_id) {
    if (!p) return 0;

    wqe_srw_shared(&p->lock);

    uint32_t target_idx = UINT32_MAX;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) { target_idx = i; break; }
    }
    if (target_idx == UINT32_MAX) {
        wqe_srw_unshared(&p->lock);
        return 0;
    }

    /* Check if any earlier rule matches a superset */
    int shadowed = 0;
    for (uint32_t i = 0; i < target_idx; i++) {
        const WQE_RULE *prev = &p->rules[i];
        const WQE_RULE *target = &p->rules[target_idx];
        if (!prev->enabled) continue;

        /* Only simple check: earlier rule is broader */
        int prev_broad = (prev->proto == 0 &&
                           prev->size_min == 0 &&
                           prev->size_max == 0 &&
                           prev->src_port_min == 0 &&
                           prev->src_port_max == 0xFFFF &&
                           prev->dst_port_min == 0 &&
                           prev->dst_port_max == 0xFFFF &&
                           !wqe_det_any(&prev->detect_mask) &&
                           prev->detect_sni_pattern_count == 0 &&
                           prev->cls == WQE_CLASS_UNKNOWN);

        if (prev_broad) {
            /* Earlier rule matches everything */
            if (prev->block || prev->drop_percent == 100) {
                shadowed = 1;
                break;
            }
        }

        /* Same priority + same criteria + earlier → shadowed */
        if (prev->priority == target->priority &&
            prev->proto == target->proto &&
            prev->size_min == target->size_min &&
            prev->size_max == target->size_max &&
            prev->src_port_min == target->src_port_min &&
            prev->src_port_max == target->src_port_max &&
            prev->dst_port_min == target->dst_port_min &&
            prev->dst_port_max == target->dst_port_max) {
            shadowed = 1;
            break;
        }
    }

    wqe_srw_unshared(&p->lock);
    return shadowed;
}

VOID WqePolicyDiagPrint(const WQE_POLICY_DIAG *d) {
    if (!d) return;
    WqeLog(WQE_LOG_INFO,
            "Policy validation: errors=%u warnings=%u rules=%u unreachable=%u",
            d->errors, d->warnings, d->rules_checked, d->rules_unreachable);
    for (uint32_t i = 0; i < d->msg_count; i++) {
        WqeLog(WQE_LOG_INFO, "  %s", d->messages[i]);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 25 — Snapshot / diff
 * ═══════════════════════════════════════════════════════════════════════ */

struct WQE_POLICY_SNAPSHOT_S {
    WQE_RULE     rules[WQE_POLICY_MAX_RULES];
    uint32_t     rule_count;
    WQE_TIME_MS  taken_at_ms;
};

WQE_STATUS WqePolicySnapshotTake(WQE_POLICY *p,
                                   WQE_POLICY_SNAPSHOT **out)
{
    if (!p || !out) return WQE_ERR_PARAM;

    WQE_POLICY_SNAPSHOT *snap = (WQE_POLICY_SNAPSHOT *)WqeAlloc(
                                  sizeof(WQE_POLICY_SNAPSHOT));
    if (!snap) return WQE_ERR_NOMEM;

    wqe_srw_shared(&p->lock);
    memcpy(snap->rules, p->rules,
            p->rule_count * sizeof(WQE_RULE));
    snap->rule_count = p->rule_count;
    snap->taken_at_ms = wqe_now_ms();
    wqe_srw_unshared(&p->lock);

    *out = snap;
    return WQE_OK;
}

WQE_STATUS WqePolicySnapshotRestore(WQE_POLICY *p,
                                      const WQE_POLICY_SNAPSHOT *snap)
{
    if (!p || !snap) return WQE_ERR_PARAM;

    wqe_srw_excl(&p->lock);
    memcpy(p->rules, snap->rules,
            snap->rule_count * sizeof(WQE_RULE));
    p->rule_count = snap->rule_count;
    wqe_srw_unexcl(&p->lock);
    return WQE_OK;
}

VOID WqePolicySnapshotFree(WQE_POLICY_SNAPSHOT *snap) {
    if (snap) WqeFree(snap);
}

uint32_t WqePolicyDiff(WQE_POLICY *p, const WQE_POLICY_SNAPSHOT *snap,
                         char *buf, uint32_t buf_sz)
{
    if (!p || !snap || !buf) return 0;

    uint32_t added = 0, removed = 0, modified = 0;

    wqe_srw_shared(&p->lock);

    /* Check for removed & modified */
    for (uint32_t i = 0; i < snap->rule_count; i++) {
        const WQE_RULE *old_r = &snap->rules[i];
        const WQE_RULE *new_r = NULL;
        for (uint32_t j = 0; j < p->rule_count; j++) {
            if (p->rules[j].id == old_r->id) {
                new_r = &p->rules[j];
                break;
            }
        }
        if (!new_r) removed++;
        else if (memcmp(old_r, new_r, sizeof(WQE_RULE)) != 0) modified++;
    }

    /* Check for added */
    for (uint32_t i = 0; i < p->rule_count; i++) {
        int found = 0;
        for (uint32_t j = 0; j < snap->rule_count; j++) {
            if (snap->rules[j].id == p->rules[i].id) {
                found = 1;
                break;
            }
        }
        if (!found) added++;
    }

    wqe_srw_unshared(&p->lock);

    _snprintf_s(buf, buf_sz, _TRUNCATE,
                 "added=%u removed=%u modified=%u",
                 added, removed, modified);
    return added + removed + modified;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 26 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqePolicyGetStats(WQE_POLICY *p, WQE_POLICY_STATS *out) {
    if (!p || !out) return;
    memset(out, 0, sizeof(*out));

    wqe_srw_shared(&p->lock);

    out->evaluations = p->evaluations;
    out->matched_simple = p->matched_simple;
    out->matched_advanced = p->matched_advanced;
    out->matched_class = p->matched_class;
    out->matched_dpi = p->matched_dpi;
    out->matched_pattern = p->matched_pattern;
    out->matched_override = p->matched_override;

    for (uint32_t i = 0; i < p->rule_count && i < WQE_MAX_RULES; i++) {
        out->rule_hits[i] = p->rule_hits[i];
        out->rule_misses[i] = p->rule_misses[i];
    }

    out->total_eval_time_us = p->eval_time_total_us;
    out->max_eval_time_us = p->eval_time_max_us;
    out->avg_eval_time_us = p->evaluations
                          ? p->eval_time_total_us / p->evaluations
                          : 0;
    out->last_eval_ms = p->last_eval_ms;
    out->last_match_ms = p->last_match_ms;
    out->last_action_ms = p->last_action_ms;

    wqe_srw_unshared(&p->lock);
}

VOID WqePolicyResetStats(WQE_POLICY *p) {
    if (!p) return;
    wqe_srw_excl(&p->lock);
    p->evaluations = 0;
    p->matched_simple = 0;
    p->matched_advanced = 0;
    p->matched_class = 0;
    p->matched_dpi = 0;
    p->matched_pattern = 0;
    p->matched_override = 0;
    memset(p->rule_hits, 0, sizeof(p->rule_hits));
    memset(p->rule_misses, 0, sizeof(p->rule_misses));
    p->eval_time_total_us = 0;
    p->eval_time_max_us = 0;
    wqe_srw_unexcl(&p->lock);
}

uint64_t WqePolicyRuleHits(const WQE_POLICY *p, uint32_t rule_id) {
    if (!p) return 0;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            return p->rule_hits[i];
        }
    }
    return 0;
}

uint64_t WqePolicyRuleMisses(const WQE_POLICY *p, uint32_t rule_id) {
    if (!p) return 0;
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            return p->rule_misses[i];
        }
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 27 — Explain
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePolicyExplain(WQE_POLICY *p, const WQE_MATCH_CTX *ctx,
                              char *buf, uint32_t buf_sz)
{
    if (!p || !ctx || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    WQE_ACTION action;
    WQE_STATUS s = WqePolicyEvaluate(p, ctx, &action);
    if (s != WQE_OK) return s;

    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Policy evaluation:\n"
        "  matched rule: %u (%s)\n"
        "  match_kind:   %u\n"
        "  rc:           %u\n"
        "  eval_time:    %u us\n",
        action.rule_id,
        action.rule_name ? action.rule_name : "(none)",
        action.match_kind,
        action.rc,
        action.policy_time_us);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    /* Rule-by-rule trace */
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                     "\nRules tried:\n");
    if (n > 0) pos += (uint32_t)n;

    WQE_POLICY_TRACE_ENTRY trace[32];
    uint32_t tn = WqePolicyGetTrace(p, trace, 32);
    for (uint32_t i = 0; i < tn && pos + 128 < buf_sz; i++) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "  [%2u] rule=%u result=%u reason='%s'\n",
            i, trace[i].rule_id, trace[i].match_result,
            trace[i].reason);
        if (n < 0) break;
        pos += (uint32_t)n;
    }

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 28 — Debug / JSON
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqePolicyDumpState(const WQE_POLICY *p, WQE_LOG_LEVEL level) {
    if (!p) return;
    WqeLog(level, "Policy engine state:");
    WqeLog(level, "  rule_count=%u flags=0x%X", p->rule_count, p->flags);
    WqeLog(level, "  evaluations=%llu",
            (unsigned long long)p->evaluations);
    WqeLog(level, "  matched: simple=%llu advanced=%llu class=%llu "
            "dpi=%llu pattern=%llu override=%llu",
            (unsigned long long)p->matched_simple,
            (unsigned long long)p->matched_advanced,
            (unsigned long long)p->matched_class,
            (unsigned long long)p->matched_dpi,
            (unsigned long long)p->matched_pattern,
            (unsigned long long)p->matched_override);
    WqeLog(level, "  eval time: avg=%llu us max=%llu us",
            p->evaluations
                ? (unsigned long long)(p->eval_time_total_us /
                                        p->evaluations)
                : 0,
            (unsigned long long)p->eval_time_max_us);
}

VOID WqePolicyDumpRule(const WQE_RULE *rule, WQE_LOG_LEVEL level) {
    if (!rule) return;
    WqeLog(level, "Rule id=%u name='%s' enabled=%d cls=%u "
            "priority=%u",
            rule->id, rule->name, rule->enabled,
            (unsigned)rule->cls, rule->priority);
    WqeLog(level, "  proto=%u dir=%u src_port=%u-%u dst_port=%u-%u "
            "size=%u-%u",
            rule->proto, rule->direction,
            rule->src_port_min, rule->src_port_max,
            rule->dst_port_min, rule->dst_port_max,
            rule->size_min, rule->size_max);
    WqeLog(level, "  delay=%ums jitter=%ums pacing=%ums dup=%u fec=%u",
            rule->delay_ms, rule->jitter_ms, rule->pacing_ms,
            rule->duplicate, rule->fec_ratio);
    WqeLog(level, "  sched_level=%u sched_weight=%u cir=%ukbps "
            "pir=%ukbps",
            rule->sched_level, rule->sched_weight,
            rule->cir_kbps, rule->pir_kbps);
    WqeLog(level, "  block=%d drop=%u%% frag_drop=%d corrupt=%u%% "
            "reorder=%ums/%u%%",
            rule->block, rule->drop_percent, rule->frag_drop,
            rule->corrupt_percent, rule->reorder_ms, rule->reorder_prob);
    if (rule->line_prefer[0]) {
        WqeLog(level, "  line_prefer='%s' fallback='%s' sticky=%d",
                rule->line_prefer, rule->line_fallback, rule->line_sticky);
    }
}

VOID WqePolicyDumpAction(const WQE_ACTION *action, WQE_LOG_LEVEL level) {
    if (!action) return;
    char buf[256];
    WqePolicyActionToString(action, buf, sizeof(buf));
    WqeLog(level, "%s", buf);
}

WQE_STATUS WqePolicyStatsToJson(WQE_POLICY *p, char *buf, uint32_t buf_sz) {
    if (!p || !buf) return WQE_ERR_PARAM;

    WQE_POLICY_STATS s;
    WqePolicyGetStats(p, &s);

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"evaluations\":%llu,"
        "\"matched_simple\":%llu,\"matched_advanced\":%llu,"
        "\"matched_class\":%llu,\"matched_dpi\":%llu,"
        "\"matched_pattern\":%llu,\"matched_override\":%llu,"
        "\"total_eval_time_us\":%llu,\"max_eval_time_us\":%llu,"
        "\"avg_eval_time_us\":%llu}",
        (unsigned long long)s.evaluations,
        (unsigned long long)s.matched_simple,
        (unsigned long long)s.matched_advanced,
        (unsigned long long)s.matched_class,
        (unsigned long long)s.matched_dpi,
        (unsigned long long)s.matched_pattern,
        (unsigned long long)s.matched_override,
        (unsigned long long)s.total_eval_time_us,
        (unsigned long long)s.max_eval_time_us,
        (unsigned long long)s.avg_eval_time_us);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqePolicyRuleToJson(const WQE_RULE *rule, char *buf,
                                 uint32_t buf_sz)
{
    if (!rule || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"id\":%u,\"name\":\"%s\",\"enabled\":%d,"
        "\"priority\":%u,\"class\":%u,\"direction\":%u,"
        "\"proto\":%u,\"src_port\":[%u,%u],\"dst_port\":[%u,%u],"
        "\"size\":[%u,%u],"
        "\"delay_ms\":%u,\"jitter_ms\":%u,\"pacing_ms\":%u,"
        "\"duplicate\":%u,\"fec_ratio\":%u,"
        "\"rate_limit_pps\":%u,\"rate_limit_bps\":%u,"
        "\"cir_kbps\":%u,\"pir_kbps\":%u,"
        "\"sched_level\":%u,\"sched_weight\":%u,"
        "\"block\":%d,\"drop_percent\":%u,"
        "\"frag_drop\":%d,\"corrupt_percent\":%u,"
        "\"reorder_ms\":%u,\"reorder_prob\":%u,"
        "\"ttl_override\":%u,\"tos_override\":%u,"
        "\"mss_clamp\":%u,"
        "\"line_prefer\":\"%s\",\"line_fallback\":\"%s\"}",
        rule->id, rule->name, rule->enabled,
        rule->priority, (unsigned)rule->cls, rule->direction,
        rule->proto,
        rule->src_port_min, rule->src_port_max,
        rule->dst_port_min, rule->dst_port_max,
        rule->size_min, rule->size_max,
        rule->delay_ms, rule->jitter_ms, rule->pacing_ms,
        rule->duplicate, rule->fec_ratio,
        rule->rate_limit_pps, rule->rate_limit_bps,
        rule->cir_kbps, rule->pir_kbps,
        rule->sched_level, rule->sched_weight,
        rule->block, rule->drop_percent,
        rule->frag_drop, rule->corrupt_percent,
        rule->reorder_ms, rule->reorder_prob,
        rule->ttl_override, rule->tos_override,
        rule->mss_clamp,
        rule->line_prefer, rule->line_fallback);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqePolicyActionToJson(const WQE_ACTION *action, char *buf,
                                   uint32_t buf_sz)
{
    if (!action || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"rc\":%u,\"rule_id\":%u,\"match_kind\":%u,"
        "\"action_flags\":%u,"
        "\"delay_ms\":%u,\"jitter_ms\":%u,\"reorder_ms\":%u,"
        "\"copies\":%u,\"fec_ratio\":%u,"
        "\"cls\":%u,\"sched_level\":%u,\"sched_weight\":%u,"
        "\"line_id\":%u,\"line_fallback_id\":%u,"
        "\"dscp\":%u,\"dscp_set\":%d,"
        "\"frag_drop\":%d,\"corrupt_percent\":%u,"
        "\"block\":%d,\"drop_percent\":%u,"
        "\"policy_time_us\":%u}",
        action->rc, action->rule_id, action->match_kind,
        action->action_flags,
        action->delay_ms, action->jitter_ms, action->reorder_ms,
        action->copies, action->fec_ratio,
        action->cls, action->sched_level, action->sched_weight,
        action->line_id, action->line_fallback_id,
        action->dscp, action->dscp_set,
        action->frag_drop, action->corrupt_percent,
        action->block, action->drop_percent,
        action->policy_time_us);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}