#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "../include/np/windivert_np_gamebubble_math.h"

static void test_disagreement_guard_respects_configuration(void)
{
    assert(WdnpGameBubbleShouldUseDisagreementGuard(3u,0)==0);
    assert(WdnpGameBubbleShouldUseDisagreementGuard(3u,1)==1);
    assert(WdnpGameBubbleShouldUseDisagreementGuard(1u,0)==0);
    assert(WdnpGameBubbleShouldUseDisagreementGuard(2u,1)==1);
}

static void test_idle_gap_discards_pending_without_scoring(void)
{
    double pending[7]={100,200,300,400,500,600,700};
    double final_forecast=800.0;
    WdnpGameBubbleL3ClearPending(pending,&final_forecast);
    assert(final_forecast==0.0);
    for(uint32_t i=0u;i<7u;i++) assert(pending[i]==0.0);
}


static void test_incumbent_safety_gate(void)
{
    assert(!WdnpGameBubbleL3ShouldUseIncumbent(120.0,100.0,7u,7u));
    assert(!WdnpGameBubbleL3ShouldUseIncumbent(120.0,100.0,8u,7u));
    assert(!WdnpGameBubbleL3ShouldUseIncumbent(100.0,100.0,8u,8u));
    assert(!WdnpGameBubbleL3ShouldUseIncumbent(90.0,100.0,8u,8u));
    assert(WdnpGameBubbleL3ShouldUseIncumbent(101.0,100.0,8u,8u));
}

static void test_incumbent_fallback_latch_recovers_from_shadow_scoring(void)
{
    int using_incumbent=0;
    uint32_t better=0u,worse=0u,blend_n=0u,incumbent_n=0u,i;
    double blend_loss=0.0,incumbent_loss=0.0;
    /* Shadow is worse for the first 24 packets; both forecasts are scored. */
    for(i=0u;i<24u;i++) {
        WdnpGameBubbleL3ScoreRegimeLoss(1200.0,1000.0,0.35,
            &blend_loss,&blend_n);
        WdnpGameBubbleL3ScoreRegimeLoss(1050.0,1000.0,0.35,
            &incumbent_loss,&incumbent_n);
        WdnpGameBubbleL3UpdateEvidenceStreaks(1200.0,1050.0,1000.0,
            &better,&worse);
        using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
            blend_loss,incumbent_loss,blend_n,incumbent_n,
            using_incumbent,&better,&worse,(uint64_t)better,(uint64_t)worse);
    }
    assert(using_incumbent==1);
    /* The shadow improves while fallback is active; keep scoring it. */
    for(i=0u;i<48u;i++) {
        WdnpGameBubbleL3ScoreRegimeLoss(1000.0,1000.0,0.35,
            &blend_loss,&blend_n);
        WdnpGameBubbleL3ScoreRegimeLoss(1200.0,1000.0,0.35,
            &incumbent_loss,&incumbent_n);
        WdnpGameBubbleL3UpdateEvidenceStreaks(1000.0,1200.0,1000.0,
            &better,&worse);
        using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
            blend_loss,incumbent_loss,blend_n,incumbent_n,
            using_incumbent,&better,&worse,(uint64_t)better,(uint64_t)worse);
    }
    assert(using_incumbent==0);
}

static void test_incumbent_fallback_stays_when_blend_remains_worse(void)
{
    int using_incumbent=0;
    uint32_t better=0u,worse=0u,blend_n=0u,incumbent_n=0u,i;
    double blend_loss=0.0,incumbent_loss=0.0;
    for(i=0u;i<128u;i++) {
        WdnpGameBubbleL3ScoreRegimeLoss(1200.0,1000.0,0.35,
            &blend_loss,&blend_n);
        WdnpGameBubbleL3ScoreRegimeLoss(1050.0,1000.0,0.35,
            &incumbent_loss,&incumbent_n);
        WdnpGameBubbleL3UpdateEvidenceStreaks(1200.0,1050.0,1000.0,
            &better,&worse);
        using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
            blend_loss,incumbent_loss,blend_n,incumbent_n,
            using_incumbent,&better,&worse,(uint64_t)better,(uint64_t)worse);
        if(i<15u)assert(using_incumbent==0);
        else assert(using_incumbent==1);
    }
}

static void test_logic3_starts_on_incumbent_until_blend_proves_better(void)
{
    int using_incumbent=1;
    uint32_t better=0u,worse=0u,blend_n=0u,incumbent_n=0u,i;
    double blend_loss=0.0,incumbent_loss=0.0;
    for(i=0u;i<16u;i++) {
        WdnpGameBubbleL3ScoreRegimeLoss(1000.0,1000.0,0.35,
            &blend_loss,&blend_n);
        WdnpGameBubbleL3ScoreRegimeLoss(1200.0,1000.0,0.35,
            &incumbent_loss,&incumbent_n);
        WdnpGameBubbleL3UpdateEvidenceStreaks(1000.0,1200.0,1000.0,
            &better,&worse);
        using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
            blend_loss,incumbent_loss,blend_n,incumbent_n,
            using_incumbent,&better,&worse,(uint64_t)better,(uint64_t)worse);
        if(i<15u)assert(using_incumbent==1);
        else assert(using_incumbent==0);
    }
    /* A single worse observation is not enough to flip the latch back. */
    WdnpGameBubbleL3ScoreRegimeLoss(1200.0,1000.0,0.35,
        &blend_loss,&blend_n);
    WdnpGameBubbleL3ScoreRegimeLoss(1000.0,1000.0,0.35,
        &incumbent_loss,&incumbent_n);
    WdnpGameBubbleL3UpdateEvidenceStreaks(1200.0,1000.0,1000.0,
        &better,&worse);
    using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
        blend_loss,incumbent_loss,blend_n,incumbent_n,
        using_incumbent,&better,&worse,(uint64_t)better,(uint64_t)worse);
    assert(using_incumbent==0);
}


static void test_latch_requires_net_shadow_wins(void)
{
    uint32_t better=16u,worse=0u;
    int using_incumbent=1;
    /* A perfect-looking recent streak cannot promote when total paired
     * evidence still contains more shadow losses than wins. */
    assert(WdnpGameBubbleL3UpdateIncumbentLatch(
        90.0,100.0,32u,32u,using_incumbent,&better,&worse,100u,120u)==1);
    assert(WdnpGameBubbleL3UpdateIncumbentLatch(
        90.0,100.0,32u,32u,using_incumbent,&better,&worse,140u,120u)==0);
}

static void test_incumbent_is_not_double_counted_as_an_expert(void)
{
    double c[7]={1000,2000,0,0,0,0,3000};
    double e[7]={10,1000,0,0,0,0,1};
    double next[7];
    uint32_t n[7]={20,20,0,0,0,0,20};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double p=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,4000,next,3000);
    /* Candidate 6 is the already-composed incumbent. It remains available
     * for latch comparison, but must not be reintroduced as a 7th voter. */
    assert(p>1000.0 && p<2000.0);
    assert(next[6]==3000.0);
}

static void test_best_expert_promotion_uses_paired_magnitude_evidence(void)
{
    /* Positive paired magnitude evidence is sufficient; packet win-count is not. */
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,8u,8u,0u,100u,0.10,0.10,0.02,0.02,8u,10.0,2.0,8u)==1);
    /* Every regime requires at least 10% improvement. */
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.1,100.0,100u,100u,100u,0u,0.10,0.10,0.02,0.02,100u,10.0,2.0,100u)==0);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,100u,100u,100u,0u,0.106,0.10,0.02,0.02,100u,10.0,2.0,100u)==0);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,100u,100u,100u,0u,0.10,0.10,0.026,0.02,100u,10.0,2.0,100u)==0);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,7u,100u,100u,0u,0.10,0.10,0.02,0.02,100u,10.0,2.0,100u)==0);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,100u,100u,100u,0u,0.10,0.10,0.02,0.02,7u,10.0,2.0,100u)==0);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,100u,100u,100u,0u,0.10,0.10,0.02,0.02,100u,10.0,2.0,7u)==0);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        2u,90.0,100.0,100u,100u,100u,0u,0.10,0.10,0.02,0.02,100u,1.9,2.0,100u)==0);
    /* Regime 0 uses the same 32-sample magnitude and MAE thresholds. */
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        0u,90.0,100.0,100u,100u,0u,100u,0.10,0.10,0.02,0.02,100u,10.0,2.0,100u)==1);
    assert(WdnpGameBubbleL3ShouldPromoteBestExpert(
        0u,95.0,100.0,100u,100u,100u,0u,0.10,0.10,0.02,0.02,100u,10.0,2.0,100u)==0);
}
static void test_noisy_best_expert_override_requires_clear_gap(void)
{
    double c[7]={1200.0,2000.0,0.0,0.0,0.0,1000.0,1500.0};
    double e[7]={100.0,300.0,0.0,0.0,0.0,0.0,150.0};
    uint32_t n[7]={32u,32u,0u,0u,0u,32u,32u};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double selected=0.0;
    rn[3][5]=4u; /* sparse local evidence must not erase a trained global expert */
    assert(WdnpGameBubbleL3BestExpertOverride(c,e,n,&re[0][0],&rn[0][0],
        3u,100u,3000u,&selected)==1);
    assert(selected==1000.0); /* zero-MAE expert is a valid winner */
    rn[3][5]=0u;
    e[0]=0.0; /* two exact experts have no evidence-based separation */
    assert(WdnpGameBubbleL3BestExpertOverride(c,e,n,&re[0][0],&rn[0][0],
        3u,100u,3000u,&selected)==0);
    e[0]=100.0;e[5]=100.0;e[1]=120.0; /* less than a 25% loss gap */
    assert(WdnpGameBubbleL3BestExpertOverride(c,e,n,&re[0][0],&rn[0][0],
        3u,100u,3000u,&selected)==0);
    e[1]=300.0;e[5]=300.0;
    assert(WdnpGameBubbleL3BestExpertOverride(c,e,n,&re[0][0],&rn[0][0],
        0u,100u,3000u,&selected)==1);
    assert(WdnpGameBubbleL3BestExpertOverride(c,e,n,&re[0][0],&rn[0][0],
        4u,100u,3000u,&selected)==0);
}

static void test_zero_mae_expert_participates_in_blend(void)
{
    double c[7]={1500.0,0.0,0.0,0.0,0.0,1000.0,1500.0};
    double e[7]={500.0,0.0,0.0,0.0,0.0,0.0,500.0};
    uint32_t n[7]={32u,0u,0u,0u,0u,32u,32u};
    uint32_t rn[28]={0};
    double re[28]={0},next[7]={0};
    rn[5]=4u; /* sparse local evidence should shrink toward the trained global prior */
    double result=WdnpGameBubbleL3Blend(c,e,n,re,rn,0u,100u,3000u,next,1500.0);
    assert(result>1140.0 && result<1160.0); /* 70% cap lets the zero-MAE expert lead */
}

static void test_l3_latch_uses_cumulative_absolute_error(void)
{
    double mean=0.0;
    uint32_t n=0u;
    WdnpGameBubbleL3ScoreMeanLoss(1000.0,1200.0,&mean,&n);
    WdnpGameBubbleL3ScoreMeanLoss(1000.0,800.0,&mean,&n);
    assert(n==2u && mean==200.0);
    WdnpGameBubbleL3ScoreMeanLoss(1000.0,1000.0,&mean,&n);
    assert(n==3u && fabs(mean-(400.0/3.0))<0.001);
}

static void test_latch_requires_net_positive_regime_evidence(void)
{
    uint32_t better=16u,worse=0u,samples=32u;
    int using_incumbent=1;
    /* A transient 16-packet streak must not promote when this regime's
     * accumulated evidence still contains more losses than wins. */
    using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
        100.0,150.0,samples,samples,using_incumbent,&better,&worse,15u,20u);
    assert(using_incumbent==1);
    using_incumbent=WdnpGameBubbleL3UpdateIncumbentLatch(
        100.0,150.0,samples,samples,using_incumbent,&better,&worse,30u,20u);
    assert(using_incumbent==0);
}

static void test_regime_only_experts_can_learn_without_global_warmup(void)
{
    double c[7]={1000.0,2000.0,0.0,0.0,0.0,0.0,1500.0};
    double e[7]={0.0,0.0,0.0,0.0,0.0,0.0,0.0};
    double next[7]={0};
    uint32_t n[7]={0u,0u,0u,0u,0u,0u,0u};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double selected;
    /* Before the fix, global samples==0 replaced local samples==3 as the
     * eligibility count, so Blend returned incumbent (1500). With the fix,
     * both local experts qualify and the 70% cap yields exactly 1300. */
    re[0][0]=10.0; re[0][1]=100.0;
    rn[0][0]=rn[0][1]=3u;
    selected=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],
        0u,100u,3000u,next,1500.0);
    assert(fabs(selected-1300.0)<0.01);
    /* Two local observations remain below the three-sample training gate. */
    rn[0][0]=rn[0][1]=2u;
    selected=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],
        0u,100u,3000u,next,1500.0);
    assert(selected==1500.0);
}

static void test_online_loss_changes_expert_weight(void)
{
    double c[7]={1000,2000,0,0,0,0,1500};
    double e[7]={10,1000,0,0,0,0,1000};
    double next[7];
    uint32_t n[7]={20,20,0,0,0,0,20};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double p=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,3000,next,1500);
    assert(p>1000.0 && p<1500.0);
    assert(next[0]==1000.0 && next[1]==2000.0 && next[6]==1500.0);
}

static void test_untrained_expert_is_scored_but_cannot_dominate(void)
{
    double c[7]={1000.0,2000.0,0.0,0.0,0.0,0.0,1500.0};
    double e[7]={100.0,0.0,0.0,0.0,0.0,0.0,100.0};
    double next[7];
    uint32_t n[7]={20u,0u,0u,0u,0u,0u,20u};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double p=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],
        0u,100u,3000u,next,1500.0);
    /* It is retained for next-packet scoring, but contributes no weight
     * until at least three real outcomes have been observed. */
    assert(next[1]==2000.0);
    assert(p>1000.0 && p<1500.0);
}

static void test_normalized_expert_weight_cap(void)
{
    double c[7]={1000,2000,0,0,0,0,0};
    double e[7]={1,100000,0,0,0,0,0};
    double next[7];
    uint32_t n[7]={20,20,0,0,0,0,0};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double p=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,3000,next,1500);
    /* A near-perfect expert may lead, but cannot own more than 70%. */
    assert(p>1250.0 && p<1350.0);
}

static void test_context_switches_expert_preference(void)
{
    double c[7]={0,2000,1000,0,0,0,0};
    double e[7]={0,100,100,0,0,0,0};
    double next[7];
    uint32_t n[7]={0,20,20,0,0,0,0};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    re[0][1]=1000.0; re[0][2]=1.0; rn[0][1]=rn[0][2]=20;
    re[1][1]=1.0; re[1][2]=1000.0; rn[1][1]=rn[1][2]=20;
    double stable=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,3000,next,1500);
    double burst=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],1,100,3000,next,1500);
    assert(stable<1500.0); /* Stable-regime observations favor expert 2. */
    assert(burst>1500.0);  /* Burst-regime observations favor expert 1. */
}

static void test_sparse_regime_loss_is_shrunk_toward_global_prior(void)
{
    double c[7]={0,2000,1000,0,0,0,0};
    double e[7]={0,100,1000,0,0,0,0};
    double next[7];
    uint32_t n[7]={0,20,20,0,0,0,0};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    re[0][1]=1000.0; re[0][2]=1.0;
    rn[0][1]=rn[0][2]=3u;
    /* Three noisy local samples cannot completely reverse a strong
     * cross-regime preference; the old hard switch did so immediately. */
    assert(WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,3000,next,1500)>1500.0);
    rn[0][1]=rn[0][2]=64u;
    assert(WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,3000,next,1500)<1500.0);
}

static void test_regime_specific_learning_overrides_global_warm_start(void)
{
    double c[7]={0,2000,1000,0,0,0,0};
    double e[7]={0,1,1000,0,0,0,0};
    double next[7];
    uint32_t n[7]={0,20,20,0,0,0,0};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    re[0][1]=1000.0; re[0][2]=1.0; rn[0][1]=rn[0][2]=20;
    /* Stable local loss reverses the global preference; burst has no local
     * evidence and therefore falls back to the global warm-start history. */
    assert(WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,3000,next,1500)<1500.0);
    assert(WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],1,100,3000,next,1500)>1500.0);
}

static void test_asymmetric_deadline_quantile_calibration(void)
{
    double late_offset=0.0, early_offset=0.0;
    uint32_t late_samples=0u, early_samples=0u;
    uint32_t i;
    for(i=0u;i<10u;i++) {
        WdnpGameBubbleL3UpdateQuantileOffset(1000.0,800.0,0.0,1.0,0.25,
            &late_offset,&late_samples);
        WdnpGameBubbleL3UpdateQuantileOffset(1000.0,1200.0,1.0,0.0,0.25,
            &early_offset,&early_samples);
    }
    assert(late_samples==10u && early_samples==10u);
    assert(late_offset<0.0);  /* Late forecasts move the target quantile earlier. */
    assert(early_offset>0.0); /* Early forecasts move the target quantile later. */
    assert(late_offset>=-100.0 && early_offset<=100.0);
}


static void test_pending_forecasts_are_discarded_when_logic3_is_inactive(void)
{
    double pending[7]={100,200,300,400,500,600,700};
    double final_forecast=800.0;
    uint32_t i;
    WdnpGameBubbleL3ClearPending(pending,&final_forecast);
    assert(final_forecast==0.0);
    for(i=0u;i<7u;i++) assert(pending[i]==0.0);
}


static void test_stationary_gaussian_quantile_offset_stays_near_zero(void)
{
    const double sds[3]={150.0,400.0,1000.0};
    const double mean=15625.0;
    uint32_t k;
    for(k=0u;k<3u;k++) {
        double offset=0.0, early=0.0, late=0.0;
        uint32_t samples=0u, i, early_n=0u, late_n=0u;
        double base_abs=0.0, final_abs=0.0;
        /* Deterministic symmetric pseudo-Gaussian trace: twelve centered
         * uniform draws approximate a normal variate without RNG state. */
        for(i=0u;i<60000u;i++) {
            uint32_t j; double z=0.0, actual, residual;
            for(j=0u;j<12u;j++) {
                uint32_t x=(i*1664525u + j*1013904223u + 12345u);
                z += ((double)(x & 0xFFFFu)/65535.0)-0.5;
            }
            actual=mean + z*sds[k];
            residual=actual-mean;
            if(residual>0.0) early_n++; else if(residual<0.0) late_n++;
            if(i>0u) {
                early=0.995*early + 0.005*(residual>0.0?1.0:0.0);
                late=0.995*late + 0.005*(residual<0.0?1.0:0.0);
                WdnpGameBubbleL3UpdateQuantileOffset(mean,actual,early,late,
                    0.15,&offset,&samples);
            }
            base_abs += residual<0.0?-residual:residual;
            final_abs += (residual-offset)<0.0?-(residual-offset):(residual-offset);
        }
        assert(fabs(offset)<mean*0.01);
        assert(final_abs <= base_abs*1.01);
        assert(early_n>0u && late_n>0u);
    }
}

static void test_quantile_offset_application_is_bounded(void)
{
    assert(WdnpGameBubbleL3ApplyQuantileOffset(1000.0,-500.0,100u,2000u)==900.0);
    assert(WdnpGameBubbleL3ApplyQuantileOffset(1000.0,500.0,100u,2000u)==1100.0);
    assert(WdnpGameBubbleL3ApplyQuantileOffset(50.0,-20.0,100u,2000u)==100.0);
    assert(WdnpGameBubbleL3ApplyQuantileOffset(1900.0,500.0,100u,2000u)==2000.0);
}

static void test_regime_detection(void)
{
    assert(WdnpGameBubbleL3ClassifyRegime(500,1000,0,0.0,100.0,0.1,0.25)==1u);
    assert(WdnpGameBubbleL3ClassifyRegime(2000,1000,0,1000.0,500.0,0.1,0.25)==2u);
    assert(WdnpGameBubbleL3ClassifyRegime(1000,1000,0,0.0,500.0,0.5,0.25)==3u);
    assert(WdnpGameBubbleL3ClassifyRegime(1000,1000,0,0.0,500.0,0.1,0.25)==0u);
}

static void test_forecasts_are_scored_in_their_issue_regime(void)
{
    /* The next packet may be in a different regime; it must not relabel the
     * prediction that was issued under the previous regime. */
    assert(WdnpGameBubbleL3ScoringRegime(0u)==0u);
    assert(WdnpGameBubbleL3ScoringRegime(1u)==1u);
    assert(WdnpGameBubbleL3ScoringRegime(2u)==2u);
    assert(WdnpGameBubbleL3ScoringRegime(3u)==3u);
    assert(WdnpGameBubbleL3ScoringRegime(4u)==0u);
}

static void test_regime_hysteresis(void)
{
    uint32_t streak=0u;
    uint8_t regime=0u;
    regime=WdnpGameBubbleL3AdvanceRegime(regime,1u,&streak);
    assert(regime==0u && streak==1u);
    regime=WdnpGameBubbleL3AdvanceRegime(regime,1u,&streak);
    assert(regime==1u && streak==0u);
    regime=WdnpGameBubbleL3AdvanceRegime(regime,2u,&streak);
    assert(regime==1u && streak==1u);
    regime=WdnpGameBubbleL3AdvanceRegime(regime,1u,&streak);
    assert(regime==1u && streak==0u);
}

static void test_regime_loss_ewma(void)
{
    double error=0.0;
    uint32_t samples=0u;
    WdnpGameBubbleL3ScoreRegimeLoss(1000.0,1200.0,0.25,&error,&samples);
    assert(samples==1u && error==200.0);
    WdnpGameBubbleL3ScoreRegimeLoss(1000.0,800.0,0.25,&error,&samples);
    assert(samples==2u && error==200.0);
}

static void test_prequential_early_late_miss_rates(void)
{
    double early_rate=0.0, late_rate=0.0;
    uint32_t samples=0;
    WdnpGameBubbleL3ScoreMissDirection(1000.0,1200.0,0.25,
        &early_rate,&late_rate,&samples);
    assert(samples==1u && early_rate==1.0 && late_rate==0.0);
    WdnpGameBubbleL3ScoreMissDirection(1000.0,800.0,0.25,
        &early_rate,&late_rate,&samples);
    assert(samples==2u);
    assert(early_rate==0.75 && late_rate==0.25);
}


static void test_invalid_candidates_and_bounds(void)
{
    double c[7]={5000,0,0,0,0,0,0};
    double e[7]={1,0,0,0,0,0,0};
    double next[7];
    uint32_t n[7]={5,0,0,0,0,0,0};
    double re[4][7]={{0}}; uint32_t rn[4][7]={{0}};
    double p=WdnpGameBubbleL3Blend(c,e,n,&re[0][0],&rn[0][0],0,100,2000,next,1800);
    assert(p==1800.0);
    assert(next[0]==0.0);
}


static void test_l2_variable_expert_blend_is_uncapped_and_accepts_one_expert(void)
{
    double c[WDNP_GB_L2_EXPERT_COUNT]={0};
    double e[WDNP_GB_L2_EXPERT_COUNT]={0};
    double next[WDNP_GB_L2_EXPERT_COUNT]={0};
    uint32_t n[WDNP_GB_L2_EXPERT_COUNT]={0};
    double re[4u*WDNP_GB_L2_EXPERT_COUNT]={0};
    uint32_t rn[4u*WDNP_GB_L2_EXPERT_COUNT]={0};
    double p;
    c[9]=1234.0; e[9]=25.0; n[9]=3u;
    p=WdnpGameBubbleL3BlendWithCapN(c,e,n,re,rn,
        WDNP_GB_L2_EXPERT_COUNT,0xFFFFFFFFu,0u,100u,2000u,
        next,1800.0,1.0);
    assert(p==1234.0); /* One usable expert must be published, not fallback. */
    assert(next[9]==1234.0);
    c[1]=1000.0; e[1]=1.0; n[1]=32u;
    c[9]=1800.0; e[9]=1000.0; n[9]=32u;
    p=WdnpGameBubbleL3BlendWithCapN(c,e,n,re,rn,
        WDNP_GB_L2_EXPERT_COUNT,9u,0u,100u,2000u,
        next,1500.0,1.0);
    assert(p==1000.0); /* One independent expert wins; Post is fallback-only. */
    c[1]=0.0; n[1]=0u; e[1]=0.0;
    p=WdnpGameBubbleL3BlendWithCapN(c,e,n,re,rn,
        WDNP_GB_L2_EXPERT_COUNT,9u,0u,100u,2000u,
        next,1500.0,1.0);
    assert(p==1800.0); /* With no independent voter, publish the Post forecast. */
}


static void test_l2_evidence_minimum_three_vs_one_ablation(void)
{
    double c[WDNP_GB_L2_EXPERT_COUNT]={0};
    double e[WDNP_GB_L2_EXPERT_COUNT]={0};
    double next_three[WDNP_GB_L2_EXPERT_COUNT]={0};
    double next_one[WDNP_GB_L2_EXPERT_COUNT]={0};
    uint32_t n[WDNP_GB_L2_EXPERT_COUNT]={0};
    double fallback=1800.0, production, three, one;
    c[0]=1000.0; c[1]=2000.0;
    e[0]=10.0; e[1]=100.0;
    n[0]=1u; n[1]=1u;

    production=WdnpGameBubbleL3BlendWithCapN(c,e,n,NULL,NULL,
        WDNP_GB_L2_EXPERT_COUNT,0xFFFFFFFFu,0u,100u,3000u,
        next_three,fallback,1.0);
    three=WdnpGameBubbleL3BlendWithEvidenceMinN(c,e,n,NULL,NULL,
        WDNP_GB_L2_EXPERT_COUNT,3u,0xFFFFFFFFu,0u,100u,3000u,
        next_three,fallback,1.0);
    one=WdnpGameBubbleL3BlendWithEvidenceMinN(c,e,n,NULL,NULL,
        WDNP_GB_L2_EXPERT_COUNT,1u,0xFFFFFFFFu,0u,100u,3000u,
        next_one,fallback,1.0);

    assert(production==fallback);
    assert(three==fallback);
    assert(one>1000.0 && one<2000.0);
    assert(one!=three);
    assert(next_one[0]==1000.0 && next_one[1]==2000.0);
    /* Pending forecasts are recorded for every valid candidate so low-sample experts can accumulate evidence. */
    assert(next_three[0]==1000.0 && next_three[1]==2000.0);
    printf("L2-EVIDENCE-ABLATION samples=1,1 min3=%.6f min1=%.6f production=%.6f\\n",
        three,one,production);

    n[0]=2u; n[1]=2u;
    one=WdnpGameBubbleL3BlendWithEvidenceMinN(c,e,n,NULL,NULL,
        WDNP_GB_L2_EXPERT_COUNT,1u,0xFFFFFFFFu,0u,100u,3000u,
        next_one,fallback,1.0);
    three=WdnpGameBubbleL3BlendWithEvidenceMinN(c,e,n,NULL,NULL,
        WDNP_GB_L2_EXPERT_COUNT,3u,0xFFFFFFFFu,0u,100u,3000u,
        next_three,fallback,1.0);
    assert(one>1000.0 && one<2000.0);
    assert(three==fallback);
    printf("L2-EVIDENCE-ABLATION samples=2,2 min3=%.6f min1=%.6f\\n",
        three,one);
}


static void test_l2_best_expert_override_uses_clear_pair_gap_without_incumbent(void)
{
    double c[WDNP_GB_L2_EXPERT_COUNT]={0};
    double e[WDNP_GB_L2_EXPERT_COUNT]={0};
    uint32_t n[WDNP_GB_L2_EXPERT_COUNT]={0};
    double re[4u*WDNP_GB_L2_EXPERT_COUNT]={0};
    uint32_t rn[4u*WDNP_GB_L2_EXPERT_COUNT]={0};
    double selected=0.0;
    c[0]=1000.0; c[1]=2000.0;
    e[0]=10.0; e[1]=100.0; n[0]=n[1]=32u;
    assert(WdnpGameBubbleL3BestExpertOverrideN(c,e,n,re,rn,
        WDNP_GB_L2_EXPERT_COUNT,0u,100u,3000u,&selected)==1);
    assert(selected==1000.0);
    e[1]=12.0; /* Less than the 25% separation: retain the contextual blend. */
    assert(WdnpGameBubbleL3BestExpertOverrideN(c,e,n,re,rn,
        WDNP_GB_L2_EXPERT_COUNT,0u,100u,3000u,&selected)==0);
    n[1]=0u; /* One trained expert is handled by BlendWithCapN, not override. */
    assert(WdnpGameBubbleL3BestExpertOverrideN(c,e,n,re,rn,
        WDNP_GB_L2_EXPERT_COUNT,0u,100u,3000u,&selected)==0);
}

static void test_l3_recurrent_idle_gap_forecast(void)
{
    WDNP_GB_L3_CYCLE_STATE s={0};
    uint32_t gap,packet;
    for(gap=0u;gap<2u;gap++) {
        WdnpGameBubbleL3CycleObserveGap(&s,500001.0);
        for(packet=0u;packet<127u;packet++)
            WdnpGameBubbleL3CycleObserve(&s,15625.0,100u,2000000u);
    }
    assert(WdnpGameBubbleL3CycleGapPredict(&s,100u,2000000u)==0.0);
    WdnpGameBubbleL3CycleObserveGap(&s,500001.0);
    for(packet=0u;packet<127u;packet++)
        WdnpGameBubbleL3CycleObserve(&s,15625.0,100u,2000000u);
    assert(fabs(WdnpGameBubbleL3CycleGapPredict(&s,100u,2000000u)-500001.0)<0.01);

    WdnpGameBubbleL3CycleReset(&s);
    WdnpGameBubbleL3CycleObserveGap(&s,500001.0);
    for(packet=0u;packet<127u;packet++)WdnpGameBubbleL3CycleObserve(&s,15625.0,100u,2000000u);
    WdnpGameBubbleL3CycleObserveGap(&s,500001.0);
    for(packet=0u;packet<70u;packet++)WdnpGameBubbleL3CycleObserve(&s,15625.0,100u,2000000u);
    WdnpGameBubbleL3CycleObserveGap(&s,500001.0);
    assert(WdnpGameBubbleL3CycleGapPredict(&s,100u,2000000u)==0.0);

    /* A missing recurrence must expire instead of forecasting the stale gap
     * on every subsequent packet. */
    WdnpGameBubbleL3CycleReset(&s);
    for(gap=0u;gap<3u;gap++) {
        WdnpGameBubbleL3CycleObserveGap(&s,500001.0);
        for(packet=0u;packet<127u;packet++)
            WdnpGameBubbleL3CycleObserve(&s,15625.0,100u,2000000u);
    }
    assert(WdnpGameBubbleL3CycleGapPredict(&s,100u,2000000u)>0.0);
    for(packet=0u;packet<8u;packet++)
        WdnpGameBubbleL3CycleObserve(&s,15625.0,100u,2000000u);
    assert(WdnpGameBubbleL3CycleGapPredict(&s,100u,2000000u)==0.0);
}

static void test_l3_modular_cadence_predictor(void)
{
    WDNP_GB_L3_CYCLE_STATE s={0};
    uint32_t i;
    double predicted;
    /* Stable modular cadence: 37us increments with a 301us wrap. */
    for(i=0u;i<40u;i++) {
        double actual=15475.0+(double)((i*37u)%301u);
        WdnpGameBubbleL3CycleObserve(&s,actual,100u,200000u);
    }
    predicted=WdnpGameBubbleL3CyclePredict(&s,100u,200000u);
    assert(predicted>0.0);
    assert(fabs(predicted-(15475.0+(double)((40u*37u)%301u)))<0.01);
    /* A single large regime jump is not learned as a cadence step. */
    WdnpGameBubbleL3CycleObserve(&s,50000.0,100u,200000u);
    assert(WdnpGameBubbleL3CyclePredict(&s,100u,200000u)==0.0);
    WdnpGameBubbleL3CycleReset(&s);
    assert(WdnpGameBubbleL3CyclePredict(&s,100u,200000u)==0.0);
    /* An idle phase break retains cadence statistics but must not emit a
     * forecast until a new observed interval re-establishes phase. */
    for(i=0u;i<40u;i++) {
        double actual=15475.0+(double)((i*37u)%301u);
        WdnpGameBubbleL3CycleObserve(&s,actual,100u,200000u);
    }
    assert(WdnpGameBubbleL3CyclePredict(&s,100u,200000u)>0.0);
    WdnpGameBubbleL3CycleBreak(&s);
    assert(WdnpGameBubbleL3CyclePredict(&s,100u,200000u)==0.0);
    WdnpGameBubbleL3CycleObserve(&s,16000.0,100u,200000u);
    assert(WdnpGameBubbleL3CyclePredict(&s,100u,200000u)>0.0);
    /* Irregular intervals must not be mistaken for a stable modular cadence. */
    WdnpGameBubbleL3CycleReset(&s);
    {
        uint32_t random_state=0x12345678u;
        for(i=0u;i<256u;i++) {
            random_state=random_state*1664525u+1013904223u;
            WdnpGameBubbleL3CycleObserve(&s,
                13000.0+(double)(random_state%5001u),100u,200000u);
        }
    }
    assert(WdnpGameBubbleL3CyclePredict(&s,100u,200000u)==0.0);
}

static void test_l3_residual_autocorrelation_correction(void)
{
    double base=1000.0;
    /* Positive residual autocorrelation predicts persistence. */
    assert(WdnpGameBubbleL3ResidualCorrection(
        base,200.0,40000.0,40000.0,64u,100u,2000u)>base);
    /* Negative autocorrelation predicts a reversal. */
    assert(WdnpGameBubbleL3ResidualCorrection(
        base,200.0,-40000.0,40000.0,64u,100u,2000u)<base);
    /* Sparse evidence must not move the forecast. */
    assert(WdnpGameBubbleL3ResidualCorrection(
        base,200.0,40000.0,40000.0,11u,100u,2000u)==base);
    /* The correction is bounded to 10% and then interval-clamped. */
    assert(WdnpGameBubbleL3ResidualCorrection(
        base,5000.0,40000.0,40000.0,100u,100u,2000u)==1100.0);
    assert(WdnpGameBubbleL3ResidualCorrection(
        105.0,-5000.0,40000.0,40000.0,100u,100u,2000u)==100.0);
}

int main(void)
{
    test_disagreement_guard_respects_configuration();
    test_idle_gap_discards_pending_without_scoring();
    test_incumbent_safety_gate();
    test_incumbent_fallback_latch_recovers_from_shadow_scoring();
    test_incumbent_fallback_stays_when_blend_remains_worse();
    test_logic3_starts_on_incumbent_until_blend_proves_better();
    test_latch_requires_net_shadow_wins();
    test_incumbent_is_not_double_counted_as_an_expert();
    test_best_expert_promotion_uses_paired_magnitude_evidence();
    test_noisy_best_expert_override_requires_clear_gap();
    test_zero_mae_expert_participates_in_blend();
    test_l3_latch_uses_cumulative_absolute_error();
    test_latch_requires_net_positive_regime_evidence();
    test_online_loss_changes_expert_weight();
    test_untrained_expert_is_scored_but_cannot_dominate();
    test_normalized_expert_weight_cap();
    test_context_switches_expert_preference();
    test_regime_specific_learning_overrides_global_warm_start();
    test_sparse_regime_loss_is_shrunk_toward_global_prior();
    test_asymmetric_deadline_quantile_calibration();
    test_stationary_gaussian_quantile_offset_stays_near_zero();
    test_quantile_offset_application_is_bounded();
    test_pending_forecasts_are_discarded_when_logic3_is_inactive();
    test_regime_detection();
    test_regime_hysteresis();
    test_forecasts_are_scored_in_their_issue_regime();
    test_regime_loss_ewma();
    test_prequential_early_late_miss_rates();
    test_invalid_candidates_and_bounds();
    test_l2_variable_expert_blend_is_uncapped_and_accepts_one_expert();
    test_l2_evidence_minimum_three_vs_one_ablation();
    test_l2_best_expert_override_uses_clear_pair_gap_without_incumbent();
    test_l3_recurrent_idle_gap_forecast();
    test_l3_modular_cadence_predictor();
    test_regime_only_experts_can_learn_without_global_warmup();
    test_l3_residual_autocorrelation_correction();
    puts("GameBubble Logic 3 online-expert tests: PASS");
    return 0;
}
