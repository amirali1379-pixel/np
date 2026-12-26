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

/* Kept outside WDNP_GB_FLOW so T6 all-field Golden remains layout-stable. */
typedef struct _WDNP_GB_MEMORY_DRIFT_STATE {
    uint64_t DriftMemoryErrorSumUs;
    uint64_t DriftBaseErrorSumUs;
    uint64_t ShadowBlendedDeadlineUs;
    uint32_t DriftSamples;
    uint32_t DriftShadowPacketsRemaining;
    uint8_t DriftGuardActive;
    uint8_t LastLogic;
    uint8_t Reserved[2];
} WDNP_GB_MEMORY_DRIFT_STATE;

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
    WDNP_GB_MEMORY_DRIFT_STATE *state, uint64_t memory_interval_us,
    uint64_t actual_interval_us, uint64_t base_interval_us,
    int score_valid, int enabled)
{
    uint32_t flags = 0u;
    if (!state) return 0u;
    if (!enabled) {
        state->DriftMemoryErrorSumUs = 0u;
        state->DriftBaseErrorSumUs = 0u;
        state->DriftSamples = 0u;
        state->DriftShadowPacketsRemaining = 0u;
        state->DriftGuardActive = 0u;
        state->ShadowBlendedDeadlineUs = 0u;
        return 0u;
    }
    if (state->DriftShadowPacketsRemaining != 0u) {
        --state->DriftShadowPacketsRemaining;
        if (state->DriftShadowPacketsRemaining == 0u)
            state->DriftGuardActive = 0u;
    }
    if (score_valid && actual_interval_us != 0u &&
        memory_interval_us != 0u && base_interval_us != 0u) {
        state->DriftMemoryErrorSumUs = WdnpGbMemorySaturatingAdd(
            state->DriftMemoryErrorSumUs,
            WdnpGbMemoryAbsError(actual_interval_us, memory_interval_us));
        state->DriftBaseErrorSumUs = WdnpGbMemorySaturatingAdd(
            state->DriftBaseErrorSumUs,
            WdnpGbMemoryAbsError(actual_interval_us, base_interval_us));
        if (state->DriftSamples < WDNP_GBM_DRIFT_SCORE_WINDOW)
            ++state->DriftSamples;
        if (state->DriftSamples >= WDNP_GBM_DRIFT_SCORE_WINDOW) {
            if (state->DriftMemoryErrorSumUs > state->DriftBaseErrorSumUs) {
                state->DriftGuardActive = 1u;
                state->DriftShadowPacketsRemaining = WDNP_GBM_DRIFT_SHADOW_PACKETS;
                flags |= WDNP_GBM_DRIFT_FLAG_ACTIVATED;
            }
            state->DriftMemoryErrorSumUs = 0u;
            state->DriftBaseErrorSumUs = 0u;
            state->DriftSamples = 0u;
        }
    }
    if (state->DriftGuardActive)
        flags |= WDNP_GBM_DRIFT_FLAG_SHADOWED;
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
int WdnpGbMemoryTrainFromTraceDirectoryEx2(WDNP_GB_MEMORY *memory,
    const wchar_t *trace_directory, uint32_t timeout_ms, void *stop_event,
    const wchar_t *active_trace_path);
void WdnpGbMemoryGetDiagnostic(char *path_utf8, uint32_t path_chars,
    char *result, uint32_t result_chars, char *stage, uint32_t stage_chars,
    uint32_t *error, uint32_t *node_count, uint32_t *eligible_nodes);
void WdnpGbMemoryObserve(WDNP_GB_MEMORY *memory,
                         WDNP_GB_MEMORY_FLOW *flow,
                         uint8_t direction, uint8_t protocol,
                         uint32_t packet_size, uint64_t timestamp_us,
                         uint32_t logic);
int WdnpGbMemoryIsDriftShadow(WDNP_GB_MEMORY *memory,
                                  WDNP_GB_MEMORY_FLOW *flow, int enabled);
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
