#include <stdio.h>
#include <stdint.h>
#include "../np-c/windivert_np_cake.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\\n", __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
    WDNP_CAKE_COBALT cb;
    BOOL mark = FALSE;
    BOOL drop;

    WdnpCobaltInit(&cb, 5u, 10u);
    drop = WdnpCobaltShouldDrop(&cb, 100u, 6u, TRUE, FALSE, &mark);
    CHECK(!drop && !mark && cb.FirstAboveMs == 100u);
    drop = WdnpCobaltShouldDrop(&cb, 110u, 6u, TRUE, FALSE, &mark);
    CHECK(drop && !mark && cb.Dropping && cb.DropCount == 1u);

    WdnpCobaltInit(&cb, 5u, 10u);
    (void)WdnpCobaltShouldDrop(&cb, 100u, 6u, TRUE, FALSE, &mark);
    mark = FALSE;
    drop = WdnpCobaltShouldDrop(&cb, 110u, 6u, TRUE, TRUE, &mark);
    CHECK(!drop && mark && cb.TotalMarks == 1u);

    WdnpCobaltInit(&cb, 5u, 10u);
    WdnpCobaltBlueUpdate(&cb, 100u, FALSE);
    WdnpCobaltBlueUpdate(&cb, 100u + WDNP_CAKE_BLUE_TIMER_MS, FALSE);
    CHECK(cb.BlueProb == 0u);
    WdnpCobaltBlueUpdate(&cb, 200u + WDNP_CAKE_BLUE_TIMER_MS, TRUE);
    CHECK(cb.BlueProb == WDNP_CAKE_BLUE_INCREMENT);

    WdnpCobaltInit(&cb, 5u, 10u);
    cb.Dropping = TRUE;
    cb.DropCount = 1u;
    cb.FirstAboveMs = 1u;
    cb.NextDropMs = 0u;
    (void)WdnpCobaltShouldDrop(&cb, UINT64_MAX - 1u, 6u, TRUE, FALSE, &mark);
    CHECK(cb.NextDropMs == UINT64_MAX);
    WdnpCobaltOnDequeue(&cb, UINT64_MAX - 1u, 6u, TRUE);
    CHECK(cb.NextDropMs == UINT64_MAX);

    puts("PASS: COBALT CoDel/ECN/BLUE state and saturated deadline tests");
    return 0;
}
