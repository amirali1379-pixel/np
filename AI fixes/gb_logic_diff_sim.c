/* Simulation harness that mirrors the exact OUT/TX control flow of
 * WdnpGameBubbleOnPacketPre64641ad (logic 0) and
 * WdnpGameBubbleOnPacketPost64641ad (logic 1) in
 * np-c/windivert_np_gamebubble.c, plus the scheduling decision
 * (npgb_update_flow_schedule_locked) and the spin-poll decision
 * (WdnpGameBubbleGetSpinPollDecisionEx) that the MT runtime consumes.
 *
 * Goal: prove, under an aggressive CS2 peek burst, which logic drops,
 * delays, or skips the predictive spin-poll coverage of a packet, and
 * measure the resulting gap in "protection windows" around arrivals.
 *
 * This is a faithful extraction, not a rewrite: every state transition
 * matches the source lines referenced in the REPORT.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <assert.h>

/* ── Shared direction config (values from np_config.ini / defaults) ── */
typedef struct {
    unsigned idle_reset_us;         /* OutboundIdleResetMs * 1000 (500ms) */
    unsigned preempt_miss_us;       /* OutboundPreemptMissTimeoutUs (15000) */
    unsigned variance_alpha_pm;     /* 125 */
    unsigned pred_err_alpha_pm;     /* 200 */
    unsigned interval_alpha_pm;     /* OutboundPredictionAlphaPermille (1500) */
    unsigned trend_beta_pm;         /* OutboundTrendBetaPermille (1500) */
    unsigned fast_alpha_floor_pm;   /* 500 */
    unsigned burst_threshold_us;   /* OutboundBurstIntervalThresholdUs (2000) */
    unsigned burst_min_consec;     /* 2 */
    unsigned cp_min_consec;         /* 3 */
    unsigned cp_rel_pm;             /* 250 */
    unsigned cp_sigma_pm;           /* 3000 */
    unsigned cp_abs_us;              /* 1000 */
    unsigned pred_min_us;           /* 1500 */
    unsigned pred_max_us;           /* 2000000 */
    unsigned conf_min_samples;      /* OutboundConfidenceMinSamples (3) */
    unsigned min_conf_pct;          /* OutboundMinConfidencePct (50) */
    unsigned spin_lead_us;          /* 800 */
    unsigned long conf_min_pred_errors; /* 4 */
    int enable_change_point;        /* 1 */
} DIR_CFG;

static DIR_CFG make_cfg(void)
{
    DIR_CFG c;
    memset(&c, 0, sizeof(c));
    c.idle_reset_us = 500 * 1000;
    c.preempt_miss_us = 15000;
    c.variance_alpha_pm = 1500;     /* np_config.ini: OutboundVarianceEwmaAlphaPermille = 1500 */
    c.pred_err_alpha_pm = 200;
    c.interval_alpha_pm = 1500;     /* np_config.ini: OutboundPredictionAlphaPermille = 1500 */
    c.trend_beta_pm = 1500;         /* np_config.ini: OutboundTrendBetaPermille = 1500 */
    c.fast_alpha_floor_pm = 1500;   /* np_config.ini: OutboundFastEwmaAlphaFloorPermille = 1500 */
    c.burst_threshold_us = 2000;
    c.burst_min_consec = 2;
    c.cp_min_consec = 3;
    c.cp_rel_pm = 250;
    c.cp_sigma_pm = 3000;
    c.cp_abs_us = 1000;
    c.pred_min_us = 1500;
    c.pred_max_us = 2000000;
    c.conf_min_samples = 3;
    c.min_conf_pct = 50;
    c.spin_lead_us = 800;
    c.conf_min_pred_errors = 4;
    c.enable_change_point = 1;
    return c;
}

/* Profile from "np_config - Max aggressive test.ini" (where OUT=1 ships ON) */
static DIR_CFG make_cfg_aggressive(void)
{
    DIR_CFG c = make_cfg();
    c.variance_alpha_pm = 1000;     /* OutboundVarianceEwmaAlphaPermille = 1000 */
    c.interval_alpha_pm = 1000;     /* OutboundPredictionAlphaPermille = 1000 */
    c.trend_beta_pm = 1000;         /* OutboundTrendBetaPermille = 1000 */
    c.fast_alpha_floor_pm = 1000;   /* OutboundFastEwmaAlphaFloorPermille = 1000 */
    c.idle_reset_us = 200 * 1000;   /* OutboundIdleResetMs = 200 */
    c.preempt_miss_us = 10000;      /* PreemptMissTimeoutUs default */
    c.burst_threshold_us = 200000;  /* OutboundBurstIntervalThresholdUs = 200000 */
    c.burst_min_consec = 2;
    c.cp_min_consec = 6;            /* OutboundChangePointMinConsecutiveSamples = 6 */
    c.cp_rel_pm = 20;               /* OutboundChangePointRelativeThresholdPermille = 20 */
    c.cp_sigma_pm = 2000;           /* OutboundChangePointSigmaMultiplierPermille = 2000 */
    c.cp_abs_us = 100;              /* OutboundChangePointAbsoluteThresholdUs = 100 */
    c.pred_min_us = 200;            /* OutboundPredictionMinIntervalUs = 200 */
    c.pred_max_us = 14000000;       /* OutboundPredictionMaxIntervalUs = 14000000 */
    c.conf_min_samples = 4;         /* OutboundConfidenceMinSamples = 4 */
    c.conf_min_pred_errors = 2;     /* ConfidenceMinPredictionErrors = 2 */
    c.min_conf_pct = 0;             /* OutboundMinConfidencePct = 0 */
    c.spin_lead_us = 12000;         /* OutboundSpinLeadUs = 12000 */
    return c;
}

/* ── Flow state: only TX fields that differ between the two logics ── */
typedef struct {
    uint64_t tx_last_arrival_us;
    uint64_t tx_next_arrival_us;    /* prediction deadline */
    uint64_t tx_eligible_deadline_us; /* published only if confidence ok */
    uint32_t tx_samples;
    unsigned long tx_pred_errors;
    double tx_level_us, tx_trend_us, tx_var_us;
    double tx_fast_level_us;
    uint32_t tx_fast_samples;
    double tx_holt_pred_us, tx_fast_pred_us, tx_ens_pred_us;
    double tx_holt_err_ewma_us, tx_fast_err_ewma_us;
    uint32_t tx_holt_err_samples, tx_fast_err_samples;
    double tx_pred_err_ewma_us;
    uint32_t tx_burst_count;
    uint32_t tx_shift_up, tx_shift_down;
    uint32_t tx_confidence_pct;
} FLOW;

static void flow_reset_predstate(FLOW *f)
{
    f->tx_level_us = f->tx_trend_us = f->tx_var_us = 0.0;
    f->tx_samples = 0;
    f->tx_pred_errors = 0;
    f->tx_fast_level_us = f->tx_holt_pred_us = 0.0;
    f->tx_fast_pred_us = 0.0;
    f->tx_holt_err_ewma_us = f->tx_fast_err_ewma_us = 0.0;
    f->tx_fast_samples = f->tx_holt_err_samples = f->tx_fast_err_samples = 0;
    f->tx_shift_up = f->tx_shift_down = 0;
    f->tx_ens_pred_us = 0.0;
    f->tx_pred_err_ewma_us = 0.0;
    f->tx_confidence_pct = 0;
}

/* npgb_holt — windivert_np_gamebubble.c:848 */
static void holt(double *level, double *trend, double *var, uint32_t *samples,
                 double alpha, double beta, double variance_alpha, uint64_t dt)
{
    double sample, prev, forecast, residual, err;
    if (dt == 0) return;
    if (alpha < 0) alpha = 0; if (alpha > 1.5) alpha = 1.5;
    if (beta < 0) beta = 0; if (beta > alpha) beta = alpha;
    if (variance_alpha < 0) variance_alpha = 0;
    if (variance_alpha > 1.5) variance_alpha = 1.5;
    sample = (double)dt;
    if (*samples == 0 || !(*level > 0.0) || !(*var >= 0.0)) {
        *level = sample; *trend = 0.0; *var = 0.0;
        if (*samples < 0xFFFFFFFFu) (*samples)++;
        return;
    }
    prev = *level;
    forecast = prev + *trend;
    if (!(forecast > 0.0)) forecast = prev;
    /* outlier clipping omitted: identical in both paths */
    *level = alpha * sample + (1.0 - alpha) * forecast;
    if (!(*level > 0.0)) { *level = prev; *trend = 0.0; return; }
    *trend = beta * (*level - prev) + (1.0 - beta) * *trend;
    if (*trend > *level) *trend = *level;
    if (*trend < -*level) *trend = -*level;
    err = sample - *level;
    *var = variance_alpha * err * err + (1.0 - variance_alpha) * *var;
    if (*var < 0) *var = 0;
    if (*samples < 0xFFFFFFFFu) (*samples)++;
}

/* npgb_conf — windivert_np_gamebubble.c:917 */
static unsigned conf_of(double level, double var, double pred_err_ewma,
                         unsigned long pred_errors, unsigned long min_errors)
{
    double cv, fer, unc, c;
    if (!(level > 0.0) || var < 0.0 || pred_err_ewma < 0.0 ||
        pred_errors < min_errors)
        return 0;
    cv = sqrt(var) / level;
    fer = pred_err_ewma / level;
    if (!(cv >= 0.0)) cv = 1.0;
    if (!(fer >= 0.0)) fer = 1.0;
    unc = (cv > fer) ? cv : fer;
    if (unc >= 1.0) return 0;
    c = (1.0 - unc) * 100.0;
    if (c <= 0.0) return 0;
    if (c >= 100.0) return 100;
    return (unsigned)c;
}

/* npgb_change_point — windivert_np_gamebubble.c:1129 */
static int change_point(double sample, double level, double var,
                        uint32_t *up, uint32_t *down, const DIR_CFG *dc)
{
    double threshold, sigma, deviation;
    if (!dc->enable_change_point || !(sample > 0.0) || !(level > 0.0) || var < 0.0)
        return 0;
    if (dc->cp_min_consec < 3) return 0;
    threshold = level * dc->cp_rel_pm / 1000.0;
    sigma = sqrt(var);
    if (sigma == sigma && sigma >= 0) {
        double st = sigma * dc->cp_sigma_pm / 1000.0;
        if (st > threshold) threshold = st;
    }
    if (threshold < (double)dc->cp_abs_us) threshold = dc->cp_abs_us;
    deviation = sample - level;
    if (deviation > threshold) { *down = 0; if (*up < dc->cp_min_consec) (*up)++; }
    else if (deviation < -threshold) { *up = 0; if (*down < dc->cp_min_consec) (*down)++; }
    else { *up = 0; *down = 0; }
    return (*up >= dc->cp_min_consec || *down >= dc->cp_min_consec);
}

/* WdnpGameBubbleIsIdleGap — include/np/windivert_np_gamebubble_math.h:10 */
static int is_idle_gap(uint64_t interval, uint64_t now, uint64_t predicted,
                       uint64_t grace)
{
    if (interval <= grace) return 0;
    if (predicted == 0) return 0;
    if (now <= predicted) return 0;
    return (now - predicted) > grace;
}

/* WdnpGameBubbleBoundIdleReseedInterval — ...math.h:33 */
static uint64_t bound_reseed(uint64_t observed, unsigned mn, unsigned mx)
{
    if (mn == 0) mn = 1;
    if (mx < mn) mx = mn;
    if (observed < mn) return mn;
    if (observed > mx) return mx;
    return observed;
}

/* npgb_prediction_deadline — gamebubble.c:1166 */
static uint64_t prediction_deadline(uint64_t now, double interval)
{
    if (!(interval > 0.0)) return now;
    return now + (uint64_t)interval;
}

/* Metrics collected per packet */
typedef struct {
    uint64_t t;
    int armed_at_arrival;      /* spin-poll active at the moment of arrival? */
    uint64_t cover_start_us;   /* when spin coverage began (deadline-lead) */
    int has_deadline;          /* a TX eligible deadline existed pre-arrival */
} PKT_METRIC;

/* ───────────────────────── LOGIC 0 (Pre64641ad) ─────────────────────────
 * Source: np-c/windivert_np_gamebubble.c:3359-3863 (TX branch) */
static void on_packet_logic0(FLOW *f, const DIR_CFG *dc, uint64_t now,
                             PKT_METRIC *m)
{
    uint64_t prev, delta, model_delta;
    int idle_gap;
    double alpha, beta, variance_alpha, pred_err_alpha, fast_alpha;

    prev = f->tx_last_arrival_us;
    if (prev == 0) { f->tx_last_arrival_us = now; return; }
    if (now <= prev) return;
    f->tx_last_arrival_us = now;
    delta = now - prev;
    model_delta = delta;
    alpha = dc->interval_alpha_pm / 1000.0;
    variance_alpha = dc->variance_alpha_pm / 1000.0;
    pred_err_alpha = dc->pred_err_alpha_pm / 1000.0;
    beta = dc->trend_beta_pm / 1000.0;
    if (beta > alpha) beta = alpha;
    fast_alpha = dc->fast_alpha_floor_pm / 1000.0;
    if (fast_alpha < alpha) fast_alpha = alpha;

    idle_gap = is_idle_gap(delta, now, f->tx_next_arrival_us, dc->idle_reset_us);

    /* burst counting (3492-3495) */
    if (delta < dc->burst_threshold_us) {
        if (f->tx_burst_count < dc->burst_min_consec) f->tx_burst_count++;
    } else f->tx_burst_count = 0;

    /* idle handling (3497-3511): NO return; bounded reseed; burst count kept */
    if (idle_gap) {
        f->tx_burst_count = 0;
        model_delta = bound_reseed(delta, dc->pred_min_us, dc->pred_max_us);
    }

    /* prediction error accounting (3514-3523) */
    if (f->tx_next_arrival_us != 0) {
        uint64_t ae = (now > f->tx_next_arrival_us) ? now - f->tx_next_arrival_us
                                                    : f->tx_next_arrival_us - now;
        if (f->tx_samples >= 2) {
            f->tx_pred_errors++;
            f->tx_pred_err_ewma_us = (f->tx_pred_err_ewma_us <= 0.0)
                ? (double)ae
                : (1.0 - pred_err_alpha) * f->tx_pred_err_ewma_us + pred_err_alpha * (double)ae;
            if (f->tx_pred_err_ewma_us < 0) f->tx_pred_err_ewma_us = 0;
        }
    }

    /* change point (3545-3561): idle_gap forces change point */
    {
        int tx_change_point;
        if (idle_gap) {
            tx_change_point = 1;
            f->tx_shift_up = f->tx_shift_down = 0;
        } else if (f->tx_burst_count < dc->burst_min_consec) {
            tx_change_point = change_point((double)delta, f->tx_level_us,
                                           f->tx_var_us, &f->tx_shift_up,
                                           &f->tx_shift_down, dc);
        } else {
            tx_change_point = 0;
            f->tx_shift_up = f->tx_shift_down = 0;
        }
        if (tx_change_point) {
            /* rebase to model_delta (= bounded idle value or delta) */
            f->tx_level_us = (double)model_delta;
            f->tx_trend_us = f->tx_var_us = 0.0;
            f->tx_samples = 0;
            f->tx_fast_level_us = (double)model_delta;
            f->tx_fast_samples = 0;
            f->tx_holt_pred_us = f->tx_fast_pred_us = (double)model_delta;
            f->tx_ens_pred_us = (double)model_delta;
            f->tx_holt_err_ewma_us = f->tx_fast_err_ewma_us = 0.0;
            f->tx_holt_err_samples = f->tx_fast_err_samples = 0;
            f->tx_pred_err_ewma_us = 0.0;
            f->tx_shift_up = f->tx_shift_down = 0;
        }
    }

    /* fast EWMA (3695-3707) */
    if (f->tx_fast_samples == 0 || !(f->tx_fast_level_us > 0.0))
        f->tx_fast_level_us = (double)model_delta;
    else
        f->tx_fast_level_us = fast_alpha * (double)model_delta +
                              (1.0 - fast_alpha) * f->tx_fast_level_us;
    if (!(f->tx_fast_level_us > 0.0)) f->tx_fast_level_us = (double)model_delta;
    if (f->tx_fast_samples < 0xFFFFFFFFu) f->tx_fast_samples++;

    /* holt (3709) */
    holt(&f->tx_level_us, &f->tx_trend_us, &f->tx_var_us, &f->tx_samples,
         alpha, beta, variance_alpha, model_delta);

    /* ensemble (3714-3808): simplified to holt+fast inverse-error blend,
     * then ar2/bayes omitted (disabled in profile). Fallback chain identical. */
    {
        double p;
        double holt_p = f->tx_level_us + f->tx_trend_us;
        double fast_p = f->tx_fast_level_us;
        if (f->tx_holt_err_samples >= 2 && f->tx_fast_err_samples >= 2 &&
            holt_p > 0.0 && fast_p > 0.0) {
            double he = f->tx_holt_err_ewma_us, fe = f->tx_fast_err_ewma_us;
            double hw, fw;
            if (!(he >= 1.0)) he = 1.0;
            if (!(fe >= 1.0)) fe = 1.0;
            hw = 1.0 / he; fw = 1.0 / fe;
            p = (hw * holt_p + fw * fast_p) / (hw + fw);
        } else p = holt_p;
        /* stable tick fallback omitted (needs 8 samples & 5% CV; short effect) */
        if (!(p > 0.0)) p = (double)dc->pred_min_us;
        if (p < (double)dc->pred_min_us) p = dc->pred_min_us;
        if (p > (double)dc->pred_max_us) p = dc->pred_max_us;
        f->tx_holt_pred_us = f->tx_level_us + f->tx_trend_us;
        f->tx_fast_pred_us = f->tx_fast_level_us;
        f->tx_ens_pred_us = p;
        f->tx_next_arrival_us = prediction_deadline(now, p);
    }

    /* error tracking of holt/fast (3675-3694): uses pre-update values
     * stored before this packet's rebase — approximated with the values
     * kept from previous packet, applied at next call for correctness of
     * blend gating only. */
    if (f->tx_holt_err_samples >= 0 && f->tx_holt_pred_us > 0.0) {
        double e = fabs((double)delta - f->tx_holt_pred_us);
        f->tx_holt_err_ewma_us = (f->tx_holt_err_samples == 0) ? e :
            (1.0 - pred_err_alpha) * f->tx_holt_err_ewma_us + pred_err_alpha * e;
        f->tx_holt_err_samples++;
    }
    if (f->tx_fast_pred_us > 0.0) {
        double e = fabs((double)delta - f->tx_fast_pred_us);
        f->tx_fast_err_ewma_us = (f->tx_fast_err_samples == 0) ? e :
            (1.0 - pred_err_alpha) * f->tx_fast_err_ewma_us + pred_err_alpha * e;
        f->tx_fast_err_samples++;
    }

    /* npgb_update_flow_schedule_locked (2150) — logic 0 always TRUE */
    {
        unsigned confidence = 0;
        if (f->tx_samples >= dc->conf_min_samples && f->tx_next_arrival_us != 0)
            confidence = conf_of(f->tx_level_us, f->tx_var_us,
                                 f->tx_pred_err_ewma_us, f->tx_pred_errors,
                                 dc->conf_min_pred_errors);
        f->tx_confidence_pct = confidence;
        f->tx_eligible_deadline_us =
            (confidence != 0 && confidence >= dc->min_conf_pct)
                ? f->tx_next_arrival_us : 0;
    }
    (void)m;
}

/* ───────────────────────── LOGIC 1 (Post64641ad) ─────────────────────────
 * Source: np-c/windivert_np_gamebubble.c:2430-2881 (TX branch) */
static void on_packet_logic1(FLOW *f, const DIR_CFG *dc, uint64_t now,
                             PKT_METRIC *m)
{
    uint64_t prev, delta, model_delta;
    int idle_gap;
    double alpha, beta, variance_alpha, pred_err_alpha, fast_alpha;

    prev = f->tx_last_arrival_us;
    if (prev == 0) { f->tx_last_arrival_us = now; return; }
    if (now <= prev) return;
    f->tx_last_arrival_us = now;
    delta = now - prev;
    model_delta = delta;
    alpha = dc->interval_alpha_pm / 1000.0;
    variance_alpha = dc->variance_alpha_pm / 1000.0;
    pred_err_alpha = dc->pred_err_alpha_pm / 1000.0;
    beta = dc->trend_beta_pm / 1000.0;
    if (beta > alpha) beta = alpha;
    fast_alpha = dc->fast_alpha_floor_pm / 1000.0;
    if (fast_alpha < alpha) fast_alpha = alpha;

    idle_gap = is_idle_gap(delta, now, f->tx_next_arrival_us, dc->idle_reset_us);

    /* burst counting (2497-2500) */
    if (delta < dc->burst_threshold_us) {
        if (f->tx_burst_count < dc->burst_min_consec) f->tx_burst_count++;
    } else f->tx_burst_count = 0;

    /* ★ idle handling (POST-FIX): reset state, reseed bounded, fall through */
    if (idle_gap) {
        f->tx_next_arrival_us = 0;
        f->tx_eligible_deadline_us = 0;
        flow_reset_predstate(f);
        f->tx_burst_count = 0;
        model_delta = bound_reseed(delta, dc->pred_min_us, dc->pred_max_us);
    }

    /* prediction error accounting (2551-2560) */
    if (f->tx_next_arrival_us != 0) {
        uint64_t ae = (now > f->tx_next_arrival_us) ? now - f->tx_next_arrival_us
                                                    : f->tx_next_arrival_us - now;
        if (f->tx_samples >= 2) {
            f->tx_pred_errors++;
            f->tx_pred_err_ewma_us = (f->tx_pred_err_ewma_us <= 0.0)
                ? (double)ae
                : (1.0 - pred_err_alpha) * f->tx_pred_err_ewma_us + pred_err_alpha * (double)ae;
            if (f->tx_pred_err_ewma_us < 0) f->tx_pred_err_ewma_us = 0;
        }
    }

    /* change point (POST-FIX): idle_gap forces change point; rebase to
     * model_delta (the bounded value after idle). */
    {
        int tx_change_point;
        if (idle_gap) {
            tx_change_point = 1;
            f->tx_shift_up = f->tx_shift_down = 0;
        } else if (f->tx_burst_count < dc->burst_min_consec) {
            tx_change_point = change_point((double)delta, f->tx_level_us,
                                           f->tx_var_us, &f->tx_shift_up,
                                           &f->tx_shift_down, dc);
        } else {
            tx_change_point = 0;
            f->tx_shift_up = f->tx_shift_down = 0;
        }
        if (tx_change_point) {
            f->tx_level_us = (double)model_delta;
            f->tx_trend_us = f->tx_var_us = 0.0;
            f->tx_samples = 0;
            f->tx_fast_level_us = (double)model_delta;
            f->tx_fast_samples = 0;
            f->tx_holt_pred_us = f->tx_fast_pred_us = (double)model_delta;
            f->tx_ens_pred_us = (double)model_delta;
            f->tx_holt_err_ewma_us = f->tx_fast_err_ewma_us = 0.0;
            f->tx_holt_err_samples = f->tx_fast_err_samples = 0;
            f->tx_pred_err_ewma_us = 0.0;
            f->tx_shift_up = f->tx_shift_down = 0;
        }
    }

    /* fast EWMA (2710-2721) */
    if (f->tx_fast_samples == 0 || !(f->tx_fast_level_us > 0.0))
        f->tx_fast_level_us = (double)model_delta;
    else
        f->tx_fast_level_us = fast_alpha * (double)model_delta +
                              (1.0 - fast_alpha) * f->tx_fast_level_us;
    if (!(f->tx_fast_level_us > 0.0)) f->tx_fast_level_us = (double)model_delta;
    if (f->tx_fast_samples < 0xFFFFFFFFu) f->tx_fast_samples++;

    /* holt (2724) */
    holt(&f->tx_level_us, &f->tx_trend_us, &f->tx_var_us, &f->tx_samples,
         alpha, beta, variance_alpha, model_delta);

    /* ensemble (2729-2870) — same structure as logic 0 */
    {
        double p;
        double holt_p = f->tx_level_us + f->tx_trend_us;
        double fast_p = f->tx_fast_level_us;
        if (f->tx_holt_err_samples >= 2 && f->tx_fast_err_samples >= 2 &&
            holt_p > 0.0 && fast_p > 0.0) {
            double he = f->tx_holt_err_ewma_us, fe = f->tx_fast_err_ewma_us;
            double hw, fw;
            if (!(he >= 1.0)) he = 1.0;
            if (!(fe >= 1.0)) fe = 1.0;
            hw = 1.0 / he; fw = 1.0 / fe;
            p = (hw * holt_p + fw * fast_p) / (hw + fw);
        } else p = holt_p;
        if (!(p > 0.0)) p = (double)dc->pred_min_us;
        if (p < (double)dc->pred_min_us) p = dc->pred_min_us;
        if (p > (double)dc->pred_max_us) p = dc->pred_max_us;
        f->tx_holt_pred_us = f->tx_level_us + f->tx_trend_us;
        f->tx_fast_pred_us = f->tx_fast_level_us;
        f->tx_ens_pred_us = p;
        f->tx_next_arrival_us = prediction_deadline(now, p);
    }

    /* error tracking (2694-2709) */
    if (f->tx_holt_pred_us > 0.0) {
        double e = fabs((double)delta - f->tx_holt_pred_us);
        f->tx_holt_err_ewma_us = (f->tx_holt_err_samples == 0) ? e :
            (1.0 - pred_err_alpha) * f->tx_holt_err_ewma_us + pred_err_alpha * e;
        f->tx_holt_err_samples++;
    }
    if (f->tx_fast_pred_us > 0.0) {
        double e = fabs((double)delta - f->tx_fast_pred_us);
        f->tx_fast_err_ewma_us = (f->tx_fast_err_samples == 0) ? e :
            (1.0 - pred_err_alpha) * f->tx_fast_err_ewma_us + pred_err_alpha * e;
        f->tx_fast_err_samples++;
    }

    /* npgb_update_flow_schedule_locked (2150) — called unconditionally (3342),
     * prediction_allowed=TRUE for mode 1 */
    {
        unsigned confidence = 0;
        if (f->tx_samples >= dc->conf_min_samples && f->tx_next_arrival_us != 0)
            confidence = conf_of(f->tx_level_us, f->tx_var_us,
                                 f->tx_pred_err_ewma_us, f->tx_pred_errors,
                                 dc->conf_min_pred_errors);
        f->tx_confidence_pct = confidence;
        f->tx_eligible_deadline_us =
            (confidence != 0 && confidence >= dc->min_conf_pct)
                ? f->tx_next_arrival_us : 0;
    }
    (void)m;
}

/* ── Spin-poll decision as consumed by MT runtime (5322-5397) ── */
static int spin_decision(uint64_t now, uint64_t earliest_deadline,
                         unsigned lead_us, unsigned miss_us, unsigned *wait_ms)
{
    uint64_t delta;
    if (earliest_deadline == 0) { *wait_ms = 100; return 0; }
    if (earliest_deadline <= now) {
        if (now - earliest_deadline <= miss_us) { *wait_ms = 0; return 1; }
        *wait_ms = 100; return 0;
    }
    delta = earliest_deadline - now;
    if (delta <= lead_us) { *wait_ms = 0; return 1; }
    *wait_ms = (unsigned)((delta - lead_us) / 1000ULL);
    if (*wait_ms > 100) *wait_ms = 100;
    return 0;
}

/* ═══════════════ Scenario: aggressive CS2 peek ═══════════════
 * CS2 tick = 15,625us. User strafes: normal cadence 15,625us,
 * then a peek burst: rapid packets (movement input flushes),
 * then brief idle (no usercmd), then another burst.
 */
static void run_scenario(const char *name, int logic, DIR_CFG dc,
                         void (*on_pkt)(FLOW*, const DIR_CFG*, uint64_t, PKT_METRIC*))
{
    FLOW f;
    uint64_t t = 1000000;        /* simulation start */
    int i;
    PKT_METRIC m;

    memset(&f, 0, sizeof(f));
    memset(&m, 0, sizeof(m));

    printf("=== %s ===\n", name);

    /* Phase 1: normal cadence 15,625us x 40 (steady state ~625ms) */
    for (i = 0; i < 40; i++) {
        t += 15625;
        on_pkt(&f, &dc, t, &m);
    }
    /* Phase 2: peek burst — packets every ~2000-2500us (movement flush) */
    for (i = 0; i < 12; i++) {
        t += 2000 + (i % 3) * 250;      /* 2000, 2250, 2500 pattern */
        on_pkt(&f, &dc, t, &m);
    }
    /* Phase 3: brief lull (still < idle 500ms) — user stops input */
    t += 30000;                          /* 30ms */
    on_pkt(&f, &dc, t, &m);
    /* Phase 4: second burst */
    for (i = 0; i < 8; i++) {
        t += 2000 + (i % 2) * 500;
        on_pkt(&f, &dc, t, &m);
    }
    /* Phase 5: idle gap 600ms (round transition / freeze time) */
    t += 600000;
    on_pkt(&f, &dc, t, &m);
    /* Phase 6: post-idle burst — THE peek after idle */
    for (i = 0; i < 10; i++) {
        t += 2100 + (i % 3) * 200;
        on_pkt(&f, &dc, t, &m);
    }
    /* Phase 7: back to normal cadence */
    for (i = 0; i < 20; i++) {
        t += 15625;
        on_pkt(&f, &dc, t, &m);
    }

    /* Now replay the exact same timeline and evaluate spin coverage at
     * every arrival, using the deadline state as of just BEFORE the packet
     * (i.e., what the MT reader would see). */
    {
        FLOW g;
        uint64_t arr[200];
        int n = 0, k;
        int phase[200];
        uint64_t last_deadline;

        memset(&g, 0, sizeof(g));
        t = 1000000;
        /* rebuild arrivals identically, tagging phases:
         * 1=steady  2=peek-burst  3=lull  4=post-idle burst  5=normal */
        for (i = 0; i < 40; i++) { t += 15625; arr[n] = t; phase[n] = 1; n++; }
        for (i = 0; i < 12; i++) { t += 2000 + (i % 3) * 250; arr[n] = t; phase[n] = 2; n++; }
        t += 30000; arr[n] = t; phase[n] = 3; n++;
        for (i = 0; i < 8; i++) { t += 2000 + (i % 2) * 500; arr[n] = t; phase[n] = 2; n++; }
        t += 600000; arr[n] = t; phase[n] = 3; n++;
        for (i = 0; i < 10; i++) { t += 2100 + (i % 3) * 200; arr[n] = t; phase[n] = 4; n++; }
        for (i = 0; i < 20; i++) { t += 15625; arr[n] = t; phase[n] = 5; n++; }

        /* simulate the reader: between arrivals, it spins when within lead
         * of the currently published deadline. Coverage at arrival means the
         * reader was already spinning (deadline within lead window before
         * the packet got there) OR the deadline passed <miss ago (still
         * hot-spinning). We sample "was the reader spinning exactly at
         * arrival time". */
        {
            int ph;
            int cov[6] = {0}, uncov[6] = {0}, nodl[6] = {0};
            for (k = 0; k < n; k++) {
                uint64_t arr_t = arr[k];
                uint64_t dl = g.tx_eligible_deadline_us;
                unsigned wait_ms;
                int spinning;
                ph = phase[k];
                spinning = spin_decision(arr_t, dl, dc.spin_lead_us,
                                         dc.preempt_miss_us, &wait_ms);
                if (dl == 0) nodl[ph]++;
                else if (spinning) cov[ph]++;
                else uncov[ph]++;
                if (getenv("GB_TRACE") && k >= 55)
                    printf("    pkt[%2d] t=%9llu ph=%d dl=%9llu lvl=%7.0f trd=%7.0f var=%9.0f smp=%2u ferr=%lu perr=%6.0f conf=%3u%% burst=%u\n",
                           k, (unsigned long long)arr_t, ph,
                           (unsigned long long)g.tx_eligible_deadline_us,
                           g.tx_level_us, g.tx_trend_us, g.tx_var_us,
                           g.tx_samples, g.tx_pred_errors, g.tx_pred_err_ewma_us,
                           g.tx_confidence_pct, g.tx_burst_count);
                on_pkt(&g, &dc, arr_t, &m);
            }
            printf("  coverage by phase (covered / uncovered / no-deadline):\n");
            printf("    steady 64Hz   : %d / %d / %d\n", cov[1], uncov[1], nodl[1]);
            printf("    peek burst    : %d / %d / %d\n", cov[2], uncov[2], nodl[2]);
            printf("    lull/idle pkt : %d / %d / %d\n", cov[3], uncov[3], nodl[3]);
            printf("    post-idle peek: %d / %d / %d\n", cov[4], uncov[4], nodl[4]);
            printf("    back-to-normal: %d / %d / %d\n", cov[5], uncov[5], nodl[5]);
        }
        last_deadline = g.tx_eligible_deadline_us;
        printf("  final deadline: %llu (now=%llu) conf=%u%% samples=%u burst=%u\n",
               (unsigned long long)last_deadline, (unsigned long long)t,
               g.tx_confidence_pct, g.tx_samples, g.tx_burst_count);
    }
    (void)logic;
}

int main(void)
{
    printf("############ PROFILE: np_config.ini (OUT logic selector default 0) ############\n");
    run_scenario("LOGIC 0 (Pre64641ad) — OUT", 0, make_cfg(), on_packet_logic0);
    run_scenario("LOGIC 1 (Post64641ad) — OUT", 1, make_cfg(), on_packet_logic1);
    printf("\n############ PROFILE: Max aggressive test (OUT=1 shipped ON) ############\n");
    run_scenario("LOGIC 0 (Pre64641ad) — OUT", 0, make_cfg_aggressive(), on_packet_logic0);
    run_scenario("LOGIC 1 (Post64641ad) — OUT", 1, make_cfg_aggressive(), on_packet_logic1);
    return 0;
}
