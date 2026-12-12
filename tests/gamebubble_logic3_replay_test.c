#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../include/np/windivert_np_gamebubble_math.h"

#define N 512u
#define WARMUP 32u

typedef struct {
    const char *name;
    double mae1, mae3;
    double early1, early3, late1, late3;
    double eligible1, eligible3;
} METRICS;

static double absd(double x) { return x < 0.0 ? -x : x; }

static double interval_at(const char *trace, uint32_t i)
{
    const double base=15625.0;
    uint32_t p=i%128u;
    if(strcmp(trace,"stable-jitter")==0)
        return base + (double)((int)((i*37u)%301u)-150);
    if(strcmp(trace,"burst-entry-exit")==0) {
        if(p>=32u && p<64u) return 8500.0+(double)((i*53u)%700u);
        if(p>=64u && p<96u) return 19000.0+(double)((i*29u)%900u);
        return base+(double)((int)((i*31u)%401u)-200);
    }
    if(strcmp(trace,"idle-to-burst")==0) {
        if(p<24u) return 15625.0;
        if(p<40u) return 120000.0;
        return 9000.0+(double)((i*17u)%500u);
    }
    /* Deterministic noisy trace with bounded, alternating perturbations. */
    return base+(double)((int)((i*7919u)%5001u)-2500);
}

static METRICS replay(const char *name)
{
    double fast=15625.0, holt=15625.0;
    double errors[7]={500,500,0,0,0,0,500};
    uint32_t samples[7]={8,8,0,0,0,0,8};
    double regime_errors[4][7]={{0}};
    uint32_t regime_samples[4][7]={{0}};
    double final_loss=0.0, incumbent_loss=0.0;
    uint32_t final_n=0u, incumbent_n=0u;
    double sum1=0.0,sum3=0.0,early1=0.0,early3=0.0,late1=0.0,late3=0.0;
    uint32_t eligible1=0u,eligible3=0u,count=0u,i;
    METRICS out;
    memset(&out,0,sizeof(out));
    out.name=name;
    for(i=0u;i<N;i++) {
        double actual=interval_at(name,i);
        double candidates[7],next[7],incumbent,l3,err1,err3;
        double alpha=0.20;
        uint32_t j;
        holt=0.75*holt+0.25*fast;
        fast=0.70*fast+0.30*(i?interval_at(name,i-1u):actual);
        candidates[0]=holt; candidates[1]=fast;
        for(j=2u;j<6u;j++) candidates[j]=0.0;
        incumbent=0.5*(holt+fast);
        candidates[6]=incumbent;
        l3=WdnpGameBubbleL3Blend(candidates,errors,samples,
            &regime_errors[0][0],&regime_samples[0][0],0u,
            100u,200000u,next,incumbent);
        if(WdnpGameBubbleL3ShouldUseIncumbent(final_loss,incumbent_loss,
            final_n,incumbent_n)) l3=incumbent;
        err1=absd(actual-incumbent); err3=absd(actual-l3);
        if(i>=WARMUP) {
            sum1+=err1; sum3+=err3; count++;
            if(actual>incumbent) early1++; else if(actual<incumbent) late1++;
            if(actual>l3) early3++; else if(actual<l3) late3++;
            if(err1<=2000.0) eligible1++;
            if(err3<=2000.0) eligible3++;
        }
        WdnpGameBubbleL3ScoreRegimeLoss(holt,actual,alpha,&errors[0],&samples[0]);
        WdnpGameBubbleL3ScoreRegimeLoss(fast,actual,alpha,&errors[1],&samples[1]);
        WdnpGameBubbleL3ScoreRegimeLoss(incumbent,actual,alpha,&errors[6],&samples[6]);
        WdnpGameBubbleL3ScoreRegimeLoss(l3,actual,alpha,&final_loss,&final_n);
        WdnpGameBubbleL3ScoreRegimeLoss(incumbent,actual,alpha,&incumbent_loss,&incumbent_n);
    }
    out.mae1=sum1/(double)count; out.mae3=sum3/(double)count;
    out.early1=100.0*early1/(double)count; out.early3=100.0*early3/(double)count;
    out.late1=100.0*late1/(double)count; out.late3=100.0*late3/(double)count;
    out.eligible1=100.0*(double)eligible1/(double)count;
    out.eligible3=100.0*(double)eligible3/(double)count;
    return out;
}

int main(void)
{
    const char *names[]={"stable-jitter","burst-entry-exit","idle-to-burst","noisy"};
    uint32_t i;
    puts("trace             L1_MAE    L3_MAE    L1_early% L3_early% L1_late% L3_late% L1_eligible% L3_eligible%");
    for(i=0u;i<4u;i++) {
        METRICS m=replay(names[i]);
        printf("%-17s %8.2f %8.2f %9.2f %9.2f %8.2f %8.2f %12.2f %12.2f\n",
            m.name,m.mae1,m.mae3,m.early1,m.early3,m.late1,m.late3,m.eligible1,m.eligible3);
        assert(m.mae3<=1.02*m.mae1);
        assert(m.eligible3>=m.eligible1);
    }
    puts("Logic 1 vs Logic 3 deterministic synthetic replay: PASS");
    return 0;
}
