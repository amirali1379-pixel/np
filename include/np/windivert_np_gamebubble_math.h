#ifndef __WINDIVERT_NP_GAMEBUBBLE_MATH_H
#define __WINDIVERT_NP_GAMEBUBBLE_MATH_H

/* Replay-only tunables are declared by the replay translation unit. Production
 * builds retain literal constants and have no mutable tuning state. */
#ifdef WDNP_GB_L3_REPLAY_TUNING
#define WDNP_GB_L3_TUNE_PRIOR_GAP replay_tune_prior_gap
#define WDNP_GB_L3_TUNE_EXPERT_CAP replay_tune_expert_cap
#define WDNP_GB_L3_TUNE_MIN_SAMPLES replay_tune_min_samples
#define WDNP_GB_L3_TUNE_MIN_SAMPLES_R2 replay_tune_min_samples_r2
#define WDNP_GB_L3_TUNE_PROMOTION_LIMIT replay_tune_promotion_limit
#define WDNP_GB_L3_TUNE_PAIRED_Z replay_tune_paired_z
#else
#define WDNP_GB_L3_TUNE_PRIOR_GAP 4.0
#define WDNP_GB_L3_TUNE_EXPERT_CAP 0.70
#define WDNP_GB_L3_TUNE_MIN_SAMPLES 32u
#define WDNP_GB_L3_TUNE_MIN_SAMPLES_R2 8u
#define WDNP_GB_L3_TUNE_PROMOTION_LIMIT 0.90
#define WDNP_GB_L3_TUNE_PAIRED_Z 1.0
#endif


#include <stdint.h>
#include <math.h>

/* L3-only modular-cadence expert. It learns a repeated positive step and
 * the corresponding negative wrap step from online first differences. Large
 * regime-boundary jumps are ignored; the predictor is enabled only when both
 * modes are stable, so ordinary noisy traffic falls back to the other experts. */
typedef struct _WDNP_GB_L3_CYCLE_STATE {
    double last_value;
    double minimum_value;
    double positive_mean;
    double negative_mean;
    double positive_m2;
    double negative_m2;
    uint32_t observations;
    uint32_t positive_samples;
    uint32_t negative_samples;
    uint32_t zero_streak;
    uint32_t intervals_since_gap;
    uint32_t gap_samples;
    uint32_t gap_period_samples;
    double gap_interval_mean,gap_interval_m2;
    double gap_period_mean,gap_period_m2;
} WDNP_GB_L3_CYCLE_STATE;

static __inline void WdnpGameBubbleL3CycleBreak(WDNP_GB_L3_CYCLE_STATE *s)
{
    /* An idle gap destroys phase continuity, not the learned cadence law. */
    if (s) { s->last_value=0.0; s->minimum_value=0.0; s->zero_streak=0u; }
}

static __inline void WdnpGameBubbleL3CycleReset(WDNP_GB_L3_CYCLE_STATE *s)
{
    if (s) {
        s->last_value=0.0; s->minimum_value=0.0;
        s->positive_mean=0.0; s->negative_mean=0.0;
        s->positive_m2=0.0; s->negative_m2=0.0;
        s->observations=0u; s->positive_samples=0u; s->negative_samples=0u;
        s->zero_streak=0u; s->intervals_since_gap=0u;
        s->gap_samples=0u; s->gap_period_samples=0u;
        s->gap_interval_mean=0.0; s->gap_interval_m2=0.0;
        s->gap_period_mean=0.0; s->gap_period_m2=0.0;
    }
}

static __inline void WdnpGameBubbleL3CycleObserveGap(
    WDNP_GB_L3_CYCLE_STATE *s, double gap_interval_us)
{
    if(!s || !isfinite(gap_interval_us) || gap_interval_us<=0.0)return;
    if(s->gap_samples==0u) {
        s->gap_interval_mean=gap_interval_us;
    } else {
        double next=s->gap_interval_mean+
            (gap_interval_us-s->gap_interval_mean)/(double)(s->gap_samples+1u);
        s->gap_interval_m2+=(gap_interval_us-s->gap_interval_mean)*
                            (gap_interval_us-next);
        s->gap_interval_mean=next;
        {
            double period=(double)s->intervals_since_gap+1.0;
            if(s->gap_period_samples==0u)s->gap_period_mean=period;
            else {
                double pnext=s->gap_period_mean+
                    (period-s->gap_period_mean)/(double)(s->gap_period_samples+1u);
                s->gap_period_m2+=(period-s->gap_period_mean)*(period-pnext);
                s->gap_period_mean=pnext;
            }
            if(s->gap_period_samples<0xFFFFFFFFu)s->gap_period_samples++;
        }
    }
    if(s->gap_samples<0xFFFFFFFFu)s->gap_samples++;
    s->intervals_since_gap=0u;
    WdnpGameBubbleL3CycleBreak(s);
}

static __inline double WdnpGameBubbleL3CycleGapPredict(
    const WDNP_GB_L3_CYCLE_STATE *s, uint32_t min_us, uint32_t max_us)
{
    double period_tol,gap_tol,period_sd2,gap_sd2;
    double next_period;
    if(!s || s->gap_samples<3u || s->gap_period_samples<2u ||
       s->gap_period_mean<2.0 || s->gap_interval_mean<(double)min_us ||
       s->gap_interval_mean>(double)max_us)
        return 0.0;
    period_tol=s->gap_period_mean*0.02;
    if(period_tol<1.0)period_tol=1.0;
    gap_tol=s->gap_interval_mean*0.02;
    if(gap_tol<1000.0)gap_tol=1000.0;
    period_sd2=s->gap_period_samples>1u?
        s->gap_period_m2/(double)(s->gap_period_samples-1u):0.0;
    gap_sd2=s->gap_samples>1u?
        s->gap_interval_m2/(double)(s->gap_samples-1u):0.0;
    if(!isfinite(period_sd2) || !isfinite(gap_sd2) ||
       period_sd2>period_tol*period_tol || gap_sd2>gap_tol*gap_tol)
        return 0.0;
    next_period=(double)s->intervals_since_gap+1.0;
    /* The recurrence is useful only inside its learned due window. Once
     * the expected packet count has passed, stop forecasting a stale gap. */
    if(next_period<s->gap_period_mean-period_tol ||
       next_period>s->gap_period_mean+period_tol)
        return 0.0;
    return s->gap_interval_mean;
}

static __inline void WdnpGameBubbleL3CycleObserve(
    WDNP_GB_L3_CYCLE_STATE *s, double actual,
    uint32_t min_us, uint32_t max_us)
{
    double delta, limit, mean, *m2;
    uint32_t *n;
    if (!s || !isfinite(actual) || actual < (double)min_us ||
        actual > (double)max_us || actual <= 0.0) return;
    if(s->intervals_since_gap<0xFFFFFFFFu)s->intervals_since_gap++;
    if (s->last_value > 0.0) {
        delta=actual-s->last_value;
        if (delta==0.0) {
            if(s->zero_streak<0xFFFFFFFFu)s->zero_streak++;
            s->last_value=actual;
            if(s->minimum_value<=0.0 || actual<s->minimum_value)s->minimum_value=actual;
            if(s->observations<0xFFFFFFFFu)s->observations++;
            return;
        }
        s->zero_streak=0u;
        limit=s->positive_mean>0.0?s->positive_mean*WDNP_GB_L3_TUNE_PRIOR_GAP:actual*0.25;
        if (limit<1000.0) limit=1000.0;
        if (delta>0.0 && delta<=limit) {
            n=&s->positive_samples; mean=s->positive_mean; m2=&s->positive_m2;
        } else if (delta<0.0 && -delta<=limit &&
                   s->positive_samples>=1u) {
            n=&s->negative_samples; mean=s->negative_mean; m2=&s->negative_m2;
        } else {
            /* Preserve the learned step law but invalidate phase continuity. */
            WdnpGameBubbleL3CycleBreak(s);
            if(s->minimum_value<=0.0 || actual<s->minimum_value)s->minimum_value=actual;
            if(s->observations<0xFFFFFFFFu)s->observations++;
            return;
        }
        if (*n<0xFFFFFFFFu) {
            double next_mean=mean+(delta-mean)/(double)(*n+1u);
            *m2+=(delta-mean)*(delta-next_mean);
            if (n==&s->positive_samples) s->positive_mean=next_mean;
            else s->negative_mean=next_mean;
            (*n)++;
        }
    }
    s->last_value=actual;
    if (s->minimum_value<=0.0 || actual<s->minimum_value)
        s->minimum_value=actual;
    if (s->observations<0xFFFFFFFFu)s->observations++;
}

static __inline double WdnpGameBubbleL3CyclePredict(
    const WDNP_GB_L3_CYCLE_STATE *s, uint32_t min_us, uint32_t max_us)
{
    double range, boundary, prediction;
    double positive_tol, negative_tol;
    if (!s || s->zero_streak>0u || s->observations<12u || s->positive_samples<8u ||
        s->negative_samples<2u || s->last_value<=0.0 ||
        s->positive_mean<=0.0 ||
        s->negative_mean>=0.0 || s->minimum_value<=0.0)
        return 0.0;
    positive_tol=s->positive_mean*0.02;
    negative_tol=-s->negative_mean*0.02;
    if (positive_tol<2.0)positive_tol=2.0;
    if (negative_tol<2.0)negative_tol=2.0;
    if (!isfinite(s->positive_m2) || !isfinite(s->negative_m2) ||
        s->positive_m2>(double)(s->positive_samples-1u)*positive_tol*positive_tol ||
        s->negative_m2>(double)(s->negative_samples-1u)*negative_tol*negative_tol)
        return 0.0;
    range=s->positive_mean-s->negative_mean;
    if (!isfinite(range) || range<=s->positive_mean*1.20 ||
        range>(double)max_us-(double)min_us)
        return 0.0;
    boundary=s->minimum_value+range;
    prediction=s->last_value+s->positive_mean;
    if (prediction>=boundary) prediction-=range;
    if (!isfinite(prediction) || prediction<(double)min_us ||
        prediction>(double)max_us)
        return 0.0;
    return prediction;
}


/* A fixed idle threshold must not reset a flow whose own forecast says
 * that the observed packet arrived on time. Treat a gap as idle only when it
 * exceeds the configured grace period AND is later than the previous forecast
 * by more than that same grace period. */
static __inline int WdnpGameBubbleIsIdleGap(
    uint64_t observed_interval_us,
    uint64_t now_us,
    uint64_t predicted_deadline_us,
    uint64_t idle_grace_us)
{
    if (observed_interval_us <= idle_grace_us)
        return 0;
    /* With no prior forecast the flow is still in warm-up. Its observed
     * interval is the only cadence evidence available, so do not reset it. */
    if (predicted_deadline_us == 0u)
        return 0;
    if (now_us <= predicted_deadline_us)
        return 0;
    return (now_us - predicted_deadline_us) > idle_grace_us;
}

/* An idle gap is an observation, not a request to seed the model at its
 * configured maximum interval. Preserve the observed cadence when it is
 * representable; clamp only values outside the model's valid interval range.
 *
 * Kept independent of Win32 so the exact production rule can be unit-tested
 * by the small standalone GameBubble test target. */
static __inline uint64_t WdnpGameBubbleBoundIdleReseedInterval(
    uint64_t observed_interval_us,
    uint32_t min_interval_us,
    uint32_t max_interval_us)
{
    if (min_interval_us == 0u)
        min_interval_us = 1u;
    if (max_interval_us < min_interval_us)
        max_interval_us = min_interval_us;

    if (observed_interval_us < (uint64_t)min_interval_us)
        return (uint64_t)min_interval_us;
    if (observed_interval_us > (uint64_t)max_interval_us)
        return (uint64_t)max_interval_us;
    return observed_interval_us;
}

/* Hybrid Logic 3 combines the reset-based current-model selection with the
 * legacy path's timestamp-rollback continuity. These policy helpers are kept
 * platform-independent so the production gates can be regression-tested. */
static __inline int WdnpGameBubbleIsHybridModelLogic(uint32_t model_logic)
{
    return model_logic == 3u;
}

static __inline int WdnpGameBubbleHybridPreservesTimestampRollback(
    uint32_t model_logic, int timestamp_rollback_continuity)
{
    return WdnpGameBubbleIsHybridModelLogic(model_logic) &&
           timestamp_rollback_continuity;
}

static __inline int WdnpGameBubbleShouldUseAdaptiveModelSelection(
    uint32_t model_logic, int configured)
{
    (void)model_logic;
    return configured != 0;
}

static __inline int WdnpGameBubbleShouldUseDisagreementGuard(
    uint32_t model_logic, int configured)
{
    (void)model_logic;
    return configured != 0;
}



#define WDNP_GB_L3_EXPERT_COUNT 7u

/* Platform-independent production predictor primitives. These are shared by
 * windivert_np_gamebubble.c and the offline replay so the test does not carry
 * a second Holt/Fast implementation. */
#define WDNP_GB_L2_EXPERT_COUNT 19u
#define WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT 20u

static __inline int WdnpGameBubbleMathValid(double x)
{
    return x == x && x <= 1.7976931348623157e308 &&
           x >= -1.7976931348623157e308;
}

/* Variable-count unrestricted mixture used only by Logic 2.  The L3 helper
 * above remains frozen at seven experts and retains its incumbent semantics.
 * composite_index may be UINT32_MAX when every slot is an independent voter. */
static __inline double WdnpGameBubbleL3BlendWithEvidenceMinN(
    const double *candidate, const double *error, const uint32_t *samples,
    const double *regime_error, const uint32_t *regime_samples,
    uint32_t expert_count, uint32_t evidence_minimum, uint32_t composite_index,
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double *next, double fallback, double max_expert_share)
{
    double weights[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT];
    double losses[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT];
    double total=0.0, normalized_total=0.0, weighted=0.0;
    double minimum_loss=1.7976931348623157e308;
    double largest_weight=0.0, other_total=0.0, excess;
    uint32_t i, valid=0u, independent_valid=0u, largest_index=expert_count;
    if (!candidate || !error || !samples || !next ||
        expert_count==0u || expert_count>WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT)
        return fallback;
    if (evidence_minimum==0u) evidence_minimum=1u;
    if (min_us==0u) min_us=1u;
    if (max_us<min_us) max_us=min_us;
    if (composite_index>=expert_count) composite_index=0xFFFFFFFFu;
    for(i=0u;i<expert_count;i++) {
        double e=error[i];
        uint32_t evidence=samples[i];
        next[i]=0.0; weights[i]=0.0;
        losses[i]=1.7976931348623157e308;
        if (!WdnpGameBubbleMathValid(candidate[i]) ||
            candidate[i]<(double)min_us || candidate[i]>(double)max_us)
            continue;
        next[i]=candidate[i];
        if (regime<4u && regime_error && regime_samples &&
            regime_samples[regime*expert_count+i]>=evidence_minimum) {
            uint32_t local_n=regime_samples[regime*expert_count+i];
            double local_e=regime_error[regime*expert_count+i];
            if(samples[i]>=evidence_minimum && WdnpGameBubbleMathValid(e) && e>=0.0 &&
               WdnpGameBubbleMathValid(local_e) && local_e>=0.0) {
                double local_weight=(double)local_n/((double)local_n+8.0);
                e=local_weight*local_e+(1.0-local_weight)*e;
            } else e=local_e;
            if(local_n>evidence)evidence=local_n;
        }
        if(evidence<evidence_minimum || !WdnpGameBubbleMathValid(e) || e<0.0 || e>1.0e300)
            continue;
        losses[i]=e;
        if(e<minimum_loss)minimum_loss=e;
        valid++;
        if(i!=composite_index)independent_valid++;
    }
    if(composite_index<expert_count && independent_valid>=1u &&
       losses[composite_index]<1.0e300) {
        losses[composite_index]=1.7976931348623157e308;
        valid--;
    }
    if(valid==0u || minimum_loss>=1.0e300) return fallback;
    /* One trained expert is still a valid forecast; do not fall back to an
     * incumbent merely because the union has not accumulated two voters. */
    if(valid==1u) {
        for(i=0u;i<expert_count;i++)
            if(losses[i]<1.0e300) return candidate[i];
        return fallback;
    }
    {
        double scale=(double)min_us*0.05+1.0;
        if(!WdnpGameBubbleMathValid(scale)||scale<=0.0)return fallback;
        for(i=0u;i<expert_count;i++) {
            if(losses[i]>=1.0e300)continue;
            {
                double reliability=1.0/(losses[i]+scale);
                weights[i]=reliability*reliability;
            }
            total+=weights[i];
        }
    }
    if(!WdnpGameBubbleMathValid(total)||total<=1.0e-300||total>1.0e300)
        return fallback;
    for(i=0u;i<expert_count;i++) {
        if(weights[i]<=0.0)continue;
        weights[i]/=total;
        if(weights[i]>largest_weight){largest_weight=weights[i];largest_index=i;}
    }
    if(max_expert_share<0.0)max_expert_share=0.0;
    if(max_expert_share>1.0)max_expert_share=1.0;
    if(largest_index<expert_count && largest_weight>max_expert_share) {
        excess=largest_weight-max_expert_share;
        weights[largest_index]=max_expert_share;
        for(i=0u;i<expert_count;i++)
            if(i!=largest_index)other_total+=weights[i];
        if(other_total>1.0e-300)
            for(i=0u;i<expert_count;i++)
                if(i!=largest_index && weights[i]>0.0)
                    weights[i]+=excess*weights[i]/other_total;
    }
    for(i=0u;i<expert_count;i++)normalized_total+=weights[i];
    if(normalized_total<=1.0e-300)return fallback;
    for(i=0u;i<expert_count;i++)
        if(weights[i]>0.0)weighted+=weights[i]*candidate[i];
    if(!WdnpGameBubbleMathValid(weighted)||weighted<=0.0)return fallback;
    weighted/=normalized_total;
    if(weighted<(double)min_us)weighted=(double)min_us;
    if(weighted>(double)max_us)weighted=(double)max_us;
    return weighted;
}

/* Production Logic 2 retains the owner-approved three-observation evidence
 * minimum. The parameterized form exists for controlled ablation tests only. */
static __inline double WdnpGameBubbleL3BlendWithCapN(
    const double *candidate, const double *error, const uint32_t *samples,
    const double *regime_error, const uint32_t *regime_samples,
    uint32_t expert_count, uint32_t composite_index,
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double *next, double fallback, double max_expert_share)
{
    return WdnpGameBubbleL3BlendWithEvidenceMinN(
        candidate,error,samples,regime_error,regime_samples,
        expert_count,3u,composite_index,regime,min_us,max_us,
        next,fallback,max_expert_share);
}






static __inline void WdnpGameBubbleHoltStep(
    double *level, double *trend, double *variance, uint32_t *samples,
    double alpha, double beta, double variance_alpha, uint64_t dt_us)
{
    double sample, previous, forecast, residual, sigma, limit, error;
    if (!level || !trend || !variance || !samples || dt_us == 0u) return;
    if (!WdnpGameBubbleMathValid(alpha) || alpha < 0.0) alpha = 0.0;
    if (alpha > 1.5) alpha = 1.5;
    if (!WdnpGameBubbleMathValid(beta) || beta < 0.0) beta = 0.0;
    if (beta > alpha) beta = alpha;
    if (!WdnpGameBubbleMathValid(variance_alpha) || variance_alpha < 0.0)
        variance_alpha = 0.0;
    if (variance_alpha > 1.5) variance_alpha = 1.5;
    sample = (double)dt_us;
    if (*samples == 0u || !WdnpGameBubbleMathValid(*level) ||
        !WdnpGameBubbleMathValid(*trend) || !WdnpGameBubbleMathValid(*variance) ||
        *level <= 0.0 || *variance < 0.0) {
        *level = sample; *trend = 0.0; *variance = 0.0;
        if (*samples < 0xFFFFFFFFu) (*samples)++;
        return;
    }
    previous = *level;
    forecast = previous + *trend;
    if (!WdnpGameBubbleMathValid(forecast) || forecast <= 0.0)
        forecast = previous;
    residual = sample - forecast;
    if (*samples >= 4u) {
        double residual_sq = residual * residual;
        double limit_sq = *variance * 9.0;
        double floor_sq = previous * previous * 0.0001;
        if (limit_sq < floor_sq) limit_sq = floor_sq;
        if (limit_sq < 10000.0) limit_sq = 10000.0;
        if (WdnpGameBubbleMathValid(residual_sq) && residual_sq > limit_sq) {
            sigma = *variance > 0.0 ? sqrt(*variance) : 0.0;
            if (!WdnpGameBubbleMathValid(sigma) || sigma < 0.0) sigma = 0.0;
            limit = sigma * 3.0;
            if (limit < previous * 0.01) limit = previous * 0.01;
            if (limit < 100.0) limit = 100.0;
            sample = residual > 0.0 ? forecast + limit : forecast - limit;
        }
    }
    *level = alpha * sample + (1.0 - alpha) * forecast;
    if (!WdnpGameBubbleMathValid(*level) || *level <= 0.0) {
        *level = previous; *trend = 0.0; return;
    }
    *trend = beta * (*level - previous) + (1.0 - beta) * (*trend);
    if (!WdnpGameBubbleMathValid(*trend)) *trend = 0.0;
    if (*trend > *level) *trend = *level;
    if (*trend < -*level) *trend = -*level;
    error = sample - *level;
    *variance = variance_alpha * (error * error) +
                (1.0 - variance_alpha) * (*variance);
    if (!WdnpGameBubbleMathValid(*variance) || *variance < 0.0)
        *variance = 0.0;
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

static __inline void WdnpGameBubbleFastStep(
    double *level, uint32_t *samples, double alpha, uint64_t dt_us)
{
    if (!level || !samples || dt_us == 0u) return;
    if (!WdnpGameBubbleMathValid(alpha) || alpha < 0.0) alpha = 0.0;
    if (*samples == 0u || !WdnpGameBubbleMathValid(*level) || *level <= 0.0)
        *level = (double)dt_us;
    else
        *level = alpha * (double)dt_us + (1.0 - alpha) * (*level);
    if (!WdnpGameBubbleMathValid(*level) || *level <= 0.0)
        *level = (double)dt_us;
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

static __inline uint32_t WdnpGameBubbleApplyDisagreementGuard(
    uint32_t confidence, const double values[4], const uint32_t samples[4],
    uint32_t minimum_model_samples, uint32_t minimum_spread_permille,
    uint32_t penalty_scale_permille, uint32_t maximum_penalty_permille)
{
    double minimum=1.7976931348623157e308,maximum=0.0,mean=0.0,spread;
    uint32_t n=0u,i,penalty;
    if(!values||!samples||confidence==0u)return confidence;
    for(i=0u;i<4u;i++) {
        if(samples[i]>=minimum_model_samples &&
           WdnpGameBubbleMathValid(values[i]) && values[i]>0.0) {
            if(values[i]<minimum)minimum=values[i];
            if(values[i]>maximum)maximum=values[i];
            mean+=values[i];n++;
        }
    }
    if(n<2u)return confidence;
    mean/=(double)n;
    if(mean<=0.0||!WdnpGameBubbleMathValid(mean))return confidence;
    spread=(maximum-minimum)/mean*1000.0;
    if(!WdnpGameBubbleMathValid(spread)||spread<(double)minimum_spread_permille)
        return confidence;
    penalty=(uint32_t)(spread*(double)penalty_scale_permille/1000.0);
    if(penalty>maximum_penalty_permille)penalty=maximum_penalty_permille;
    if(penalty>1000u)penalty=1000u;
    return (confidence*(1000u-penalty))/1000u;
}

static __inline uint32_t WdnpGameBubbleApplyCalibrationConfidence(
    uint32_t confidence, double hit_rate_pct, uint32_t samples,
    uint32_t minimum_samples, int wilson_enabled,
    uint32_t wilson_min_samples, uint32_t wilson_z_permille,
    uint32_t ewma_alpha_permille)
{
    if (samples < minimum_samples || !WdnpGameBubbleMathValid(hit_rate_pct) ||
        hit_rate_pct <= 0.0) return 0u;
    if (wilson_enabled && samples >= wilson_min_samples) {
        double p=hit_rate_pct/100.0, alpha=(double)ewma_alpha_permille/1000.0;
        double n=(double)samples,z=(double)wilson_z_permille/1000.0;
        double z2,denom,center,margin,lower;
        if(alpha>0.0 && alpha<=1.0) {
            double neff=(2.0-alpha)/alpha;
            if(neff<n)n=neff;
        }
        if(p<0.0)p=0.0;
        if(p>1.0)p=1.0;
        if(n<1.0)n=1.0;
        z2=z*z;
        denom=1.0+z2/n;
        center=p+z2/(2.0*n);
        margin=z*sqrt((p*(1.0-p)/n)+(z2/(4.0*n*n)));
        lower=(center-margin)/denom;
        if(!WdnpGameBubbleMathValid(lower)||lower<0.0)lower=0.0;
        if(lower>1.0)lower=1.0;
        hit_rate_pct=lower*100.0;
    }
    return hit_rate_pct<(double)confidence?(uint32_t)hit_rate_pct:confidence;
}

static __inline double WdnpGameBubbleWeightedBlend(
    double first, double second, double first_weight, double second_weight)
{
    double total;
    if (!WdnpGameBubbleMathValid(first) || first <= 0.0) return second;
    if (!WdnpGameBubbleMathValid(second) || second <= 0.0) return first;
    if (!WdnpGameBubbleMathValid(first_weight) || first_weight < 0.0)
        first_weight = 0.0;
    if (!WdnpGameBubbleMathValid(second_weight) || second_weight < 0.0)
        second_weight = 0.0;
    total = first_weight + second_weight;
    if (total <= 2.2250738585072014e-308) return first;
    return (first_weight * first + second_weight * second) / total;
}

static __inline double WdnpGameBubbleHoltFastFallback(
    double holt, double fast, double holt_error, double fast_error)
{
    double total=holt_error+fast_error;
    return ((fast_error/total)*holt)+((holt_error/total)*fast);
}

static __inline int WdnpGameBubbleHoltFastWeights(
    double holt_error, double fast_error,
    uint32_t holt_error_samples, uint32_t fast_error_samples,
    double holt_hit_rate, double fast_hit_rate,
    uint32_t holt_cal_samples, uint32_t fast_cal_samples,
    int calibration_enabled, uint32_t calibration_min_samples,
    double *he, double *fe, double *holt_weight,
    double *fast_weight, double *denom)
{
    if(!he||!fe||!holt_weight||!fast_weight||!denom||
       holt_error_samples<2u||fast_error_samples<2u) return 0;
    *he=WdnpGameBubbleMathValid(holt_error)?holt_error:1.0;
    *fe=WdnpGameBubbleMathValid(fast_error)?fast_error:1.0;
    if(*he<1.0)*he=1.0;
    if(*fe<1.0)*fe=1.0;
    *holt_weight=1.0/(*he);
    *fast_weight=1.0/(*fe);
    if(calibration_enabled && holt_cal_samples>=calibration_min_samples &&
       fast_cal_samples>=calibration_min_samples) {
        *holt_weight*=holt_hit_rate/100.0;
        *fast_weight*=fast_hit_rate/100.0;
    }
    *denom=*holt_weight+*fast_weight;
    return 1;
}

static __inline void WdnpGameBubbleCalibrationUpdate(
    double predicted_us, double actual_us, uint32_t tolerance_floor_us,
    uint32_t tolerance_permille, uint32_t alpha_permille,
    double *hit_rate_pct, uint32_t *samples)
{
    double tolerance, relative, hit, alpha;
    if (!hit_rate_pct || !samples || !WdnpGameBubbleMathValid(predicted_us) ||
        !WdnpGameBubbleMathValid(actual_us) || predicted_us <= 0.0 ||
        actual_us <= 0.0) return;
    tolerance = (double)tolerance_floor_us;
    relative = predicted_us * (double)tolerance_permille / 1000.0;
    if (WdnpGameBubbleMathValid(relative) && relative > tolerance)
        tolerance = relative;
    hit = fabs(actual_us - predicted_us) <= tolerance ? 100.0 : 0.0;
    alpha = (double)alpha_permille / 1000.0;
    if (!WdnpGameBubbleMathValid(alpha) || alpha < 0.0) alpha = 0.0;
    if (alpha > 1.5) alpha = 1.5;
    if (*samples == 0u || !WdnpGameBubbleMathValid(*hit_rate_pct))
        *hit_rate_pct = hit;
    else
        *hit_rate_pct = (1.0-alpha)*(*hit_rate_pct)+alpha*hit;
    if (*hit_rate_pct < 0.0) *hit_rate_pct = 0.0;
    if (*hit_rate_pct > 100.0) *hit_rate_pct = 100.0;
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

static __inline uint32_t WdnpGameBubbleConfidence(
    double level_us, double variance_us2, double prediction_error_ewma_us,
    uint32_t prediction_errors, uint32_t minimum_prediction_errors)
{
    double cv, error_ratio, uncertainty, confidence;
    if (!WdnpGameBubbleMathValid(level_us) ||
        !WdnpGameBubbleMathValid(variance_us2) ||
        !WdnpGameBubbleMathValid(prediction_error_ewma_us) ||
        level_us <= 0.0 || variance_us2 < 0.0 ||
        prediction_error_ewma_us < 0.0 ||
        prediction_errors < minimum_prediction_errors)
        return 0u;
    cv = sqrt(variance_us2) / level_us;
    error_ratio = prediction_error_ewma_us / level_us;
    if (!WdnpGameBubbleMathValid(cv) || cv < 0.0) cv = 1.0;
    if (!WdnpGameBubbleMathValid(error_ratio) || error_ratio < 0.0)
        error_ratio = 1.0;
    uncertainty = cv > error_ratio ? cv : error_ratio;
    if (uncertainty >= 1.0) return 0u;
    confidence = (1.0 - uncertainty) * 100.0;
    if (!WdnpGameBubbleMathValid(confidence) || confidence <= 0.0) return 0u;
    if (confidence >= 100.0) return 100u;
    return (uint32_t)confidence;
}

static __inline int WdnpGameBubbleChangePoint(
    double sample_us, double level_us, double variance_us2,
    uint32_t minimum_samples, uint32_t relative_threshold_permille,
    uint32_t sigma_multiplier_permille, uint32_t absolute_threshold_us,
    uint32_t *up_count, uint32_t *down_count)
{
    double threshold,sigma,deviation;
    if(!up_count||!down_count||!WdnpGameBubbleMathValid(sample_us)||
       !WdnpGameBubbleMathValid(level_us)||!WdnpGameBubbleMathValid(variance_us2)||
       sample_us<=0.0||level_us<=0.0||variance_us2<0.0||minimum_samples<3u)
        return 0;
    threshold=level_us*(double)relative_threshold_permille/1000.0;
    sigma=sqrt(variance_us2);
    if(WdnpGameBubbleMathValid(sigma)) {
        double sigma_threshold=sigma*(double)sigma_multiplier_permille/1000.0;
        if(sigma_threshold>threshold)threshold=sigma_threshold;
    }
    if(threshold<(double)absolute_threshold_us)
        threshold=(double)absolute_threshold_us;
    deviation=sample_us-level_us;
    if(deviation>threshold) {
        *down_count=0u;
        if(*up_count<minimum_samples)(*up_count)++;
    } else if(deviation < -threshold) {
        *up_count=0u;
        if(*down_count<minimum_samples)(*down_count)++;
    } else {
        *up_count=0u;*down_count=0u;
    }
    return *up_count>=minimum_samples || *down_count>=minimum_samples;
}

static __inline uint64_t WdnpGameBubblePredictionDeadline(
    uint64_t now_us, double interval_us)
{
    uint64_t max_value=0xFFFFFFFFFFFFFFFFULL, interval;
    if(!WdnpGameBubbleMathValid(interval_us)||interval_us<=0.0)return now_us;
    if(interval_us>=(double)max_value)return max_value;
    interval=(uint64_t)interval_us;
    if(max_value-now_us<interval)return max_value;
    return now_us+interval;
}

static __inline uint8_t WdnpGameBubbleL3ClassifyRegime(
    uint64_t actual_us, uint32_t burst_threshold_us,
    uint32_t burst_count, double deviation_us,
    double transition_threshold_us, double coefficient_variation,
    double noisy_threshold)
{
    if (actual_us < (uint64_t)burst_threshold_us || burst_count > 0u)
        return 1u; /* burst */
    if (deviation_us > transition_threshold_us)
        return 2u; /* transition */
    if (coefficient_variation > noisy_threshold)
        return 3u; /* noisy */
    return 0u;     /* stable cadence */
}

/* Score a pending forecast in the regime captured when it was issued. */
static __inline uint8_t WdnpGameBubbleL3ScoringRegime(uint8_t pending_regime)
{
    return pending_regime < 4u ? pending_regime : 0u;
}

static __inline uint8_t WdnpGameBubbleL3AdvanceRegime(
    uint8_t current, uint8_t candidate, uint32_t *streak)
{
    if (!streak) return current;
    if (candidate == current) *streak = 0u;
    else if (*streak < 2u) (*streak)++;
    if (*streak >= 2u) {
        current = candidate;
        *streak = 0u;
    }
    return current;
}

/* Update a single expert only after its forecast has been observed. */
static __inline void WdnpGameBubbleL3ScoreMissDirection(
    double forecast, double actual, double alpha,
    double *early_miss_rate, double *late_miss_rate,
    uint32_t *samples)
{
    double residual, early_miss, late_miss;
    if (!early_miss_rate || !late_miss_rate || !samples ||
        forecast != forecast || actual != actual ||
        forecast <= 0.0 || actual <= 0.0 ||
        forecast > 1.0e300 || actual > 1.0e300)
        return;
    if (alpha != alpha || alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    residual = actual - forecast;
    early_miss = residual > 0.0 ? 1.0 : 0.0;
    late_miss = residual < 0.0 ? 1.0 : 0.0;
    if (*samples == 0u) {
        *early_miss_rate = early_miss;
        *late_miss_rate = late_miss;
    } else {
        *early_miss_rate = (1.0-alpha)*(*early_miss_rate)+alpha*early_miss;
        *late_miss_rate = (1.0-alpha)*(*late_miss_rate)+alpha*late_miss;
    }
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

static __inline void WdnpGameBubbleL3ScoreRegimeLoss(
    double forecast, double actual, double alpha,
    double *error_ewma, uint32_t *samples)
{
    double residual, absolute_error;
    if (!error_ewma || !samples || forecast != forecast || actual != actual ||
        forecast <= 0.0 || actual <= 0.0 ||
        forecast > 1.0e300 || actual > 1.0e300)
        return;
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    residual = actual - forecast;
    if (residual > 10000000.0) residual = 10000000.0;
    if (residual < -10000000.0) residual = -10000000.0;
    absolute_error = residual < 0.0 ? -residual : residual;
    if (*samples == 0u) *error_ewma = absolute_error;
    else *error_ewma = (1.0-alpha)*(*error_ewma)+alpha*absolute_error;
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

/* Running mean loss for the promotion latch. EWMA is useful for expert
 * adaptation, but it can disagree with replay MAE after regime changes. The
 * latch must compare the same cumulative absolute-error metric as validation. */
static __inline void WdnpGameBubbleL3ScoreMeanLoss(
    double forecast, double actual, double *mean_loss, uint32_t *samples)
{
    double error;
    if (!mean_loss || !samples || !WdnpGameBubbleMathValid(forecast) ||
        !WdnpGameBubbleMathValid(actual) || forecast <= 0.0 || actual <= 0.0)
        return;
    error = fabs(actual - forecast);
    if (!WdnpGameBubbleMathValid(error)) return;
    if (*samples == 0u) *mean_loss = error;
    else *mean_loss += (error - *mean_loss) / ((double)(*samples) + 1.0);
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

static __inline int WdnpGameBubbleL3ShouldUseIncumbent(
    double final_loss, double incumbent_loss,
    uint32_t final_samples, uint32_t incumbent_samples)
{
    return final_samples >= 8u && incumbent_samples >= 8u &&
           final_loss == final_loss && incumbent_loss == incumbent_loss &&
           final_loss > incumbent_loss;
}

/* Track consecutive per-packet evidence for the shadow blend against the
 * incumbent. The latch separately checks the accumulated shadow-loss EWMA. */
static __inline void WdnpGameBubbleL3UpdateEvidenceStreaks(
    double shadow_forecast, double incumbent_forecast, double actual,
    uint32_t *better_streak, uint32_t *worse_streak)
{
    double shadow_error, incumbent_error;
    if (!better_streak || !worse_streak ||
        !WdnpGameBubbleMathValid(shadow_forecast) ||
        !WdnpGameBubbleMathValid(incumbent_forecast) ||
        !WdnpGameBubbleMathValid(actual) ||
        shadow_forecast <= 0.0 || incumbent_forecast <= 0.0 || actual <= 0.0) {
        if (better_streak) *better_streak = 0u;
        if (worse_streak) *worse_streak = 0u;
        return;
    }
    shadow_error = actual - shadow_forecast;
    if (shadow_error < 0.0) shadow_error = -shadow_error;
    incumbent_error = actual - incumbent_forecast;
    if (incumbent_error < 0.0) incumbent_error = -incumbent_error;
    if (incumbent_error <= 0.0) {
        *better_streak = 0u;
        *worse_streak = 0u;
        return;
    }
    if (shadow_error <= incumbent_error * 0.97) {
        if (*better_streak < 16u) (*better_streak)++;
    } else *better_streak = 0u;
    if (shadow_error >= incumbent_error * 1.03) {
        if (*worse_streak < 16u) (*worse_streak)++;
    } else *worse_streak = 0u;
}

/* Hysteretic incumbent latch. Both candidate losses must keep being scored
 * while fallback is active, so the blend can recover without a blind period. */
static __inline int WdnpGameBubbleL3UpdateIncumbentLatch(
    double shadow_loss, double incumbent_loss,
    uint32_t shadow_samples, uint32_t incumbent_samples,
    int using_incumbent, const uint32_t *better_streak,
    const uint32_t *worse_streak, uint64_t shadow_better_packets,
    uint64_t shadow_worse_packets)
{
    if (!better_streak || !worse_streak ||
        shadow_samples < 16u || incumbent_samples < 16u ||
        shadow_loss != shadow_loss || incumbent_loss != incumbent_loss ||
        shadow_loss < 0.0 || incumbent_loss <= 0.0)
        return using_incumbent;
    if (using_incumbent)
        return (*better_streak >= 16u &&
                shadow_better_packets > shadow_worse_packets &&
                shadow_loss <= incumbent_loss * 0.97) ? 0 : 1;
    return (*worse_streak >= 16u &&
            shadow_loss >= incumbent_loss * 1.03) ? 1 : 0;
}

static __inline void WdnpGameBubbleL3ClearPending(
    double forecast[WDNP_GB_L3_EXPERT_COUNT], double *final_forecast)
{
    uint32_t i;
    if (forecast)
        for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i)
            forecast[i] = 0.0;
    if (final_forecast) *final_forecast = 0.0;
}

/* Robbins-Monro online quantile calibration. The target quantile moves
 * below the median when late forecasts dominate and above it when early
 * forecasts dominate. The offset is bounded to ten percent of the forecast. */
static __inline void WdnpGameBubbleL3UpdateQuantileOffset(
    double base_forecast, double actual, double early_miss_rate, double late_miss_rate,
    double alpha, double *offset, uint32_t *samples)
{
    double total_rate, early_rate, late_rate, target, residual, step, bound, warmup, rate_delta;
    if (!offset || !samples || base_forecast <= 0.0 || actual <= 0.0 ||
        base_forecast != base_forecast || actual != actual ||
        base_forecast > 1.0e300 || actual > 1.0e300)
        return;
    if (alpha != alpha || alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    if (early_miss_rate < 0.0 || early_miss_rate != early_miss_rate || early_miss_rate > 1.0) early_miss_rate = 0.0;
    if (late_miss_rate < 0.0 || late_miss_rate != late_miss_rate || late_miss_rate > 1.0) late_miss_rate = 0.0;
    if (*offset != *offset || *offset > 1.0e300 || *offset < -1.0e300) *offset = 0.0;
    total_rate = early_miss_rate + late_miss_rate;
    early_rate = total_rate > 0.0 ? early_miss_rate / total_rate : 0.5;
    late_rate = total_rate > 0.0 ? late_miss_rate / total_rate : 0.5;
    rate_delta = early_rate - late_rate;
    if (rate_delta < 0.0) rate_delta = -rate_delta;
    if (rate_delta < 0.08) {
        if (*samples < 0xFFFFFFFFu) (*samples)++;
        return;
    }
    target = 0.5 + 0.15 * (early_rate - late_rate);
    if (target < 0.35) target = 0.35;
    if (target > 0.65) target = 0.65;
    residual = actual - base_forecast;
    warmup = *samples < 4u ? ((double)(*samples + 1u) / 4.0) : 1.0;
    /* Keep online calibration slow enough that finite-window noise in the
     * miss-rate estimates cannot push a stationary forecast away from its
     * median. Directional bias still accumulates over repeated observations. */
    step = base_forecast * alpha * 0.001 * warmup;
    bound = base_forecast * 0.03;
    *offset += step * (target - (residual <= 0.0 ? 1.0 : 0.0));
    if (*offset > bound) *offset = bound;
    if (*offset < -bound) *offset = -bound;
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

static __inline double WdnpGameBubbleL3ApplyQuantileOffset(
    double forecast, double offset, uint32_t min_us, uint32_t max_us)
{
    double limit;
    if (min_us == 0u) min_us = 1u;
    if (max_us < min_us) max_us = min_us;
    if (forecast != forecast || forecast <= 0.0 || forecast > 1.0e300)
        forecast = (double)min_us;
    limit = forecast * 0.10;
    if (offset != offset) offset = 0.0;
    if (offset > limit) offset = limit;
    if (offset < -limit) offset = -limit;
    forecast += offset;
    if (forecast < (double)min_us) forecast = (double)min_us;
    if (forecast > (double)max_us) forecast = (double)max_us;
    return forecast;
}

/* Platform-independent core of Logic 3's contextual online mixture.  Errors
 * are prequential EWMA absolute errors; signed and one-sided residual EWMAs
 * calibrate the asymmetric cost of a late versus early deadline.  next[] is
 * populated with the candidates that must be scored on the next arrival. */
static __inline double WdnpGameBubbleL3BlendWithCap(
    const double candidate[WDNP_GB_L3_EXPERT_COUNT],
    const double error[WDNP_GB_L3_EXPERT_COUNT],
    const uint32_t samples[WDNP_GB_L3_EXPERT_COUNT],
    const double *regime_error,
    const uint32_t *regime_samples,
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double next[WDNP_GB_L3_EXPERT_COUNT], double incumbent,
    double max_expert_share)
{
    double weights[WDNP_GB_L3_EXPERT_COUNT];
    double losses[WDNP_GB_L3_EXPERT_COUNT];
    double total = 0.0, normalized_total = 0.0, weighted = 0.0;
    double minimum_loss = 1.7976931348623157e308;
    double largest_weight = 0.0;
    double other_total = 0.0, excess, scale;
    uint32_t i, valid = 0u, independent_valid = 0u;
    uint32_t largest_index = WDNP_GB_L3_EXPERT_COUNT;
    if (min_us == 0u) min_us = 1u;
    if (max_us < min_us) max_us = min_us;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        double e;
        uint32_t evidence = samples[i];
        if (regime < 4u &&
            regime_samples[regime * WDNP_GB_L3_EXPERT_COUNT + i] >= 3u) {
            uint32_t local_samples =
                regime_samples[regime * WDNP_GB_L3_EXPERT_COUNT + i];
            double local_error =
                regime_error[regime * WDNP_GB_L3_EXPERT_COUNT + i];
            /* Shrink sparse local evidence toward the cross-regime prior. */
            if (samples[i] >= 3u && WdnpGameBubbleMathValid(error[i]) &&
                error[i] >= 0.0 && WdnpGameBubbleMathValid(local_error) &&
                local_error >= 0.0) {
                const double prior_samples = 8.0;
                double local_weight = (double)local_samples /
                    ((double)local_samples + prior_samples);
                e = local_weight * local_error +
                    (1.0 - local_weight) * error[i];
            } else e = local_error;
            evidence = local_samples > samples[i] ? local_samples : samples[i];
        } else e = error[i];
        next[i] = 0.0;
        weights[i] = 0.0;
        losses[i] = 1.7976931348623157e308;
        if (!WdnpGameBubbleMathValid(candidate[i]) ||
            candidate[i] < (double)min_us ||
            candidate[i] > (double)max_us ||
            candidate[i] > 1.0e300 || candidate[i] < -1.0e300)
            continue;
        /* Keep valid forecasts queued for prequential scoring. */
        next[i] = candidate[i];
        if (evidence < 3u || !WdnpGameBubbleMathValid(e) ||
            e < 0.0 || e > 1.0e300)
            continue;
        losses[i] = e;
        if (e < minimum_loss) minimum_loss = e;
        valid++;
        if (i + 1u < WDNP_GB_L3_EXPERT_COUNT) independent_valid++;
    }
    /* Candidate 6 is a composite of the component forecasts. Use it as a
     * warm-up anchor only until at least two independent experts are trained;
     * otherwise it would be double-counted in its own ensemble. */
    if (independent_valid >= 2u &&
        losses[WDNP_GB_L3_EXPERT_COUNT - 1u] < 1.0e300) {
        losses[WDNP_GB_L3_EXPERT_COUNT - 1u] = 1.7976931348623157e308;
        valid--;
    }
    if (valid < 2u || minimum_loss >= 1.0e300) return incumbent;

    /* Inverse-loss weighting with sparse-context shrinkage. */
    scale = (double)min_us * 0.05 + 1.0;
    if (!WdnpGameBubbleMathValid(scale) || scale <= 0.0) return incumbent;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        if (losses[i] >= 1.0e300) continue;
        {
            double reliability = 1.0 / (losses[i] + scale);
            weights[i] = reliability * reliability;
        }
        total += weights[i];
    }
    if (!WdnpGameBubbleMathValid(total) || total <= 1.0e-300 ||
        total > 1.0e300) return incumbent;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        if (weights[i] <= 0.0) continue;
        weights[i] /= total;
        if (weights[i] > largest_weight) {
            largest_weight = weights[i];
            largest_index = i;
        }
    }
    {
        /* A trained expert may dominate the blend, but never completely
         * suppress the remaining independent evidence. */
        if (max_expert_share < 0.0) max_expert_share = 0.0;
        if (max_expert_share > 1.0) max_expert_share = 1.0;
        if (largest_index < WDNP_GB_L3_EXPERT_COUNT &&
            largest_weight > max_expert_share) {
            excess = largest_weight - max_expert_share;
            weights[largest_index] = max_expert_share;
            for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i)
                if (i != largest_index) other_total += weights[i];
            if (other_total > 1.0e-300) {
                for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i)
                    if (i != largest_index && weights[i] > 0.0)
                        weights[i] += excess * weights[i] / other_total;
            }
        }
    }
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i)
        normalized_total += weights[i];
    if (normalized_total <= 1.0e-300) return incumbent;
    for (i = 0u; i < WDNP_GB_L3_EXPERT_COUNT; ++i)
        if (weights[i] > 0.0) weighted += weights[i] * candidate[i];
    if (!WdnpGameBubbleMathValid(weighted) || weighted <= 0.0)
        return incumbent;
    weighted /= normalized_total;
    if (weighted < (double)min_us) weighted = (double)min_us;
    if (weighted > (double)max_us) weighted = (double)max_us;
    return weighted;
}

static __inline double WdnpGameBubbleL3Blend(
    const double candidate[WDNP_GB_L3_EXPERT_COUNT],
    const double error[WDNP_GB_L3_EXPERT_COUNT],
    const uint32_t samples[WDNP_GB_L3_EXPERT_COUNT],
    const double *regime_error, const uint32_t *regime_samples,
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double next[WDNP_GB_L3_EXPERT_COUNT], double incumbent)
{
    return WdnpGameBubbleL3BlendWithCap(candidate,error,samples,
        regime_error,regime_samples,regime,min_us,max_us,next,incumbent,WDNP_GB_L3_TUNE_EXPERT_CAP);
}

/* Exact production final-prediction selector, separated from Win32 flow state.
 * It keeps the unshifted blend as the shadow candidate while the incumbent is
 * published, and is the function used by both production and offline replay. */

/* Variable-count best-expert selector for Logic 2; no incumbent latch. */
static __inline int WdnpGameBubbleL3BestExpertOverrideN(
    const double *candidate, const double *error, const uint32_t *samples,
    const double *regime_error, const uint32_t *regime_samples,
    uint32_t expert_count, uint8_t regime, uint32_t min_us, uint32_t max_us,
    double *selected)
{
    double best_loss=1.7976931348623157e308;
    double second_loss=1.7976931348623157e308;
    uint32_t best=expert_count, trained=0u, i;
    if(!candidate||!error||!samples||!selected||expert_count==0u||
       expert_count>WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT||regime>=4u)return 0;
    for(i=0u;i<expert_count;i++) {
        double e=error[i]; uint32_t n=samples[i];
        if(!WdnpGameBubbleMathValid(candidate[i])||
           candidate[i]<(double)min_us||candidate[i]>(double)max_us)continue;
        if(regime_error&&regime_samples&&regime_samples[regime*expert_count+i]>=3u) {
            uint32_t local_n=regime_samples[regime*expert_count+i];
            double local_e=regime_error[regime*expert_count+i];
            if(n>=3u&&WdnpGameBubbleMathValid(e)&&e>=0.0&&
               WdnpGameBubbleMathValid(local_e)&&local_e>=0.0) {
                double w=(double)local_n/((double)local_n+8.0);
                e=w*local_e+(1.0-w)*e;
            } else e=local_e;
            if(local_n>n)n=local_n;
        }
        if(n<16u||!WdnpGameBubbleMathValid(e)||e<0.0)continue;
        trained++;
        if(e<best_loss){second_loss=best_loss;best_loss=e;best=i;}
        else if(e<second_loss)second_loss=e;
    }
    /* No incumbent fallback or promotion gate in Logic 2. A single usable
     * expert is already published by the blend; override only on a clear
     * pairwise loss separation, using the same margin as the L3 helper. */
    if(best>=expert_count||trained<2u)return 0;
    if(best_loss<=1.0) {
        if(second_loss<best_loss+5.0)return 0;
    } else if(second_loss<best_loss*1.25)return 0;
    *selected=candidate[best];
    return 1;
}

static __inline int WdnpGameBubbleL3BestExpertOverride(
    const double candidate[WDNP_GB_L3_EXPERT_COUNT],
    const double error[WDNP_GB_L3_EXPERT_COUNT],
    const uint32_t samples[WDNP_GB_L3_EXPERT_COUNT],
    const double *regime_error, const uint32_t *regime_samples,
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double *selected)
{
    double best_loss = 1.7976931348623157e308;
    double second_loss = 1.7976931348623157e308;
    uint32_t best_index = WDNP_GB_L3_EXPERT_COUNT;
    uint32_t trained = 0u, i;
    if (!selected || regime >= 4u) return 0;
    for (i = 0u; i + 1u < WDNP_GB_L3_EXPERT_COUNT; ++i) {
        double e = error[i];
        uint32_t evidence = samples[i];
        if (!WdnpGameBubbleMathValid(candidate[i]) ||
            candidate[i] < (double)min_us || candidate[i] > (double)max_us)
            continue;
        if (regime_error && regime_samples &&
            regime_samples[regime * WDNP_GB_L3_EXPERT_COUNT + i] >= 3u) {
            uint32_t local_n =
                regime_samples[regime * WDNP_GB_L3_EXPERT_COUNT + i];
            double local_e =
                regime_error[regime * WDNP_GB_L3_EXPERT_COUNT + i];
            if (evidence >= 3u && WdnpGameBubbleMathValid(e) && e >= 0.0 &&
                WdnpGameBubbleMathValid(local_e) && local_e >= 0.0) {
                double local_weight = (double)local_n /
                    ((double)local_n + 8.0);
                e = local_weight * local_e + (1.0 - local_weight) * e;
            } else e = local_e;
            evidence = local_n >= 16u ? local_n : samples[i];
        }
        if (evidence < 16u || !WdnpGameBubbleMathValid(e) || e < 0.0)
            continue;
        trained++;
        if (e < best_loss) {
            second_loss = best_loss;
            best_loss = e;
            best_index = i;
        } else if (e < second_loss) second_loss = e;
    }
    /* Usually require two trained experts and a clear separation. If only
     * one expert is ready, allow it only when it beats the regime-local
     * incumbent by at least 25%; the independent paired-risk gate still
     * controls publication. Candidate 6 is the incumbent, not a voter. */
    if (best_index >= WDNP_GB_L3_EXPERT_COUNT)
        return 0;
    if (trained < 2u) {
        double incumbent_error=error[WDNP_GB_L3_EXPERT_COUNT-1u];
        uint32_t incumbent_n=samples[WDNP_GB_L3_EXPERT_COUNT-1u];
        if (regime_error && regime_samples &&
            regime_samples[regime*WDNP_GB_L3_EXPERT_COUNT+
                (WDNP_GB_L3_EXPERT_COUNT-1u)]>=3u) {
            uint32_t local_n=regime_samples[regime*WDNP_GB_L3_EXPERT_COUNT+
                (WDNP_GB_L3_EXPERT_COUNT-1u)];
            double local_e=regime_error[regime*WDNP_GB_L3_EXPERT_COUNT+
                (WDNP_GB_L3_EXPERT_COUNT-1u)];
            if (incumbent_n>=3u && WdnpGameBubbleMathValid(incumbent_error) &&
                incumbent_error>=0.0 && WdnpGameBubbleMathValid(local_e) &&
                local_e>=0.0) {
                double local_weight=(double)local_n/((double)local_n+8.0);
                incumbent_error=local_weight*local_e+(1.0-local_weight)*incumbent_error;
            } else incumbent_error=local_e;
            incumbent_n=local_n;
        }
        if (trained!=1u || incumbent_n<16u ||
            !WdnpGameBubbleMathValid(incumbent_error) || incumbent_error<=0.0 ||
            best_loss>incumbent_error*0.75)
            return 0;
    }
    if (best_loss <= 1.0) {
        if (second_loss < best_loss + 5.0) return 0;
    } else if (second_loss < best_loss * 1.25) return 0;
    *selected = candidate[best_index];
    return 1;
}

static __inline int WdnpGameBubbleL3ShouldPromoteBestExpert(
    uint8_t regime,
    double blend_loss, double incumbent_loss,
    uint32_t blend_samples, uint32_t incumbent_samples,
    uint64_t shadow_better_packets, uint64_t shadow_worse_packets,
    double shadow_early, double incumbent_early,
    double shadow_late, double incumbent_late, uint32_t safety_samples,
    double paired_mean, double paired_stderr, uint32_t paired_samples)
{
    const uint32_t min_samples = regime==2u ? WDNP_GB_L3_TUNE_MIN_SAMPLES_R2 : WDNP_GB_L3_TUNE_MIN_SAMPLES;
    const double miss_tolerance = regime==2u ? 0.005 : 0.002;
    const double loss_limit = WDNP_GB_L3_TUNE_PROMOTION_LIMIT;
    (void)shadow_better_packets;
    (void)shadow_worse_packets;
    if (!WdnpGameBubbleMathValid(blend_loss) || !WdnpGameBubbleMathValid(incumbent_loss) ||
        !WdnpGameBubbleMathValid(shadow_early) || !WdnpGameBubbleMathValid(incumbent_early) ||
        !WdnpGameBubbleMathValid(shadow_late) || !WdnpGameBubbleMathValid(incumbent_late) ||
        blend_loss<0.0 || incumbent_loss<=0.0 || blend_samples<min_samples ||
        incumbent_samples<min_samples || safety_samples<min_samples ||
        paired_samples<min_samples || !WdnpGameBubbleMathValid(paired_mean) ||
        !WdnpGameBubbleMathValid(paired_stderr) || paired_stderr<0.0 ||
        paired_mean<=WDNP_GB_L3_TUNE_PAIRED_Z*paired_stderr)
        return 0;
    if(shadow_early>incumbent_early+miss_tolerance || shadow_late>incumbent_late+miss_tolerance)return 0;
    return blend_loss<=incumbent_loss*loss_limit;
}

static __inline double WdnpGameBubbleL3SelectPrediction(
    const double candidate[WDNP_GB_L3_EXPERT_COUNT],
    const double error[WDNP_GB_L3_EXPERT_COUNT],
    const uint32_t samples[WDNP_GB_L3_EXPERT_COUNT],
    const double *regime_error, const uint32_t *regime_samples,
    uint8_t regime, uint32_t min_us, uint32_t max_us,
    double next[WDNP_GB_L3_EXPERT_COUNT], double incumbent,
    double blend_loss, double incumbent_loss,
    uint32_t blend_samples, uint32_t incumbent_samples,
    int *using_incumbent, const uint32_t *better_streak,
    const uint32_t *worse_streak, double *shadow_blend,
    uint64_t shadow_better_packets, uint64_t shadow_worse_packets,
    double shadow_early, double incumbent_early,
    double shadow_late, double incumbent_late, uint32_t safety_samples,
    double paired_mean, double paired_stderr, uint32_t paired_samples,
    int allow_best_expert_override)
{
    double blend, best_expert;
    int latch;
    if (!using_incumbent) return incumbent;
    blend = WdnpGameBubbleL3Blend(candidate,error,samples,regime_error,
        regime_samples,regime,min_us,max_us,next,incumbent);
    if (allow_best_expert_override &&
        WdnpGameBubbleL3BestExpertOverride(candidate,error,samples,
            regime_error,regime_samples,regime,min_us,max_us,&best_expert))
        blend = best_expert;
    if (shadow_blend) *shadow_blend = blend;
    latch = WdnpGameBubbleL3UpdateIncumbentLatch(blend_loss,incumbent_loss,
        blend_samples,incumbent_samples,*using_incumbent,
        better_streak,worse_streak,shadow_better_packets,shadow_worse_packets);
    /* Promotion is regime-local: MAE must improve and paired deadline risk
     * must remain within 0.2 percentage points. No regime is categorically blocked. */
    if (allow_best_expert_override)
        latch = WdnpGameBubbleL3ShouldPromoteBestExpert(
            regime,blend_loss,incumbent_loss,blend_samples,incumbent_samples,
            shadow_better_packets,shadow_worse_packets,
            shadow_early,incumbent_early,shadow_late,incumbent_late,safety_samples,
            paired_mean,paired_stderr,paired_samples) ? 0 : 1;
    *using_incumbent = latch;
    return latch ? incumbent : blend;
}


/* Online AR(1) correction for the residual sequence of the L3 shadow
 * forecast. The coefficient is estimated prequentially from consecutive
 * forecast residuals; shrinkage and hard bounds prevent sparse/noisy samples
 * from producing an unbounded correction. */
static __inline double WdnpGameBubbleL3SqrtPositive(double value)
{
    double estimate;
    uint32_t i;
    if (!WdnpGameBubbleMathValid(value) || value <= 0.0) return 0.0;
    estimate = value >= 1.0e8 ? 10000.0 :
               (value >= 1.0e4 ? 100.0 :
               (value >= 1.0e2 ? 10.0 : 1.0));
    for (i = 0u; i < 16u; ++i)
        estimate = 0.5 * (estimate + value / estimate);
    return estimate;
}

static __inline double WdnpGameBubbleL3ResidualCorrection(
    double base, double previous_residual, double covariance,
    double previous_variance, uint32_t samples,
    uint32_t min_us, uint32_t max_us)
{
    double rho, confidence, correction, limit, result;
    if (!WdnpGameBubbleMathValid(base) || base <= 0.0 ||
        !WdnpGameBubbleMathValid(previous_residual) ||
        !WdnpGameBubbleMathValid(covariance) ||
        !WdnpGameBubbleMathValid(previous_variance) ||
        samples < 32u || previous_variance <= 1.0)
        return base;
    rho = covariance / previous_variance;
    if (!WdnpGameBubbleMathValid(rho)) return base;
    if (rho > 0.75) rho = 0.75;
    if (rho < -0.75) rho = -0.75;
    /* A coefficient must clear a conservative 2.5-sigma sampling-noise
     * threshold before it is treated as predictive rather than coincidence. */
    if (fabs(rho) <= 2.5 / WdnpGameBubbleL3SqrtPositive((double)samples) ||
        fabs(rho) < 0.30)
        return base;
    confidence = (double)samples / ((double)samples + 24.0);
    correction = rho * confidence * previous_residual;
    limit = base * 0.10;
    if (correction > limit) correction = limit;
    if (correction < -limit) correction = -limit;
    result = base + correction;
    if (min_us == 0u) min_us = 1u;
    if (max_us < min_us) max_us = min_us;
    if (result < (double)min_us) result = (double)min_us;
    if (result > (double)max_us) result = (double)max_us;
    return result;
}


#endif /* __WINDIVERT_NP_GAMEBUBBLE_MATH_H */
