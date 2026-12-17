#ifndef WDNP_GAMEBUBBLE_MT_LANE_H
#define WDNP_GAMEBUBBLE_MT_LANE_H

/*
 * Promote only traffic classes that would otherwise enter the interactive,
 * bulk, or background lanes. Control, DNS, VoIP, streaming, and already
 * gaming-classified packets keep their established lane.
 *
 * The caller must pass TRUE only when the pre-lane GameBubble capture
 * observer actually accepted and updated this packet's known game flow.
 */
static inline unsigned int WdnpGameBubblePromoteMtLane(
    unsigned int lane_id, int gamebubble_observed)
{
    if (gamebubble_observed && lane_id >= 5u && lane_id <= 7u)
        return 2u;
    return lane_id;
}

#endif
