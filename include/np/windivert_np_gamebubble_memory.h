#ifndef WDNP_GAMEBUBBLE_MEMORY_H
#define WDNP_GAMEBUBBLE_MEMORY_H

#include <stdint.h>
#include <wchar.h>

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
    uint8_t CooldownPackets;
    uint8_t MemoryOverrideActive;
    uint8_t LastDirection;
    uint8_t LastProtocol;
    uint8_t Reserved;
} WDNP_GB_MEMORY_FLOW;

WDNP_GB_MEMORY *WdnpGbMemoryStart(const char *database_path,
    uint32_t inbound_mode, uint32_t outbound_mode, uint32_t gap_split_us,
    uint32_t min_bursts, uint32_t min_sessions, uint32_t max_cv_permille,
    uint32_t decay_permille);
void WdnpGbMemoryStop(WDNP_GB_MEMORY *memory);
/* Rebuild from archived and completed GBTR sessions on the 10-minute worker. */
int WdnpGbMemoryTrainFromTraceDirectory(WDNP_GB_MEMORY *memory,
                                         const wchar_t *trace_directory);
int WdnpGbMemoryTrainFromTraceDirectoryEx(WDNP_GB_MEMORY *memory,
    const wchar_t *trace_directory, uint32_t timeout_ms, void *stop_event);
void WdnpGbMemoryGetDiagnostic(char *path_utf8, uint32_t path_chars,
    char *result, uint32_t result_chars, char *stage, uint32_t stage_chars,
    uint32_t *error, uint32_t *node_count, uint32_t *eligible_nodes);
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
