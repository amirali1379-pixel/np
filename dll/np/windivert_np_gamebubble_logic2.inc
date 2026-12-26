static VOID npgb_l2_mad_reset(WDNP_GB_L2_MAD_STATE *s)
{
    if (s) memset(s, 0, sizeof(*s));
}

static UINT64 npgb_l2_mad_clip(WDNP_GB_L2_MAD_STATE *s, UINT64 sample,
                               UINT32 window, UINT32 mad_multiplier)
{
    UINT32 count, next, i;
    double values[18], deviations[18], median, mad, radius, filtered;
    if (!s || sample == 0u) return sample;
    if (window < 5u) window = 5u;
    if (window > 18u) window = 18u;
    if (mad_multiplier < 1000u) mad_multiplier = 1000u;
    if (mad_multiplier > 10000u) mad_multiplier = 10000u;
    count = s->RobustHistoryCount;
    next = s->RobustHistoryNext;
    if (count > window || next >= window) {
        count = next = 0u;
        s->RobustHistoryCount = s->RobustHistoryNext = 0u;
    }
    filtered = (double)sample;
    if (count >= 5u) {
        for (i = 0u; i < count; ++i) values[i] = (double)s->RobustHistoryUs[i];
        median = npgb_median(values, count);
        for (i = 0u; i < count; ++i)
            deviations[i] = fabs((double)s->RobustHistoryUs[i] - median);
        mad = npgb_median(deviations, count);
        radius = 1.4826 * mad * (double)mad_multiplier / 1000.0;
        if (radius < median * 0.05) radius = median * 0.05;
        if (radius < 100.0) radius = 100.0;
        if (filtered > median + radius) filtered = median + radius;
        else if (filtered < median - radius) filtered = median - radius;
    }
    s->RobustHistoryUs[next] = sample > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (UINT32)sample;
    next = (next + 1u) % window;
    s->RobustHistoryNext = (UINT8)next;
    if (count < window) count++;
    s->RobustHistoryCount = (UINT8)count;
    return (UINT64)filtered;
}

static VOID npgb_l2_mad_observe(WDNP_GB_L2_MAD_STATE *s, UINT64 raw,
    const WDNP_CFG_GAME_BUBBLE *gc, const NPGB_DIRECTION_CFG *dc,
    BOOL change_point, BOOL burst)
{
    UINT64 clipped;
    double alpha, beta, var_alpha, err_alpha, fast_alpha;
    if (!s || !gc || !dc || raw == 0u) return;
    if (change_point || (!dc->RobustBurstLearning && burst)) npgb_l2_mad_reset(s);
    err_alpha = (double)dc->PredictionErrorEwmaAlphaPermille / 1000.0;
    if (err_alpha < 0.0) err_alpha = 0.0;
    if (err_alpha > 1.5) err_alpha = 1.5;
    if (s->HoltPredictionUs > 0.0 && npgb_double_valid(s->HoltPredictionUs)) {
        double e = fabs((double)raw - s->HoltPredictionUs);
        s->HoltErrorEwmaUs = s->HoltErrorSamples == 0u ? e :
            (1.0-err_alpha)*s->HoltErrorEwmaUs + err_alpha*e;
        if (!npgb_double_valid(s->HoltErrorEwmaUs) || s->HoltErrorEwmaUs < 0.0) s->HoltErrorEwmaUs=0.0;
        if (s->HoltErrorSamples < 0xFFFFFFFFu) s->HoltErrorSamples++;
    }
    if (s->FastPredictionUs > 0.0 && npgb_double_valid(s->FastPredictionUs)) {
        double e = fabs((double)raw - s->FastPredictionUs);
        s->FastErrorEwmaUs = s->FastErrorSamples == 0u ? e :
            (1.0-err_alpha)*s->FastErrorEwmaUs + err_alpha*e;
        if (!npgb_double_valid(s->FastErrorEwmaUs) || s->FastErrorEwmaUs < 0.0) s->FastErrorEwmaUs=0.0;
        if (s->FastErrorSamples < 0xFFFFFFFFu) s->FastErrorSamples++;
    }
    clipped = npgb_l2_mad_clip(s, raw, gc->RobustStatisticsWindowSamples,
                               gc->RobustOutlierMadMultiplierPermille);
    alpha = (double)dc->IntervalEwmaAlphaPermille / 1000.0;
    beta = (double)dc->JitterEwmaAlphaPermille / 1000.0;
    if (beta > alpha) beta = alpha;
    var_alpha = (double)dc->VarianceEwmaAlphaPermille / 1000.0;
    fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
    if (fast_alpha < alpha) fast_alpha = alpha;
    WdnpGameBubbleFastStep(&s->FastLevelUs, &s->FastSamples, fast_alpha, clipped);
    WdnpGameBubbleHoltStep(&s->HoltLevelUs, &s->HoltTrendUs, &s->HoltVarianceUs,
        &s->HoltSamples, alpha, beta, var_alpha, clipped);
    s->HoltPredictionUs = s->HoltLevelUs + s->HoltTrendUs;
    s->FastPredictionUs = s->FastLevelUs;
    if (!npgb_double_valid(s->HoltPredictionUs) || s->HoltPredictionUs <= 0.0) s->HoltPredictionUs=0.0;
    if (!npgb_double_valid(s->FastPredictionUs) || s->FastPredictionUs <= 0.0) s->FastPredictionUs=0.0;
    if (s->HoltPredictionUs > 0.0) {
        if (s->HoltPredictionUs < (double)dc->PredictionMinIntervalUs) s->HoltPredictionUs=(double)dc->PredictionMinIntervalUs;
        if (s->HoltPredictionUs > (double)dc->PredictionMaxIntervalUs) s->HoltPredictionUs=(double)dc->PredictionMaxIntervalUs;
    }
    if (s->FastPredictionUs > 0.0) {
        if (s->FastPredictionUs < (double)dc->PredictionMinIntervalUs) s->FastPredictionUs=(double)dc->PredictionMinIntervalUs;
        if (s->FastPredictionUs > (double)dc->PredictionMaxIntervalUs) s->FastPredictionUs=(double)dc->PredictionMaxIntervalUs;
    }
}

static VOID npgb_l2_cycle_reset(WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!f) return;
    WdnpGameBubbleL3CycleReset(outbound ? &f->TxL2Cycle : &f->RxL2Cycle);
    if (outbound) f->TxL2CyclePredIntervalUs=0.0;
    else f->RxL2CyclePredIntervalUs=0.0;
}

static VOID npgb_l2_cycle_observe(WDNP_GB_FLOW *f, BOOL outbound,
    UINT64 actual, BOOL idle_gap, const NPGB_DIRECTION_CFG *dc)
{
    WDNP_GB_L3_CYCLE_STATE *state;
    double *prediction;
    if (!f || !dc || actual == 0u) return;
    state = outbound ? &f->TxL2Cycle : &f->RxL2Cycle;
    prediction = outbound ? &f->TxL2CyclePredIntervalUs : &f->RxL2CyclePredIntervalUs;
    if (actual > dc->PredictionMaxIntervalUs) WdnpGameBubbleL3CycleReset(state);
    else if (idle_gap) {
        WdnpGameBubbleL3CycleBreak(state);
        WdnpGameBubbleL3CycleObserveGap(state, (double)actual);
    } else WdnpGameBubbleL3CycleObserve(state, (double)actual,
        dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
    *prediction = WdnpGameBubbleL3CyclePredict(state,
        dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
}

static VOID npgb_l2_quantile_clear_pending(WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!f) return;
    if (outbound) { f->TxL2LastBaseForecastUs=0.0; f->TxL2LastFinalForecastUs=0.0; }
    else { f->RxL2LastBaseForecastUs=0.0; f->RxL2LastFinalForecastUs=0.0; }
}

static VOID npgb_l2_quantile_score(WDNP_GB_FLOW *f, BOOL outbound, UINT64 actual)
{
    double base, final, *offset, *early_rate, *late_rate, early, late;
    UINT32 *quantile_samples, *miss_samples;
    const double alpha = 0.15;
    if (!f || actual == 0u) return;
    if (outbound) {
        base=f->TxL2LastBaseForecastUs; final=f->TxL2LastFinalForecastUs;
        offset=&f->TxL2QuantileOffsetUs; early_rate=&f->TxL2EarlyMissRateEwma;
        late_rate=&f->TxL2LateMissRateEwma; quantile_samples=&f->TxL2QuantileSamples;
        miss_samples=&f->TxL2MissSamples;
    } else {
        base=f->RxL2LastBaseForecastUs; final=f->RxL2LastFinalForecastUs;
        offset=&f->RxL2QuantileOffsetUs; early_rate=&f->RxL2EarlyMissRateEwma;
        late_rate=&f->RxL2LateMissRateEwma; quantile_samples=&f->RxL2QuantileSamples;
        miss_samples=&f->RxL2MissSamples;
    }
    if (!npgb_double_valid(base) || base<=0.0 || !npgb_double_valid(final) || final<=0.0) return;
    early=(double)actual<final?1.0:0.0; late=(double)actual>final?1.0:0.0;
    if (*miss_samples==0u) { *early_rate=early; *late_rate=late; }
    else {
        *early_rate=(1.0-alpha)*(*early_rate)+alpha*early;
        *late_rate=(1.0-alpha)*(*late_rate)+alpha*late;
    }
    if (!npgb_double_valid(*early_rate)||*early_rate<0.0) *early_rate=0.0;
    if (!npgb_double_valid(*late_rate)||*late_rate<0.0) *late_rate=0.0;
    if (*miss_samples<0xFFFFFFFFu) (*miss_samples)++;
    WdnpGameBubbleL3UpdateQuantileOffset(base,(double)actual,*early_rate,*late_rate,
        alpha,offset,quantile_samples);
    npgb_l2_quantile_clear_pending(f,outbound);
}

static double npgb_l2_quantile_publish(WDNP_GB_FLOW *f, BOOL outbound,
    double base, UINT32 min_us, UINT32 max_us, BOOL enabled)
{
    double result, offset;
    if (!f) return base;
    if (!enabled || !npgb_double_valid(base) || base<=0.0) {
        npgb_l2_quantile_clear_pending(f,outbound);
        return base;
    }
    offset=outbound?f->TxL2QuantileOffsetUs:f->RxL2QuantileOffsetUs;
    result=WdnpGameBubbleL3ApplyQuantileOffset(base,offset,min_us,max_us);
    if (outbound) { f->TxL2LastBaseForecastUs=base; f->TxL2LastFinalForecastUs=result; }
    else { f->RxL2LastBaseForecastUs=base; f->RxL2LastFinalForecastUs=result; }
    return result;
}

static VOID npgb_l2_legacy_state_load(const WDNP_GB_L2_LEGACY_STATE *state, WDNP_GB_FLOW *flow)
{
#define NPGB_L2_LOAD_FIELD(type, name) flow->name = state->name;
    NPGB_L2_LEGACY_STATE_FIELDS(NPGB_L2_LOAD_FIELD)
#undef NPGB_L2_LOAD_FIELD
    memcpy(flow->TxRobustHistoryUs, state->TxRobustHistoryUs, sizeof(flow->TxRobustHistoryUs));
    memcpy(flow->RxRobustHistoryUs, state->RxRobustHistoryUs, sizeof(flow->RxRobustHistoryUs));
}

static VOID npgb_l2_legacy_state_store(WDNP_GB_L2_LEGACY_STATE *state, const WDNP_GB_FLOW *flow)
{
#define NPGB_L2_STORE_FIELD(type, name) state->name = flow->name;
    NPGB_L2_LEGACY_STATE_FIELDS(NPGB_L2_STORE_FIELD)
#undef NPGB_L2_STORE_FIELD
    memcpy(state->TxRobustHistoryUs, flow->TxRobustHistoryUs, sizeof(state->TxRobustHistoryUs));
    memcpy(state->RxRobustHistoryUs, flow->RxRobustHistoryUs, sizeof(state->RxRobustHistoryUs));
}

static VOID npgb_l2_legacy_reset_direction(WDNP_GB_L2_LEGACY_STATE *state, BOOL outbound)
{
    WDNP_GB_FLOW scratch;
    if (!state) return;
    memset(&scratch,0,sizeof(scratch));
    npgb_l2_legacy_state_load(state,&scratch);
    npgb_reset_direction_models(&scratch,outbound,TRUE,TRUE,TRUE,TRUE);
    npgb_ar2_reset(&scratch,outbound);
    /* Lag-pattern state is cross-directional; either disabled direction
     * invalidates the paired observations before the direction is re-enabled. */
    scratch.TxLastIntervalUs = scratch.RxLastIntervalUs = 0u;
    scratch.TxIntervalObservedAtUs = 0u;
    scratch.LagPatternPairCount = scratch.LagPatternErrorSamples = 0u;
    scratch.LagPatternXMean = scratch.LagPatternYMean = 0.0;
    scratch.LagPatternX2Mean = scratch.LagPatternY2Mean = 0.0;
    scratch.LagPatternXYMean = scratch.LagPatternPredIntervalUs = 0.0;
    scratch.LagPatternPredErrorEwmaUs = 0.0;
    npgb_l2_legacy_state_store(state,&scratch);
}

static VOID npgb_l2_reset_direction_state(WDNP_GB_FLOW *f, BOOL outbound)
{
    if(!f)return;
    WdnpGameBubbleTechFlowResetDirection(&f->Tech, outbound);
    npgb_l2_legacy_reset_direction(&f->L2LegacyShadow,outbound);
    npgb_l2_union_reset(f,outbound);
    npgb_l2_residual_reset(f,outbound);
    npgb_l2_mad_reset(outbound?&f->TxL2Mad:&f->RxL2Mad);
    npgb_l2_cycle_reset(f,outbound);
    npgb_l2_quantile_clear_pending(f,outbound);
    if(outbound) {
        f->TxL2BayesPredIntervalUs=f->TxL2BestOfPredIntervalUs=0.0;
        f->TxL2AdaptivePredIntervalUs=0.0;
        f->TxL2QuantileOffsetUs=f->TxL2EarlyMissRateEwma=f->TxL2LateMissRateEwma=0.0;
        f->TxL2QuantileSamples=f->TxL2MissSamples=0u;
    } else {
        f->RxL2BayesPredIntervalUs=f->RxL2BestOfPredIntervalUs=0.0;
        f->RxL2AdaptivePredIntervalUs=0.0;
        f->RxL2QuantileOffsetUs=f->RxL2EarlyMissRateEwma=f->RxL2LateMissRateEwma=0.0;
        f->RxL2QuantileSamples=f->RxL2MissSamples=0u;
    }
}

static BOOL npgb_l2_legacy_shadow_step(const WDNP_CFG_GAME_BUBBLE *gc, const WDNP_FLOW_KEY *key, UINT8 dir, UINT64 now_us, WDNP_GB_L2_LEGACY_STATE *state, double *forecast_out)
{
    WDNP_GB_FLOW scratch;
    WDNP_GB_FLOW *f = &scratch;
#define NPGB_L2_LEGACY_RETURN() do { if (forecast_out) *forecast_out = (dir == 0) ? f->TxEnsemblePredIntervalUs : f->RxEnsemblePredIntervalUs; npgb_l2_legacy_state_store(state, f); return TRUE; } while (0)
    UINT64 idle_limit_us, prev, delta, model_delta;
    BOOL idle_gap;
    double alpha, beta;
    double variance_alpha, prediction_error_alpha;
    NPGB_DIRECTION_CFG direction_cfg;

    const NPGB_DIRECTION_CFG *dc;
    BOOL do_bayes, do_pll, do_long, do_robust;
    if (!gc || !state || !key || !gc->Enabled || now_us == 0) return FALSE;
    do_bayes = gc->EnableBayesianEnsemble;
    do_pll = gc->EnablePhaseLockedPrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_long = gc->EnableLongTimescalePrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_robust = gc->EnableRobustStatistics && key->Protocol == WDNP_IPPROTO_UDP;
    if ((dir == 0 && !gc->EnableOutbound) ||
        (dir != 0 && !gc->EnableInbound))
        return FALSE;
    npgb_get_direction_cfg(gc, dir == 0, &direction_cfg);
    dc = &direction_cfg;
    idle_limit_us = (UINT64)dc->IdleResetMs * 1000ULL;
    variance_alpha = (double)dc->VarianceEwmaAlphaPermille / 1000.0;
    prediction_error_alpha = (double)dc->PredictionErrorEwmaAlphaPermille / 1000.0;
    if (variance_alpha < 0.0) variance_alpha = 0.0;
    if (variance_alpha > 1.5) variance_alpha = 1.5;
    if (prediction_error_alpha < 0.0) prediction_error_alpha = 0.0;
    if (prediction_error_alpha > 1.5) prediction_error_alpha = 1.5;
    alpha = (double)dc->IntervalEwmaAlphaPermille / 1000.0;
    beta = (double)dc->JitterEwmaAlphaPermille / 1000.0;
    if (beta > alpha) beta = alpha;
    memset(&scratch, 0, sizeof(scratch));
    npgb_l2_legacy_state_load(state, &scratch);
    f->InUse = TRUE;

    if (dir == 0) {
        /* ─── C2S (TX) ─── */
        prev = f->TxLastArrivalUs;

        if (prev == 0) {
            f->TxLastArrivalUs = now_us;
    NPGB_L2_LEGACY_RETURN();
        }
        if (now_us <= prev) {
            if (now_us < prev && !dc->TimestampRollbackContinuity) {
                f->TxLastArrivalUs = now_us;
                npgb_reset_direction_models(f, TRUE, do_bayes, do_pll, do_long, do_robust);

            }
    NPGB_L2_LEGACY_RETURN();
        }
        f->TxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->TxNextArrivalUs, idle_limit_us);
        npgb_ar2_observe(f, gc, TRUE, delta,
            (delta < dc->BurstIntervalThresholdUs ||
             f->TxBurstCount >= dc->BurstMinConsecutiveIntervals),
            FALSE, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        f->TxLastIntervalUs = delta;
        f->TxIntervalObservedAtUs = now_us;
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) f->TxBurstCount++;
        }
        else f->TxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, TRUE, do_bayes, do_pll, do_long, do_robust);
    NPGB_L2_LEGACY_RETURN();
            }
            f->TxBurstCount = 0;
            if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        /* Prediction error + exactly-once armed hit/miss accounting. */
        if (f->TxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->TxNextArrivalUs);
            if (f->TxSamples >= dc->PredictionErrorMinSamples) {

                f->TxPredErrEwmaUs = (f->TxPredErrEwmaUs <= 0.0) ?
                    (double)ae : ((1.0 - prediction_error_alpha) *
                    f->TxPredErrEwmaUs + prediction_error_alpha * (double)ae);
                if (!npgb_double_valid(f->TxPredErrEwmaUs) || f->TxPredErrEwmaUs < 0.0) f->TxPredErrEwmaUs = 0.0;
            }
        }

        {
            BOOL tx_change_point = FALSE;
            double tx_holt_pred_before = f->TxHoltPredIntervalUs;
            double tx_fast_pred_before = f->TxFastPredIntervalUs;
            double tx_long_pred_before = f->TxLongPredIntervalUs;
            double tx_pll_pred_before = f->TxPllPredIntervalUs;
            double tx_ensemble_pred_before = f->TxEnsemblePredIntervalUs;
            if (idle_gap) {
                tx_change_point = TRUE;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            } else if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) {
                tx_change_point = npgb_change_point((double)delta,
                    f->TxLevelUs, f->TxVarUs,
                    &f->TxShiftUpCount, &f->TxShiftDownCount, dc);
            } else {
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (tx_change_point) {
                npgb_ar2_reset(f, TRUE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->TxRecoveryActive = TRUE;
                    f->TxRecoverySamples = 0;
                }
                /* Rebase predictor state only; diagnostics and burst history remain. */
                f->TxLevelUs = (double)model_delta;
                f->TxTrendUs = f->TxVarUs = 0.0;
                f->TxSamples = 0;
                f->TxFastLevelUs = (double)model_delta;
                f->TxFastSamples = 0;
                f->TxHoltPredIntervalUs = f->TxFastPredIntervalUs = (double)model_delta;
                f->TxEnsemblePredIntervalUs = (double)model_delta;
                f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
                f->TxHoltErrSamples = f->TxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
                f->TxEnsembleCalHitRatePct = 0.0;
                f->TxHoltCalSamples = f->TxFastCalSamples = 0;
                f->TxEnsembleCalSamples = 0;
                if (do_long) {
                    f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                    f->TxLongSamples = f->TxLongErrSamples = 0;
                }
                f->TxPredErrEwmaUs = 0.0;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (tx_change_point || (!dc->BayesianBurstLearning &&
                    f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, TRUE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!tx_change_point && (dc->BayesianBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (tx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(tx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesHoltHits, &f->TxBayesHoltTrials);
                npgb_bayes_score(tx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesFastHits, &f->TxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(tx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesLongHits, &f->TxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(tx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesPllHits, &f->TxBayesPllTrials);
                }
            }
            if (do_robust) {
                if (tx_change_point || (!dc->RobustBurstLearning && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_robust_reset(TRUE, f, TRUE);
                else
                    model_delta = npgb_robust_clip(TRUE, f, TRUE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
            }
            /* Long-timescale cadence learns every raw interval independently of the
             * short-term robust filter; only idle gaps are bounded for reseeding. */
            if (do_long && !dc->LongTimescaleBurstLearning &&
                f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                f->TxLongSamples = f->TxLongErrSamples = 0;
            }
            if (do_long && (dc->LongTimescaleBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = dc->LongTimescaleRawCadence ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!tx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(tx_long_pred_before) &&
                        tx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - tx_long_pred_before);
                        f->TxLongPredErrEwmaUs = (f->TxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->TxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->TxLongPredErrEwmaUs) || f->TxLongPredErrEwmaUs < 0.0) f->TxLongPredErrEwmaUs = 0.0;
                        if (f->TxLongErrSamples < 0xFFFFFFFFu) f->TxLongErrSamples++;
                    }
                    if (f->TxLongSamples == 0 || !npgb_double_valid(f->TxLongLevelUs) ||
                        f->TxLongLevelUs <= 0.0)
                        f->TxLongLevelUs = (double)long_sample;
                    else
                        f->TxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->TxLongLevelUs;
                    if (f->TxLongSamples < 0xFFFFFFFFu) f->TxLongSamples++;
                    f->TxLongPredIntervalUs = f->TxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && tx_change_point))
                    npgb_phase_pll_clear(f, TRUE);
                else
                    npgb_phase_pll_update(f, TRUE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!tx_change_point || dc->ChangePointPriorForecastCalibration) {
                npgb_calibration_update(tx_holt_pred_before, (double)delta, dc,
                    &f->TxHoltCalHitRatePct, &f->TxHoltCalSamples);
                npgb_calibration_update(tx_fast_pred_before, (double)delta, dc,
                    &f->TxFastCalHitRatePct, &f->TxFastCalSamples);
                npgb_calibration_update(tx_ensemble_pred_before, (double)delta, dc,
                    &f->TxEnsembleCalHitRatePct, &f->TxEnsembleCalSamples);
            }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_holt_pred_before) &&
            tx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - tx_holt_pred_before);
            f->TxHoltPredErrEwmaUs = (f->TxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxHoltPredErrEwmaUs) || f->TxHoltPredErrEwmaUs < 0.0) f->TxHoltPredErrEwmaUs = 0.0;
            if (f->TxHoltErrSamples < 0xFFFFFFFFu) f->TxHoltErrSamples++;
        }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_fast_pred_before) &&
            tx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - tx_fast_pred_before);
            f->TxFastPredErrEwmaUs = (f->TxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxFastPredErrEwmaUs) || f->TxFastPredErrEwmaUs < 0.0) f->TxFastPredErrEwmaUs = 0.0;
            if (f->TxFastErrSamples < 0xFFFFFFFFu) f->TxFastErrSamples++;
        }
        if (f->TxFastSamples == 0 || !npgb_double_valid(f->TxFastLevelUs) ||
            f->TxFastLevelUs <= 0.0)
            f->TxFastLevelUs = (double)model_delta;
        else
            {
                double fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
                if (fast_alpha < alpha) fast_alpha = alpha;
                f->TxFastLevelUs = fast_alpha * (double)model_delta +
                                   (1.0 - fast_alpha) * f->TxFastLevelUs;
                if (!npgb_double_valid(f->TxFastLevelUs) || f->TxFastLevelUs <= 0.0) f->TxFastLevelUs = (double)model_delta;
            }
        if (f->TxFastSamples < 0xFFFFFFFFu) f->TxFastSamples++;
        }

        npgb_holt(&f->TxLevelUs, &f->TxTrendUs, &f->TxVarUs,
                   &f->TxSamples, alpha, beta, variance_alpha, model_delta);

        /* Keep the ensemble active during bursts; every component continues to
         * learn and its recent forecast error determines its influence. */
        {
            double p;
            double holt_p = f->TxLevelUs + f->TxTrendUs;
            double fast_p = f->TxFastLevelUs;
            if (!dc->EnsembleBurstPrediction && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                p = (double)delta;
            } else if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->TxLongPredIntervalUs,
                    f->TxPllPredIntervalUs,
                    f->TxBayesHoltHits, f->TxBayesHoltTrials,
                    f->TxBayesFastHits, f->TxBayesFastTrials,
                    f->TxBayesLongHits, f->TxBayesLongTrials,
                    f->TxBayesPllHits, f->TxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
            } else if (f->TxHoltErrSamples >= 2 && f->TxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he = f->TxHoltPredErrEwmaUs;
                double fe = f->TxFastPredErrEwmaUs;
                double holt_weight, fast_weight, denom;
                if (!npgb_double_valid(he) || he < 1.0) he = 1.0;
                if (!npgb_double_valid(fe) || fe < 1.0) fe = 1.0;
                holt_weight = 1.0 / he;
                fast_weight = 1.0 / fe;
                if (dc->EnablePredictionCalibration &&
                    f->TxHoltCalSamples >= dc->CalibrationMinSamples &&
                    f->TxFastCalSamples >= dc->CalibrationMinSamples) {
                    holt_weight *= f->TxHoltCalHitRatePct / 100.0;
                    fast_weight *= f->TxFastCalHitRatePct / 100.0;
                }
                denom = holt_weight + fast_weight;
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->TxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->TxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->TxLongPredIntervalUs) &&
                        f->TxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxLongPredErrEwmaUs)) {
                        double long_error = f->TxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->TxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->TxPllSamples >= gc->PhasePllMinSamples &&
                        f->TxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->TxPllPredIntervalUs) && f->TxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->TxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->TxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble && do_long && do_pll &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->TxLongPredIntervalUs, f->TxPllPredIntervalUs };
                double errors[4] = { f->TxHoltPredErrEwmaUs,
                    f->TxFastPredErrEwmaUs, f->TxLongPredErrEwmaUs,
                    f->TxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->TxHoltErrSamples,
                    f->TxFastErrSamples,
                    (f->TxLongSamples < f->TxLongErrSamples) ? f->TxLongSamples : f->TxLongErrSamples,
                    (f->TxPllSamples < f->TxPllErrSamples) ? f->TxPllSamples : f->TxPllErrSamples
                };
                double best_prediction;
                if (npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction))
                    p = best_prediction;
            }
            if (gc->EnableAdaptiveModelSelection)
                npgb_adaptive_model_select(f, gc, TRUE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    gc->EnableAdaptiveModelSelection);
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, TRUE, &p,
                    f->TxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->TxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->TxLevelUs, f->TxVarUs, f->TxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->TxHoltPredIntervalUs = f->TxLevelUs + f->TxTrendUs;
            f->TxFastPredIntervalUs = f->TxFastLevelUs;
            f->TxEnsemblePredIntervalUs = p;
            f->TxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }

    } else {
        /* ─── S2C (RX) ─── */
        prev = f->RxLastArrivalUs;

        if (prev == 0) {
            f->RxLastArrivalUs = now_us;
    NPGB_L2_LEGACY_RETURN();
        }
        if (now_us <= prev) {
            if (now_us < prev && !dc->TimestampRollbackContinuity) {
                f->RxLastArrivalUs = now_us;
                npgb_reset_direction_models(f, FALSE, do_bayes, do_pll, do_long, do_robust);

            }
    NPGB_L2_LEGACY_RETURN();
        }
        f->RxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->RxNextArrivalUs, idle_limit_us);
        npgb_ar2_observe(f, gc, FALSE, delta,
            (delta < dc->BurstIntervalThresholdUs ||
             f->RxBurstCount >= dc->BurstMinConsecutiveIntervals),
            FALSE, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        npgb_lag_pattern_observe(f, gc, now_us, delta,
            dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) f->RxBurstCount++;
        }
        else f->RxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, FALSE, do_bayes, do_pll, do_long, do_robust);
    NPGB_L2_LEGACY_RETURN();
            }
            f->RxBurstCount = 0;
            if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        if (f->RxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->RxNextArrivalUs);
            if (f->RxSamples >= dc->PredictionErrorMinSamples) {

                f->RxPredErrEwmaUs = (f->RxPredErrEwmaUs <= 0.0) ?
                    (double)ae : ((1.0 - prediction_error_alpha) *
                    f->RxPredErrEwmaUs + prediction_error_alpha * (double)ae);
                if (!npgb_double_valid(f->RxPredErrEwmaUs) || f->RxPredErrEwmaUs < 0.0) f->RxPredErrEwmaUs = 0.0;
            }
        }

        {
            BOOL rx_change_point = FALSE;
            double rx_holt_pred_before = f->RxHoltPredIntervalUs;
            double rx_fast_pred_before = f->RxFastPredIntervalUs;
            double rx_long_pred_before = f->RxLongPredIntervalUs;
            double rx_pll_pred_before = f->RxPllPredIntervalUs;
            double rx_ensemble_pred_before = f->RxEnsemblePredIntervalUs;
            if (idle_gap) {
                rx_change_point = TRUE;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            } else if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) {
                rx_change_point = npgb_change_point((double)delta,
                    f->RxLevelUs, f->RxVarUs,
                    &f->RxShiftUpCount, &f->RxShiftDownCount, dc);
            } else {
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (rx_change_point) {
                npgb_ar2_reset(f, FALSE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->RxRecoveryActive = TRUE;
                    f->RxRecoverySamples = 0;
                }
                f->RxLevelUs = (double)model_delta;
                f->RxTrendUs = f->RxVarUs = 0.0;
                f->RxSamples = 0;
                f->RxFastLevelUs = (double)model_delta;
                f->RxFastSamples = 0;
                f->RxHoltPredIntervalUs = f->RxFastPredIntervalUs = (double)model_delta;
                f->RxEnsemblePredIntervalUs = (double)model_delta;
                f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
                f->RxHoltErrSamples = f->RxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
                f->RxEnsembleCalHitRatePct = 0.0;
                f->RxHoltCalSamples = f->RxFastCalSamples = 0;
                f->RxEnsembleCalSamples = 0;
                if (do_long) {
                    f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                    f->RxLongSamples = f->RxLongErrSamples = 0;
                }
                f->RxPredErrEwmaUs = 0.0;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (rx_change_point || (!dc->BayesianBurstLearning &&
                    f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, FALSE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!rx_change_point && (dc->BayesianBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (rx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(rx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesHoltHits, &f->RxBayesHoltTrials);
                npgb_bayes_score(rx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesFastHits, &f->RxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(rx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesLongHits, &f->RxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(rx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesPllHits, &f->RxBayesPllTrials);
                }
            }
            if (do_robust) {
                if (rx_change_point || (!dc->RobustBurstLearning && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_robust_reset(TRUE, f, FALSE);
                else
                    model_delta = npgb_robust_clip(TRUE, f, FALSE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
            }
            /* Long-timescale cadence intentionally learns the raw observed
             * interval; robust clipping belongs to the short-term Holt/fast
             * model, while this predictor tracks sustained real cadence. */
            if (do_long && !dc->LongTimescaleBurstLearning &&
                f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                f->RxLongSamples = f->RxLongErrSamples = 0;
            }
            if (do_long && (dc->LongTimescaleBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = dc->LongTimescaleRawCadence ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!rx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(rx_long_pred_before) &&
                        rx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - rx_long_pred_before);
                        f->RxLongPredErrEwmaUs = (f->RxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->RxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->RxLongPredErrEwmaUs) || f->RxLongPredErrEwmaUs < 0.0) f->RxLongPredErrEwmaUs = 0.0;
                        if (f->RxLongErrSamples < 0xFFFFFFFFu) f->RxLongErrSamples++;
                    }
                    if (f->RxLongSamples == 0 || !npgb_double_valid(f->RxLongLevelUs) ||
                        f->RxLongLevelUs <= 0.0)
                        f->RxLongLevelUs = (double)long_sample;
                    else
                        f->RxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->RxLongLevelUs;
                    if (f->RxLongSamples < 0xFFFFFFFFu) f->RxLongSamples++;
                    f->RxLongPredIntervalUs = f->RxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && rx_change_point))
                    npgb_phase_pll_clear(f, FALSE);
                else
                    npgb_phase_pll_update(f, FALSE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!rx_change_point || dc->ChangePointPriorForecastCalibration) {
                npgb_calibration_update(rx_holt_pred_before, (double)delta, dc,
                    &f->RxHoltCalHitRatePct, &f->RxHoltCalSamples);
                npgb_calibration_update(rx_fast_pred_before, (double)delta, dc,
                    &f->RxFastCalHitRatePct, &f->RxFastCalSamples);
                npgb_calibration_update(rx_ensemble_pred_before, (double)delta, dc,
                    &f->RxEnsembleCalHitRatePct, &f->RxEnsembleCalSamples);
            }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_holt_pred_before) &&
            rx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - rx_holt_pred_before);
            f->RxHoltPredErrEwmaUs = (f->RxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxHoltPredErrEwmaUs) || f->RxHoltPredErrEwmaUs < 0.0) f->RxHoltPredErrEwmaUs = 0.0;
            if (f->RxHoltErrSamples < 0xFFFFFFFFu) f->RxHoltErrSamples++;
        }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_fast_pred_before) &&
            rx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - rx_fast_pred_before);
            f->RxFastPredErrEwmaUs = (f->RxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxFastPredErrEwmaUs) || f->RxFastPredErrEwmaUs < 0.0) f->RxFastPredErrEwmaUs = 0.0;
            if (f->RxFastErrSamples < 0xFFFFFFFFu) f->RxFastErrSamples++;
        }
        if (f->RxFastSamples == 0 || !npgb_double_valid(f->RxFastLevelUs) ||
            f->RxFastLevelUs <= 0.0)
            f->RxFastLevelUs = (double)model_delta;
        else
            {
                double fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
                if (fast_alpha < alpha) fast_alpha = alpha;
                f->RxFastLevelUs = fast_alpha * (double)model_delta +
                                   (1.0 - fast_alpha) * f->RxFastLevelUs;
                if (!npgb_double_valid(f->RxFastLevelUs) || f->RxFastLevelUs <= 0.0) f->RxFastLevelUs = (double)model_delta;
            }
        if (f->RxFastSamples < 0xFFFFFFFFu) f->RxFastSamples++;
        }

        npgb_holt(&f->RxLevelUs, &f->RxTrendUs, &f->RxVarUs,
                   &f->RxSamples, alpha, beta, variance_alpha, model_delta);

        {
            double p;
            double holt_p = f->RxLevelUs + f->RxTrendUs;
            double fast_p = f->RxFastLevelUs;
            if (!dc->EnsembleBurstPrediction && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                p = (double)delta;
            } else if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->RxLongPredIntervalUs,
                    f->RxPllPredIntervalUs,
                    f->RxBayesHoltHits, f->RxBayesHoltTrials,
                    f->RxBayesFastHits, f->RxBayesFastTrials,
                    f->RxBayesLongHits, f->RxBayesLongTrials,
                    f->RxBayesPllHits, f->RxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
            } else if (f->RxHoltErrSamples >= 2 && f->RxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he = f->RxHoltPredErrEwmaUs;
                double fe = f->RxFastPredErrEwmaUs;
                double holt_weight, fast_weight, denom;
                if (!npgb_double_valid(he) || he < 1.0) he = 1.0;
                if (!npgb_double_valid(fe) || fe < 1.0) fe = 1.0;
                holt_weight = 1.0 / he;
                fast_weight = 1.0 / fe;
                if (dc->EnablePredictionCalibration &&
                    f->RxHoltCalSamples >= dc->CalibrationMinSamples &&
                    f->RxFastCalSamples >= dc->CalibrationMinSamples) {
                    holt_weight *= f->RxHoltCalHitRatePct / 100.0;
                    fast_weight *= f->RxFastCalHitRatePct / 100.0;
                }
                denom = holt_weight + fast_weight;
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->RxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->RxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->RxLongPredIntervalUs) &&
                        f->RxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxLongPredErrEwmaUs)) {
                        double long_error = f->RxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->RxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->RxPllSamples >= gc->PhasePllMinSamples &&
                        f->RxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->RxPllPredIntervalUs) && f->RxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->RxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->RxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble && do_long && do_pll &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->RxLongPredIntervalUs, f->RxPllPredIntervalUs };
                double errors[4] = { f->RxHoltPredErrEwmaUs,
                    f->RxFastPredErrEwmaUs, f->RxLongPredErrEwmaUs,
                    f->RxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->RxHoltErrSamples,
                    f->RxFastErrSamples,
                    (f->RxLongSamples < f->RxLongErrSamples) ? f->RxLongSamples : f->RxLongErrSamples,
                    (f->RxPllSamples < f->RxPllErrSamples) ? f->RxPllSamples : f->RxPllErrSamples
                };
                double best_prediction;
                if (npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction))
                    p = best_prediction;
            }
            if (gc->EnableAdaptiveModelSelection)
                npgb_adaptive_model_select(f, gc, FALSE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    gc->EnableAdaptiveModelSelection);
            if (gc->EnableLagPatternCorrelation)
                npgb_lag_pattern_blend(f, gc, &p, f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, FALSE, &p,
                    f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->RxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->RxLevelUs, f->RxVarUs, f->RxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->RxHoltPredIntervalUs = f->RxLevelUs + f->RxTrendUs;
            f->RxFastPredIntervalUs = f->RxFastLevelUs;
            f->RxEnsemblePredIntervalUs = p;
            f->RxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }

    }


    if (forecast_out) *forecast_out = (dir == 0) ? f->TxEnsemblePredIntervalUs : f->RxEnsemblePredIntervalUs;
    npgb_l2_legacy_state_store(state, f);
#undef NPGB_L2_LEGACY_RETURN
    return TRUE;
}

#ifdef WDNP_GB_TEST_HOOKS
BOOL WdnpGameBubbleTestLegacyShadowStep(
    const WDNP_CFG_GAME_BUBBLE *gc, const WDNP_FLOW_KEY *key, UINT8 dir,
    UINT64 now_us, WDNP_GB_L2_LEGACY_STATE *state, double *forecast_out)
{
    return npgb_l2_legacy_shadow_step(gc, key, dir, now_us, state, forecast_out);
}

BOOL WdnpGameBubbleTestL2EffectiveConfig(
    const WDNP_CFG_GAME_BUBBLE *src, WDNP_CFG_GAME_BUBBLE *dst)
{
    if (!src || !dst) return FALSE;
    npgb_l2_make_effective_config(src, dst);
    return TRUE;
}

BOOL WdnpGameBubbleTestL2UnionResetDirection(BOOL outbound)
{
    WDNP_GB_FLOW f;
    memset(&f, 0, sizeof(f));
    f.TxL2ExpertForecastUs[0] = 11.0; f.RxL2ExpertForecastUs[0] = 22.0;
    f.TxL2BiasMeanUs[0] = 33.0; f.RxL2BiasMeanUs[0] = 44.0;
    f.TxL2IdleCadenceMeanUs = 55.0; f.RxL2IdleCadenceMeanUs = 66.0;
    f.TxL2GridArrivalUs[0] = 77u; f.RxL2GridArrivalUs[0] = 88u;
    f.TxL2LengthCenter[0] = 99.0; f.RxL2LengthCenter[0] = 111.0;
    f.TxL2ModeMeanUs[0] = 122.0; f.RxL2ModeMeanUs[0] = 133.0;
    f.TxL2ReverseLagMeanUs = 144.0;
    f.TxL2EmpiricalResidualRing[0][0] = 155.0;
    f.RxL2EmpiricalResidualRing[0][0] = 166.0;
    f.L2LegacyShadow.TxLevelUs=177.0; f.L2LegacyShadow.RxLevelUs=188.0;
    if(outbound) f.TxL2Mad.HoltPredictionUs=199.0;
    else f.RxL2Mad.HoltPredictionUs=211.0;
    if(outbound) { f.TxL2CyclePredIntervalUs=222.0; f.TxL2QuantileOffsetUs=233.0; }
    else { f.RxL2CyclePredIntervalUs=244.0; f.RxL2QuantileOffsetUs=255.0; }
    f.TxL2BayesPredIntervalUs=266.0; f.RxL2BayesPredIntervalUs=277.0;
    npgb_l2_reset_direction_state(&f, outbound);
    if (outbound) {
        return f.TxL2ExpertForecastUs[0] == 0.0 &&
            f.TxL2BiasMeanUs[0] == 0.0 && f.TxL2IdleCadenceMeanUs == 0.0 &&
            f.TxL2GridArrivalUs[0] == 0u && f.TxL2LengthCenter[0] == 0.0 &&
            f.TxL2ModeMeanUs[0] == 0.0 && f.TxL2EmpiricalResidualRing[0][0] == 0.0 &&
            f.RxL2ExpertForecastUs[0] == 22.0 && f.RxL2BiasMeanUs[0] == 44.0 &&
            f.RxL2IdleCadenceMeanUs == 66.0 && f.RxL2GridArrivalUs[0] == 88u &&
            f.RxL2LengthCenter[0] == 111.0 && f.RxL2ModeMeanUs[0] == 133.0 &&
            f.RxL2EmpiricalResidualRing[0][0] == 166.0 &&
            f.TxL2Mad.HoltPredictionUs == 0.0 &&
            f.TxL2CyclePredIntervalUs == 0.0 && f.TxL2QuantileOffsetUs == 0.0 &&
            f.TxL2BayesPredIntervalUs == 0.0 &&
            f.L2LegacyShadow.TxLevelUs == 0.0 &&
            f.L2LegacyShadow.RxLevelUs == 188.0 &&
            f.RxL2BayesPredIntervalUs == 277.0;
    }
    return f.RxL2ExpertForecastUs[0] == 0.0 &&
        f.RxL2BiasMeanUs[0] == 0.0 && f.RxL2IdleCadenceMeanUs == 0.0 &&
        f.RxL2GridArrivalUs[0] == 0u && f.RxL2LengthCenter[0] == 0.0 &&
        f.RxL2ModeMeanUs[0] == 0.0 && f.RxL2EmpiricalResidualRing[0][0] == 0.0 &&
        f.TxL2ExpertForecastUs[0] == 11.0 && f.TxL2BiasMeanUs[0] == 33.0 &&
        f.TxL2IdleCadenceMeanUs == 55.0 && f.TxL2GridArrivalUs[0] == 77u &&
        f.TxL2LengthCenter[0] == 99.0 && f.TxL2ModeMeanUs[0] == 122.0 &&
        f.TxL2ReverseLagMeanUs == 0.0 && f.TxL2EmpiricalResidualRing[0][0] == 155.0 &&
        f.RxL2Mad.HoltPredictionUs == 0.0 &&
        f.RxL2CyclePredIntervalUs == 0.0 && f.RxL2QuantileOffsetUs == 0.0 &&
        f.RxL2BayesPredIntervalUs == 0.0 &&
        f.L2LegacyShadow.RxLevelUs == 0.0 &&
        f.L2LegacyShadow.TxLevelUs == 177.0 &&
        f.TxL2BayesPredIntervalUs == 266.0;
}
#endif

static VOID npgb_update_flow_schedule_l2_locked(WDNP_GAMEBUBBLE *gb,
                                               WDNP_GB_FLOW *f,
                                               BOOL outbound,
                                               UINT32 model_logic,
                                               const WDNP_CFG_GAME_BUBBLE *config_override)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 confidence = 0, min_confidence, base_window, window, ceiling_us;
    UINT64 scaled, multiplier;
    UINT64 old_deadline, new_deadline;
    BOOL memory_prediction_allowed = FALSE;

    if (!gb || !f || !gb->Cfg) return;
    old_deadline = outbound ? f->TxEligibleDeadlineUs :
                              f->RxEligibleDeadlineUs;
    gc = config_override ? config_override : &gb->Cfg->GameBubble;
    if (!gc->EnablePredictiveTimer) {
        f->TxEligibleDeadlineUs = 0;
        f->RxEligibleDeadlineUs = 0;
        f->TxArmed = FALSE;
        f->RxArmed = FALSE;
        npgb_recompute_deadline_caches_locked(gb);
        return;
    }

    if (outbound) {
        if (f->TxSamples >= gc->OutboundConfidenceMinSamples &&
            f->TxNextArrivalUs != 0) {
            confidence = npgb_conf(f->TxLevelUs, f->TxVarUs,
                f->TxPredErrEwmaUs, f->TxPredErrors,
                gc->OutboundConfidenceMinPredictionErrors);
        }
        confidence = npgb_apply_calibration_conf(confidence,
            f->TxEnsembleCalHitRatePct, f->TxEnsembleCalSamples, gc, TRUE);
        confidence = npgb_apply_disagreement_guard(confidence, f, gc, TRUE,
            WdnpGameBubbleShouldUseDisagreementGuard(model_logic,
                gc->EnableEnsembleDisagreementGuard));
        if (gc->EnablePredictionErrorRecovery && f->TxRecoveryActive) {
            UINT32 cap = gc->RecoveryMaxConfidencePermille / 10u;
            if (confidence > cap) confidence = cap;
        }
        min_confidence = gc->OutboundMinConfidencePct;
        if (f->TxPredErrEwmaUs > NPGB_CONF_HIGH_ERROR_US &&
            min_confidence > NPGB_CONF_HIGH_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_HIGH_ERROR_MIN_PCT;
        else if (f->TxPredErrEwmaUs > NPGB_CONF_MED_ERROR_US &&
                 min_confidence > NPGB_CONF_MED_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_MED_ERROR_MIN_PCT;

        memory_prediction_allowed =
            gc->EnablePredictiveTimer && gc->EnableOutbound &&
            (((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_GATE_BYPASS) == 0u) ||
             (confidence != 0u && confidence >= min_confidence));
        f->TxConfidencePct = confidence;
        f->TxEligibleDeadlineUs =
            (gc->EnableOutbound && f->TxNextArrivalUs != 0u &&
             (((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_GATE_BYPASS) == 0u) ||
              (confidence != 0u && confidence >= min_confidence))) ?
                f->TxNextArrivalUs : 0u;
        if (model_logic == 3u && f->TxEligibleDeadlineUs != 0u &&
            f->TxL3Regime < 4u && gc->L3DeadlineSigmaKPermille != 0u) {
            f->TxEligibleDeadlineUs = npgb_l3_shift_deadline_by_residual_sigma(
                f->TxEligibleDeadlineUs, WdnpNowUs(),
                f->TxL3RegimeResidualVariance[f->TxL3Regime],
                f->TxL3RegimeResidualSamples[f->TxL3Regime],
                f->TxL3RegimeMeanUs[f->TxL3Regime],
                f->TxL3RegimeMeanSamples[f->TxL3Regime],
                gc->L3DeadlineSigmaKPermille,
                gc->L3DeadlineCvReferencePermille);
        }
        if (model_logic == 2u && f->TxEligibleDeadlineUs != 0u &&
            (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u &&
            f->TxL2Regime < 4u && f->TxL2EmpiricalOffsetUs[f->TxL2Regime] > 0.0) {
            double shift=f->TxL2EmpiricalOffsetUs[f->TxL2Regime];
            UINT64 now=WdnpNowUs(), max_shift;
            if(f->TxEligibleDeadlineUs>now+1u) {
                max_shift=f->TxEligibleDeadlineUs-now-1u;
                if(shift>(double)max_shift)shift=(double)max_shift;
                f->TxEligibleDeadlineUs-=(UINT64)shift;
            }
        }

        base_window = gc->EnableAdaptiveWindow ?
            gb->TxAdaptiveWindowUs : gc->OutboundPreemptWindowUs;
        if (gb->CompensationActive) {
            scaled = ((UINT64)base_window *
                (1000ULL + (UINT64)gc->OutboundHighRttExtraWindowPermille)) / 1000ULL;
            if (scaled > (UINT64)gc->OutboundJitterWindowCeilingUs)
                scaled = gc->OutboundJitterWindowCeilingUs;
            if (scaled > base_window) base_window = (UINT32)scaled;
        }
        window = npgb_effective_window_ext(gb, f->TxVarUs, base_window, TRUE);
        window = npgb_apply_conf_tier_ext(gb, window, confidence, TRUE);
        ceiling_us = gc->OutboundJitterWindowCeilingUs;
        if (confidence < gc->OutboundConfidenceWindowThresholdPct) {
            multiplier = (UINT64)gc->OutboundLowConfidenceWindowMultiplier;
            scaled = (multiplier != 0 && (UINT64)window > (~(UINT64)0) / multiplier) ?
                     (~(UINT64)0) : (UINT64)window * multiplier;
            window = (scaled > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)scaled;
            if (ceiling_us != 0 && window > ceiling_us) window = ceiling_us;
        }
        f->TxEffectiveWindowUs = window;
        npgb_conformal_apply_window(f, gc, TRUE);

    } else {
        if (f->RxSamples >= gc->InboundConfidenceMinSamples &&
            f->RxNextArrivalUs != 0) {
            confidence = npgb_conf(f->RxLevelUs, f->RxVarUs,
                f->RxPredErrEwmaUs, f->RxPredErrors,
                gc->InboundConfidenceMinPredictionErrors);
        }
        confidence = npgb_apply_calibration_conf(confidence,
            f->RxEnsembleCalHitRatePct, f->RxEnsembleCalSamples, gc, FALSE);
        confidence = npgb_apply_disagreement_guard(confidence, f, gc, FALSE,
            WdnpGameBubbleShouldUseDisagreementGuard(model_logic,
                gc->EnableEnsembleDisagreementGuard));
        if (gc->EnablePredictionErrorRecovery && f->RxRecoveryActive) {
            UINT32 cap = gc->RecoveryMaxConfidencePermille / 10u;
            if (confidence > cap) confidence = cap;
        }
        min_confidence = gc->InboundMinConfidencePct;
        if (f->RxPredErrEwmaUs > NPGB_CONF_HIGH_ERROR_US &&
            min_confidence > NPGB_CONF_HIGH_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_HIGH_ERROR_MIN_PCT;
        else if (f->RxPredErrEwmaUs > NPGB_CONF_MED_ERROR_US &&
                 min_confidence > NPGB_CONF_MED_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_MED_ERROR_MIN_PCT;

        memory_prediction_allowed =
            gc->EnablePredictiveTimer && gc->EnableInbound &&
            (((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_GATE_BYPASS) == 0u) ||
             (confidence != 0u && confidence >= min_confidence));
        f->RxConfidencePct = confidence;
        f->RxEligibleDeadlineUs =
            (gc->EnableInbound && f->RxNextArrivalUs != 0u &&
             (((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_GATE_BYPASS) == 0u) ||
              (confidence != 0u && confidence >= min_confidence))) ?
                f->RxNextArrivalUs : 0u;
        if (model_logic == 3u && f->RxEligibleDeadlineUs != 0u &&
            f->RxL3Regime < 4u && gc->L3DeadlineSigmaKPermille != 0u) {
            f->RxEligibleDeadlineUs = npgb_l3_shift_deadline_by_residual_sigma(
                f->RxEligibleDeadlineUs, WdnpNowUs(),
                f->RxL3RegimeResidualVariance[f->RxL3Regime],
                f->RxL3RegimeResidualSamples[f->RxL3Regime],
                f->RxL3RegimeMeanUs[f->RxL3Regime],
                f->RxL3RegimeMeanSamples[f->RxL3Regime],
                gc->L3DeadlineSigmaKPermille,
                gc->L3DeadlineCvReferencePermille);
        }
        if (model_logic == 2u && f->RxEligibleDeadlineUs != 0u &&
            (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u &&
            f->RxL2Regime < 4u && f->RxL2EmpiricalOffsetUs[f->RxL2Regime] > 0.0) {
            double shift=f->RxL2EmpiricalOffsetUs[f->RxL2Regime];
            UINT64 now=WdnpNowUs(), max_shift;
            if(f->RxEligibleDeadlineUs>now+1u) {
                max_shift=f->RxEligibleDeadlineUs-now-1u;
                if(shift>(double)max_shift)shift=(double)max_shift;
                f->RxEligibleDeadlineUs-=(UINT64)shift;
            }
        }

        base_window = gc->EnableAdaptiveWindow ?
            gb->RxAdaptiveWindowUs : gc->InboundPreemptWindowUs;
        if (gb->CompensationActive) {
            scaled = ((UINT64)base_window *
                (1000ULL + (UINT64)gc->InboundHighRttExtraWindowPermille)) / 1000ULL;
            if (scaled > (UINT64)gc->InboundJitterWindowCeilingUs)
                scaled = gc->InboundJitterWindowCeilingUs;
            if (scaled > base_window) base_window = (UINT32)scaled;
        }
        window = npgb_effective_window_ext(gb, f->RxVarUs, base_window, FALSE);
        window = npgb_apply_conf_tier_ext(gb, window, confidence, FALSE);
        ceiling_us = gc->InboundJitterWindowCeilingUs;
        if (confidence < gc->InboundConfidenceWindowThresholdPct) {
            multiplier = (UINT64)gc->InboundLowConfidenceWindowMultiplier;
            scaled = (multiplier != 0 && (UINT64)window > (~(UINT64)0) / multiplier) ?
                     (~(UINT64)0) : (UINT64)window * multiplier;
            window = (scaled > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)scaled;
            if (ceiling_us != 0 && window > ceiling_us) window = ceiling_us;
        }
        f->RxEffectiveWindowUs = window;
        npgb_conformal_apply_window(f, gc, FALSE);

        npgb_update_rx_lead_error_for_flow_locked(gb, f);
    }

    new_deadline = outbound ? f->TxEligibleDeadlineUs :
                              f->RxEligibleDeadlineUs;
    if (gb->PatternMemory &&
        (outbound ? gc->PatternMemoryOutboundMode : gc->PatternMemoryInboundMode) != 0u) {
        new_deadline = WdnpGbMemoryApplyDeadlineEx(
            gb->PatternMemory, &f->PatternMemory[outbound ? 0u : 1u],
            outbound ? 0u : 1u, model_logic,
            outbound ? gc->PatternMemoryOutboundMode : gc->PatternMemoryInboundMode,
            gc->EnablePredictiveTimer,
            outbound ? gc->EnableOutbound : gc->EnableInbound,
            memory_prediction_allowed, gc->PatternMemoryColdArm,
            gc->PatternMemoryColdPackets, gc->PatternMemoryBlendMode,
            gc->PatternMemoryDriftGuard, WdnpNowUs(), new_deadline);
        if (outbound) f->TxEligibleDeadlineUs = new_deadline;
        else f->RxEligibleDeadlineUs = new_deadline;
    }
    npgb_publish_flow_deadline_locked(gb, f, outbound,
                                      old_deadline, new_deadline);
}

static VOID WdnpGameBubbleOnPacketLogic2Post(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                             const WDNP_FLOW_KEY *key,
                             const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                             UINT32 pkt_len, UINT64 now_us,
                             const WDNP_CFG_GAME_BUBBLE *effective_gc)
{
    WDNP_GB_FLOW *f;
    double measured_rtt_us = 0.0;
    UINT64 idle_limit_us, prev, delta, model_delta, miss_limit_us;
    BOOL idle_gap;
    UINT32 model_logic;
    double alpha, beta;
    UINT32 iv_pm, jit_pm;
    double variance_alpha, prediction_error_alpha, arm_jitter_alpha;
    NPGB_DIRECTION_CFG direction_cfg;
    const WDNP_CFG_GAME_BUBBLE *gc;
    const NPGB_DIRECTION_CFG *dc;
    BOOL do_bayes, do_pll, do_long, do_long_state, do_robust, do_robust_state;
    WDNP_GB_AB_COUNTERS *ab = NULL;
    UINT32 ab_slot = 0u, ab_lead = 0u;
    UINT64 ab_deadline = 0u, ab_upper = 0u;
    double ab_error = 0.0;

    if (!gb || !key || !rtt_key || !gb->Cfg || !gb->Cfg->GameBubble.Enabled || now_us == 0) return;
    gc = effective_gc ? effective_gc : &gb->Cfg->GameBubble;
    model_logic = (dir == 0) ? gc->OutboundUseResetBasedModelLogic :
                               gc->InboundUseResetBasedModelLogic;
    do_bayes = gc->EnableBayesianEnsemble;
    do_pll = gc->EnablePhaseLockedPrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_long = gc->EnableLongTimescalePrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_long_state = do_long || (gc->L3EnableLongTimescaleExpert &&
        model_logic == 3u && key->Protocol == WDNP_IPPROTO_UDP);
    do_robust = gc->EnableRobustStatistics && key->Protocol == WDNP_IPPROTO_UDP;
    /* Do not feed the legacy MAD clipper into L3's Holt/Fast inputs.
     * L3 learns from raw observations; the old clipper remains available
     * only through the established EnableRobustStatistics setting. */
    do_robust_state = do_robust;
    if ((dir == 0 && !gc->EnableOutbound) ||
        (dir != 0 && !gc->EnableInbound))
        return;
    npgb_get_direction_cfg(gc, dir == 0, &direction_cfg);
    dc = &direction_cfg;
    idle_limit_us = (UINT64)dc->IdleResetMs * 1000ULL;
    miss_limit_us = (UINT64)dc->PreemptMissTimeoutUs;
    /* Core aggregate telemetry keeps legacy shared smoothing coefficients. */
    iv_pm = gc->IntervalEwmaAlphaPermille;
    jit_pm = gc->JitterEwmaAlphaPermille;
    if (iv_pm > 1000u) iv_pm = 1000u;
    if (jit_pm > 1000u) jit_pm = 1000u;
    variance_alpha = (double)dc->VarianceEwmaAlphaPermille / 1000.0;
    prediction_error_alpha = (double)dc->PredictionErrorEwmaAlphaPermille / 1000.0;
    arm_jitter_alpha = (double)gc->ArmJitterEwmaAlphaPermille / 1000.0;
    if (variance_alpha < 0.0) variance_alpha = 0.0;
    if (variance_alpha > 1.5) variance_alpha = 1.5;
    if (prediction_error_alpha < 0.0) prediction_error_alpha = 0.0;
    if (prediction_error_alpha > 1.5) prediction_error_alpha = 1.5;
    if (arm_jitter_alpha < 0.0) arm_jitter_alpha = 0.0;
    if (arm_jitter_alpha > 1.0) arm_jitter_alpha = 1.0;
    alpha = (double)dc->IntervalEwmaAlphaPermille / 1000.0;
    beta  = (double)dc->JitterEwmaAlphaPermille / 1000.0;
    if (beta > alpha) beta = alpha;

    if (core) {
        if (dir == 0) {
            InterlockedIncrement64(&core->GamePacketsTx);
            InterlockedExchangeAdd64(&core->GameBytesTx, (LONG64)pkt_len);
        } else {
            InterlockedIncrement64(&core->GamePacketsRx);
            InterlockedExchangeAdd64(&core->GameBytesRx, (LONG64)pkt_len);
        }

        /* Sample the existing per-flow RTT tracker sparsely. Its RTT values
         * come from matched transport ACK timing, unlike TX/RX arrival gaps. */
        if (gc->EnableHighRttCompensation &&
            (gc->InboundEnableRttAdaptiveLead || gc->OutboundEnableRttAdaptiveLead) &&
            core->Cfg.RttTracker.Enabled &&
            ((InterlockedIncrement(&gb->RttProbeCounter) & 0x3F) == 0)) {
            WDNP_RTT_ENTRY rtt_entry;
            if (WdnpRttGet(&core->Rtt, rtt_key, &rtt_entry) &&
                npgb_double_valid(rtt_entry.MeanRttMs) &&
                rtt_entry.MeanRttMs > 0.0 &&
                rtt_entry.MeanRttMs <= 600000.0) {
                measured_rtt_us = rtt_entry.MeanRttMs * 1000.0;
            }
        }
    }

    EnterCriticalSection(&gb->Lock);
    if (measured_rtt_us > 0.0) {
        double a = (double)gc->RttBaselineAlphaPermille / 1000.0;
        if (a < 0.0) a = 0.0;
        if (a > 1.0) a = 1.0;
        if (gb->RttBaselineSamples == 0)
            gb->RttBaselineEwmaUs = measured_rtt_us;
        else
            gb->RttBaselineEwmaUs = (1.0 - a) * gb->RttBaselineEwmaUs +
                                     a * measured_rtt_us;
        if (gb->RttBaselineSamples < 0xFFFFFFFFu)
            gb->RttBaselineSamples++;
    }
    f = npgb_find(gb, key, TRUE);
    if (!f) { LeaveCriticalSection(&gb->Lock); return; }
    f->LastSeenMs = WdnpNowMs();

    if (dir == 0) {
        /* ─── C2S (TX) ─── */
        prev = f->TxLastArrivalUs;
        InterlockedIncrement64(&gb->TotalPktsTx);
        if (key->Protocol == WDNP_IPPROTO_UDP &&
            (model_logic == 1u || model_logic == 2u || model_logic == 3u)) {
            ab_slot = model_logic == 3u ? 1u : (model_logic == 2u ? 2u : 0u);
            ab = &gb->TxL2AB;
            ab_deadline = f->TxEligibleDeadlineUs;
            if (ab_deadline != 0u) {
                InterlockedIncrement64(&ab->EligibleAtArrival);
                ab_lead = WdnpGameBubbleGetEffectiveLeadUs(gb,TRUE);
                ab_upper = ab_deadline + (UINT64)dc->PreemptMissTimeoutUs;
                if (now_us >= (ab_deadline > (UINT64)ab_lead ?
                               ab_deadline-(UINT64)ab_lead : 0u) &&
                    now_us <= ab_upper)
                    InterlockedIncrement64(&ab->InsideSpinWindow);
            }
            if (prev != 0u && f->TxNextArrivalUs != 0u) {
                ab_error = (double)npgb_absdiff_u64(now_us,f->TxNextArrivalUs);
                if (ab->FinalForecastMaeSamples == 0u)
                    ab->FinalForecastMaeEwmaUs = ab_error;
                else
                    ab->FinalForecastMaeEwmaUs =
                        0.8*ab->FinalForecastMaeEwmaUs+0.2*ab_error;
                if (ab->FinalForecastMaeSamples < 0xFFFFFFFFFFFFFFFFULL)
                    ab->FinalForecastMaeSamples++;
            }
        }
        if (prev == 0) {
            f->TxLastArrivalUs = now_us;
            f->TxEligibleDeadlineUs = 0;
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        if (now_us <= prev) {
            if (now_us < prev &&
                !WdnpGameBubbleHybridPreservesTimestampRollback(
                    model_logic, dc->TimestampRollbackContinuity)) {
                f->TxLastArrivalUs = now_us;
                if (do_bayes) npgb_bayes_reset(f, TRUE);
                if (do_pll)
                    npgb_phase_pll_clear(f, TRUE);
                npgb_l3_reset(f, TRUE);
                f->TxLevelUs = f->TxTrendUs = f->TxVarUs = 0.0;
                f->TxSamples = f->TxPredErrors = 0;
                f->TxPredErrSumUs = f->TxNextArrivalUs = 0;
                f->TxEligibleDeadlineUs = 0;
                f->TxPredErrEwmaUs = 0.0;
                f->TxBurstCount = 0;
                f->TxFastLevelUs = f->TxHoltPredIntervalUs = 0.0;
                f->TxFastPredIntervalUs = 0.0;
                f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
                f->TxFastSamples = f->TxHoltErrSamples = f->TxFastErrSamples = 0;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
                f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
                f->TxEnsembleCalHitRatePct = 0.0;
                f->TxHoltCalSamples = f->TxFastCalSamples = 0;
                f->TxEnsembleCalSamples = 0;
                f->TxEnsemblePredIntervalUs = 0.0;
                if (do_long_state) {
                    f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                    f->TxLongSamples = f->TxLongErrSamples = 0;
                }
                if (do_robust_state) npgb_robust_reset(TRUE, f, TRUE);
                if (model_logic == 2u) {
                    npgb_l2_mad_reset(&f->TxL2Mad); npgb_l2_cycle_reset(f, TRUE);
                    npgb_l2_union_reset(f, TRUE); npgb_l2_quantile_clear_pending(f, TRUE);
                    npgb_l2_residual_reset(f, TRUE);
                    if((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N1_GRID)==0u)
                        npgb_l2_grid_observe(f,TRUE,now_us,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs,FALSE);
                    if((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH)==0u)
                        npgb_l2_length_observe(f,TRUE,pkt_len,0u,FALSE,dc);
                }
                f->TxArmed = FALSE;
            }
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_error_contribution_locked(gb, f, TRUE);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        f->TxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->TxNextArrivalUs, idle_limit_us);
        /* Logic 2 also inherits Logic 3's trained-flow idle classification:
         * a long interval is an idle transition even when it is still within
         * the previous forecast's grace window. Keep the Logic 3 branch intact. */
        if (!idle_gap && model_logic == 2u &&
            f->TxSamples >= dc->PredictionErrorMinSamples && delta >= idle_limit_us)
            idle_gap = TRUE;
        if (!idle_gap && model_logic == 3u &&
            f->TxSamples >= dc->PredictionErrorMinSamples && delta >= idle_limit_us)
            idle_gap = TRUE;
        npgb_tech_observe_interval(f, gc, dc, TRUE, model_logic, delta, idle_gap);
        if (model_logic == 2u) {
            npgb_l2_residual_score(f, TRUE, delta,
                (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_RESIDUAL_CORRECTION) == 0u);
            npgb_l2_union_score(f, TRUE, delta,
                gb->PatternMemory ? gc->PatternMemoryOutboundMode : 0u,
                gc->TechFixedShareOutboundMode, idle_gap);
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_BIAS_CORRECTION) == 0u)
                npgb_l2_bias_score(f, TRUE, delta);
            else { f->TxL2BiasPendingForecastUs=0.0; f->TxL2BiasPendingRegime=0u; }
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u)
                npgb_l2_empirical_score(f, TRUE, delta);
            else { f->TxL2EmpiricalPendingForecastUs=0.0; f->TxL2EmpiricalPendingRegime=0u; }
            (void)npgb_l2_union_regime(f, TRUE, delta, dc);
            npgb_l2_historical_observe(f, TRUE, delta, idle_gap, gc, dc, alpha, beta, variance_alpha);
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N1_GRID) == 0u)
                npgb_l2_grid_observe(f,TRUE,now_us,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs,idle_gap);
            else f->TxL2GridPredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH) == 0u)
                npgb_l2_length_observe(f,TRUE,pkt_len,delta,idle_gap,dc);
            else f->TxL2LengthPredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE) == 0u)
                npgb_l2_mode_observe(f,TRUE,delta,idle_gap,dc);
            else f->TxL2ModePredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N4_REVERSE_LAG) == 0u)
                npgb_l2_reverse_lag_observe(f,now_us,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs);
            else f->TxL2ReverseLagPredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_QUANTILE_OFFSET) == 0u)
                npgb_l2_quantile_score(f, TRUE, delta);
            else npgb_l2_quantile_clear_pending(f, TRUE);
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_CYCLE) == 0u)
                npgb_l2_cycle_observe(f, TRUE, delta, idle_gap, dc);
        }
        /* Score the forecast even when this arrival is classified as an idle gap.
         * It is still the outcome of the pending deadline; discarding it prevents
         * the recurrence expert from learning whether its gap forecast was right. */
        if (model_logic == 3u) npgb_l3_score(f, TRUE, delta, dc);
        else npgb_l3_discard_pending(f, TRUE, delta, dc, FALSE);
        if ((model_logic == 2u || model_logic == 3u) && idle_gap)
            npgb_ar2_reset(f, TRUE);
        else
            npgb_ar2_observe(f, gc, TRUE, delta,
                (delta < dc->BurstIntervalThresholdUs ||
                 f->TxBurstCount >= dc->BurstMinConsecutiveIntervals),
                FALSE, dc->PredictionMinIntervalUs,
                dc->PredictionMaxIntervalUs);
        f->TxLastIntervalUs = delta;
        f->TxIntervalObservedAtUs = now_us;
        if (!idle_gap && gc->EnableOutboundTailErrorLead) {
            double prior = f->TxEnsemblePredIntervalUs;
            if (prior > 0.0 && npgb_double_valid(prior))
                npgb_tail_error_record_locked(gb, TRUE,
                    (UINT64)fabs((double)delta - prior));
        }
        if (gc->EnablePredictionErrorRecovery && f->TxRecoveryActive)
            npgb_recovery_observe(TRUE, &f->TxRecoveryActive, &f->TxRecoverySamples,
                f->TxEnsemblePredIntervalUs, delta, gc);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) f->TxBurstCount++;
        }
        else f->TxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, TRUE, do_bayes, do_pll, do_long_state, do_robust_state);
                if (model_logic == 2u) { npgb_l2_mad_reset(&f->TxL2Mad); npgb_l2_cycle_reset(f, TRUE); npgb_l2_quantile_clear_pending(f, TRUE); npgb_l2_residual_reset(f, TRUE); }
                npgb_recompute_deadline_caches_locked(gb);
                npgb_update_error_contribution_locked(gb, f, TRUE);
                npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
                LeaveCriticalSection(&gb->Lock);
                return;
            }
            f->TxBurstCount = 0;
            if (model_logic == 2u &&
                (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_IDLE_WARM_START) == 0u &&
                f->TxL2IdleCadenceSamples >= 8u &&
                npgb_double_valid(f->TxL2IdleCadenceMeanUs) &&
                f->TxL2IdleCadenceMeanUs >= (double)dc->PredictionMinIntervalUs &&
                f->TxL2IdleCadenceMeanUs <= (double)dc->PredictionMaxIntervalUs) {
                model_delta=(UINT64)f->TxL2IdleCadenceMeanUs;
                f->TxL2IdleWarmStartUsed++;
            } else if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        /* Prediction error + exactly-once armed hit/miss accounting. */
        if (f->TxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->TxNextArrivalUs);
            UINT64 confidence_ae = ae;
            if (model_logic == 3u &&
                npgb_double_valid(f->TxL3LastIncumbentForecastUs) &&
                f->TxL3LastIncumbentForecastUs > 0.0) {
                double incumbent_error = fabs((double)delta -
                    f->TxL3LastIncumbentForecastUs);
                if (npgb_double_valid(incumbent_error) &&
                    incumbent_error < (double)UINT64_MAX)
                    confidence_ae = (UINT64)incumbent_error;
            }
            if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples) {
                npgb_add_u64_sat(&f->TxPredErrSumUs, confidence_ae);
                if (f->TxPredErrors < 0xFFFFFFFFu) f->TxPredErrors++;
                f->TxPredErrEwmaUs = (f->TxPredErrEwmaUs <= 0.0) ?
                    (double)confidence_ae : ((1.0 - prediction_error_alpha) *
                    f->TxPredErrEwmaUs + prediction_error_alpha * (double)confidence_ae);
                if (!npgb_double_valid(f->TxPredErrEwmaUs) || f->TxPredErrEwmaUs < 0.0) f->TxPredErrEwmaUs = 0.0;
            }
            if (f->TxArmed) {
                UINT64 eff_tx_w = (f->TxEffectiveWindowUs != 0)
                                    ? (UINT64)f->TxEffectiveWindowUs
                                    : (gc->EnableAdaptiveWindow ? (UINT64)gb->TxAdaptiveWindowUs : (UINT64)gc->OutboundPreemptWindowUs);
                if (ae <= eff_tx_w) {
                    InterlockedIncrement64(&gb->ArmedHits);
                    InterlockedIncrement64(&gb->TxArmedHits);
                    npgb_add_u64_sat(&f->TxArmedHits, 1ULL);
                    if (!idle_gap)
                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *
                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;
                } else if (ae >= miss_limit_us) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->TxArmedMisses);
                    npgb_add_u64_sat(&f->TxArmedMisses, 1ULL);
                }
            } else if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples) {
                gb->PreArmJitterUs = (1.0 - arm_jitter_alpha) *
                    gb->PreArmJitterUs + arm_jitter_alpha * (double)ae;
            }
        }

        {
            BOOL tx_change_point = FALSE;
            double tx_holt_pred_before = f->TxHoltPredIntervalUs;
            double tx_fast_pred_before = f->TxFastPredIntervalUs;
            double tx_long_pred_before = f->TxLongPredIntervalUs;
            double tx_pll_pred_before = f->TxPllPredIntervalUs;
            double tx_ensemble_pred_before = f->TxEnsemblePredIntervalUs;
            if (idle_gap) {
                tx_change_point = TRUE;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            } else if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) {
                tx_change_point = npgb_change_point((double)delta,
                    f->TxLevelUs, f->TxVarUs,
                    &f->TxShiftUpCount, &f->TxShiftDownCount, dc);
            } else {
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (model_logic == 2u)
                tx_change_point = npgb_bocpd_change_point(
                    f, TRUE, model_logic, now_us, delta, idle_gap, gc) ||
                    tx_change_point;
            if (tx_change_point) {
                if (model_logic == 2u)
                    WdnpGameBubbleTechBocpdReset(&f->Tech.TxBocpd);
                f->TxL3ResidualPreviousUs=0.0;
                f->TxL3ResidualCovariance=0.0;
                f->TxL3ResidualVariance=0.0;
                f->TxL3ResidualSamples=0u;
                npgb_ar2_reset(f, TRUE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->TxRecoveryActive = TRUE;
                    f->TxRecoverySamples = 0;
                }
                /* Seed a long-gap transition from the prior burst cadence.
                 * On the first post-gap sample, preserve that seed as one
                 * prior observation and assimilate the new interval with alpha. */
                {
                    BOOL tx_seed_warm = (model_logic == 3u && delta >= idle_limit_us &&
                        npgb_double_valid(f->TxLevelUs) && f->TxLevelUs > 0.0);
                    BOOL tx_preserve_warm = (model_logic == 3u &&
                        f->TxL3WarmStartPending && delta < idle_limit_us);
                    if (tx_seed_warm) {
                        model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                            (UINT64)f->TxLevelUs, dc->PredictionMinIntervalUs,
                            dc->PredictionMaxIntervalUs);
                        f->TxL3WarmStartPending = TRUE;
                    }
                    if (!tx_preserve_warm) {
                        f->TxLevelUs = (double)model_delta;
                        f->TxFastLevelUs = (double)model_delta;
                        f->TxSamples = tx_seed_warm ? 1u : 0u;
                        f->TxFastSamples = tx_seed_warm ? 1u : 0u;
                    }
                    f->TxTrendUs = f->TxVarUs = 0.0;
                    f->TxHoltPredIntervalUs = f->TxLevelUs;
                    f->TxFastPredIntervalUs = f->TxFastLevelUs;
                    f->TxEnsemblePredIntervalUs = (double)model_delta;
                }
                f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
                f->TxHoltErrSamples = f->TxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
                f->TxEnsembleCalHitRatePct = 0.0;
                f->TxHoltCalSamples = f->TxFastCalSamples = 0;
                f->TxEnsembleCalSamples = 0;
                if (do_long_state) {
                    f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                    f->TxLongSamples = f->TxLongErrSamples = 0;
                }
                f->TxPredErrEwmaUs = 0.0;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (tx_change_point || (!dc->BayesianBurstLearning &&
                    f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, TRUE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!tx_change_point && (dc->BayesianBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (tx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(tx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesHoltHits, &f->TxBayesHoltTrials);
                npgb_bayes_score(tx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesFastHits, &f->TxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(tx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesLongHits, &f->TxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(tx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesPllHits, &f->TxBayesPllTrials);
                }
            }
            if (do_robust_state) {
                if (model_logic == 2u) {
                    npgb_l2_mad_observe(&f->TxL2Mad, delta, gc, dc,
                        tx_change_point,
                        f->TxBurstCount >= dc->BurstMinConsecutiveIntervals);
                } else if (tx_change_point ||
                    (!dc->RobustBurstLearning && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals)) {
                    npgb_robust_reset(TRUE, f, TRUE);
                } else {
                    model_delta = npgb_robust_clip(TRUE, f, TRUE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
                }
            }
            /* Long-timescale cadence learns every raw interval independently of the
             * short-term robust filter; only idle gaps are bounded for reseeding. */
            if (do_long_state && !dc->LongTimescaleBurstLearning &&
                f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                f->TxLongSamples = f->TxLongErrSamples = 0;
            }
            if (do_long_state && (dc->LongTimescaleBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = (model_logic == 2u || dc->LongTimescaleRawCadence) ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!tx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(tx_long_pred_before) &&
                        tx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - tx_long_pred_before);
                        f->TxLongPredErrEwmaUs = (f->TxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->TxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->TxLongPredErrEwmaUs) || f->TxLongPredErrEwmaUs < 0.0) f->TxLongPredErrEwmaUs = 0.0;
                        if (f->TxLongErrSamples < 0xFFFFFFFFu) f->TxLongErrSamples++;
                    }
                    if (f->TxLongSamples == 0 || !npgb_double_valid(f->TxLongLevelUs) ||
                        f->TxLongLevelUs <= 0.0)
                        f->TxLongLevelUs = (double)long_sample;
                    else
                        f->TxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->TxLongLevelUs;
                    if (f->TxLongSamples < 0xFFFFFFFFu) f->TxLongSamples++;
                    f->TxLongPredIntervalUs = f->TxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && tx_change_point))
                    npgb_phase_pll_clear(f, TRUE);
                else
                    npgb_phase_pll_update(f, TRUE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!idle_gap && (!tx_change_point || dc->ChangePointPriorForecastCalibration)) {
                npgb_calibration_update(tx_holt_pred_before, (double)delta, dc,
                    &f->TxHoltCalHitRatePct, &f->TxHoltCalSamples);
                npgb_calibration_update(tx_fast_pred_before, (double)delta, dc,
                    &f->TxFastCalHitRatePct, &f->TxFastCalSamples);
                npgb_calibration_update(
                    (model_logic == 3u && f->TxL3LastIncumbentForecastUs > 0.0) ?
                        f->TxL3LastIncumbentForecastUs : tx_ensemble_pred_before,
                    (double)delta, dc,
                    &f->TxEnsembleCalHitRatePct, &f->TxEnsembleCalSamples);
            }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_holt_pred_before) &&
            tx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - tx_holt_pred_before);
            f->TxHoltPredErrEwmaUs = (f->TxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxHoltPredErrEwmaUs) || f->TxHoltPredErrEwmaUs < 0.0) f->TxHoltPredErrEwmaUs = 0.0;
            if (f->TxHoltErrSamples < 0xFFFFFFFFu) f->TxHoltErrSamples++;
        }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_fast_pred_before) &&
            tx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - tx_fast_pred_before);
            f->TxFastPredErrEwmaUs = (f->TxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxFastPredErrEwmaUs) || f->TxFastPredErrEwmaUs < 0.0) f->TxFastPredErrEwmaUs = 0.0;
            if (f->TxFastErrSamples < 0xFFFFFFFFu) f->TxFastErrSamples++;
        }
        {
            double fast_alpha;
            if (model_logic == 2u && !idle_gap &&
                (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_IDLE_WARM_START) == 0u &&
                f->TxL2IdleFastAdaptRemaining != 0u) {
                alpha=1.0;
                f->TxL2IdleFastAdaptRemaining--;
                f->TxL2IdleFastAdaptUsed++;
            }
            fast_alpha=(double)dc->FastEwmaAlphaFloorPermille/1000.0;
            if (fast_alpha < alpha) fast_alpha = alpha;
            WdnpGameBubbleFastStep(&f->TxFastLevelUs,&f->TxFastSamples,
                                  fast_alpha,model_delta);
        }
        }

        npgb_holt(&f->TxLevelUs, &f->TxTrendUs, &f->TxVarUs,
                   &f->TxSamples, alpha, beta, variance_alpha, model_delta);

        /* Burst mode remains authoritative. Otherwise blend Holt/trend and
         * fast EWMA by their independently measured recent forecast errors. */
        {
            double p;
            double holt_p = f->TxLevelUs + f->TxTrendUs;
            if (model_logic == 2u) {
                f->TxL2BayesPredIntervalUs = 0.0;
                f->TxL2BestOfPredIntervalUs = 0.0;
                f->TxL2AdaptivePredIntervalUs = 0.0;
            }
            double fast_p = f->TxFastLevelUs;
            /* Reset-based prediction keeps Holt/Fast as the short-term base; auxiliary
             * models contribute when their retained history is valid. */
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->TxLongPredIntervalUs,
                    f->TxPllPredIntervalUs,
                    f->TxBayesHoltHits, f->TxBayesHoltTrials,
                    f->TxBayesFastHits, f->TxBayesFastTrials,
                    f->TxBayesLongHits, f->TxBayesLongTrials,
                    f->TxBayesPllHits, f->TxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
                if (model_logic == 2u) f->TxL2BayesPredIntervalUs = p;
            } else if (f->TxHoltErrSamples >= 2 && f->TxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he, fe, holt_weight, fast_weight, denom;
                (void)WdnpGameBubbleHoltFastWeights(
                    f->TxHoltPredErrEwmaUs,f->TxFastPredErrEwmaUs,
                    f->TxHoltErrSamples,f->TxFastErrSamples,
                    f->TxHoltCalHitRatePct,f->TxFastCalHitRatePct,
                    f->TxHoltCalSamples,f->TxFastCalSamples,
                    dc->EnablePredictionCalibration,dc->CalibrationMinSamples,
                    &he,&fe,&holt_weight,&fast_weight,&denom);
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->TxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->TxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->TxLongPredIntervalUs) &&
                        f->TxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxLongPredErrEwmaUs)) {
                        double long_error = f->TxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->TxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->TxPllSamples >= gc->PhasePllMinSamples &&
                        f->TxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->TxPllPredIntervalUs) && f->TxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->TxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->TxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble &&
                (model_logic == 2u || (do_long && do_pll)) &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->TxLongPredIntervalUs, f->TxPllPredIntervalUs };
                double errors[4] = { f->TxHoltPredErrEwmaUs,
                    f->TxFastPredErrEwmaUs, f->TxLongPredErrEwmaUs,
                    f->TxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->TxHoltErrSamples,
                    f->TxFastErrSamples,
                    (f->TxLongSamples < f->TxLongErrSamples) ? f->TxLongSamples : f->TxLongErrSamples,
                    (f->TxPllSamples < f->TxPllErrSamples) ? f->TxPllSamples : f->TxPllErrSamples
                };
                double best_prediction;
                BOOL best_ok;
                if (model_logic == 2u)
                    best_ok = npgb_l2_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction);
                else
                    best_ok = npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction);
                if (best_ok) {
                    p = best_prediction;
                    if (model_logic == 2u) f->TxL2BestOfPredIntervalUs = best_prediction;
                }
            }
            f->TxHoltPredIntervalUs = holt_p;
            f->TxFastPredIntervalUs = fast_p;
            if (model_logic != 3u && WdnpGameBubbleShouldUseAdaptiveModelSelection(
                    model_logic, gc->EnableAdaptiveModelSelection))
                npgb_adaptive_model_select(f, gc, TRUE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    WdnpGameBubbleShouldUseAdaptiveModelSelection(
                        model_logic, gc->EnableAdaptiveModelSelection));
            if (model_logic == 2u && gc->EnableAdaptiveModelSelection)
                f->TxL2AdaptivePredIntervalUs = p;
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, TRUE, &p,
                    f->TxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->TxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->TxLevelUs, f->TxVarUs, f->TxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->TxHoltPredIntervalUs = f->TxLevelUs + f->TxTrendUs;
            f->TxFastPredIntervalUs = f->TxFastLevelUs;
            if (model_logic == 3u) {
                UINT8 regime = f->TxL3Regime;
                p = npgb_l3_predict(gb, f, TRUE,
                    key->Protocol == WDNP_IPPROTO_UDP, p,
                    f->TxHoltPredIntervalUs, f->TxFastPredIntervalUs,
                    (do_long_state && regime == 3u) ? f->TxLongPredIntervalUs : 0.0,
                    do_pll ? f->TxPllPredIntervalUs : 0.0,
                    gc->EnableAr2Prediction ? f->TxAr2PredIntervalUs : 0.0,
                    gc->L3EnableCycleExpert ? npgb_l3_cycle_predict(f,TRUE,regime,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs) : 0.0, regime, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs);
            }
            if (model_logic == 2u) {
                p = npgb_l2_union_predict(f, TRUE, p, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_RESIDUAL_CORRECTION) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_BIAS_CORRECTION) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_POST_GAP_HOLT) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N1_GRID) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N4_REVERSE_LAG) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u,
                    f->PatternMemory[0].PredictedIntervalUs,
                    gb->PatternMemory ? gc->PatternMemoryOutboundMode : 0u,
                    gc->TechFixedShareOutboundMode,
                    WdnpGbMemoryIsDriftShadow(gb->PatternMemory,
                        &f->PatternMemory[0], gc->PatternMemoryDriftGuard),
                    pkt_len, gc, dc);
                npgb_l2_residual_publish(f, TRUE, p);
                p = npgb_l2_quantile_publish(f, TRUE, p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_QUANTILE_OFFSET) == 0u);
            }
            f->TxEnsemblePredIntervalUs = p;
            f->TxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }
        f->TxArmed = FALSE;

        if (core) {
            npgb_update_aggregate(core,
                                  &core->GameTxIntervalEwmaUs,
                                  &core->GameTxJitterEwmaUs,
                                  &core->GameTxIntervalSumUs,
                                  &core->GameTxIntervalSamples,
                                  &core->GameTxIntervalMaxUs,
                                  delta, iv_pm, jit_pm);
        }
    } else {
        /* ─── S2C (RX) ─── */
        prev = f->RxLastArrivalUs;
        InterlockedIncrement64(&gb->TotalPktsRx);
        if (model_logic == 1u || model_logic == 2u || model_logic == 3u) {
            ab_slot = model_logic == 3u ? 1u : (model_logic == 2u ? 2u : 0u);
            ab = &gb->RxL2AB;
            ab_deadline = f->RxEligibleDeadlineUs;
            if (ab_deadline != 0u) {
                InterlockedIncrement64(&ab->EligibleAtArrival);
                ab_lead = WdnpGameBubbleGetEffectiveLeadUs(gb,FALSE);
                ab_upper = ab_deadline + (UINT64)dc->PreemptMissTimeoutUs;
                if (now_us >= (ab_deadline > (UINT64)ab_lead ?
                               ab_deadline-(UINT64)ab_lead : 0u) &&
                    now_us <= ab_upper)
                    InterlockedIncrement64(&ab->InsideSpinWindow);
            }
            if (prev != 0u && f->RxNextArrivalUs != 0u) {
                ab_error = (double)npgb_absdiff_u64(now_us,f->RxNextArrivalUs);
                if (ab->FinalForecastMaeSamples == 0u)
                    ab->FinalForecastMaeEwmaUs = ab_error;
                else
                    ab->FinalForecastMaeEwmaUs =
                        0.8*ab->FinalForecastMaeEwmaUs+0.2*ab_error;
                if (ab->FinalForecastMaeSamples < 0xFFFFFFFFFFFFFFFFULL)
                    ab->FinalForecastMaeSamples++;
            }
        }
        if (prev == 0) {
            f->RxLastArrivalUs = now_us;
            f->RxEligibleDeadlineUs = 0;
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_rx_lead_error_for_flow_locked(gb, f);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        if (now_us <= prev) {
            if (now_us < prev &&
                !WdnpGameBubbleHybridPreservesTimestampRollback(
                    model_logic, dc->TimestampRollbackContinuity)) {
                f->RxLastArrivalUs = now_us;
                if (do_bayes) npgb_bayes_reset(f, FALSE);
                if (do_pll)
                    npgb_phase_pll_clear(f, FALSE);
                npgb_l3_reset(f, FALSE);
                f->RxLevelUs = f->RxTrendUs = f->RxVarUs = 0.0;
                f->RxSamples = f->RxPredErrors = 0;
                f->RxPredErrSumUs = f->RxNextArrivalUs = 0;
                f->RxEligibleDeadlineUs = 0;
                f->RxPredErrEwmaUs = 0.0;
                f->RxBurstCount = 0;
                f->RxFastLevelUs = f->RxHoltPredIntervalUs = 0.0;
                f->RxFastPredIntervalUs = 0.0;
                f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
                f->RxFastSamples = f->RxHoltErrSamples = f->RxFastErrSamples = 0;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
                f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
                f->RxEnsembleCalHitRatePct = 0.0;
                f->RxHoltCalSamples = f->RxFastCalSamples = 0;
                f->RxEnsembleCalSamples = 0;
                f->RxEnsemblePredIntervalUs = 0.0;
                if (do_long_state) {
                    f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                    f->RxLongSamples = f->RxLongErrSamples = 0;
                }
                if (do_robust_state) npgb_robust_reset(TRUE, f, FALSE);
                if (model_logic == 2u) {
                    npgb_l2_mad_reset(&f->RxL2Mad); npgb_l2_cycle_reset(f, FALSE);
                    npgb_l2_union_reset(f, FALSE); npgb_l2_quantile_clear_pending(f, FALSE);
                    npgb_l2_residual_reset(f, FALSE);
                    if((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N1_GRID)==0u)
                        npgb_l2_grid_observe(f,FALSE,now_us,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs,FALSE);
                    if((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH)==0u)
                        npgb_l2_length_observe(f,FALSE,pkt_len,0u,FALSE,dc);
                }
                f->RxArmed = FALSE;
            }
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_error_contribution_locked(gb, f, FALSE);
            npgb_update_rx_lead_error_for_flow_locked(gb, f);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        f->RxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        f->RxLastIntervalUs = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->RxNextArrivalUs, idle_limit_us);
        /* Selector 2 owns the same additional idle rule independently. */
        if (!idle_gap && model_logic == 2u &&
            f->RxSamples >= dc->PredictionErrorMinSamples && delta >= idle_limit_us)
            idle_gap = TRUE;
        if (!idle_gap && model_logic == 3u &&
            f->RxSamples >= dc->PredictionErrorMinSamples && delta >= idle_limit_us)
            idle_gap = TRUE;
        npgb_tech_observe_interval(f, gc, dc, FALSE, model_logic, delta, idle_gap);
        if (model_logic == 2u) {
            npgb_l2_residual_score(f, FALSE, delta,
                (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_RESIDUAL_CORRECTION) == 0u);
            npgb_l2_union_score(f, FALSE, delta,
                gb->PatternMemory ? gc->PatternMemoryInboundMode : 0u,
                gc->TechFixedShareInboundMode, idle_gap);
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_BIAS_CORRECTION) == 0u)
                npgb_l2_bias_score(f, FALSE, delta);
            else { f->RxL2BiasPendingForecastUs=0.0; f->RxL2BiasPendingRegime=0u; }
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u)
                npgb_l2_empirical_score(f, FALSE, delta);
            else { f->RxL2EmpiricalPendingForecastUs=0.0; f->RxL2EmpiricalPendingRegime=0u; }
            (void)npgb_l2_union_regime(f, FALSE, delta, dc);
            npgb_l2_historical_observe(f, FALSE, delta, idle_gap, gc, dc, alpha, beta, variance_alpha);
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N1_GRID) == 0u)
                npgb_l2_grid_observe(f,FALSE,now_us,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs,idle_gap);
            else f->RxL2GridPredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH) == 0u)
                npgb_l2_length_observe(f,FALSE,pkt_len,delta,idle_gap,dc);
            else f->RxL2LengthPredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE) == 0u)
                npgb_l2_mode_observe(f,FALSE,delta,idle_gap,dc);
            else f->RxL2ModePredictionUs=0.0;
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_QUANTILE_OFFSET) == 0u)
                npgb_l2_quantile_score(f, FALSE, delta);
            else npgb_l2_quantile_clear_pending(f, FALSE);
            if ((gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_CYCLE) == 0u)
                npgb_l2_cycle_observe(f, FALSE, delta, idle_gap, dc);
        }
        /* Inbound idle gaps are scored against the pending prediction too. */
        if (model_logic == 3u) npgb_l3_score(f, FALSE, delta, dc);
        else npgb_l3_discard_pending(f, FALSE, delta, dc, FALSE);
        if ((model_logic == 2u || model_logic == 3u) && idle_gap)
            npgb_ar2_reset(f, FALSE);
        else
            npgb_ar2_observe(f, gc, FALSE, delta,
                (delta < dc->BurstIntervalThresholdUs ||
                 f->RxBurstCount >= dc->BurstMinConsecutiveIntervals),
                FALSE, dc->PredictionMinIntervalUs,
                dc->PredictionMaxIntervalUs);
        npgb_lag_pattern_observe(f, gc, now_us, delta,
            dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        if (!idle_gap && gc->EnableInboundTailErrorLead) {
            double prior = f->RxEnsemblePredIntervalUs;
            if (prior > 0.0 && npgb_double_valid(prior))
                npgb_tail_error_record_locked(gb, FALSE,
                    (UINT64)fabs((double)delta - prior));
        }
        if (gc->EnablePredictionErrorRecovery && f->RxRecoveryActive)
            npgb_recovery_observe(TRUE, &f->RxRecoveryActive, &f->RxRecoverySamples,
                f->RxEnsemblePredIntervalUs, delta, gc);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) f->RxBurstCount++;
        }
        else f->RxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, FALSE, do_bayes, do_pll, do_long_state, do_robust_state);
                if (model_logic == 2u) { npgb_l2_mad_reset(&f->RxL2Mad); npgb_l2_cycle_reset(f, FALSE); npgb_l2_quantile_clear_pending(f, FALSE); npgb_l2_residual_reset(f, FALSE); }
                npgb_recompute_deadline_caches_locked(gb);
                npgb_update_error_contribution_locked(gb, f, FALSE);
                npgb_update_rx_lead_error_for_flow_locked(gb, f);
                npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
                LeaveCriticalSection(&gb->Lock);
                return;
            }
            f->RxBurstCount = 0;
            if (model_logic == 2u &&
                (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_IDLE_WARM_START) == 0u &&
                f->RxL2IdleCadenceSamples >= 8u &&
                npgb_double_valid(f->RxL2IdleCadenceMeanUs) &&
                f->RxL2IdleCadenceMeanUs >= (double)dc->PredictionMinIntervalUs &&
                f->RxL2IdleCadenceMeanUs <= (double)dc->PredictionMaxIntervalUs) {
                model_delta=(UINT64)f->RxL2IdleCadenceMeanUs;
                f->RxL2IdleWarmStartUsed++;
            } else if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        if (f->RxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->RxNextArrivalUs);
            UINT64 confidence_ae = ae;
            if (model_logic == 3u &&
                npgb_double_valid(f->RxL3LastIncumbentForecastUs) &&
                f->RxL3LastIncumbentForecastUs > 0.0) {
                double incumbent_error = fabs((double)delta -
                    f->RxL3LastIncumbentForecastUs);
                if (npgb_double_valid(incumbent_error) &&
                    incumbent_error < (double)UINT64_MAX)
                    confidence_ae = (UINT64)incumbent_error;
            }
            if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples) {
                npgb_add_u64_sat(&f->RxPredErrSumUs, confidence_ae);
                if (f->RxPredErrors < 0xFFFFFFFFu) f->RxPredErrors++;
                f->RxPredErrEwmaUs = (f->RxPredErrEwmaUs <= 0.0) ?
                    (double)confidence_ae : ((1.0 - prediction_error_alpha) *
                    f->RxPredErrEwmaUs + prediction_error_alpha * (double)confidence_ae);
                if (!npgb_double_valid(f->RxPredErrEwmaUs) || f->RxPredErrEwmaUs < 0.0) f->RxPredErrEwmaUs = 0.0;
            }
            if (f->RxArmed) {
                UINT64 eff_rx_w = (f->RxEffectiveWindowUs != 0)
                                    ? (UINT64)f->RxEffectiveWindowUs
                                    : (gc->EnableAdaptiveWindow ? (UINT64)gb->RxAdaptiveWindowUs : (UINT64)gc->InboundPreemptWindowUs);
                if (ae <= eff_rx_w) {
                    InterlockedIncrement64(&gb->ArmedHits);
                    InterlockedIncrement64(&gb->RxArmedHits);
                    npgb_add_u64_sat(&f->RxArmedHits, 1ULL);
                    if (!idle_gap)
                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *
                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;
                } else if (ae >= miss_limit_us) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->RxArmedMisses);
                    npgb_add_u64_sat(&f->RxArmedMisses, 1ULL);
                }
            } else if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples) {
                gb->PreArmJitterUs = (1.0 - arm_jitter_alpha) *
                    gb->PreArmJitterUs + arm_jitter_alpha * (double)ae;
            }
        }

        {
            BOOL rx_change_point = FALSE;
            double rx_holt_pred_before = f->RxHoltPredIntervalUs;
            double rx_fast_pred_before = f->RxFastPredIntervalUs;
            double rx_long_pred_before = f->RxLongPredIntervalUs;
            double rx_pll_pred_before = f->RxPllPredIntervalUs;
            double rx_ensemble_pred_before = f->RxEnsemblePredIntervalUs;
            if (idle_gap) {
                rx_change_point = TRUE;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            } else if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) {
                rx_change_point = npgb_change_point((double)delta,
                    f->RxLevelUs, f->RxVarUs,
                    &f->RxShiftUpCount, &f->RxShiftDownCount, dc);
            } else {
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (model_logic == 2u)
                rx_change_point = npgb_bocpd_change_point(
                    f, FALSE, model_logic, now_us, delta, idle_gap, gc) ||
                    rx_change_point;
            if (rx_change_point) {
                if (model_logic == 2u)
                    WdnpGameBubbleTechBocpdReset(&f->Tech.RxBocpd);
                f->RxL3ResidualPreviousUs=0.0;
                f->RxL3ResidualCovariance=0.0;
                f->RxL3ResidualVariance=0.0;
                f->RxL3ResidualSamples=0u;
                npgb_ar2_reset(f, FALSE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->RxRecoveryActive = TRUE;
                    f->RxRecoverySamples = 0;
                }
                /* Match outbound: retain one prior cadence observation
                 * across a long gap, then assimilate the first new interval. */
                {
                    BOOL rx_seed_warm = (model_logic == 3u && delta >= idle_limit_us &&
                        npgb_double_valid(f->RxLevelUs) && f->RxLevelUs > 0.0);
                    BOOL rx_preserve_warm = (model_logic == 3u &&
                        f->RxL3WarmStartPending && delta < idle_limit_us);
                    if (rx_seed_warm) {
                        model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                            (UINT64)f->RxLevelUs, dc->PredictionMinIntervalUs,
                            dc->PredictionMaxIntervalUs);
                        f->RxL3WarmStartPending = TRUE;
                    }
                    if (!rx_preserve_warm) {
                        f->RxLevelUs = (double)model_delta;
                        f->RxFastLevelUs = (double)model_delta;
                        f->RxSamples = rx_seed_warm ? 1u : 0u;
                        f->RxFastSamples = rx_seed_warm ? 1u : 0u;
                    }
                    f->RxTrendUs = f->RxVarUs = 0.0;
                    f->RxHoltPredIntervalUs = f->RxLevelUs;
                    f->RxFastPredIntervalUs = f->RxFastLevelUs;
                    f->RxEnsemblePredIntervalUs = (double)model_delta;
                }
                f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
                f->RxHoltErrSamples = f->RxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
                f->RxEnsembleCalHitRatePct = 0.0;
                f->RxHoltCalSamples = f->RxFastCalSamples = 0;
                f->RxEnsembleCalSamples = 0;
                if (do_long_state) {
                    f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                    f->RxLongSamples = f->RxLongErrSamples = 0;
                }
                f->RxPredErrEwmaUs = 0.0;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (rx_change_point || (!dc->BayesianBurstLearning &&
                    f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, FALSE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!rx_change_point && (dc->BayesianBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (rx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(rx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesHoltHits, &f->RxBayesHoltTrials);
                npgb_bayes_score(rx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesFastHits, &f->RxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(rx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesLongHits, &f->RxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(rx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesPllHits, &f->RxBayesPllTrials);
                }
            }
            if (do_robust_state) {
                if (model_logic == 2u) {
                    npgb_l2_mad_observe(&f->RxL2Mad, delta, gc, dc,
                        rx_change_point,
                        f->RxBurstCount >= dc->BurstMinConsecutiveIntervals);
                } else if (rx_change_point ||
                    (!dc->RobustBurstLearning && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals)) {
                    npgb_robust_reset(TRUE, f, FALSE);
                } else {
                    model_delta = npgb_robust_clip(TRUE, f, FALSE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
                }
            }
            /* Long-timescale cadence intentionally learns the raw observed
             * interval; robust clipping belongs to the short-term Holt/fast
             * model, while this predictor tracks sustained real cadence. */
            if (do_long && !dc->LongTimescaleBurstLearning &&
                f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                f->RxLongSamples = f->RxLongErrSamples = 0;
            }
            if (do_long && (dc->LongTimescaleBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = (model_logic == 2u || dc->LongTimescaleRawCadence) ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!rx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(rx_long_pred_before) &&
                        rx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - rx_long_pred_before);
                        f->RxLongPredErrEwmaUs = (f->RxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->RxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->RxLongPredErrEwmaUs) || f->RxLongPredErrEwmaUs < 0.0) f->RxLongPredErrEwmaUs = 0.0;
                        if (f->RxLongErrSamples < 0xFFFFFFFFu) f->RxLongErrSamples++;
                    }
                    if (f->RxLongSamples == 0 || !npgb_double_valid(f->RxLongLevelUs) ||
                        f->RxLongLevelUs <= 0.0)
                        f->RxLongLevelUs = (double)long_sample;
                    else
                        f->RxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->RxLongLevelUs;
                    if (f->RxLongSamples < 0xFFFFFFFFu) f->RxLongSamples++;
                    f->RxLongPredIntervalUs = f->RxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && rx_change_point))
                    npgb_phase_pll_clear(f, FALSE);
                else
                    npgb_phase_pll_update(f, FALSE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!idle_gap && (!rx_change_point || dc->ChangePointPriorForecastCalibration)) {
                npgb_calibration_update(rx_holt_pred_before, (double)delta, dc,
                    &f->RxHoltCalHitRatePct, &f->RxHoltCalSamples);
                npgb_calibration_update(rx_fast_pred_before, (double)delta, dc,
                    &f->RxFastCalHitRatePct, &f->RxFastCalSamples);
                npgb_calibration_update(
                    (model_logic == 3u && f->RxL3LastIncumbentForecastUs > 0.0) ?
                        f->RxL3LastIncumbentForecastUs : rx_ensemble_pred_before,
                    (double)delta, dc,
                    &f->RxEnsembleCalHitRatePct, &f->RxEnsembleCalSamples);
            }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_holt_pred_before) &&
            rx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - rx_holt_pred_before);
            f->RxHoltPredErrEwmaUs = (f->RxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxHoltPredErrEwmaUs) || f->RxHoltPredErrEwmaUs < 0.0) f->RxHoltPredErrEwmaUs = 0.0;
            if (f->RxHoltErrSamples < 0xFFFFFFFFu) f->RxHoltErrSamples++;
        }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_fast_pred_before) &&
            rx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - rx_fast_pred_before);
            f->RxFastPredErrEwmaUs = (f->RxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxFastPredErrEwmaUs) || f->RxFastPredErrEwmaUs < 0.0) f->RxFastPredErrEwmaUs = 0.0;
            if (f->RxFastErrSamples < 0xFFFFFFFFu) f->RxFastErrSamples++;
        }
        {
            double fast_alpha;
            if (model_logic == 2u && !idle_gap &&
                (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_IDLE_WARM_START) == 0u &&
                f->RxL2IdleFastAdaptRemaining != 0u) {
                alpha=1.0;
                f->RxL2IdleFastAdaptRemaining--;
                f->RxL2IdleFastAdaptUsed++;
            }
            fast_alpha=(double)dc->FastEwmaAlphaFloorPermille/1000.0;
            if (fast_alpha < alpha) fast_alpha = alpha;
            WdnpGameBubbleFastStep(&f->RxFastLevelUs,&f->RxFastSamples,
                                  fast_alpha,model_delta);
        }
        }

        npgb_holt(&f->RxLevelUs, &f->RxTrendUs, &f->RxVarUs,
                   &f->RxSamples, alpha, beta, variance_alpha, model_delta);

        {
            double p;
            double holt_p = f->RxLevelUs + f->RxTrendUs;
            if (model_logic == 2u) {
                f->RxL2BayesPredIntervalUs = 0.0;
                f->RxL2BestOfPredIntervalUs = 0.0;
                f->RxL2AdaptivePredIntervalUs = 0.0;
            }
            double fast_p = f->RxFastLevelUs;
            /* Reset-based prediction keeps Holt/Fast as the short-term base; auxiliary
             * models contribute when their retained history is valid. */
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->RxLongPredIntervalUs,
                    f->RxPllPredIntervalUs,
                    f->RxBayesHoltHits, f->RxBayesHoltTrials,
                    f->RxBayesFastHits, f->RxBayesFastTrials,
                    f->RxBayesLongHits, f->RxBayesLongTrials,
                    f->RxBayesPllHits, f->RxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
                if (model_logic == 2u) f->RxL2BayesPredIntervalUs = p;
            } else if (f->RxHoltErrSamples >= 2 && f->RxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he, fe, holt_weight, fast_weight, denom;
                (void)WdnpGameBubbleHoltFastWeights(
                    f->RxHoltPredErrEwmaUs,f->RxFastPredErrEwmaUs,
                    f->RxHoltErrSamples,f->RxFastErrSamples,
                    f->RxHoltCalHitRatePct,f->RxFastCalHitRatePct,
                    f->RxHoltCalSamples,f->RxFastCalSamples,
                    dc->EnablePredictionCalibration,dc->CalibrationMinSamples,
                    &he,&fe,&holt_weight,&fast_weight,&denom);
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->RxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->RxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->RxLongPredIntervalUs) &&
                        f->RxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxLongPredErrEwmaUs)) {
                        double long_error = f->RxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->RxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->RxPllSamples >= gc->PhasePllMinSamples &&
                        f->RxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->RxPllPredIntervalUs) && f->RxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->RxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->RxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble &&
                (model_logic == 2u || (do_long && do_pll)) &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->RxLongPredIntervalUs, f->RxPllPredIntervalUs };
                double errors[4] = { f->RxHoltPredErrEwmaUs,
                    f->RxFastPredErrEwmaUs, f->RxLongPredErrEwmaUs,
                    f->RxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->RxHoltErrSamples,
                    f->RxFastErrSamples,
                    (f->RxLongSamples < f->RxLongErrSamples) ? f->RxLongSamples : f->RxLongErrSamples,
                    (f->RxPllSamples < f->RxPllErrSamples) ? f->RxPllSamples : f->RxPllErrSamples
                };
                double best_prediction;
                BOOL best_ok;
                if (model_logic == 2u)
                    best_ok = npgb_l2_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction);
                else
                    best_ok = npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction);
                if (best_ok) {
                    p = best_prediction;
                    if (model_logic == 2u) f->RxL2BestOfPredIntervalUs = best_prediction;
                }
            }
            f->RxHoltPredIntervalUs = holt_p;
            f->RxFastPredIntervalUs = fast_p;
            if (model_logic != 3u && WdnpGameBubbleShouldUseAdaptiveModelSelection(
                    model_logic, gc->EnableAdaptiveModelSelection))
                npgb_adaptive_model_select(f, gc, FALSE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    WdnpGameBubbleShouldUseAdaptiveModelSelection(
                        model_logic, gc->EnableAdaptiveModelSelection));
            if (model_logic == 2u && gc->EnableAdaptiveModelSelection)
                f->RxL2AdaptivePredIntervalUs = p;
            if (gc->EnableLagPatternCorrelation)
                npgb_lag_pattern_blend(f, gc, &p, f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, FALSE, &p,
                    f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->RxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->RxLevelUs, f->RxVarUs, f->RxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->RxHoltPredIntervalUs = f->RxLevelUs + f->RxTrendUs;
            f->RxFastPredIntervalUs = f->RxFastLevelUs;
            if (model_logic == 3u) {
                UINT8 regime = f->RxL3Regime;
                p = npgb_l3_predict(gb, f, FALSE,
                    key->Protocol == WDNP_IPPROTO_UDP, p,
                    f->RxHoltPredIntervalUs, f->RxFastPredIntervalUs,
                    (do_long_state && regime == 3u) ? f->RxLongPredIntervalUs : 0.0,
                    do_pll ? f->RxPllPredIntervalUs : 0.0,
                    gc->EnableAr2Prediction ? f->RxAr2PredIntervalUs : 0.0,
                    gc->L3EnableCycleExpert ? npgb_l3_cycle_predict(f,FALSE,regime,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs) : 0.0,
                    regime, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs);
            }
            if (model_logic == 2u) {
                p = npgb_l2_union_predict(f, FALSE, p, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_RESIDUAL_CORRECTION) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_BIAS_CORRECTION) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_POST_GAP_HOLT) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N1_GRID) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N3_MULTI_MODE) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N4_REVERSE_LAG) == 0u,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u,
                    f->PatternMemory[1].PredictedIntervalUs,
                    gb->PatternMemory ? gc->PatternMemoryInboundMode : 0u,
                    gc->TechFixedShareInboundMode,
                    WdnpGbMemoryIsDriftShadow(gb->PatternMemory,
                        &f->PatternMemory[1], gc->PatternMemoryDriftGuard),
                    pkt_len, gc, dc);
                npgb_l2_residual_publish(f, FALSE, p);
                p = npgb_l2_quantile_publish(f, FALSE, p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_QUANTILE_OFFSET) == 0u);
            }
            f->RxEnsemblePredIntervalUs = p;
            f->RxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }
        f->RxArmed = FALSE;

        if (core) {
            npgb_update_aggregate(core,
                                  &core->GameRxIntervalEwmaUs,
                                  &core->GameRxJitterEwmaUs,
                                  &core->GameRxIntervalSumUs,
                                  &core->GameRxIntervalSamples,
                                  &core->GameRxIntervalMaxUs,
                                  delta, iv_pm, jit_pm);
        }
    }

    /* ★ Phase 3 — lag EWMA (cross-direction arrival-gap correlation; not RTT). */
    if (gb->Cfg->GameBubble.EnableLagCorrelation &&
        gb->Cfg->GameBubble.EnableOutbound &&
        gb->Cfg->GameBubble.EnableInbound &&
        f->TxLastArrivalUs != 0 && f->RxLastArrivalUs != 0) {
        LONG64 lag = (LONG64)f->RxLastArrivalUs - (LONG64)f->TxLastArrivalUs;
        if (lag > 0 && (UINT64)lag < 5000000ULL) {
            double a = (double)gb->Cfg->GameBubble.LagEwmaAlphaPermille / 1000.0;
            if (a < 0.0) a = 0.0;
            if (a > 1.0) a = 1.0;
            if (f->LagSamples == 0) f->LagEwmaUs = (double)lag;
            else f->LagEwmaUs = (1.0 - a) * f->LagEwmaUs + a * (double)lag;
            if (f->LagSamples < 0xFFFFFFFFu) f->LagSamples++;
        }
    }

    /* Cache the current direction's scheduling decision and publish its deadline. */
    npgb_update_flow_schedule_l2_locked(gb, f, dir == 0, model_logic, gc);
    if (model_logic == 2u)
        npgb_l2_apply_sigma_deadline(gb, f, dir == 0, gc);
    npgb_update_error_contribution_locked(gb, f, dir == 0);
    npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);

    LeaveCriticalSection(&gb->Lock);
}

#ifdef WDNP_GB_TEST_HOOKS
static volatile LONG64 g_wdnp_gb_l2_dispatch_count;
UINT64 WdnpGameBubbleTestL2DispatchCount(VOID)
{
    return (UINT64)InterlockedCompareExchange64(&g_wdnp_gb_l2_dispatch_count, 0, 0);
}
#endif

static VOID WdnpGameBubbleOnPacketLogic2(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                             const WDNP_FLOW_KEY *key,
                             const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                             UINT32 pkt_len, UINT64 now_us)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    WDNP_CFG_GAME_BUBBLE l2_effective_cfg;
    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
#ifdef WDNP_GB_TEST_HOOKS
    InterlockedIncrement64(&g_wdnp_gb_l2_dispatch_count);
#endif
    npgb_l2_make_effective_config(gc, &l2_effective_cfg);
    if (key && key->Protocol == WDNP_IPPROTO_UDP &&
        ((dir == 0 && gc->EnableOutbound) || (dir != 0 && gc->EnableInbound))) {
        WDNP_GB_AB_COUNTERS *ab = dir == 0 ? &gb->TxL2AB : &gb->RxL2AB;
        InterlockedIncrement64(&ab->PacketsSeen);
    }
#ifdef WDNP_GB_TRACE_ARRIVALS
    if (key && key->Protocol == WDNP_IPPROTO_UDP) {
        WdxControlLogAt(CC_LOG_TRACE,
            "GB_TRACE,arrival_us=%llu,direction=%s,selector=%u\n",
            (unsigned long long)now_us,dir==0?"tx":"rx",2u);
    }
#endif
    WdnpGameBubbleOnPacketLogic2Post(gb, core, key, rtt_key, dir, pkt_len,
                                     now_us, &l2_effective_cfg);
    if (key && (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_LEGACY_SHADOW) == 0u) {
        WDNP_GB_FLOW *shadow_flow;
        EnterCriticalSection(&gb->Lock);
        shadow_flow = npgb_find(gb, key, FALSE);
        if (shadow_flow) {
            double *legacy_forecast = dir == 0 ?
                &shadow_flow->TxL2LegacyForecastUs : &shadow_flow->RxL2LegacyForecastUs;
            (void)npgb_l2_legacy_shadow_step(&l2_effective_cfg, key, dir,
                now_us, &shadow_flow->L2LegacyShadow, legacy_forecast);
        }
        LeaveCriticalSection(&gb->Lock);
    }
}
