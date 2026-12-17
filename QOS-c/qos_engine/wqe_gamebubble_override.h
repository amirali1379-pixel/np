#ifndef WQE_GAMEBUBBLE_OVERRIDE_H
#define WQE_GAMEBUBBLE_OVERRIDE_H

/* NP identity passes the classifier veto; with NP off, the legacy veto is
 * preserved and the unchanged endpoint/warmup heuristics decide the flow. */
static inline int WqeGameBubblePassesClassifierVeto(int np_game_override,
                                                     int classifier_veto)
{
    return np_game_override || !classifier_veto;
}

#endif
