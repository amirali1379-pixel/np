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
#define WDNP_GBM_DRIFT_SCORE_WINDOW 16u
#define WDNP_GBM_DRIFT_SHADOW_PACKETS 256u
#define WDNP_GBM_DRIFT_FLAG_ACTIVATED 0x01u
#define WDNP_GBM_DRIFT_FLAG_SHADOWED 0x02u

typedef struct _WDNP_GB_MEMORY WDNP_GB_MEMORY;

/* Per-flow state is owned by GameBubble and is reset with that flow slot.
 * It contains no predictor-model fields and is never shared across flows. */
typedef struct _WDNP_GB_MEMORY_FLOW {
    uint64_t LastTimestampUs;
    uint64_t PredictedIntervalUs;
    uint64_t PredictedDeadlineUs;
    uint64_t IncumbentDeadlineUs;
    uint64_t PendingBaseIntervalUs;
    uint64_t DriftMemoryErrorSumUs;
    uint64_t DriftBaseErrorSumUs;
    uint32_t CurrentNode;
    uint32_t PacketIndex;
    uint32_t ConsecutiveMisses;
    uint32_t LastP10Us;
    uint32_t LastP90Us;
    uint32_t DatabaseGeneration;
    uint32_t PredictionSampleCount;
    uint32_t DriftSamples;
    uint32_t DriftShadowPacketsRemaining;
    uint32_t DriftGuardActivations;
    uint32_t DriftGuardShadowedPackets;
    uint8_t CooldownPackets;
    uint8_t MemoryOverrideActive;
    uint8_t LastDirection;
    uint8_t LastProtocol;
    uint8_t DriftGuardActive;
} WDNP_GB_MEMORY_FLOW;

static __inline uint64_t WdnpGbMemoryAbsError(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

static __inline uint64_t WdnpGbMemorySaturatingAdd(uint64_t a, uint64_t b)
{
    uint64_t maximum = ~(uint64_t)0;
    return maximum - a < b ? maximum : a + b;
}

/* Called exactly once per packet. Returns ACTIVATED and/or SHADOWED flags. */
static __inline uint32_t WdnpGbMemoryDriftObserveStep(
    WDNP_GB_MEMORY_FLOW *flow, uint64_t actual_interval_us,
    int score_valid, int enabled)
{
    uint32_t flags = 0u;
    if (!flow) return 0u;
    if (!enabled) {
        flow->PendingBaseIntervalUs = 0u;
        flow->DriftMemoryErrorSumUs = 0u;
        flow->DriftBaseErrorSumUs = 0u;
        flow->DriftSamples = 0u;
        flow->DriftShadowPacketsRemaining = 0u;
        flow->DriftGuardActive = 0u;
        return 0u;
    }
    if (flow->DriftShadowPacketsRemaining != 0u) {
        --flow->DriftShadowPacketsRemaining;
        if (flow->DriftShadowPacketsRemaining == 0u)
            flow->DriftGuardActive = 0u;
    }
    if (score_valid && actual_interval_us != 0u &&
        flow->PredictedIntervalUs != 0u &&
        flow->PendingBaseIntervalUs != 0u) {
        flow->DriftMemoryErrorSumUs = WdnpGbMemorySaturatingAdd(
            flow->DriftMemoryErrorSumUs,
            WdnpGbMemoryAbsError(actual_interval_us, flow->PredictedIntervalUs));
        flow->DriftBaseErrorSumUs = WdnpGbMemorySaturatingAdd(
            flow->DriftBaseErrorSumUs,
            WdnpGbMemoryAbsError(actual_interval_us, flow->PendingBaseIntervalUs));
        if (flow->DriftSamples < WDNP_GBM_DRIFT_SCORE_WINDOW)
            ++flow->DriftSamples;
        if (flow->DriftSamples >= WDNP_GBM_DRIFT_SCORE_WINDOW) {
            if (flow->DriftMemoryErrorSumUs > flow->DriftBaseErrorSumUs) {
                flow->DriftGuardActive = 1u;
                flow->DriftShadowPacketsRemaining = WDNP_GBM_DRIFT_SHADOW_PACKETS;
                ++flow->DriftGuardActivations;
                flags |= WDNP_GBM_DRIFT_FLAG_ACTIVATED;
            }
            flow->DriftMemoryErrorSumUs = 0u;
            flow->DriftBaseErrorSumUs = 0u;
            flow->DriftSamples = 0u;
        }
    }
    if (flow->DriftGuardActive) {
        ++flow->DriftGuardShadowedPackets;
        flags |= WDNP_GBM_DRIFT_FLAG_SHADOWED;
    }
    return flags;
}

/* Soft deadline blend: zero base is reserved for the existing ColdArm path. */
static __inline uint64_t WdnpGbMemoryBlendDeadline(
    uint64_t incumbent_deadline_us, uint64_t memory_deadline_us,
    uint32_t sample_count)
{
    double weight, blended;
    if (incumbent_deadline_us == 0u || memory_deadline_us == 0u ||
        sample_count <= 8u)
        return incumbent_deadline_us;
    weight = sample_count >= 32u ? 1.0 :
        ((double)(sample_count - 8u) / 24.0);
    blended = (double)incumbent_deadline_us +
        (((double)memory_deadline_us - (double)incumbent_deadline_us) * weight);
    if (blended <= 0.0) return 0u;
    if (blended >= (double)(~(uint64_t)0)) return ~(uint64_t)0;
    return (uint64_t)(blended + 0.5);
}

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
void WdnpGbMemoryObserveEx(WDNP_GB_MEMORY *memory,
                         WDNP_GB_MEMORY_FLOW *flow,
                         uint8_t direction, uint8_t protocol,
                         uint32_t packet_size, uint64_t timestamp_us,
                         uint32_t logic, uint64_t base_interval_us,
                         int drift_guard_enabled, int drift_score_valid);
uint64_t WdnpGbMemoryApplyDeadline(WDNP_GB_MEMORY *memory,
                                  WDNP_GB_MEMORY_FLOW *flow,
                                  uint8_t direction, uint32_t logic,
                                  uint32_t mode, int predictive_enabled,
                                  int direction_enabled,
                                  int prediction_allowed,
                                  int cold_arm, uint32_t cold_packets,
                                  uint64_t now_us, uint64_t incumbent_deadline_us);
uint64_t WdnpGbMemoryApplyDeadlineEx(WDNP_GB_MEMORY *memory,
                                  WDNP_GB_MEMORY_FLOW *flow,
                                  uint8_t direction, uint32_t logic,
                                  uint32_t mode, int predictive_enabled,
                                  int direction_enabled,
                                  int prediction_allowed,
                                  int cold_arm, uint32_t cold_packets,
                                  uint32_t blend_mode, int drift_guard_enabled,
                                  uint64_t now_us, uint64_t incumbent_deadline_us);
uint32_t WdnpGbMemoryGeneration(const WDNP_GB_MEMORY *memory);
char *WdnpGbMemoryStatsJson(const WDNP_GB_MEMORY *memory);

#ifdef __cplusplus
}
#endif
#endif
