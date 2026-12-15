#include <assert.h>
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Replay-only A4 sensitivity knobs; no production state or behaviour. */
#define WDNP_GB_L3_REPLAY_TUNING 1
static double replay_tune_prior_gap=4.0;
static double replay_tune_expert_cap=0.70;
static uint32_t replay_tune_min_samples=32u;
static uint32_t replay_tune_min_samples_r2=8u;
static double replay_tune_promotion_limit=0.90;
static double replay_tune_paired_z=1.0;
static double replay_tune_residual_cap=0.005; /* effective caller cap; helper's 10% is looser */
static uint32_t replay_tune_post_gap_age=8u;
#include "../include/np/windivert_np_gamebubble_math.h"
#include "../include/np/windivert_np_config_validation.h"

#define MAX_TRACE 100000u
#define EXPERTS WDNP_GB_L3_EXPERT_COUNT

/* Measurement-only deadline sweep; production and Logic 1 are untouched. */
static uint32_t replay_deadline_k_permille;
static int replay_deadline_k_override;

/* Replay-only A4 ablation controls. Zero preserves the frozen baseline. */
enum {
    REPLAY_ABLATE_LONG = 1u << 0,
    REPLAY_ABLATE_AR2 = 1u << 1,
    REPLAY_ABLATE_CYCLE = 1u << 2,
    REPLAY_ABLATE_RESIDUAL = 1u << 3,
    REPLAY_ABLATE_BEST_OVERRIDE = 1u << 4,
    REPLAY_ABLATE_HOLT = 1u << 5,
    REPLAY_ABLATE_FAST = 1u << 6,
    REPLAY_ABLATE_PLL = 1u << 7
};
static uint32_t replay_ablation_mask;
static int replay_switch_fast_fallback;
static int replay_ablation_enable_long_ar2;

enum {
    NO_DL_CONFIDENCE_SAMPLES=0, NO_DL_PREDICTION_ERROR_MIN,
    NO_DL_CONFIDENCE_ERROR_SAMPLES, NO_DL_LOW_CONFIDENCE, NO_DL_DISAGREEMENT_GUARD,
    NO_DL_INTERVAL_RANGE, NO_DL_IDLE_RESET, NO_DL_OTHER, NO_DL_REASON_COUNT
};

typedef struct {
    double alpha, beta, variance_alpha, error_alpha, fast_floor, long_alpha, ar2_alpha;
    uint32_t min_interval, max_interval, min_confidence, confidence_samples;
    uint32_t spin_lead, miss_timeout, idle_reset_ms, prediction_error_min;
    uint32_t confidence_error_min, calibration_enabled, calibration_min, calibration_floor;
    uint32_t wilson_enabled, wilson_min_samples, wilson_z_permille;
    uint32_t calibration_tolerance_pm, calibration_alpha_pm;
    uint32_t burst_threshold, burst_min;
    uint32_t change_point_enabled, change_point_min;
    uint32_t change_point_relative, change_point_sigma, change_point_absolute;
    uint32_t disagreement_enabled, disagreement_min_samples;
    uint32_t disagreement_min_spread, disagreement_penalty_scale;
    uint32_t disagreement_max_penalty, l3_long_enabled;
    uint32_t l3_robust_enabled, robust_window, robust_mad_pm, l3_best_override;
    uint32_t l3_cycle_enabled;
    uint32_t l3_fast_first8_fallback, deadline_sigma_k_permille;
    uint32_t deadline_cv_reference_permille;
    uint32_t ar2_enabled;
    uint32_t pll_enabled, pll_frequency_alpha, pll_phase_alpha, pll_max_correction, pll_min_samples;
} CONFIG;

typedef struct {
    double level, trend, variance, fast_level, long_level;
    uint32_t robust_history[18], robust_count, robust_next;
    uint32_t samples, fast_samples, long_samples;
    double holt_error, fast_error, holt_hit_rate, fast_hit_rate;
    double ensemble_hit_rate;
    uint32_t holt_error_n, fast_error_n, holt_hit_n, fast_hit_n, ensemble_hit_n;
    double prediction_error;
    uint32_t prediction_errors;
    double expert_error[EXPERTS], regime_error[4][EXPERTS];
    uint32_t expert_n[EXPERTS], regime_n[4][EXPERTS];
    double pending[EXPERTS], pending_shadow, pending_incumbent;
    double pending_cap70, pending_cap100, cap_dilution_sum;
    uint8_t pending_cap_valid;
    uint64_t cap_dilution_n, cap_changed_n;
    uint32_t pending_regime;
    uint8_t pending_is_fallback, pending_gate_blocked, pending_first8;
    double fallback_abs_error, blend_abs_error, gate_blocked_abs_error, first8_abs_error;
    uint64_t fallback_error_n, blend_error_n, gate_blocked_error_n, first8_error_n;
    double fallback_shadow_delta, blend_shadow_delta, first8_shadow_delta;
    uint64_t fallback_shadow_n, blend_shadow_n, first8_shadow_n;
    double fallback_first8_delta, fallback_nonfirst8_delta, blend_first8_delta, blend_nonfirst8_delta;
    uint64_t fallback_first8_n, fallback_nonfirst8_n, blend_first8_n, blend_nonfirst8_n;
    double fallback_expert_abs[2][EXPERTS];
    uint64_t fallback_expert_n[2][EXPERTS];
    double final_loss, incumbent_loss;
    uint32_t final_n, incumbent_n;
    double regime_final_loss[4], regime_incumbent_loss[4];
    uint32_t regime_final_n[4], regime_incumbent_n[4];
    int using_incumbent;
    int regime_using_incumbent[4];
    uint32_t better_streak, worse_streak;
    uint32_t regime_better_streak[4], regime_worse_streak[4];
    uint32_t max_better_streak, max_worse_streak;
    uint64_t shadow_better_packets, shadow_worse_packets, shadow_tie_packets;
    uint64_t regime_shadow_better[4], regime_shadow_worse[4];
    uint64_t override_correct, override_wrong, latch_promotions, latch_demotions;
    uint64_t last_arrival, TxNextArrivalUs, TxEligibleDeadlineUs;
    uint32_t TxConfidencePct;
    uint32_t last_no_deadline_reason;
    double last_forecast_interval, incumbent_mae_sum, shadow_mae_sum;
    uint32_t incumbent_mae_samples, shadow_mae_samples;
    uint64_t shadow_packets, shadow_coverage, shadow_early_miss, shadow_late_miss;
    uint64_t fallback_packets, alternate_published_packets, fast_fallback_override_packets;
    uint64_t gate_blocked_packets, first8_regime_packets;
    uint8_t warm_start_pending;
    uint32_t warm_start_seed_count, warm_start_preserve_count;
    uint64_t production_idle_gaps, change_point_resets;
    uint32_t last_confidence;
    uint8_t regime;
    uint32_t regime_streak, burst_count, shift_up, shift_down;
    WDNP_GB_L3_CYCLE_STATE cycle[4],cycle_global;
    double regime_mean[4]; uint32_t regime_mean_n[4];
    uint32_t regime_transitions[4][4];
    uint32_t regime_transitions2[4][4][4]; uint32_t duration_transitions[4][5][4];
    uint32_t regime_age; uint8_t previous_regime, has_regime_switch;
    double shadow_early[4],shadow_late[4],incumbent_early[4],incumbent_late[4];
    uint32_t safety_n[4];
    uint64_t best_override_count,cycle_best_override_count;
    double residual_previous, residual_covariance, residual_variance;
    uint32_t residual_samples;
    double regime_residual_previous[4], regime_residual_covariance[4];
    double regime_residual_variance[4];
    uint32_t regime_residual_samples[4];
    uint64_t gate_checks[4], gate_pass[4], gate_was_incumbent[4], gate_was_blend[4];
    uint64_t gate_reject[4][9];
    uint64_t gate_bucket_checks[2], gate_bucket_reject[2][9];
    double ar2_prev1, ar2_prev2, ar2_xx11, ar2_xx22, ar2_xx12;
    double ar2_xy1, ar2_xy2, ar2_prediction, ar2_error;
    uint32_t ar2_samples, ar2_error_samples;
    double pll_period, pll_prediction, pll_error_ewma;
    uint64_t pll_next_arrival;
    uint32_t pll_samples, pll_error_samples;
    /* Measurement-only paired forecast deltas, grouped by the forecast regime. */
    double paired_d_mean[4], paired_d_m2[4];
    uint32_t paired_d_n[4];
    uint64_t best_expert_choice[4][EXPERTS];
} STATE;

typedef struct {
    const char *name;
    uint64_t forecast_hash;
    double mae, coverage, no_deadline, early_miss, late_miss;
    double shadow_mae, shadow_coverage, shadow_early_miss, shadow_late_miss;
    uint64_t packets, fallback_count, alternate_published_count, fast_fallback_override_count;
    uint64_t gate_blocked_count, first8_regime_count;
    uint64_t production_idle_gaps, change_point_resets;
    double post_idle_mae;
    uint32_t post_idle_samples;
    uint32_t warm_start_seed_count, warm_start_preserve_count;
    double fallback_abs_error, blend_abs_error, gate_blocked_abs_error, first8_abs_error;
    uint64_t fallback_error_n, blend_error_n, gate_blocked_error_n, first8_error_n;
    double fallback_shadow_delta, blend_shadow_delta, first8_shadow_delta;
    uint64_t fallback_shadow_n, blend_shadow_n, first8_shadow_n;
    double fallback_first8_delta, fallback_nonfirst8_delta, blend_first8_delta, blend_nonfirst8_delta;
    uint64_t fallback_first8_n, fallback_nonfirst8_n, blend_first8_n, blend_nonfirst8_n;
    double fallback_expert_abs[2][EXPERTS];
    uint64_t fallback_expert_n[2][EXPERTS];
    double cap_dilution_sum;
    uint64_t cap_dilution_n, cap_changed_n;
    double idle_gap_mae_contribution, non_idle_mae_contribution;
    uint64_t no_deadline_reason[NO_DL_REASON_COUNT];
    double final_loss, incumbent_loss, incumbent_mae;
    uint32_t final_samples, incumbent_samples;
    uint32_t better_streak, worse_streak, max_better_streak, max_worse_streak;
    uint64_t shadow_better_packets, shadow_worse_packets, shadow_tie_packets;
    uint64_t override_correct, override_wrong, latch_promotions, latch_demotions;
    int using_incumbent;
    double expert_mae[EXPERTS];
    uint32_t expert_samples[EXPERTS];
    uint32_t cycle_obs[4],cycle_pos[4],cycle_neg[4];
    uint64_t best_override_count,cycle_best_override_count;
    uint64_t gate_checks[4], gate_pass[4], gate_was_incumbent[4], gate_was_blend[4];
    uint64_t gate_reject[4][9];
    uint64_t gate_bucket_checks[2], gate_bucket_reject[2][9];
    double cycle_regime_mae[4]; uint32_t cycle_regime_samples[4];
    double idle_gap_mae, non_idle_mae;
    uint32_t idle_gap_samples, non_idle_samples;
    double paired_d_mean[4], paired_d_stderr[4];
    uint32_t paired_d_n[4];
    uint64_t best_expert_choice[4][EXPERTS];
    uint64_t long_gap_warm_start_count;
    double regime_expert_mae[4][EXPERTS];
    uint32_t regime_expert_samples[4][EXPERTS];
} METRICS;

static int iequals(const char *a,const char *b)
{
    while(*a && *b) {
        if(tolower((unsigned char)*a)!=tolower((unsigned char)*b))return 0;
        ++a;++b;
    }
    return *a==0 && *b==0;
}

static char *trim(char *s)
{
    char *e;
    while (*s && isspace((unsigned char)*s)) ++s;
    e=s+strlen(s);
    while (e>s && isspace((unsigned char)e[-1])) --e;
    *e=0;
    return s;
}

#if defined(_WIN32)
#include <direct.h>
#define GB_GETCWD _getcwd
#define GB_PATH_SEP '\\'
#else
#include <unistd.h>
#define GB_GETCWD getcwd
#define GB_PATH_SEP '/'
#endif

static void resolved_path(const char *path, char *out, size_t out_size)
{
    if (!path || !*path) path = ".";
#if defined(_WIN32)
    if (_fullpath(out, path, out_size) == NULL) {
        fprintf(stderr, "cannot resolve config path '%s'\n", path);
        exit(2);
    }
#else
    if (path[0] == '/') {
        if (strlen(path) >= out_size) exit(2);
        strcpy(out, path);
    } else {
        char cwd[4096];
        if (!GB_GETCWD(cwd, sizeof(cwd))) {
            fprintf(stderr, "cannot resolve config path '%s'\n", path);
            exit(2);
        }
        if (snprintf(out, out_size, "%s%c%s", cwd, GB_PATH_SEP, path) >= (int)out_size)
            exit(2);
    }
#endif
}

static uint32_t ini_value(const char *path, const char *key, uint32_t fallback)
{
    FILE *fp=fopen(path,"r");
    char line[1024], absolute[4096];
    int in_gamebubble=0, saw_section=0;
    resolved_path(path, absolute, sizeof(absolute));
    if(!fp) {
        fprintf(stderr,"FATAL: cannot open INI '%s' while reading key '%s'\n",absolute,key);
        exit(2);
    }
    while(fgets(line,sizeof(line),fp)) {
        char *p=trim(line), *eq, *end, *value_text;
        unsigned long value;
        if(*p==';' || *p=='#' || !*p) continue;
        if(*p=='[') {
            in_gamebubble=(iequals(p,"[GameBubble]")!=0);
            if(in_gamebubble) saw_section=1;
            continue;
        }
        if(!in_gamebubble || !(eq=strchr(p,'='))) continue;
        *eq=0;
        if(strcmp(trim(p),key)!=0) continue;
        value_text=trim(eq+1);
        value=strtoul(value_text,&end,10);
        if(end==value_text || *trim(end)!=0 || value>0xFFFFFFFFul) {
            fclose(fp);
            fprintf(stderr,"FATAL: invalid value in INI '%s' for key '%s'\n",absolute,key);
            exit(2);
        }
        fclose(fp);
        return (uint32_t)value;
    }
    fclose(fp);
    if(!saw_section)
        fprintf(stderr,"FATAL: [GameBubble] section missing in INI '%s' while reading key '%s'\n",absolute,key);
    else
        fprintf(stderr,"FATAL: key '%s' missing in INI '%s'\n",key,absolute);
    (void)fallback;
    exit(2);
}

static void load_config(const char *path, int outbound, CONFIG *c)
{
    char key[96];
    const char *prefix=outbound?"Outbound":"Inbound";
    char absolute[4096];
    resolved_path(path, absolute, sizeof(absolute));
    printf("  INI %s\n", absolute);
#define GET(suffix,def) (snprintf(key,sizeof(key),"%s%s",prefix,suffix), printf("    %-48s = ",key), ini_value(path,key,(def)))
    memset(c,0,sizeof(*c));
    c->alpha=(double)GET("PredictionAlphaPermille",200u)/1000.0; printf("%u [FILE]\n",(uint32_t)(c->alpha*1000.0));
    c->beta=(double)GET("TrendBetaPermille",200u)/1000.0; printf("%u [FILE]\n",(uint32_t)(c->beta*1000.0));
    c->variance_alpha=(double)GET("VarianceEwmaAlphaPermille",200u)/1000.0; printf("%u [FILE]\n",(uint32_t)(c->variance_alpha*1000.0));
    c->error_alpha=(double)GET("PredictionErrorEwmaAlphaPermille",200u)/1000.0; printf("%.3f [FILE]\n",c->error_alpha);
    c->fast_floor=(double)GET("FastEwmaAlphaFloorPermille",200u)/1000.0; printf("%.3f [FILE]\n",c->fast_floor);
    c->min_interval=GET("PredictionMinIntervalUs",500u); printf("%u [FILE]\n",c->min_interval);
    c->max_interval=GET("PredictionMaxIntervalUs",2000000u); printf("%u [FILE]\n",c->max_interval);
    c->min_confidence=GET("MinConfidencePct",50u); printf("%u [FILE]\n",c->min_confidence);
    c->confidence_samples=GET("ConfidenceMinSamples",3u); printf("%u [FILE]\n",c->confidence_samples);
    c->spin_lead=GET("SpinLeadUs",1000u); printf("%u [FILE]\n",c->spin_lead);
    c->miss_timeout=GET("PreemptMissTimeoutUs",15000u); printf("%u [FILE]\n",c->miss_timeout);
    c->idle_reset_ms=GET("IdleResetMs",500u); printf("%u [FILE]\n",c->idle_reset_ms);
    c->prediction_error_min=GET("PredictionErrorMinSamples",2u); printf("%u [FILE]\n",c->prediction_error_min);
    c->confidence_error_min=GET("ConfidenceMinPredictionErrors",4u); printf("%u [FILE]\n",c->confidence_error_min);
    c->calibration_enabled=GET("EnablePredictionCalibration",1u); printf("%u [FILE]\n",c->calibration_enabled);
#define GET_GLOBAL(k,def) (printf("    %-48s = ",(k)), ini_value(path,(k),(def)))
    c->wilson_enabled=GET_GLOBAL("EnableWilsonConfidenceCalibration",0u); printf("%u [FILE]\n",c->wilson_enabled);
    c->wilson_min_samples=GET_GLOBAL("CalibrationWilsonMinEffectiveSamples",8u); printf("%u [FILE]\n",c->wilson_min_samples);
    c->wilson_z_permille=GET_GLOBAL("CalibrationWilsonZPermille",1960u); printf("%u [FILE]\n",c->wilson_z_permille);
    c->calibration_min=GET("CalibrationMinSamples",3u); printf("%u [FILE]\n",c->calibration_min);
    c->calibration_floor=GET("CalibrationToleranceFloorUs",500u); printf("%u [FILE]\n",c->calibration_floor);
    c->calibration_tolerance_pm=GET("CalibrationTolerancePermille",50u); printf("%u [FILE]\n",c->calibration_tolerance_pm);
    c->calibration_alpha_pm=GET("CalibrationEwmaAlphaPermille",200u); printf("%u [FILE]\n",c->calibration_alpha_pm);
    c->burst_threshold=GET("BurstIntervalThresholdUs",12000u); printf("%u [FILE]\n",c->burst_threshold);
    c->burst_min=GET("BurstMinConsecutiveIntervals",3u); printf("%u [FILE]\n",c->burst_min);
    c->change_point_enabled=GET("EnableChangePointDetection",1u); printf("%u [FILE]\n",c->change_point_enabled);
    c->change_point_min=GET("ChangePointMinConsecutiveSamples",3u); printf("%u [FILE]\n",c->change_point_min);
    c->change_point_relative=GET("ChangePointRelativeThresholdPermille",250u); printf("%u [FILE]\n",c->change_point_relative);
    c->change_point_sigma=GET("ChangePointSigmaMultiplierPermille",3000u); printf("%u [FILE]\n",c->change_point_sigma);
    c->change_point_absolute=GET("ChangePointAbsoluteThresholdUs",1000u); printf("%u [FILE]\n",c->change_point_absolute);
    c->disagreement_enabled=GET_GLOBAL("EnableEnsembleDisagreementGuard",1u); printf("%u [FILE]\n",c->disagreement_enabled);
    c->disagreement_min_samples=GET_GLOBAL("EnsembleDisagreementMinModelSamples",8u); printf("%u [FILE]\n",c->disagreement_min_samples);
    c->disagreement_min_spread=GET_GLOBAL("EnsembleDisagreementMinSpreadPermille",150u); printf("%u [FILE]\n",c->disagreement_min_spread);
    c->disagreement_penalty_scale=GET_GLOBAL("EnsembleDisagreementPenaltyScalePermille",100u); printf("%u [FILE]\n",c->disagreement_penalty_scale);
    c->disagreement_max_penalty=GET_GLOBAL("EnsembleDisagreementMaxPenaltyPermille",500u); printf("%u [FILE]\n",c->disagreement_max_penalty);
    c->l3_long_enabled=GET_GLOBAL("L3EnableLongTimescaleExpert",0u); printf("%u [FILE]\n",c->l3_long_enabled);
    c->long_alpha=(double)GET_GLOBAL("LongTimescaleAlphaPermille",25u)/1000.0; printf("%.3f [FILE]\n",c->long_alpha);
     c->ar2_alpha=(double)GET_GLOBAL("Ar2AlphaPermille",100u)/1000.0; printf("%.3f [FILE]\n",c->ar2_alpha);
    c->ar2_enabled=GET_GLOBAL("EnableAr2Prediction",0u); printf("%u [FILE]\n",c->ar2_enabled);
    c->pll_enabled=GET_GLOBAL("EnablePhaseLockedPrediction",0u); printf("%u [FILE]\n",c->pll_enabled);
    c->pll_frequency_alpha=GET_GLOBAL("PhasePllFrequencyAlphaPermille",50u); printf("%u [FILE]\n",c->pll_frequency_alpha);
    c->pll_phase_alpha=GET_GLOBAL("PhasePllPhaseAlphaPermille",200u); printf("%u [FILE]\n",c->pll_phase_alpha);
    c->pll_max_correction=GET_GLOBAL("PhasePllMaxCorrectionUs",2000u); printf("%u [FILE]\n",c->pll_max_correction);
    c->pll_min_samples=GET_GLOBAL("PhasePllMinSamples",24u); printf("%u [FILE]\n",c->pll_min_samples);
    c->l3_robust_enabled=GET_GLOBAL("EnableRobustStatistics",0u); printf("%u [FILE]\n",c->l3_robust_enabled);
    c->l3_best_override=GET_GLOBAL("L3EnableBestExpertOverride",0u); printf("%u [FILE]\n",c->l3_best_override);
    c->l3_cycle_enabled=GET_GLOBAL("L3EnableCycleExpert",0u); printf("%u [FILE]\n",c->l3_cycle_enabled);
    c->l3_fast_first8_fallback=GET("L3UseFastFirst8Fallback",0u); printf("%u [FILE]\n",c->l3_fast_first8_fallback);
    c->deadline_sigma_k_permille=GET_GLOBAL("L3DeadlineSigmaKPermille",0u); printf("%u [FILE]\n",c->deadline_sigma_k_permille);
    c->deadline_cv_reference_permille=GET_GLOBAL("L3DeadlineCvReferencePermille",88u); printf("%u [FILE]\n",c->deadline_cv_reference_permille);
    c->robust_window=GET_GLOBAL("RobustStatisticsWindowSamples",9u); printf("%u [FILE]\n",c->robust_window);
    c->robust_mad_pm=GET_GLOBAL("RobustOutlierMadMultiplierPermille",3500u); printf("%u [FILE]\n",c->robust_mad_pm);
#undef GET_GLOBAL
#undef GET
    if(c->max_interval<c->min_interval)c->max_interval=c->min_interval;
    if(c->fast_floor<c->alpha)c->fast_floor=c->alpha;
}

static double replay_median(double *values,uint32_t count)
{
    uint32_t i,j;
    for(i=1u;i<count;i++) {
        double value=values[i];
        j=i;
        while(j>0u && values[j-1u]>value) {
            values[j]=values[j-1u];
            j--;
        }
        values[j]=value;
    }
    if(count==0u)return 0.0;
    return (count&1u)?values[count/2u]:
        (values[count/2u-1u]+values[count/2u])*0.5;
}

static uint64_t replay_robust_clip(STATE *s,uint64_t sample,
                                   const CONFIG *c,int reset)
{
    double values[18],deviations[18],median,mad,radius,filtered;
    uint32_t i,window=c->robust_window,count;
    if(window<5u)window=5u;
    if(window>18u)window=18u;
    if(c->robust_mad_pm<1000u || c->robust_mad_pm>10000u)return sample;
    if(reset) {
        s->robust_count=0u;s->robust_next=0u;
        return sample;
    }
    count=s->robust_count;
    if(count>window || s->robust_next>=window) {
        count=0u;s->robust_count=0u;s->robust_next=0u;
    }
    filtered=(double)sample;
    if(count>=5u) {
        for(i=0u;i<count;i++)values[i]=(double)s->robust_history[i];
        median=replay_median(values,count);
        for(i=0u;i<count;i++)deviations[i]=fabs((double)s->robust_history[i]-median);
        mad=replay_median(deviations,count);
        radius=1.4826*mad*(double)c->robust_mad_pm/1000.0;
        if(radius<median*0.05)radius=median*0.05;
        if(radius<100.0)radius=100.0;
        if(filtered>median+radius)filtered=median+radius;
        else if(filtered<median-radius)filtered=median-radius;
    }
    s->robust_history[s->robust_next]=(sample>0xFFFFFFFFULL)?0xFFFFFFFFu:(uint32_t)sample;
    s->robust_next=(s->robust_next+1u)%window;
    if(s->robust_count<window)s->robust_count++;
    if(!WdnpGameBubbleMathValid(filtered) || filtered<1.0)return sample;
    return (uint64_t)filtered;
}

static double clamp_interval(double x, const CONFIG *c)
{
    if(!WdnpGameBubbleMathValid(x) || x<=0.0)x=(double)c->min_interval;
    if(x<(double)c->min_interval)x=(double)c->min_interval;
    if(x>(double)c->max_interval)x=(double)c->max_interval;
    return x;
}

static void replay_pll_clear(STATE *s)
{
    s->pll_period=s->pll_prediction=s->pll_error_ewma=0.0;
    s->pll_next_arrival=0u;
    s->pll_samples=s->pll_error_samples=0u;
}

/* Faithful replay mirror of npgb_phase_pll_update(): absolute-time phase
 * tracking, bounded frequency correction, and prediction-error EWMA. */
static double replay_pll_update(STATE *s,const CONFIG *c,uint64_t now_us,uint64_t delta_us)
{
    double fa=(double)c->pll_frequency_alpha/1000.0;
    double pa=(double)c->pll_phase_alpha/1000.0;
    double phase_error,correction,next_expected,interval,error;
    if(!c->pll_enabled || delta_us==0u || c->min_interval==0u ||
       c->max_interval<=c->min_interval)return 0.0;
    if(fa<0.001)fa=0.001;
    if(fa>0.5)fa=0.5;
    if(pa<0.001)pa=0.001;
    if(pa>1.0)pa=1.0;
    if(s->pll_samples==0u || s->pll_next_arrival==0u ||
       !WdnpGameBubbleMathValid(s->pll_period) || s->pll_period<=0.0) {
        s->pll_period=clamp_interval((double)delta_us,c);
        s->pll_next_arrival=now_us+(uint64_t)s->pll_period;
        s->pll_prediction=s->pll_period;s->pll_error_ewma=0.0;
        s->pll_samples=1u;s->pll_error_samples=0u;
        return s->pll_prediction;
    }
    if(s->pll_prediction>0.0 && WdnpGameBubbleMathValid(s->pll_prediction)) {
        error=fabs((double)delta_us-s->pll_prediction);
        s->pll_error_ewma=s->pll_error_samples==0u?error:
            (1.0-c->error_alpha)*s->pll_error_ewma+c->error_alpha*error;
        if(s->pll_error_samples<UINT32_MAX)s->pll_error_samples++;
    }
    phase_error=(double)now_us-(double)s->pll_next_arrival;
    if(!WdnpGameBubbleMathValid(phase_error) || fabs(phase_error)>s->pll_period*2.0) {
        s->pll_period=clamp_interval((double)delta_us,c);
        s->pll_next_arrival=now_us+(uint64_t)s->pll_period;
        s->pll_prediction=s->pll_period;s->pll_error_ewma=0.0;
        s->pll_samples=1u;s->pll_error_samples=0u;
        return s->pll_prediction;
    }
    s->pll_period+=fa*phase_error;
    s->pll_period=clamp_interval(s->pll_period,c);
    correction=pa*phase_error;
    if(correction>(double)c->pll_max_correction)correction=(double)c->pll_max_correction;
    if(correction<-(double)c->pll_max_correction)correction=-(double)c->pll_max_correction;
    if(correction>s->pll_period*0.5)correction=s->pll_period*0.5;
    if(correction< -s->pll_period*0.5)correction= -s->pll_period*0.5;
    next_expected=(double)s->pll_next_arrival+s->pll_period+correction;
    if(!WdnpGameBubbleMathValid(next_expected)||next_expected<=(double)now_us)
        next_expected=(double)now_us+s->pll_period;
    interval=clamp_interval(next_expected-(double)now_us,c);
    s->pll_next_arrival=now_us+(uint64_t)interval;
    s->pll_prediction=interval;
    if(s->pll_samples<UINT32_MAX)s->pll_samples++;
    return interval;
}

static void replay_ar2_observe(STATE *s, const CONFIG *c, uint64_t interval, int reset)
{
    double alpha,x1,x2,y,det,a1,a2,next;
    if(!c->ar2_enabled)return;
    if(reset) {
        s->ar2_prev1=s->ar2_prev2=0.0;
        s->ar2_xx11=s->ar2_xx22=s->ar2_xx12=0.0;
        s->ar2_xy1=s->ar2_xy2=0.0;
        s->ar2_prediction=s->ar2_error=0.0;
        s->ar2_samples=s->ar2_error_samples=0u;
        return;
    }
    alpha=c->ar2_alpha;if(alpha<=0.0 || alpha>1.0)alpha=0.1;
    if(s->ar2_prediction>0.0 && WdnpGameBubbleMathValid(s->ar2_prediction)) {
        double e=fabs((double)interval-s->ar2_prediction);
        s->ar2_error=s->ar2_error_samples==0u?e:(1.0-alpha)*s->ar2_error+alpha*e;
        if(s->ar2_error_samples<0xFFFFFFFFu)s->ar2_error_samples++;
    }
    if(s->ar2_prev1>0.0 && s->ar2_prev2>0.0) {
        x1=s->ar2_prev1;x2=s->ar2_prev2;y=(double)interval;
        s->ar2_xx11=(1.0-alpha)*s->ar2_xx11+alpha*x1*x1;
        s->ar2_xx22=(1.0-alpha)*s->ar2_xx22+alpha*x2*x2;
        s->ar2_xx12=(1.0-alpha)*s->ar2_xx12+alpha*x1*x2;
        s->ar2_xy1=(1.0-alpha)*s->ar2_xy1+alpha*x1*y;
        s->ar2_xy2=(1.0-alpha)*s->ar2_xy2+alpha*x2*y;
        if(s->ar2_samples<0xFFFFFFFFu)s->ar2_samples++;
    }
    s->ar2_prediction=0.0;
    det=s->ar2_xx11*s->ar2_xx22-s->ar2_xx12*s->ar2_xx12;
    if(s->ar2_samples>=2u && WdnpGameBubbleMathValid(det) && det>2.2204460492503131e-16) {
        a1=(s->ar2_xy1*s->ar2_xx22-s->ar2_xy2*s->ar2_xx12)/det;
        a2=(s->ar2_xy2*s->ar2_xx11-s->ar2_xy1*s->ar2_xx12)/det;
        next=a1*(double)interval+a2*s->ar2_prev1;
        if(WdnpGameBubbleMathValid(next) && next>0.0)s->ar2_prediction=clamp_interval(next,c);
    }
    s->ar2_prev2=s->ar2_prev1;s->ar2_prev1=(double)interval;
}
static double replay_ar2_expert(const STATE *s,const CONFIG *c)
{
    /* Production passes the raw AR2 forecast into Logic 3. The AR2 minimum
     * error-improvement/weight gates apply only to the incumbent blend; L3
     * independently scores/adopts this expert using its own prequential gates. */
    if(!c->ar2_enabled || !WdnpGameBubbleMathValid(s->ar2_prediction) ||
       s->ar2_prediction<=0.0)return 0.0;
    return clamp_interval(s->ar2_prediction,c);
}

static double incumbent_forecast(STATE *s, const CONFIG *c,
                                 double holt, double fast)
{
    double he,fe,wh,wf,denom;
    if(!WdnpGameBubbleHoltFastWeights(s->holt_error,s->fast_error,
        s->holt_error_n,s->fast_error_n,s->holt_hit_rate,s->fast_hit_rate,
        s->holt_hit_n,s->fast_hit_n,c->calibration_enabled,c->calibration_min,
        &he,&fe,&wh,&wf,&denom))
        return clamp_interval(holt,c);
    if(!WdnpGameBubbleMathValid(denom)||denom<=2.2250738585072014e-308)
        return clamp_interval(WdnpGameBubbleHoltFastFallback(
            holt,fast,he,fe),c);
    return clamp_interval(WdnpGameBubbleWeightedBlend(holt,fast,wh,wf),c);
}

static void score_previous(STATE *s, double interval,
                           int selector, int idle, const CONFIG *c)
{
    uint32_t i;
    double ae=0.0;
    if(s->pending_incumbent>0.0) {
        s->incumbent_mae_sum+=fabs(interval-s->pending_incumbent);
        if(s->incumbent_mae_samples<0xFFFFFFFFu)s->incumbent_mae_samples++;
    }
    {
        /* Logic 3's legacy confidence gate is scored against the incumbent,
         * not its own published candidate. Keep MAE/deadline scoring on the
         * actual published forecast. */
        double confidence_forecast=(selector==3 && s->pending_incumbent>0.0)?
            s->pending_incumbent:s->last_forecast_interval;
        if(confidence_forecast>0.0 && s->samples>=c->prediction_error_min) {
        ae=fabs(interval-confidence_forecast);
        if(s->prediction_errors==0u)s->prediction_error=ae;
        else s->prediction_error=(1.0-c->error_alpha)*s->prediction_error+
                                  c->error_alpha*ae;
        if(s->prediction_errors<0xFFFFFFFFu)s->prediction_errors++;
        }
    }

    /* Match production npgb_l3_score(): score the pending forecast in its
     * issuing regime on every arrival, including idle-gap outcomes. */
    if(selector==3) {
        if(s->pending_cap_valid) {
            double e70=fabs(interval-s->pending_cap70);
            double e100=fabs(interval-s->pending_cap100);
            s->cap_dilution_sum+=(e70-e100);
            s->cap_dilution_n++;
            if(fabs(s->pending_cap70-s->pending_cap100)>0.01)s->cap_changed_n++;
        }
        /* Match run_intervals() exactly: score the integer interval encoded
         * by the published deadline, not the pre-deadline double forecast. */
        double published_interval=(s->TxNextArrivalUs>s->last_arrival)?
            (double)(s->TxNextArrivalUs-s->last_arrival):0.0;
        double published_error=published_interval>0.0?
            fabs(interval-published_interval):0.0;
        if(published_interval>0.0) {
            if(s->pending_is_fallback) { s->fallback_abs_error+=published_error;s->fallback_error_n++; }
            else { s->blend_abs_error+=published_error;s->blend_error_n++; }
            if(s->pending_gate_blocked) { s->gate_blocked_abs_error+=published_error;s->gate_blocked_error_n++; }
            if(s->pending_first8) { s->first8_abs_error+=published_error;s->first8_error_n++; }
            if(s->pending_shadow>0.0) {
                double shadow_error=fabs(interval-s->pending_shadow);
                double published_minus_shadow=published_error-shadow_error;
                if(s->pending_is_fallback) {
                    s->fallback_shadow_delta+=published_minus_shadow;s->fallback_shadow_n++;
                    if(s->pending_first8) { s->fallback_first8_delta+=published_minus_shadow;s->fallback_first8_n++; }
                    else { s->fallback_nonfirst8_delta+=published_minus_shadow;s->fallback_nonfirst8_n++; }
                } else {
                    s->blend_shadow_delta+=published_minus_shadow;s->blend_shadow_n++;
                    if(s->pending_first8) { s->blend_first8_delta+=published_minus_shadow;s->blend_first8_n++; }
                    else { s->blend_nonfirst8_delta+=published_minus_shadow;s->blend_nonfirst8_n++; }
                }
                if(s->pending_first8) {
                    s->first8_shadow_delta+=published_minus_shadow;s->first8_shadow_n++;
                }
                if(s->pending_is_fallback) {
                    uint32_t bucket=s->pending_first8?0u:1u, ei;
                    for(ei=0u;ei<EXPERTS;ei++) {
                        if(s->pending[ei]>0.0 && WdnpGameBubbleMathValid(s->pending[ei])) {
                            s->fallback_expert_abs[bucket][ei]+=fabs(interval-s->pending[ei]);
                            s->fallback_expert_n[bucket][ei]++;
                        }
                    }
                }
            }
        }
        uint32_t sr=s->pending_regime<4u?s->pending_regime:0u;
        double score_alpha=(sr==1u || sr==2u)?0.35:(sr==3u?0.25:0.15);
        if(s->pending_shadow>0.0 && s->pending_incumbent>0.0) {
            double shadow_error=fabs(interval-s->pending_shadow);
            double incumbent_error=fabs(interval-s->pending_incumbent);
            if(incumbent_error>0.0) {
                if(shadow_error<incumbent_error) {
                    s->shadow_better_packets++;
                    s->regime_shadow_better[sr]++;
                } else if(shadow_error>incumbent_error) {
                    s->shadow_worse_packets++;
                    s->regime_shadow_worse[sr]++;
                } else s->shadow_tie_packets++;
                WdnpGameBubbleL3UpdateEvidenceStreaks(
                    s->pending_shadow,s->pending_incumbent,interval,
                    &s->regime_better_streak[sr],
                    &s->regime_worse_streak[sr]);
                s->better_streak=s->regime_better_streak[sr];
                s->worse_streak=s->regime_worse_streak[sr];
                if(s->better_streak>s->max_better_streak)s->max_better_streak=s->better_streak;
                if(s->worse_streak>s->max_worse_streak)s->max_worse_streak=s->worse_streak;
                if(!s->regime_using_incumbent[sr]) {
                    if(shadow_error<incumbent_error)s->override_correct++;
                    else if(shadow_error>incumbent_error)s->override_wrong++;
                }
            } else {
                s->regime_better_streak[sr]=s->regime_worse_streak[sr]=0u;
                s->better_streak=s->worse_streak=0u;
            }
            WdnpGameBubbleL3ScoreMeanLoss(s->pending_shadow,interval,
                &s->final_loss,&s->final_n);
            WdnpGameBubbleL3ScoreMeanLoss(s->pending_incumbent,interval,
                &s->incumbent_loss,&s->incumbent_n);
            WdnpGameBubbleL3ScoreMeanLoss(s->pending_shadow,interval,
                &s->regime_final_loss[sr],&s->regime_final_n[sr]);
            WdnpGameBubbleL3ScoreMeanLoss(s->pending_incumbent,interval,
                &s->regime_incumbent_loss[sr],&s->regime_incumbent_n[sr]);

            {
                double se=((double)interval+(double)c->spin_lead<s->pending_shadow)?1.0:0.0;
                double sl=((double)interval>s->pending_shadow+(double)c->miss_timeout)?1.0:0.0;
                double ie=((double)interval+(double)c->spin_lead<s->pending_incumbent)?1.0:0.0;
                double il=((double)interval>s->pending_incumbent+(double)c->miss_timeout)?1.0:0.0;
                if(s->safety_n[sr]==0u) {
                    s->shadow_early[sr]=se;s->shadow_late[sr]=sl;
                    s->incumbent_early[sr]=ie;s->incumbent_late[sr]=il;
                } else {
                    s->shadow_early[sr]=(1.0-score_alpha)*s->shadow_early[sr]+score_alpha*se;
                    s->shadow_late[sr]=(1.0-score_alpha)*s->shadow_late[sr]+score_alpha*sl;
                    s->incumbent_early[sr]=(1.0-score_alpha)*s->incumbent_early[sr]+score_alpha*ie;
                    s->incumbent_late[sr]=(1.0-score_alpha)*s->incumbent_late[sr]+score_alpha*il;
                }
                if(s->safety_n[sr]<0xFFFFFFFFu)s->safety_n[sr]++;
            }
            {
                double residual=interval-s->pending_shadow;
                const double residual_alpha=0.20;
                if(s->regime_residual_samples[sr]==0u) {
                    s->regime_residual_covariance[sr]=0.0;
                    s->regime_residual_variance[sr]=
                        s->regime_residual_previous[sr]*s->regime_residual_previous[sr];
                } else {
                    s->regime_residual_covariance[sr]=
                        (1.0-residual_alpha)*s->regime_residual_covariance[sr]+
                        residual_alpha*s->regime_residual_previous[sr]*residual;
                    s->regime_residual_variance[sr]=
                        (1.0-residual_alpha)*s->regime_residual_variance[sr]+
                        residual_alpha*s->regime_residual_previous[sr]*
                        s->regime_residual_previous[sr];
                }
                if(!isfinite(s->regime_residual_covariance[sr]) ||
                   !isfinite(s->regime_residual_variance[sr]) ||
                   s->regime_residual_variance[sr]<0.0) {
                    s->regime_residual_covariance[sr]=0.0;
                    s->regime_residual_variance[sr]=0.0;
                    s->regime_residual_samples[sr]=0u;
                }
                s->regime_residual_previous[sr]=residual;
                if(s->regime_residual_samples[sr]<0xFFFFFFFFu)
                    s->regime_residual_samples[sr]++;
            }
        } else {
            s->regime_better_streak[sr]=s->regime_worse_streak[sr]=0u;
            s->better_streak=s->worse_streak=0u;
        }
        for(i=0u;i<EXPERTS;i++) {
            if(s->pending[i]<=0.0)continue;
            WdnpGameBubbleL3ScoreMeanLoss(s->pending[i],interval,
                &s->expert_error[i],&s->expert_n[i]);
            WdnpGameBubbleL3ScoreMeanLoss(s->pending[i],interval,
                &s->regime_error[sr][i],&s->regime_n[sr][i]);
        }
    }

    /* Classify only after scoring, so the outcome is charged to the
     * forecast's pending regime rather than the new arrival's regime. */
    if(selector==3 && !idle) {
        double sigma=s->variance>0.0?sqrt(s->variance):0.0;
        double cv=s->level>1.0?sigma/s->level:0.0;
        double threshold=s->level*(double)c->change_point_relative/1000.0;
        double sigma_threshold=sigma*(double)c->change_point_sigma/1000.0;
        double deviation=fabs(interval-s->level);
        uint8_t candidate;
        if(sigma_threshold>threshold)threshold=sigma_threshold;
        if((double)c->change_point_absolute>threshold)threshold=(double)c->change_point_absolute;
        candidate=WdnpGameBubbleL3ClassifyRegime((uint64_t)interval,
            c->burst_threshold,s->burst_count,deviation,threshold,cv,
            (double)c->change_point_relative/1000.0);
        {
            uint8_t previous=s->regime;
            uint8_t next;
            if(previous==0u && candidate==2u &&
               deviation>2.5*threshold) {
                next=candidate;
                s->regime_streak=0u;
            } else next=WdnpGameBubbleL3AdvanceRegime(s->regime,candidate,&s->regime_streak);
            double alpha=(next==1u || next==2u)?0.25:0.12;
            if(previous<4u && next<4u) {
                uint32_t bucket=(s->regime_age<=1u)?0u:(s->regime_age<=3u)?1u:(s->regime_age<=7u)?2u:(s->regime_age<=15u)?3u:4u;
                if(s->regime_transitions[previous][next]<0xFFFFFFFFu)s->regime_transitions[previous][next]++;
                if(s->duration_transitions[previous][bucket][next]<0xFFFFFFFFu)s->duration_transitions[previous][bucket][next]++;
                if(s->previous_regime<4u && s->regime_transitions2[s->previous_regime][previous][next]<0xFFFFFFFFu)
                    s->regime_transitions2[s->previous_regime][previous][next]++;
            }
            s->previous_regime=previous;
            if(next==previous) { if(s->regime_age<0xFFFFFFFFu)s->regime_age++; }
            else { s->regime_age=1u; s->has_regime_switch=1u; }
            if(next<4u) {
                s->regime_mean[next]=(s->regime_mean_n[next]==0u)?interval:
                    (1.0-alpha)*s->regime_mean[next]+alpha*interval;
                if(!isfinite(s->regime_mean[next]))s->regime_mean[next]=interval;
                if(s->regime_mean_n[next]<0xFFFFFFFFu)s->regime_mean_n[next]++;
            }
            s->regime=next;
        }
    }
    if(selector==3) {
        if(interval>(double)c->max_interval) {
            for(i=0u;i<4u;i++)WdnpGameBubbleL3CycleReset(&s->cycle[i]);
            WdnpGameBubbleL3CycleReset(&s->cycle_global);
        } else if(interval>(double)c->idle_reset_ms*1000.0) {
            for(i=0u;i<4u;i++)WdnpGameBubbleL3CycleBreak(&s->cycle[i]);
            WdnpGameBubbleL3CycleObserveGap(&s->cycle_global,interval);
        } else {
            if(s->regime<4u)WdnpGameBubbleL3CycleObserve(&s->cycle[s->regime],interval,
                c->min_interval,c->max_interval);
            WdnpGameBubbleL3CycleObserve(&s->cycle_global,interval,
                c->min_interval,c->max_interval);
        }
    }
}

static void score_holt_fast_and_calibration(STATE *s,double interval,
                                             const CONFIG *c)
{
    if(s->pending[0]>0.0)
        WdnpGameBubbleL3ScoreRegimeLoss(s->pending[0],interval,c->error_alpha,
            &s->holt_error,&s->holt_error_n);
    if(s->pending[1]>0.0)
        WdnpGameBubbleL3ScoreRegimeLoss(s->pending[1],interval,c->error_alpha,
            &s->fast_error,&s->fast_error_n);
    {
        double calibration_forecast=s->pending_incumbent>0.0?
            s->pending_incumbent:s->last_forecast_interval;
        if(calibration_forecast>0.0)
        WdnpGameBubbleCalibrationUpdate(calibration_forecast,interval,
            c->calibration_floor,c->calibration_tolerance_pm,
            c->calibration_alpha_pm,&s->ensemble_hit_rate,&s->ensemble_hit_n);
    }
    if(s->pending[0]>0.0)
        WdnpGameBubbleCalibrationUpdate(s->pending[0],interval,
            c->calibration_floor,c->calibration_tolerance_pm,
            c->calibration_alpha_pm,&s->holt_hit_rate,&s->holt_hit_n);
    if(s->pending[1]>0.0)
        WdnpGameBubbleCalibrationUpdate(s->pending[1],interval,
            c->calibration_floor,c->calibration_tolerance_pm,
            c->calibration_alpha_pm,&s->fast_hit_rate,&s->fast_hit_n);
    {
        uint32_t i;
        for(i=0u;i<EXPERTS;i++)s->pending[i]=0.0;
    }
    s->pending_shadow=0.0;
    s->pending_incumbent=0.0;
}

static double replay_cycle_predict(const STATE *s,const CONFIG *c)
{
    if(!s || s->regime>=4u)return 0.0;
    {
        const WDNP_GB_L3_CYCLE_STATE *local_state=&s->cycle[s->regime];
        double gap=WdnpGameBubbleL3CycleGapPredict(&s->cycle_global,
            c->min_interval,c->max_interval);
        double local,pooled;
        if(gap>0.0)return gap;
        local=WdnpGameBubbleL3CyclePredict(local_state,c->min_interval,c->max_interval);
        pooled=WdnpGameBubbleL3CyclePredict(&s->cycle_global,c->min_interval,c->max_interval);
        if(local<=0.0)return pooled;
        if(pooled>0.0 && s->cycle_global.observations>local_state->observations)
            return pooled;
        return local;
    }
}

/* Diagnostic-only mirror of the production best-expert promotion gate.
 * Each rejection counter is independent (not first-failure-only), and this
 * function never changes the prediction or any gate input. */
static void replay_count_promotion_gate(STATE *s, const CONFIG *c,
                                        uint32_t r, int was_incumbent, int first8_now)
{
    int invalid, fail[9], any=0;
    double paired_stderr=0.0;
    uint32_t min_samples=r==2u?replay_tune_min_samples_r2:replay_tune_min_samples;
    if(!s || !c || r>=4u || !c->l3_best_override)return;
    if(s->paired_d_n[r]>1u)
        paired_stderr=sqrt((s->paired_d_m2[r]/(double)(s->paired_d_n[r]-1u))/
                           (double)s->paired_d_n[r]);
    invalid=!WdnpGameBubbleMathValid(s->regime_final_loss[r]) ||
        !WdnpGameBubbleMathValid(s->regime_incumbent_loss[r]) ||
        !WdnpGameBubbleMathValid(s->shadow_early[r]) ||
        !WdnpGameBubbleMathValid(s->incumbent_early[r]) ||
        !WdnpGameBubbleMathValid(s->shadow_late[r]) ||
        !WdnpGameBubbleMathValid(s->incumbent_late[r]) ||
        s->regime_final_loss[r]<0.0 || s->regime_incumbent_loss[r]<=0.0;
    fail[0]=invalid;
    fail[1]=s->regime_final_n[r]<min_samples;
    fail[2]=s->regime_incumbent_n[r]<min_samples;
    fail[3]=s->safety_n[r]<min_samples;
    fail[4]=s->paired_d_n[r]<min_samples;
    fail[5]=s->paired_d_mean[r]<=replay_tune_paired_z*paired_stderr;
    fail[6]=!invalid && s->shadow_early[r]>s->incumbent_early[r]+(r==2u?0.005:0.002);
    fail[7]=!invalid && s->shadow_late[r]>s->incumbent_late[r]+(r==2u?0.005:0.002);
    fail[8]=!invalid && s->regime_final_loss[r]>s->regime_incumbent_loss[r]*replay_tune_promotion_limit;
    s->gate_checks[r]++;
    if(was_incumbent)s->gate_was_incumbent[r]++;
    else s->gate_was_blend[r]++;
    {
        uint32_t bucket=first8_now?0u:1u;
        s->gate_bucket_checks[bucket]++;
        for(int i=0;i<9;i++) {
            if(fail[i]) {
                s->gate_reject[r][i]++;
                s->gate_bucket_reject[bucket][i]++;
                any=1;
            }
        }
    }
    if(!any)s->gate_pass[r]++;
    else s->gate_blocked_packets++;
}

static double replay_one(STATE *s, uint64_t arrival, int selector,
                         const CONFIG *c, METRICS *m)
{
    uint64_t delta, model_delta;
    int idle=0, change_point=0, first8_now=0, fast_fallback_override_now=0;
    uint64_t gate_blocked_before=0u;
    double holt,fast,incumbent,published,shadow=0.0,paired_stderr=0.0;
    double cap70=0.0,cap100=0.0,cap_next70[EXPERTS],cap_next100[EXPERTS],best_for_cap=0.0;
    int cap_override_active=0;
    double candidates[EXPERTS],next[EXPERTS];
    uint32_t i,confidence,confidence_before_guard,paired_samples;
    uint64_t old_deadline=s->TxEligibleDeadlineUs;
    if(s->last_arrival==0u) {
        s->last_arrival=arrival;
        return 0.0;
    }
    if(arrival<=s->last_arrival)return 0.0;
    delta=arrival-s->last_arrival;
    idle=WdnpGameBubbleIsIdleGap(delta,arrival,s->TxEligibleDeadlineUs,
                                  (uint64_t)c->idle_reset_ms*1000ULL);
    if(!idle && selector==3 && s->samples>=c->prediction_error_min &&
       delta>=(uint64_t)c->idle_reset_ms*1000ULL)idle=1;
    if(idle)s->production_idle_gaps++;
    if(m) {
        m->packets++;
        if(old_deadline==0u) {
            m->no_deadline++;
            if(s->last_no_deadline_reason<NO_DL_REASON_COUNT)
                m->no_deadline_reason[s->last_no_deadline_reason]++;
        }
        else {
            uint64_t lower=old_deadline>(uint64_t)c->spin_lead?
                           old_deadline-(uint64_t)c->spin_lead:0u;
            uint64_t upper=old_deadline+(uint64_t)c->miss_timeout;
            if(arrival>=lower && arrival<=upper)m->coverage++;
            else if(arrival<lower)m->early_miss++;
            else m->late_miss++;
        }
    }
    if(selector==3 && !idle && s->pending_shadow>0.0 &&
       s->last_arrival>0u && m) {
        uint64_t shadow_deadline=WdnpGameBubblePredictionDeadline(
            s->last_arrival,s->pending_shadow);
        uint64_t lower=shadow_deadline>(uint64_t)c->spin_lead?
            shadow_deadline-(uint64_t)c->spin_lead:0u;
        uint64_t upper=shadow_deadline+(uint64_t)c->miss_timeout;
        double ae=fabs((double)delta-s->pending_shadow);
        s->shadow_mae_sum+=ae;
        if(s->shadow_mae_samples<0xFFFFFFFFu)s->shadow_mae_samples++;
        s->shadow_packets++;
        if(arrival>=lower && arrival<=upper)s->shadow_coverage++;
        else if(arrival<lower)s->shadow_early_miss++;
        else s->shadow_late_miss++;
    }
    /* Paired d = incumbent absolute error - shadow absolute error.
     * Positive values mean the shadow forecast was better on this exact packet.
     * This is diagnostic only; it does not affect selection or promotion. */
    if(selector==3 && !idle && s->pending_shadow>0.0 &&
       s->pending_incumbent>0.0 && s->pending_regime<4u) {
        uint32_t r=s->pending_regime;
        double d=fabs((double)delta-s->pending_incumbent)-
                 fabs((double)delta-s->pending_shadow);
        uint32_t n=++s->paired_d_n[r];
        double change=d-s->paired_d_mean[r];
        s->paired_d_mean[r]+=change/(double)n;
        s->paired_d_m2[r]+=change*(d-s->paired_d_mean[r]);
    }
    score_previous(s,(double)delta,selector,idle,c);
    if(idle) {
        for(i=2u;i<EXPERTS;i++)s->pending[i]=0.0;
        s->pending_shadow=0.0;
    }
    if(delta<c->burst_threshold) {
        if(s->burst_count<c->burst_min)s->burst_count++;
    } else s->burst_count=0u;
    if(idle)s->burst_count=0u;
    change_point=idle;
    if(!change_point && c->change_point_enabled &&
       s->burst_count<c->burst_min) {
        change_point=WdnpGameBubbleChangePoint((double)delta,s->level,
            s->variance,c->change_point_min,c->change_point_relative,
            c->change_point_sigma,c->change_point_absolute,
            &s->shift_up,&s->shift_down);
    } else if(!change_point) {
        s->shift_up=s->shift_down=0u;
    }
    model_delta=idle?WdnpGameBubbleBoundIdleReseedInterval(delta,
        c->min_interval,c->max_interval):delta;
    if(change_point) {
        if(selector==3 && c->pll_enabled)replay_pll_clear(s);
        int seed_warm=(selector==3 && delta>=(uint64_t)c->idle_reset_ms*1000ULL && s->level>0.0);
        int preserve_warm=(selector==3 && s->warm_start_pending &&
                           delta<(uint64_t)c->idle_reset_ms*1000ULL);
        if(seed_warm) {
            model_delta=(uint64_t)clamp_interval(s->level,c);
            s->warm_start_pending=1u;
            s->warm_start_seed_count++;
        }
        if(preserve_warm)s->warm_start_preserve_count++;
        s->change_point_resets++;
        s->residual_previous=s->residual_covariance=s->residual_variance=0.0;
        s->residual_samples=0u;
        if(!preserve_warm) {
            s->level=(double)model_delta;
            s->fast_level=(double)model_delta;
            s->samples=seed_warm?1u:0u;
            s->fast_samples=seed_warm?1u:0u;
        }
        s->trend=0.0;s->variance=0.0;
        s->robust_count=0u;s->robust_next=0u;
        s->long_level=0.0;s->long_samples=0u;
        s->ar2_prev1=s->ar2_prev2=s->ar2_xx11=s->ar2_xx22=s->ar2_xx12=0.0;
        s->ar2_xy1=s->ar2_xy2=s->ar2_prediction=s->ar2_error=0.0;
        s->ar2_samples=s->ar2_error_samples=0u;
        s->holt_error=s->fast_error=0.0;
        s->holt_error_n=s->fast_error_n=0u;
        s->holt_hit_rate=s->fast_hit_rate=s->ensemble_hit_rate=0.0;
        s->holt_hit_n=s->fast_hit_n=s->ensemble_hit_n=0u;
        s->prediction_error=0.0;
        s->shift_up=s->shift_down=0u;
    }
    if(idle)s->regime_streak=0u;
    if(selector==3 && c->ar2_enabled)
        replay_ar2_observe(s,c,model_delta,change_point || idle || delta<c->burst_threshold || s->burst_count>=c->burst_min);
    if(selector==3 && c->l3_robust_enabled) {
        int reset_robust=change_point || s->burst_count>=c->burst_min;
        model_delta=replay_robust_clip(s,model_delta,c,reset_robust);
    }
    score_holt_fast_and_calibration(s,(double)delta,c);
    if(selector==3 && c->pll_enabled)replay_pll_update(s,c,arrival,delta);
    {
        double fast_alpha=c->fast_floor;
        if(fast_alpha<c->alpha)fast_alpha=c->alpha;
        WdnpGameBubbleFastStep(&s->fast_level,&s->fast_samples,
                               fast_alpha,model_delta);
    }
    WdnpGameBubbleHoltStep(&s->level,&s->trend,&s->variance,&s->samples,
        c->alpha,c->beta,c->variance_alpha,model_delta);
    if(selector==3 && s->warm_start_pending &&
       delta<(uint64_t)c->idle_reset_ms*1000ULL)s->warm_start_pending=0u;
    if(selector==3 && c->l3_long_enabled) {
        if(s->burst_count>=c->burst_min) {
            s->long_level=0.0;s->long_samples=0u;
        } else {
            if(s->long_samples==0u || !WdnpGameBubbleMathValid(s->long_level) ||
               s->long_level<=0.0)
                s->long_level=(double)model_delta;
            else
                s->long_level=c->long_alpha*(double)model_delta+
                    (1.0-c->long_alpha)*s->long_level;
            if(s->long_samples<0xFFFFFFFFu)s->long_samples++;
        }
    }
    holt=clamp_interval(s->level+s->trend,c);
    fast=clamp_interval(s->fast_level,c);
    incumbent=incumbent_forecast(s,c,holt,fast);
    published=incumbent;
    if(selector==3) {
        uint32_t active_regime=s->regime<4u?s->regime:0u;
        first8_now=(s->has_regime_switch && s->regime_age>0u && s->regime_age<=8u);
        if(first8_now)s->first8_regime_packets++;
        int was_using_incumbent=s->regime_using_incumbent[active_regime];
        gate_blocked_before=s->gate_blocked_packets;
        s->using_incumbent=was_using_incumbent;
        replay_count_promotion_gate(s,c,active_regime,was_using_incumbent,first8_now);
        candidates[0]=(replay_ablation_mask & REPLAY_ABLATE_HOLT)?0.0:holt;
        candidates[1]=(replay_ablation_mask & REPLAY_ABLATE_FAST)?0.0:fast;
        for(i=2;i<6;i++)candidates[i]=0.0;
        if(c->l3_long_enabled && s->regime==3u)candidates[2]=s->long_level;
        candidates[3]=((replay_ablation_mask & REPLAY_ABLATE_PLL)?0.0:s->pll_prediction);
        candidates[4]=replay_ar2_expert(s,c);
        candidates[5]=(!c->l3_cycle_enabled || (replay_ablation_mask & REPLAY_ABLATE_CYCLE))?0.0:replay_cycle_predict(s,c);
        candidates[6]=incumbent;
        paired_samples=s->paired_d_n[active_regime];
        if(paired_samples>1u)
            paired_stderr=sqrt((s->paired_d_m2[active_regime]/(double)(paired_samples-1u))/
                               (double)paired_samples);
        published=WdnpGameBubbleL3SelectPrediction(candidates,
            s->expert_error,s->expert_n,&s->regime_error[0][0],
            &s->regime_n[0][0],s->regime,c->min_interval,c->max_interval,
            next,incumbent,s->regime_final_loss[active_regime],
            s->regime_incumbent_loss[active_regime],
            s->regime_final_n[active_regime],s->regime_incumbent_n[active_regime],
            &s->regime_using_incumbent[active_regime],
            &s->regime_better_streak[active_regime],
            &s->regime_worse_streak[active_regime],&shadow,
            s->regime_shadow_better[active_regime],
            s->regime_shadow_worse[active_regime],
            s->shadow_early[active_regime],
            s->incumbent_early[active_regime],
            s->shadow_late[active_regime],
            s->incumbent_late[active_regime],
            s->safety_n[active_regime],
            s->paired_d_mean[active_regime],paired_stderr,paired_samples,
            c->l3_best_override ? 1 : 0);
        if(c->l3_best_override)
            cap_override_active=WdnpGameBubbleL3BestExpertOverride(candidates,
                s->expert_error,s->expert_n,&s->regime_error[0][0],
                &s->regime_n[0][0],s->regime,c->min_interval,c->max_interval,
                &best_for_cap);
        if(!cap_override_active) {
            cap70=WdnpGameBubbleL3BlendWithCap(candidates,s->expert_error,
                s->expert_n,&s->regime_error[0][0],&s->regime_n[0][0],
                s->regime,c->min_interval,c->max_interval,cap_next70,incumbent,replay_tune_expert_cap);
            cap100=WdnpGameBubbleL3BlendWithCap(candidates,s->expert_error,
                s->expert_n,&s->regime_error[0][0],&s->regime_n[0][0],
                s->regime,c->min_interval,c->max_interval,cap_next100,incumbent,1.0);
        }
        if(c->l3_best_override) {
            double best=0.0;
            if(WdnpGameBubbleL3BestExpertOverride(candidates,s->expert_error,
                s->expert_n,&s->regime_error[0][0],&s->regime_n[0][0],
                s->regime,c->min_interval,c->max_interval,&best)) {
                s->best_override_count++;
                if(candidates[5]>0.0 && fabs(best-candidates[5])<0.01)
                    s->cycle_best_override_count++;
                for(i=0u;i<EXPERTS;i++) if(candidates[i]>0.0 && fabs(best-candidates[i])<0.01) {
                    if(s->best_expert_choice[active_regime][i]<UINT64_MAX)
                        s->best_expert_choice[active_regime][i]++;
                    break;
                }
            }
        }
        s->using_incumbent=s->regime_using_incumbent[active_regime];
        s->better_streak=s->regime_better_streak[active_regime];
        s->worse_streak=s->regime_worse_streak[active_regime];
        /* Do not apply stationary residual correction while the cadence is
         * changing in transition regime 2. */
        if(!(replay_ablation_mask & REPLAY_ABLATE_RESIDUAL) && active_regime!=2u && shadow>0.0) {
            double corrected=WdnpGameBubbleL3ResidualCorrection(
                shadow,s->regime_residual_previous[active_regime],
                s->regime_residual_covariance[active_regime],
                s->regime_residual_variance[active_regime],
                s->regime_residual_samples[active_regime],
                c->min_interval,c->max_interval);
            if(fabs(corrected-shadow)>fabs(shadow)*replay_tune_residual_cap) corrected=shadow;
            shadow=corrected;
            if(!s->using_incumbent)published=corrected;
        }
        /* A1 counterfactual only: keep the production promotion gate intact,
         * but measure existing Fast as a first-eight fallback alternative. */
        if(c->l3_fast_first8_fallback && first8_now && s->using_incumbent && fast>0.0 &&
           !(replay_ablation_mask & REPLAY_ABLATE_FAST)) {
            published=fast;
            fast_fallback_override_now=1;
            s->fast_fallback_override_packets++;
        }
        if(was_using_incumbent && !s->using_incumbent)s->latch_promotions++;
        if(!was_using_incumbent && s->using_incumbent)s->latch_demotions++;
        for(i=0;i<EXPERTS;i++)s->pending[i]=next[i];
        s->pending_shadow=shadow;
        s->pending_incumbent=incumbent;
        s->pending_regime=s->regime;
        s->pending_cap_valid=(uint8_t)(!cap_override_active && cap70>0.0 && cap100>0.0);
        s->pending_cap70=cap70;s->pending_cap100=cap100;
        s->pending_is_fallback=(uint8_t)(s->using_incumbent!=0);
        s->pending_gate_blocked=(uint8_t)(s->gate_blocked_packets>gate_blocked_before);
        s->pending_first8=(uint8_t)(first8_now!=0);
    } else {
        s->pending[0]=holt;s->pending[1]=fast;s->pending[6]=incumbent;
    }
    s->pending_incumbent=incumbent;
    if(selector==3) {
        if(s->using_incumbent && !fast_fallback_override_now)s->fallback_packets++;
        else s->alternate_published_packets++;
    }
    confidence=WdnpGameBubbleConfidence(s->level,s->variance,
        s->prediction_error,s->prediction_errors,c->confidence_error_min);
    if(c->calibration_enabled)
        confidence=WdnpGameBubbleApplyCalibrationConfidence(confidence,
            s->ensemble_hit_rate,s->ensemble_hit_n,c->calibration_min,
            (int)c->wilson_enabled,c->wilson_min_samples,
            c->wilson_z_permille,c->calibration_alpha_pm);
    confidence_before_guard=confidence;
    if(c->disagreement_enabled) {
        double values[4]={holt,fast,0.0,0.0};
        uint32_t samples[4]={s->holt_error_n,s->fast_error_n,0u,0u};
        confidence=WdnpGameBubbleApplyDisagreementGuard(confidence,values,
            samples,c->disagreement_min_samples,c->disagreement_min_spread,
            c->disagreement_penalty_scale,c->disagreement_max_penalty);
    }
    s->last_confidence=confidence;
    {
        uint32_t min_confidence=c->min_confidence;
        if(s->prediction_error>5000.0 && min_confidence>15u)
            min_confidence=15u;
        else if(s->prediction_error>2000.0 && min_confidence>30u)
            min_confidence=30u;
        s->TxNextArrivalUs=WdnpGameBubblePredictionDeadline(arrival,published);
        s->TxConfidencePct=confidence;
        s->TxEligibleDeadlineUs=(s->samples>=c->confidence_samples &&
                     s->TxConfidencePct!=0u &&
                     s->TxConfidencePct>=min_confidence)?
            s->TxNextArrivalUs:0u;
        /* Shift only the eligibility deadline, never the forecast used for
         * MAE. sigma_hat is the existing online residual standard deviation
         * for the active regime; k=0 is the frozen baseline. */
        if(s->TxEligibleDeadlineUs!=0u && replay_deadline_k_permille!=0u &&
           s->regime<4u && s->regime_residual_samples[s->regime]>=4u &&
           s->regime_mean_n[s->regime]!=0u && s->regime_mean[s->regime]>0.0 &&
           isfinite(s->regime_residual_variance[s->regime]) &&
           s->regime_residual_variance[s->regime]>0.0) {
            double sigma_hat=sqrt(s->regime_residual_variance[s->regime]);
            double cv=sigma_hat/s->regime_mean[s->regime];
            double cv_reference=(double)c->deadline_cv_reference_permille/1000.0;
            double cv_scale=cv_reference>0.0?cv/cv_reference:0.0;
            double effective_k,shift;
            uint64_t shift_us;
            if(cv_scale>1.0)cv_scale=1.0;
            if(cv_scale<0.0)cv_scale=0.0;
            effective_k=(double)replay_deadline_k_permille*cv_scale;
            shift=sigma_hat*effective_k/1000.0;
            shift_us=(shift>=(double)UINT64_MAX)?UINT64_MAX:(uint64_t)shift;
            s->TxEligibleDeadlineUs=(s->TxEligibleDeadlineUs>shift_us)?
                s->TxEligibleDeadlineUs-shift_us:s->last_arrival+1u;
        }
        s->last_no_deadline_reason=NO_DL_OTHER;
        if(s->TxEligibleDeadlineUs==0u) {
            if(idle || change_point) s->last_no_deadline_reason=NO_DL_IDLE_RESET;
            else if(s->samples<c->confidence_samples)
                s->last_no_deadline_reason=NO_DL_CONFIDENCE_SAMPLES;
            else if(s->samples<c->prediction_error_min)
                s->last_no_deadline_reason=NO_DL_PREDICTION_ERROR_MIN;
            else if(s->prediction_errors<c->confidence_error_min)
                s->last_no_deadline_reason=NO_DL_CONFIDENCE_ERROR_SAMPLES;
            else if(confidence_before_guard>=min_confidence &&
                    confidence<min_confidence)
                s->last_no_deadline_reason=NO_DL_DISAGREEMENT_GUARD;
            else if(published<(double)c->min_interval ||
                    published>(double)c->max_interval)
                s->last_no_deadline_reason=NO_DL_INTERVAL_RANGE;
            else if(confidence<min_confidence)
                s->last_no_deadline_reason=NO_DL_LOW_CONFIDENCE;
        }
    }
    s->last_forecast_interval=published;
    s->last_arrival=arrival;
    if(m && s->last_forecast_interval>0.0) {
        /* MAE is scored at the next arrival from the prior published forecast. */
    }
    return published;
}

static METRICS run_intervals(const char *name, const uint64_t *intervals,
                             uint32_t n, int selector, const CONFIG *c)
{
    STATE s;
    METRICS m;
    uint64_t now=1000000u;
    uint64_t forecast_hash=1469598103934665603ULL;
    double mae_sum=0.0, idle_mae_sum=0.0, non_idle_mae_sum=0.0, post_idle_mae_sum=0.0;
    uint32_t mae_n=0u, idle_mae_n=0u, non_idle_mae_n=0u, post_idle_n=0u, post_idle_remaining=0u,i;
    memset(&s,0,sizeof(s));memset(&m,0,sizeof(m));s.previous_regime=0xFFu;m.name=name;
    s.using_incumbent=(selector==3)?1:0;for(i=0u;i<4u;i++)s.regime_using_incumbent[i]=(selector==3)?1:0;
    for(i=0;i<n;i++) {
        uint64_t prior_arrival=s.last_arrival;
        uint64_t prior_next=s.TxNextArrivalUs;
        int idle_gap=0;
        double published_forecast;
        uint64_t forecast_bits;
        now+=intervals[i];
        if(prior_arrival>0u && prior_next>prior_arrival)
            idle_gap=intervals[i]>=(uint64_t)c->idle_reset_ms*1000ULL;
        replay_one(&s,now,selector,c,&m);
        published_forecast=s.last_forecast_interval;
        memcpy(&forecast_bits,&published_forecast,sizeof(forecast_bits));
        forecast_hash^=forecast_bits;
        forecast_hash*=1099511628211ULL;
        forecast_hash^=s.TxNextArrivalUs;
        forecast_hash*=1099511628211ULL;
        forecast_hash^=s.TxEligibleDeadlineUs;
        forecast_hash*=1099511628211ULL;
        if(prior_arrival>0u && prior_next>prior_arrival) {
            double predicted_interval=(double)(prior_next-prior_arrival);
            double ae=fabs((double)intervals[i]-predicted_interval);
            mae_sum+=ae; mae_n++;
            if(idle_gap) { idle_mae_sum+=ae; idle_mae_n++; }
            else { non_idle_mae_sum+=ae; non_idle_mae_n++; }
            if(post_idle_remaining>0u) { post_idle_mae_sum+=ae;post_idle_n++;post_idle_remaining--; }
        }
        if(intervals[i]>=(uint64_t)c->idle_reset_ms*1000ULL)post_idle_remaining=replay_tune_post_gap_age;
    }
    m.mae=mae_n?mae_sum/(double)mae_n:0.0;
    m.idle_gap_mae=idle_mae_n?idle_mae_sum/(double)idle_mae_n:0.0;
    m.non_idle_mae=non_idle_mae_n?non_idle_mae_sum/(double)non_idle_mae_n:0.0;
    m.idle_gap_samples=idle_mae_n; m.non_idle_samples=non_idle_mae_n;
    m.post_idle_mae=post_idle_n?post_idle_mae_sum/(double)post_idle_n:0.0;
    m.post_idle_samples=post_idle_n;
    m.forecast_hash=forecast_hash;
    m.production_idle_gaps=s.production_idle_gaps;
    m.change_point_resets=s.change_point_resets;
    m.warm_start_seed_count=s.warm_start_seed_count;
    m.warm_start_preserve_count=s.warm_start_preserve_count;
    for(i=0u;i<4u;i++) {
        m.paired_d_n[i]=s.paired_d_n[i];
        m.paired_d_mean[i]=s.paired_d_mean[i];
        m.paired_d_stderr[i]=s.paired_d_n[i]>1u?
            sqrt((s.paired_d_m2[i]/(double)(s.paired_d_n[i]-1u))/
                 (double)s.paired_d_n[i]):0.0;
    }
    m.fallback_count=s.fallback_packets;
    m.alternate_published_count=s.alternate_published_packets;
    m.fast_fallback_override_count=s.fast_fallback_override_packets;
    m.gate_blocked_count=s.gate_blocked_packets;
    m.first8_regime_count=s.first8_regime_packets;
    m.production_idle_gaps=s.production_idle_gaps;m.change_point_resets=s.change_point_resets;
    m.cap_dilution_sum=s.cap_dilution_sum;
    m.cap_dilution_n=s.cap_dilution_n;m.cap_changed_n=s.cap_changed_n;
    m.fallback_abs_error=s.fallback_abs_error;m.fallback_error_n=s.fallback_error_n;
    m.blend_abs_error=s.blend_abs_error;m.blend_error_n=s.blend_error_n;
    m.gate_blocked_abs_error=s.gate_blocked_abs_error;m.gate_blocked_error_n=s.gate_blocked_error_n;
    m.first8_abs_error=s.first8_abs_error;m.first8_error_n=s.first8_error_n;
    m.fallback_shadow_delta=s.fallback_shadow_delta;m.fallback_shadow_n=s.fallback_shadow_n;
    m.blend_shadow_delta=s.blend_shadow_delta;m.blend_shadow_n=s.blend_shadow_n;
    m.first8_shadow_delta=s.first8_shadow_delta;m.first8_shadow_n=s.first8_shadow_n;
    m.fallback_first8_delta=s.fallback_first8_delta;m.fallback_first8_n=s.fallback_first8_n;
    m.fallback_nonfirst8_delta=s.fallback_nonfirst8_delta;m.fallback_nonfirst8_n=s.fallback_nonfirst8_n;
    m.blend_first8_delta=s.blend_first8_delta;m.blend_first8_n=s.blend_first8_n;
    m.blend_nonfirst8_delta=s.blend_nonfirst8_delta;m.blend_nonfirst8_n=s.blend_nonfirst8_n;
     memcpy(m.fallback_expert_abs,s.fallback_expert_abs,sizeof(m.fallback_expert_abs));
     memcpy(m.fallback_expert_n,s.fallback_expert_n,sizeof(m.fallback_expert_n));
    m.idle_gap_mae_contribution=mae_n?idle_mae_sum/(double)mae_n:0.0;
    m.non_idle_mae_contribution=mae_n?non_idle_mae_sum/(double)mae_n:0.0;
    m.final_loss=s.final_loss;m.incumbent_loss=s.incumbent_loss;
    m.final_samples=s.final_n;m.incumbent_samples=s.incumbent_n;
    m.better_streak=s.better_streak;m.worse_streak=s.worse_streak;
    m.max_better_streak=s.max_better_streak;m.max_worse_streak=s.max_worse_streak;
    m.shadow_better_packets=s.shadow_better_packets;m.shadow_worse_packets=s.shadow_worse_packets;
    m.shadow_tie_packets=s.shadow_tie_packets;m.override_correct=s.override_correct;
    m.override_wrong=s.override_wrong;m.latch_promotions=s.latch_promotions;
    m.latch_demotions=s.latch_demotions;
    m.using_incumbent=s.using_incumbent;
    m.best_override_count=s.best_override_count;m.cycle_best_override_count=s.cycle_best_override_count;
    memcpy(m.gate_checks,s.gate_checks,sizeof(m.gate_checks));
    memcpy(m.gate_pass,s.gate_pass,sizeof(m.gate_pass));
    memcpy(m.gate_was_incumbent,s.gate_was_incumbent,sizeof(m.gate_was_incumbent));
    memcpy(m.gate_was_blend,s.gate_was_blend,sizeof(m.gate_was_blend));
    memcpy(m.gate_reject,s.gate_reject,sizeof(m.gate_reject));
    memcpy(m.gate_bucket_checks,s.gate_bucket_checks,sizeof(m.gate_bucket_checks));
    memcpy(m.gate_bucket_reject,s.gate_bucket_reject,sizeof(m.gate_bucket_reject));
    for(i=0u;i<4u;i++){
        uint32_t e;
        m.cycle_obs[i]=s.cycle[i].observations;m.cycle_pos[i]=s.cycle[i].positive_samples;m.cycle_neg[i]=s.cycle[i].negative_samples;
        m.cycle_regime_mae[i]=s.regime_n[i][5]?s.regime_error[i][5]:0.0;m.cycle_regime_samples[i]=s.regime_n[i][5];
        for(e=0u;e<EXPERTS;e++) {
            m.regime_expert_mae[i][e]=s.regime_n[i][e]?s.regime_error[i][e]:0.0;
            m.regime_expert_samples[i][e]=s.regime_n[i][e];
            m.best_expert_choice[i][e]=s.best_expert_choice[i][e];
        }
    }
    for(i=0u;i<EXPERTS;i++) {
        m.expert_mae[i]=s.expert_n[i]?s.expert_error[i]:0.0;
        m.expert_samples[i]=s.expert_n[i];
    }
    m.incumbent_mae=s.incumbent_mae_samples?
        s.incumbent_mae_sum/(double)s.incumbent_mae_samples:0.0;
    m.shadow_mae=s.shadow_mae_samples?
        s.shadow_mae_sum/(double)s.shadow_mae_samples:0.0;
    if(s.shadow_packets) {
        m.shadow_coverage=100.0*(double)s.shadow_coverage/(double)s.shadow_packets;
        m.shadow_early_miss=100.0*(double)s.shadow_early_miss/(double)s.shadow_packets;
        m.shadow_late_miss=100.0*(double)s.shadow_late_miss/(double)s.shadow_packets;
    }
    if(m.packets) {
        m.coverage=100.0*m.coverage/(double)m.packets;
        m.no_deadline=100.0*m.no_deadline/(double)m.packets;
        m.early_miss=100.0*m.early_miss/(double)m.packets;
        m.late_miss=100.0*m.late_miss/(double)m.packets;
    }
    if(replay_deadline_k_permille!=0u) {
        for(i=0u;i<4u;i++) {
            if(s.regime_residual_samples[i]>=4u &&
               s.regime_mean_n[i]!=0u && s.regime_mean[i]>0.0 &&
               isfinite(s.regime_residual_variance[i]) &&
               s.regime_residual_variance[i]>0.0) {
                double sigma=sqrt(s.regime_residual_variance[i]);
                printf("DEADLINE_CV k=%u scenario=%s regime=%u samples=%u sigma=%.3f mean_interval=%.3f cv=%.6f\n",
                    replay_deadline_k_permille,name,i,
                    s.regime_residual_samples[i],sigma,
                    s.regime_mean[i],sigma/s.regime_mean[i]);
            }
        }
    }
    return m;
}

static uint64_t synthetic_interval(const char *name,uint32_t i)
{
    uint32_t p=i%128u;
    if(strcmp(name,"stable-jitter")==0)
        return (uint64_t)(15625+(int)((i*37u)%301u)-150);
    if(strcmp(name,"random-jitter")==0) {
        uint32_t x=i*1664525u+1013904223u;
        return 13000u+(uint64_t)(x%5001u);
    }
    if(strcmp(name,"burst-entry-exit")==0) {
        if(p>=32u&&p<64u)return 8500u+(uint64_t)((i*53u)%700u);
        if(p>=64u&&p<96u)return 19000u+(uint64_t)((i*29u)%900u);
        return (uint64_t)(15625+(int)((i*31u)%401u)-200);
    }
    if(strcmp(name,"idle-to-burst")==0) {
        if(p<24u)return 15625u;
        if(p==24u)return 500001u;
        return 9000u+(uint64_t)((i*17u)%500u);
    }
    return (uint64_t)(15625+(int)((i*7919u)%5001u)-2500);
}

static int load_csv(const char *path,uint64_t *tx,uint32_t *ntx,
                    uint64_t *rx,uint32_t *nrx)
{
    FILE *fp=fopen(path,"r");
    char line[512],*p;
    if(!fp)return 0;
    while(fgets(line,sizeof(line),fp)) {
        char *comma,*endptr,*dir_text,*trace;
        unsigned long long parsed;
        p=trim(line);
        if(!*p || *p=='#' || strstr(p,"timestamp_us")==p)continue;
        trace=strstr(p,"GB_TRACE,");
        if(trace) {
            char *arrival,*direction;
            p=trace+9;
            arrival=strstr(p,"arrival_us=");
            if(!arrival){fclose(fp);return 0;}
            arrival+=11;
            comma=strchr(arrival,',');
            if(!comma){fclose(fp);return 0;}
            *comma=0;
            parsed=strtoull(arrival,&endptr,10);
            if(endptr==arrival || *trim(endptr)!=0){fclose(fp);return 0;}
            direction=strstr(comma+1,"direction=");
            if(!direction){fclose(fp);return 0;}
            dir_text=direction+10;
            comma=strchr(dir_text,',');
            if(comma)*comma=0;
            dir_text=trim(dir_text);
        } else {
            comma=strchr(p,',');
            if(!comma)continue; /* Ignore unrelated logger lines in a capture. */
            *comma=0;
            parsed=strtoull(trim(p),&endptr,10);
            if(endptr==trim(p) || *trim(endptr)!=0)continue;
            dir_text=trim(comma+1);
            comma=strchr(dir_text,',');
            if(comma)*comma=0;
        }
        if(iequals(dir_text,"outbound") || iequals(dir_text,"tx")) {
            if(*ntx>=MAX_TRACE){fclose(fp);return 0;}
            tx[(*ntx)++]=(uint64_t)parsed;
        } else if(iequals(dir_text,"inbound") || iequals(dir_text,"rx")) {
            if(*nrx>=MAX_TRACE){fclose(fp);return 0;}
            rx[(*nrx)++]=(uint64_t)parsed;
        } else if(trace) { fclose(fp);return 0; }
        /* Ignore non-CSV log records while scanning a mixed capture log. */
    }
    fclose(fp);
    return 1;
}

static METRICS run_timestamps(const char *name,const uint64_t *timestamps,
                              uint32_t n,int selector,const CONFIG *c)
{
    STATE s;
    METRICS m;
    double mae_sum=0.0, idle_mae_sum=0.0, non_idle_mae_sum=0.0;
    uint32_t mae_n=0u, idle_mae_n=0u, non_idle_mae_n=0u,i;
    memset(&s,0,sizeof(s));memset(&m,0,sizeof(m));m.name=name;
    s.using_incumbent=(selector==3)?1:0;for(i=0u;i<4u;i++)s.regime_using_incumbent[i]=(selector==3)?1:0;
    for(i=0;i<n;i++) {
        uint64_t prior_arrival=s.last_arrival;
        uint64_t prior_next=s.TxNextArrivalUs;
        if(prior_arrival && timestamps[i]>prior_arrival &&
           prior_next>prior_arrival) {
            double delta=(double)(timestamps[i]-prior_arrival);
            double predicted_interval=(double)(prior_next-prior_arrival);
            double ae=fabs(delta-predicted_interval);
            int idle_gap=(uint64_t)delta>=(uint64_t)c->idle_reset_ms*1000ULL;
            mae_sum+=ae; mae_n++;
            if(idle_gap) { idle_mae_sum+=ae; idle_mae_n++; }
            else { non_idle_mae_sum+=ae; non_idle_mae_n++; }
        }
        replay_one(&s,timestamps[i],selector,c,&m);
    }
    m.mae=mae_n?mae_sum/(double)mae_n:0.0;
    m.idle_gap_mae=idle_mae_n?idle_mae_sum/(double)idle_mae_n:0.0;
    m.non_idle_mae=non_idle_mae_n?non_idle_mae_sum/(double)non_idle_mae_n:0.0;
    m.idle_gap_samples=idle_mae_n; m.non_idle_samples=non_idle_mae_n;
    for(i=0u;i<4u;i++) {
        m.paired_d_n[i]=s.paired_d_n[i];
        m.paired_d_mean[i]=s.paired_d_mean[i];
        m.paired_d_stderr[i]=s.paired_d_n[i]>1u?
            sqrt((s.paired_d_m2[i]/(double)(s.paired_d_n[i]-1u))/
                 (double)s.paired_d_n[i]):0.0;
    }
    m.fallback_count=s.fallback_packets;
    m.alternate_published_count=s.alternate_published_packets;
    m.fast_fallback_override_count=s.fast_fallback_override_packets;
    m.gate_blocked_count=s.gate_blocked_packets;
    m.first8_regime_count=s.first8_regime_packets;
    m.production_idle_gaps=s.production_idle_gaps;m.change_point_resets=s.change_point_resets;
    m.cap_dilution_sum=s.cap_dilution_sum;
    m.cap_dilution_n=s.cap_dilution_n;m.cap_changed_n=s.cap_changed_n;
    m.idle_gap_mae_contribution=mae_n?idle_mae_sum/(double)mae_n:0.0;
    m.non_idle_mae_contribution=mae_n?non_idle_mae_sum/(double)mae_n:0.0;
    m.better_streak=s.better_streak;m.worse_streak=s.worse_streak;
    m.max_better_streak=s.max_better_streak;m.max_worse_streak=s.max_worse_streak;
    m.shadow_better_packets=s.shadow_better_packets;m.shadow_worse_packets=s.shadow_worse_packets;
    m.shadow_tie_packets=s.shadow_tie_packets;m.override_correct=s.override_correct;
    m.override_wrong=s.override_wrong;m.latch_promotions=s.latch_promotions;
    m.latch_demotions=s.latch_demotions;m.using_incumbent=s.using_incumbent;
    m.final_loss=s.final_loss;m.incumbent_loss=s.incumbent_loss;
    m.final_samples=s.final_n;m.incumbent_samples=s.incumbent_n;
    m.incumbent_mae=s.incumbent_mae_samples?
        s.incumbent_mae_sum/(double)s.incumbent_mae_samples:0.0;
    if(m.packets) {
        m.coverage=100.0*m.coverage/(double)m.packets;
        m.no_deadline=100.0*m.no_deadline/(double)m.packets;
        m.early_miss=100.0*m.early_miss/(double)m.packets;
        m.late_miss=100.0*m.late_miss/(double)m.packets;
    }
    return m;
}

static int safety_failed;

static void print_fallback_expert_attribution(const char *trace,const char *direction,const METRICS *m)
{
    static const char *names[EXPERTS]={"holt","fast","long","pll","ar2","cycle","incumbent"};
    uint32_t bucket,i;
    for(bucket=0u;bucket<2u;bucket++) {
        printf("FALLBACK_EXPERT trace=%s direction=%s bucket=%s",
            trace,direction,bucket==0u?"first8":"after_first8");
        for(i=0u;i<EXPERTS;i++) {
            double mae=m->fallback_expert_n[bucket][i]?
                m->fallback_expert_abs[bucket][i]/(double)m->fallback_expert_n[bucket][i]:0.0;
            printf(" %s=%.2f(n=%llu)",names[i],mae,
                (unsigned long long)m->fallback_expert_n[bucket][i]);
        }
        printf("\n");
    }
}

static void print_promotion_gate(const char *trace, const char *direction,
                                  const METRICS *m)
{
    static const char *names[9]={
        "invalid","blend_samples<min","incumbent_samples<min",
        "safety_samples<min","paired_samples<min","paired_mean<=1.0*stderr",
        "early_risk","late_risk","blend_MAE>incumbent*0.90"
    };
    uint32_t r,i;
    if(!m)return;
    for(r=0u;r<4u;r++) {
        if(!m->gate_checks[r])continue;
        printf("GATE %-18s %-5s regime=%u checks=%llu pass=%llu incumbent_calls=%llu blend_calls=%llu",
            trace,direction,r,(unsigned long long)m->gate_checks[r],
            (unsigned long long)m->gate_pass[r],
            (unsigned long long)m->gate_was_incumbent[r],
            (unsigned long long)m->gate_was_blend[r]);
        for(i=0u;i<9u;i++)
            printf(" %s=%llu",names[i],(unsigned long long)m->gate_reject[r][i]);
        printf("\\n");
    }
    for(i=0u;i<2u;i++) {
        uint32_t j;
        printf("GATE_BUCKET %-18s %-5s bucket=%s checks=%llu",
            trace,direction,i==0u?"first8":"after_first8",
            (unsigned long long)m->gate_bucket_checks[i]);
        for(j=0u;j<9u;j++)
            printf(" %s=%llu",names[j],(unsigned long long)m->gate_bucket_reject[i][j]);
        printf("\\n");
    }
}

static void print_pair(const char *trace,METRICS a,METRICS b)
{
    printf("%-20s L1_MAE=%9.2f L3_MAE=%9.2f L1_cov=%6.2f%% L3_cov=%6.2f%% "
           "L1_no_deadline=%6.2f%% L3_no_deadline=%6.2f%% "
           "L1_early=%6.2f%% L1_late=%6.2f%% L3_early=%6.2f%% L3_late=%6.2f%% "
           "fallback_packets=%llu L3_alternate_forecast_packets=%llu fast_fallback_override=%llu loss=%.2f/%.2f samples=%u/%u incumbent_MAE=%.2f shadow_MAE=%.2f shadow_cov=%.2f%% shadow_early=%.2f%% shadow_late=%.2f%% streak=%u/%u max_streak=%u/%u shadow_cmp=%llu/%llu/%llu override_correct/wrong=%llu/%llu latch_up/down=%llu/%llu latch=%s\n",
        trace,a.mae,b.mae,a.coverage,b.coverage,a.no_deadline,b.no_deadline,
        a.early_miss,a.late_miss,b.early_miss,b.late_miss,
        (unsigned long long)b.fallback_count,(unsigned long long)b.alternate_published_count,
        (unsigned long long)b.fast_fallback_override_count,b.final_loss,b.incumbent_loss,
        b.final_samples,b.incumbent_samples,b.incumbent_mae,b.shadow_mae,b.shadow_coverage,
        b.shadow_early_miss,b.shadow_late_miss,b.better_streak,b.worse_streak,
        b.max_better_streak,b.max_worse_streak,(unsigned long long)b.shadow_better_packets,
        (unsigned long long)b.shadow_worse_packets,(unsigned long long)b.shadow_tie_packets,
        (unsigned long long)b.override_correct,(unsigned long long)b.override_wrong,
        (unsigned long long)b.latch_promotions,(unsigned long long)b.latch_demotions,b.using_incumbent?"INCUMBENT":"BLEND");
    printf("  MAE split idle-gap L1=%.2f(n=%u) L3=%.2f(n=%u); non-idle L1=%.2f(n=%u) L3=%.2f(n=%u)\n",
        a.idle_gap_mae,a.idle_gap_samples,b.idle_gap_mae,b.idle_gap_samples,
        a.non_idle_mae,a.non_idle_samples,b.non_idle_mae,b.non_idle_samples);
    printf("  MAE contribution L1 idle=%.2f + non_idle=%.2f = %.2f; L3 idle=%.2f + non_idle=%.2f = %.2f\n",
        a.idle_gap_mae_contribution,a.non_idle_mae_contribution,a.mae,
        b.idle_gap_mae_contribution,b.non_idle_mae_contribution,b.mae);
    printf("  POST_IDLE_FIRST8 L1=%.2f(n=%u) L3=%.2f(n=%u) L3_production_idle_gaps=%llu change_point_resets=%llu\n",
        a.post_idle_mae,a.post_idle_samples,b.post_idle_mae,b.post_idle_samples,
        (unsigned long long)b.production_idle_gaps,(unsigned long long)b.change_point_resets);
    printf("  L3_WARM_START seed_events=%u preserve_first_post_gap=%u\n",
        b.warm_start_seed_count,b.warm_start_preserve_count);
    printf("  L3 decision packets incumbent_fallback=%llu own_blend=%llu gate_blocked=%llu first8_after_regime_switch=%llu\n",
        (unsigned long long)b.fallback_count,(unsigned long long)b.alternate_published_count,
        (unsigned long long)b.gate_blocked_count,(unsigned long long)b.first8_regime_count);
    printf("  CAP_DILUTION 70pct_minus_100pct_error_sum=%.2f(n=%llu) changed_blends=%llu [positive means 70pct cap worsens error; excludes best-expert override packets]\n",
        b.cap_dilution_sum,(unsigned long long)b.cap_dilution_n,
        (unsigned long long)b.cap_changed_n);
    printf("  PUBLISHED_ERROR fallback_mae=%.2f sum=%.2f(n=%llu) own_blend_mae=%.2f sum=%.2f(n=%llu) gate_blocked_mae=%.2f sum=%.2f(n=%llu) first8_mae=%.2f sum=%.2f(n=%llu) [overlapping categories]\n",
        b.fallback_error_n?b.fallback_abs_error/(double)b.fallback_error_n:0.0,b.fallback_abs_error,(unsigned long long)b.fallback_error_n,
        b.blend_error_n?b.blend_abs_error/(double)b.blend_error_n:0.0,b.blend_abs_error,(unsigned long long)b.blend_error_n,
        b.gate_blocked_error_n?b.gate_blocked_abs_error/(double)b.gate_blocked_error_n:0.0,b.gate_blocked_abs_error,(unsigned long long)b.gate_blocked_error_n,
        b.first8_error_n?b.first8_abs_error/(double)b.first8_error_n:0.0,b.first8_abs_error,(unsigned long long)b.first8_error_n);
    printf("  PUBLISHED_MINUS_SHADOW fallback_sum=%.2f(n=%llu) own_blend_sum=%.2f(n=%llu) first8_sum=%.2f(n=%llu) [positive means published is worse; first8 overlaps]\n",
        b.fallback_shadow_delta,(unsigned long long)b.fallback_shadow_n,
        b.blend_shadow_delta,(unsigned long long)b.blend_shadow_n,
        b.first8_shadow_delta,(unsigned long long)b.first8_shadow_n);
    printf("  DISJOINT_SWITCH_DELTA fallback_first8=%.2f(n=%llu) fallback_nonfirst8=%.2f(n=%llu) blend_first8=%.2f(n=%llu) blend_nonfirst8=%.2f(n=%llu)\n",
        b.fallback_first8_delta,(unsigned long long)b.fallback_first8_n,
        b.fallback_nonfirst8_delta,(unsigned long long)b.fallback_nonfirst8_n,
        b.blend_first8_delta,(unsigned long long)b.blend_first8_n,
        b.blend_nonfirst8_delta,(unsigned long long)b.blend_nonfirst8_n);
    {
        uint32_t r;
        for(r=0u;r<4u;r++) if(b.paired_d_n[r])
            printf("  PAIRED_D regime=%u n=%u mean(inc_abs-shadow_abs)=%.3f stderr=%.3f\n",
                r,b.paired_d_n[r],b.paired_d_mean[r],b.paired_d_stderr[r]);
    }
    printf("  no-deadline reasons L1: confidence_samples=%llu prediction_error_min_samples=%llu confidence_error_samples=%llu low_confidence=%llu disagreement_guard=%llu interval_range=%llu idle_or_change_reset=%llu other=%llu\n",
        (unsigned long long)a.no_deadline_reason[NO_DL_CONFIDENCE_SAMPLES],
        (unsigned long long)a.no_deadline_reason[NO_DL_PREDICTION_ERROR_MIN],
        (unsigned long long)a.no_deadline_reason[NO_DL_CONFIDENCE_ERROR_SAMPLES],
        (unsigned long long)a.no_deadline_reason[NO_DL_LOW_CONFIDENCE],
        (unsigned long long)a.no_deadline_reason[NO_DL_DISAGREEMENT_GUARD],
        (unsigned long long)a.no_deadline_reason[NO_DL_INTERVAL_RANGE],
        (unsigned long long)a.no_deadline_reason[NO_DL_IDLE_RESET],
        (unsigned long long)a.no_deadline_reason[NO_DL_OTHER]);
    printf("  no-deadline reasons L3: confidence_samples=%llu prediction_error_min_samples=%llu confidence_error_samples=%llu low_confidence=%llu disagreement_guard=%llu interval_range=%llu idle_or_change_reset=%llu other=%llu\n",
        (unsigned long long)b.no_deadline_reason[NO_DL_CONFIDENCE_SAMPLES],
        (unsigned long long)b.no_deadline_reason[NO_DL_PREDICTION_ERROR_MIN],
        (unsigned long long)b.no_deadline_reason[NO_DL_CONFIDENCE_ERROR_SAMPLES],
        (unsigned long long)b.no_deadline_reason[NO_DL_LOW_CONFIDENCE],
        (unsigned long long)b.no_deadline_reason[NO_DL_DISAGREEMENT_GUARD],
        (unsigned long long)b.no_deadline_reason[NO_DL_INTERVAL_RANGE],
        (unsigned long long)b.no_deadline_reason[NO_DL_IDLE_RESET],
        (unsigned long long)b.no_deadline_reason[NO_DL_OTHER]);
    fflush(stdout);
    if (b.coverage + 0.2 < a.coverage ||
        b.no_deadline > a.no_deadline + 0.2 ||
        b.early_miss > a.early_miss + 0.2 ||
        b.late_miss > a.late_miss + 0.2 ||
        !(b.mae <= a.mae + 0.1 || (a.mae == 0.0 && b.mae == 0.0)) ||
        (b.alternate_published_count == 0u &&
         (fabs(b.mae-a.mae)>0.01 || fabs(b.coverage-a.coverage)>0.01 ||
          fabs(b.early_miss-a.early_miss)>0.01 ||
          fabs(b.late_miss-a.late_miss)>0.01))) {
        fprintf(stderr,
            "SAFETY REGRESSION: %s coverage %.2f/%.2f early %.2f/%.2f late %.2f/%.2f MAE %.2f/%.2f (L1/L3)\\n",
            trace, a.coverage, b.coverage, a.early_miss, b.early_miss,
            a.late_miss, b.late_miss, a.mae, b.mae);
        safety_failed = 1;
    }
}

static int assert_frozen_l1_and_l3_safety(const char *config_path)
{
    static const char *names[5] = {
        "noisy", "idle-to-burst", "burst-entry-exit", "stable-jitter", "random-jitter"
    };
    /* Frozen from the passing 7483ab4 replay: MAE, coverage, early, late.
     * IN/RX coverage and early values are intentionally distinct from OUT/TX. */
    static const double frozen_l1[2][5][4] = {
        {
            {1485.56, 65.00, 33.72, 0.00},
            {5796.14, 78.10,  0.00, 0.78},
            { 403.66, 76.25,  3.81, 0.00},
            {  73.82, 98.73,  0.00, 0.00},
            {1246.75, 60.70, 38.03, 0.00}
        },
        {
            {1485.56, 65.88, 32.84, 0.00},
            {5796.14, 78.10,  0.00, 0.78},
            { 403.66, 76.93,  3.13, 0.00},
            {  73.82, 98.73,  0.00, 0.00},
            {1246.75, 71.75, 26.98, 0.00}
        }
    };
    uint64_t intervals[1024];
    uint32_t direction, scenario, i;
    int failed = 0;

    for (direction = 0u; direction < 2u; ++direction) {
        CONFIG cfg;
        load_config(config_path, direction == 0u, &cfg);
        for (scenario = 0u; scenario < 5u; ++scenario) {
            METRICS l1, l3;
            METRICS l2;
            double actual_l1[4];
            for (i = 0u; i < 1024u; ++i)
                intervals[i] = synthetic_interval(names[scenario], i);
            l1 = run_intervals(names[scenario], intervals, 1024u, 1, &cfg);
            l2 = run_intervals(names[scenario], intervals, 1024u, 2, &cfg);
            l3 = run_intervals(names[scenario], intervals, 1024u, 3, &cfg);
            if (l1.forecast_hash != l2.forecast_hash ||
                l1.mae != l2.mae || l1.coverage != l2.coverage ||
                l1.no_deadline != l2.no_deadline ||
                l1.early_miss != l2.early_miss || l1.late_miss != l2.late_miss) {
                fprintf(stderr,
                    "LOGIC 2 PLUMBING ASSERTION FAILED %s %s: L1/L2 MAE %.9f/%.9f cov %.9f/%.9f hash %016llx/%016llx\\n",
                    direction == 0u ? "OUT/TX" : "IN/RX", names[scenario],
                    l1.mae, l2.mae, l1.coverage, l2.coverage,
                    (unsigned long long)l1.forecast_hash,
                    (unsigned long long)l2.forecast_hash);
                failed = 1;
            }
            printf("PLUMBING-EQUAL %-5s %-18s L1_MAE=%.2f L2_MAE=%.2f L1_cov=%.2f%% L2_cov=%.2f%% L1_early=%.2f%% L2_early=%.2f%% L1_late=%.2f%% L2_late=%.2f%% forecast_hash=%016llx/%016llx\\n",
                   direction == 0u ? "OUT" : "IN", names[scenario],
                   l1.mae, l2.mae, l1.coverage, l2.coverage,
                   l1.early_miss, l2.early_miss, l1.late_miss, l2.late_miss,
                   (unsigned long long)l1.forecast_hash,
                   (unsigned long long)l2.forecast_hash);
            actual_l1[0] = l1.mae;
            actual_l1[1] = l1.coverage;
            actual_l1[2] = l1.early_miss;
            actual_l1[3] = l1.late_miss;

            if (fabs(actual_l1[0] - frozen_l1[direction][scenario][0]) > 0.01 ||
                fabs(actual_l1[1] - frozen_l1[direction][scenario][1]) > 0.01 ||
                fabs(actual_l1[2] - frozen_l1[direction][scenario][2]) > 0.01 ||
                fabs(actual_l1[3] - frozen_l1[direction][scenario][3]) > 0.01) {
                fprintf(stderr,
                    "FROZEN L1 ASSERTION FAILED %s %s: MAE %.2f/%.2f cov %.2f/%.2f early %.2f/%.2f late %.2f/%.2f (actual/frozen)\n",
                    direction == 0u ? "OUT/TX" : "IN/RX", names[scenario],
                    actual_l1[0], frozen_l1[direction][scenario][0],
                    actual_l1[1], frozen_l1[direction][scenario][1],
                    actual_l1[2], frozen_l1[direction][scenario][2],
                    actual_l1[3], frozen_l1[direction][scenario][3]);
                failed = 1;
            }
            if (l3.mae > l1.mae * 1.001 ||
                l3.early_miss > l1.early_miss + 0.2 ||
                l3.late_miss > l1.late_miss + 0.2 ||
                l3.coverage < l1.coverage - 0.5) {
                fprintf(stderr,
                    "L3 NONREGRESSION ASSERTION FAILED %s %s: L1/L3 MAE %.2f/%.2f cov %.2f/%.2f early %.2f/%.2f late %.2f/%.2f\n",
                    direction == 0u ? "OUT/TX" : "IN/RX", names[scenario],
                    l1.mae, l3.mae, l1.coverage, l3.coverage,
                    l1.early_miss, l3.early_miss, l1.late_miss, l3.late_miss);
                failed = 1;
            }
            printf("FROZEN-GUARD %-5s %-18s L1_MAE=%9.2f L3_MAE=%9.2f "
                   "L1_cov=%6.2f%% L3_cov=%6.2f%% L1_early=%6.2f%% "
                   "L3_early=%6.2f%% L1_late=%6.2f%% L3_late=%6.2f%%\n",
                   direction == 0u ? "OUT" : "IN", names[scenario],
                   l1.mae, l3.mae, l1.coverage, l3.coverage,
                   l1.early_miss, l3.early_miss, l1.late_miss, l3.late_miss);
        }
    }
    if (!failed)
        printf("FROZEN L1 + L3 NONREGRESSION GUARD PASS: 5 scenarios x OUT/IN\n");
    return failed ? 1 : 0;
}

static int run_quality_assertions(const char *config_path)
{
    CONFIG cfg;
    uint64_t intervals[1024];
    METRICS stable_l3, noisy_l3, idle_l3, burst_l3, random_l1, random_l3;
    uint32_t i;
    int failed = 0;

    load_config(config_path, 1, &cfg);
    replay_deadline_k_permille=cfg.deadline_sigma_k_permille;
    if (assert_frozen_l1_and_l3_safety(config_path) != 0)
        return 1;
    if (cfg.l3_robust_enabled) {
        fprintf(stderr, "QUALITY ASSERTION FAILED: legacy robust input filter must remain off for this quality profile\\n");
        return 1;
    }
    for (i = 0u; i < 1024u; ++i)
        intervals[i] = synthetic_interval("stable-jitter", i);
    stable_l3 = run_intervals("stable-jitter", intervals, 1024u, 3, &cfg);
    if (cfg.ar2_enabled && stable_l3.expert_samples[4] == 0u) {
        fprintf(stderr, "QUALITY ASSERTION FAILED: enabled production AR2 expert never reached Logic 3 replay\\n");
        failed = 1;
    }

    for (i = 0u; i < 1024u; ++i)
        intervals[i] = synthetic_interval("noisy", i);
    noisy_l3 = run_intervals("noisy", intervals, 1024u, 3, &cfg);
    for (i = 0u; i < 1024u; ++i)
        intervals[i] = synthetic_interval("idle-to-burst", i);
    idle_l3 = run_intervals("idle-to-burst", intervals, 1024u, 3, &cfg);
    for (i = 0u; i < 1024u; ++i)
        intervals[i] = synthetic_interval("burst-entry-exit", i);
    burst_l3 = run_intervals("burst-entry-exit", intervals, 1024u, 3, &cfg);
    for (i = 0u; i < 1024u; ++i)
        intervals[i] = synthetic_interval("random-jitter", i);
    random_l1 = run_intervals("random-jitter", intervals, 1024u, 1, &cfg);
    random_l3 = run_intervals("random-jitter", intervals, 1024u, 3, &cfg);
    printf("QUALITY random-jitter L1_MAE=%.2f L3_MAE=%.2f L1_cov=%.2f%% L3_cov=%.2f%% L1_early=%.2f%% L3_early=%.2f%% cycle_MAE=%.2f(%u)\\n",
        random_l1.mae,random_l3.mae,random_l1.coverage,random_l3.coverage,
        random_l1.early_miss,random_l3.early_miss,random_l3.expert_mae[5],random_l3.expert_samples[5]);
    printf("QUALITY idle-best-override total=%llu cycle=%llu\\n",
        (unsigned long long)idle_l3.best_override_count,(unsigned long long)idle_l3.cycle_best_override_count);
    printf("QUALITY idle-experts Holt=%.2f(%u) Fast=%.2f(%u) Long=%.2f(%u) PLL=%.2f(%u) AR2=%.2f(%u) Cycle=%.2f(%u) Inc=%.2f(%u) best_override=%u\\n",
        idle_l3.expert_mae[0],idle_l3.expert_samples[0],idle_l3.expert_mae[1],idle_l3.expert_samples[1],idle_l3.expert_mae[2],idle_l3.expert_samples[2],idle_l3.expert_mae[3],idle_l3.expert_samples[3],idle_l3.expert_mae[4],idle_l3.expert_samples[4],idle_l3.expert_mae[5],idle_l3.expert_samples[5],idle_l3.expert_mae[6],idle_l3.expert_samples[6],cfg.l3_best_override);
    printf("QUALITY cycle-regime idle=[%.2f(%u),%.2f(%u),%.2f(%u),%.2f(%u)] burst=[%.2f(%u),%.2f(%u),%.2f(%u),%.2f(%u)]\\n",
        idle_l3.cycle_regime_mae[0],idle_l3.cycle_regime_samples[0],idle_l3.cycle_regime_mae[1],idle_l3.cycle_regime_samples[1],idle_l3.cycle_regime_mae[2],idle_l3.cycle_regime_samples[2],idle_l3.cycle_regime_mae[3],idle_l3.cycle_regime_samples[3],
        burst_l3.cycle_regime_mae[0],burst_l3.cycle_regime_samples[0],burst_l3.cycle_regime_mae[1],burst_l3.cycle_regime_samples[1],burst_l3.cycle_regime_mae[2],burst_l3.cycle_regime_samples[2],burst_l3.cycle_regime_mae[3],burst_l3.cycle_regime_samples[3]);
    printf("QUALITY idle-regime0 experts Holt=%.2f(%u)/%llu Fast=%.2f(%u)/%llu Long=%.2f(%u)/%llu PLL=%.2f(%u)/%llu AR2=%.2f(%u)/%llu Cycle=%.2f(%u)/%llu Inc=%.2f(%u)/%llu\\n",
        idle_l3.regime_expert_mae[0][0],idle_l3.regime_expert_samples[0][0],(unsigned long long)idle_l3.best_expert_choice[0][0],
        idle_l3.regime_expert_mae[0][1],idle_l3.regime_expert_samples[0][1],(unsigned long long)idle_l3.best_expert_choice[0][1],
        idle_l3.regime_expert_mae[0][2],idle_l3.regime_expert_samples[0][2],(unsigned long long)idle_l3.best_expert_choice[0][2],
        idle_l3.regime_expert_mae[0][3],idle_l3.regime_expert_samples[0][3],(unsigned long long)idle_l3.best_expert_choice[0][3],
        idle_l3.regime_expert_mae[0][4],idle_l3.regime_expert_samples[0][4],(unsigned long long)idle_l3.best_expert_choice[0][4],
        idle_l3.regime_expert_mae[0][5],idle_l3.regime_expert_samples[0][5],(unsigned long long)idle_l3.best_expert_choice[0][5],
        idle_l3.regime_expert_mae[0][6],idle_l3.regime_expert_samples[0][6],(unsigned long long)idle_l3.best_expert_choice[0][6]);
    printf("QUALITY idle-regime2 experts Holt=%.2f(%u)/%llu Fast=%.2f(%u)/%llu Long=%.2f(%u)/%llu PLL=%.2f(%u)/%llu AR2=%.2f(%u)/%llu Cycle=%.2f(%u)/%llu Inc=%.2f(%u)/%llu\\n",
        idle_l3.regime_expert_mae[2][0],idle_l3.regime_expert_samples[2][0],(unsigned long long)idle_l3.best_expert_choice[2][0],
        idle_l3.regime_expert_mae[2][1],idle_l3.regime_expert_samples[2][1],(unsigned long long)idle_l3.best_expert_choice[2][1],
        idle_l3.regime_expert_mae[2][2],idle_l3.regime_expert_samples[2][2],(unsigned long long)idle_l3.best_expert_choice[2][2],
        idle_l3.regime_expert_mae[2][3],idle_l3.regime_expert_samples[2][3],(unsigned long long)idle_l3.best_expert_choice[2][3],
        idle_l3.regime_expert_mae[2][4],idle_l3.regime_expert_samples[2][4],(unsigned long long)idle_l3.best_expert_choice[2][4],
        idle_l3.regime_expert_mae[2][5],idle_l3.regime_expert_samples[2][5],(unsigned long long)idle_l3.best_expert_choice[2][5],
        idle_l3.regime_expert_mae[2][6],idle_l3.regime_expert_samples[2][6],(unsigned long long)idle_l3.best_expert_choice[2][6]);
    printf("QUALITY burst-regime0 experts Holt=%.2f(%u)/%llu Fast=%.2f(%u)/%llu Long=%.2f(%u)/%llu PLL=%.2f(%u)/%llu AR2=%.2f(%u)/%llu Cycle=%.2f(%u)/%llu Inc=%.2f(%u)/%llu\\n",
        burst_l3.regime_expert_mae[0][0],burst_l3.regime_expert_samples[0][0],(unsigned long long)burst_l3.best_expert_choice[0][0],
        burst_l3.regime_expert_mae[0][1],burst_l3.regime_expert_samples[0][1],(unsigned long long)burst_l3.best_expert_choice[0][1],
        burst_l3.regime_expert_mae[0][2],burst_l3.regime_expert_samples[0][2],(unsigned long long)burst_l3.best_expert_choice[0][2],
        burst_l3.regime_expert_mae[0][3],burst_l3.regime_expert_samples[0][3],(unsigned long long)burst_l3.best_expert_choice[0][3],
        burst_l3.regime_expert_mae[0][4],burst_l3.regime_expert_samples[0][4],(unsigned long long)burst_l3.best_expert_choice[0][4],
        burst_l3.regime_expert_mae[0][5],burst_l3.regime_expert_samples[0][5],(unsigned long long)burst_l3.best_expert_choice[0][5],
        burst_l3.regime_expert_mae[0][6],burst_l3.regime_expert_samples[0][6],(unsigned long long)burst_l3.best_expert_choice[0][6]);
    printf("QUALITY burst-regime2 experts Holt=%.2f(%u)/%llu Fast=%.2f(%u)/%llu Long=%.2f(%u)/%llu PLL=%.2f(%u)/%llu AR2=%.2f(%u)/%llu Cycle=%.2f(%u)/%llu Inc=%.2f(%u)/%llu\\n",
        burst_l3.regime_expert_mae[2][0],burst_l3.regime_expert_samples[2][0],(unsigned long long)burst_l3.best_expert_choice[2][0],
        burst_l3.regime_expert_mae[2][1],burst_l3.regime_expert_samples[2][1],(unsigned long long)burst_l3.best_expert_choice[2][1],
        burst_l3.regime_expert_mae[2][2],burst_l3.regime_expert_samples[2][2],(unsigned long long)burst_l3.best_expert_choice[2][2],
        burst_l3.regime_expert_mae[2][3],burst_l3.regime_expert_samples[2][3],(unsigned long long)burst_l3.best_expert_choice[2][3],
        burst_l3.regime_expert_mae[2][4],burst_l3.regime_expert_samples[2][4],(unsigned long long)burst_l3.best_expert_choice[2][4],
        burst_l3.regime_expert_mae[2][5],burst_l3.regime_expert_samples[2][5],(unsigned long long)burst_l3.best_expert_choice[2][5],
        burst_l3.regime_expert_mae[2][6],burst_l3.regime_expert_samples[2][6],(unsigned long long)burst_l3.best_expert_choice[2][6]);
    printf("QUALITY cycle-experts idle MAE=%.2f n=%u shadow=%.2f incumbent=%.2f published=%llu; burst MAE=%.2f n=%u shadow=%.2f incumbent=%.2f published=%llu\\n",
        idle_l3.expert_mae[5],idle_l3.expert_samples[5],idle_l3.shadow_mae,idle_l3.incumbent_mae,(unsigned long long)idle_l3.alternate_published_count,
        burst_l3.expert_mae[5],burst_l3.expert_samples[5],burst_l3.shadow_mae,burst_l3.incumbent_mae,(unsigned long long)burst_l3.alternate_published_count);
    printf("QUALITY cycle-state idle=[%u,%u,%u;%u,%u,%u;%u,%u,%u;%u,%u,%u] burst=[%u,%u,%u;%u,%u,%u;%u,%u,%u;%u,%u,%u]\\n",
        idle_l3.cycle_obs[0],idle_l3.cycle_pos[0],idle_l3.cycle_neg[0],idle_l3.cycle_obs[1],idle_l3.cycle_pos[1],idle_l3.cycle_neg[1],idle_l3.cycle_obs[2],idle_l3.cycle_pos[2],idle_l3.cycle_neg[2],idle_l3.cycle_obs[3],idle_l3.cycle_pos[3],idle_l3.cycle_neg[3],
        burst_l3.cycle_obs[0],burst_l3.cycle_pos[0],burst_l3.cycle_neg[0],burst_l3.cycle_obs[1],burst_l3.cycle_pos[1],burst_l3.cycle_neg[1],burst_l3.cycle_obs[2],burst_l3.cycle_pos[2],burst_l3.cycle_neg[2],burst_l3.cycle_obs[3],burst_l3.cycle_pos[3],burst_l3.cycle_neg[3]);

    printf("QUALITY stable-jitter OUT L3_cov=%.2f%% L3_no_deadline=%.2f%% "
           "L3_early=%.2f%% L3_late=%.2f%% L3_MAE=%.2f\\n",
           stable_l3.coverage, stable_l3.no_deadline, stable_l3.early_miss,
           stable_l3.late_miss, stable_l3.mae);
    printf("QUALITY noisy OUT L3_alternate_forecast_packets=%llu "
           "L3_cov=%.2f%% L3_no_deadline=%.2f%% L3_early=%.2f%% "
           "L3_late=%.2f%% L3_MAE=%.2f shadow_MAE=%.2f incumbent_MAE=%.2f "
           "shadow_cmp=%llu/%llu/%llu max_streak=%u/%u\\n",
           (unsigned long long)noisy_l3.alternate_published_count,
           noisy_l3.coverage, noisy_l3.no_deadline, noisy_l3.early_miss,
           noisy_l3.late_miss, noisy_l3.mae, noisy_l3.shadow_mae,
           noisy_l3.incumbent_mae,
           (unsigned long long)noisy_l3.shadow_better_packets,
           (unsigned long long)noisy_l3.shadow_worse_packets,
           (unsigned long long)noisy_l3.shadow_tie_packets,
           noisy_l3.max_better_streak, noisy_l3.max_worse_streak);
    printf("QUALITY cycle-state stable=[%u,%u,%u;%u,%u,%u;%u,%u,%u;%u,%u,%u] noisy=[%u,%u,%u;%u,%u,%u;%u,%u,%u;%u,%u,%u]\\n",
           stable_l3.cycle_obs[0],stable_l3.cycle_pos[0],stable_l3.cycle_neg[0],stable_l3.cycle_obs[1],stable_l3.cycle_pos[1],stable_l3.cycle_neg[1],stable_l3.cycle_obs[2],stable_l3.cycle_pos[2],stable_l3.cycle_neg[2],stable_l3.cycle_obs[3],stable_l3.cycle_pos[3],stable_l3.cycle_neg[3],
           noisy_l3.cycle_obs[0],noisy_l3.cycle_pos[0],noisy_l3.cycle_neg[0],noisy_l3.cycle_obs[1],noisy_l3.cycle_pos[1],noisy_l3.cycle_neg[1],noisy_l3.cycle_obs[2],noisy_l3.cycle_pos[2],noisy_l3.cycle_neg[2],noisy_l3.cycle_obs[3],noisy_l3.cycle_pos[3],noisy_l3.cycle_neg[3]);
    printf("QUALITY noisy expert_EWMA_MAE(samples) Holt=%.2f(%u) Fast=%.2f(%u) "
           "Long=%.2f(%u) PLL=%.2f(%u) AR2=%.2f(%u) Cycle=%.2f(%u) Incumbent=%.2f(%u)\\n",
           noisy_l3.expert_mae[0],noisy_l3.expert_samples[0],
           noisy_l3.expert_mae[1],noisy_l3.expert_samples[1],
           noisy_l3.expert_mae[2],noisy_l3.expert_samples[2],
           noisy_l3.expert_mae[3],noisy_l3.expert_samples[3],
           noisy_l3.expert_mae[4],noisy_l3.expert_samples[4],
           noisy_l3.expert_mae[5],noisy_l3.expert_samples[5],
           noisy_l3.expert_mae[6],noisy_l3.expert_samples[6]);

    if (stable_l3.coverage < 90.0 || stable_l3.no_deadline > 10.0) {
        fprintf(stderr,
                "QUALITY ASSERTION FAILED: stable-jitter requires L3 coverage >= 90%% "
                "and no_deadline <= 10%%\\n");
        failed = 1;
    }
    if (noisy_l3.shadow_mae >= noisy_l3.incumbent_mae) {
        fprintf(stderr,
                "QUALITY ASSERTION FAILED: noisy shadow MAE %.2f must beat incumbent MAE %.2f\\n",
                noisy_l3.shadow_mae, noisy_l3.incumbent_mae);
        failed = 1;
    }
    if (random_l3.mae > random_l1.mae * 1.02 ||
        random_l3.coverage + 2.0 < random_l1.coverage ||
        random_l3.early_miss > random_l1.early_miss + 0.2 ||
        random_l3.late_miss > random_l1.late_miss + 0.2) {
        fprintf(stderr,"QUALITY ASSERTION FAILED: random-jitter regressed L1 MAE/coverage/deadline safety\\n");
        failed=1;
    }
    if (!failed)
        printf("QUALITY ASSERTIONS PASS: %s\\n", config_path);
    return failed ? 1 : 0;
}

static int run_config(const char *config_path,const char *csv_path, int csv_is_synthetic,
                      uint32_t ablation_mask)
{
    const char *names[]={"noisy","idle-to-burst","burst-entry-exit","stable-jitter","random-jitter"};
    uint32_t i,j;
    uint64_t *tx=(uint64_t*)calloc(MAX_TRACE,sizeof(uint64_t));
    uint64_t *rx=(uint64_t*)calloc(MAX_TRACE,sizeof(uint64_t));
    uint32_t ntx=0u,nrx=0u;
    safety_failed = 0;
    replay_ablation_mask=ablation_mask;
    if(!tx||!rx){free(tx);free(rx);return 2;}
    if(csv_path && !load_csv(csv_path,tx,&ntx,rx,&nrx)) {
        fprintf(stderr,"Invalid CSV. Expected timestamp_us,direction with direction tx/rx or outbound/inbound.\n");
        free(tx);free(rx);return 2;
    }
    printf("\nCONFIG: %s\nA4_ABLATION_MASK=0x%02x (0=frozen baseline)\n",config_path,ablation_mask);
    if(replay_switch_fast_fallback)printf("A1_COUNTERFACTUAL: existing Fast forecast replaces incumbent only on first-eight fallback packets; promotion gate unchanged.\\n");
    printf("A4_TUNING promotion=%.3f paired_z=%.3f min_samples=%u/%u cap=%.3f prior_gap=%.3f residual_effective_cap=%.4f post_gap_age=%u\n",replay_tune_promotion_limit,replay_tune_paired_z,replay_tune_min_samples,replay_tune_min_samples_r2,replay_tune_expert_cap,replay_tune_prior_gap,replay_tune_residual_cap,replay_tune_post_gap_age);
    for(j=0;j<2;j++) {
        CONFIG cfg;
        const char *dir=j?"IN/RX":"OUT/TX";
        load_config(config_path,j==0u,&cfg); /* TX uses Outbound; RX uses Inbound. */
        if(!replay_deadline_k_override)replay_deadline_k_permille=cfg.deadline_sigma_k_permille;
        if(replay_ablation_enable_long_ar2) { cfg.l3_long_enabled=1u; cfg.ar2_enabled=1u; cfg.pll_enabled=1u; }
        if(replay_switch_fast_fallback)cfg.l3_fast_first8_fallback=1u;
        if(ablation_mask & REPLAY_ABLATE_LONG) cfg.l3_long_enabled=0u;
        if(ablation_mask & REPLAY_ABLATE_AR2) cfg.ar2_enabled=0u;
        if(ablation_mask & REPLAY_ABLATE_BEST_OVERRIDE) cfg.l3_best_override=0u;
        printf("Direction %s: L3Cycle=%s alpha=%.3f beta=%.3f variance_alpha=%.3f min=%u max=%u lead=%u miss=%u min_conf=%u\n",
            dir,cfg.l3_cycle_enabled ? "ON" : "OFF",cfg.alpha,cfg.beta,cfg.variance_alpha,cfg.min_interval,cfg.max_interval,
            cfg.spin_lead,cfg.miss_timeout,cfg.min_confidence);
        if(csv_path) {
            uint64_t *ts=j?rx:tx;uint32_t n=j?nrx:ntx;
            if(n) {
                const char *input_name = csv_is_synthetic ? "synthetic-input" : "user-csv";
                METRICS a=run_timestamps(input_name,ts,n,1,&cfg);
                METRICS b=run_timestamps(input_name,ts,n,3,&cfg);
                print_pair(j?(csv_is_synthetic?"synthetic-input-IN":"user-csv-IN"):
                             (csv_is_synthetic?"synthetic-input-OUT":"user-csv-OUT"),a,b);
            }
        } else {
            for(i=0;i<5;i++) {
                uint64_t intervals[1024];
                for(uint32_t k=0;k<1024;k++)intervals[k]=synthetic_interval(names[i],k);
                {
                    METRICS a=run_intervals(names[i],intervals,1024,1,&cfg);
                    METRICS b=run_intervals(names[i],intervals,1024,3,&cfg);
                    print_pair(names[i],a,b);
                    print_promotion_gate(names[i],dir,&b);
     print_fallback_expert_attribution(names[i],dir,&b);
                }
            }
        }
    }
    free(tx);free(rx);
    if (safety_failed) {
        fprintf(stderr, "LOGIC 3 SAFETY ASSERTIONS FAILED\\n");
        return 1;
    }
    printf("LOGIC 3 SAFETY ASSERTIONS PASS: all replayed scenarios\\n");
    return 0;
}

int main(int argc,char **argv)
{
    const char *config=NULL,*csv=NULL;
    uint32_t expected_alpha=0u, expected_lead=0u;
    uint32_t min_alpha=0u, max_alpha=0u, range_lead=0u;
    int i, verify=0, verify_range=0, assert_quality=0, csv_is_synthetic=0;
    int sweep_deadline_k=0, ablation_suite=0, sensitivity_suite=0;
    uint32_t ablation_mask=0u;
    for(i=1;i<argc;i++) {
        if(strcmp(argv[i],"--csv")==0 && i+1<argc)csv=argv[++i];
        else if(strcmp(argv[i],"--config")==0 && i+1<argc)config=argv[++i];
        else if(strcmp(argv[i],"--assert-outbound")==0 && i+2<argc) {
            expected_alpha=(uint32_t)strtoul(argv[++i],NULL,10);
            expected_lead=(uint32_t)strtoul(argv[++i],NULL,10);
            verify=1;
        }
        else if(strcmp(argv[i],"--assert-outbound-range")==0 && i+3<argc) {
            min_alpha=(uint32_t)strtoul(argv[++i],NULL,10);
            max_alpha=(uint32_t)strtoul(argv[++i],NULL,10);
            range_lead=(uint32_t)strtoul(argv[++i],NULL,10);
            verify_range=1;
        }
        else if(strcmp(argv[i],"--assert-inbound-range")==0 && i+3<argc) {
            min_alpha=(uint32_t)strtoul(argv[++i],NULL,10);
            max_alpha=(uint32_t)strtoul(argv[++i],NULL,10);
            range_lead=(uint32_t)strtoul(argv[++i],NULL,10);
            verify_range=2;
        }
        else if(strcmp(argv[i],"--assert-quality")==0) assert_quality=1;
        else if(strcmp(argv[i],"--switch-fast-fallback")==0) replay_switch_fast_fallback=1;
        else if(strcmp(argv[i],"--synthetic-input")==0) csv_is_synthetic=1;
        else if(strcmp(argv[i],"--sweep-deadline-k")==0) sweep_deadline_k=1;
        else if(strcmp(argv[i],"--ablation-suite")==0) ablation_suite=1;
        else if(strcmp(argv[i],"--sensitivity-suite")==0) sensitivity_suite=1;
        else if(strcmp(argv[i],"--ablate")==0 && i+1<argc) {
            const char *name=argv[++i];
            if(strcmp(name,"long")==0) ablation_mask|=REPLAY_ABLATE_LONG;
            else if(strcmp(name,"ar2")==0) ablation_mask|=REPLAY_ABLATE_AR2;
            else if(strcmp(name,"cycle")==0) ablation_mask|=REPLAY_ABLATE_CYCLE;
            else if(strcmp(name,"residual")==0) ablation_mask|=REPLAY_ABLATE_RESIDUAL;
            else if(strcmp(name,"best-override")==0) ablation_mask|=REPLAY_ABLATE_BEST_OVERRIDE;
            else if(strcmp(name,"holt")==0) ablation_mask|=REPLAY_ABLATE_HOLT;
            else if(strcmp(name,"fast")==0) ablation_mask|=REPLAY_ABLATE_FAST;
            else if(strcmp(name,"pll")==0) ablation_mask|=REPLAY_ABLATE_PLL;
            else { fprintf(stderr,"Unknown ablation '%s'\\n",name); return 2; }
        }
        else {
            fprintf(stderr,"Usage: %s --config <absolute-ini-path> [--csv trace.csv] [--synthetic-input] [--assert-quality] [--assert-outbound-range min max lead] [--assert-inbound-range min max lead] [--ablate holt|fast|long|pll|ar2|cycle|residual|best-override] [--ablation-suite] [--switch-fast-fallback]\n",argv[0]);
            return 2;
        }
    }
    if(!config) {
        fprintf(stderr,"FATAL: --config with an absolute INI path is required\n");
        return 2;
    }
    {
        char validation_error[512];
        if (!NpConfigValidateGameBubbleIni(config, validation_error,
                                           sizeof(validation_error))) {
            fprintf(stderr, "CONFIG VALIDATION FAILED: %s\n", validation_error);
            return 4;
        }
    }
    if(assert_quality)
        return run_quality_assertions(config);
    if(sweep_deadline_k) {
        static const uint32_t k_values[]={150u,160u,170u,175u,180u,185u,190u,195u,200u};
        int sweep_failed=0;
        replay_deadline_k_override=1;
        for(i=0;i<(int)(sizeof(k_values)/sizeof(k_values[0]));i++) {
            int rc;
            replay_deadline_k_permille=k_values[i];
            printf("\nQUANTILE-DEADLINE SWEEP k=%u/1000\n",replay_deadline_k_permille);
            rc=run_config(config,csv,csv_is_synthetic,ablation_mask);
            if(rc>=2)sweep_failed=1; /* rc==1 is a measured safety-guard regression, not a harness failure. */
        }
        replay_deadline_k_override=0;
        replay_deadline_k_permille=0u;
        if(!sweep_failed) printf("DEADLINE SWEEP COMPLETE; inspect per-k safety diagnostics above.\\n");
        return sweep_failed?1:0;
    }
    if(verify_range) {
        CONFIG cfg;
        uint32_t actual_alpha;
        load_config(config,verify_range==1,&cfg);
        actual_alpha=(uint32_t)(cfg.alpha*1000.0);
        if(actual_alpha<min_alpha || actual_alpha>max_alpha || cfg.spin_lead!=range_lead) {
            fprintf(stderr,"PROFILE RANGE ASSERTION FAILED: %s expected alpha=%u..%u lead=%u, got alpha=%u lead=%u\n",
                config,min_alpha,max_alpha,range_lead,actual_alpha,cfg.spin_lead);
            return 3;
        }
        printf("PROFILE RANGE ASSERTION PASS: %s alpha=%u..%u lead=%u actual_alpha=%u\n",
            config,min_alpha,max_alpha,range_lead,actual_alpha);
        return 0;
    }
    if(verify) {
        CONFIG cfg;
        load_config(config,1,&cfg);
        if((uint32_t)(cfg.alpha*1000.0)!=expected_alpha || cfg.spin_lead!=expected_lead) {
            fprintf(stderr,"PROFILE ASSERTION FAILED: %s expected alpha=%u lead=%u, got alpha=%u lead=%u\n",
                config,expected_alpha,expected_lead,(uint32_t)(cfg.alpha*1000.0),cfg.spin_lead);
            return 3;
        }
        printf("PROFILE ASSERTION PASS: %s alpha=%u lead=%u\n",config,expected_alpha,expected_lead);
        return 0;
    }

    if(sensitivity_suite) {
        struct sweep { const char *name; double base; int kind; } sweeps[]={
            {"promotion-limit-and-10pct-margin",0.90,0},
            {"paired-evidence-z",1.0,1},
            {"expert-weight-cap",0.70,2},
            {"minimum-samples-32-and-8",32.0,3},
            {"prior-gap-multiplier",4.0,4},
            {"residual-effective-cap-current-0.5pct",0.005,5},
            {"residual-cap-work-order-1pct-candidate",0.01,5},
            {"post-gap-age-report-only",8.0,6}
        };
        int rc=0; size_t k; int d;
        for(k=0;k<sizeof(sweeps)/sizeof(sweeps[0]);k++) {
            /* Each constant is measured independently from the frozen baseline. */
            replay_tune_promotion_limit=0.90; replay_tune_paired_z=1.0;
            replay_tune_expert_cap=0.70; replay_tune_min_samples=32u;
            replay_tune_min_samples_r2=8u; replay_tune_prior_gap=4.0;
            replay_tune_residual_cap=0.005; replay_tune_post_gap_age=8u;
            for(d=-1;d<=1;d++) {
            double value=sweeps[k].base*(1.0+0.25*(double)d);
            printf("\n===== A4 SENSITIVITY %s delta=%+d%% value=%.6f =====\n",sweeps[k].name,d*25,value);
            switch(sweeps[k].kind) {
            case 0: replay_tune_promotion_limit=value; break;
            case 1: replay_tune_paired_z=value; break;
            case 2: replay_tune_expert_cap=value; break;
            case 3: replay_tune_min_samples=(uint32_t)(value+0.5); replay_tune_min_samples_r2=(uint32_t)(8.0*(1.0+0.25*(double)d)+0.5); break;
            case 4: replay_tune_prior_gap=value; break;
            case 5: replay_tune_residual_cap=value; break;
            case 6: replay_tune_post_gap_age=(uint32_t)(value+0.5); break;
            }
            { int one=run_config(config,csv,csv_is_synthetic,ablation_mask); if(one>=2)rc=2; }
            }
        }
        replay_tune_promotion_limit=0.90; replay_tune_paired_z=1.0;
        replay_tune_expert_cap=0.70; replay_tune_min_samples=32u;
        replay_tune_min_samples_r2=8u; replay_tune_prior_gap=4.0;
        replay_tune_residual_cap=0.005; replay_tune_post_gap_age=8u;
        if(rc==0) printf("A4 SENSITIVITY SUITE COMPLETE; safety-guard regressions above are measurement results, not harness failures.\\n");
        return rc;
    }
    if(ablation_suite) {
        static const uint32_t masks[]={REPLAY_ABLATE_HOLT,REPLAY_ABLATE_FAST,
            REPLAY_ABLATE_LONG,REPLAY_ABLATE_PLL,REPLAY_ABLATE_AR2,REPLAY_ABLATE_CYCLE,
            REPLAY_ABLATE_RESIDUAL,REPLAY_ABLATE_BEST_OVERRIDE};
        static const char *labels[]={"holt","fast","long","pll","ar2","cycle","residual","best-override"};
        int rc=0; uint32_t k;
        replay_ablation_enable_long_ar2=1;
        printf("A4_ABLATION_EXPERIMENT: long and AR2 enabled in replay; each run disables one expert.\\n");
        printf("\\n===== A4 ABLATION: long+AR2-enabled reference (disable none) =====\\n");
        { int one=run_config(config,csv,csv_is_synthetic,0u); if(one>=2)rc=2; }
        for(k=0u;k<8u;k++) {
            printf("\\n===== A4 ABLATION: disable %s (OUT and IN) =====\\n",labels[k]);
            { int one=run_config(config,csv,csv_is_synthetic,masks[k]); if(one>=2)rc=2; }
        }
        replay_ablation_enable_long_ar2=0;
        if(rc==0) printf("A4 ABLATION SUITE COMPLETE; safety-guard regressions above are measurement results, not harness failures.\\n");
        return rc;
    }
    return run_config(config,csv,csv_is_synthetic,ablation_mask)!=0 ? 1 : 0;
}
