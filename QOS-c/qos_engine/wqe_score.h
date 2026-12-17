/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_score.h
 *
 *  QoS Engine — Weighted scoring engine.
 *
 *  این فایل مسئول تبدیل بردار ۱۰۹-تایی feature به یک score عددی
 *  برای هر کلاس ترافیک است. classifier از این score استفاده می‌کند
 *  تا کلاس نهایی را انتخاب کند.
 *
 *  معماری:
 *      یک Score Profile برای هر WQE_CLASS وجود دارد که شامل چند
 *      Score Term است. هر Term یک feature را می‌گیرد و بر اساس
 *      یک تابع مشخص (linear/step/sigmoid/gaussian/range) به یک
 *      عدد [0, 1] تبدیل می‌کند، سپس در وزن ضرب می‌شود.
 *
 *      خروجی = sum(weight_i × term_i(feature_i)) / sum(weights)
 *
 *  توابع score (term kinds):
 *      LINEAR    : خطی بین lo و hi
 *      STEP      : پله‌ای با threshold
 *      SIGMOID   : منحنی S-shape در center با شیب sigma
 *      GAUSSIAN  : قله در center با پهنای sigma
 *      BINARY    : ۰ یا ۱ بر اساس threshold
 *      RANGE     : ۱ داخل بازه [lo, hi]، با falloff نرم بیرون
 *      EXP_DECAY : e^(-|x-center|/tau)
 *      LOG       : log-scale بین lo و hi
 *      CUSTOM    : تابع کاربر با fn pointer
 *
 *  کاربرد:
 *      - classifier با score profile per-class تصمیم می‌گیرد
 *      - adaptive tuning می‌تواند وزن‌ها را runtime تغییر دهد
 *      - debug می‌تواند بگوید "چرا این score بالا رفت"
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_SCORE_H
#define WQE_SCORE_H

#include "wqe_types.h"
#include "wqe_features.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* Max terms per profile */
#ifndef WQE_SCORE_MAX_TERMS
#   define WQE_SCORE_MAX_TERMS      48
#endif

/* Max profiles registered simultaneously */
#define WQE_SCORE_MAX_PROFILES       WQE_MAX_CLASSES

/* Score result ranges */
#define WQE_SCORE_MIN                0.0
#define WQE_SCORE_MAX                100.0

/* Default fallback when no terms match */
#define WQE_SCORE_FALLBACK           0.0

/* Sigmoid default steepness */
#define WQE_SIGMOID_DEFAULT_K        5.0

/* Gaussian default sigma ratio (fraction of hi-lo) */
#define WQE_GAUSSIAN_DEFAULT_SIGMA   0.2

/* Range falloff width */
#define WQE_RANGE_DEFAULT_FALLOFF    0.15

/* Minimum weight to consider a term "active" */
#define WQE_SCORE_MIN_WEIGHT         1e-6

/* Normalization epsilon to avoid div-by-zero */
#define WQE_SCORE_EPSILON            1e-9

/* Confidence thresholds for profile scoring */
#define WQE_SCORE_CONF_HIGH          0.75
#define WQE_SCORE_CONF_MED           0.50
#define WQE_SCORE_CONF_LOW           0.25

/* Term flags */
#define WQE_TERMF_REQUIRED           (1u << 0)   /* must be valid */
#define WQE_TERMF_NEGATIVE           (1u << 1)   /* inverts result */
#define WQE_TERMF_NAN_IS_ZERO        (1u << 2)   /* NaN treated as 0 */
#define WQE_TERMF_MISSING_IS_ONE     (1u << 3)   /* missing feature → 1 */
#define WQE_TERMF_SKIP_IF_MISSING    (1u << 4)   /* skip if feature invalid */
#define WQE_TERMF_DISABLED           (1u << 5)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Score term
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Custom function pointer for WQE_TERM_CUSTOM.
 *   x    : raw feature value
 *   user : term->user_data
 *   returns 0..1
 */
typedef double (*WQE_TERM_FN)(double x, void *user);

typedef struct WQE_SCORE_TERM_S {
    /* ─── Identity ─── */
    uint32_t       term_id;         /* optional debug ID */
    char           name[32];        /* optional debug name */
    uint32_t       feat_idx;        /* WQE_F_* index */
    uint32_t       flags;           /* WQE_TERMF_* */

    /* ─── Weight ─── */
    double         weight;          /* raw weight (can be negative) */

    /* ─── Function kind ─── */
    WQE_TERM_KIND  kind;

    /* ─── Parameters (interpretation depends on kind) ─── */
    double         lo;              /* lower bound / first arg */
    double         hi;              /* upper bound / second arg */
    double         center;          /* center (sigmoid/gaussian/exp) */
    double         sigma;           /* width (sigmoid/gaussian) */
    double         threshold;       /* for step/binary */
    double         falloff;         /* for range */
    double         tau;             /* for exp_decay */

    /* ─── Custom fn ─── */
    WQE_TERM_FN    fn;
    void          *user_data;

    /* ─── Runtime stats (updated during evaluation) ─── */
    volatile LONG64 hit_count;
    volatile LONG64 miss_count;
    volatile LONG64 eval_count;
    volatile LONG64 nan_count;
    double          last_value;     /* last computed term output */
} WQE_SCORE_TERM;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Score profile (one per class)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCORE_PROFILE_S {
    /* ─── Identity ─── */
    WQE_CLASS      cls;
    char           name[WQE_MAX_CLASS_NAME];
    char           description[128];
    uint32_t       version;         /* increment on reshape */

    /* ─── Terms ─── */
    uint32_t       term_count;
    WQE_SCORE_TERM terms[WQE_SCORE_MAX_TERMS];

    /* ─── Aggregation ─── */
    int            aggregation;     /* 0=weighted mean, 1=weighted sum */
    double         bias;            /* additive bias after aggregation */
    double         scale;           /* multiplicative scale */
    double         exponent;        /* power (default 1.0) */

    /* ─── Thresholds ─── */
    double         score_min;       /* profile's min (usually 0) */
    double         score_max;       /* profile's max (usually 100) */
    double         threshold;       /* decision threshold */
    double         min_confidence;  /* required for acceptance */
    double         confidence_slope;/* steepness of confidence curve */

    /* ─── Fallback ─── */
    double         fallback_score;  /* when terms can't be evaluated */

    /* ─── Runtime ─── */
    volatile LONG64 eval_count;
    volatile LONG64 hit_threshold;  /* eval where score >= threshold */
    volatile LONG64 total_nan;
    volatile LONG64 total_missing;
} WQE_SCORE_PROFILE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Score evaluation result
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCORE_RESULT_S {
    /* ─── Raw output ─── */
    double         raw;             /* sum(weight_i × term_i) */
    double         normalized;      /* mapped to [score_min, score_max] */
    double         confidence;      /* 0..1 */

    /* ─── Term-level details ─── */
    uint32_t       hits;            /* terms with value > 0 */
    uint32_t       misses;          /* terms with value == 0 */
    uint32_t       na;              /* terms skipped (invalid) */
    uint32_t       nan_count;       /* terms returning NaN */

    /* ─── Top contributing terms (for explain) ─── */
    uint32_t       top_count;
    uint32_t       top_term_idx[4];
    double         top_term_val[4];
    double         top_term_contrib[4];

    /* ─── Meta ─── */
    uint32_t       profile_version;
    uint32_t       eval_time_us;
    int            passed_threshold;
} WQE_SCORE_RESULT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeScoreInit(void);
VOID        WqeScoreShutdown(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Profile registration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Register / replace a profile for a class.
 * The profile is copied into internal storage.
 * Returns WQE_ERR_EXISTS if a profile already exists and overwrite=0.
 */
WQE_STATUS  WqeScoreRegisterProfile(const WQE_SCORE_PROFILE *prof,
                                     int overwrite);

/*
 * Unregister a profile.
 */
WQE_STATUS  WqeScoreUnregisterProfile(WQE_CLASS cls);

/*
 * Get a read-only pointer to a registered profile.
 * Returns NULL if not found.
 */
const WQE_SCORE_PROFILE *WqeScoreGetProfile(WQE_CLASS cls);

/*
 * Get a mutable copy for editing. Caller must WqeScoreCommitEdit
 * after modification to publish.
 */
WQE_SCORE_PROFILE *WqeScoreBeginEdit(WQE_CLASS cls);
WQE_STATUS         WqeScoreCommitEdit(WQE_SCORE_PROFILE *edited);

/*
 * List all registered profiles.
 * Returns count.
 */
uint32_t    WqeScoreListProfiles(WQE_SCORE_PROFILE **out, uint32_t max);

/*
 * Reset to builtin defaults for all classes.
 */
WQE_STATUS  WqeScoreResetDefaults(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Profile loading
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Load all profiles from an INI file.
 *
 * Format:
 *   [game]
 *   term_count   = 5
 *   aggregation  = mean
 *   threshold    = 20
 *
 *   term_0_feature   = pps
 *   term_0_kind      = range
 *   term_0_lo        = 30
 *   term_0_hi        = 200
 *   term_0_weight    = 3.0
 *
 *   term_1_feature   = tick_rate
 *   term_1_kind      = gaussian
 *   term_1_center    = 60
 *   term_1_sigma     = 10
 *   term_1_weight    = 5.0
 *   ...
 *
 * Sections not matching a class name are ignored.
 */
WQE_STATUS  WqeScoreLoadProfiles(const char *ini_path);

/*
 * Load a single profile from an INI file section.
 *   section : e.g. "game"
 */
WQE_STATUS  WqeScoreLoadProfileSection(const char *ini_path,
                                        const char *section,
                                        WQE_SCORE_PROFILE *out);

/*
 * Save a profile back to an INI file.
 * If path doesn't exist, creates it. If section exists, replaces it.
 */
WQE_STATUS  WqeScoreSaveProfile(const char *ini_path,
                                 const WQE_SCORE_PROFILE *prof);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Evaluation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Evaluate a single profile against a feature vector.
 *
 *   prof : profile to evaluate (must be non-NULL)
 *   vec  : feature vector
 *   out  : result (may be NULL if only score needed)
 *
 * Returns raw score.
 */
double      WqeScoreEvaluate(const WQE_SCORE_PROFILE *prof,
                              const WQE_FEATURE_VEC *vec,
                              WQE_SCORE_RESULT *out);

/*
 * Evaluate all registered profiles.
 * Fills `results` array (size = WQE_MAX_CLASSES) and returns number
 * of profiles evaluated.
 *
 * Results are NOT sorted.
 */
uint32_t    WqeScoreEvaluateAll(const WQE_FEATURE_VEC *vec,
                                 WQE_SCORE_RESULT *results,
                                 uint32_t max_results);

/*
 * Evaluate all + sort top-K by normalized score.
 * Fills out_cls and out_res arrays of size top_k.
 * Returns number of results written.
 */
uint32_t    WqeScoreTopK(const WQE_FEATURE_VEC *vec,
                          uint32_t top_k,
                          WQE_CLASS *out_cls,
                          WQE_SCORE_RESULT *out_res);

/*
 * Fast path — evaluate one feature against one term.
 * Useful for testing term behavior.
 */
double      WqeScoreEvalTerm(const WQE_SCORE_TERM *term,
                              double feature_value);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Term constructors (factory helpers)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Helpers for building terms programmatically.
 * All return a term with the given parameters.
 */

WQE_SCORE_TERM  WqeTermLinear(uint32_t feat_idx, double lo, double hi,
                               double weight);

WQE_SCORE_TERM  WqeTermStep(uint32_t feat_idx, double threshold,
                             double weight);

WQE_SCORE_TERM  WqeTermSigmoid(uint32_t feat_idx, double center,
                                double sigma, double weight);

WQE_SCORE_TERM  WqeTermGaussian(uint32_t feat_idx, double center,
                                 double sigma, double weight);

WQE_SCORE_TERM  WqeTermBinary(uint32_t feat_idx, double threshold,
                               double weight);

WQE_SCORE_TERM  WqeTermRange(uint32_t feat_idx, double lo, double hi,
                              double falloff, double weight);

WQE_SCORE_TERM  WqeTermExpDecay(uint32_t feat_idx, double center,
                                 double tau, double weight);

WQE_SCORE_TERM  WqeTermLog(uint32_t feat_idx, double lo, double hi,
                            double weight);

WQE_SCORE_TERM  WqeTermCustom(uint32_t feat_idx, WQE_TERM_FN fn,
                               void *user, double weight);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Term math (individual functions)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * All return a value in [0, 1] (or NaN if input NaN).
 * These are the primitives used by WqeScoreEvalTerm.
 */

double   WqeMathLinear(double x, double lo, double hi);
double   WqeMathStep(double x, double threshold);
double   WqeMathSigmoid(double x, double center, double sigma);
double   WqeMathGaussian(double x, double center, double sigma);
double   WqeMathBinary(double x, double threshold);
double   WqeMathRange(double x, double lo, double hi, double falloff);
double   WqeMathExpDecay(double x, double center, double tau);
double   WqeMathLog(double x, double lo, double hi);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Built-in profiles
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Fill `out` with the builtin profile for a class.
 *
 *   game    : pps, tick_rate, bimodality, symmetry, small_size, ...
 *   voip    : tick_rate, low_jitter, small_size, ...
 *   stream  : high_bps, low_uldl_ratio, rate_stability, ...
 *   update  : very_high_bps, low_pps, high_bytes_io, ...
 *   browsing: medium_pps, medium_bps, variable_rate, ...
 *   bulk    : high_bps, low_pps, ...
 *   dns     : port 53, small_size, query/response ...
 *   interactive: medium, mixed, ...
 *   scavenger: low priority, background...
 */
WQE_STATUS  WqeScoreBuiltinProfile(WQE_CLASS cls, WQE_SCORE_PROFILE *out);

/* Individual builtin profile constructors */
WQE_STATUS  WqeScoreBuiltinGame(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinVoip(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinStream(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinUpdate(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinBrowsing(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinBulk(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinDns(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinInteractive(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinScavenger(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinControl(WQE_SCORE_PROFILE *out);
WQE_STATUS  WqeScoreBuiltinBackground(WQE_SCORE_PROFILE *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Debug / introspection
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Dump profile as human-readable table.
 */
VOID        WqeScoreDumpProfile(const WQE_SCORE_PROFILE *prof,
                                 WQE_LOG_LEVEL level,
                                 const char *prefix);

/*
 * Dump result as human-readable text.
 */
VOID        WqeScoreDumpResult(const WQE_SCORE_RESULT *res,
                                const WQE_SCORE_PROFILE *prof,
                                WQE_LOG_LEVEL level);

/*
 * Dump as JSON (single line).
 */
WQE_STATUS  WqeScoreProfileToJson(const WQE_SCORE_PROFILE *prof,
                                   char *buf, uint32_t buf_sz);

WQE_STATUS  WqeScoreResultToJson(const WQE_SCORE_RESULT *res,
                                  char *buf, uint32_t buf_sz);

/*
 * Explain why a score was high or low:
 *   - list top contributing terms
 *   - list missed terms
 * Writes a multi-line string into buf.
 */
WQE_STATUS  WqeScoreExplain(const WQE_SCORE_PROFILE *prof,
                             const WQE_FEATURE_VEC *vec,
                             char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Weight tuning
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Adjust the weight of a term in a profile.
 * Applied immediately (profile must be registered).
 */
WQE_STATUS  WqeScoreSetTermWeight(WQE_CLASS cls, uint32_t term_idx,
                                   double new_weight);

/*
 * Adjust weight by delta (additive).
 */
WQE_STATUS  WqeScoreAdjustTermWeight(WQE_CLASS cls, uint32_t term_idx,
                                      double delta);

/*
 * Adjust profile threshold.
 */
WQE_STATUS  WqeScoreSetThreshold(WQE_CLASS cls, double new_threshold);

/*
 * Scale all weights in a profile by a factor.
 * Useful for adaptive learning.
 */
WQE_STATUS  WqeScoreScaleWeights(WQE_CLASS cls, double factor);

/*
 * Clamp all weights to [lo, hi] to prevent runaway learning.
 */
VOID        WqeScoreClampWeights(WQE_CLASS cls, double lo, double hi);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCORE_STATS_S {
    uint64_t  evals;
    uint64_t  full_evals;           /* with result struct */
    uint64_t  all_evals;
    uint64_t  topk_evals;
    uint64_t  explains;
    uint64_t  nan_terms;
    uint64_t  missing_features;
    uint64_t  threshold_passes;
    uint64_t  threshold_fails;
    uint64_t  profile_loads;
    uint64_t  profile_saves;
} WQE_SCORE_STATS;

VOID        WqeScoreGetStats(WQE_SCORE_STATS *out);
VOID        WqeScoreResetStats(VOID);

/*
 * Per-term stats (hit/miss/eval counts).
 */
typedef struct WQE_TERM_STATS_S {
    uint32_t  term_id;
    char      name[32];
    uint32_t  feat_idx;
    uint64_t  hits;
    uint64_t  misses;
    uint64_t  evals;
    uint64_t  nans;
    double    last_value;
} WQE_TERM_STATS;

uint32_t    WqeScoreGetTermStats(WQE_CLASS cls, WQE_TERM_STATS *out,
                                  uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Validation
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SCORE_DIAG_S {
    uint32_t  errors;
    uint32_t  warnings;
    char      messages[32][160];
    uint32_t  msg_count;
} WQE_SCORE_DIAG;

WQE_STATUS  WqeScoreValidate(const WQE_SCORE_PROFILE *prof,
                              WQE_SCORE_DIAG *diag);

VOID        WqeScoreDiagPrint(const WQE_SCORE_DIAG *diag);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE double wqe_score_clamp(double x) {
    if (x < WQE_SCORE_MIN) return WQE_SCORE_MIN;
    if (x > WQE_SCORE_MAX) return WQE_SCORE_MAX;
    return x;
}

WQE_INLINE double wqe_score_clamp_unit(double x) {
    if (x < 0.0) return 0.0;
    if (x > 1.0) return 1.0;
    return x;
}

WQE_INLINE int wqe_score_passed(const WQE_SCORE_RESULT *r) {
    return r->passed_threshold;
}

WQE_INLINE double wqe_score_confidence(const WQE_SCORE_RESULT *r) {
    return r->confidence;
}

WQE_INLINE double wqe_score_normalized(const WQE_SCORE_RESULT *r) {
    return r->normalized;
}

/*
 * Quick test: does profile have enough active terms?
 */
WQE_INLINE int wqe_score_profile_valid(const WQE_SCORE_PROFILE *p) {
    if (!p) return 0;
    if (p->term_count == 0) return 0;
    if (p->term_count > WQE_SCORE_MAX_TERMS) return 0;
    return 1;
}

/*
 * Check if a term is a "no-op" (zero weight or disabled).
 */
WQE_INLINE int wqe_term_is_noop(const WQE_SCORE_TERM *t) {
    if (!t) return 1;
    if (t->flags & WQE_TERMF_DISABLED) return 1;
    if (t->weight > -WQE_SCORE_MIN_WEIGHT &&
        t->weight <  WQE_SCORE_MIN_WEIGHT) return 1;
    return 0;
}

/*
 * Weighted contribution of a term.
 */
WQE_INLINE double wqe_term_contrib(const WQE_SCORE_TERM *t, double val) {
    return t->weight * val;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Score profile for cross-class differentiation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Differential scoring: how strongly does profile A win over profile B?
 * Returns positive if A > B, negative if B > A.
 *
 * Computed as (A.normalized - B.normalized) / max(A, B).
 */
double      WqeScoreDiff(const WQE_SCORE_RESULT *a,
                          const WQE_SCORE_RESULT *b);

/*
 * Compute a "margin" — how clearly the top class wins.
 * Returns 0 if only one class, positive otherwise.
 * Larger = more confident.
 */
double      WqeScoreMargin(const WQE_SCORE_RESULT *results,
                            uint32_t count);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Bulk operations
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Rebuild all internal caches after many profile edits.
 * Call once after batch of WqeScoreSetTermWeight etc.
 */
VOID        WqeScoreRebuild(void);

/*
 * Snapshot all profiles for rollback.
 * Caller must free with WqeScoreSnapshotFree.
 */
typedef struct WQE_SCORE_SNAPSHOT_S WQE_SCORE_SNAPSHOT;

WQE_STATUS  WqeScoreSnapshotTake(WQE_SCORE_SNAPSHOT **out);
WQE_STATUS  WqeScoreSnapshotRestore(const WQE_SCORE_SNAPSHOT *snap);
VOID        WqeScoreSnapshotFree(WQE_SCORE_SNAPSHOT *snap);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_score.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_SCORE_H */