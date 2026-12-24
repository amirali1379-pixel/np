#ifndef WDNP_GAMEBUBBLE_MEMORY_H
#define WDNP_GAMEBUBBLE_MEMORY_H

#include <stdint.h>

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
    uint64_t LastTimestampUs;
    uint64_t PredictedIntervalUs;
    uint64_t PredictedDeadlineUs;
    uint64_t IncumbentDeadlineUs;
    uint32_t CurrentNode;
    uint32_t PacketIndex;
    uint32_t ConsecutiveMisses;
    uint32_t LastP10Us;
    uint32_t LastP90Us;
    uint32_t DatabaseGeneration;
    uint8_t DisabledUntilBurstEnd;
    uint8_t MemoryOverrideActive;
    uint8_t LastDirection;
    uint8_t LastProtocol;
    uint8_t Reserved;
} WDNP_GB_MEMORY_FLOW;

WDNP_GB_MEMORY *WdnpGbMemoryStart(const char *database_path,
    uint32_t inbound_mode, uint32_t outbound_mode, uint32_t gap_split_us,
    uint32_t min_bursts, uint32_t min_sessions, uint32_t max_cv_permille);
void WdnpGbMemoryStop(WDNP_GB_MEMORY *memory);
void WdnpGbMemoryObserve(WDNP_GB_MEMORY *memory,
                         WDNP_GB_MEMORY_FLOW *flow,
                         uint8_t direction, uint8_t protocol,
                         uint32_t packet_size, uint64_t timestamp_us,
                         uint32_t logic);
uint64_t WdnpGbMemoryApplyDeadline(WDNP_GB_MEMORY *memory,
                                  WDNP_GB_MEMORY_FLOW *flow,
                                  uint8_t direction, uint32_t logic,
                                  uint32_t mode, int predictive_enabled,
                                  int direction_enabled,
                                  int prediction_allowed,
                                  int cold_arm, uint32_t cold_packets,
                                  uint64_t now_us, uint64_t incumbent_deadline_us);
uint32_t WdnpGbMemoryGeneration(const WDNP_GB_MEMORY *memory);
char *WdnpGbMemoryStatsJson(const WDNP_GB_MEMORY *memory);

#ifdef __cplusplus
}
#endif
#endif
