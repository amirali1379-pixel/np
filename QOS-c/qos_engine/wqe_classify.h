/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_classify.h
 *
 *  QoS Engine — Multi-signal classifier.
 *
 *  این فایل مسئول گرفتن همه‌ی سیگنال‌ها و تصمیم‌گیری نهایی است:
 *
 *      ورودی:
 *          - WQE_FEATURE_VEC    (۱۰۹ feature)
 *          - WQE_DPI_RESULT     (SNI / JA3 / DNS / ...)
 *          - WQE_PERIOD_RESULT  (tick rate / periodicity)
 *          - cross-flow hints   (via WQE_FEAT_CTX)
 *          - history class      (previous decision)
 *          - line / time context
 *
 *      روش‌های تصمیم‌گیری:
 *          1. Weighted score (از wqe_score)
 *          2. Rule-based hard override (SNI pattern → class)
 *          3. Heuristic rules (port 53 → DNS, ...)
 *          4. DPI-based direct classification
 *          5. History hysteresis
 *          6. Voting ensemble
 *
 *      خروجی:
 *          WQE_CLS_RESULT  — class + confidence + reason + scores
 *
 *  الگوریتم کلی:
 *      1. اگر rule-based override وجود دارد → همان
 *      2. اگر DPI قطعی است (SNI category مشخص) → boost
 *      3. همه‌ی score profileها را evaluate کن
 *      4. Top-K را انتخاب کن
 *      5. با history hysteresis چک کن
 *      6. اگر اختلاف کم است → unknown
 *      7. اگر confidence بالا نیست → fallback
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_CLASSIFY_H
#define WQE_CLASSIFY_H

#include "wqe_types.h"
#include "wqe_features.h"
#include "wqe_score.h"
#include "wqe_dpi.h"
#include "wqe_periodicity.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* Max classes to track in result */
#define WQE_CLS_MAX_SCORES        WQE_MAX_CLASSES

/* Max reason string */
#define WQE_CLS_REASON_LEN        192

/* Max hints in a result */
#define WQE_CLS_MAX_HINTS         16

/* Default top-K evaluated */
#define WQE_CLS_DEFAULT_TOPK      3

/* Decision method bitmask */
#define WQE_CM_NONE               0x00000000u
#define WQE_CM_RULE_OVERRIDE      0x00000001u
#define WQE_CM_DPI_SNI            0x00000002u
#define WQE_CM_DPI_JA3            0x00000004u
#define WQE_CM_DPI_DNS            0x00000008u
#define WQE_CM_HEURISTIC          0x00000010u
#define WQE_CM_SCORE              0x00000020u
#define WQE_CM_PERIODICITY        0x00000040u
#define WQE_CM_HISTORY            0x00000080u
#define WQE_CM_CROSSFLOW          0x00000100u
#define WQE_CM_ML                 0x00000200u
#define WQE_CM_VOTING             0x00000400u
#define WQE_CM_FALLBACK           0x00000800u

/* Decision flags */
#define WQE_CF_LOW_CONFIDENCE     (1u << 0)
#define WQE_CF_UNKNOWN_TAIL       (1u << 1)   /* close race */
#define WQE_CF_HISTORY_AGREES     (1u << 2)
#define WQE_CF_HISTORY_CONFLICTS  (1u << 3)
#define WQE_CF_HYSTERESIS_HELD    (1u << 4)   /* held old class */
#define WQE_CF_DPI_STRONG         (1u << 5)
#define WQE_CF_RULE_FORCED        (1u << 6)
#define WQE_CF_REQUIRES_RECHECK   (1u << 7)
#define WQE_CF_MULTIMODAL         (1u << 8)

/* Confidence thresholds (permille for compactness) */
#define WQE_CLS_CONF_HIGH         750
#define WQE_CLS_CONF_MED          500
#define WQE_CLS_CONF_LOW          250
#define WQE_CLS_CONF_MIN_ACCEPT   400

/* Hysteresis: how long to hold old class before switching */
#define WQE_CLS_HYSTERESIS_MS     500

/* Margin: minimum gap between top-1 and top-2 to be decisive */
#define WQE_CLS_MARGIN_MIN        0.15

/* Max history entries per flow */
#define WQE_CLS_HISTORY_LEN       8

/* Voting weights */
#define WQE_VOTE_W_SCORE          1.0
#define WQE_VOTE_W_DPI            2.5
#define WQE_VOTE_W_PERIODICITY    1.5
#define WQE_VOTE_W_HEURISTIC      1.8
#define WQE_VOTE_W_HISTORY        1.2
#define WQE_VOTE_W_CROSSFLOW      1.0

/* Builtin classifier version */
#define WQE_CLS_VERSION           1

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Per-class score entry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CLASS_SCORE_S {
    WQE_CLASS      cls;
    double         score;          /* 0..100 (normalized) */
    double         confidence;     /* 0..1 */
    uint32_t       vote_count;     /* how many methods voted */
    uint32_t       method_mask;    /* WQE_CM_* of voting methods */
    char           top_reason[48]; /* short reason from best method */
} WQE_CLASS_SCORE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Classification result
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CLS_RESULT_S {
    /* ─── Decision ─── */
    WQE_CLASS      cls;                    /* chosen class */
    double         confidence;             /* 0..1 */
    double         agreement;              /* 0..1 (methods agreement) */
    uint32_t       method_mask;            /* WQE_CM_* */
    uint32_t       flags;                  /* WQE_CF_* */

    /* ─── Top-K ─── */
    uint32_t       class_count;            /* how many in scores */
    WQE_CLASS_SCORE scores[WQE_CLS_MAX_SCORES];

    /* ─── Runner-up gap ─── */
    double         margin;                 /* top1 - top2 */
    double         top1_confidence;
    double         top2_confidence;

    /* ─── Reason ─── */
    char           reason[WQE_CLS_REASON_LEN];

    /* ─── Hints (e.g., "SNI matched *.steampowered.com") ─── */
    uint32_t       hint_count;
    char           hints[WQE_CLS_MAX_HINTS][64];

    /* ─── Meta ─── */
    uint32_t       version;
    uint32_t       eval_time_us;
    WQE_TIME_MS    decided_at_ms;
} WQE_CLS_RESULT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Classifier options (tunable)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CLS_OPTS_S {
    /* ─── Decision thresholds ─── */
    uint32_t       min_confidence_permille;  /* default 400 */
    uint32_t       margin_permille;          /* default 150 */
    uint32_t       hysteresis_ms;            /* default 500 */
    uint32_t       top_k;                    /* default 3 */

    /* ─── Method enables ─── */
    int            enable_score;
    int            enable_dpi;
    int            enable_periodicity;
    int            enable_heuristic;
    int            enable_history;
    int            enable_crossflow;
    int            enable_ml;
    int            enable_voting;

    /* ─── Voting weights ─── */
    double         weight_score;
    double         weight_dpi;
    double         weight_periodicity;
    double         weight_heuristic;
    double         weight_history;
    double         weight_crossflow;

    /* ─── Fallback ─── */
    WQE_CLASS      fallback_class;           /* unknown */
    double         fallback_confidence;      /* 0.0 */

    /* ─── History ─── */
    int            hold_on_low_confidence;   /* keep old class */
    uint32_t       recheck_ms;               /* re-classify interval */
    uint32_t       history_len;              /* default 8 */
} WQE_CLS_OPTS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Per-flow classifier state
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Tracks recent decisions, hysteresis, and history-based smoothing.
 * Attached to each WQE_FLOW via cls_state pointer.
 */
typedef struct WQE_CLS_STATE_S WQE_CLS_STATE;

/* History entry */
typedef struct WQE_CLS_HIST_ENTRY_S {
    WQE_CLASS      cls;
    uint16_t       confidence_permille;
    uint16_t       _pad;
    WQE_TIME_MS    when_ms;
    uint32_t       method_mask;
} WQE_CLS_HIST_ENTRY;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeClassifyInit(void);
VOID        WqeClassifyShutdown(void);

WQE_STATUS  WqeClassifySetOpts(const WQE_CLS_OPTS *opts);
WQE_STATUS  WqeClassifyGetOpts(WQE_CLS_OPTS *out);
WQE_STATUS  WqeClassifyResetOpts(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Per-flow state
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_CLS_STATE *WqeClsStateCreate(void);
VOID            WqeClsStateDestroy(WQE_CLS_STATE *st);
VOID            WqeClsStateReset(WQE_CLS_STATE *st);

WQE_STATUS  WqeClsStateAttach(WQE_FLOW *flow);
VOID        WqeClsStateDetach(WQE_FLOW *flow);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Main classification entry point
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Main classification function.
 *
 *   st      : per-flow classifier state (may be NULL)
 *   vec     : feature vector (mandatory)
 *   dpi     : DPI result (may be NULL)
 *   period  : periodicity result (may be NULL)
 *   ctx     : feature context (may be NULL)
 *   opts    : options (NULL = use global)
 *   out     : result (mandatory)
 *
 * Returns WQE_OK on success.
 * Returns WQE_ERR_NOT_READY if features insufficient.
 * Returns WQE_ERR_PARAM on bad arguments.
 */
WQE_STATUS  WqeClassify(WQE_CLS_STATE *st,
                         const WQE_FEATURE_VEC *vec,
                         const WQE_DPI_RESULT *dpi,
                         const WQE_PERIOD_RESULT *period,
                         const WQE_FEAT_CTX *ctx,
                         const WQE_CLS_OPTS *opts,
                         WQE_CLS_RESULT *out);

/*
 * Convenience overload when only vec is available.
 */
WQE_STATUS  WqeClassifyQuick(const WQE_FEATURE_VEC *vec,
                              WQE_CLS_RESULT *out);

/*
 * Re-evaluate a flow after conditions change (e.g., DPI arrived).
 * Uses cached state; does not require caller to hold feature vec.
 */
WQE_STATUS  WqeClassifyReeval(WQE_CLS_STATE *st,
                               const WQE_DPI_RESULT *dpi,
                               WQE_CLS_RESULT *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Individual method evaluators
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Each method returns its best-guess class + confidence.
 * Caller composes them.
 */

/* ─── Rule-based override ─── */
typedef struct WQE_CLS_HINT_S {
    WQE_CLASS      cls;
    double         confidence;
    uint32_t       method;      /* WQE_CM_* */
    char           reason[64];
} WQE_CLS_HINT;

/*
 * Evaluate DPI-based classification (SNI/SNI category/JA3/DNS).
 * Fills out array of hints. Returns count.
 */
uint32_t    WqeClsMethodDpi(const WQE_DPI_RESULT *dpi,
                             WQE_CLS_HINT *out, uint32_t max);

/*
 * Evaluate heuristic rules (port, protocol, size patterns).
 */
uint32_t    WqeClsMethodHeuristic(const WQE_FEATURE_VEC *vec,
                                   const WQE_PARSED *parsed,
                                   WQE_CLS_HINT *out, uint32_t max);

/*
 * Evaluate periodicity method (tick rate → game/voip).
 */
uint32_t    WqeClsMethodPeriodicity(const WQE_PERIOD_RESULT *pr,
                                     WQE_CLS_HINT *out, uint32_t max);

/*
 * Evaluate cross-flow method (multiple streams → bulk).
 */
uint32_t    WqeClsMethodCrossflow(const WQE_FEAT_CTX *ctx,
                                   WQE_CLS_HINT *out, uint32_t max);

/*
 * Evaluate score-based method (uses WqeScoreTopK).
 */
uint32_t    WqeClsMethodScore(const WQE_FEATURE_VEC *vec,
                               WQE_CLS_HINT *out, uint32_t max);

/*
 * Evaluate history method (recent decisions).
 */
uint32_t    WqeClsMethodHistory(const WQE_CLS_STATE *st,
                                 WQE_CLS_HINT *out, uint32_t max);

/*
 * Evaluate ML method (placeholder until ML is implemented).
 */
uint32_t    WqeClsMethodMl(const WQE_FEATURE_VEC *vec,
                            WQE_CLS_HINT *out, uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Voting / ensemble
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Combine hints from multiple methods into a final result.
 *
 *   hints       : array of hints
 *   count       : number of hints
 *   opts        : options with weights
 *   out         : result
 *
 * Applies:
 *   - weighted voting per class
 *   - confidence aggregation
 *   - agreement computation
 *   - reason string
 */
WQE_STATUS  WqeClsVote(const WQE_CLS_HINT *hints, uint32_t count,
                        const WQE_CLS_OPTS *opts,
                        WQE_CLS_RESULT *out);

/*
 * Compute agreement between methods (0..1).
 * 1 = all methods agree, 0 = all disagree.
 */
double      WqeClsAgreement(const WQE_CLS_HINT *hints, uint32_t count);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Hysteresis
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Apply hysteresis: if the flow recently changed class, hold the old
 * class unless new class strongly wins.
 *
 * Returns the final class and updates result->flags with
 * WQE_CF_HYSTERESIS_HELD if held.
 */
WQE_STATUS  WqeClsHysteresis(WQE_CLS_STATE *st,
                              WQE_CLS_RESULT *result,
                              WQE_TIME_MS now_ms);

/*
 * Force a class on a flow, bypassing hysteresis.
 */
VOID        WqeClsForce(WQE_CLS_STATE *st, WQE_CLASS cls);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — History
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Push a decision into history.
 */
VOID        WqeClsHistoryPush(WQE_CLS_STATE *st,
                               WQE_CLASS cls,
                               uint16_t conf_permille,
                               uint32_t method_mask,
                               WQE_TIME_MS now_ms);

/*
 * Get the most common class in recent history (mode).
 * Returns WQE_CLASS_UNKNOWN if no history.
 */
WQE_CLASS   WqeClsHistoryMode(const WQE_CLS_STATE *st);

/*
 * Get the most recent class.
 */
WQE_CLASS   WqeClsHistoryLast(const WQE_CLS_STATE *st);

/*
 * Clear history.
 */
VOID        WqeClsHistoryClear(WQE_CLS_STATE *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Class name string. Never NULL.
 */
const char  *WqeClassName(WQE_CLASS cls);

/*
 * Class from name. Returns WQE_CLASS_UNKNOWN on failure.
 */
WQE_CLASS    WqeClassFromName(const char *name);

/*
 * Method mask to human string.
 * Writes into buf (e.g. "dpi|score|history").
 */
VOID         WqeClsMethodMaskToString(uint32_t mask, char *buf,
                                       uint32_t buf_sz);

/*
 * Confidence from score gap + agreement.
 */
double      WqeClsComputeConfidence(double top1_score,
                                     double top2_score,
                                     double agreement);

/*
 * Whether a class is considered "real-time" (game/voip/control).
 */
WQE_INLINE int wqe_class_is_realtime(WQE_CLASS c) {
    return c == WQE_CLASS_GAME
        || c == WQE_CLASS_VOIP
        || c == WQE_CLASS_CONTROL;
}

/*
 * Whether a class is bulk (stream/update/bulk).
 */
WQE_INLINE int wqe_class_is_bulk(WQE_CLASS c) {
    return c == WQE_CLASS_STREAM
        || c == WQE_CLASS_UPDATE
        || c == WQE_CLASS_BULK;
}

/*
 * Whether a class is interactive-ish.
 */
WQE_INLINE int wqe_class_is_interactive(WQE_CLASS c) {
    return c == WQE_CLASS_INTERACTIVE
        || c == WQE_CLASS_BROWSING
        || c == WQE_CLASS_DNS;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Debug / introspection
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeClsDumpResult(const WQE_CLS_RESULT *r,
                              WQE_LOG_LEVEL level,
                              const char *prefix);

VOID        WqeClsDumpState(const WQE_CLS_STATE *st,
                             WQE_LOG_LEVEL level);

WQE_STATUS  WqeClsResultToJson(const WQE_CLS_RESULT *r,
                                char *buf, uint32_t buf_sz);

WQE_STATUS  WqeClsExplain(const WQE_CLS_RESULT *r,
                           char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CLS_STATS_S {
    uint64_t  evaluations;
    uint64_t  high_conf;
    uint64_t  med_conf;
    uint64_t  low_conf;
    uint64_t  unknown_tail;
    uint64_t  hysteresis_held;
    uint64_t  rule_overrides;
    uint64_t  dpi_hits;
    uint64_t  score_wins;
    uint64_t  period_wins;
    uint64_t  crossflow_wins;
    uint64_t  ml_wins;
    uint64_t  fallback_used;
    uint64_t  history_agrees;
    uint64_t  history_conflicts;
    uint64_t  per_class_count[WQE_MAX_CLASSES];
    uint64_t  states_live;
    uint64_t  states_peak;
} WQE_CLS_STATS;

VOID        WqeClassifyGetStats(WQE_CLS_STATS *out);
VOID        WqeClassifyResetStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Rule-based override registration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Register a hard override rule. When a packet matches `pattern`
 * (wildcard), the class is forced regardless of scoring.
 *
 *   kind : "sni" | "ja3" | "dns" | "ip" | "port"
 *   pattern : wildcard string
 *   cls : class to force
 *   confidence : 0..1
 *
 * Overrides are checked before any other method.
 */
WQE_STATUS  WqeClassifyAddOverride(const char *kind,
                                    const char *pattern,
                                    WQE_CLASS cls,
                                    double confidence);

/*
 * Remove an override by kind+pattern.
 */
WQE_STATUS  WqeClassifyRemoveOverride(const char *kind,
                                       const char *pattern);

/*
 * Remove all overrides.
 */
VOID        WqeClassifyClearOverrides(VOID);

/*
 * Load overrides from INI file:
 *   [override]
 *   sni_0_pattern = *.steampowered.com
 *   sni_0_class   = game
 *   sni_0_conf    = 0.95
 */
WQE_STATUS  WqeClassifyLoadOverrides(const char *ini_path);

/*
 * Number of registered overrides.
 */
uint32_t    WqeClassifyOverrideCount(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Result helpers (inline)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_cls_is_confident(const WQE_CLS_RESULT *r) {
    return r->confidence * 1000.0 >= WQE_CLS_CONF_MED;
}

WQE_INLINE int wqe_cls_is_high_conf(const WQE_CLS_RESULT *r) {
    return r->confidence * 1000.0 >= WQE_CLS_CONF_HIGH;
}

WQE_INLINE int wqe_cls_is_unknown(const WQE_CLS_RESULT *r) {
    return r->cls == WQE_CLASS_UNKNOWN;
}

WQE_INLINE int wqe_cls_has_method(const WQE_CLS_RESULT *r,
                                    uint32_t method) {
    return (r->method_mask & method) != 0;
}

WQE_INLINE int wqe_cls_has_flag(const WQE_CLS_RESULT *r, uint32_t flag) {
    return (r->flags & flag) != 0;
}

WQE_INLINE WQE_CLASS wqe_cls_get(const WQE_CLS_RESULT *r) {
    return r->cls;
}

WQE_INLINE double wqe_cls_conf(const WQE_CLS_RESULT *r) {
    return r->confidence;
}

WQE_INLINE uint32_t wqe_cls_topk_count(const WQE_CLS_RESULT *r) {
    return r->class_count;
}

WQE_INLINE const WQE_CLASS_SCORE *wqe_cls_top1(const WQE_CLS_RESULT *r) {
    return r->class_count > 0 ? &r->scores[0] : NULL;
}

WQE_INLINE const WQE_CLASS_SCORE *wqe_cls_top2(const WQE_CLS_RESULT *r) {
    return r->class_count > 1 ? &r->scores[1] : NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_classify.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_CLASSIFY_H */