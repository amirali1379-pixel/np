#ifndef WDNP_GAMEBUBBLE_MEMORY_H
#define WDNP_GAMEBUBBLE_MEMORY_H

#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_GBM_GAP_BUCKETS 24u
#define WDNP_GBM_SIZE_BUCKETS 16u
#define WDNP_GBM_MAX_DEPTH 8u
#define WDNP_GBM_MAX_NODES_PER_DIRECTION 4096u

typedef struct _WDNP_GB_MEMORY WDNP_GB_MEMORY;

/* Per-flow state is owned by GameBubble and is reset with that flow slot.
 * It contains no predictor-model fields and is never shared across flows. */
typedef struct _WDNP_GB_MEMORY_FLOW {
    UINT64 LastTimestampUs;
    UINT64 PredictedIntervalUs;
    UINT64 PredictedDeadlineUs;
    UINT64 IncumbentDeadlineUs;
    UINT32 CurrentNode;
    UINT32 PacketIndex;
    UINT32 ConsecutiveMisses;
    UINT32 LastP10Us;
    UINT32 LastP90Us;
    UINT8 DisabledUntilBurstEnd;
    UINT8 MemoryOverrideActive;
    UINT8 LastDirection;
    UINT8 LastProtocol;
    UINT8 Reserved;
} WDNP_GB_MEMORY_FLOW;

WDNP_GB_MEMORY *WdnpGbMemoryStart(const WDNP_CFG_GAME_BUBBLE *cfg);
VOID WdnpGbMemoryStop(WDNP_GB_MEMORY *memory);
VOID WdnpGbMemoryObserve(WDNP_GB_MEMORY *memory,
                         WDNP_GB_MEMORY_FLOW *flow,
                         UINT8 direction, UINT8 protocol,
                         UINT32 packet_size, UINT64 timestamp_us,
                         UINT32 logic);
UINT64 WdnpGbMemoryApplyDeadline(WDNP_GB_MEMORY *memory,
                                  WDNP_GB_MEMORY_FLOW *flow,
                                  UINT8 direction, UINT32 logic,
                                  UINT32 mode, BOOL predictive_enabled,
                                  BOOL direction_enabled,
                                  BOOL prediction_allowed,
                                  BOOL cold_arm, UINT32 cold_packets,
                                  UINT64 now_us, UINT64 incumbent_deadline_us);
char *WdnpGbMemoryStatsJson(const WDNP_GB_MEMORY *memory);

#ifdef __cplusplus
}
#endif
#endif
