#include <assert.h>
#include "../QOS-c/qos_engine/wqe_gamebubble_override.h"

int main(void)
{
    /* NP/GameBubble disabled: a legacy non-game veto remains a veto. */
    assert(!WqeGameBubblePassesClassifierVeto(0, 1));
    /* Legacy flows without a classifier veto continue through the untouched
     * QoS endpoint/warmup heuristics; this helper does not force them to game. */
    assert(WqeGameBubblePassesClassifierVeto(0, 0));
    /* Positive NP identity is ORed and cannot be rejected by the classifier. */
    assert(WqeGameBubblePassesClassifierVeto(1, 1));
    assert(WqeGameBubblePassesClassifierVeto(1, 0));
    return 0;
}
