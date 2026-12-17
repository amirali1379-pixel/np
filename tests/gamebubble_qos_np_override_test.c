#include <assert.h>
#include "../QOS-c/qos_engine/wqe_gamebubble_override.h"

int main(void)
{
    /* With NP/GameBubble off, legacy QoS game/non-game decisions are exact. */
    assert(!WqeGameBubbleOverrideDecision(0, 0, 0));
    assert(WqeGameBubbleOverrideDecision(0, 0, 1));
    assert(!WqeGameBubbleOverrideDecision(0, 1, 1));
    assert(!WqeGameBubbleOverrideDecision(0, 1, 0));

    /* Explicit NP/GameBubble identity is ORed into the same safety path and
     * cannot be vetoed by a high-confidence non-game classifier result. */
    assert(WqeGameBubbleOverrideDecision(1, 1, 0));
    assert(WqeGameBubbleOverrideDecision(1, 0, 0));
    assert(WqeGameBubbleOverrideDecision(1, 1, 1));
    return 0;
}
