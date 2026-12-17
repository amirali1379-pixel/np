/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_policy.h
 *
 *  QoS Engine — Rule engine + policy enforcement.
 *
 *  این فایل قلب تصمیم‌گیری QoS است. تمام خروجی‌های classification،
 *  features، DPI، و context را می‌گیرد و به یک WQE_ACTION تبدیل می‌کند
 *  که scheduler/shaper/pacing/line می‌توانند اجرا کنند.
 *
 *  جریان کار:
 *      1. Parser      → WQE_PARSED
 *      2. DPI         → WQE_DPI_RESULT
 *      3. Flow        → WQE_FLOW
 *      4. Features    → WQE_FEATURE_VEC
 *      5. Classify    → WQE_CLS_RESULT
 *      6. Policy      → WQE_ACTION   ← این فایل
 *      7. Sched/Shape → execution
 *
 *  Rule Engine:
 *      - First-match-wins (ترتیب INI)
 *      - Criteria ساده: proto، ports، size، CIDR، tcp_flags
 *      - Criteria پیشرفته: detect_* (۱۰۹ فیچر)، detect_score_min
 *      - DPI patterns: SNI، DNS، JA3، CERT CN
 *      - Class-based rules
 *      - Priority ordering (fallback)
 *
 *  Action:
 *      - block / drop / delay / jitter / duplicate / fec
 *      - modify: TTL، TOS، DSCP، MSS، IP-ID، window
 *      - stealth: frag_drop، reorder، corrupt، desync
 *      - routing: line_prefer، line_fallback
 *      - scheduling: sched_level، class، aqm_override
 *      - shaping: cir / pir / rate_limit
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_POLICY_H
#define WQE_POLICY_H

#include "wqe_types.h"
#include "wqe_config.h"
#include "wqe_parser.h"
#include "wqe_flow.h"
#include "wqe_dpi.h"
#include "wqe_features.h"
#include "wqe_classify.h"
#include "wqe_line.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Rule engine limits ─── */
#define WQE_POLICY_MAX_RULES           WQE_MAX_RULES
#define WQE_POLICY_MAX_MATCH_STACK     16    /* nested rule refs */

/* ─── Match result ─── */
#define WQE_POLICY_MATCH_NONE          0
#define WQE_POLICY_MATCH_SIMPLE        1
#define WQE_POLICY_MATCH_ADVANCED      2
#define WQE_POLICY_MATCH_CLASS         3
#define WQE_POLICY_MATCH_DPI           4
#define WQE_POLICY_MATCH_PATTERN       5
#define WQE_POLICY_MATCH_OVERRIDE      6

/* ─── Action flags ─── */
#define WQE_ACTION_F_BLOCK             (1u << 0)
#define WQE_ACTION_F_DROP              (1u << 1)
#define WQE_ACTION_F_DELAY             (1u << 2)
#define WQE_ACTION_F_JITTER            (1u << 3)
#define WQE_ACTION_F_DUPLICATE         (1u << 4)
#define WQE_ACTION_F_FEC               (1u << 5)
#define WQE_ACTION_F_MODIFY_TTL        (1u << 6)
#define WQE_ACTION_F_MODIFY_TOS        (1u << 7)
#define WQE_ACTION_F_MODIFY_DSCP       (1u << 8)
#define WQE_ACTION_F_MODIFY_MSS        (1u << 9)
#define WQE_ACTION_F_MODIFY_IPID       (1u << 10)
#define WQE_ACTION_F_MODIFY_WIN        (1u << 11)
#define WQE_ACTION_F_FRAG_DROP         (1u << 12)
#define WQE_ACTION_F_REORDER           (1u << 13)
#define WQE_ACTION_F_CORRUPT           (1u << 14)
#define WQE_ACTION_F_DESYNC            (1u << 15)
#define WQE_ACTION_F_RATE_LIMIT        (1u << 16)
#define WQE_ACTION_F_SHAPE             (1u << 17)
#define WQE_ACTION_F_SCHEDULE          (1u << 18)
#define WQE_ACTION_F_ROUTE_LINE        (1u << 19)
#define WQE_ACTION_F_PACE              (1u << 20)
#define WQE_ACTION_F_SAMPLE            (1u << 21)
#define WQE_ACTION_F_COUNT             (1u << 22)

/* ─── Policy result codes ─── */
#define WQE_POLICY_RC_SEND_AS_IS       0
#define WQE_POLICY_RC_SEND_MODIFIED    1
#define WQE_POLICY_RC_DROP             2
#define WQE_POLICY_RC_BLOCK            3
#define WQE_POLICY_RC_QUEUE            4
#define WQE_POLICY_RC_DUPLICATE        5
#define WQE_POLICY_RC_REDIRECT         6
#define WQE_POLICY_RC_SAMPLE_DROP      7
#define WQE_POLICY_RC_ERR             -1

/* ─── Policy flags ─── */
#define WQE_POLICY_F_INITIALIZED       (1u << 0)
#define WQE_POLICY_F_CLASSIFY_FIRST    (1u << 1)  /* run classify before match */
#define WQE_POLICY_F_FEATURES_REQUIRED (1u << 2)
#define WQE_POLICY_F_DPI_REQUIRED      (1u << 3)
#define WQE_POLICY_F_CLASS_RULES       (1u << 4)  /* use class-based fallback */
#define WQE_POLICY_F_DEFAULT_CATCHALL  (1u << 5)

/* ─── Direction handling ─── */
#define WQE_POLICY_DIR_FORWARD         0
#define WQE_POLICY_DIR_REVERSE         1

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Match context (everything the engine needs)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_MATCH_CTX_S {
    /* ─── Packet ─── */
    const uint8_t        *pkt;         /* raw packet (may be NULL) */
    uint32_t              pkt_len;
    const WQE_PARSED     *parsed;      /* parsed view */
    int                   is_outbound;

    /* ─── Flow ─── */
    WQE_FLOW             *flow;        /* owning flow (may be NULL) */
    uint32_t              flow_hash;

    /* ─── DPI ─── */
    const WQE_DPI_RESULT *dpi;         /* may be NULL */

    /* ─── Features ─── */
    const WQE_FEATURE_VEC *feat;       /* may be NULL */

    /* ─── Classification ─── */
    const WQE_CLS_RESULT *cls;         /* may be NULL */

    /* ─── Context ─── */
    const WQE_FEAT_CTX   *ctx;         /* may be NULL */

    /* ─── Time ─── */
    WQE_TIME_MS           now_ms;

    /* ─── Line (from ingress if applicable) ─── */
    uint32_t              line_id;     /* UINT32_MAX if unknown */
} WQE_MATCH_CTX;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Action (the result of policy evaluation)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_ACTION_S {
    /* ─── Rule that matched ─── */
    uint32_t         rule_id;          /* 0 = no rule (default action) */
    const char      *rule_name;        /* borrowed from rule */
    uint32_t         match_kind;       /* WQE_POLICY_MATCH_* */
    uint32_t         action_flags;     /* WQE_ACTION_F_* */

    /* ─── Overall result ─── */
    uint8_t          rc;               /* WQE_POLICY_RC_* */
    uint8_t          _pad0[3];

    /* ─── Timing ─── */
    uint32_t         delay_ms;         /* base delay */
    uint32_t         jitter_ms;        /* jitter magnitude */
    uint8_t          jitter_dist;      /* WQE_JITTER_DIST */
    uint8_t          _pad1[3];
    uint32_t         pacing_ms;        /* minimum gap */
    uint32_t         reorder_ms;       /* reorder delay */
    uint32_t         reorder_prob;     /* 0..100 */
    uint32_t         ramp_up_ms;

    /* ─── Reliability ─── */
    uint32_t         copies;           /* 1 = no duplication */
    uint32_t         fec_ratio;        /* 0 = off */
    uint32_t         sample_rate;      /* 0 = off */

    /* ─── Rate / shaping ─── */
    uint32_t         rate_limit_pps;   /* 0 = off */
    uint32_t         rate_limit_bps;   /* 0 = off */
    uint32_t         cir_kbps;         /* 0 = off */
    uint32_t         pir_kbps;         /* 0 = off */
    uint32_t         burst_kb;

    /* ─── Scheduling ─── */
    uint32_t         cls;              /* WQE_CLASS (or from classify) */
    uint32_t         sched_level;      /* 0..7 */
    uint32_t         sched_weight;
    WQE_AQM_KIND     aqm_kind;         /* 0 = inherit */
    uint8_t          dscp;             /* 0 = no mark */
    uint8_t          dscp_set;
    uint8_t          _pad2[2];

    /* ─── Packet modification ─── */
    uint8_t          ttl;              /* 0 = no change */
    uint8_t          tos;              /* 0 = no change */
    uint8_t          ecn_set;          /* 0 = no change; 1..3 = ECN codepoint */
    uint8_t          ecn_set_enable;   /* 1 = apply ecn_set */
    uint16_t         mss_clamp;        /* 0 = no change */
    uint16_t         _pad4;
    uint32_t         win_size;         /* 0 = no change */
    int              ip_id_random;
    int              ip_id_zero;
    int              ip_id_seq;
    uint32_t         tcp_ts_jitter;    /* 0 = no change; perturb TCP timestamp by ±N ms */

    /* ─── Stealth ─── */
    int              frag_drop;
    uint32_t         corrupt_percent;  /* 0..100 */
    uint32_t         corrupt_bytes;
    WQE_DESYNC_MODE  desync_mode;
    uint32_t         sni_split;

    /* ─── Routing ─── */
    uint32_t         line_id;          /* selected line */
    uint32_t         line_fallback_id; /* fallback if send fails */
    int              line_sticky;

    /* ─── Drop / block ─── */
    int              block;
    uint32_t         drop_percent;     /* 0..100 */
    int              drop_burst_aware; /* 1 = drop only when scheduler is bursting */
    uint32_t         burst_cap;         /* max packets per burst (0 = unlimited) */
    uint32_t         burst;             /* PATCH 14: burst allowance (packets, 0 = none) */
    int              drop_during_gaming;/* PATCH 18: 1 = drop when game traffic is active */

    /* ─── Sampling ─── */
    uint32_t         sampling_keep_rate;  /* per-mille; 0 = all */
    uint32_t         sampling_rand;

    /* ─── Meta ─── */
    uint32_t         policy_time_us;   /* time to evaluate */
    const WQE_RULE  *src_rule;         /* borrowed pointer */
} WQE_ACTION;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Policy engine statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_POLICY_STATS_S {
    /* ─── Evaluations ─── */
    uint64_t  evaluations;
    uint64_t  no_match;
    uint64_t  matched_simple;
    uint64_t  matched_advanced;
    uint64_t  matched_class;
    uint64_t  matched_dpi;
    uint64_t  matched_pattern;
    uint64_t  matched_override;

    /* ─── Actions ─── */
    uint64_t  sent_as_is;
    uint64_t  sent_modified;
    uint64_t  dropped;
    uint64_t  blocked;
    uint64_t  queued;
    uint64_t  duplicated;
    uint64_t  redirected;
    uint64_t  sampled_drop;

    /* ─── Criteria evaluated ─── */
    uint64_t  simple_criteria_checks;
    uint64_t  advanced_criteria_checks;
    uint64_t  pattern_criteria_checks;
    uint64_t  criteria_misses;

    /* ─── Per-rule hits (max 512 rules) ─── */
    uint64_t  rule_hits[WQE_MAX_RULES];
    uint64_t  rule_misses[WQE_MAX_RULES];

    /* ─── Cost ─── */
    uint64_t  total_eval_time_us;
    uint64_t  max_eval_time_us;
    uint64_t  avg_eval_time_us;

    /* ─── Timestamps ─── */
    WQE_TIME_MS last_eval_ms;
    WQE_TIME_MS last_match_ms;
    WQE_TIME_MS last_action_ms;
} WQE_POLICY_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Policy engine handle
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_POLICY_S WQE_POLICY;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqePolicyInit(void);
VOID        WqePolicyShutdown(void);

/*
 * Create a policy engine (with internal copy of rules).
 */
WQE_POLICY *WqePolicyCreate(const WQE_CONFIG *cfg);

VOID        WqePolicyDestroy(WQE_POLICY *p);

/*
 * Reload rules from a config (hot-reload).
 * Atomic — in-flight evaluations continue with old rules.
 */
WQE_STATUS  WqePolicyReload(WQE_POLICY *p, const WQE_CONFIG *cfg);

/*
 * Get the global policy engine.
 */
WQE_POLICY *WqePolicyGlobal(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Main evaluation API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Evaluate policy for a packet.
 *
 *   p    : policy engine
 *   ctx  : full match context
 *   out  : action
 *
 * Returns WQE_OK on success.
 *
 * Behavior:
 *   1. If WQE_POLICY_F_CLASSIFY_FIRST and cls is NULL → classify first
 *   2. Iterate rules in order
 *   3. First match wins
 *   4. Apply class-based fallback if enabled and no rule matched
 *   5. Fill out with merged action
 */
WQE_STATUS  WqePolicyEvaluate(WQE_POLICY *p, const WQE_MATCH_CTX *ctx,
                                WQE_ACTION *out);

/*
 * Fast variant — skips expensive criteria.
 * Only evaluates simple rules (proto/port/size/CIDR).
 */
WQE_STATUS  WqePolicyEvaluateFast(WQE_POLICY *p, const WQE_MATCH_CTX *ctx,
                                    WQE_ACTION *out);

/*
 * Force-evaluate a specific rule (for testing or explicit dispatch).
 */
WQE_STATUS  WqePolicyEvaluateRule(WQE_POLICY *p, uint32_t rule_id,
                                    const WQE_MATCH_CTX *ctx,
                                    WQE_ACTION *out);

/*
 * Get the next rule that would match, given current context.
 * Useful for debugging.
 */
WQE_RULE   *WqePolicyPeekMatch(WQE_POLICY *p, const WQE_MATCH_CTX *ctx);

/*
 * Explain which rules were tried and why they matched/failed.
 */
WQE_STATUS  WqePolicyExplain(WQE_POLICY *p, const WQE_MATCH_CTX *ctx,
                               char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Rule matching (individual)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Match a single rule against context.
 *
 * Returns WQE_POLICY_MATCH_* on success (0 = no match).
 * Fills `reason` with short reason string (optional).
 */
uint32_t    WqePolicyMatchRule(const WQE_RULE *rule,
                                 const WQE_MATCH_CTX *ctx,
                                 char *reason, uint32_t reason_sz);

/*
 * Match simple criteria only (proto / port / size / cidr / flags).
 */
int         WqePolicyMatchSimple(const WQE_RULE *rule,
                                   const WQE_MATCH_CTX *ctx);

/*
 * Match advanced detection criteria (detect_* fields).
 * Requires feature vector and/or DPI result.
 */
int         WqePolicyMatchAdvanced(const WQE_RULE *rule,
                                     const WQE_MATCH_CTX *ctx);

/*
 * Match class-based rules (rule.cls == ctx->cls->cls).
 */
int         WqePolicyMatchClass(const WQE_RULE *rule,
                                  const WQE_MATCH_CTX *ctx);

/*
 * Match DPI patterns (SNI / DNS / JA3 / CERT).
 */
int         WqePolicyMatchDpi(const WQE_RULE *rule,
                                const WQE_MATCH_CTX *ctx);

/*
 * Match wildcard pattern against string (SNI / DNS).
 * Used by Dpi matcher.
 */
int         WqePolicyMatchWildcard(const char *pattern, const char *str);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Action application helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Apply action to a packet in-place (modifications only).
 *
 *   action    : evaluated action
 *   pkt       : raw packet buffer (must be mutable)
 *   len       : packet length (may change)
 *   parsed    : parsed view (may be refreshed on modify)
 *
 * Returns WQE_OK or error.
 *
 * This does NOT enqueue, schedule, or send — it only applies
 * modifications (TTL / TOS / DSCP / MSS / IP-ID / window).
 */
WQE_STATUS  WqePolicyApplyModifications(const WQE_ACTION *action,
                                          uint8_t *pkt, uint32_t *len,
                                          WQE_PARSED *parsed);

/*
 * Apply stealth modifications (frag / reorder / corrupt / desync).
 * Returns WQE_OK even if no-op.
 */
WQE_STATUS  WqePolicyApplyStealth(const WQE_ACTION *action,
                                    uint8_t *pkt, uint32_t *len,
                                    const WQE_PARSED *parsed,
                                    WQE_FLOW *flow);

/*
 * Check if the action is a "pass-through" (no modification, no drop).
 */
int         WqePolicyActionIsPass(const WQE_ACTION *action);

/*
 * Check if the action modifies the packet.
 */
int         WqePolicyActionModifies(const WQE_ACTION *action);

/*
 * Build a human-readable summary of the action.
 */
WQE_STATUS  WqePolicyActionToString(const WQE_ACTION *action,
                                      char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Rule query API
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t    WqePolicyRuleCount(const WQE_POLICY *p);
const WQE_RULE *WqePolicyRuleById(const WQE_POLICY *p, uint32_t rule_id);
const WQE_RULE *WqePolicyRuleByIndex(const WQE_POLICY *p, uint32_t index);

/*
 * List all rules (borrowed pointers).
 */
uint32_t    WqePolicyListRules(const WQE_POLICY *p,
                                 const WQE_RULE **out, uint32_t max);

/*
 * Enable / disable a rule at runtime.
 */
WQE_STATUS  WqePolicyEnableRule(WQE_POLICY *p, uint32_t rule_id,
                                  int enable);

/*
 * Move a rule to a different position (0-based).
 */
WQE_STATUS  WqePolicyMoveRule(WQE_POLICY *p, uint32_t rule_id,
                                uint32_t new_index);

/*
 * Find rules matching a name (partial / exact).
 */
uint32_t    WqePolicyFindByName(const WQE_POLICY *p, const char *name,
                                  const WQE_RULE **out, uint32_t max);

/*
 * Get rule index (position in evaluation order).
 * Returns UINT32_MAX if not found.
 */
uint32_t    WqePolicyRuleIndex(const WQE_POLICY *p, uint32_t rule_id);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Runtime rule editing
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Add a new rule at the end (or at index).
 */
WQE_STATUS  WqePolicyAddRule(WQE_POLICY *p, const WQE_RULE *rule,
                               uint32_t index /* UINT32_MAX = end */,
                               uint32_t *out_id);

/*
 * Remove a rule by id.
 */
WQE_STATUS  WqePolicyRemoveRule(WQE_POLICY *p, uint32_t rule_id);

/*
 * Update a single field of a rule (hot-patch).
 *   key   : WQE_KEY_* string ("delay_ms", "jitter_ms", ...)
 *   value : new value as string
 */
WQE_STATUS  WqePolicyPatchRule(WQE_POLICY *p, uint32_t rule_id,
                                 const char *key, const char *value);

/*
 * Replace an entire rule.
 */
WQE_STATUS  WqePolicyReplaceRule(WQE_POLICY *p, uint32_t rule_id,
                                   const WQE_RULE *new_rule);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Default action
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * The default action for packets that match no rule.
 */
WQE_STATUS  WqePolicySetDefaultAction(WQE_POLICY *p,
                                        const WQE_ACTION *action);

WQE_STATUS  WqePolicyGetDefaultAction(const WQE_POLICY *p,
                                        WQE_ACTION *out);

/*
 * Fill action with defaults (pass-through).
 */
VOID        WqePolicyActionDefaults(WQE_ACTION *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Pre-baked actions (helper factories)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Build an action from a rule directly (used by tests).
 */
WQE_STATUS  WqePolicyActionFromRule(const WQE_RULE *rule,
                                      WQE_ACTION *out);

/*
 * Build a "pass" action.
 */
VOID        WqePolicyActionPass(WQE_ACTION *out);

/*
 * Build a "drop" action.
 */
VOID        WqePolicyActionDrop(WQE_ACTION *out);

/*
 * Build a "block" action.
 */
VOID        WqePolicyActionBlock(WQE_ACTION *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqePolicyGetStats(WQE_POLICY *p, WQE_POLICY_STATS *out);
VOID        WqePolicyResetStats(WQE_POLICY *p);

/*
 * Per-rule stats.
 */
uint64_t    WqePolicyRuleHits(const WQE_POLICY *p, uint32_t rule_id);
uint64_t    WqePolicyRuleMisses(const WQE_POLICY *p, uint32_t rule_id);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Configuration / flags
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqePolicySetFlags(WQE_POLICY *p, uint32_t flags);
uint32_t    WqePolicyGetFlags(const WQE_POLICY *p);

/*
 * Enable / disable specific optimizations.
 */
WQE_STATUS  WqePolicySetClassifyFirst(WQE_POLICY *p, int enable);
WQE_STATUS  WqePolicySetClassRules(WQE_POLICY *p, int enable);
WQE_STATUS  WqePolicySetFeaturesRequired(WQE_POLICY *p, int enable);
WQE_STATUS  WqePolicySetDpiRequired(WQE_POLICY *p, int enable);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Integration with other modules
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * The policy engine calls these to build context on demand.
 * If the caller already has these, they can pass them in ctx.
 * If not, the engine can compute them:
 */

typedef struct WQE_POLICY_PROVIDERS_S {
    /* Called to classify a packet if ctx.cls == NULL */
    WQE_STATUS (*classify)(const WQE_MATCH_CTX *ctx,
                             WQE_CLS_RESULT *out, void *user);

    /* Called to extract features if ctx.feat == NULL */
    WQE_STATUS (*features)(const WQE_MATCH_CTX *ctx,
                             WQE_FEATURE_VEC *out, void *user);

    /* Called to probe DPI if ctx.dpi == NULL */
    WQE_STATUS (*dpi)(const WQE_MATCH_CTX *ctx,
                        WQE_DPI_RESULT *out, void *user);

    /* Called to select a line if action.line_id == UINT32_MAX */
    WQE_STATUS (*select_line)(const WQE_MATCH_CTX *ctx,
                                const WQE_ACTION *action,
                                uint32_t *out_line,
                                uint32_t *out_fallback,
                                void *user);

    /* Called to build the feature context if NULL */
    WQE_STATUS (*build_ctx)(const WQE_MATCH_CTX *ctx,
                              WQE_FEAT_CTX *out, void *user);

    void *user;
} WQE_POLICY_PROVIDERS;

WQE_STATUS  WqePolicySetProviders(WQE_POLICY *p,
                                    const WQE_POLICY_PROVIDERS *providers);

const WQE_POLICY_PROVIDERS *WqePolicyGetProviders(const WQE_POLICY *p);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Rule validation
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_POLICY_DIAG_S {
    uint32_t  errors;
    uint32_t  warnings;
    uint32_t  rules_checked;
    uint32_t  rules_unreachable;    /* shadowed by earlier rules */
    uint32_t  rules_empty;          /* no criteria → matches all */
    char      messages[64][160];
    uint32_t  msg_count;
} WQE_POLICY_DIAG;

WQE_STATUS  WqePolicyValidate(WQE_POLICY *p, WQE_POLICY_DIAG *out);
VOID        WqePolicyDiagPrint(const WQE_POLICY_DIAG *d);

/*
 * Check if a rule is shadowed (unreachable) by earlier rules.
 */
int         WqePolicyRuleShadowed(WQE_POLICY *p, uint32_t rule_id);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Rule cloning / diff
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Clone the current rule set (for snapshots).
 */
typedef struct WQE_POLICY_SNAPSHOT_S WQE_POLICY_SNAPSHOT;

WQE_STATUS  WqePolicySnapshotTake(WQE_POLICY *p,
                                    WQE_POLICY_SNAPSHOT **out);
WQE_STATUS  WqePolicySnapshotRestore(WQE_POLICY *p,
                                       const WQE_POLICY_SNAPSHOT *snap);
VOID        WqePolicySnapshotFree(WQE_POLICY_SNAPSHOT *snap);

/*
 * Diff between current rules and a snapshot.
 * Returns number of differences. Fills buf with description.
 */
uint32_t    WqePolicyDiff(WQE_POLICY *p, const WQE_POLICY_SNAPSHOT *snap,
                            char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqePolicyDumpState(const WQE_POLICY *p, WQE_LOG_LEVEL level);
VOID        WqePolicyDumpRule(const WQE_RULE *rule, WQE_LOG_LEVEL level);
VOID        WqePolicyDumpAction(const WQE_ACTION *action,
                                  WQE_LOG_LEVEL level);

WQE_STATUS  WqePolicyStatsToJson(WQE_POLICY *p, char *buf, uint32_t buf_sz);
WQE_STATUS  WqePolicyRuleToJson(const WQE_RULE *rule, char *buf,
                                  uint32_t buf_sz);
WQE_STATUS  WqePolicyActionToJson(const WQE_ACTION *action, char *buf,
                                    uint32_t buf_sz);

/*
 * Match trace: for the last evaluation, list rules tried and results.
 */
typedef struct WQE_POLICY_TRACE_ENTRY_S {
    uint32_t  rule_id;
    uint32_t  rule_index;
    uint32_t  match_result;   /* WQE_POLICY_MATCH_* */
    uint32_t  reason_code;    /* internal */
    char      reason[64];
} WQE_POLICY_TRACE_ENTRY;

uint32_t    WqePolicyGetTrace(const WQE_POLICY *p,
                                WQE_POLICY_TRACE_ENTRY *out,
                                uint32_t max);

VOID        WqePolicyClearTrace(WQE_POLICY *p);

WQE_STATUS  WqePolicySetTrace(WQE_POLICY *p, int enable);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Bulk operations
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Disable all rules.
 */
VOID        WqePolicyDisableAll(WQE_POLICY *p);

/*
 * Enable all rules.
 */
VOID        WqePolicyEnableAll(WQE_POLICY *p);

/*
 * Count of enabled rules.
 */
uint32_t    WqePolicyEnabledCount(const WQE_POLICY *p);

/*
 * Sort rules by priority (stable).
 * Rules with same priority preserve order.
 */
WQE_STATUS  WqePolicySortByPriority(WQE_POLICY *p);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_policy_action_is_drop(const WQE_ACTION *a) {
    return a->rc == WQE_POLICY_RC_DROP
        || a->rc == WQE_POLICY_RC_BLOCK
        || a->rc == WQE_POLICY_RC_SAMPLE_DROP;
}

WQE_INLINE int wqe_policy_action_is_block(const WQE_ACTION *a) {
    return a->rc == WQE_POLICY_RC_BLOCK || a->block;
}

WQE_INLINE int wqe_policy_action_is_queue(const WQE_ACTION *a) {
    return a->rc == WQE_POLICY_RC_QUEUE;
}

WQE_INLINE int wqe_policy_action_has_delay(const WQE_ACTION *a) {
    return a->delay_ms > 0 || a->jitter_ms > 0
        || a->pacing_ms > 0 || a->reorder_ms > 0;
}

WQE_INLINE int wqe_policy_action_has_modification(const WQE_ACTION *a) {
    return (a->action_flags & (WQE_ACTION_F_MODIFY_TTL
                             | WQE_ACTION_F_MODIFY_TOS
                             | WQE_ACTION_F_MODIFY_DSCP
                             | WQE_ACTION_F_MODIFY_MSS
                             | WQE_ACTION_F_MODIFY_IPID
                             | WQE_ACTION_F_MODIFY_WIN)) != 0;
}

WQE_INLINE int wqe_policy_action_has_stealth(const WQE_ACTION *a) {
    return (a->action_flags & (WQE_ACTION_F_FRAG_DROP
                             | WQE_ACTION_F_REORDER
                             | WQE_ACTION_F_CORRUPT
                             | WQE_ACTION_F_DESYNC)) != 0;
}

WQE_INLINE int wqe_policy_action_has_shaping(const WQE_ACTION *a) {
    return (a->action_flags & (WQE_ACTION_F_RATE_LIMIT
                             | WQE_ACTION_F_SHAPE)) != 0;
}

WQE_INLINE int wqe_policy_action_is_duplicate(const WQE_ACTION *a) {
    return a->copies > 1 || a->fec_ratio > 0;
}

WQE_INLINE int wqe_policy_action_has_line(const WQE_ACTION *a) {
    return a->line_id != UINT32_MAX;
}

WQE_INLINE void wqe_policy_action_init(WQE_ACTION *a) {
    memset(a, 0, sizeof(*a));
    a->line_id = UINT32_MAX;
    a->line_fallback_id = UINT32_MAX;
    a->copies = 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqePolicyRegistryAdd(WQE_POLICY *p);
VOID        WqePolicyRegistryRemove(WQE_POLICY *p);

typedef int (*WQE_POLICY_ITER_FN)(WQE_POLICY *p, void *user);
uint32_t    WqePolicyRegistryIterate(WQE_POLICY_ITER_FN fn, void *user);
uint32_t    WqePolicyRegistryCount(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_policy.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_POLICY_H */