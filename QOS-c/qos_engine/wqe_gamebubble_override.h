#ifndef WQE_GAMEBUBBLE_OVERRIDE_H
#define WQE_GAMEBUBBLE_OVERRIDE_H

/* The NP identity is ORed into the existing classifier veto. A non-NP flow
 * still follows the exact legacy classifier and heuristic path. */
static inline int WqeGameBubblePassesClassifierVeto(int np_game_override,
                                                     int classifier_veto)
{
    return np_game_override || !classifier_veto;
}

#endif
