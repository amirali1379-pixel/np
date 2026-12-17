#ifndef WQE_GAMEBUBBLE_OVERRIDE_H
#define WQE_GAMEBUBBLE_OVERRIDE_H

/* NP/GameBubble is an additive OR, not a replacement classifier. A positive
 * NP identity must win even when the legacy QoS classifier vetoes the flow. */
static inline int WqeGameBubbleOverrideDecision(int np_game_override,
                                                 int classifier_veto,
                                                 int legacy_game_result)
{
    return np_game_override || (!classifier_veto && legacy_game_result);
}

#endif
