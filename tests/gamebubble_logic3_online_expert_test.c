#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../include/np/windivert_np_gamebubble_math.h"

static void test_online_loss_changes_expert_weight(void)
{
    double c[7]={1000,2000,0,0,0,0,1500};
    double e[7]={10,1000,0,0,0,0,1000};
    double b[7]={0}, early[7]={0}, late[7]={0}, next[7];
    uint32_t n[7]={20,20,0,0,0,0,20};
    double p=WdnpGameBubbleL3Blend(c,e,b,early,late,n,0,100,3000,next,1500);
    assert(p>1000.0 && p<1500.0);
    assert(next[0]==1000.0 && next[1]==2000.0 && next[6]==1500.0);
}

static void test_context_switches_expert_preference(void)
{
    double c[7]={0,2000,1000,0,0,0,0};
    double e[7]={0,100,100,0,0,0,0};
    double b[7]={0}, early[7]={0}, late[7]={0}, next[7];
    uint32_t n[7]={0,20,20,0,0,0,0};
    double stable=WdnpGameBubbleL3Blend(c,e,b,early,late,n,0,100,3000,next,1500);
    double burst=WdnpGameBubbleL3Blend(c,e,b,early,late,n,1,100,3000,next,1500);
    assert(stable<1500.0); /* Long-timescale expert is favored in cadence. */
    assert(burst>1500.0);  /* Fast expert is favored in burst regime. */
}

static void test_asymmetric_deadline_calibration(void)
{
    double c[7]={1000,1000,0,0,0,0,0};
    double e[7]={100,100,0,0,0,0,0};
    double b[7]={0}, early[7]={0}, late[7]={0}, next[7];
    uint32_t n[7]={10,10,0,0,0,0,0};
    double neutral, late_heavy, early_heavy;
    neutral=WdnpGameBubbleL3Blend(c,e,b,early,late,n,0,100,3000,next,1000);
    late[0]=late[1]=200.0;
    late_heavy=WdnpGameBubbleL3Blend(c,e,b,early,late,n,0,100,3000,next,1000);
    late[0]=late[1]=0.0;
    early[0]=early[1]=200.0;
    early_heavy=WdnpGameBubbleL3Blend(c,e,b,early,late,n,0,100,3000,next,1000);
    assert(late_heavy<neutral);
    assert(early_heavy>neutral);
}

static void test_invalid_candidates_and_bounds(void)
{
    double c[7]={5000,0,0,0,0,0,0};
    double e[7]={1,0,0,0,0,0,0};
    double b[7]={0}, early[7]={0}, late[7]={0}, next[7];
    uint32_t n[7]={5,0,0,0,0,0,0};
    double p=WdnpGameBubbleL3Blend(c,e,b,early,late,n,0,100,2000,next,1800);
    assert(p==1800.0);
    assert(next[0]==0.0);
}

int main(void)
{
    test_online_loss_changes_expert_weight();
    test_context_switches_expert_preference();
    test_asymmetric_deadline_calibration();
    test_invalid_candidates_and_bounds();
    puts("GameBubble Logic 3 online-expert tests: PASS");
    return 0;
}
