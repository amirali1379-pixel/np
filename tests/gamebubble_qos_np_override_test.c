#include <assert.h>
#include "../QOS-c/qos_engine/wqe_gamebubble_override.h"

int main(void)
{
    /* NP/GameBubble disabled: the legacy non-game veto remains unchanged. */
    assert(!WqeGameBubblePassesClassifierVeto(0, 1));
    /* No veto means the original endpoint/warmup heuristics still run; this
     * bridge does not turn an otherwise-unknown flow into a game. */
    assert(WqeGameBubblePassesClassifierVeto(0, 0));
    /* A positive NP identity wins the high-confidence non-game veto. */
    assert(WqeGameBubblePassesClassifierVeto(1, 1));
    assert(WqeGameBubblePassesClassifierVeto(1, 0));
    return 0;
}
