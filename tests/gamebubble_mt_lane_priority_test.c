#include "../include/np/windivert_np_gamebubble_lane.h"

static int expect(unsigned int lane, int observed, unsigned int expected)
{
    return WdnpGameBubblePromoteMtLane(lane, observed) == expected;
}

int main(void)
{
    /* Learned GameBubble flows must leave interactive/bulk/background lanes. */
    if (!expect(5u, 1, 2u)) return 1;
    if (!expect(6u, 1, 2u)) return 2;
    if (!expect(7u, 1, 2u)) return 3;

    /* Existing gaming and higher-priority control/media classes are stable. */
    if (!expect(1u, 1, 1u)) return 4;
    if (!expect(2u, 1, 2u)) return 5;
    if (!expect(3u, 1, 3u)) return 6;
    if (!expect(4u, 1, 4u)) return 7;

    /* Without an actual GameBubble observation, legacy classification wins. */
    if (!expect(5u, 0, 5u)) return 8;
    if (!expect(6u, 0, 6u)) return 9;
    if (!expect(7u, 0, 7u)) return 10;

    /* Invalid/unassigned IDs are never silently rewritten. */
    if (!expect(0u, 1, 0u)) return 11;
    if (!expect(8u, 1, 8u)) return 12;

    return 0;
}
