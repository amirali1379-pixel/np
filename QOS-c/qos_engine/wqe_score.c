/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_score.c
 *
 *  QoS Engine — Weighted scoring engine implementation.
 *
 *  STANDALONE: وابسته به wqe_score.h, wqe_features.h, wqe_util.h,
 *              wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeScoreInit: از WqeCoreInit
 *      - WqeScoreTopK: از classifier
 *      - WqeScoreLoadProfiles: از config loader
 *      - WqeScoreSetTermWeight: از adaptive tuning
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_score.h"
#include "wqe_features.h"
#include "wqe_config.h"   /* WQE_CLASS_DEF, WqeConfigClassDefaults */
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>
#include <stdio.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct SCORE_STATE_S {
    CRITICAL_SECTION  lock;
    volatile LONG     initialized;

    /* Profile storage indexed by class */
    WQE_SCORE_PROFILE profiles[WQE_MAX_CLASSES];
    uint32_t          profile_present[WQE_MAX_CLASSES];   /* 1 if registered */

    /* Stats */
    volatile LONG64   evals;
    volatile LONG64   full_evals;
    volatile LONG64   all_evals;
    volatile LONG64   topk_evals;
    volatile LONG64   explains;
    volatile LONG64   nan_terms;
    volatile LONG64   missing_features;
    volatile LONG64   threshold_passes;
    volatile LONG64   threshold_fails;
    volatile LONG64   profile_loads;
    volatile LONG64   profile_saves;
} SCORE_STATE;

static SCORE_STATE g_score = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Math primitives
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeMathLinear(double x, double lo, double hi) {
    if (x != x) return 0.0;
    if (hi <= lo) return 0.0;
    if (x <= lo) return 0.0;
    if (x >= hi) return 1.0;
    return (x - lo) / (hi - lo);
}

double WqeMathStep(double x, double threshold) {
    if (x != x) return 0.0;
    return (x >= threshold) ? 1.0 : 0.0;
}

double WqeMathSigmoid(double x, double center, double sigma) {
    if (x != x) return 0.0;
    if (sigma <= 0.0) sigma = 1.0;
    /* k = 5 / sigma gives a reasonable steepness */
    double k = WQE_SIGMOID_DEFAULT_K / sigma;
    double v = 1.0 / (1.0 + exp(-k * (x - center)));
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

double WqeMathGaussian(double x, double center, double sigma) {
    if (x != x) return 0.0;
    if (sigma <= 0.0) sigma = 1e-9;
    double d = (x - center) / sigma;
    double v = exp(-0.5 * d * d);
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

double WqeMathBinary(double x, double threshold) {
    if (x != x) return 0.0;
    return (x >= threshold) ? 1.0 : 0.0;
}

double WqeMathRange(double x, double lo, double hi, double falloff) {
    if (x != x) return 0.0;
    if (hi < lo) { double t = lo; lo = hi; hi = t; }
    if (falloff <= 0.0) falloff = WQE_RANGE_DEFAULT_FALLOFF;
    double width = hi - lo;
    if (width <= 0.0) return (x == lo) ? 1.0 : 0.0;

    if (x >= lo && x <= hi) return 1.0;

    double falloff_w = width * falloff;
    if (falloff_w <= 0.0) falloff_w = 1e-9;

    if (x < lo) {
        double d = (lo - x) / falloff_w;
        if (d >= 1.0) return 0.0;
        return 1.0 - d;
    } else {
        double d = (x - hi) / falloff_w;
        if (d >= 1.0) return 0.0;
        return 1.0 - d;
    }
}

double WqeMathExpDecay(double x, double center, double tau) {
    if (x != x) return 0.0;
    if (tau <= 0.0) tau = 1.0;
    double d = fabs(x - center) / tau;
    double v = exp(-d);
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

double WqeMathLog(double x, double lo, double hi) {
    if (x != x) return 0.0;
    if (x <= 0.0) x = 1e-9;
    if (lo <= 0.0) lo = 1e-9;
    if (hi <= lo) hi = lo * 10.0;

    double lx = log10(x);
    double llo = log10(lo);
    double lhi = log10(hi);

    if (lhi <= llo) return 0.0;
    if (lx <= llo) return 0.0;
    if (lx >= lhi) return 1.0;
    return (lx - llo) / (lhi - llo);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Term evaluation
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeScoreEvalTerm(const WQE_SCORE_TERM *term, double feature_value) {
    double v;

    if (!term) return 0.0;
    if (term->flags & WQE_TERMF_DISABLED) return 0.0;

    /* NaN handling */
    if (feature_value != feature_value) {
        InterlockedIncrement64(&g_score.nan_terms);
        if (term->flags & WQE_TERMF_NAN_IS_ZERO) return 0.0;
        return 0.0;
    }

    switch (term->kind) {
    case WQE_TERM_LINEAR:
        v = WqeMathLinear(feature_value, term->lo, term->hi);
        break;
    case WQE_TERM_STEP:
        v = WqeMathStep(feature_value, term->threshold);
        break;
    case WQE_TERM_SIGMOID:
        v = WqeMathSigmoid(feature_value, term->center, term->sigma);
        break;
    case WQE_TERM_GAUSSIAN:
        v = WqeMathGaussian(feature_value, term->center, term->sigma);
        break;
    case WQE_TERM_BINARY:
        v = WqeMathBinary(feature_value, term->threshold);
        break;
    case WQE_TERM_RANGE:
        v = WqeMathRange(feature_value, term->lo, term->hi, term->falloff);
        break;
    case WQE_TERM_EXP_DECAY:
        v = WqeMathExpDecay(feature_value, term->center, term->tau);
        break;
    case WQE_TERM_LOG:
        v = WqeMathLog(feature_value, term->lo, term->hi);
        break;
    case WQE_TERM_CUSTOM:
        v = term->fn ? term->fn(feature_value, term->user_data) : 0.0;
        break;
    default:
        v = 0.0;
        break;
    }

    if (term->flags & WQE_TERMF_NEGATIVE) v = 1.0 - v;

    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeScoreInit(void) {
    if (InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        return WQE_OK;
    }

    memset(&g_score, 0, sizeof(g_score));
    InitializeCriticalSection(&g_score.lock);

    InterlockedExchange(&g_score.initialized, 1);

    /* Register all builtin profiles */
    WqeScoreResetDefaults();

    WqeLog(WQE_LOG_INFO, "Score engine initialized");
    return WQE_OK;
}

VOID WqeScoreShutdown(void) {
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) return;

    DeleteCriticalSection(&g_score.lock);
    InterlockedExchange(&g_score.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Score engine shutdown");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Profile management
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeScoreRegisterProfile(const WQE_SCORE_PROFILE *prof,
                                     int overwrite)
{
    if (!prof) return WQE_ERR_PARAM;
    if (prof->cls >= WQE_CLASS_MAX) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        WqeScoreInit();
    }

    EnterCriticalSection(&g_score.lock);

    uint32_t cls = (uint32_t)prof->cls;
    if (g_score.profile_present[cls] && !overwrite) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_EXISTS;
    }

    g_score.profiles[cls] = *prof;
    g_score.profiles[cls].version++;
    g_score.profile_present[cls] = 1;

    LeaveCriticalSection(&g_score.lock);

    InterlockedIncrement64(&g_score.profile_loads);
    return WQE_OK;
}

WQE_STATUS WqeScoreUnregisterProfile(WQE_CLASS cls) {
    if ((uint32_t)cls >= WQE_CLASS_MAX) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        return WQE_ERR_NOT_READY;
    }

    EnterCriticalSection(&g_score.lock);
    g_score.profile_present[(uint32_t)cls] = 0;
    memset(&g_score.profiles[(uint32_t)cls], 0,
            sizeof(WQE_SCORE_PROFILE));
    LeaveCriticalSection(&g_score.lock);
    return WQE_OK;
}

const WQE_SCORE_PROFILE *WqeScoreGetProfile(WQE_CLASS cls) {
    if ((uint32_t)cls >= WQE_CLASS_MAX) return NULL;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        WqeScoreInit();
    }
    if (!g_score.profile_present[(uint32_t)cls]) return NULL;
    return &g_score.profiles[(uint32_t)cls];
}

WQE_SCORE_PROFILE *WqeScoreBeginEdit(WQE_CLASS cls) {
    if ((uint32_t)cls >= WQE_CLASS_MAX) return NULL;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        WqeScoreInit();
    }
    if (!g_score.profile_present[(uint32_t)cls]) return NULL;

    /* Return a heap copy for safe editing */
    WQE_SCORE_PROFILE *copy = (WQE_SCORE_PROFILE *)WqeAlloc(
                                sizeof(WQE_SCORE_PROFILE));
    if (!copy) return NULL;

    EnterCriticalSection(&g_score.lock);
    memcpy(copy, &g_score.profiles[(uint32_t)cls],
            sizeof(WQE_SCORE_PROFILE));
    LeaveCriticalSection(&g_score.lock);

    return copy;
}

WQE_STATUS WqeScoreCommitEdit(WQE_SCORE_PROFILE *edited) {
    if (!edited) return WQE_ERR_PARAM;
    WQE_STATUS s = WqeScoreRegisterProfile(edited, 1);
    WqeFree(edited);
    return s;
}

uint32_t WqeScoreListProfiles(WQE_SCORE_PROFILE **out, uint32_t max) {
    uint32_t n = 0;
    if (!out || max == 0) return 0;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        WqeScoreInit();
    }

    EnterCriticalSection(&g_score.lock);
    for (uint32_t i = 0; i < WQE_CLASS_MAX && n < max; i++) {
        if (!g_score.profile_present[i]) continue;
        out[n++] = &g_score.profiles[i];
    }
    LeaveCriticalSection(&g_score.lock);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Term constructors
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_SCORE_TERM term_new(uint32_t feat_idx, WQE_TERM_KIND kind,
                                 double weight)
{
    WQE_SCORE_TERM t;
    memset(&t, 0, sizeof(t));
    t.feat_idx = feat_idx;
    t.kind = kind;
    t.weight = weight;
    t.term_id = 0;
    t.lo = 0.0;
    t.hi = 1.0;
    t.center = 0.0;
    t.sigma = 1.0;
    t.threshold = 0.0;
    t.falloff = WQE_RANGE_DEFAULT_FALLOFF;
    t.tau = 1.0;
    t.fn = NULL;
    t.user_data = NULL;
    return t;
}

WQE_SCORE_TERM WqeTermLinear(uint32_t feat_idx, double lo, double hi,
                               double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_LINEAR, weight);
    t.lo = lo;
    t.hi = hi;
    return t;
}

WQE_SCORE_TERM WqeTermStep(uint32_t feat_idx, double threshold,
                             double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_STEP, weight);
    t.threshold = threshold;
    return t;
}

WQE_SCORE_TERM WqeTermSigmoid(uint32_t feat_idx, double center,
                                double sigma, double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_SIGMOID, weight);
    t.center = center;
    t.sigma = sigma;
    return t;
}

WQE_SCORE_TERM WqeTermGaussian(uint32_t feat_idx, double center,
                                 double sigma, double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_GAUSSIAN, weight);
    t.center = center;
    t.sigma = sigma;
    return t;
}

WQE_SCORE_TERM WqeTermBinary(uint32_t feat_idx, double threshold,
                               double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_BINARY, weight);
    t.threshold = threshold;
    return t;
}

WQE_SCORE_TERM WqeTermRange(uint32_t feat_idx, double lo, double hi,
                              double falloff, double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_RANGE, weight);
    t.lo = lo;
    t.hi = hi;
    t.falloff = (falloff > 0.0) ? falloff : WQE_RANGE_DEFAULT_FALLOFF;
    return t;
}

WQE_SCORE_TERM WqeTermExpDecay(uint32_t feat_idx, double center,
                                 double tau, double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_EXP_DECAY, weight);
    t.center = center;
    t.tau = tau;
    return t;
}

WQE_SCORE_TERM WqeTermLog(uint32_t feat_idx, double lo, double hi,
                            double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_LOG, weight);
    t.lo = lo;
    t.hi = hi;
    return t;
}

WQE_SCORE_TERM WqeTermCustom(uint32_t feat_idx, WQE_TERM_FN fn,
                               void *user, double weight)
{
    WQE_SCORE_TERM t = term_new(feat_idx, WQE_TERM_CUSTOM, weight);
    t.fn = fn;
    t.user_data = user;
    return t;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Evaluation
 * ═══════════════════════════════════════════════════════════════════════ */

static void profile_init_aggregation(WQE_SCORE_PROFILE *p) {
    /* defaults if not set */
    if (p->aggregation != 0 && p->aggregation != 1) {
        p->aggregation = 0;   /* mean */
    }
    if (p->exponent <= 0.0) p->exponent = 1.0;
    if (p->scale == 0.0 && p->score_max == 0.0) {
        p->scale = 1.0;
    }
}

static void eval_result_init(WQE_SCORE_RESULT *r,
                               const WQE_SCORE_PROFILE *p)
{
    memset(r, 0, sizeof(*r));
    r->profile_version = p ? p->version : 0;
}

/* Update top-N contributors in result */
static void update_top_contribs(WQE_SCORE_RESULT *r,
                                  uint32_t term_idx,
                                  double val,
                                  double contrib)
{
    /* simple insertion into top-4 */
    uint32_t n = r->top_count;
    if (n < 4) {
        r->top_term_idx[n] = term_idx;
        r->top_term_val[n] = val;
        r->top_term_contrib[n] = contrib;
        r->top_count = n + 1;
        /* sort desc by contrib */
        for (int i = (int)r->top_count - 1; i > 0; i--) {
            if (fabs(r->top_term_contrib[i]) >
                fabs(r->top_term_contrib[i - 1])) {
                uint32_t ti = r->top_term_idx[i];
                double tv = r->top_term_val[i];
                double tc = r->top_term_contrib[i];
                r->top_term_idx[i] = r->top_term_idx[i - 1];
                r->top_term_val[i] = r->top_term_val[i - 1];
                r->top_term_contrib[i] = r->top_term_contrib[i - 1];
                r->top_term_idx[i - 1] = ti;
                r->top_term_val[i - 1] = tv;
                r->top_term_contrib[i - 1] = tc;
            } else break;
        }
    } else {
        /* check if this contribution beats the smallest */
        uint32_t smallest = 3;
        if (fabs(contrib) <= fabs(r->top_term_contrib[smallest])) return;
        r->top_term_idx[smallest] = term_idx;
        r->top_term_val[smallest] = val;
        r->top_term_contrib[smallest] = contrib;
        /* re-sort */
        for (int i = 3; i > 0; i--) {
            if (fabs(r->top_term_contrib[i]) >
                fabs(r->top_term_contrib[i - 1])) {
                uint32_t ti = r->top_term_idx[i];
                double tv = r->top_term_val[i];
                double tc = r->top_term_contrib[i];
                r->top_term_idx[i] = r->top_term_idx[i - 1];
                r->top_term_val[i] = r->top_term_val[i - 1];
                r->top_term_contrib[i] = r->top_term_contrib[i - 1];
                r->top_term_idx[i - 1] = ti;
                r->top_term_val[i - 1] = tv;
                r->top_term_contrib[i - 1] = tc;
            } else break;
        }
    }
}

double WqeScoreEvaluate(const WQE_SCORE_PROFILE *prof,
                          const WQE_FEATURE_VEC *vec,
                          WQE_SCORE_RESULT *out)
{
    double raw_sum = 0.0;
    double weight_sum = 0.0;
    uint32_t hits = 0, misses = 0, na = 0, nans = 0;
    WQE_SCORE_RESULT local;
    WQE_TIME_US t0;

    if (!prof || !vec) return 0.0;

    InterlockedIncrement64(&g_score.evals);

    t0 = WqeTimerNowUs();

    if (out) {
        eval_result_init(&local, prof);
    }

    profile_init_aggregation((WQE_SCORE_PROFILE *)prof);

    for (uint32_t i = 0; i < prof->term_count &&
                        i < WQE_SCORE_MAX_TERMS; i++) {
        const WQE_SCORE_TERM *t = &prof->terms[i];

        if (wqe_term_is_noop(t)) {
            na++;
            if (t->flags & WQE_TERMF_REQUIRED) {
                /* required but disabled → score 0 */
                na++;
            }
            continue;
        }

        if (t->feat_idx >= WQE_FEATURE_VEC_SIZE) {
            na++;
            continue;
        }

        if (!WqeFeatValid(vec, t->feat_idx)) {
            if (t->flags & WQE_TERMF_SKIP_IF_MISSING) {
                na++;
                continue;
            }
            if (t->flags & WQE_TERMF_MISSING_IS_ONE) {
                hits++;
                raw_sum += t->weight * 1.0;
                weight_sum += fabs(t->weight);
                continue;
            }
            InterlockedIncrement64(&g_score.missing_features);
            misses++;
            continue;
        }

        double fv = vec->v[t->feat_idx];
        double tv = WqeScoreEvalTerm(t, fv);

        if (tv != tv) {
            nans++;
            continue;
        }

        double contrib = t->weight * tv;
        raw_sum += contrib;
        weight_sum += fabs(t->weight);

        if (tv > 0.0) hits++;
        else misses++;

        /* The per-term counters (eval_count / hit_count / miss_count) and
         * last_value are runtime stats intentionally mutated during
         * evaluation. Cast away const on just these fields to keep the
         * profile pointer const-clean for the read path. */
        {
            WQE_SCORE_TERM *mt = (WQE_SCORE_TERM *)t;
            InterlockedIncrement64(&mt->eval_count);
            if (tv > 0.0) InterlockedIncrement64(&mt->hit_count);
            else          InterlockedIncrement64(&mt->miss_count);
            mt->last_value = tv;
        }

        if (out) {
            update_top_contribs(&local, i, tv, contrib);
        }
    }

    /* aggregate */
    double aggregated;
    if (weight_sum > WQE_SCORE_EPSILON) {
        aggregated = (prof->aggregation == 1)
                   ? raw_sum
                   : raw_sum / weight_sum;
    } else {
        aggregated = prof->fallback_score;
    }

    /* apply exponent */
    if (prof->exponent != 1.0) {
        double sign = aggregated < 0.0 ? -1.0 : 1.0;
        aggregated = sign * pow(fabs(aggregated), prof->exponent);
    }

    /* apply scale + bias */
    double normalized = aggregated * prof->scale + prof->bias;

    /* map to [score_min, score_max] */
    double smin = prof->score_min;
    double smax = prof->score_max > smin ? prof->score_max : smin + 1.0;
    double mapped = normalized;

    /* if raw is in [0,1] range typically, map to score range */
    if (weight_sum > WQE_SCORE_EPSILON && prof->aggregation == 0) {
        /* weighted mean is 0..1 → map */
        mapped = smin + normalized * (smax - smin);
    }

    /* clamp */
    if (mapped < smin) mapped = smin;
    if (mapped > smax) mapped = smax;

    /* threshold check */
    int passed = (mapped >= prof->threshold) ? 1 : 0;
    if (passed) InterlockedIncrement64(&g_score.threshold_passes);
    else        InterlockedIncrement64(&g_score.threshold_fails);

    /* confidence */
    double conf = 0.0;
    if (smax > smin) {
        double frac = (mapped - smin) / (smax - smin);
        if (prof->confidence_slope > 0.0) {
            conf = 1.0 / (1.0 + exp(-prof->confidence_slope *
                                     (frac - 0.5)));
        } else {
            conf = frac;
        }
    }
    if (conf < 0.0) conf = 0.0;
    if (conf > 1.0) conf = 1.0;

    if (out) {
        local.raw = raw_sum;
        local.normalized = mapped;
        local.confidence = conf;
        local.hits = hits;
        local.misses = misses;
        local.na = na;
        local.nan_count = nans;
        local.passed_threshold = passed;
        local.eval_time_us = (uint32_t)(WqeTimerNowUs() - t0);
        *out = local;

        InterlockedIncrement64(&g_score.full_evals);
    }

    InterlockedIncrement64(&g_score.evals);

    (void)prof;
    return mapped;
}

uint32_t WqeScoreEvaluateAll(const WQE_FEATURE_VEC *vec,
                               WQE_SCORE_RESULT *results,
                               uint32_t max_results)
{
    uint32_t n = 0;
    if (!vec || !results || max_results == 0) return 0;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        WqeScoreInit();
    }

    InterlockedIncrement64(&g_score.all_evals);

    EnterCriticalSection(&g_score.lock);

    for (uint32_t i = 0; i < WQE_CLASS_MAX && n < max_results; i++) {
        if (!g_score.profile_present[i]) continue;

        WQE_SCORE_RESULT r;
        WqeScoreEvaluate(&g_score.profiles[i], vec, &r);
        r.profile_version = g_score.profiles[i].version;
        r.top_term_idx[0] = r.top_term_idx[0];  /* keep */
        results[n] = r;
        /* Also store class in results[n] via encoded field (we use
           top_term_idx[?] not ideal; caller can index by class) */
        n++;
    }

    LeaveCriticalSection(&g_score.lock);
    return n;
}

/* ─── Top-K ─── */

typedef struct TOPK_ENTRY_S {
    WQE_CLASS        cls;
    WQE_SCORE_RESULT res;
} TOPK_ENTRY;

static int topk_cmp_desc(const void *a, const void *b) {
    const TOPK_ENTRY *ea = (const TOPK_ENTRY *)a;
    const TOPK_ENTRY *eb = (const TOPK_ENTRY *)b;
    if (ea->res.normalized < eb->res.normalized) return 1;
    if (ea->res.normalized > eb->res.normalized) return -1;
    return 0;
}

uint32_t WqeScoreTopK(const WQE_FEATURE_VEC *vec,
                       uint32_t top_k,
                       WQE_CLASS *out_cls,
                       WQE_SCORE_RESULT *out_res)
{
    TOPK_ENTRY entries[WQE_MAX_CLASSES];
    uint32_t n = 0;

    if (!vec || !out_cls || !out_res) return 0;
    if (top_k == 0) return 0;
    if (top_k > WQE_MAX_CLASSES) top_k = WQE_MAX_CLASSES;

    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        WqeScoreInit();
    }

    InterlockedIncrement64(&g_score.topk_evals);

    EnterCriticalSection(&g_score.lock);

    for (uint32_t i = 0; i < WQE_CLASS_MAX; i++) {
        if (!g_score.profile_present[i]) continue;

        WQE_SCORE_RESULT r;
        WqeScoreEvaluate(&g_score.profiles[i], vec, &r);
        r.profile_version = g_score.profiles[i].version;
        entries[n].cls = (WQE_CLASS)i;
        entries[n].res = r;
        n++;
    }

    LeaveCriticalSection(&g_score.lock);

    if (n == 0) return 0;

    qsort(entries, n, sizeof(TOPK_ENTRY), topk_cmp_desc);

    uint32_t k = (n < top_k) ? n : top_k;
    for (uint32_t i = 0; i < k; i++) {
        out_cls[i] = entries[i].cls;
        out_res[i] = entries[i].res;
    }
    return k;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Weight tuning
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeScoreSetTermWeight(WQE_CLASS cls, uint32_t term_idx,
                                   double new_weight)
{
    if ((uint32_t)cls >= WQE_CLASS_MAX) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_score.initialized, 0, 0)) {
        return WQE_ERR_NOT_READY;
    }

    EnterCriticalSection(&g_score.lock);
    if (!g_score.profile_present[(uint32_t)cls]) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_NOTFOUND;
    }
    WQE_SCORE_PROFILE *p = &g_score.profiles[(uint32_t)cls];
    if (term_idx >= p->term_count) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_PARAM;
    }
    p->terms[term_idx].weight = new_weight;
    p->version++;
    LeaveCriticalSection(&g_score.lock);
    return WQE_OK;
}

WQE_STATUS WqeScoreAdjustTermWeight(WQE_CLASS cls, uint32_t term_idx,
                                      double delta)
{
    if ((uint32_t)cls >= WQE_CLASS_MAX) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_score.lock);
    if (!g_score.profile_present[(uint32_t)cls]) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_NOTFOUND;
    }
    WQE_SCORE_PROFILE *p = &g_score.profiles[(uint32_t)cls];
    if (term_idx >= p->term_count) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_PARAM;
    }
    p->terms[term_idx].weight += delta;
    p->version++;
    LeaveCriticalSection(&g_score.lock);
    return WQE_OK;
}

WQE_STATUS WqeScoreSetThreshold(WQE_CLASS cls, double new_threshold) {
    if ((uint32_t)cls >= WQE_CLASS_MAX) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_score.lock);
    if (!g_score.profile_present[(uint32_t)cls]) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_NOTFOUND;
    }
    g_score.profiles[(uint32_t)cls].threshold = new_threshold;
    g_score.profiles[(uint32_t)cls].version++;
    LeaveCriticalSection(&g_score.lock);
    return WQE_OK;
}

WQE_STATUS WqeScoreScaleWeights(WQE_CLASS cls, double factor) {
    if ((uint32_t)cls >= WQE_CLASS_MAX) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_score.lock);
    if (!g_score.profile_present[(uint32_t)cls]) {
        LeaveCriticalSection(&g_score.lock);
        return WQE_ERR_NOTFOUND;
    }
    WQE_SCORE_PROFILE *p = &g_score.profiles[(uint32_t)cls];
    for (uint32_t i = 0; i < p->term_count; i++) {
        p->terms[i].weight *= factor;
    }
    p->version++;
    LeaveCriticalSection(&g_score.lock);
    return WQE_OK;
}

VOID WqeScoreClampWeights(WQE_CLASS cls, double lo, double hi) {
    if ((uint32_t)cls >= WQE_CLASS_MAX) return;
    EnterCriticalSection(&g_score.lock);
    if (!g_score.profile_present[(uint32_t)cls]) {
        LeaveCriticalSection(&g_score.lock);
        return;
    }
    WQE_SCORE_PROFILE *p = &g_score.profiles[(uint32_t)cls];
    for (uint32_t i = 0; i < p->term_count; i++) {
        if (p->terms[i].weight < lo) p->terms[i].weight = lo;
        if (p->terms[i].weight > hi) p->terms[i].weight = hi;
    }
    p->version++;
    LeaveCriticalSection(&g_score.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Cross-class differentiation
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeScoreDiff(const WQE_SCORE_RESULT *a,
                     const WQE_SCORE_RESULT *b)
{
    if (!a || !b) return 0.0;
    double m = (a->normalized > b->normalized)
             ? a->normalized : b->normalized;
    if (m < WQE_SCORE_EPSILON) return 0.0;
    return (a->normalized - b->normalized) / m;
}

double WqeScoreMargin(const WQE_SCORE_RESULT *results, uint32_t count) {
    if (!results || count < 2) return 0.0;

    double top1 = -1e300, top2 = -1e300;
    for (uint32_t i = 0; i < count; i++) {
        double v = results[i].normalized;
        if (v > top1) { top2 = top1; top1 = v; }
        else if (v > top2) { top2 = v; }
    }
    if (top2 < -1e299) return 0.0;
    return top1 - top2;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Built-in profiles
 * ═══════════════════════════════════════════════════════════════════════ */

static void profile_clear_terms(WQE_SCORE_PROFILE *p) {
    p->term_count = 0;
    memset(p->terms, 0, sizeof(p->terms));
}

static void profile_add_term(WQE_SCORE_PROFILE *p,
                              WQE_SCORE_TERM t)
{
    if (p->term_count >= WQE_SCORE_MAX_TERMS) return;
    p->terms[p->term_count++] = t;
}

static void profile_setup_common(WQE_SCORE_PROFILE *p,
                                   WQE_CLASS cls, const char *name)
{
    memset(p, 0, sizeof(*p));
    p->cls = cls;
    WqeStrCopy(p->name, sizeof(p->name), name);
    p->version = 1;
    p->aggregation = 0;   /* weighted mean */
    p->bias = 0.0;
    p->scale = 1.0;
    p->exponent = 1.0;
    p->score_min = 0.0;
    p->score_max = 100.0;
    p->threshold = 30.0;
    p->min_confidence = 0.5;
    p->confidence_slope = WQE_SIGMOID_DEFAULT_K;
    p->fallback_score = 0.0;
    p->term_count = 0;
}

WQE_STATUS WqeScoreBuiltinGame(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_GAME, "game");
    out->threshold = 35.0;
    out->description[0] = 0;

    /* ═══════════════════════════════════════════════════════════════
     * PATCH: Rust-friendly ranges.
     *
     * قبلاً:
     *   PKTSIZE_MEAN 40-250  → Rust snapshot تا 1500 → 0
     *   ULDL_RATIO  0.3-3.0  → Rust دانلود-سنگین (0.05) → 0
     *   SYMMETRY    0.5-1.0  → Rust asym (0.1) → 0
     * سه term حیاتی صفر می‌شدن و score به 46-61 می‌رسید (نزدیک threshold 35).
     *
     * حالا:
     *   PKTSIZE_MEAN 40-1200 (Rust/CS2/Valorant همه)
     *   ULDL_RATIO  0.02-10  (asym تا symmetric)
     *   SYMMETRY    0.05-1.0 (هر نوع)
     * ═══════════════════════════════════════════════════════════════ */
    profile_add_term(out, WqeTermRange(
        WQE_F_PPS, 8, 250, 0.3, 3.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 40, 1200, 0.3, 2.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_ULDL_RATIO, 0.02, 10.0, 0.4, 2.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_SYMMETRY, 0.05, 1.0, 0.3, 2.0));

    /* Tick rate — همان ۵ گاوسی قبلی (بازه‌ها درست بودن) */
    profile_add_term(out, WqeTermGaussian(WQE_F_TICK_RATE, 20,   8, 3.5));
    profile_add_term(out, WqeTermGaussian(WQE_F_TICK_RATE, 30,   8, 2.0));
    profile_add_term(out, WqeTermGaussian(WQE_F_TICK_RATE, 60,  12, 2.5));
    profile_add_term(out, WqeTermGaussian(WQE_F_TICK_RATE, 64,  10, 1.5));
    profile_add_term(out, WqeTermGaussian(WQE_F_TICK_RATE, 128, 20, 1.5));

    profile_add_term(out, WqeTermLinear(
        WQE_F_PERIODICITY, 0.15, 0.85, 3.0));
    profile_add_term(out, WqeTermLinear(
        WQE_F_BIMODALITY, 0.1, 0.7, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_RTT, 0, 150, 0.4, 1.5));

    profile_add_term(out, WqeTermBinary(
        WQE_F_SNI_CATEGORY, 1.0, 3.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinVoip(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_VOIP, "voip");
    out->threshold = 30.0;

    profile_add_term(out, WqeTermRange(
        WQE_F_PPS, 20, 120, 0.3, 3.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 60, 300, 0.3, 2.0));
    profile_add_term(out, WqeTermLinear(
        WQE_F_SYMMETRY, 0.6, 1.0, 3.0));
    profile_add_term(out, WqeTermLinear(
        WQE_F_PERIODICITY, 0.4, 0.9, 2.5));
    profile_add_term(out, WqeTermLinear(
        WQE_F_RATE_STABILITY, 0.5, 1.0, 2.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_INTERVAL_MEAN, 10, 40, 0.3, 2.0));
    profile_add_term(out, WqeTermBinary(
        WQE_F_SNI_CATEGORY, 4.0, 2.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinStream(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_STREAM, "stream");
    out->threshold = 30.0;

    profile_add_term(out, WqeTermLog(
        WQE_F_BPS, 100000, 50000000, 3.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_ULDL_RATIO, 0.0, 0.2, 0.3, 2.5));
    profile_add_term(out, WqeTermLinear(
        WQE_F_RATE_STABILITY, 0.5, 1.0, 2.0));
    profile_add_term(out, WqeTermLinear(
        WQE_F_FLOW_DURATION, 30, 3600, 2.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 800, 1500, 0.3, 2.0));
    profile_add_term(out, WqeTermBinary(
        WQE_F_SNI_CATEGORY, 2.0, 3.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinUpdate(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_UPDATE, "update");
    out->threshold = 30.0;

    profile_add_term(out, WqeTermLog(
        WQE_F_BPS, 200000, 200000000, 3.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_ULDL_RATIO, 0.0, 0.15, 0.3, 2.0));
    profile_add_term(out, WqeTermLinear(
        WQE_F_PEAK_AVG, 1.5, 5.0, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_FLOW_COUNT_HOST, 2, 32, 0.3, 2.0));
    profile_add_term(out, WqeTermBinary(
        WQE_F_SNI_CATEGORY, 3.0, 4.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinBrowsing(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_BROWSING, "browsing");
    out->threshold = 25.0;

    profile_add_term(out, WqeTermRange(
        WQE_F_BPS, 10000, 5000000, 0.4, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 200, 1200, 0.3, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_FLOW_DURATION, 1, 300, 0.3, 1.0));
    profile_add_term(out, WqeTermBinary(
        WQE_F_SNI_CATEGORY, 5.0, 2.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinBulk(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_BULK, "bulk");
    out->threshold = 25.0;

    profile_add_term(out, WqeTermLog(
        WQE_F_BPS, 500000, 1000000000, 2.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_PPS, 0, 500, 0.4, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 800, 1500, 0.2, 2.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinDns(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_DNS, "dns");
    out->threshold = 50.0;

    profile_add_term(out, WqeTermBinary(
        WQE_F_DSTPORT, 53.0, 4.0));
    profile_add_term(out, WqeTermBinary(
        WQE_F_DNS_QNAME, 1.0, 5.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 30, 500, 0.3, 1.5));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinInteractive(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_INTERACTIVE, "interactive");
    out->threshold = 25.0;

    profile_add_term(out, WqeTermRange(
        WQE_F_PPS, 5, 200, 0.3, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_RTT, 5, 100, 0.3, 1.5));
    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 40, 600, 0.3, 1.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinScavenger(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_SCAVENGER, "scavenger");
    out->threshold = 20.0;

    profile_add_term(out, WqeTermLinear(
        WQE_F_BPS, 1000, 10000000, 1.5));
    profile_add_term(out, WqeTermLinear(
        WQE_F_FLOW_COUNT_HOST, 5, 100, 1.5));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinControl(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_CONTROL, "control");
    out->threshold = 40.0;

    profile_add_term(out, WqeTermRange(
        WQE_F_PKTSIZE_MEAN, 40, 80, 0.3, 2.0));
    profile_add_term(out, WqeTermRange(
        WQE_F_PPS, 1, 50, 0.4, 1.5));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinBackground(WQE_SCORE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_setup_common(out, WQE_CLASS_BACKGROUND, "background");
    out->threshold = 20.0;

    profile_add_term(out, WqeTermLinear(
        WQE_F_BPS, 1000, 5000000, 1.0));

    return WQE_OK;
}

WQE_STATUS WqeScoreBuiltinProfile(WQE_CLASS cls, WQE_SCORE_PROFILE *out) {
    switch (cls) {
    case WQE_CLASS_GAME:        return WqeScoreBuiltinGame(out);
    case WQE_CLASS_VOIP:        return WqeScoreBuiltinVoip(out);
    case WQE_CLASS_STREAM:      return WqeScoreBuiltinStream(out);
    case WQE_CLASS_UPDATE:      return WqeScoreBuiltinUpdate(out);
    case WQE_CLASS_BROWSING:    return WqeScoreBuiltinBrowsing(out);
    case WQE_CLASS_BULK:        return WqeScoreBuiltinBulk(out);
    case WQE_CLASS_DNS:         return WqeScoreBuiltinDns(out);
    case WQE_CLASS_INTERACTIVE: return WqeScoreBuiltinInteractive(out);
    case WQE_CLASS_SCAVENGER:   return WqeScoreBuiltinScavenger(out);
    case WQE_CLASS_CONTROL:     return WqeScoreBuiltinControl(out);
    case WQE_CLASS_BACKGROUND:  return WqeScoreBuiltinBackground(out);
    default:
        profile_setup_common(out, cls, "unknown");
        return WQE_OK;
    }
}

WQE_STATUS WqeScoreResetDefaults(void) {
    for (uint32_t i = 0; i < WQE_CLASS_MAX; i++) {
        WQE_SCORE_PROFILE p;
        WqeScoreBuiltinProfile((WQE_CLASS)i, &p);
        WqeScoreRegisterProfile(&p, 1);
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — INI load/save
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_TERM_KIND parse_term_kind(const char *s) {
    if (!s || !s[0]) return WQE_TERM_LINEAR;
    if (WqeStrCaseCmp(s, "linear") == 0)    return WQE_TERM_LINEAR;
    if (WqeStrCaseCmp(s, "step") == 0)      return WQE_TERM_STEP;
    if (WqeStrCaseCmp(s, "sigmoid") == 0)   return WQE_TERM_SIGMOID;
    if (WqeStrCaseCmp(s, "gaussian") == 0)  return WQE_TERM_GAUSSIAN;
    if (WqeStrCaseCmp(s, "binary") == 0)    return WQE_TERM_BINARY;
    if (WqeStrCaseCmp(s, "range") == 0)     return WQE_TERM_RANGE;
    if (WqeStrCaseCmp(s, "exp_decay") == 0) return WQE_TERM_EXP_DECAY;
    if (WqeStrCaseCmp(s, "expdecay") == 0)  return WQE_TERM_EXP_DECAY;
    if (WqeStrCaseCmp(s, "log") == 0)       return WQE_TERM_LOG;
    if (WqeStrCaseCmp(s, "custom") == 0)    return WQE_TERM_CUSTOM;
    return WQE_TERM_LINEAR;
}

static const char *term_kind_name(WQE_TERM_KIND k) {
    switch (k) {
    case WQE_TERM_LINEAR:    return "linear";
    case WQE_TERM_STEP:      return "step";
    case WQE_TERM_SIGMOID:   return "sigmoid";
    case WQE_TERM_GAUSSIAN:  return "gaussian";
    case WQE_TERM_BINARY:    return "binary";
    case WQE_TERM_RANGE:     return "range";
    case WQE_TERM_EXP_DECAY: return "exp_decay";
    case WQE_TERM_LOG:       return "log";
    case WQE_TERM_CUSTOM:    return "custom";
    default:                 return "linear";
    }
}

static int class_from_name(const char *name) {
    for (uint32_t i = 0; i < WQE_CLASS_MAX; i++) {
        WQE_CLASS_DEF c;
        WqeConfigClassDefaults(&c, (WQE_CLASS)i);
        /* WqeConfigClassDefaults sets names */
        if (WqeStrCaseCmp(name, c.name) == 0) return (int)i;
    }
    return -1;
}

/* We need WqeConfigClassDefaults from wqe_config.c. To avoid a hard
   dependency (circular), we redefine the essential name mapping here. */

WQE_STATUS WqeScoreLoadProfileSection(const char *ini_path,
                                        const char *section,
                                        WQE_SCORE_PROFILE *out)
{
    if (!ini_path || !section || !out) return WQE_ERR_PARAM;
    if (GetFileAttributesA(ini_path) == INVALID_FILE_ATTRIBUTES) {
        return WQE_ERR_NOTFOUND;
    }

    /* Determine class from section name */
    int cls = class_from_name(section);
    if (cls < 0) return WQE_ERR_NOTFOUND;

    memset(out, 0, sizeof(*out));
    out->cls = (WQE_CLASS)cls;
    WqeStrCopy(out->name, sizeof(out->name), section);
    out->version = 1;
    out->score_min = 0.0;
    out->score_max = 100.0;
    out->fallback_score = 0.0;

    char buf[256];

    /* aggregation */
    GetPrivateProfileStringA(section, "aggregation", "mean",
                              buf, sizeof(buf), ini_path);
    WqeStrTrim(buf);
    out->aggregation = (WqeStrCaseCmp(buf, "sum") == 0) ? 1 : 0;

    GetPrivateProfileStringA(section, "scale", "1.0",
                              buf, sizeof(buf), ini_path);
    out->scale = strtod(buf, NULL);
    if (out->scale == 0.0) out->scale = 1.0;

    GetPrivateProfileStringA(section, "bias", "0.0",
                              buf, sizeof(buf), ini_path);
    out->bias = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "exponent", "1.0",
                              buf, sizeof(buf), ini_path);
    out->exponent = strtod(buf, NULL);
    if (out->exponent <= 0.0) out->exponent = 1.0;

    GetPrivateProfileStringA(section, "threshold", "30.0",
                              buf, sizeof(buf), ini_path);
    out->threshold = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "min_confidence", "0.5",
                              buf, sizeof(buf), ini_path);
    out->min_confidence = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "confidence_slope", "5.0",
                              buf, sizeof(buf), ini_path);
    out->confidence_slope = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "score_min", "0.0",
                              buf, sizeof(buf), ini_path);
    out->score_min = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "score_max", "100.0",
                              buf, sizeof(buf), ini_path);
    out->score_max = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "fallback", "0.0",
                              buf, sizeof(buf), ini_path);
    out->fallback_score = strtod(buf, NULL);

    GetPrivateProfileStringA(section, "description", "",
                              buf, sizeof(buf), ini_path);
    if (buf[0]) WqeStrCopy(out->description,
                            sizeof(out->description), buf);

    /* term count */
    UINT n = GetPrivateProfileIntA(section, "term_count", 0, ini_path);
    if (n > WQE_SCORE_MAX_TERMS) n = WQE_SCORE_MAX_TERMS;
    out->term_count = 0;

    for (UINT i = 0; i < n; i++) {
        char key[64];
        char feat_name[64];
        WQE_SCORE_TERM term;
        memset(&term, 0, sizeof(term));

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_feature", i);
        feat_name[0] = 0;
        GetPrivateProfileStringA(section, key, "", feat_name,
                                  sizeof(feat_name), ini_path);
        WqeStrTrim(feat_name);
        if (!feat_name[0]) continue;

        int fidx = WqeFeatByName(feat_name);
        if (fidx < 0) {
            WqeLog(WQE_LOG_WARN,
                    "Unknown feature '%s' in section %s",
                    feat_name, section);
            continue;
        }
        term.feat_idx = (uint32_t)fidx;

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_kind", i);
        GetPrivateProfileStringA(section, key, "linear",
                                  buf, sizeof(buf), ini_path);
        term.kind = parse_term_kind(buf);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_weight", i);
        GetPrivateProfileStringA(section, key, "1.0",
                                  buf, sizeof(buf), ini_path);
        term.weight = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_lo", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.lo = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_hi", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.hi = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_center", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.center = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_sigma", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.sigma = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_threshold", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.threshold = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_falloff", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.falloff = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_tau", i);
        GetPrivateProfileStringA(section, key, "",
                                  buf, sizeof(buf), ini_path);
        if (buf[0]) term.tau = strtod(buf, NULL);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_flags", i);
        UINT fl = GetPrivateProfileIntA(section, key, 0, ini_path);
        term.flags = (uint32_t)fl;

        out->terms[out->term_count++] = term;
    }

    return WQE_OK;
}

WQE_STATUS WqeScoreLoadProfiles(const char *ini_path) {
    if (!ini_path) return WQE_ERR_PARAM;
    if (GetFileAttributesA(ini_path) == INVALID_FILE_ATTRIBUTES) {
        return WQE_ERR_NOTFOUND;
    }

    /* Try each known class section */
    static const char *cls_names[] = {
        "game", "voip", "stream", "update", "browsing",
        "bulk", "dns", "interactive", "scavenger", "control",
        "background", "mail", "p2p", "malware", "custom", NULL
    };

    uint32_t loaded = 0;
    for (uint32_t i = 0; cls_names[i]; i++) {
        WQE_SCORE_PROFILE p;
        if (WqeScoreLoadProfileSection(ini_path, cls_names[i], &p)
            == WQE_OK && p.term_count > 0) {
            WqeScoreRegisterProfile(&p, 1);
            loaded++;
        }
    }

    WqeLog(WQE_LOG_INFO, "Loaded %u score profiles from %s",
            loaded, ini_path);
    return WQE_OK;
}

WQE_STATUS WqeScoreSaveProfile(const char *ini_path,
                                 const WQE_SCORE_PROFILE *prof)
{
    if (!ini_path || !prof) return WQE_ERR_PARAM;

    char buf[64];
    char section[64];
    WqeStrCopy(section, sizeof(section), prof->name);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%u", prof->term_count);
    WritePrivateProfileStringA(section, "term_count", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s",
                 prof->aggregation == 1 ? "sum" : "mean");
    WritePrivateProfileStringA(section, "aggregation", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", prof->scale);
    WritePrivateProfileStringA(section, "scale", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", prof->bias);
    WritePrivateProfileStringA(section, "bias", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", prof->exponent);
    WritePrivateProfileStringA(section, "exponent", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", prof->threshold);
    WritePrivateProfileStringA(section, "threshold", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f",
                 prof->min_confidence);
    WritePrivateProfileStringA(section, "min_confidence", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f",
                 prof->confidence_slope);
    WritePrivateProfileStringA(section, "confidence_slope", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", prof->score_min);
    WritePrivateProfileStringA(section, "score_min", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", prof->score_max);
    WritePrivateProfileStringA(section, "score_max", buf, ini_path);

    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f",
                 prof->fallback_score);
    WritePrivateProfileStringA(section, "fallback", buf, ini_path);

    if (prof->description[0]) {
        WritePrivateProfileStringA(section, "description",
                                     prof->description, ini_path);
    }

    for (uint32_t i = 0; i < prof->term_count; i++) {
        const WQE_SCORE_TERM *t = &prof->terms[i];
        char key[64];
        const char *fname = WqeFeatName(t->feat_idx);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_feature", i);
        WritePrivateProfileStringA(section, key, fname, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_kind", i);
        WritePrivateProfileStringA(section, key,
                                     term_kind_name(t->kind), ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_weight", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->weight);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_lo", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->lo);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_hi", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->hi);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_center", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->center);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_sigma", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->sigma);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE,
                     "term_%u_threshold", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->threshold);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_falloff", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->falloff);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_tau", i);
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6f", t->tau);
        WritePrivateProfileStringA(section, key, buf, ini_path);

        if (t->flags) {
            _snprintf_s(key, sizeof(key), _TRUNCATE, "term_%u_flags", i);
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%u", t->flags);
            WritePrivateProfileStringA(section, key, buf, ini_path);
        }
    }

    InterlockedIncrement64(&g_score.profile_saves);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Debug / serialization
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeScoreDumpProfile(const WQE_SCORE_PROFILE *prof,
                           WQE_LOG_LEVEL level,
                           const char *prefix)
{
    if (!prof) return;
    const char *p = prefix ? prefix : "";

    WqeLog(level, "%sProfile: %s (cls=%u, ver=%u)",
            p, prof->name, prof->cls, prof->version);
    WqeLog(level, "%s  terms=%u agg=%s scale=%.3f bias=%.3f exp=%.3f",
            p, prof->term_count,
            prof->aggregation == 1 ? "sum" : "mean",
            prof->scale, prof->bias, prof->exponent);
    WqeLog(level, "%s  score=[%.2f..%.2f] threshold=%.2f",
            p, prof->score_min, prof->score_max, prof->threshold);
    WqeLog(level, "%s  min_conf=%.2f slope=%.2f fallback=%.2f",
            p, prof->min_confidence, prof->confidence_slope,
            prof->fallback_score);

    for (uint32_t i = 0; i < prof->term_count; i++) {
        const WQE_SCORE_TERM *t = &prof->terms[i];
        WqeLog(level,
                "%s    [%2u] %-20s kind=%-10s w=%+.3f "
                "lo=%.3f hi=%.3f c=%.3f s=%.3f th=%.3f f=%.3f",
                p, i, WqeFeatName(t->feat_idx),
                term_kind_name(t->kind),
                t->weight, t->lo, t->hi, t->center, t->sigma,
                t->threshold, t->falloff);
    }
}

VOID WqeScoreDumpResult(const WQE_SCORE_RESULT *res,
                         const WQE_SCORE_PROFILE *prof,
                         WQE_LOG_LEVEL level)
{
    if (!res) return;
    WqeLog(level, "Score result:");
    WqeLog(level, "  raw=%.4f norm=%.4f conf=%.4f",
            res->raw, res->normalized, res->confidence);
    WqeLog(level, "  hits=%u misses=%u na=%u nan=%u",
            res->hits, res->misses, res->na, res->nan_count);
    WqeLog(level, "  passed=%d eval_us=%u",
            res->passed_threshold, res->eval_time_us);

    if (res->top_count > 0) {
        WqeLog(level, "  top contributors:");
        for (uint32_t i = 0; i < res->top_count; i++) {
            uint32_t ti = res->top_term_idx[i];
            const char *fname = "?";
            if (prof && ti < prof->term_count) {
                fname = WqeFeatName(prof->terms[ti].feat_idx);
            }
            WqeLog(level, "    [%u] %-20s val=%.3f contrib=%.3f",
                    ti, fname, res->top_term_val[i],
                    res->top_term_contrib[i]);
        }
    }
}

WQE_STATUS WqeScoreProfileToJson(const WQE_SCORE_PROFILE *prof,
                                   char *buf, uint32_t buf_sz)
{
    if (!prof || !buf || buf_sz < 128) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "{\"name\":\"%s\",\"cls\":%u,\"version\":%u,"
        "\"aggregation\":\"%s\","
        "\"scale\":%.4f,\"bias\":%.4f,\"exponent\":%.4f,"
        "\"score_min\":%.4f,\"score_max\":%.4f,"
        "\"threshold\":%.4f,\"min_confidence\":%.4f,"
        "\"confidence_slope\":%.4f,\"fallback\":%.4f,"
        "\"term_count\":%u,\"terms\":[",
        prof->name, prof->cls, prof->version,
        prof->aggregation == 1 ? "sum" : "mean",
        prof->scale, prof->bias, prof->exponent,
        prof->score_min, prof->score_max,
        prof->threshold, prof->min_confidence,
        prof->confidence_slope, prof->fallback_score,
        prof->term_count);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    for (uint32_t i = 0; i < prof->term_count; i++) {
        const WQE_SCORE_TERM *t = &prof->terms[i];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "%s{\"feat\":\"%s\",\"kind\":\"%s\","
            "\"weight\":%.4f,\"lo\":%.4f,\"hi\":%.4f,"
            "\"center\":%.4f,\"sigma\":%.4f,\"threshold\":%.4f,"
            "\"falloff\":%.4f,\"tau\":%.4f,\"flags\":%u}",
            i == 0 ? "" : ",",
            WqeFeatName(t->feat_idx),
            term_kind_name(t->kind),
            t->weight, t->lo, t->hi, t->center, t->sigma,
            t->threshold, t->falloff, t->tau, t->flags);
        if (n < 0) return WQE_ERR_OVERFLOW;
        pos += (uint32_t)n;
        if (pos + 64 >= buf_sz) break;
    }

    _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "]}");
    return WQE_OK;
}

WQE_STATUS WqeScoreResultToJson(const WQE_SCORE_RESULT *res,
                                  char *buf, uint32_t buf_sz)
{
    if (!res || !buf || buf_sz < 128) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"raw\":%.4f,\"normalized\":%.4f,\"confidence\":%.4f,"
        "\"hits\":%u,\"misses\":%u,\"na\":%u,\"nan\":%u,"
        "\"passed\":%d,\"eval_us\":%u,"
        "\"profile_version\":%u,"
        "\"top_count\":%u}",
        res->raw, res->normalized, res->confidence,
        res->hits, res->misses, res->na, res->nan_count,
        res->passed_threshold, res->eval_time_us,
        res->profile_version, res->top_count);
    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeScoreExplain(const WQE_SCORE_PROFILE *prof,
                             const WQE_FEATURE_VEC *vec,
                             char *buf, uint32_t buf_sz)
{
    if (!prof || !vec || !buf) return WQE_ERR_PARAM;

    WQE_SCORE_RESULT res;
    WqeScoreEvaluate(prof, vec, &res);
    InterlockedIncrement64(&g_score.explains);

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Profile: %s (cls=%u)\nScore: %.2f (threshold %.2f, %s)\n"
        "Confidence: %.3f\n\nTop contributing terms:\n",
        prof->name, prof->cls,
        res.normalized, prof->threshold,
        res.passed_threshold ? "PASSED" : "FAILED",
        res.confidence);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    for (uint32_t i = 0; i < res.top_count; i++) {
        uint32_t ti = res.top_term_idx[i];
        if (ti >= prof->term_count) continue;
        const WQE_SCORE_TERM *t = &prof->terms[ti];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "  [%2u] %-20s weight=%+.3f value=%.3f contrib=%+.3f\n",
            ti, WqeFeatName(t->feat_idx),
            t->weight, res.top_term_val[i], res.top_term_contrib[i]);
        if (n < 0) break;
        pos += (uint32_t)n;
    }

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\nMissing features: %u\n", res.misses);
    if (n > 0) pos += (uint32_t)n;

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeScoreGetStats(WQE_SCORE_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->evals = (uint64_t)WQE_ATOMIC_GET64(&g_score.evals);
    out->full_evals = (uint64_t)WQE_ATOMIC_GET64(&g_score.full_evals);
    out->all_evals = (uint64_t)WQE_ATOMIC_GET64(&g_score.all_evals);
    out->topk_evals = (uint64_t)WQE_ATOMIC_GET64(&g_score.topk_evals);
    out->explains = (uint64_t)WQE_ATOMIC_GET64(&g_score.explains);
    out->nan_terms = (uint64_t)WQE_ATOMIC_GET64(&g_score.nan_terms);
    out->missing_features = (uint64_t)WQE_ATOMIC_GET64(
                              &g_score.missing_features);
    out->threshold_passes = (uint64_t)WQE_ATOMIC_GET64(
                              &g_score.threshold_passes);
    out->threshold_fails = (uint64_t)WQE_ATOMIC_GET64(
                             &g_score.threshold_fails);
    out->profile_loads = (uint64_t)WQE_ATOMIC_GET64(&g_score.profile_loads);
    out->profile_saves = (uint64_t)WQE_ATOMIC_GET64(&g_score.profile_saves);
}

VOID WqeScoreResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_score.evals, 0);
    WQE_ATOMIC_SET64(&g_score.full_evals, 0);
    WQE_ATOMIC_SET64(&g_score.all_evals, 0);
    WQE_ATOMIC_SET64(&g_score.topk_evals, 0);
    WQE_ATOMIC_SET64(&g_score.explains, 0);
    WQE_ATOMIC_SET64(&g_score.nan_terms, 0);
    WQE_ATOMIC_SET64(&g_score.missing_features, 0);
    WQE_ATOMIC_SET64(&g_score.threshold_passes, 0);
    WQE_ATOMIC_SET64(&g_score.threshold_fails, 0);
}

uint32_t WqeScoreGetTermStats(WQE_CLASS cls, WQE_TERM_STATS *out,
                                uint32_t max)
{
    if (!out || max == 0) return 0;
    if ((uint32_t)cls >= WQE_CLASS_MAX) return 0;

    EnterCriticalSection(&g_score.lock);
    if (!g_score.profile_present[(uint32_t)cls]) {
        LeaveCriticalSection(&g_score.lock);
        return 0;
    }
    WQE_SCORE_PROFILE *p = &g_score.profiles[(uint32_t)cls];

    uint32_t n = 0;
    for (uint32_t i = 0; i < p->term_count && n < max; i++) {
        WQE_SCORE_TERM *t = &p->terms[i];
        out[n].term_id = t->term_id;
        WqeStrCopy(out[n].name, sizeof(out[n].name), t->name);
        out[n].feat_idx = t->feat_idx;
        out[n].hits = (uint64_t)WQE_ATOMIC_GET64(&t->hit_count);
        out[n].misses = (uint64_t)WQE_ATOMIC_GET64(&t->miss_count);
        out[n].evals = (uint64_t)WQE_ATOMIC_GET64(&t->eval_count);
        out[n].nans = (uint64_t)WQE_ATOMIC_GET64(&t->nan_count);
        out[n].last_value = t->last_value;
        n++;
    }
    LeaveCriticalSection(&g_score.lock);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Validation
 * ═══════════════════════════════════════════════════════════════════════ */

static void score_diag_add(WQE_SCORE_DIAG *d, const char *fmt, ...) {
    va_list ap;
    if (!d || d->msg_count >= 32) return;
    va_start(ap, fmt);
    _vsnprintf_s(d->messages[d->msg_count], 160, _TRUNCATE, fmt, ap);
    va_end(ap);
    d->msg_count++;
}

WQE_STATUS WqeScoreValidate(const WQE_SCORE_PROFILE *prof,
                              WQE_SCORE_DIAG *diag)
{
    if (!prof) return WQE_ERR_PARAM;

    if (diag) memset(diag, 0, sizeof(*diag));

    if (prof->term_count == 0) {
        if (diag) { diag->warnings++;
            score_diag_add(diag, "profile '%s' has no terms",
                           prof->name); }
    }
    if (prof->term_count > WQE_SCORE_MAX_TERMS) {
        if (diag) { diag->errors++;
            score_diag_add(diag, "profile '%s' has too many terms (%u > %u)",
                           prof->name, prof->term_count,
                           WQE_SCORE_MAX_TERMS); }
    }
    if (prof->score_max <= prof->score_min) {
        if (diag) { diag->errors++;
            score_diag_add(diag, "profile '%s': score_max <= score_min",
                           prof->name); }
    }
    if (prof->threshold < prof->score_min ||
        prof->threshold > prof->score_max) {
        if (diag) { diag->warnings++;
            score_diag_add(diag, "profile '%s': threshold out of range",
                           prof->name); }
    }
    if (prof->min_confidence < 0.0 || prof->min_confidence > 1.0) {
        if (diag) { diag->errors++;
            score_diag_add(diag, "profile '%s': min_confidence out of [0,1]",
                           prof->name); }
    }

    for (uint32_t i = 0; i < prof->term_count; i++) {
        const WQE_SCORE_TERM *t = &prof->terms[i];

        if (t->feat_idx >= WQE_FEATURE_VEC_SIZE) {
            if (diag) { diag->errors++;
                score_diag_add(diag, "term %u: feat_idx %u out of range",
                                i, t->feat_idx); }
        }

        if (wqe_term_is_noop(t)) {
            if (diag) { diag->warnings++;
                score_diag_add(diag, "term %u: no-op (zero weight/disabled)",
                                i); }
        }

        if (t->kind == WQE_TERM_LINEAR || t->kind == WQE_TERM_LOG) {
            if (t->hi <= t->lo) {
                if (diag) { diag->errors++;
                    score_diag_add(diag, "term %u: hi <= lo for %s",
                                    i, term_kind_name(t->kind)); }
            }
        }
        if (t->kind == WQE_TERM_GAUSSIAN || t->kind == WQE_TERM_SIGMOID) {
            if (t->sigma <= 0.0) {
                if (diag) { diag->errors++;
                    score_diag_add(diag, "term %u: sigma <= 0", i); }
            }
        }
        if (t->kind == WQE_TERM_CUSTOM && !t->fn) {
            if (diag) { diag->errors++;
                score_diag_add(diag, "term %u: custom fn is NULL", i); }
        }
    }

    return (diag && diag->errors > 0) ? WQE_ERR_CONFIG : WQE_OK;
}

VOID WqeScoreDiagPrint(const WQE_SCORE_DIAG *diag) {
    if (!diag) return;
    WqeLog(WQE_LOG_INFO, "Score validation: errors=%u warnings=%u",
            diag->errors, diag->warnings);
    for (uint32_t i = 0; i < diag->msg_count; i++) {
        WqeLog(WQE_LOG_INFO, "  %s", diag->messages[i]);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Rebuild / snapshot
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeScoreRebuild(void) {
    /* Nothing to cache — profiles are stored directly. */
    EnterCriticalSection(&g_score.lock);
    for (uint32_t i = 0; i < WQE_CLASS_MAX; i++) {
        if (!g_score.profile_present[i]) continue;
        g_score.profiles[i].version++;
    }
    LeaveCriticalSection(&g_score.lock);
}

struct WQE_SCORE_SNAPSHOT_S {
    WQE_SCORE_PROFILE profiles[WQE_MAX_CLASSES];
    uint32_t          profile_present[WQE_MAX_CLASSES];
};

WQE_STATUS WqeScoreSnapshotTake(WQE_SCORE_SNAPSHOT **out) {
    if (!out) return WQE_ERR_PARAM;
    WQE_SCORE_SNAPSHOT *snap = (WQE_SCORE_SNAPSHOT *)WqeAlloc(
                                 sizeof(WQE_SCORE_SNAPSHOT));
    if (!snap) return WQE_ERR_NOMEM;

    EnterCriticalSection(&g_score.lock);
    memcpy(snap->profiles, g_score.profiles,
            sizeof(g_score.profiles));
    memcpy(snap->profile_present, g_score.profile_present,
            sizeof(g_score.profile_present));
    LeaveCriticalSection(&g_score.lock);

    *out = snap;
    return WQE_OK;
}

WQE_STATUS WqeScoreSnapshotRestore(const WQE_SCORE_SNAPSHOT *snap) {
    if (!snap) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_score.lock);
    memcpy(g_score.profiles, snap->profiles,
            sizeof(g_score.profiles));
    memcpy(g_score.profile_present, snap->profile_present,
            sizeof(g_score.profile_present));
    LeaveCriticalSection(&g_score.lock);
    return WQE_OK;
}

VOID WqeScoreSnapshotFree(WQE_SCORE_SNAPSHOT *snap) {
    if (snap) WqeFree(snap);
}