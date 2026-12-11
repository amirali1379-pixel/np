#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../include/np/windivert_np_gamebubble_math.h"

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
        WdnpGameBubbleL3UpdateQuantileOffset(1000.0,800.0,0.0,200.0,0.25,
            &late_offset,&late_samples);
        WdnpGameBubbleL3UpdateQuantileOffset(1000.0,1200.0,200.0,0.0,0.25,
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

static void test_prequential_residual_learning(void)
{
    double absolute_error=0.0, signed_error=0.0, early=0.0, late=0.0;
    uint32_t samples=0;
    WdnpGameBubbleL3ScoreResidual(1000.0,1200.0,0.25,
        &absolute_error,&signed_error,&early,&late,&samples);
    assert(samples==1u && absolute_error==200.0);
    assert(signed_error==200.0 && early==200.0 && late==0.0);
    WdnpGameBubbleL3ScoreResidual(1000.0,800.0,0.25,
        &absolute_error,&signed_error,&early,&late,&samples);
    assert(samples==2u);
    assert(absolute_error==200.0);
    assert(signed_error==100.0);
    assert(early==150.0 && late==50.0);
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

int main(void)
{
    test_online_loss_changes_expert_weight();
    test_normalized_expert_weight_cap();
    test_context_switches_expert_preference();
    test_regime_specific_learning_overrides_global_warm_start();
    test_asymmetric_deadline_quantile_calibration();
    test_quantile_offset_application_is_bounded();
    test_pending_forecasts_are_discarded_when_logic3_is_inactive();
    test_regime_detection();
    test_regime_hysteresis();
    test_forecasts_are_scored_in_their_issue_regime();
    test_regime_loss_ewma();
    test_prequential_residual_learning();
    test_invalid_candidates_and_bounds();
    puts("GameBubble Logic 3 online-expert tests: PASS");
    return 0;
}
