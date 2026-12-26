#ifndef UNICODE
#define UNICODE
#endif
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <math.h>
#include <float.h>

#include "windivert_np_gamebubble.h"
#include "windivert_np_gamebubble_trace.h"
#include "windivert_np_gamebubble_math.h"
#include "windivert_np_core.h"
#include "config/windivert_control_center.h"

#pragma comment(lib, "winmm.lib")

extern VOID   WdnpZero(PVOID p, SIZE_T n);
extern UINT64 WdnpNowMs(VOID);
extern UINT64 WdnpNowUs(VOID);
extern UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *a);
extern BOOL   WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b);
extern UINT32 WdnpBe32(const UINT8 *p);

/* Logic 2 has its own isolated schedule builder in the included implementation. */
static VOID npgb_update_flow_schedule_l2_locked(
    WDNP_GAMEBUBBLE *gb, WDNP_GB_FLOW *f, BOOL outbound,
    UINT32 model_logic, const WDNP_CFG_GAME_BUBBLE *config_override);

/* Used by the early compensation-cache updater before its definition below. */
static VOID npgb_tail_error_record_locked(WDNP_GAMEBUBBLE *gb,
                                               BOOL outbound, UINT64 error_us)
{
    UINT32 *ring, *count, *next;
    UINT32 values[32], n, i, j, value, rank, window, percentile;
    volatile LONG64 *published;
    if (!gb || !gb->Cfg) return;
    window = gb->Cfg->GameBubble.TailErrorLeadWindowSamples;
    if (window < 1u) window = 1u;
    if (window > 32u) window = 32u;
    percentile = gb->Cfg->GameBubble.TailErrorLeadPercentilePermille;
    if (percentile > 1000u) percentile = 1000u;
    if (outbound) {
        ring = gb->TxTailErrorUs; count = &gb->TxTailErrorCount;
        next = &gb->TxTailErrorNext; published = &gb->TxTailErrorP90Us;
    } else {
        ring = gb->RxTailErrorUs; count = &gb->RxTailErrorCount;
        next = &gb->RxTailErrorNext; published = &gb->RxTailErrorP90Us;
    }
    if (*count > window) *count = window;
    if (*next >= window) *next = 0;
    value = error_us > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (UINT32)error_us;
    ring[*next] = value;
    *next = (*next + 1u) % window;
    if (*count < window) (*count)++;
    n = *count;
    for (i = 0; i < n; i++) values[i] = ring[i];
    for (i = 1; i < n; i++) {
        value = values[i]; j = i;
        while (j > 0 && values[j - 1u] > value) {
            values[j] = values[j - 1u]; j--;
        }
        values[j] = value;
    }
    rank = (n * percentile + 999u) / 1000u;
    if (rank == 0u) rank = 1u;
    if (rank > n) rank = n;
    InterlockedExchange64(published, (LONG64)values[rank - 1u]);
}

static VOID npgb_spin_diag_record(WDNP_GAMEBUBBLE *gb, BOOL outbound,
                                   UINT32 busy_us)
{
    volatile LONG64 *episodes, *buckets;
    UINT32 bucket;
    if (!gb || !gb->Cfg || !gb->Cfg->GameBubble.EnableSpinPollDiagnostics)
        return;
    if (outbound) {
        episodes = &gb->TxSpinDiagEpisodes;
        buckets = gb->TxSpinDiagBuckets;
    } else {
        episodes = &gb->RxSpinDiagEpisodes;
        buckets = gb->RxSpinDiagBuckets;
    }
    if (busy_us <= 50u) bucket = 0u;
    else if (busy_us <= 100u) bucket = 1u;
    else if (busy_us <= 250u) bucket = 2u;
    else if (busy_us <= 500u) bucket = 3u;
    else if (busy_us <= 1000u) bucket = 4u;
    else if (busy_us <= 2000u) bucket = 5u;
    else if (busy_us <= 5000u) bucket = 6u;
    else bucket = 7u;
    InterlockedIncrement64(episodes);
    InterlockedIncrement64(&buckets[bucket]);
}

static VOID npgb_update_comp_state_locked(WDNP_GAMEBUBBLE *gb,
                                           double avg_pred_err_us);

/* Called by the LRU eviction path before this helper's definition. */
static VOID npgb_clear_flow_error_contributions_locked(WDNP_GAMEBUBBLE *gb,
                                                        WDNP_GB_FLOW *f);

/* Only the direction-specific values consumed by OnPacket. Keeping this
 * view small avoids copying the full WDNP_CFG_GAME_BUBBLE on every packet. */
typedef struct _NPGB_DIRECTION_CFG {
    UINT32 IdleResetMs;
    UINT32 PreemptMissTimeoutUs;
    UINT32 SpinPollLeadUs;
    UINT32 VarianceEwmaAlphaPermille;
    UINT32 PredictionErrorEwmaAlphaPermille;
    UINT32 IntervalEwmaAlphaPermille;
    UINT32 JitterEwmaAlphaPermille;
    UINT32 BurstIntervalThresholdUs;
    UINT32 BurstMinConsecutiveIntervals;
    UINT32 PredictionErrorMinSamples;
    UINT32 CalibrationToleranceFloorUs;
    UINT32 CalibrationTolerancePermille;
    UINT32 CalibrationEwmaAlphaPermille;
    UINT32 PredictionMinIntervalUs;
    UINT32 PredictionMaxIntervalUs;
    UINT32 FastEwmaAlphaFloorPermille;
    UINT32 CalibrationMinSamples;
    BOOL EnablePredictionCalibration;
    BOOL EnableChangePointDetection;
    UINT32 ChangePointMinConsecutiveSamples;
    UINT32 ChangePointRelativeThresholdPermille;
    UINT32 ChangePointSigmaMultiplierPermille;
    UINT32 ChangePointAbsoluteThresholdUs;
    BOOL TimestampRollbackContinuity;
    BOOL IdleContinuity;
    BOOL IdleReseedBound;
    BOOL BayesianBurstLearning;
    BOOL RobustBurstLearning;
    BOOL LongTimescaleBurstLearning;
    BOOL PllBurstContinuity;
    BOOL EnsembleBurstPrediction;
    BOOL BayesianChangePointPriorForecast;
    BOOL LongTimescaleChangePointPriorError;
    BOOL PllChangePointContinuity;
    BOOL ChangePointPriorForecastCalibration;
    BOOL ChangePointPriorForecastErrorTracking;
    BOOL LongTimescaleRawCadence;
    BOOL LongTimescaleIdleReseedBound;
} NPGB_DIRECTION_CFG;

static VOID npgb_get_direction_cfg(const WDNP_CFG_GAME_BUBBLE *gc,
                                   BOOL outbound,
                                   NPGB_DIRECTION_CFG *dc)
{
    if (!gc || !dc) return;
    if (outbound) {
        dc->IdleResetMs = gc->OutboundIdleResetMs;
        dc->PreemptMissTimeoutUs = gc->OutboundPreemptMissTimeoutUs;
        dc->SpinPollLeadUs = gc->SpinPollLeadUs;
        dc->VarianceEwmaAlphaPermille = gc->OutboundVarianceEwmaAlphaPermille;
        dc->PredictionErrorEwmaAlphaPermille = gc->OutboundPredictionErrorEwmaAlphaPermille;
        dc->IntervalEwmaAlphaPermille = gc->OutboundPredictionAlphaPermille;
        dc->JitterEwmaAlphaPermille = gc->OutboundTrendBetaPermille;
        dc->BurstIntervalThresholdUs = gc->OutboundBurstIntervalThresholdUs;
        dc->BurstMinConsecutiveIntervals = gc->OutboundBurstMinConsecutiveIntervals;
        dc->PredictionErrorMinSamples = gc->OutboundPredictionErrorMinSamples;
        dc->CalibrationToleranceFloorUs = gc->OutboundCalibrationToleranceFloorUs;
        dc->CalibrationTolerancePermille = gc->OutboundCalibrationTolerancePermille;
        dc->CalibrationEwmaAlphaPermille = gc->OutboundCalibrationEwmaAlphaPermille;
        dc->PredictionMinIntervalUs = gc->OutboundPredictionMinIntervalUs;
        dc->PredictionMaxIntervalUs = gc->OutboundPredictionMaxIntervalUs;
        dc->FastEwmaAlphaFloorPermille = gc->OutboundFastEwmaAlphaFloorPermille;
        dc->CalibrationMinSamples = gc->OutboundCalibrationMinSamples;
        dc->EnablePredictionCalibration = gc->OutboundEnablePredictionCalibration;
        dc->EnableChangePointDetection = gc->OutboundEnableChangePointDetection;
        dc->ChangePointMinConsecutiveSamples = gc->OutboundChangePointMinConsecutiveSamples;
        dc->ChangePointRelativeThresholdPermille = gc->OutboundChangePointRelativeThresholdPermille;
        dc->ChangePointSigmaMultiplierPermille = gc->OutboundChangePointSigmaMultiplierPermille;
        dc->ChangePointAbsoluteThresholdUs = gc->OutboundChangePointAbsoluteThresholdUs;
        dc->TimestampRollbackContinuity = TRUE;
        dc->IdleContinuity = TRUE;
        dc->IdleReseedBound = TRUE;
        dc->BayesianBurstLearning = TRUE;
        dc->RobustBurstLearning = TRUE;
        dc->LongTimescaleBurstLearning = TRUE;
        dc->PllBurstContinuity = TRUE;
        dc->EnsembleBurstPrediction = TRUE;
        dc->BayesianChangePointPriorForecast = TRUE;
        dc->LongTimescaleChangePointPriorError = TRUE;
        dc->PllChangePointContinuity = TRUE;
        dc->ChangePointPriorForecastCalibration = TRUE;
        dc->ChangePointPriorForecastErrorTracking = TRUE;
        dc->LongTimescaleRawCadence = TRUE;
        dc->LongTimescaleIdleReseedBound = TRUE;
    } else {
        dc->IdleResetMs = gc->InboundIdleResetMs;
        dc->PreemptMissTimeoutUs = gc->InboundPreemptMissTimeoutUs;
        dc->SpinPollLeadUs = gc->SpinPollLeadUs;
        dc->VarianceEwmaAlphaPermille = gc->InboundVarianceEwmaAlphaPermille;
        dc->PredictionErrorEwmaAlphaPermille = gc->InboundPredictionErrorEwmaAlphaPermille;
        dc->IntervalEwmaAlphaPermille = gc->InboundPredictionAlphaPermille;
        dc->JitterEwmaAlphaPermille = gc->InboundTrendBetaPermille;
        dc->BurstIntervalThresholdUs = gc->InboundBurstIntervalThresholdUs;
        dc->BurstMinConsecutiveIntervals = gc->InboundBurstMinConsecutiveIntervals;
        dc->PredictionErrorMinSamples = gc->InboundPredictionErrorMinSamples;
        dc->CalibrationToleranceFloorUs = gc->InboundCalibrationToleranceFloorUs;
        dc->CalibrationTolerancePermille = gc->InboundCalibrationTolerancePermille;
        dc->CalibrationEwmaAlphaPermille = gc->InboundCalibrationEwmaAlphaPermille;
        dc->PredictionMinIntervalUs = gc->InboundPredictionMinIntervalUs;
        dc->PredictionMaxIntervalUs = gc->InboundPredictionMaxIntervalUs;
        dc->FastEwmaAlphaFloorPermille = gc->InboundFastEwmaAlphaFloorPermille;
        dc->CalibrationMinSamples = gc->InboundCalibrationMinSamples;
        dc->EnablePredictionCalibration = gc->InboundEnablePredictionCalibration;
        dc->EnableChangePointDetection = gc->InboundEnableChangePointDetection;
        dc->ChangePointMinConsecutiveSamples = gc->InboundChangePointMinConsecutiveSamples;
        dc->ChangePointRelativeThresholdPermille = gc->InboundChangePointRelativeThresholdPermille;
        dc->ChangePointSigmaMultiplierPermille = gc->InboundChangePointSigmaMultiplierPermille;
        dc->ChangePointAbsoluteThresholdUs = gc->InboundChangePointAbsoluteThresholdUs;
        dc->TimestampRollbackContinuity = TRUE;
        dc->IdleContinuity = TRUE;
        dc->IdleReseedBound = TRUE;
        dc->BayesianBurstLearning = TRUE;
        dc->RobustBurstLearning = TRUE;
        dc->LongTimescaleBurstLearning = TRUE;
        dc->PllBurstContinuity = TRUE;
        dc->EnsembleBurstPrediction = TRUE;
        dc->BayesianChangePointPriorForecast = TRUE;
        dc->LongTimescaleChangePointPriorError = TRUE;
        dc->PllChangePointContinuity = TRUE;
        dc->ChangePointPriorForecastCalibration = TRUE;
        dc->ChangePointPriorForecastErrorTracking = TRUE;
        dc->LongTimescaleRawCadence = TRUE;
        dc->LongTimescaleIdleReseedBound = TRUE;
    }
    /* Global interval bounds are an additional hard clamp on both directions. */
    if (gc->MinIntervalUs != 0 && dc->PredictionMinIntervalUs < gc->MinIntervalUs)
        dc->PredictionMinIntervalUs = gc->MinIntervalUs;
    if (gc->MaxIntervalUs != 0 && dc->PredictionMaxIntervalUs > gc->MaxIntervalUs)
        dc->PredictionMaxIntervalUs = gc->MaxIntervalUs;
    if (dc->PredictionMaxIntervalUs < dc->PredictionMinIntervalUs)
        dc->PredictionMaxIntervalUs = dc->PredictionMinIntervalUs;
}

/* Fixed estimator safeguards; deliberately not new config keys. */
static const UINT32 NPGB_TICK_PERIODS_US[] = { 33333u, 16667u, 15625u, 7813u };
static const UINT32 NPGB_TICK_MIN_SAMPLES = 8u;
static const double NPGB_TICK_MAX_CV = 0.05;
static const double NPGB_TICK_TOLERANCE_RATIO = 0.004;
static const double NPGB_TICK_MIN_TOLERANCE_US = 50.0;
static const double NPGB_CONF_HIGH_ERROR_US = 5000.0;
static const double NPGB_CONF_MED_ERROR_US = 2000.0;
static const UINT32 NPGB_CONF_HIGH_ERROR_MIN_PCT = 15u;
static const UINT32 NPGB_CONF_MED_ERROR_MIN_PCT = 30u;
static const double NPGB_SPIN_LEAD_JITTER_THRESHOLD_US = 5000.0;
static const double NPGB_SPIN_LEAD_MIN_US = 100.0;
static const double NPGB_SPIN_LEAD_MAX_US = 12000.0;

static UINT32 npgb_get_lead_hard_ceiling_us(const WDNP_CFG_GAME_BUBBLE *gc,
                                                    BOOL outbound)
{
    UINT32 configured_max;
    UINT64 dynamic_max;

    if (!gc) return (UINT32)NPGB_SPIN_LEAD_MAX_US;

    configured_max = outbound ? gc->OutboundSpinLeadHardMaxUs :
                                gc->InboundSpinLeadHardMaxUs;
    if (configured_max == 0)
        configured_max = gc->SpinLeadHardMaxUs;
    if (configured_max != 0)
        return configured_max;

    /* Preserve the original shared ceiling when no explicit override exists. */
    if (!gc->EnableLeadHardCeilingExt)
        return (UINT32)NPGB_SPIN_LEAD_MAX_US;
    dynamic_max = ((UINT64)gc->OutboundJitterWindowCeilingUs * 3ULL) / 2ULL;
    if (dynamic_max < (UINT64)NPGB_SPIN_LEAD_MAX_US)
        dynamic_max = (UINT64)NPGB_SPIN_LEAD_MAX_US;
    if (dynamic_max > 40000ULL)
        dynamic_max = 40000ULL;
    return (UINT32)dynamic_max;
}

/* ═══════════════════════════════════════════════════════════════ */
/* ★ Phase 3 — NtSetTimerResolution (0.5ms precision)            */
/* ═══════════════════════════════════════════════════════════════ */
typedef NTSTATUS (NTAPI *PNtSetTimerResolution)(ULONG DesiredResolution,
                                                 BOOLEAN SetResolution,
                                                 PULONG CurrentResolution);

static PNtSetTimerResolution g_NtSetTimerResolution = NULL;
static BOOL g_NtTimerApiResolved = FALSE;
static BOOL g_NtTimerApplied     = FALSE;
static ULONG g_NtTimerActual100ns = 0;

static VOID npgb_resolve_nt_timer(VOID)
{
    HMODULE ntdll;
    if (g_NtTimerApiResolved) return;
    g_NtTimerApiResolved = TRUE;
    ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        g_NtSetTimerResolution = (PNtSetTimerResolution)
            GetProcAddress(ntdll, "NtSetTimerResolution");
    }
}

static VOID npgb_apply_nt_timer(WDNP_GAMEBUBBLE *gb, BOOL enable)
{
    ULONG desired, actual = 0;
    if (!gb || !gb->Cfg) return;
    if (!gb->Cfg->GameBubble.EnableNtTimerResolution) enable = FALSE;
    npgb_resolve_nt_timer();
    if (!g_NtSetTimerResolution) return;

    if (enable && !g_NtTimerApplied) {
        desired = gb->Cfg->GameBubble.NtTimerResolution100ns;
        if (desired == 0) desired = 5000;  /* fallback 0.5ms */
        if (g_NtSetTimerResolution(desired, TRUE, &actual) >= 0) {
            g_NtTimerApplied     = TRUE;
            g_NtTimerActual100ns = actual;
            WdxControlLogAt(CC_LOG_INFO,
                "GB NtSetTimerResolution: requested %lu, actual %lu "
                "(%.3f ms)\n",
                (unsigned long)desired, (unsigned long)actual,
                (double)actual / 10000.0);
        }
    } else if (!enable && g_NtTimerApplied) {
        g_NtSetTimerResolution(g_NtTimerActual100ns, FALSE, &actual);
        g_NtTimerApplied = FALSE;
    }
}

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npgb_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static VOID npgb_recompute_rx_lead_error_locked(WDNP_GAMEBUBBLE *gb);
static VOID npgb_recompute_deadline_caches_locked(WDNP_GAMEBUBBLE *gb);

static WDNP_GB_FLOW *npgb_find(WDNP_GAMEBUBBLE *gb,
                                const WDNP_FLOW_KEY *k, BOOL create)
{
    UINT32 mask = WDNP_GB_BUCKETS - 1;
    UINT32 h = npgb_hash(k, mask);
    UINT32 i, slot_index;
    BOOL adding_slot = FALSE, evicted = FALSE;
    WDNP_GB_FLOW *free_slot = NULL, *lru = NULL;

    for (i = 0; i < WDNP_GB_PROBE_LIMIT; i++) {
        WDNP_GB_FLOW *f = &gb->Flows[(h + i) & mask];
        if (f->InUse && WdnpKeyEqual(&f->Key, k)) return f;
        if (!f->InUse && !free_slot) free_slot = f;
        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs)) lru = f;
    }
    if (!create) return NULL;
    if (!free_slot) {
        UINT32 evicted_idx;
        if (!lru) return NULL;
        evicted_idx = (UINT32)(lru - gb->Flows);
        slot_index = evicted_idx;
        evicted = TRUE;
        if (gb->EarliestFlowIdx == evicted_idx) {
            InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs, 0);
            gb->EarliestFlowIdx = 0xFFFFFFFFu;
        }
        /* Keep the contribution totals and per-flow ownership flags in
         * sync before the evicted slot is zeroed and reused. */
        npgb_clear_flow_error_contributions_locked(gb, lru);
        /* No RX-earliest index is stored, so invalidate that cache on eviction. */
        InterlockedExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0);
        /* ★ ADDITIVE — invalidate TX cache too; TxEarliestNextArrivalUs
         * would otherwise hold a deadline for a flow that no longer exists. */
        InterlockedExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0);
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (gb->Count > 0) gb->Count--;
    } else {
        slot_index = (UINT32)(free_slot - gb->Flows);
        adding_slot = TRUE;
        if (gb->ActiveCount >= WDNP_GB_BUCKETS) return NULL;
    }
    WdnpZero(free_slot, sizeof(*free_slot));
    /* New flows begin on the incumbent until the shadow blend proves itself. */
    free_slot->TxL3UsingIncumbent = TRUE;
    free_slot->RxL3UsingIncumbent = TRUE;
    {
        UINT32 r;
        for (r = 0; r < 4u; ++r) {
            free_slot->TxL3RegimeUsingIncumbent[r] = TRUE;
            free_slot->RxL3RegimeUsingIncumbent[r] = TRUE;
        }
    }
    free_slot->InUse = TRUE;
    free_slot->Key = *k;
    free_slot->LastSeenMs = WdnpNowMs();
    gb->Count++;
    if (adding_slot)
        gb->ActiveIndices[gb->ActiveCount++] = slot_index;
    if (evicted) {
        npgb_recompute_rx_lead_error_locked(gb);
        npgb_recompute_deadline_caches_locked(gb);
    }
    return free_slot;
}

#ifdef WDNP_GB_TEST_HOOKS
BOOL WdnpGameBubbleTestEvictionDeadlineCache(
    WDNP_GAMEBUBBLE *gb, const WDNP_FLOW_KEY *outside_key,
    const WDNP_FLOW_KEY *collision_keys, UINT32 collision_count,
    const WDNP_FLOW_KEY *new_key)
{
    UINT32 i, mask = WDNP_GB_BUCKETS - 1u;
    UINT32 collision_hash, outside_hash, distance;
    UINT32 outside_idx, victim_idx;
    WDNP_GB_FLOW *flow;
    BOOL ok = FALSE;

    if (!gb || !outside_key || !collision_keys || !new_key ||
        collision_count != WDNP_GB_PROBE_LIMIT)
        return FALSE;

    EnterCriticalSection(&gb->Lock);
    if (gb->ActiveCount != 0u || gb->Count != 0u)
        goto done;

    collision_hash = npgb_hash(&collision_keys[0], mask);
    for (i = 0u; i < collision_count; ++i) {
        UINT32 j;
        if (npgb_hash(&collision_keys[i], mask) != collision_hash)
            goto done;
        for (j = 0u; j < i; ++j)
            if (WdnpKeyEqual(&collision_keys[i], &collision_keys[j]))
                goto done;
    }
    if (npgb_hash(new_key, mask) != collision_hash)
        goto done;
    for (i = 0u; i < collision_count; ++i)
        if (WdnpKeyEqual(new_key, &collision_keys[i]))
            goto done;

    outside_hash = npgb_hash(outside_key, mask);
    distance = (outside_hash - collision_hash) & mask;
    if (distance < WDNP_GB_PROBE_LIMIT)
        goto done;

    flow = npgb_find(gb, outside_key, TRUE);
    if (!flow) goto done;
    outside_idx = (UINT32)(flow - gb->Flows);
    flow->TxEligibleDeadlineUs = 2000ULL;
    flow->RxEligibleDeadlineUs = 2500ULL;

    victim_idx = 0xFFFFFFFFu;
    for (i = 0u; i < collision_count; ++i) {
        flow = npgb_find(gb, &collision_keys[i], TRUE);
        if (!flow) goto done;
        flow->LastSeenMs = 100u + i;
        flow->TxEligibleDeadlineUs = 0u;
        if (i == 0u) {
            flow->LastSeenMs = 1u;
            flow->TxEligibleDeadlineUs = 1000ULL;
            victim_idx = (UINT32)(flow - gb->Flows);
        }
    }
    if (victim_idx == 0xFFFFFFFFu || gb->ActiveCount != collision_count + 1u)
        goto done;

    gb->EarliestFlowIdx = victim_idx;
    InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs, 1000);
    InterlockedExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 1000);
    InterlockedExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0);

    flow = npgb_find(gb, new_key, TRUE);
    if (!flow || !WdnpKeyEqual(&flow->Key, new_key))
        goto done;

    ok = flow == &gb->Flows[victim_idx] &&
         gb->Flows[outside_idx].InUse &&
         WdnpKeyEqual(&gb->Flows[outside_idx].Key, outside_key) &&
         gb->ActiveCount == collision_count + 1u &&
         gb->Count == collision_count + 1u &&
         gb->EarliestFlowIdx == outside_idx &&
         (UINT64)InterlockedCompareExchange64(
             (volatile LONG64 *)&gb->EarliestNextArrivalUs, 0, 0) == 2000ULL &&
         (UINT64)InterlockedCompareExchange64(
             (volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0, 0) == 2000ULL &&
         (UINT64)InterlockedCompareExchange64(
             (volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0, 0) == 2500ULL;

done:
    LeaveCriticalSection(&gb->Lock);
    return ok;
}
#endif

static BOOL npgb_double_valid(double value)
{
    return value == value && value <= DBL_MAX && value >= -DBL_MAX;
}
/* Logic 3 is an isolated contextual online mixture.  It scores only
 * forecasts emitted on the previous observation (prequential learning), so
 * the current interval can never leak into its own forecast. */
#define NPGB_L3_EXPERTS WDNP_GB_L3_EXPERT_COUNT

static VOID npgb_l3_reset(WDNP_GB_FLOW *f, BOOL outbound)
{
    double *forecast, *error;
    double (*regime_error)[NPGB_L3_EXPERTS];
    UINT32 *samples, (*regime_samples)[NPGB_L3_EXPERTS];
    UINT32 i, r;
    if (!f) return;
    WdnpGameBubbleTechFlowResetDirection(&f->Tech, outbound);
    forecast=outbound?f->TxL3ForecastUs:f->RxL3ForecastUs;
    error=outbound?f->TxL3ErrorEwmaUs:f->RxL3ErrorEwmaUs;
    samples=outbound?f->TxL3ExpertSamples:f->RxL3ExpertSamples;
    regime_error=outbound?f->TxL3RegimeErrorEwmaUs:f->RxL3RegimeErrorEwmaUs;
    regime_samples=outbound?f->TxL3RegimeExpertSamples:f->RxL3RegimeExpertSamples;
    for(i=0;i<NPGB_L3_EXPERTS;i++) {
        forecast[i]=error[i]=0.0;
        samples[i]=0;
    }
    for(r=0;r<4u;r++) for(i=0;i<NPGB_L3_EXPERTS;i++) {
        regime_error[r][i]=0.0; regime_samples[r][i]=0;
    }
    if(outbound) {
        f->TxL3QuantileOffsetUs=0.0; f->TxL3QuantileSamples=0;
        f->TxL3LastFinalForecastUs=0.0; f->TxL3LastBaseForecastUs=0.0;
        f->TxL3LastIncumbentForecastUs=0.0;
        f->TxL3ShadowLossEwmaUs=0.0; f->TxL3IncumbentLossEwmaUs=0.0;
        WdnpZero(f->TxL3RegimeShadowLossEwmaUs,sizeof(f->TxL3RegimeShadowLossEwmaUs));
        WdnpZero(f->TxL3RegimeIncumbentLossEwmaUs,sizeof(f->TxL3RegimeIncumbentLossEwmaUs));
        WdnpZero(f->TxL3RegimeShadowLossSamples,sizeof(f->TxL3RegimeShadowLossSamples));
        WdnpZero(f->TxL3RegimeIncumbentLossSamples,sizeof(f->TxL3RegimeIncumbentLossSamples));
        WdnpZero(f->TxL3RegimePairedDiffMeanUs,sizeof(f->TxL3RegimePairedDiffMeanUs));
        WdnpZero(f->TxL3RegimePairedDiffM2Us2,sizeof(f->TxL3RegimePairedDiffM2Us2));
        WdnpZero(f->TxL3RegimePairedDiffSamples,sizeof(f->TxL3RegimePairedDiffSamples));
        f->TxL3ShadowLossSamples=0; f->TxL3IncumbentLossSamples=0;
        f->TxL3UsingIncumbent=TRUE;
        f->TxL3BetterStreak=f->TxL3WorseStreak=0u;
        {
            UINT32 r;
            for (r = 0; r < 4u; ++r) {
                f->TxL3RegimeUsingIncumbent[r] = TRUE;
                f->TxL3RegimeBetterStreak[r] = 0u;
                f->TxL3RegimeWorseStreak[r] = 0u;
            }
        }
        f->TxL3ShadowBetterPackets=f->TxL3ShadowWorsePackets=0u;
        WdnpZero(f->TxL3RegimeShadowBetterPackets,sizeof(f->TxL3RegimeShadowBetterPackets));
        WdnpZero(f->TxL3RegimeShadowWorsePackets,sizeof(f->TxL3RegimeShadowWorsePackets));
        f->TxL3FinalEarlyMissRateEwma=f->TxL3FinalLateMissRateEwma=0.0;
        f->TxL3FinalMissSamples=0;
        f->TxL3Regime=0; f->TxL3RegimeStreak=0; f->TxL3PendingRegime=0;
        f->TxL3ResidualPreviousUs=0.0;
        f->TxL3ResidualCovariance=0.0;
        f->TxL3ResidualVariance=0.0;
        f->TxL3ResidualSamples=0u;
        WdnpZero(f->TxL3RegimeResidualPreviousUs,sizeof(f->TxL3RegimeResidualPreviousUs));
        WdnpZero(f->TxL3RegimeResidualCovariance,sizeof(f->TxL3RegimeResidualCovariance));
        WdnpZero(f->TxL3RegimeResidualVariance,sizeof(f->TxL3RegimeResidualVariance));
        WdnpZero(f->TxL3RegimeResidualSamples,sizeof(f->TxL3RegimeResidualSamples));
        WdnpZero(f->TxL3Cycle,sizeof(f->TxL3Cycle));
        WdnpZero(&f->TxL3CycleGlobal,sizeof(f->TxL3CycleGlobal));
        WdnpZero(f->TxL3RegimeMeanUs,sizeof(f->TxL3RegimeMeanUs));
        WdnpZero(f->TxL3RegimeMeanSamples,sizeof(f->TxL3RegimeMeanSamples));
        WdnpZero(f->TxL3RegimeShadowEarly,sizeof(f->TxL3RegimeShadowEarly));
        WdnpZero(f->TxL3RegimeShadowLate,sizeof(f->TxL3RegimeShadowLate));
        WdnpZero(f->TxL3RegimeIncumbentEarly,sizeof(f->TxL3RegimeIncumbentEarly));
        WdnpZero(f->TxL3RegimeIncumbentLate,sizeof(f->TxL3RegimeIncumbentLate));
        WdnpZero(f->TxL3RegimeSafetySamples,sizeof(f->TxL3RegimeSafetySamples));
        WdnpZero(f->TxL3RegimeTransitions,sizeof(f->TxL3RegimeTransitions));
        WdnpZero(f->TxL3RegimeTransitions2,sizeof(f->TxL3RegimeTransitions2));
        WdnpZero(f->TxL3DurationTransitions,sizeof(f->TxL3DurationTransitions));
        f->TxL3RegimeAge=0u; f->TxL3PreviousRegime=0xFFu; f->TxL3HasRegimeSwitch=0u;
        f->TxL3WarmStartPending=FALSE;
    } else {
        f->RxL3QuantileOffsetUs=0.0; f->RxL3QuantileSamples=0;
        f->RxL3LastFinalForecastUs=0.0; f->RxL3LastBaseForecastUs=0.0;
        f->RxL3LastIncumbentForecastUs=0.0;
        f->RxL3ShadowLossEwmaUs=0.0; f->RxL3IncumbentLossEwmaUs=0.0;
        WdnpZero(f->RxL3RegimeShadowLossEwmaUs,sizeof(f->RxL3RegimeShadowLossEwmaUs));
        WdnpZero(f->RxL3RegimeIncumbentLossEwmaUs,sizeof(f->RxL3RegimeIncumbentLossEwmaUs));
        WdnpZero(f->RxL3RegimeShadowLossSamples,sizeof(f->RxL3RegimeShadowLossSamples));
        WdnpZero(f->RxL3RegimeIncumbentLossSamples,sizeof(f->RxL3RegimeIncumbentLossSamples));
        WdnpZero(f->RxL3RegimePairedDiffMeanUs,sizeof(f->RxL3RegimePairedDiffMeanUs));
        WdnpZero(f->RxL3RegimePairedDiffM2Us2,sizeof(f->RxL3RegimePairedDiffM2Us2));
        WdnpZero(f->RxL3RegimePairedDiffSamples,sizeof(f->RxL3RegimePairedDiffSamples));
        f->RxL3ShadowLossSamples=0; f->RxL3IncumbentLossSamples=0;
        f->RxL3UsingIncumbent=TRUE;
        f->RxL3BetterStreak=f->RxL3WorseStreak=0u;
        {
            UINT32 r;
            for (r = 0; r < 4u; ++r) {
                f->RxL3RegimeUsingIncumbent[r] = TRUE;
                f->RxL3RegimeBetterStreak[r] = 0u;
                f->RxL3RegimeWorseStreak[r] = 0u;
            }
        }
        f->RxL3ShadowBetterPackets=f->RxL3ShadowWorsePackets=0u;
        WdnpZero(f->RxL3RegimeShadowBetterPackets,sizeof(f->RxL3RegimeShadowBetterPackets));
        WdnpZero(f->RxL3RegimeShadowWorsePackets,sizeof(f->RxL3RegimeShadowWorsePackets));
        f->RxL3FinalEarlyMissRateEwma=f->RxL3FinalLateMissRateEwma=0.0;
        f->RxL3FinalMissSamples=0;
        f->RxL3Regime=0; f->RxL3RegimeStreak=0; f->RxL3PendingRegime=0;
        f->RxL3ResidualPreviousUs=0.0;
        f->RxL3ResidualCovariance=0.0;
        f->RxL3ResidualVariance=0.0;
        f->RxL3ResidualSamples=0u;
        WdnpZero(f->RxL3RegimeResidualPreviousUs,sizeof(f->RxL3RegimeResidualPreviousUs));
        WdnpZero(f->RxL3RegimeResidualCovariance,sizeof(f->RxL3RegimeResidualCovariance));
        WdnpZero(f->RxL3RegimeResidualVariance,sizeof(f->RxL3RegimeResidualVariance));
        WdnpZero(f->RxL3RegimeResidualSamples,sizeof(f->RxL3RegimeResidualSamples));
        WdnpZero(f->RxL3Cycle,sizeof(f->RxL3Cycle));
        WdnpZero(&f->RxL3CycleGlobal,sizeof(f->RxL3CycleGlobal));
        WdnpZero(f->RxL3RegimeMeanUs,sizeof(f->RxL3RegimeMeanUs));
        WdnpZero(f->RxL3RegimeMeanSamples,sizeof(f->RxL3RegimeMeanSamples));
        WdnpZero(f->RxL3RegimeShadowEarly,sizeof(f->RxL3RegimeShadowEarly));
        WdnpZero(f->RxL3RegimeShadowLate,sizeof(f->RxL3RegimeShadowLate));
        WdnpZero(f->RxL3RegimeIncumbentEarly,sizeof(f->RxL3RegimeIncumbentEarly));
        WdnpZero(f->RxL3RegimeIncumbentLate,sizeof(f->RxL3RegimeIncumbentLate));
        WdnpZero(f->RxL3RegimeSafetySamples,sizeof(f->RxL3RegimeSafetySamples));
        WdnpZero(f->RxL3RegimeTransitions,sizeof(f->RxL3RegimeTransitions));
        WdnpZero(f->RxL3RegimeTransitions2,sizeof(f->RxL3RegimeTransitions2));
        WdnpZero(f->RxL3DurationTransitions,sizeof(f->RxL3DurationTransitions));
        f->RxL3RegimeAge=0u; f->RxL3PreviousRegime=0xFFu; f->RxL3HasRegimeSwitch=0u;
        f->RxL3WarmStartPending=FALSE;
    }
}

/* Regime labels: 0 cadence, 1 burst, 2 transition, 3 noisy.  Two
 * consecutive observations are required to switch, preventing mode chatter. */
static UINT8 npgb_l3_regime(WDNP_GB_FLOW *f, BOOL outbound,
                             UINT64 actual_us, const NPGB_DIRECTION_CFG *dc)
{
    double level, variance, sigma, cv, deviation, threshold, relative_threshold;
    double noisy_threshold, sigma_threshold;
    UINT32 burst_count, streak;
    UINT8 old_regime, candidate;
    if(!f || !dc) return 0;
    level=outbound?f->TxLevelUs:f->RxLevelUs;
    variance=outbound?f->TxVarUs:f->RxVarUs;
    burst_count=outbound?f->TxBurstCount:f->RxBurstCount;
    old_regime=outbound?f->TxL3Regime:f->RxL3Regime;
    streak=outbound?f->TxL3RegimeStreak:f->RxL3RegimeStreak;
    sigma=(variance>0.0)?sqrt(variance):0.0;
    cv=(level>1.0)?sigma/level:0.0;
    deviation=fabs((double)actual_us-level);
    relative_threshold=level*(double)dc->ChangePointRelativeThresholdPermille/1000.0;
    sigma_threshold=sigma*(double)dc->ChangePointSigmaMultiplierPermille/1000.0;
    threshold=relative_threshold;
    if(sigma_threshold>threshold) threshold=sigma_threshold;
    if((double)dc->ChangePointAbsoluteThresholdUs>threshold)
        threshold=(double)dc->ChangePointAbsoluteThresholdUs;
    noisy_threshold=(double)dc->ChangePointRelativeThresholdPermille/1000.0;
    candidate=WdnpGameBubbleL3ClassifyRegime(
        actual_us,dc->BurstIntervalThresholdUs,burst_count,
        deviation,threshold,cv,noisy_threshold);
    {
        UINT8 previous=old_regime;
        UINT8 next;
        /* Match replay: a large stable-to-transition deviation is enough
         * to switch immediately; ordinary changes keep the 2-sample latch. */
        if(previous==0u && candidate==2u && deviation>2.5*threshold) {
            next=candidate;
            streak=0u;
        } else next=WdnpGameBubbleL3AdvanceRegime(old_regime,candidate,&streak);
        UINT32 *transitions=outbound?&f->TxL3RegimeTransitions[0][0]:&f->RxL3RegimeTransitions[0][0];
        UINT32 *transitions2=outbound?&f->TxL3RegimeTransitions2[0][0][0]:&f->RxL3RegimeTransitions2[0][0][0];
        UINT32 *duration=outbound?&f->TxL3DurationTransitions[0][0][0]:&f->RxL3DurationTransitions[0][0][0];
        UINT32 *age=outbound?&f->TxL3RegimeAge:&f->RxL3RegimeAge;
        UINT8 *has_switch=outbound?&f->TxL3HasRegimeSwitch:&f->RxL3HasRegimeSwitch;
        UINT8 *prior=outbound?&f->TxL3PreviousRegime:&f->RxL3PreviousRegime;
        double *means=outbound?f->TxL3RegimeMeanUs:f->RxL3RegimeMeanUs;
        UINT32 *counts=outbound?f->TxL3RegimeMeanSamples:f->RxL3RegimeMeanSamples;
        UINT32 *edge; UINT32 bucket=(*age<=1u)?0u:(*age<=3u)?1u:(*age<=7u)?2u:(*age<=15u)?3u:4u;
        double alpha=(next==1u || next==2u)?0.25:0.12;
        if(previous<4u && next<4u) {
            edge=&transitions[(UINT32)previous*4u+(UINT32)next];
            if(*edge<0xFFFFFFFFu)(*edge)++;
            edge=&duration[((UINT32)previous*5u+bucket)*4u+(UINT32)next];
            if(*edge<0xFFFFFFFFu)(*edge)++;
            if(*prior<4u) {
                edge=&transitions2[((UINT32)(*prior)*4u+(UINT32)previous)*4u+(UINT32)next];
                if(*edge<0xFFFFFFFFu)(*edge)++;
            }
        }
        *prior=previous;
        if(next!=previous)*has_switch=1u;
        if(next==previous) { if(*age<0xFFFFFFFFu)(*age)++; }
        else *age=1u;
        if(next<4u && actual_us>0u) {
            means[next]=(counts[next]==0u)?(double)actual_us:
                (1.0-alpha)*means[next]+alpha*(double)actual_us;
            if(!npgb_double_valid(means[next]))means[next]=(double)actual_us;
            if(counts[next]<0xFFFFFFFFu)counts[next]++;
        }
        old_regime=next;
    }
    if(outbound) { f->TxL3Regime=old_regime; f->TxL3RegimeStreak=streak; }
    else { f->RxL3Regime=old_regime; f->RxL3RegimeStreak=streak; }
    {
        WDNP_GB_L3_CYCLE_STATE *cycle=outbound?f->TxL3Cycle:f->RxL3Cycle;
        UINT32 r;
        WDNP_GB_L3_CYCLE_STATE *global=outbound?&f->TxL3CycleGlobal:&f->RxL3CycleGlobal;
        if(actual_us>dc->PredictionMaxIntervalUs) {
            for(r=0u;r<4u;r++)WdnpGameBubbleL3CycleReset(&cycle[r]);
            WdnpGameBubbleL3CycleReset(global);
        } else if(actual_us>(UINT64)dc->IdleResetMs*1000ULL) {
            for(r=0u;r<4u;r++)WdnpGameBubbleL3CycleBreak(&cycle[r]);
            WdnpGameBubbleL3CycleObserveGap(global,(double)actual_us);
        } else if(old_regime<4u) {
            WdnpGameBubbleL3CycleObserve(&cycle[old_regime],(double)actual_us,
                dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs);
            WdnpGameBubbleL3CycleObserve(global,(double)actual_us,
                dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs);
        }
    }
    return old_regime;
}

static VOID npgb_l3_discard_pending(WDNP_GB_FLOW *f, BOOL outbound,
                                     UINT64 actual_us, const NPGB_DIRECTION_CFG *dc,
                                     BOOL observe_cycle)
{
    if (!f) return;
    WdnpGameBubbleL3ClearPending(
        outbound ? f->TxL3ForecastUs : f->RxL3ForecastUs,
        outbound ? &f->TxL3LastFinalForecastUs : &f->RxL3LastFinalForecastUs);
    if (outbound) f->TxL3LastBaseForecastUs=0.0;
    else f->RxL3LastBaseForecastUs=0.0;
    if (outbound) f->TxL3PendingRegime=0;
    else f->RxL3PendingRegime=0;
    if (observe_cycle && dc) {
        WDNP_GB_L3_CYCLE_STATE *cycle=outbound?f->TxL3Cycle:f->RxL3Cycle;
        WDNP_GB_L3_CYCLE_STATE *global=outbound?&f->TxL3CycleGlobal:&f->RxL3CycleGlobal;
        UINT8 regime=outbound?f->TxL3Regime:f->RxL3Regime;
        UINT32 r;
        if(actual_us>dc->PredictionMaxIntervalUs) {
            for(r=0u;r<4u;r++)WdnpGameBubbleL3CycleReset(&cycle[r]);
            WdnpGameBubbleL3CycleReset(global);
        } else if (actual_us>(UINT64)dc->IdleResetMs*1000ULL) {
            for(r=0u;r<4u;r++)WdnpGameBubbleL3CycleBreak(&cycle[r]);
            WdnpGameBubbleL3CycleObserveGap(global,(double)actual_us);
        } else if(regime<4u) {
            WdnpGameBubbleL3CycleObserve(&cycle[regime],(double)actual_us,
                dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs);
            WdnpGameBubbleL3CycleObserve(global,(double)actual_us,
                dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs);
        }
    }
}

static VOID npgb_l3_score(WDNP_GB_FLOW *f, BOOL outbound,
                           UINT64 actual_us, const NPGB_DIRECTION_CFG *dc)
{
    double *forecast, *error;
    double final_forecast, base_forecast, incumbent_forecast, *quantile_offset;
    UINT32 *quantile_samples;
    double (*regime_error)[NPGB_L3_EXPERTS];
    UINT32 *samples, (*regime_samples)[NPGB_L3_EXPERTS];
    UINT32 i;
    UINT8 regime;
    double alpha;
    if(!f || actual_us==0) return;
    /* Score against the context in which the forecast was issued. The
     * current packet's regime is classified only after that score. */
    regime=WdnpGameBubbleL3ScoringRegime(
        outbound?f->TxL3PendingRegime:f->RxL3PendingRegime);
    alpha=(regime==1u || regime==2u)?0.35:(regime==3u?0.25:0.15);
    forecast=outbound?f->TxL3ForecastUs:f->RxL3ForecastUs;
    error=outbound?f->TxL3ErrorEwmaUs:f->RxL3ErrorEwmaUs;
    samples=outbound?f->TxL3ExpertSamples:f->RxL3ExpertSamples;
    final_forecast=outbound?f->TxL3LastFinalForecastUs:f->RxL3LastFinalForecastUs;
    base_forecast=outbound?f->TxL3LastBaseForecastUs:f->RxL3LastBaseForecastUs;
    incumbent_forecast=forecast[6];
    quantile_offset=outbound?&f->TxL3QuantileOffsetUs:&f->RxL3QuantileOffsetUs;
    quantile_samples=outbound?&f->TxL3QuantileSamples:&f->RxL3QuantileSamples;
    regime_error=outbound?f->TxL3RegimeErrorEwmaUs:f->RxL3RegimeErrorEwmaUs;
    regime_samples=outbound?f->TxL3RegimeExpertSamples:f->RxL3RegimeExpertSamples;
    for(i=0;i<NPGB_L3_EXPERTS;i++) {
        if(!npgb_double_valid(forecast[i]) || forecast[i]<=0.0) continue;
        WdnpGameBubbleL3ScoreMeanLoss(forecast[i],(double)actual_us,
            &error[i],&samples[i]);
        WdnpGameBubbleL3ScoreMeanLoss(forecast[i],(double)actual_us,
            &regime_error[regime][i],&regime_samples[regime][i]);
        forecast[i]=0.0;
    }
    if(npgb_double_valid(base_forecast) && base_forecast>0.0 &&
       npgb_double_valid(incumbent_forecast) && incumbent_forecast>0.0) {
        WdnpGameBubbleL3UpdateEvidenceStreaks(base_forecast,
            incumbent_forecast,(double)actual_us,
            outbound?&f->TxL3RegimeBetterStreak[regime]:&f->RxL3RegimeBetterStreak[regime],
            outbound?&f->TxL3RegimeWorseStreak[regime]:&f->RxL3RegimeWorseStreak[regime]);
        if(fabs((double)actual_us-base_forecast) <
           fabs((double)actual_us-incumbent_forecast)) {
            if(outbound) {
                if(f->TxL3ShadowBetterPackets<UINT64_MAX)f->TxL3ShadowBetterPackets++;
                if(regime<4u && f->TxL3RegimeShadowBetterPackets[regime]<UINT64_MAX)
                    f->TxL3RegimeShadowBetterPackets[regime]++;
            } else {
                if(f->RxL3ShadowBetterPackets<UINT64_MAX)f->RxL3ShadowBetterPackets++;
                if(regime<4u && f->RxL3RegimeShadowBetterPackets[regime]<UINT64_MAX)
                    f->RxL3RegimeShadowBetterPackets[regime]++;
            }
        } else if(fabs((double)actual_us-base_forecast) >
                  fabs((double)actual_us-incumbent_forecast)) {
            if(outbound) {
                if(f->TxL3ShadowWorsePackets<UINT64_MAX)f->TxL3ShadowWorsePackets++;
                if(regime<4u && f->TxL3RegimeShadowWorsePackets[regime]<UINT64_MAX)
                    f->TxL3RegimeShadowWorsePackets[regime]++;
            } else {
                if(f->RxL3ShadowWorsePackets<UINT64_MAX)f->RxL3ShadowWorsePackets++;
                if(regime<4u && f->RxL3RegimeShadowWorsePackets[regime]<UINT64_MAX)
                    f->RxL3RegimeShadowWorsePackets[regime]++;
            }
        }
        if(outbound) {
            WdnpGameBubbleL3ScoreMeanLoss(base_forecast,(double)actual_us,
                &f->TxL3ShadowLossEwmaUs,&f->TxL3ShadowLossSamples);
            WdnpGameBubbleL3ScoreMeanLoss(incumbent_forecast,(double)actual_us,
                &f->TxL3IncumbentLossEwmaUs,&f->TxL3IncumbentLossSamples);
        } else {
            WdnpGameBubbleL3ScoreMeanLoss(base_forecast,(double)actual_us,
                &f->RxL3ShadowLossEwmaUs,&f->RxL3ShadowLossSamples);
            WdnpGameBubbleL3ScoreMeanLoss(incumbent_forecast,(double)actual_us,
                &f->RxL3IncumbentLossEwmaUs,&f->RxL3IncumbentLossSamples);
        }
        if(regime<4u) {
            double paired_d=fabs((double)actual_us-incumbent_forecast)-
                            fabs((double)actual_us-base_forecast);
            double *paired_mean=outbound?&f->TxL3RegimePairedDiffMeanUs[regime]:
                                         &f->RxL3RegimePairedDiffMeanUs[regime];
            double *paired_m2=outbound?&f->TxL3RegimePairedDiffM2Us2[regime]:
                                       &f->RxL3RegimePairedDiffM2Us2[regime];
            UINT32 *paired_n=outbound?&f->TxL3RegimePairedDiffSamples[regime]:
                                     &f->RxL3RegimePairedDiffSamples[regime];
            if(npgb_double_valid(paired_d) && *paired_n<0xFFFFFFFFu) {
                double change;
                (*paired_n)++;
                change=paired_d-*paired_mean;
                *paired_mean+=change/(double)(*paired_n);
                *paired_m2+=change*(paired_d-*paired_mean);
                if(!npgb_double_valid(*paired_mean) || !npgb_double_valid(*paired_m2) || *paired_m2<0.0) {
                    *paired_mean=paired_d; *paired_m2=0.0; *paired_n=1u;
                }
            }
            if(outbound) {
                WdnpGameBubbleL3ScoreMeanLoss(base_forecast,(double)actual_us,
                    &f->TxL3RegimeShadowLossEwmaUs[regime],&f->TxL3RegimeShadowLossSamples[regime]);
                WdnpGameBubbleL3ScoreMeanLoss(incumbent_forecast,(double)actual_us,
                    &f->TxL3RegimeIncumbentLossEwmaUs[regime],&f->TxL3RegimeIncumbentLossSamples[regime]);
            } else {
                WdnpGameBubbleL3ScoreMeanLoss(base_forecast,(double)actual_us,
                    &f->RxL3RegimeShadowLossEwmaUs[regime],&f->RxL3RegimeShadowLossSamples[regime]);
                WdnpGameBubbleL3ScoreMeanLoss(incumbent_forecast,(double)actual_us,
                    &f->RxL3RegimeIncumbentLossEwmaUs[regime],&f->RxL3RegimeIncumbentLossSamples[regime]);
            }
        }
    } else {
        if (regime < 4u) {
            if (outbound) {
                f->TxL3RegimeBetterStreak[regime] = 0u;
                f->TxL3RegimeWorseStreak[regime] = 0u;
            } else {
                f->RxL3RegimeBetterStreak[regime] = 0u;
                f->RxL3RegimeWorseStreak[regime] = 0u;
            }
        }
    }
    if(regime<4u && npgb_double_valid(base_forecast) && base_forecast>0.0 &&
       npgb_double_valid(incumbent_forecast) && incumbent_forecast>0.0) {
        double lead=(double)dc->SpinPollLeadUs, timeout=(double)dc->PreemptMissTimeoutUs;
        double se=((double)actual_us+lead<base_forecast)?1.0:0.0;
        double sl=((double)actual_us>base_forecast+timeout)?1.0:0.0;
        double ie=((double)actual_us+lead<incumbent_forecast)?1.0:0.0;
        double il=((double)actual_us>incumbent_forecast+timeout)?1.0:0.0;
        double *sE=outbound?&f->TxL3RegimeShadowEarly[regime]:&f->RxL3RegimeShadowEarly[regime];
        double *sL=outbound?&f->TxL3RegimeShadowLate[regime]:&f->RxL3RegimeShadowLate[regime];
        double *iE=outbound?&f->TxL3RegimeIncumbentEarly[regime]:&f->RxL3RegimeIncumbentEarly[regime];
        double *iL=outbound?&f->TxL3RegimeIncumbentLate[regime]:&f->RxL3RegimeIncumbentLate[regime];
        UINT32 *sn=outbound?&f->TxL3RegimeSafetySamples[regime]:&f->RxL3RegimeSafetySamples[regime];
        if(*sn==0u){*sE=se;*sL=sl;*iE=ie;*iL=il;}
        else {*sE=(1.0-alpha)*(*sE)+alpha*se;*sL=(1.0-alpha)*(*sL)+alpha*sl;
              *iE=(1.0-alpha)*(*iE)+alpha*ie;*iL=(1.0-alpha)*(*iL)+alpha*il;}
        if(*sn<0xFFFFFFFFu)(*sn)++;
    }
    /* Learn serial dependence in L3 shadow residuals only. A positive
     * covariance predicts persistence; a negative covariance predicts
     * reversal. The estimate is updated only after the forecast is scored. */
    if(regime<4u && npgb_double_valid(base_forecast) && base_forecast>0.0) {
        double residual=(double)actual_us-base_forecast;
        double previous=outbound?f->TxL3RegimeResidualPreviousUs[regime]:
                                  f->RxL3RegimeResidualPreviousUs[regime];
        double covariance=outbound?f->TxL3RegimeResidualCovariance[regime]:
                                    f->RxL3RegimeResidualCovariance[regime];
        double variance=outbound?f->TxL3RegimeResidualVariance[regime]:
                                  f->RxL3RegimeResidualVariance[regime];
        UINT32 count=outbound?f->TxL3RegimeResidualSamples[regime]:
                               f->RxL3RegimeResidualSamples[regime];
        const double residual_alpha=0.20;
        if(count==0u) {
            covariance=0.0;
            variance=previous*previous;
        } else {
            covariance=(1.0-residual_alpha)*covariance+
                       residual_alpha*previous*residual;
            variance=(1.0-residual_alpha)*variance+
                     residual_alpha*previous*previous;
        }
        if(!npgb_double_valid(covariance) || !npgb_double_valid(variance) ||
           variance<0.0) {
            covariance=variance=0.0;
            count=0u;
        }
        if(count<0xFFFFFFFFu)count++;
        if(outbound) {
            f->TxL3RegimeResidualPreviousUs[regime]=residual;
            f->TxL3RegimeResidualCovariance[regime]=covariance;
            f->TxL3RegimeResidualVariance[regime]=variance;
            f->TxL3RegimeResidualSamples[regime]=count;
            f->TxL3ResidualPreviousUs=residual;
            f->TxL3ResidualCovariance=covariance;
            f->TxL3ResidualVariance=variance;
            f->TxL3ResidualSamples=count;
        } else {
            f->RxL3RegimeResidualPreviousUs[regime]=residual;
            f->RxL3RegimeResidualCovariance[regime]=covariance;
            f->RxL3RegimeResidualVariance[regime]=variance;
            f->RxL3RegimeResidualSamples[regime]=count;
            f->RxL3ResidualPreviousUs=residual;
            f->RxL3ResidualCovariance=covariance;
            f->RxL3ResidualVariance=variance;
            f->RxL3ResidualSamples=count;
        }
    }
    if(npgb_double_valid(final_forecast) && final_forecast>0.0) {
        if(outbound)
            WdnpGameBubbleL3ScoreMissDirection(final_forecast,(double)actual_us,alpha,
                &f->TxL3FinalEarlyMissRateEwma,&f->TxL3FinalLateMissRateEwma,
                &f->TxL3FinalMissSamples);
        else
            WdnpGameBubbleL3ScoreMissDirection(final_forecast,(double)actual_us,alpha,
                &f->RxL3FinalEarlyMissRateEwma,&f->RxL3FinalLateMissRateEwma,
                &f->RxL3FinalMissSamples);
        /* Quantile calibration remains deliberately inactive by default.
         * The corrected helper is covered by stationary-Gaussian tests, but
         * it is not allowed to move production deadlines until replay proves
         * a repeatable gain over the unshifted base forecast. */
        (void)base_forecast;
        (void)quantile_offset;
        (void)quantile_samples;
    }
    if(outbound) { f->TxL3LastFinalForecastUs=0.0; f->TxL3LastBaseForecastUs=0.0; }
    else { f->RxL3LastFinalForecastUs=0.0; f->RxL3LastBaseForecastUs=0.0; }
    /* Prepare the context for the next forecast, after scoring the old one. */
    (void)npgb_l3_regime(f,outbound,actual_us,dc);
}

/* Contextual inverse-loss weighting with a loss floor and a per-expert cap.
 * It remains useful with only two available predictors and degrades safely
 * to the incumbent ensemble when the online evidence is still sparse. */

static double npgb_l3_cycle_predict(const WDNP_GB_FLOW *f, BOOL outbound,
                                     UINT8 regime, UINT32 min_us, UINT32 max_us)
{
    const WDNP_GB_L3_CYCLE_STATE *cycle;
    if(!f || regime>=4u)return 0.0;
    cycle=outbound?f->TxL3Cycle:f->RxL3Cycle;
    {
        const WDNP_GB_L3_CYCLE_STATE *global=
            outbound?&f->TxL3CycleGlobal:&f->RxL3CycleGlobal;
        double gap=WdnpGameBubbleL3CycleGapPredict(global,min_us,max_us);
        double local,pooled;
        if(gap>0.0)return gap;
        local=WdnpGameBubbleL3CyclePredict(&cycle[regime],min_us,max_us);
        pooled=WdnpGameBubbleL3CyclePredict(global,min_us,max_us);
        if(local<=0.0)return pooled;
        if(pooled>0.0 && global->observations>cycle[regime].observations)
            return pooled;
        return local;
    }
}

static double npgb_l3_predict(WDNP_GAMEBUBBLE *gb, WDNP_GB_FLOW *f,
                                BOOL outbound, BOOL udp,
                                double incumbent, double holt, double fast,
                                double long_pred, double pll, double ar2,
                                double cycle, UINT8 regime,
                                UINT32 min_us, UINT32 max_us)
{
    double candidates[NPGB_L3_EXPERTS], *forecast, *error;
    double (*regime_error)[NPGB_L3_EXPERTS];
    UINT32 *samples, (*regime_samples)[NPGB_L3_EXPERTS];
    double result, shadow = incumbent;
    double paired_mean, paired_stderr=0.0, paired_m2;
    UINT32 paired_samples;
    int using_incumbent, was_using_incumbent;
    UINT32 *better_streak, *worse_streak;
    if (!f) return incumbent;
    /* Keep the pre-L3 incumbent separate: confidence eligibility must not
     * be trained by the candidate whose publication it controls. */
    if(outbound) f->TxL3LastIncumbentForecastUs=incumbent;
    else f->RxL3LastIncumbentForecastUs=incumbent;
    candidates[0]=holt; candidates[1]=fast; candidates[2]=long_pred;
    candidates[3]=pll; candidates[4]=ar2;
    /* Slot 5 is the existing L3 Cycle expert (historically named markov at
     * this call boundary). Keep it independently opt-in and L3-only. */
    candidates[5]=(gb && gb->Cfg && gb->Cfg->GameBubble.L3EnableCycleExpert) ? cycle : 0.0;
    candidates[6]=incumbent;
    forecast=outbound?f->TxL3ForecastUs:f->RxL3ForecastUs;
    error=outbound?f->TxL3ErrorEwmaUs:f->RxL3ErrorEwmaUs;
    samples=outbound?f->TxL3ExpertSamples:f->RxL3ExpertSamples;
    regime_error=outbound?f->TxL3RegimeErrorEwmaUs:f->RxL3RegimeErrorEwmaUs;
    regime_samples=outbound?f->TxL3RegimeExpertSamples:f->RxL3RegimeExpertSamples;
    using_incumbent=outbound?f->TxL3RegimeUsingIncumbent[regime]:
                                f->RxL3RegimeUsingIncumbent[regime];
    was_using_incumbent=using_incumbent;
    better_streak=outbound?&f->TxL3RegimeBetterStreak[regime]:
                           &f->RxL3RegimeBetterStreak[regime];
    worse_streak=outbound?&f->TxL3RegimeWorseStreak[regime]:
                          &f->RxL3RegimeWorseStreak[regime];
    paired_mean=outbound?f->TxL3RegimePairedDiffMeanUs[regime]:
                         f->RxL3RegimePairedDiffMeanUs[regime];
    paired_m2=outbound?f->TxL3RegimePairedDiffM2Us2[regime]:
                       f->RxL3RegimePairedDiffM2Us2[regime];
    paired_samples=outbound?f->TxL3RegimePairedDiffSamples[regime]:
                            f->RxL3RegimePairedDiffSamples[regime];
    if(paired_samples>1u && npgb_double_valid(paired_m2) && paired_m2>=0.0)
        paired_stderr=sqrt((paired_m2/(double)(paired_samples-1u))/(double)paired_samples);
    result=WdnpGameBubbleL3SelectPrediction(candidates,error,samples,
        &regime_error[0][0],&regime_samples[0][0],regime,min_us,max_us,
        forecast,incumbent,
        outbound?f->TxL3RegimeShadowLossEwmaUs[regime]:f->RxL3RegimeShadowLossEwmaUs[regime],
        outbound?f->TxL3RegimeIncumbentLossEwmaUs[regime]:f->RxL3RegimeIncumbentLossEwmaUs[regime],
        outbound?f->TxL3RegimeShadowLossSamples[regime]:f->RxL3RegimeShadowLossSamples[regime],
        outbound?f->TxL3RegimeIncumbentLossSamples[regime]:f->RxL3RegimeIncumbentLossSamples[regime],
        &using_incumbent,better_streak,worse_streak,&shadow,
        outbound?f->TxL3RegimeShadowBetterPackets[regime]:f->RxL3RegimeShadowBetterPackets[regime],
        outbound?f->TxL3RegimeShadowWorsePackets[regime]:f->RxL3RegimeShadowWorsePackets[regime],
        outbound?f->TxL3RegimeShadowEarly[regime]:f->RxL3RegimeShadowEarly[regime],
        outbound?f->TxL3RegimeIncumbentEarly[regime]:f->RxL3RegimeIncumbentEarly[regime],
        outbound?f->TxL3RegimeShadowLate[regime]:f->RxL3RegimeShadowLate[regime],
        outbound?f->TxL3RegimeIncumbentLate[regime]:f->RxL3RegimeIncumbentLate[regime],
        outbound?f->TxL3RegimeSafetySamples[regime]:f->RxL3RegimeSafetySamples[regime],
        paired_mean,paired_stderr,paired_samples,
        (gb && gb->Cfg && gb->Cfg->GameBubble.L3EnableBestExpertOverride) ? 1 : 0);
    /* Apply the online residual-autocorrelation correction to the L3
     * shadow. It can be published only after the existing L3 promotion gate
     * has selected the blend; the incumbent fallback remains untouched. */
    /* Residual autocorrelation is not stationary during transition regime 2;
     * use the raw online blend there and retain correction for other regimes. */
    if(regime!=2u && npgb_double_valid(shadow) && shadow>0.0) {
        double corrected=WdnpGameBubbleL3ResidualCorrection(
            shadow,
            outbound?f->TxL3RegimeResidualPreviousUs[regime]:f->RxL3RegimeResidualPreviousUs[regime],
            outbound?f->TxL3RegimeResidualCovariance[regime]:f->RxL3RegimeResidualCovariance[regime],
            outbound?f->TxL3RegimeResidualVariance[regime]:f->RxL3RegimeResidualVariance[regime],
            outbound?f->TxL3RegimeResidualSamples[regime]:f->RxL3RegimeResidualSamples[regime],
            min_us,max_us);
        /* Do not let a residual estimate move the L3 forecast by more
         * than 1% of its base interval without stronger evidence. */
        if(fabs(corrected-shadow)>fabs(shadow)*0.005) corrected=shadow;
        shadow=corrected;
        if(!using_incumbent)result=corrected;
    }
    /* Optional A1 exception: during the first eight packets after a regime
     * switch, use the existing Fast forecast only while the normal Logic 3
     * promotion gate still selects incumbent fallback. Gate state and shadow
     * evidence are unchanged; the override is direction-specific and opt-in. */
    if(using_incumbent && gb && gb->Cfg &&
       (outbound ? gb->Cfg->GameBubble.OutboundL3UseFastFirst8Fallback :
                   gb->Cfg->GameBubble.InboundL3UseFastFirst8Fallback)) {
        UINT32 age=outbound?f->TxL3RegimeAge:f->RxL3RegimeAge;
        UINT8 has_switch=outbound?f->TxL3HasRegimeSwitch:f->RxL3HasRegimeSwitch;
        if(has_switch && age>0u && age<=8u &&
           npgb_double_valid(fast) && fast>=min_us && fast<=max_us)
            result=fast;
    }
    /* Quantile offset is intentionally disabled: the published interval is
     * the unshifted production blend (or incumbent fallback). */
    if(!was_using_incumbent && using_incumbent && gb && udp) {
        WDNP_GB_AB_COUNTERS *ab=outbound?&gb->TxAB[1]:&gb->RxAB[1];
        InterlockedIncrement64(&ab->L3FallbackToIncumbent);
    }
    if(outbound) {
        f->TxL3LastBaseForecastUs=shadow;
        f->TxL3LastFinalForecastUs=result;
        f->TxL3PendingRegime=regime;
        f->TxL3RegimeUsingIncumbent[regime]=(BOOL)using_incumbent;
        f->TxL3UsingIncumbent=(BOOL)using_incumbent;
        f->TxL3BetterStreak=f->TxL3RegimeBetterStreak[regime];
        f->TxL3WorseStreak=f->TxL3RegimeWorseStreak[regime];
    } else {
        f->RxL3LastBaseForecastUs=shadow;
        f->RxL3LastFinalForecastUs=result;
        f->RxL3PendingRegime=regime;
        f->RxL3RegimeUsingIncumbent[regime]=(BOOL)using_incumbent;
        f->RxL3UsingIncumbent=(BOOL)using_incumbent;
        f->RxL3BetterStreak=f->RxL3RegimeBetterStreak[regime];
        f->RxL3WorseStreak=f->RxL3RegimeWorseStreak[regime];
    }
    return result;
}

/* Caller holds gb->Lock. Keep the max eligible RX prediction error without
 * rebuilding it on every 1ms Tick. */
static VOID npgb_recompute_rx_lead_error_locked(WDNP_GAMEBUBBLE *gb)
{
    UINT32 i, max_idx = 0xFFFFFFFFu;
    double max_error = 0.0;
    if (!gb) return;
    for (i = 0; i < gb->ActiveCount; i++) {
        UINT32 flow_idx = gb->ActiveIndices[i];
        WDNP_GB_FLOW *f = &gb->Flows[flow_idx];
        if (!f->InUse || !gb->Cfg || !gb->Cfg->GameBubble.EnableInbound ||
            f->RxEligibleDeadlineUs == 0 ||
            !npgb_double_valid(f->RxPredErrEwmaUs) ||
            f->RxPredErrEwmaUs < 0.0)
            continue;
        if (f->RxPredErrEwmaUs > max_error) {
            max_error = f->RxPredErrEwmaUs;
            max_idx = flow_idx;
        }
    }
    gb->RxLeadErrorFlowIdx = max_idx;
    gb->RxLeadErrorExactUs = max_error;
    gb->RxLeadErrorCacheValid = TRUE;
    InterlockedExchange64(&gb->RxLeadErrorUs, (LONG64)max_error);
}

static VOID npgb_update_rx_lead_error_for_flow_locked(WDNP_GAMEBUBBLE *gb,
                                                       WDNP_GB_FLOW *f)
{
    UINT32 flow_idx;
    BOOL eligible;
    double value = 0.0;
    if (!gb || !f) return;
    flow_idx = (UINT32)(f - gb->Flows);
    if (!gb->RxLeadErrorCacheValid)
        npgb_recompute_rx_lead_error_locked(gb);
    eligible = f->InUse && gb->Cfg &&
        gb->Cfg->GameBubble.EnableInbound &&
        f->RxEligibleDeadlineUs != 0 &&
        npgb_double_valid(f->RxPredErrEwmaUs) && f->RxPredErrEwmaUs >= 0.0;
    if (eligible) value = f->RxPredErrEwmaUs;

    if (eligible && value > gb->RxLeadErrorExactUs) {
        gb->RxLeadErrorFlowIdx = flow_idx;
        gb->RxLeadErrorExactUs = value;
        gb->RxLeadErrorCacheValid = TRUE;
        InterlockedExchange64(&gb->RxLeadErrorUs, (LONG64)value);
    } else if (gb->RxLeadErrorFlowIdx == flow_idx &&
               (!eligible || value < gb->RxLeadErrorExactUs)) {
        npgb_recompute_rx_lead_error_locked(gb);
    }
}

static VOID npgb_update_compensation_from_cached_errors_locked(
    WDNP_GAMEBUBBLE *gb, UINT64 now_ms)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    BOOL have_tx, have_rx;
    double tx_avg = 0.0, rx_avg = 0.0, avg = 0.0;
    UINT32 in_weight, out_weight;

    if (!gb || !gb->Cfg || now_ms == 0 ||
        now_ms <= gb->LastCompUpdateMs)
        return;
    gc = &gb->Cfg->GameBubble;
    have_tx = gc->EnableOutbound && (gb->TxPredErrContributionCount != 0);
    have_rx = gc->EnableInbound && (gb->RxPredErrContributionCount != 0);
    if (have_tx)
        tx_avg = gb->TxPredErrContributionSumUs /
            (double)gb->TxPredErrContributionCount;
    if (have_rx)
        rx_avg = gb->RxPredErrContributionSumUs /
            (double)gb->RxPredErrContributionCount;
    in_weight = gc->InboundInfluencePercent;
    out_weight = gc->OutboundInfluencePercent;
    if (have_tx && have_rx) {
        UINT32 weight_sum = in_weight + out_weight;
        avg = (weight_sum != 0) ?
            ((rx_avg * (double)in_weight + tx_avg * (double)out_weight) /
             (double)weight_sum) : ((rx_avg + tx_avg) * 0.5);
    } else if (have_rx) {
        avg = rx_avg;
    } else if (have_tx) {
        avg = tx_avg;
    }
    npgb_update_comp_state_locked(gb, avg);
    gb->LastCompUpdateMs = now_ms;
}

/* Maintain the same flow-weighted prediction-error average that Tick
 * previously rebuilt by scanning every active flow. Caller holds gb->Lock. */
static VOID npgb_update_error_contribution_locked(WDNP_GAMEBUBBLE *gb,
                                                   WDNP_GB_FLOW *f,
                                                   BOOL outbound)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    BOOL active;
    double value;

    if (!gb || !f || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    if (outbound) {
        if (f->TxPredErrContributionActive) {
            gb->TxPredErrContributionSumUs -= f->TxPredErrContributionUs;
            if (gb->TxPredErrContributionCount > 0)
                gb->TxPredErrContributionCount--;
        }
        active = gc->EnableOutbound &&
            f->TxSamples >= gc->OutboundPredictionErrorMinSamples &&
            npgb_double_valid(f->TxPredErrEwmaUs);
        value = active ? f->TxPredErrEwmaUs : 0.0;
        f->TxPredErrContributionActive = active;
        f->TxPredErrContributionUs = value;
        if (active) {
            gb->TxPredErrContributionSumUs += value;
            gb->TxPredErrContributionCount++;
        }
        if (gb->TxPredErrContributionCount == 0)
            gb->TxPredErrContributionSumUs = 0.0;
        if (gb->TxPredErrContributionSumUs < 0.0)
            gb->TxPredErrContributionSumUs = 0.0;
    } else {
        if (f->RxPredErrContributionActive) {
            gb->RxPredErrContributionSumUs -= f->RxPredErrContributionUs;
            if (gb->RxPredErrContributionCount > 0)
                gb->RxPredErrContributionCount--;
        }
        active = gc->EnableInbound &&
            f->RxSamples >= gc->InboundPredictionErrorMinSamples &&
            npgb_double_valid(f->RxPredErrEwmaUs);
        value = active ? f->RxPredErrEwmaUs : 0.0;
        f->RxPredErrContributionActive = active;
        f->RxPredErrContributionUs = value;
        if (active) {
            gb->RxPredErrContributionSumUs += value;
            gb->RxPredErrContributionCount++;
        }
        if (gb->RxPredErrContributionCount == 0)
            gb->RxPredErrContributionSumUs = 0.0;
        if (gb->RxPredErrContributionSumUs < 0.0)
            gb->RxPredErrContributionSumUs = 0.0;
    }
}

static VOID npgb_clear_flow_error_contributions_locked(WDNP_GAMEBUBBLE *gb,
                                                        WDNP_GB_FLOW *f)
{
    if (!gb || !f) return;
    if (f->TxPredErrContributionActive) {
        gb->TxPredErrContributionSumUs -= f->TxPredErrContributionUs;
        if (gb->TxPredErrContributionCount > 0)
            gb->TxPredErrContributionCount--;
        f->TxPredErrContributionActive = FALSE;
        f->TxPredErrContributionUs = 0.0;
    }
    if (f->RxPredErrContributionActive) {
        gb->RxPredErrContributionSumUs -= f->RxPredErrContributionUs;
        if (gb->RxPredErrContributionCount > 0)
            gb->RxPredErrContributionCount--;
        f->RxPredErrContributionActive = FALSE;
        f->RxPredErrContributionUs = 0.0;
    }
    if (gb->TxPredErrContributionCount == 0)
        gb->TxPredErrContributionSumUs = 0.0;
    else if (gb->TxPredErrContributionSumUs < 0.0)
        gb->TxPredErrContributionSumUs = 0.0;
    if (gb->RxPredErrContributionCount == 0)
        gb->RxPredErrContributionSumUs = 0.0;
    else if (gb->RxPredErrContributionSumUs < 0.0)
        gb->RxPredErrContributionSumUs = 0.0;
}


static UINT64 npgb_absdiff_u64(UINT64 a, UINT64 b)
{
    return (a >= b) ? (a - b) : (b - a);
}

static VOID npgb_add_u64_sat(UINT64 *value, UINT64 add)
{
    UINT64 max_value = (UINT64)~(UINT64)0;
    if (!value) return;
    if (max_value - *value < add) *value = max_value;
    else *value += add;
}



/* Bayesian model scoring uses the same absolute/relative tolerance convention
 * as prediction calibration, but it is independent of that legacy feature. */
static VOID npgb_bayes_reset(WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!f) return;
    if (outbound) {
        f->TxBayesHoltHits=f->TxBayesHoltTrials=0;
        f->TxBayesFastHits=f->TxBayesFastTrials=0;
        f->TxBayesLongHits=f->TxBayesLongTrials=0;
        f->TxBayesPllHits=f->TxBayesPllTrials=0;
    } else {
        f->RxBayesHoltHits=f->RxBayesHoltTrials=0;
        f->RxBayesFastHits=f->RxBayesFastTrials=0;
        f->RxBayesLongHits=f->RxBayesLongTrials=0;
        f->RxBayesPllHits=f->RxBayesPllTrials=0;
    }
}

static VOID npgb_bayes_score(double predicted_us, double actual_us,
                              UINT32 tolerance_floor_us,
                              UINT32 tolerance_permille,
                              UINT32 *hits, UINT32 *trials)
{
    double tolerance_us, relative_tolerance;
    if (!hits || !trials || !npgb_double_valid(predicted_us) ||
        !npgb_double_valid(actual_us) || predicted_us <= 0.0 || actual_us <= 0.0)
        return;
    tolerance_us=(double)tolerance_floor_us;
    relative_tolerance=predicted_us*(double)tolerance_permille/1000.0;
    if (npgb_double_valid(relative_tolerance) && relative_tolerance>tolerance_us)
        tolerance_us=relative_tolerance;
    if (fabs(actual_us-predicted_us)<=tolerance_us && *hits<0xFFFFFFFFu)
        (*hits)++;
    if (*trials<0xFFFFFFFFu) (*trials)++;
}

/* Beta(1,1) posterior mean for one model's hit probability. */
static double npgb_bayes_weight(UINT32 hits, UINT32 trials, UINT32 min_samples)
{
    if (trials<min_samples) return 0.0;
    return ((double)hits+1.0)/((double)trials+2.0);
}

static double npgb_bayes_predict(double holt_us, double fast_us,
                                  double long_us, double pll_us,
                                  UINT32 holt_hits, UINT32 holt_trials,
                                  UINT32 fast_hits, UINT32 fast_trials,
                                  UINT32 long_hits, UINT32 long_trials,
                                  UINT32 pll_hits, UINT32 pll_trials,
                                  UINT32 min_samples,
                                  BOOL use_long, BOOL use_pll,
                                  UINT32 min_interval_us)
{
    double weights[4], predictions[4], sum_weight=0.0, result=0.0;
    UINT32 i;
    predictions[0]=holt_us; predictions[1]=fast_us;
    predictions[2]=long_us; predictions[3]=pll_us;
    weights[0]=npgb_bayes_weight(holt_hits,holt_trials,min_samples);
    weights[1]=npgb_bayes_weight(fast_hits,fast_trials,min_samples);
    weights[2]=use_long?npgb_bayes_weight(long_hits,long_trials,min_samples):0.0;
    weights[3]=use_pll?npgb_bayes_weight(pll_hits,pll_trials,min_samples):0.0;
    for(i=0;i<4;i++) {
        if(!npgb_double_valid(predictions[i])||predictions[i]<=0.0)
            weights[i]=0.0;
        if(weights[i]>0.0) {
            sum_weight+=weights[i];
            result+=weights[i]*predictions[i];
        }
    }
    if(!npgb_double_valid(sum_weight)||sum_weight<=DBL_MIN) {
        if(npgb_double_valid(holt_us)&&holt_us>0.0) return holt_us;
        return (double)min_interval_us;
    }
    return result/sum_weight;
}

/* Optional absolute-time phase-locked predictor; independent per flow/direction. */
static VOID npgb_phase_pll_clear(WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!f) return;
    if (outbound) {
        f->TxPllPeriodUs = f->TxPllPredIntervalUs = f->TxPllPredErrEwmaUs = 0.0;
        f->TxPllNextArrivalUs = 0;
        f->TxPllSamples = f->TxPllErrSamples = 0;
    } else {
        f->RxPllPeriodUs = f->RxPllPredIntervalUs = f->RxPllPredErrEwmaUs = 0.0;
        f->RxPllNextArrivalUs = 0;
        f->RxPllSamples = f->RxPllErrSamples = 0;
    }
}

static double npgb_phase_pll_update(WDNP_GB_FLOW *f, BOOL outbound,
                                     UINT64 now_us, UINT64 delta_us,
                                     UINT32 min_interval_us, UINT32 max_interval_us,
                                     UINT32 frequency_alpha_permille,
                                     UINT32 phase_alpha_permille,
                                     UINT32 max_correction_us,
                                     double error_alpha)
{
    double *period_us, *pred_interval_us, *pred_err_ewma_us;
    UINT64 *next_arrival_us;
    UINT32 *samples, *err_samples;
    double min_us, max_us, phase_error, correction, next_expected;
    double frequency_alpha, phase_alpha, error, interval;

    if (!f || delta_us == 0 || min_interval_us == 0 ||
        max_interval_us <= min_interval_us) return 0.0;
    if (outbound) {
        period_us=&f->TxPllPeriodUs; pred_interval_us=&f->TxPllPredIntervalUs;
        pred_err_ewma_us=&f->TxPllPredErrEwmaUs; next_arrival_us=&f->TxPllNextArrivalUs;
        samples=&f->TxPllSamples; err_samples=&f->TxPllErrSamples;
    } else {
        period_us=&f->RxPllPeriodUs; pred_interval_us=&f->RxPllPredIntervalUs;
        pred_err_ewma_us=&f->RxPllPredErrEwmaUs; next_arrival_us=&f->RxPllNextArrivalUs;
        samples=&f->RxPllSamples; err_samples=&f->RxPllErrSamples;
    }
    min_us=(double)min_interval_us; max_us=(double)max_interval_us;
    frequency_alpha=(double)frequency_alpha_permille/1000.0;
    phase_alpha=(double)phase_alpha_permille/1000.0;
    if(frequency_alpha<0.001)frequency_alpha=0.001;
    if(frequency_alpha>0.5)frequency_alpha=0.5;
    if(phase_alpha<0.001)phase_alpha=0.001;
    if(phase_alpha>1.0)phase_alpha=1.0;
    if(!npgb_double_valid(error_alpha)||error_alpha<=0.0)error_alpha=0.2;
    if(error_alpha>1.0)error_alpha=1.0;

    if(*samples==0||*next_arrival_us==0||!npgb_double_valid(*period_us)||*period_us<=0.0){
        *period_us=(double)delta_us;
        if(*period_us<min_us)*period_us=min_us;
        if(*period_us>max_us)*period_us=max_us;
        *next_arrival_us=now_us+(UINT64)*period_us;
        *pred_interval_us=*period_us; *pred_err_ewma_us=0.0;
        *samples=1; *err_samples=0;
        return *pred_interval_us;
    }
    if(npgb_double_valid(*pred_interval_us)&&*pred_interval_us>0.0){
        error=fabs((double)delta_us-*pred_interval_us);
        *pred_err_ewma_us=(*err_samples==0)?error:
            ((1.0-error_alpha)* *pred_err_ewma_us+error_alpha*error);
        if(*err_samples<0xFFFFFFFFu)(*err_samples)++;
    }
    phase_error=(double)now_us-(double)*next_arrival_us;
    if(!npgb_double_valid(phase_error)||fabs(phase_error)>(*period_us*2.0)){
        *period_us=(double)delta_us;
        if(*period_us<min_us)*period_us=min_us;
        if(*period_us>max_us)*period_us=max_us;
        *next_arrival_us=now_us+(UINT64)*period_us;
        *pred_interval_us=*period_us; *pred_err_ewma_us=0.0;
        *samples=1; *err_samples=0;
        return *pred_interval_us;
    }
    *period_us+=frequency_alpha*phase_error;
    if(!npgb_double_valid(*period_us)||*period_us<min_us)*period_us=min_us;
    if(*period_us>max_us)*period_us=max_us;
    correction=phase_alpha*phase_error;
    if(correction>(double)max_correction_us)correction=(double)max_correction_us;
    if(correction<-(double)max_correction_us)correction=-(double)max_correction_us;
    if(correction>(*period_us*0.5))correction=*period_us*0.5;
    if(correction<-(*period_us*0.5))correction=-(*period_us*0.5);
    next_expected=(double)*next_arrival_us+*period_us+correction;
    if(!npgb_double_valid(next_expected)||next_expected<=(double)now_us)
        next_expected=(double)now_us+*period_us;
    interval=next_expected-(double)now_us;
    if(interval<min_us)interval=min_us;
    if(interval>max_us)interval=max_us;
    next_expected=(double)now_us+interval;
    if(next_expected>(double)(UINT64)~(UINT64)0)
        next_expected=(double)(UINT64)~(UINT64)0;
    *next_arrival_us=(UINT64)next_expected;
    *pred_interval_us=interval;
    if(*samples<0xFFFFFFFFu)(*samples)++;
    return interval;
}

static VOID npgb_robust_reset(BOOL enabled, WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!enabled || !f) return;

    if (outbound) {
        f->TxRobustHistoryCount = 0;
        f->TxRobustHistoryNext = 0;
    } else {
        f->RxRobustHistoryCount = 0;
        f->RxRobustHistoryNext = 0;
    }
}

static double npgb_median(double *values, UINT32 count)
{
    UINT32 i, j;
    double value;
    if (!values || count == 0 || count > 18) return 0.0;
    for (i = 1; i < count; i++) {
        value = values[i];
        j = i;
        while (j > 0 && values[j - 1] > value) {
            values[j] = values[j - 1];
            j--;
        }
        values[j] = value;
    }
    return (count & 1u) ? values[count / 2u] :
        (values[count / 2u - 1u] + values[count / 2u]) * 0.5;
}

static UINT64 npgb_robust_clip(BOOL enabled, WDNP_GB_FLOW *f,
                                BOOL outbound, UINT64 sample_us,
                                UINT32 window_samples,
                                UINT32 mad_multiplier_permille)
{
    UINT32 *ring;
    UINT8 *count_ptr, *next_ptr;
    UINT32 count, next, i;
    double samples[18], deviations[18], median, mad, radius, filtered;

    if (!enabled || !f || sample_us == 0) return sample_us;
    if (window_samples < 5u) window_samples = 5u;
    if (window_samples > 18u) window_samples = 18u;
    if (mad_multiplier_permille < 1000u) mad_multiplier_permille = 1000u;
    if (mad_multiplier_permille > 10000u) mad_multiplier_permille = 10000u;

    if (outbound) {
        ring = f->TxRobustHistoryUs;
        count_ptr = &f->TxRobustHistoryCount;
        next_ptr = &f->TxRobustHistoryNext;
    } else {
        ring = f->RxRobustHistoryUs;
        count_ptr = &f->RxRobustHistoryCount;
        next_ptr = &f->RxRobustHistoryNext;
    }

    count = (UINT32)*count_ptr;
    next = (UINT32)*next_ptr;
    if (count > window_samples || next >= window_samples) {
        count = 0;
        next = 0;
        *count_ptr = 0;
        *next_ptr = 0;
    }

    filtered = (double)sample_us;
    /* Begin clipping after five prior samples; window controls the max history. */
    if (count >= 5u) {
        for (i = 0; i < count; i++) samples[i] = (double)ring[i];
        median = npgb_median(samples, count);
        for (i = 0; i < count; i++)
            deviations[i] = fabs((double)ring[i] - median);
        mad = npgb_median(deviations, count);

        radius = 1.4826 * mad *
                 (double)mad_multiplier_permille / 1000.0;
        if (radius < median * 0.05) radius = median * 0.05;
        if (radius < 100.0) radius = 100.0;

        if (filtered > median + radius) filtered = median + radius;
        else if (filtered < median - radius) filtered = median - radius;
    }

    /* Always retain the raw, unclipped sample in the bounded ring. */
    ring[next] = (sample_us > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)sample_us;
    next = (next + 1u) % window_samples;
    *next_ptr = (UINT8)next;
    if (count < window_samples) count++;
    *count_ptr = (UINT8)count;

    return (UINT64)filtered;
}
static VOID npgb_holt(double *level, double *trend, double *var,
                       UINT32 *samples, double alpha, double beta,
                       double variance_alpha, UINT64 dt_us)
{
    WdnpGameBubbleHoltStep(level,trend,var,samples,alpha,beta,
                          variance_alpha,dt_us);
}

static UINT32 npgb_conf(double level_us, double var_us,
                         double pred_err_ewma_us, UINT32 pred_errors,
                         UINT32 min_prediction_errors)
{
    return (UINT32)WdnpGameBubbleConfidence(level_us,var_us,
        pred_err_ewma_us,pred_errors,min_prediction_errors);
}

/* Update one direction's confidence tier once per GameBubble Tick. Existing
 * direction-specific Medium/Window thresholds are reused (no new thresholds).
 * Tier: 0=LOW (50%), 1=MEDIUM (75%), 2=HIGH (100%). */
static VOID npgb_update_confidence_lead_state(WDNP_GAMEBUBBLE *gb,
                                               BOOL outbound,
                                               UINT32 confidence_pct)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 required_ticks, desired_tier;
    UINT32 *tier, *pending_tier, *pending_ticks, *scale_permille;

    if (!gb || !gb->Cfg || !gb->Cfg->GameBubble.EnableConfidenceLead) return;
    gc = &gb->Cfg->GameBubble;
    required_ticks = gc->ConfidenceLeadHysteresisTicks;
    if (required_ticks < 1u) required_ticks = 1u;
    if (required_ticks > 20u) required_ticks = 20u;

    desired_tier = WdnpGameBubbleGetConfidenceTierForDirection(
        gb, confidence_pct, outbound);

    if (outbound) {
        tier = &gb->TxConfidenceLeadTier;
        pending_tier = &gb->TxConfidenceLeadPendingTier;
        pending_ticks = &gb->TxConfidenceLeadPendingTicks;
        scale_permille = &gb->TxConfidenceLeadScalePermille;
    } else {
        tier = &gb->RxConfidenceLeadTier;
        pending_tier = &gb->RxConfidenceLeadPendingTier;
        pending_ticks = &gb->RxConfidenceLeadPendingTicks;
        scale_permille = &gb->RxConfidenceLeadScalePermille;
    }

    if (desired_tier == *tier) {
        *pending_tier = desired_tier;
        *pending_ticks = 0;
    } else {
        if (desired_tier != *pending_tier) {
            *pending_tier = desired_tier;
            *pending_ticks = 1u;
        } else if (*pending_ticks < required_ticks) {
            (*pending_ticks)++;
        }
        if (*pending_ticks >= required_ticks) {
            *tier = desired_tier;
            *pending_ticks = 0;
        }
    }

    if (gc->EnableConfidenceLeadTier0Fix) {
        *scale_permille = (*tier == 0u) ? 800u :
                          ((*tier == 1u) ? 900u : 1000u);
    } else {
        *scale_permille = (*tier == 0u) ? 500u :
                          ((*tier == 1u) ? 750u : 1000u);
    }
}

/* Called by the spin query only when enabled; Tick precomputes the scale. */
static UINT32 npgb_apply_confidence_lead_scale(WDNP_GAMEBUBBLE *gb,
                                                UINT32 lead_us,
                                                BOOL outbound)
{
    UINT32 scale_permille, max_lead_us;
    UINT64 adjusted;

    if (!gb || !gb->Cfg || !gb->Cfg->GameBubble.EnableConfidenceLead)
        return lead_us;
    scale_permille = outbound ? gb->TxConfidenceLeadScalePermille :
                                gb->RxConfidenceLeadScalePermille;
    max_lead_us = npgb_get_lead_hard_ceiling_us(&gb->Cfg->GameBubble, outbound);
    if (scale_permille == 0u) scale_permille = 1000u;
    adjusted = ((UINT64)lead_us * (UINT64)scale_permille) / 1000ULL;
    if (adjusted < (UINT64)NPGB_SPIN_LEAD_MIN_US)
        adjusted = (UINT64)NPGB_SPIN_LEAD_MIN_US;
    if (adjusted > (UINT64)max_lead_us)
        adjusted = (UINT64)max_lead_us;
    return (UINT32)adjusted;
}

static VOID npgb_calibration_update(double predicted_us, double actual_us,
                                     const NPGB_DIRECTION_CFG *dc,
                                     double *hit_rate_pct, UINT32 *samples)
{
    if (!dc || !dc->EnablePredictionCalibration) return;
    WdnpGameBubbleCalibrationUpdate(predicted_us,actual_us,
        dc->CalibrationToleranceFloorUs,dc->CalibrationTolerancePermille,
        dc->CalibrationEwmaAlphaPermille,hit_rate_pct,samples);
}

/* Calibration is a conservative ceiling, never a confidence boost. During
 * warm-up the calibrated prediction remains ineligible rather than trusted
 * from an unproven model. */
static UINT32 npgb_apply_calibration_conf(UINT32 confidence,
                                           double hit_rate_pct,
                                           UINT32 samples,
                                           const WDNP_CFG_GAME_BUBBLE *gc,
                                           BOOL outbound)
{
    BOOL enabled;
    UINT32 min_samples;
    if (!gc) return confidence;
    enabled=outbound?gc->OutboundEnablePredictionCalibration:
                     gc->InboundEnablePredictionCalibration;
    min_samples=outbound?gc->OutboundCalibrationMinSamples:
                         gc->InboundCalibrationMinSamples;
    if(!enabled)return confidence;
    return WdnpGameBubbleApplyCalibrationConfidence(confidence,hit_rate_pct,
        samples,min_samples,gc->EnableWilsonConfidenceCalibration,
        gc->CalibrationWilsonMinEffectiveSamples,gc->CalibrationWilsonZPermille,
        outbound?gc->OutboundCalibrationEwmaAlphaPermille:
                 gc->InboundCalibrationEwmaAlphaPermille);
}

/* A confirmed change-point keeps confidence capped until consecutive
 * subsequent intervals agree with the new-regime forecast. */
static VOID npgb_recovery_observe(BOOL enabled, BOOL *active, UINT32 *samples,
                                  double predicted_us, UINT64 actual_us,
                                  const WDNP_CFG_GAME_BUBBLE *gc)
{
    double tolerance, relative;
    if (!enabled || !active || !samples || !gc || !*active) return;
    if (!npgb_double_valid(predicted_us) || predicted_us <= 0.0) {
        *samples = 0;
        return;
    }
    tolerance = (double)gc->RecoveryErrorThresholdUs;
    relative = predicted_us * (double)gc->RecoveryErrorTolerancePermille / 1000.0;
    if (relative > tolerance) tolerance = relative;
    if (fabs((double)actual_us - predicted_us) <= tolerance) {
        if (*samples < 0xFFFFFFFFu) (*samples)++;
        if (*samples >= gc->RecoveryWarmupSamples) *active = FALSE;
    } else {
        *samples = 0;
    }
}

/* Detect a sustained same-direction interval shift using configured
 * relative, sigma, absolute, and consecutive-sample thresholds. Isolated
 * jitter/outliers do not reset the estimator; bursts suppress this detector. */
static BOOL npgb_change_point(double sample_us, double level_us, double var_us,
                               UINT32 *up_count, UINT32 *down_count,
                               const NPGB_DIRECTION_CFG *dc)
{
    if(!dc || !dc->EnableChangePointDetection)return FALSE;
    return (BOOL)WdnpGameBubbleChangePoint(sample_us,level_us,var_us,
        dc->ChangePointMinConsecutiveSamples,
        dc->ChangePointRelativeThresholdPermille,
        dc->ChangePointSigmaMultiplierPermille,
        dc->ChangePointAbsoluteThresholdUs,up_count,down_count);
}

static BOOL npgb_bocpd_change_point(WDNP_GB_FLOW *flow,
    BOOL outbound, UINT32 model_logic, UINT64 now_us, UINT64 actual_us,
    BOOL idle_gap, const WDNP_CFG_GAME_BUBBLE *gc)
{
    WDNP_GB_TECH_BOCPD_STATE *state;
    UINT32 mode;
    double level, variance;
    if (!flow || !gc) return FALSE;
    state = outbound ? &flow->Tech.TxBocpd : &flow->Tech.RxBocpd;
    if (model_logic != 2u && model_logic != 3u) {
        WdnpGameBubbleTechBocpdReset(state);
        return FALSE;
    }
    mode = outbound ? gc->TechBocpdOutboundMode : gc->TechBocpdInboundMode;
    level = outbound ? flow->TxLevelUs : flow->RxLevelUs;
    variance = outbound ? flow->TxVarUs : flow->RxVarUs;
    return (BOOL)WdnpGameBubbleTechBocpdObserve(
        state, mode, now_us, (double)actual_us, level, variance, idle_gap);
}

static UINT64 npgb_prediction_deadline(UINT64 now_us, double interval_us)
{
    return (UINT64)WdnpGameBubblePredictionDeadline(now_us,interval_us);
}

static UINT32 npgb_stable_tick_period(double level_us, double var_us,
                                              UINT32 samples)
{
    double cv, diff, tolerance;
    UINT32 best = 0, i;
    if (samples < NPGB_TICK_MIN_SAMPLES || !npgb_double_valid(level_us) ||
        !npgb_double_valid(var_us) || level_us <= 0.0 || var_us < 0.0)
        return 0;
    cv = sqrt(var_us) / level_us;
    if (!npgb_double_valid(cv) || cv > NPGB_TICK_MAX_CV) return 0;
    for (i = 0; i < (UINT32)(sizeof(NPGB_TICK_PERIODS_US) /
                              sizeof(NPGB_TICK_PERIODS_US[0])); i++) {
        diff = fabs(level_us - (double)NPGB_TICK_PERIODS_US[i]);
        tolerance = (double)NPGB_TICK_PERIODS_US[i] *
                    NPGB_TICK_TOLERANCE_RATIO;
        if (tolerance < NPGB_TICK_MIN_TOLERANCE_US)
            tolerance = NPGB_TICK_MIN_TOLERANCE_US;
        if (diff <= tolerance) {
            best = NPGB_TICK_PERIODS_US[i];
            break;
        }
    }
    return best;
}

/* Select the best recent predictor only after every candidate has enough
 * independent error observations. Returns FALSE to preserve the legacy blend. */
/* Logic 2 Best-of accepts every currently available member of the
 * Holt/Fast/Long/PLL family. Disabled or not-yet-trained candidates do not
 * suppress the independent Best-of expert. The legacy helper above remains
 * unchanged for selectors 0, 1 and 3. */
static BOOL npgb_l2_best_of_recent(const double *predictions, const double *errors,
                                   const UINT32 *samples, UINT32 min_samples,
                                   UINT32 min_interval_us, UINT32 max_interval_us,
                                   double *out_prediction)
{
    UINT32 i, valid = 0u, best = 4u;
    double best_error = DBL_MAX, other_mean = 0.0, result;
    if (!predictions || !errors || !samples || !out_prediction ||
        min_interval_us == 0u || max_interval_us < min_interval_us)
        return FALSE;
    if (min_samples == 0u) min_samples = 1u;
    for (i = 0u; i < 4u; ++i) {
        double p = predictions[i], e = errors[i];
        if (samples[i] < min_samples || !npgb_double_valid(p) ||
            p <= 0.0 || !npgb_double_valid(e) || e < 0.0)
            continue;
        if (p < (double)min_interval_us) p = (double)min_interval_us;
        if (p > (double)max_interval_us) p = (double)max_interval_us;
        if (e < best_error) {
            best_error = e;
            best = i;
        }
        other_mean += p;
        valid++;
    }
    if (valid == 0u || best >= 4u) return FALSE;
    if (valid == 1u) {
        result = predictions[best];
    } else {
        double best_prediction = predictions[best];
        if (best_prediction < (double)min_interval_us)
            best_prediction = (double)min_interval_us;
        if (best_prediction > (double)max_interval_us)
            best_prediction = (double)max_interval_us;
        other_mean = (other_mean - best_prediction) / (double)(valid - 1u);
        result = 0.7 * best_prediction + 0.3 * other_mean;
    }
    if (!npgb_double_valid(result) || result <= 0.0) return FALSE;
    if (result < (double)min_interval_us) result = (double)min_interval_us;
    if (result > (double)max_interval_us) result = (double)max_interval_us;
    *out_prediction = result;
    return TRUE;
}

static BOOL npgb_best_of_recent(double *predictions, const double *errors,
                                const UINT32 *samples, UINT32 min_samples,
                                UINT32 min_interval_us, UINT32 max_interval_us,
                                double *out_prediction)
{
    UINT32 best = 0, i;
    double others_mean = 0.0, result;

    if (!predictions || !errors || !samples || !out_prediction ||
        min_samples == 0 || min_interval_us == 0 ||
        max_interval_us < min_interval_us)
        return FALSE;

    for (i = 0; i < 4; i++) {
        if (samples[i] < min_samples ||
            !npgb_double_valid(predictions[i]) || predictions[i] <= 0.0 ||
            !npgb_double_valid(errors[i]) || errors[i] < 0.0)
            return FALSE;
        if (predictions[i] < (double)min_interval_us)
            predictions[i] = (double)min_interval_us;
        if (predictions[i] > (double)max_interval_us)
            predictions[i] = (double)max_interval_us;
        if (i != 0 && errors[i] < errors[best])
            best = i;
    }

    for (i = 0; i < 4; i++) {
        if (i != best)
            others_mean += predictions[i];
    }
    others_mean /= 3.0;
    result = 0.7 * predictions[best] + 0.3 * others_mean;
    if (!npgb_double_valid(result) || result <= 0.0)
        return FALSE;
    if (result < (double)min_interval_us) result = (double)min_interval_us;
    if (result > (double)max_interval_us) result = (double)max_interval_us;
    *out_prediction = result;
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════════ */
/* ★ Phase 3 — RTT compensation helpers                          */
/* ═══════════════════════════════════════════════════════════════ */

static UINT32 npgb_effective_window_ext(WDNP_GAMEBUBBLE *gb,
                                          double var_us, UINT32 base_window,
                                          BOOL outbound)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    BOOL enabled;
    UINT32 k_permille, floor_us, ceiling_us, out;
    double sigma, jit_win;
    if (!gb || !gb->Cfg) return base_window;
    gc = &gb->Cfg->GameBubble;
    enabled = outbound ? gc->OutboundEnableJitterWindow : gc->InboundEnableJitterWindow;
    k_permille = outbound ? gc->OutboundJitterWindowKPermille : gc->InboundJitterWindowKPermille;
    floor_us = outbound ? gc->OutboundJitterWindowFloorUs : gc->InboundJitterWindowFloorUs;
    ceiling_us = outbound ? gc->OutboundJitterWindowCeilingUs : gc->InboundJitterWindowCeilingUs;
    if (!enabled || !npgb_double_valid(var_us) || var_us < 0.0 || base_window == 0)
        return base_window;
    sigma = sqrt(var_us);
    if (!npgb_double_valid(sigma) || sigma < 0.0) return base_window;
    jit_win = ((double)k_permille / 1000.0) * sigma;
    if (!npgb_double_valid(jit_win)) jit_win = 0.0;
    out = base_window;
    if (jit_win > (double)out) {
        if (jit_win >= (double)ceiling_us)
            out = ceiling_us;
        else
            out = (UINT32)jit_win;
    }
    if (out < floor_us) out = floor_us;
    if (out > ceiling_us) out = ceiling_us;
    return out;
}

static UINT32 npgb_apply_conf_tier_ext(WDNP_GAMEBUBBLE *gb,
                                        UINT32 window_us, UINT32 conf_pct,
                                        BOOL outbound)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 high_pct, medium_pct, medium_mult, ceiling_us;
    if (!gb || !gb->Cfg) return window_us;
    gc = &gb->Cfg->GameBubble;
    high_pct = outbound ? gc->OutboundConfidenceHighThresholdPct : gc->InboundConfidenceHighThresholdPct;
    medium_pct = outbound ? gc->OutboundConfidenceMediumThresholdPct : gc->InboundConfidenceMediumThresholdPct;
    medium_mult = outbound ? gc->OutboundMediumConfidenceWindowMultPermille : gc->InboundMediumConfidenceWindowMultPermille;
    ceiling_us = outbound ? gc->OutboundJitterWindowCeilingUs : gc->InboundJitterWindowCeilingUs;
    if (conf_pct == 0) return window_us;
    if (conf_pct >= high_pct) return window_us;
    if (conf_pct >= medium_pct) {
        UINT64 w = ((UINT64)window_us * (UINT64)medium_mult) / 1000ULL;
        if (w > (UINT64)ceiling_us) w = ceiling_us;
        return (UINT32)w;
    }
    return window_us;
}

/* Called under gb->Lock each Tick. Updates prediction compensation state.
 * Lag correlation is not RTT: TX/RX arrival timestamps are not a matched
 * request/response measurement. */
static VOID npgb_update_comp_state_locked(WDNP_GAMEBUBBLE *gb,
                                           double avg_pred_err_us)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT64 tx_hits, tx_misses, rx_hits, rx_misses;
    UINT64 tx_total, rx_total;
    double tx_hit_rate = 0.0, rx_hit_rate = 0.0, weighted_rate;
    UINT32 in_weight, out_weight, hr;
    BOOL have_tx, have_rx, bad, good;

    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    if (!gc->EnableHighRttCompensation) {
        if (gb->CompensationActive) {
            gb->CompensationActive = FALSE;
            InterlockedIncrement64(&gb->CompensationExits);
        }
        return;
    }

    /* The shared compensation state uses an explicit weighted combination
     * of independent directional outcomes. The predictors/windows themselves
     * remain direction-isolated. */
    tx_hits = (UINT64)InterlockedCompareExchange64(&gb->TxArmedHits, 0, 0);
    tx_misses = (UINT64)InterlockedCompareExchange64(&gb->TxArmedMisses, 0, 0);
    rx_hits = (UINT64)InterlockedCompareExchange64(&gb->RxArmedHits, 0, 0);
    rx_misses = (UINT64)InterlockedCompareExchange64(&gb->RxArmedMisses, 0, 0);
    tx_total = tx_hits + tx_misses;
    rx_total = rx_hits + rx_misses;
    have_tx = (gc->EnableOutbound && tx_total != 0);
    have_rx = (gc->EnableInbound && rx_total != 0);
    if (!have_tx && !have_rx) return;

    if (have_tx) tx_hit_rate = (double)tx_hits / (double)tx_total * 100.0;
    if (have_rx) rx_hit_rate = (double)rx_hits / (double)rx_total * 100.0;
    in_weight = gc->InboundInfluencePercent;
    out_weight = gc->OutboundInfluencePercent;

    if (have_tx && have_rx) {
        UINT32 active_weight = in_weight + out_weight;
        weighted_rate = (active_weight != 0) ?
            ((rx_hit_rate * (double)in_weight +
              tx_hit_rate * (double)out_weight) / (double)active_weight) :
            ((rx_hit_rate + tx_hit_rate) * 0.5);
    } else {
        /* Do not penalize the active direction for the other direction
         * having no eligible observations yet. */
        weighted_rate = have_rx ? rx_hit_rate : tx_hit_rate;
    }
    if (!npgb_double_valid(weighted_rate) || weighted_rate < 0.0)
        weighted_rate = 0.0;
    if (weighted_rate > 100.0) weighted_rate = 100.0;
    hr = (UINT32)weighted_rate;
    gb->LastAggHitRatePct = hr;

    if (avg_pred_err_us < 0.0 || !npgb_double_valid(avg_pred_err_us))
        avg_pred_err_us = 0.0;
    if (avg_pred_err_us > (double)0xFFFFFFFFu)
        gb->LastAggAvgPredErrUs = 0xFFFFFFFFu;
    else
        gb->LastAggAvgPredErrUs = (UINT32)avg_pred_err_us;

    /* RttCompensationThresholdMs is documented as reserved in this INI.
     * Keep it parsed/visible but do not change the existing hit/error state machine. */
    bad  = (hr < gc->HighRttHitRateLowPct) ||
           (avg_pred_err_us > (double)gc->HighRttAggPredErrThresholdUs);
    good = (hr >= gc->HighRttHitRateHighPct) &&
           (avg_pred_err_us < (double)gc->HighRttAggPredErrThresholdUs * 0.5);

    if (!gb->CompensationActive) {
        if (bad) {
            if (++gb->CompensationBadStreak >= gc->HighRttEnterStreak) {
                gb->CompensationActive    = TRUE;
                gb->CompensationBadStreak = 0;
                gb->CompensationGoodStreak= 0;
                InterlockedIncrement64(&gb->CompensationEnters);
                WdxControlLogAt(CC_LOG_INFO,
                    "GB COMP ON: weighted_hr=%u%% IN=%u%% OUT=%u%% avg_err=%.0fus rtt_baseline=%.0fus\n",
                    (unsigned)hr, (unsigned)in_weight, (unsigned)out_weight,
                    avg_pred_err_us, gb->RttBaselineEwmaUs);
            }
        } else {
            gb->CompensationBadStreak = 0;
        }
    } else {
        if (good) {
            if (++gb->CompensationGoodStreak >= gc->HighRttExitStreak) {
                gb->CompensationActive     = FALSE;
                gb->CompensationBadStreak  = 0;
                gb->CompensationGoodStreak = 0;
                InterlockedIncrement64(&gb->CompensationExits);
                WdxControlLogAt(CC_LOG_INFO,
                    "GB COMP OFF: weighted_hr=%u%% avg_err=%.0fus\n",
                    (unsigned)hr, avg_pred_err_us);
            }
        } else {
            gb->CompensationGoodStreak = 0;
        }
    }
}

/* ============================================================ */
/* Execution state                                               */
/* ============================================================ */

#ifndef ES_CONTINUOUS
#define ES_CONTINUOUS         0x80000000u
#endif
#ifndef ES_SYSTEM_REQUIRED
#define ES_SYSTEM_REQUIRED    0x00000001u
#endif

static VOID npgb_set_execution_state(WDNP_GAMEBUBBLE *gb, BOOL need_high)
{
    if (!gb || !gb->Cfg) return;

    /* If the option is switched off during a reload, still release a state
     * previously requested by this same tick thread. */
    if (!gb->Cfg->GameBubble.EnableExecutionState)
        need_high = FALSE;

    if (need_high && !gb->ExecutionStateActive) {
        if (SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED) != 0)
            gb->ExecutionStateActive = TRUE;
    } else if (!need_high && gb->ExecutionStateActive) {
        SetThreadExecutionState(ES_CONTINUOUS);
        gb->ExecutionStateActive = FALSE;
    }
}

/* ============================================================ */
/* Adaptive preempt window                                       */
/* ============================================================ */

static BOOL npgb_adjust_adaptive_window_direction_locked(
    WDNP_GAMEBUBBLE *gb, BOOL outbound, UINT64 now_ms,
    double *hit_rate_out, UINT64 *hits_out, UINT64 *misses_out)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT64 hits, misses, total, interval_hits, interval_misses;
    UINT64 *last_hits, *last_misses, *last_adjust_ms;
    UINT32 *window, min_w, max_w, target, min_observations;
    UINT32 increase_pct, decrease_pct, decrease_margin_pct, adjust_interval_ms;
    UINT32 previous_window;
    double hit_rate;

    if (hit_rate_out) *hit_rate_out = 0.0;
    if (hits_out) *hits_out = 0;
    if (misses_out) *misses_out = 0;
    if (!gb || !gb->Cfg) return FALSE;
    gc = &gb->Cfg->GameBubble;
    if (!gc->EnableAdaptiveWindow ||
        (outbound && !gc->EnableOutbound) ||
        (!outbound && !gc->EnableInbound))
        return FALSE;

    if (outbound) {
        hits = (UINT64)InterlockedCompareExchange64(&gb->TxArmedHits, 0, 0);
        misses = (UINT64)InterlockedCompareExchange64(&gb->TxArmedMisses, 0, 0);
        last_hits = &gb->TxLastAdaptiveHits;
        last_misses = &gb->TxLastAdaptiveMisses;
        last_adjust_ms = &gb->TxLastAdaptiveAdjustMs;
        window = &gb->TxAdaptiveWindowUs;
        min_w = gc->OutboundAdaptiveWindowMinUs;
        max_w = gc->OutboundAdaptiveWindowMaxUs;
        target = gc->OutboundAdaptiveTargetHitRatePct;
        min_observations = gc->OutboundAdaptiveMinObservations;
        increase_pct = gc->OutboundAdaptiveIncreasePct;
        decrease_pct = gc->OutboundAdaptiveDecreasePct;
        decrease_margin_pct = gc->OutboundAdaptiveDecreaseMarginPct;
        adjust_interval_ms = gc->OutboundAdaptiveAdjustIntervalMs;
    } else {
        hits = (UINT64)InterlockedCompareExchange64(&gb->RxArmedHits, 0, 0);
        misses = (UINT64)InterlockedCompareExchange64(&gb->RxArmedMisses, 0, 0);
        last_hits = &gb->RxLastAdaptiveHits;
        last_misses = &gb->RxLastAdaptiveMisses;
        last_adjust_ms = &gb->RxLastAdaptiveAdjustMs;
        window = &gb->RxAdaptiveWindowUs;
        min_w = gc->InboundAdaptiveWindowMinUs;
        max_w = gc->InboundAdaptiveWindowMaxUs;
        target = gc->InboundAdaptiveTargetHitRatePct;
        min_observations = gc->InboundAdaptiveMinObservations;
        increase_pct = gc->InboundAdaptiveIncreasePct;
        decrease_pct = gc->InboundAdaptiveDecreasePct;
        decrease_margin_pct = gc->InboundAdaptiveDecreaseMarginPct;
        adjust_interval_ms = gc->InboundAdaptiveAdjustIntervalMs;
    }

    if (*last_adjust_ms != 0) {
        if (now_ms < *last_adjust_ms) {
            *last_adjust_ms = now_ms;
            return FALSE;
        }
        if (now_ms - *last_adjust_ms < (UINT64)adjust_interval_ms)
            return FALSE;
    }

    interval_hits = (hits >= *last_hits) ? (hits - *last_hits) : hits;
    interval_misses = (misses >= *last_misses) ? (misses - *last_misses) : misses;
    total = ((UINT64)~(UINT64)0 - interval_hits < interval_misses) ?
            (UINT64)~(UINT64)0 : interval_hits + interval_misses;

    /* Keep hit/miss baselines until enough observations exist, but retain
     * the interval gate so a low-traffic flow does not run this every Tick. */
    if (total < (UINT64)min_observations) {
        *last_adjust_ms = now_ms;
        return FALSE;
    }
    *last_hits = hits;
    *last_misses = misses;
    *last_adjust_ms = now_ms;
    hit_rate = (double)interval_hits / (double)total * 100.0;
    previous_window = *window;

    if (hit_rate < (double)target) {
        UINT64 next = (UINT64)*window +
                      (((UINT64)*window * increase_pct) / 100ULL);
        if (next > (UINT64)max_w) next = max_w;
        *window = (UINT32)next;
    } else if (hit_rate > (double)target + (double)decrease_margin_pct) {
        UINT64 decrease = ((UINT64)*window * decrease_pct) / 100ULL;
        UINT64 next = ((UINT64)*window > decrease) ?
                      ((UINT64)*window - decrease) : 0ULL;
        if (next < (UINT64)min_w) next = min_w;
        *window = (UINT32)next;
    }

    /* Legacy aggregate diagnostic reports the larger active directional window. */
    gb->AdaptiveWindowUs = (gb->TxAdaptiveWindowUs > gb->RxAdaptiveWindowUs) ?
                           gb->TxAdaptiveWindowUs : gb->RxAdaptiveWindowUs;
    if (*window != previous_window) {
        if (hit_rate_out) *hit_rate_out = hit_rate;
        if (hits_out) *hits_out = interval_hits;
        if (misses_out) *misses_out = interval_misses;
        return TRUE;
    }
    return FALSE;
}

/* ============================================================ */
/* Aggregate stats (unchanged, CAS-safe)                         */
/* ============================================================ */

static VOID npgb_update_aggregate(WDNP_CORE *core,
                                   volatile LONG64 *iv_ewma,
                                   volatile LONG64 *jit_ewma,
                                   volatile LONG64 *sum_us,
                                   volatile LONG64 *samples,
                                   volatile LONG64 *max_us,
                                   UINT64 delta,
                                   UINT32 iv_pm,
                                   UINT32 jit_pm)
{
    UINT64 prev, new_val, dev;
    LONG64 seen;

    if (!core || !iv_ewma) return;

    do {
        seen = InterlockedCompareExchange64(iv_ewma, 0, 0);
        prev = (UINT64)seen;
        dev = (prev == 0) ? 0 :
              ((delta > prev) ? delta - prev : prev - delta);
        new_val = (prev == 0) ? delta :
                  (((UINT64)iv_pm * delta +
                    (1000ULL - iv_pm) * prev + 500ULL) / 1000ULL);
    } while (InterlockedCompareExchange64(iv_ewma,
                                           (LONG64)new_val,
                                           seen) != seen);

    if (jit_ewma && dev > 0) {
        UINT64 prev_j, new_j;
        do {
            seen   = InterlockedCompareExchange64(jit_ewma, 0, 0);
            prev_j = (UINT64)seen;
            new_j = (prev_j == 0) ? dev :
                    (((UINT64)jit_pm * dev +
                      (1000ULL - jit_pm) * prev_j + 500ULL) / 1000ULL);
        } while (InterlockedCompareExchange64(jit_ewma,
                                               (LONG64)new_j,
                                               seen) != seen);
    }

    if (sum_us)   InterlockedExchangeAdd64(sum_us, (LONG64)delta);
    if (samples)  InterlockedIncrement64(samples);

    if (max_us) {
        do {
            seen = InterlockedCompareExchange64(max_us, 0, 0);
            if ((UINT64)seen >= delta) break;
        } while (InterlockedCompareExchange64(max_us,
                                               (LONG64)delta,
                                               seen) != seen);
    }
}

/* Rotate the capture every ten minutes. Training runs only after the old
 * trace has been sealed, and always on this background thread. */
static DWORD WINAPI npgb_training_worker(LPVOID context)
{
    WDNP_GAMEBUBBLE *gb = (WDNP_GAMEBUBBLE *)context;
    HANDLE stop_event;
    BOOL startup_pass = TRUE;
    if (!gb || !gb->TrainingStopEvent) return 1u;
    stop_event = gb->TrainingStopEvent;
    for (;;) {
        DWORD interval_ms = gb->Cfg && gb->Cfg->GameBubble.PatternMemoryTrainingIntervalSeconds
            ? gb->Cfg->GameBubble.PatternMemoryTrainingIntervalSeconds * 1000u
            : 600000u;
        DWORD wait;
        if (startup_pass) {
            wait = WaitForSingleObject(stop_event, 0u);
            if (wait == WAIT_OBJECT_0) break;
            wait = WAIT_TIMEOUT;
        } else {
            wait = WaitForSingleObject(stop_event, interval_ms);
        }
        startup_pass = FALSE;
        WDNP_GB_TRACE *replacement, *completed;
        WCHAR trace_directory[MAX_PATH], active_trace_path[MAX_PATH];
        if (wait == WAIT_OBJECT_0) break;
        if (wait != WAIT_TIMEOUT) break;
        if (!gb->Cfg || !gb->Cfg->GameBubble.TrafficTraceEnabled ||
            !gb->PatternMemory) continue;
        replacement = WdnpGbTraceStart(&gb->Cfg->GameBubble);
        if (!replacement) {
            WdxControlLogAt(CC_LOG_ERROR,
                "[GameBubble Memory] 10-minute trace rotation failed; current capture retained for retry.\n");
            continue;
        }
        EnterCriticalSection(&gb->Lock);
        completed = gb->TrafficTrace;
        gb->TrafficTrace = replacement;
        LeaveCriticalSection(&gb->Lock);
        active_trace_path[0] = L'\0';
        (void)WdnpGbTraceGetPath(replacement, active_trace_path, MAX_PATH);
        trace_directory[0] = L'\0';
        if (completed) {
            (void)WdnpGbTraceGetDirectory(completed, trace_directory, MAX_PATH);
            WdnpGbTraceStop(completed);
        }
        if (trace_directory[0] && gb->PatternMemory)
            (void)WdnpGbMemoryTrainFromTraceDirectoryEx2(
                gb->PatternMemory, trace_directory,
                (gb->Cfg && gb->Cfg->GameBubble.PatternMemoryTrainingTimeoutSeconds
                    ? gb->Cfg->GameBubble.PatternMemoryTrainingTimeoutSeconds
                    : 300u) * 1000u, stop_event,
                active_trace_path[0] ? active_trace_path : NULL);
    }
    return 0u;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpGameBubbleInit(WDNP_GAMEBUBBLE *gb, WDNP_CONFIG *cfg)
{
    if (!gb || !cfg) return FALSE;
    WdnpZero(gb, sizeof(*gb));
    InterlockedExchange64(&gb->RxLeadErrorUs, 0);
    gb->RxLeadErrorExactUs = 0.0;
    gb->RxLeadErrorFlowIdx = 0xFFFFFFFFu;
    gb->RxLeadErrorCacheValid = FALSE;
    InterlockedExchange(&gb->TxAdaptiveSpinDurationUs,
        (LONG)cfg->GameBubble.SpinPollDurationMinUs);
    InterlockedExchange(&gb->RxAdaptiveSpinDurationUs,
        (LONG)cfg->GameBubble.SpinPollDurationMinUs);
    InterlockedExchange64(&gb->TxTailErrorP90Us, 0);
    InterlockedExchange64(&gb->RxTailErrorP90Us, 0);
    if (!cfg->GameBubble.EnableInboundSpinPollWasSet) {
        cfg->GameBubble.EnableInboundSpinPoll = cfg->GameBubble.EnableInbound ? TRUE : FALSE;
        WdxControlLogAt(CC_LOG_INFO,
            "GB config: EnableInboundSpinPoll missing; defaulted to EnableInbound=%d\n",
            (int)cfg->GameBubble.EnableInbound);
    }
    if (!cfg->GameBubble.EnableOutboundSpinPollWasSet) {
        cfg->GameBubble.EnableOutboundSpinPoll = cfg->GameBubble.EnableOutbound ? TRUE : FALSE;
        WdxControlLogAt(CC_LOG_INFO,
            "GB config: EnableOutboundSpinPoll missing; defaulted to EnableOutbound=%d\n",
            (int)cfg->GameBubble.EnableOutbound);
    }
    if (!cfg->GameBubble.EnablePredictiveTimerWasSet) {
        cfg->GameBubble.EnablePredictiveTimer = cfg->GameBubble.Enabled ? TRUE : FALSE;
        WdxControlLogAt(CC_LOG_INFO,
            "GB config: EnablePredictiveTimer missing; defaulted to Enabled=%d\n",
            (int)cfg->GameBubble.Enabled);
    }
    gb->Cfg = cfg;
    gb->InboundRuntimeEnabled = cfg->GameBubble.EnableInbound ? TRUE : FALSE;
    gb->OutboundRuntimeEnabled = cfg->GameBubble.EnableOutbound ? TRUE : FALSE;
    gb->RxConfidenceLeadTier = gb->TxConfidenceLeadTier = 2u;
    gb->RxConfidenceLeadPendingTier = gb->TxConfidenceLeadPendingTier = 2u;
    gb->RxConfidenceLeadScalePermille = gb->TxConfidenceLeadScalePermille = 1000u;
    if ((WDNP_GB_BUCKETS & (WDNP_GB_BUCKETS - 1)) != 0) return FALSE;
    gb->CurrentTimerPeriod = 0;

    gb->TxAdaptiveWindowUs = cfg->GameBubble.OutboundPreemptWindowUs;
    if (gb->TxAdaptiveWindowUs < cfg->GameBubble.OutboundAdaptiveWindowMinUs)
        gb->TxAdaptiveWindowUs = cfg->GameBubble.OutboundAdaptiveWindowMinUs;
    if (gb->TxAdaptiveWindowUs > cfg->GameBubble.OutboundAdaptiveWindowMaxUs)
        gb->TxAdaptiveWindowUs = cfg->GameBubble.OutboundAdaptiveWindowMaxUs;
    gb->RxAdaptiveWindowUs = cfg->GameBubble.InboundPreemptWindowUs;
    if (gb->RxAdaptiveWindowUs < cfg->GameBubble.InboundAdaptiveWindowMinUs)
        gb->RxAdaptiveWindowUs = cfg->GameBubble.InboundAdaptiveWindowMinUs;
    if (gb->RxAdaptiveWindowUs > cfg->GameBubble.InboundAdaptiveWindowMaxUs)
        gb->RxAdaptiveWindowUs = cfg->GameBubble.InboundAdaptiveWindowMaxUs;
    gb->AdaptiveWindowUs = (gb->TxAdaptiveWindowUs > gb->RxAdaptiveWindowUs) ?
                           gb->TxAdaptiveWindowUs : gb->RxAdaptiveWindowUs;
    gb->LastAdaptiveAdjustMs = 0;
    gb->LastAdjustTickMs = 0;
    gb->TxLastAdaptiveAdjustMs = gb->RxLastAdaptiveAdjustMs = 0;
    gb->TxLastAdaptiveHits = gb->TxLastAdaptiveMisses = 0;
    gb->RxLastAdaptiveHits = gb->RxLastAdaptiveMisses = 0;

    InitializeCriticalSection(&gb->Lock);

    if (cfg->GameBubble.EnableVirtualLock) {
        if (VirtualLock(gb, sizeof(*gb))) {
            gb->VirtuallyLocked = TRUE;
            WdxControlLogAt(CC_LOG_INFO,
                "GB VirtualLock OK (%zu bytes locked)\n",
                sizeof(*gb));
        } else {
            WdxControlLogAt(CC_LOG_ERROR,
                "GB VirtualLock FAILED (err=%lu) — "
                "page faults may occur during spin. "
                "Grant SeLockMemoryPrivilege or disable EnableVirtualLock.\n",
                GetLastError());
        }
    }

    npgb_resolve_nt_timer();

    WdxControlLogAt(CC_LOG_INFO,
        "[GameBubble startup] trace=%u trace_dir='%s' memory_in=%u memory_out=%u db='%s'\n",
        (unsigned)cfg->GameBubble.TrafficTraceEnabled,
        cfg->GameBubble.TrafficTraceDirectory,
        (unsigned)cfg->GameBubble.PatternMemoryInboundMode,
        (unsigned)cfg->GameBubble.PatternMemoryOutboundMode,
        cfg->GameBubble.PatternMemoryDatabasePath);

    /* Initialize the database path first. Its parent directory may also
     * be the configured trace directory, so the trace writer must not race
     * first-run directory creation. A missing model is a valid fail-closed
     * sentinel on disk and remains non-predictive until training succeeds. */
    gb->PatternMemory = WdnpGbMemoryStart(
        cfg->GameBubble.PatternMemoryDatabasePath,
        cfg->GameBubble.PatternMemoryInboundMode,
        cfg->GameBubble.PatternMemoryOutboundMode,
        cfg->GameBubble.PatternMemoryGapSplitUs,
        cfg->GameBubble.PatternMemoryMinBursts,
        cfg->GameBubble.PatternMemoryMinSessions,
        cfg->GameBubble.PatternMemoryMaxCvPermille,
        cfg->GameBubble.PatternMemoryDecayPermille);
    if (!gb->PatternMemory)
        WdxControlLogAt(CC_LOG_ERROR,
            "GameBubble database initialization failed (in=%u out=%u err=%lu); prediction remains fail-closed.\n",
            (unsigned)cfg->GameBubble.PatternMemoryInboundMode,
            (unsigned)cfg->GameBubble.PatternMemoryOutboundMode,
            (unsigned long)GetLastError());

    /* Start capture only after database-path initialization has had a chance
     * to create the shared first-run directory. */
    if (cfg->GameBubble.TrafficTraceEnabled) {
        gb->TrafficTrace = WdnpGbTraceStart(&cfg->GameBubble);
        if (!gb->TrafficTrace)
            WdxControlLogAt(CC_LOG_ERROR,
                "GameBubble trace requested but could not be started; prediction remains unchanged.\n");
    }

    if (gb->TrafficTrace && gb->PatternMemory) {
        gb->TrainingStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (gb->TrainingStopEvent)
            gb->TrainingThread = CreateThread(NULL, 0, npgb_training_worker,
                                               gb, 0, NULL);
        if (!gb->TrainingThread) {
            WdxControlLogAt(CC_LOG_ERROR,
                "[GameBubble Memory] periodic trainer worker could not start; shutdown training remains available.\n");
            if (gb->TrainingStopEvent) {
                CloseHandle(gb->TrainingStopEvent);
                gb->TrainingStopEvent = NULL;
            }
        } else {
            SetThreadPriority(gb->TrainingThread, THREAD_PRIORITY_BELOW_NORMAL);
        }
    }

    WdxControlLogAt(CC_LOG_INFO,
        "GB init: predictive timer "
        "(window=%uus grace=%ums conf>=%u%% | "
        "spin_poll=%s exec_state=%s adaptive=%s virtlock=%s)\n",
        (unsigned)cfg->GameBubble.PreemptWindowUs,
        (unsigned)cfg->GameBubble.PreemptGraceMs,
        (unsigned)cfg->GameBubble.MinConfidencePct,
        cfg->GameBubble.EnableSpinPollApi    ? "on" : "off",
        cfg->GameBubble.EnableExecutionState ? "on" : "off",
        cfg->GameBubble.EnableAdaptiveWindow ? "on" : "off",
        cfg->GameBubble.EnableVirtualLock    ? "on" : "off");
    return TRUE;
}

VOID WdnpGameBubbleDestroy(WDNP_GAMEBUBBLE *gb)
{
    WCHAR completed_trace_directory[MAX_PATH];
    completed_trace_directory[0] = L'\0';
    if (!gb) return;
    /* Stop and join periodic work before touching trace or memory ownership. */
    if (gb->TrainingStopEvent) SetEvent(gb->TrainingStopEvent);
    if (gb->TrainingThread) {
        WaitForSingleObject(gb->TrainingThread, INFINITE);
        CloseHandle(gb->TrainingThread);
        gb->TrainingThread = NULL;
    }
    if (gb->TrainingStopEvent) {
        CloseHandle(gb->TrainingStopEvent);
        gb->TrainingStopEvent = NULL;
    }
    /* Finalize GBTR first: the trainer must never read an open/incomplete trace. */
    if (gb->TrafficTrace) {
        (void)WdnpGbTraceGetDirectory(gb->TrafficTrace,
            completed_trace_directory, MAX_PATH);
        WdnpGbTraceStop(gb->TrafficTrace);
        gb->TrafficTrace = NULL;
    }
    /* Train only from closed sessions, outside the packet path. Existing GBPM
     * is preserved by the builder unless a validated eligible model is ready. */
    if (gb->PatternMemory && completed_trace_directory[0])
        (void)WdnpGbMemoryTrainFromTraceDirectoryEx(
            gb->PatternMemory, completed_trace_directory, 5000u, NULL);
    if (gb->PatternMemory) {
        WdnpGbMemoryStop(gb->PatternMemory);
        gb->PatternMemory = NULL;
    }
    if (gb->ExecutionStateActive) {
        SetThreadExecutionState(ES_CONTINUOUS);
        gb->ExecutionStateActive = FALSE;
    }
    if (gb->CurrentTimerPeriod > 0) {
        timeEndPeriod((UINT)gb->CurrentTimerPeriod);
        gb->CurrentTimerPeriod = 0;
    }
    npgb_apply_nt_timer(gb, FALSE);
    DeleteCriticalSection(&gb->Lock);
    if (gb->VirtuallyLocked) {
        VirtualUnlock(gb, sizeof(*gb));
        gb->VirtuallyLocked = FALSE;
    }
}

/* ============================================================ */
/* Per-packet                                                    */
/* ============================================================ */

static VOID npgb_atomic_min_deadline(volatile LONG64 *target, UINT64 value)
{
    LONG64 current;
    if (!target || value == 0) return;
    current = InterlockedCompareExchange64(target, 0, 0);
    while (current == 0 || value < (UINT64)current) {
        LONG64 observed = InterlockedCompareExchange64(
            target, (LONG64)value, current);
        if (observed == current) break;
        current = observed;
    }
}

/* Cache per-flow confidence, eligible deadline and final spin window on
 * the packet path. Tick consumes this snapshot for expiry/arming/timer work;
 * aggregate compensation remains tick-owned. Caller holds gb->Lock. */




/* Rebuild all published minima from the per-flow source of truth.
 * Caller holds gb->Lock. The atomic-min fast publication below can only
 * move a deadline earlier; when its current minimum moves later or vanishes,
 * this scan removes the obsolete minimum without leaving stale spin targets. */
static VOID npgb_recompute_deadline_caches_locked(WDNP_GAMEBUBBLE *gb)
{
    UINT64 earliest = 0, earliest_tx = 0, earliest_rx = 0;
    UINT32 earliest_idx = 0xFFFFFFFFu;
    UINT32 i, active_count;

    if (!gb) return;
    active_count = gb->ActiveCount;
    if (active_count > WDNP_GB_BUCKETS)
        active_count = WDNP_GB_BUCKETS;

    for (i = 0; i < active_count; i++) {
        UINT32 flow_idx = gb->ActiveIndices[i];
        const WDNP_GB_FLOW *flow;
        UINT64 tx_deadline, rx_deadline;

        if (flow_idx >= WDNP_GB_BUCKETS) continue;
        flow = &gb->Flows[flow_idx];
        if (!flow->InUse) continue;

        tx_deadline = flow->TxEligibleDeadlineUs;
        rx_deadline = flow->RxEligibleDeadlineUs;

        if (tx_deadline != 0) {
            if (earliest_tx == 0 || tx_deadline < earliest_tx)
                earliest_tx = tx_deadline;
            if (earliest == 0 || tx_deadline < earliest) {
                earliest = tx_deadline;
                earliest_idx = flow_idx;
            }
        }
        if (rx_deadline != 0) {
            if (earliest_rx == 0 || rx_deadline < earliest_rx)
                earliest_rx = rx_deadline;
            if (earliest == 0 || rx_deadline < earliest) {
                earliest = rx_deadline;
                earliest_idx = flow_idx;
            }
        }
    }

    InterlockedExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs,
                          (LONG64)earliest_tx);
    InterlockedExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs,
                          (LONG64)earliest_rx);
    InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs,
                          (LONG64)earliest);
    gb->EarliestFlowIdx = earliest_idx;
}

/* Publish a changed per-flow deadline. A newly earlier deadline is cheap to
 * publish with atomic-min. If the old deadline owned either cached minimum
 * and moves later/disappears, recompute from active flows to remove it. */
static VOID npgb_publish_flow_deadline_locked(WDNP_GAMEBUBBLE *gb,
                                               WDNP_GB_FLOW *f,
                                               BOOL outbound,
                                               UINT64 old_deadline,
                                               UINT64 new_deadline)
{
    volatile LONG64 *directional_cache;
    UINT64 cached_directional, cached_combined;

    if (!gb || !f) return;
    directional_cache = outbound ?
        (volatile LONG64 *)&gb->TxEarliestNextArrivalUs :
        (volatile LONG64 *)&gb->RxEarliestNextArrivalUs;

    if (new_deadline != 0) {
        if (outbound)
            InterlockedIncrement64(&gb->TxDeadlinePublishCount);
        else
            InterlockedIncrement64(&gb->RxDeadlinePublishCount);
        npgb_atomic_min_deadline(directional_cache, new_deadline);
        npgb_atomic_min_deadline(
            (volatile LONG64 *)&gb->EarliestNextArrivalUs, new_deadline);
    }

    if (old_deadline == 0 ||
        (new_deadline != 0 && new_deadline <= old_deadline))
        return;

    cached_directional = (UINT64)InterlockedCompareExchange64(
        directional_cache, 0, 0);
    cached_combined = (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&gb->EarliestNextArrivalUs, 0, 0);

    if (old_deadline == cached_directional ||
        old_deadline == cached_combined)
        npgb_recompute_deadline_caches_locked(gb);
}

/* Directional online model selector. It compares only models with enough
 * walk-forward error observations; a challenger must beat the active model
 * by the configured margin for N consecutive packet updates. */
static VOID npgb_adaptive_model_select(WDNP_GB_FLOW *f,
                                        const WDNP_CFG_GAME_BUBBLE *gc,
                                        BOOL outbound, double *prediction,
                                        UINT32 min_interval_us,
                                        UINT32 max_interval_us,
                                        BOOL enabled)
{
    double pred[4], err[4], threshold;
    UINT32 samples[4], best = 0xFFFFFFFFu, i, *streak;
    UINT8 *selected, *challenger;
    if (!f || !gc || !prediction || !enabled)
        return;
    if (outbound) {
        pred[0]=f->TxHoltPredIntervalUs; pred[1]=f->TxFastPredIntervalUs;
        pred[2]=f->TxLongPredIntervalUs; pred[3]=f->TxPllPredIntervalUs;
        err[0]=f->TxHoltPredErrEwmaUs; err[1]=f->TxFastPredErrEwmaUs;
        err[2]=f->TxLongPredErrEwmaUs; err[3]=f->TxPllPredErrEwmaUs;
        samples[0]=f->TxHoltErrSamples; samples[1]=f->TxFastErrSamples;
        samples[2]=(f->TxLongSamples<f->TxLongErrSamples)?f->TxLongSamples:f->TxLongErrSamples;
        samples[3]=(f->TxPllSamples<f->TxPllErrSamples)?f->TxPllSamples:f->TxPllErrSamples;
        selected=&f->TxSelectedModel; challenger=&f->TxChallengerModel;
        streak=&f->TxChallengerStreak;
    } else {
        pred[0]=f->RxHoltPredIntervalUs; pred[1]=f->RxFastPredIntervalUs;
        pred[2]=f->RxLongPredIntervalUs; pred[3]=f->RxPllPredIntervalUs;
        err[0]=f->RxHoltPredErrEwmaUs; err[1]=f->RxFastPredErrEwmaUs;
        err[2]=f->RxLongPredErrEwmaUs; err[3]=f->RxPllPredErrEwmaUs;
        samples[0]=f->RxHoltErrSamples; samples[1]=f->RxFastErrSamples;
        samples[2]=(f->RxLongSamples<f->RxLongErrSamples)?f->RxLongSamples:f->RxLongErrSamples;
        samples[3]=(f->RxPllSamples<f->RxPllErrSamples)?f->RxPllSamples:f->RxPllErrSamples;
        selected=&f->RxSelectedModel; challenger=&f->RxChallengerModel;
        streak=&f->RxChallengerStreak;
    }
    for (i=0;i<4;i++) {
        if (samples[i] < gc->ModelSelectionMinSamples ||
            !npgb_double_valid(err[i]) || err[i] < 0.0 ||
            !npgb_double_valid(pred[i]) || pred[i] <= 0.0)
            continue;
        if (best==0xFFFFFFFFu || err[i] < err[best]) best=i;
    }
    if (best==0xFFFFFFFFu) return;
    if (*selected > 3u || samples[*selected] < gc->ModelSelectionMinSamples ||
        !npgb_double_valid(err[*selected])) {
        *selected=(UINT8)best;
        *challenger=(UINT8)best;
        *streak=0;
    } else if (best != *selected) {
        threshold = err[*selected] *
            (1000.0-(double)gc->ModelSelectionMinImprovementPermille)/1000.0;
        if (err[best] < threshold) {
            if (*challenger != (UINT8)best) {
                *challenger=(UINT8)best; *streak=1u;
            } else if (*streak < 0xFFFFFFFFu) (*streak)++;
            if (*streak >= gc->ModelSelectionHysteresisSamples) {
                *selected=(UINT8)best; *streak=0;
            }
        } else {
            *challenger=*selected; *streak=0;
        }
    } else {
        *challenger=*selected; *streak=0;
    }
    if (*selected < 4u && npgb_double_valid(pred[*selected]) && pred[*selected] > 0.0) {
        *prediction=pred[*selected];
        if (*prediction < (double)min_interval_us) *prediction=(double)min_interval_us;
        if (*prediction > (double)max_interval_us) *prediction=(double)max_interval_us;
    }
}

/* Update and validate the cross-direction interval correlation model.
 * Pairing is bounded by the configured timestamp skew and all state is per flow. */
static VOID npgb_lag_pattern_observe(WDNP_GB_FLOW *f,
                                      const WDNP_CFG_GAME_BUBBLE *gc,
                                      UINT64 now_us, UINT64 rx_interval_us,
                                      UINT32 min_interval_us,
                                      UINT32 max_interval_us)
{
    double alpha, x, y, vx, vy, cov, corr, slope, prediction;
    if (!f || !gc || !gc->EnableLagPatternCorrelation) return;
    if (f->LagPatternPredIntervalUs > 0.0 &&
        npgb_double_valid(f->LagPatternPredIntervalUs)) {
        double error = fabs((double)rx_interval_us - f->LagPatternPredIntervalUs);
        alpha = (double)gc->LagPatternErrorAlphaPermille / 1000.0;
        if (alpha < 0.0) alpha = 0.0;
        if (alpha > 1.5) alpha = 1.5;
        if (f->LagPatternErrorSamples == 0)
            f->LagPatternPredErrorEwmaUs = error;
        else
            f->LagPatternPredErrorEwmaUs =
                (1.0-alpha)*f->LagPatternPredErrorEwmaUs + alpha*error;
        if (f->LagPatternErrorSamples < 0xFFFFFFFFu)
            f->LagPatternErrorSamples++;
    }
    if (f->TxLastIntervalUs == 0 || f->TxIntervalObservedAtUs == 0 ||
        now_us < f->TxIntervalObservedAtUs ||
        now_us - f->TxIntervalObservedAtUs > gc->LagPatternMaxPairSkewUs)
        return;
    x = (double)f->TxLastIntervalUs;
    y = (double)rx_interval_us;
    alpha = (double)gc->LagPatternErrorAlphaPermille / 1000.0;
    if (alpha <= 0.0 || alpha > 1.0) alpha = 0.2;
    if (f->LagPatternPairCount == 0) {
        f->LagPatternXMean=x; f->LagPatternYMean=y;
        f->LagPatternX2Mean=x*x; f->LagPatternY2Mean=y*y;
        f->LagPatternXYMean=x*y;
    } else {
        f->LagPatternXMean=(1.0-alpha)*f->LagPatternXMean+alpha*x;
        f->LagPatternYMean=(1.0-alpha)*f->LagPatternYMean+alpha*y;
        f->LagPatternX2Mean=(1.0-alpha)*f->LagPatternX2Mean+alpha*x*x;
        f->LagPatternY2Mean=(1.0-alpha)*f->LagPatternY2Mean+alpha*y*y;
        f->LagPatternXYMean=(1.0-alpha)*f->LagPatternXYMean+alpha*x*y;
    }
    if (f->LagPatternPairCount < 0xFFFFFFFFu) f->LagPatternPairCount++;
    vx=f->LagPatternX2Mean-f->LagPatternXMean*f->LagPatternXMean;
    vy=f->LagPatternY2Mean-f->LagPatternYMean*f->LagPatternYMean;
    cov=f->LagPatternXYMean-f->LagPatternXMean*f->LagPatternYMean;
    if (vx <= 0.0 || vy <= 0.0) return;
    corr=cov/sqrt(vx*vy);
    if (!npgb_double_valid(corr) ||
        fabs(corr) < (double)gc->LagPatternMinAbsCorrelationPermille/1000.0)
        return;
    slope=cov/vx;
    prediction=f->LagPatternYMean+slope*(x-f->LagPatternXMean);
    if (!npgb_double_valid(prediction) || prediction <= 0.0) return;
    if (prediction < (double)min_interval_us) prediction=(double)min_interval_us;
    if (prediction > (double)max_interval_us) prediction=(double)max_interval_us;
    f->LagPatternPredIntervalUs=prediction;
}

static VOID npgb_lag_pattern_blend(const WDNP_GB_FLOW *f,
                                    const WDNP_CFG_GAME_BUBBLE *gc,
                                    double *prediction, double base_error,
                                    UINT32 min_interval_us,
                                    UINT32 max_interval_us)
{
    double required, weight, result;
    if (!f || !gc || !prediction || !gc->EnableLagPatternCorrelation ||
        f->LagPatternPairCount < gc->LagPatternMinPairs ||
        f->LagPatternErrorSamples < gc->LagPatternMinPairs ||
        !npgb_double_valid(f->LagPatternPredIntervalUs) ||
        f->LagPatternPredIntervalUs <= 0.0 ||
        !npgb_double_valid(f->LagPatternPredErrorEwmaUs) ||
        !npgb_double_valid(base_error) || base_error <= 0.0)
        return;
    required=base_error*(1000.0-(double)gc->LagPatternMinErrorImprovementPermille)/1000.0;
    if (f->LagPatternPredErrorEwmaUs >= required) return;
    weight=(double)gc->LagPatternMaxWeightPermille/1000.0;
    if (weight > 1.0) weight=1.0;
    result=(1.0-weight)*(*prediction)+weight*f->LagPatternPredIntervalUs;
    if (!npgb_double_valid(result) || result <= 0.0) return;
    if (result < (double)min_interval_us) result=(double)min_interval_us;
    if (result > (double)max_interval_us) result=(double)max_interval_us;
    *prediction=result;
}

static VOID npgb_ar2_reset(WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!f) return;
    if (outbound) {
        f->TxAr2Prev1Us=f->TxAr2Prev2Us=0.0;
        f->TxAr2XX11=f->TxAr2XX22=f->TxAr2XX12=0.0;
        f->TxAr2XY1=f->TxAr2XY2=0.0;
        f->TxAr2PredIntervalUs=f->TxAr2PredErrorEwmaUs=0.0;
        f->TxAr2Samples=f->TxAr2ErrorSamples=0;
    } else {
        f->RxAr2Prev1Us=f->RxAr2Prev2Us=0.0;
        f->RxAr2XX11=f->RxAr2XX22=f->RxAr2XX12=0.0;
        f->RxAr2XY1=f->RxAr2XY2=0.0;
        f->RxAr2PredIntervalUs=f->RxAr2PredErrorEwmaUs=0.0;
        f->RxAr2Samples=f->RxAr2ErrorSamples=0;
    }
}

/* Online AR(2): fit y[n] = a1*x[n-1] + a2*x[n-2] by exponentially
 * weighted least squares. Burst and change-point samples never train it. */
static VOID npgb_ar2_observe(WDNP_GB_FLOW *f,
                              const WDNP_CFG_GAME_BUBBLE *gc,
                              BOOL outbound, UINT64 interval_us,
                              BOOL burst, BOOL change_point,
                              UINT32 min_interval_us,
                              UINT32 max_interval_us)
{
    double *prev1,*prev2,*xx11,*xx22,*xx12,*xy1,*xy2,*pred,*error;
    UINT32 *samples,*error_samples;
    double alpha, x1, x2, y, determinant, a1, a2, next;
    if (!f || !gc || !gc->EnableAr2Prediction) return;
    if (outbound) {
        prev1=&f->TxAr2Prev1Us; prev2=&f->TxAr2Prev2Us;
        xx11=&f->TxAr2XX11; xx22=&f->TxAr2XX22; xx12=&f->TxAr2XX12;
        xy1=&f->TxAr2XY1; xy2=&f->TxAr2XY2;
        pred=&f->TxAr2PredIntervalUs; error=&f->TxAr2PredErrorEwmaUs;
        samples=&f->TxAr2Samples; error_samples=&f->TxAr2ErrorSamples;
    } else {
        prev1=&f->RxAr2Prev1Us; prev2=&f->RxAr2Prev2Us;
        xx11=&f->RxAr2XX11; xx22=&f->RxAr2XX22; xx12=&f->RxAr2XX12;
        xy1=&f->RxAr2XY1; xy2=&f->RxAr2XY2;
        pred=&f->RxAr2PredIntervalUs; error=&f->RxAr2PredErrorEwmaUs;
        samples=&f->RxAr2Samples; error_samples=&f->RxAr2ErrorSamples;
    }
    if (change_point) {
        npgb_ar2_reset(f, outbound);
        if (outbound) { prev1=&f->TxAr2Prev1Us; prev2=&f->TxAr2Prev2Us; }
        else { prev1=&f->RxAr2Prev1Us; prev2=&f->RxAr2Prev2Us; }
    }
    if (burst) {
        npgb_ar2_reset(f, outbound);
        if (outbound) { prev1=&f->TxAr2Prev1Us; prev2=&f->TxAr2Prev2Us; }
        else { prev1=&f->RxAr2Prev1Us; prev2=&f->RxAr2Prev2Us; }
        return;
    }
    alpha=(double)gc->Ar2AlphaPermille/1000.0;
    if (alpha <= 0.0 || alpha > 1.0) alpha=0.1;
    if (*pred > 0.0 && npgb_double_valid(*pred)) {
        double e=fabs((double)interval_us-*pred);
        *error=(*error_samples==0)?e:(1.0-alpha)*(*error)+alpha*e;
        if (*error_samples<0xFFFFFFFFu) (*error_samples)++;
    }
    if (*prev1 > 0.0 && *prev2 > 0.0) {
        x1=*prev1; x2=*prev2; y=(double)interval_us;
        *xx11=(1.0-alpha)*(*xx11)+alpha*x1*x1;
        *xx22=(1.0-alpha)*(*xx22)+alpha*x2*x2;
        *xx12=(1.0-alpha)*(*xx12)+alpha*x1*x2;
        *xy1=(1.0-alpha)*(*xy1)+alpha*x1*y;
        *xy2=(1.0-alpha)*(*xy2)+alpha*x2*y;
        if (*samples<0xFFFFFFFFu) (*samples)++;
    }
    *pred=0.0;
    determinant=(*xx11)*(*xx22)-(*xx12)*(*xx12);
    if (*samples>=2u && npgb_double_valid(determinant) &&
        determinant > DBL_EPSILON) {
        a1=((*xy1)*(*xx22)-(*xy2)*(*xx12))/determinant;
        a2=((*xy2)*(*xx11)-(*xy1)*(*xx12))/determinant;
        next=a1*(double)interval_us+a2*(*prev1);
        if (npgb_double_valid(next) && next>0.0) {
            if (next<(double)min_interval_us) next=(double)min_interval_us;
            if (next>(double)max_interval_us) next=(double)max_interval_us;
            *pred=next;
        }
    }
    *prev2=*prev1;
    *prev1=(double)interval_us;
}

static VOID npgb_ar2_blend(const WDNP_GB_FLOW *f,
                            const WDNP_CFG_GAME_BUBBLE *gc,
                            BOOL outbound, double *prediction,
                            double base_error, UINT32 min_interval_us,
                            UINT32 max_interval_us)
{
    double ar2_pred, ar2_error, required, weight, result;
    UINT32 samples, errors;
    if (!f || !gc || !prediction || !gc->EnableAr2Prediction) return;
    ar2_pred=outbound?f->TxAr2PredIntervalUs:f->RxAr2PredIntervalUs;
    ar2_error=outbound?f->TxAr2PredErrorEwmaUs:f->RxAr2PredErrorEwmaUs;
    samples=outbound?f->TxAr2Samples:f->RxAr2Samples;
    errors=outbound?f->TxAr2ErrorSamples:f->RxAr2ErrorSamples;
    if (samples<gc->Ar2MinSamples || errors<gc->Ar2MinErrorSamples ||
        !npgb_double_valid(ar2_pred) || ar2_pred<=0.0 ||
        !npgb_double_valid(ar2_error) || !npgb_double_valid(base_error) ||
        base_error<=0.0) return;
    required=base_error*(1000.0-(double)gc->Ar2MinErrorImprovementPermille)/1000.0;
    if (ar2_error>=required) return;
    weight=(double)gc->Ar2MaxWeightPermille/1000.0;
    if (weight>1.0) weight=1.0;
    result=(1.0-weight)*(*prediction)+weight*ar2_pred;
    if (!npgb_double_valid(result) || result<=0.0) return;
    if (result<(double)min_interval_us) result=(double)min_interval_us;
    if (result>(double)max_interval_us) result=(double)max_interval_us;
    *prediction=result;
}

/* Confidence-only guard: eligible model forecasts may disagree without
 * changing the selected prediction or its deadline. */
static UINT32 npgb_apply_disagreement_guard(UINT32 confidence,
                                             const WDNP_GB_FLOW *f,
                                             const WDNP_CFG_GAME_BUBBLE *gc,
                                             BOOL outbound,
                                             BOOL enabled)
{
    double values[4];
    UINT32 samples[4];
    if(!gc||!f||!enabled||confidence==0u)return confidence;
    if(outbound) {
        values[0]=f->TxHoltPredIntervalUs;values[1]=f->TxFastPredIntervalUs;
        values[2]=f->TxLongPredIntervalUs;values[3]=f->TxPllPredIntervalUs;
        samples[0]=f->TxHoltErrSamples;samples[1]=f->TxFastErrSamples;
        samples[2]=f->TxLongErrSamples;samples[3]=f->TxPllErrSamples;
    } else {
        values[0]=f->RxHoltPredIntervalUs;values[1]=f->RxFastPredIntervalUs;
        values[2]=f->RxLongPredIntervalUs;values[3]=f->RxPllPredIntervalUs;
        samples[0]=f->RxHoltErrSamples;samples[1]=f->RxFastErrSamples;
        samples[2]=f->RxLongErrSamples;samples[3]=f->RxPllErrSamples;
    }
    return WdnpGameBubbleApplyDisagreementGuard(confidence,values,samples,
        gc->EnsembleDisagreementMinModelSamples,
        gc->EnsembleDisagreementMinSpreadPermille,
        gc->EnsembleDisagreementPenaltyScalePermille,
        gc->EnsembleDisagreementMaxPenaltyPermille);
}

static UINT64 npgb_l3_shift_deadline_by_residual_sigma(
    UINT64 deadline_us, UINT64 now_us, double residual_variance,
    UINT32 residual_samples, double regime_mean_us, UINT32 regime_mean_samples,
    UINT32 k_permille, UINT32 cv_reference_permille)
{
    double sigma, cv, cv_reference, cv_scale, effective_k, shift;
    UINT64 max_shift_us, shift_us;
    if (deadline_us <= now_us || deadline_us - now_us <= 1u ||
        residual_samples < 4u || regime_mean_samples == 0u ||
        k_permille == 0u || cv_reference_permille == 0u ||
        !npgb_double_valid(residual_variance) || residual_variance <= 0.0 ||
        !npgb_double_valid(regime_mean_us) || regime_mean_us <= 0.0)
        return deadline_us;
    sigma = sqrt(residual_variance);
    cv = sigma / regime_mean_us;
    cv_reference = (double)cv_reference_permille / 1000.0;
    if (!npgb_double_valid(cv) || cv <= 0.0 ||
        !npgb_double_valid(cv_reference) || cv_reference <= 0.0)
        return deadline_us;
    cv_scale = cv / cv_reference;
    if (cv_scale > 1.0) cv_scale = 1.0;
    if (cv_scale < 0.0) cv_scale = 0.0;
    effective_k = (double)k_permille * cv_scale;
    shift = sigma * effective_k / 1000.0;
    if (!npgb_double_valid(shift) || shift <= 0.0)
        return deadline_us;
    max_shift_us = deadline_us - now_us - 1u;
    shift_us = shift >= (double)max_shift_us ? max_shift_us : (UINT64)shift;
    return deadline_us - shift_us;
}

static VOID npgb_l2_apply_sigma_deadline(WDNP_GAMEBUBBLE *gb,
    WDNP_GB_FLOW *f, BOOL outbound, const WDNP_CFG_GAME_BUBBLE *gc)
{
    UINT64 old_deadline, shifted;
    double variance, mean;
    UINT32 samples, mean_samples;
    if (!gb || !f || !gc ||
        (gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT) != 0u ||
        gc->L3DeadlineSigmaKPermille == 0u ||
        gc->L3DeadlineCvReferencePermille == 0u)
        return;
    if (outbound) {
        old_deadline=f->TxEligibleDeadlineUs;
        variance=f->TxL2ResidualVarianceUs2;
        samples=f->TxL2ResidualSamples;
        mean=f->TxL2IntervalMeanUs;
        mean_samples=f->TxL2IntervalSamples;
    } else {
        old_deadline=f->RxEligibleDeadlineUs;
        variance=f->RxL2ResidualVarianceUs2;
        samples=f->RxL2ResidualSamples;
        mean=f->RxL2IntervalMeanUs;
        mean_samples=f->RxL2IntervalSamples;
    }
    if (old_deadline==0u) return;
    shifted=npgb_l3_shift_deadline_by_residual_sigma(old_deadline,WdnpNowUs(),
        variance,samples,mean,mean_samples,
        gc->L3DeadlineSigmaKPermille,gc->L3DeadlineCvReferencePermille);
    if (shifted>=old_deadline) return;
    if (outbound) f->TxEligibleDeadlineUs=shifted;
    else f->RxEligibleDeadlineUs=shifted;
    npgb_recompute_deadline_caches_locked(gb);
}



static VOID npgb_hazard_observe(WDNP_GB_FLOW *f,
    const WDNP_CFG_GAME_BUBBLE *gc, BOOL outbound,
    UINT64 now_us, UINT64 interval_us, BOOL idle_gap)
{
    WDNP_GB_TECH_HAZARD_STATE *state;
    UINT32 configured_mode;
    UINT8 mode;
    if (!f || !gc) return;
    configured_mode = outbound ? gc->TechHazardOutboundMode :
                                 gc->TechHazardInboundMode;
    mode = configured_mode <= 2u ? (UINT8)configured_mode : 0u;
    state = outbound ? &f->Tech.TxHazard : &f->Tech.RxHazard;
    if (state->Mode != mode) {
        WdnpGameBubbleTechHazardReset(state);
        state->Mode = mode;
        return;
    }
    if (mode == 0u) return;
    (void)WdnpGameBubbleTechHazardObserve(state, now_us, interval_us, idle_gap);
    state->Mode = mode;
}

static UINT64 npgb_hazard_spin_end(const WDNP_GB_FLOW *flow,
    BOOL outbound, UINT64 deadline_us, const WDNP_CFG_GAME_BUBBLE *gc)
{
    const WDNP_GB_TECH_HAZARD_STATE *state;
    UINT64 last_arrival, miss_timeout;
    UINT32 mode;
    if (!flow || !gc || deadline_us == 0u) return 0u;
    mode = outbound ? gc->TechHazardOutboundMode : gc->TechHazardInboundMode;
    if (mode != 2u) return 0u;
    state = outbound ? &flow->Tech.TxHazard : &flow->Tech.RxHazard;
    if (state->Mode != 2u ||
        state->Samples < WDNP_GB_TECH_HAZARD_MIN_SAMPLES ||
        state->Q90Us == 0u)
        return 0u;
    last_arrival = outbound ? flow->TxLastArrivalUs : flow->RxLastArrivalUs;
    miss_timeout = outbound ? (UINT64)gc->OutboundPreemptMissTimeoutUs :
                              (UINT64)gc->InboundPreemptMissTimeoutUs;
    return WdnpGameBubbleTechHazardSpinEnd(
        deadline_us, last_arrival, state->Q90Us, miss_timeout);
}

static VOID npgb_update_n3_spin_cache_locked(WDNP_GAMEBUBBLE *gb,
    BOOL outbound, UINT64 old_minimum, WDNP_GB_FLOW *current_flow)
{
    volatile LONG64 *deadline_cache, *spin_end_cache;
    UINT32 *owner_index, current_idx = 0xFFFFFFFFu, owner;
    UINT64 new_minimum;
    BOOL owner_valid;

    if (!gb) return;
    deadline_cache = outbound ?
        (volatile LONG64 *)&gb->TxEarliestNextArrivalUs :
        (volatile LONG64 *)&gb->RxEarliestNextArrivalUs;
    spin_end_cache = outbound ?
        (volatile LONG64 *)&gb->TxSpinEndUs :
        (volatile LONG64 *)&gb->RxSpinEndUs;
    owner_index = outbound ? &gb->TxEarliestFlowIdx : &gb->RxEarliestFlowIdx;
    new_minimum = (UINT64)InterlockedCompareExchange64(deadline_cache, 0, 0);

    if (new_minimum == 0u) {
        *owner_index = 0xFFFFFFFFu;
        InterlockedExchange64(spin_end_cache, 0);
        return;
    }
    if (current_flow) current_idx = (UINT32)(current_flow - gb->Flows);
    owner = *owner_index;
    owner_valid = owner < WDNP_GB_BUCKETS && gb->Flows[owner].InUse &&
        (outbound ? gb->Flows[owner].TxEligibleDeadlineUs :
                    gb->Flows[owner].RxEligibleDeadlineUs) == new_minimum;

    if (new_minimum == old_minimum && owner_valid) {
        if (current_idx == owner) {
            InterlockedExchange64(spin_end_cache,
                (LONG64)npgb_hazard_spin_end(current_flow, outbound,
                    new_minimum, gb->Cfg ? &gb->Cfg->GameBubble : NULL));
        } else if (current_flow &&
            (outbound ? current_flow->TxEligibleDeadlineUs :
                        current_flow->RxEligibleDeadlineUs) == new_minimum) {
            /* Two flows share the earliest deadline. Do not shorten the
             * global Spin tail based on only one of them. */
            *owner_index = 0xFFFFFFFEu;
            InterlockedExchange64(spin_end_cache, 0);
        }
        return;
    }

    {
        UINT32 i, active_count, found_idx = 0xFFFFFFFFu;
        BOOL tied = FALSE;
        UINT64 spin_end = 0u;
        active_count = gb->ActiveCount;
        if (active_count > WDNP_GB_BUCKETS) active_count = WDNP_GB_BUCKETS;
        for (i = 0u; i < active_count; ++i) {
            UINT32 idx = gb->ActiveIndices[i];
            WDNP_GB_FLOW *flow;
            UINT64 flow_deadline;
            if (idx >= WDNP_GB_BUCKETS) continue;
            flow = &gb->Flows[idx];
            if (!flow->InUse) continue;
            flow_deadline = outbound ? flow->TxEligibleDeadlineUs :
                                       flow->RxEligibleDeadlineUs;
            if (flow_deadline != new_minimum) continue;
            if (found_idx != 0xFFFFFFFFu) {
                tied = TRUE;
                break;
            }
            found_idx = idx;
        }
        if (!tied && found_idx != 0xFFFFFFFFu)
            spin_end = npgb_hazard_spin_end(&gb->Flows[found_idx],
                outbound, new_minimum,
                gb->Cfg ? &gb->Cfg->GameBubble : NULL);
        *owner_index = tied ? 0xFFFFFFFEu : found_idx;
        InterlockedExchange64(spin_end_cache, (LONG64)spin_end);
    }
}



#ifdef WDNP_GB_TEST_HOOKS
BOOL WdnpGameBubbleTestUpdateN3SpinCache(WDNP_GAMEBUBBLE *gb,
    BOOL outbound, UINT64 old_minimum, UINT32 flow_index)
{
    if (!gb || flow_index >= WDNP_GB_BUCKETS) return FALSE;
    npgb_update_n3_spin_cache_locked(gb, outbound, old_minimum,
        &gb->Flows[flow_index]);
    return TRUE;
}
#endif

static VOID npgb_conformal_observe(WDNP_GB_FLOW *f,
    const WDNP_CFG_GAME_BUBBLE *gc, BOOL outbound, UINT64 observed_at_us,
    UINT64 actual_interval_us, UINT64 predicted_interval_us)
{
    WDNP_GB_TECH_CONFORMAL_STATE *state;
    UINT32 configured_mode;
    UINT8 mode;
    UINT64 fallback_width, minimum_window, jitter_ceiling;
    if (!f || !gc) return;
    configured_mode = outbound ? gc->TechConformalOutboundMode :
                                 gc->TechConformalInboundMode;
    mode = configured_mode <= 2u ? (UINT8)configured_mode : 0u;
    state = outbound ? &f->Tech.TxConformal : &f->Tech.RxConformal;
    if (state->Mode != mode) {
        WdnpGameBubbleTechConformalReset(state);
        state->Mode = mode;
        return;
    }
    if (mode == 0u) return;

    fallback_width = outbound ? f->TxEffectiveWindowUs : f->RxEffectiveWindowUs;
    if (fallback_width == 0u)
        fallback_width = outbound ? gc->OutboundPreemptWindowUs :
                                    gc->InboundPreemptWindowUs;
    minimum_window = outbound ? gc->OutboundAdaptiveWindowMinUs :
                                 gc->InboundAdaptiveWindowMinUs;
    jitter_ceiling = outbound ? gc->OutboundJitterWindowCeilingUs :
                                 gc->InboundJitterWindowCeilingUs;
    (void)WdnpGameBubbleTechConformalObserve(state, observed_at_us,
        actual_interval_us, predicted_interval_us, fallback_width,
        minimum_window, jitter_ceiling);
    state->Mode = mode;
}

static VOID npgb_conformal_apply_window(WDNP_GB_FLOW *f,
    const WDNP_CFG_GAME_BUBBLE *gc, BOOL outbound)
{
    const WDNP_GB_TECH_CONFORMAL_STATE *state;
    UINT32 mode, current_window, minimum_window, jitter_ceiling, selected_window;
    if (!f || !gc || !gc->EnablePredictiveTimer) return;
    if (outbound ? !gc->EnableOutbound : !gc->EnableInbound) return;
    mode = outbound ? gc->TechConformalOutboundMode :
                      gc->TechConformalInboundMode;
    state = outbound ? &f->Tech.TxConformal : &f->Tech.RxConformal;
    current_window = outbound ? f->TxEffectiveWindowUs : f->RxEffectiveWindowUs;
    minimum_window = outbound ? gc->OutboundAdaptiveWindowMinUs :
                                gc->InboundAdaptiveWindowMinUs;
    jitter_ceiling = outbound ? gc->OutboundJitterWindowCeilingUs :
                                gc->InboundJitterWindowCeilingUs;
    selected_window = WdnpGameBubbleTechConformalSelectWindow(state, mode,
        current_window, minimum_window, jitter_ceiling);
    if (outbound) f->TxEffectiveWindowUs = selected_window;
    else f->RxEffectiveWindowUs = selected_window;
}

static VOID npgb_tech_observe_interval(WDNP_GB_FLOW *f,
    const WDNP_CFG_GAME_BUBBLE *gc, const NPGB_DIRECTION_CFG *dc,
    BOOL outbound, UINT32 model_logic, UINT64 actual_us, BOOL idle_gap)
{
    WDNP_GB_TECH_KALMAN_STATE *kalman;
    WDNP_GB_TECH_CONDITIONAL_STATE *conditional;
    WDNP_GB_TECH_EXPERT_COMPARE_STATE *compare;
    UINT32 kalman_mode, conditional_mode;
    if (!f || !gc || !dc || model_logic < 1u || model_logic > 3u ||
        actual_us == 0u)
        return;
    kalman_mode = outbound ? gc->TechKalmanOutboundMode :
                             gc->TechKalmanInboundMode;
    conditional_mode = outbound ? gc->TechConditionalOutboundMode :
                                  gc->TechConditionalInboundMode;
    if (kalman_mode > 2u) kalman_mode = 0u;
    if (conditional_mode > 2u) conditional_mode = 0u;
    kalman = outbound ? &f->Tech.TxKalman : &f->Tech.RxKalman;
    conditional = outbound ? &f->Tech.TxConditional : &f->Tech.RxConditional;
    compare = outbound ? &f->Tech.TxExpertCompare : &f->Tech.RxExpertCompare;

    if (kalman->Mode != kalman_mode) {
        WdnpGameBubbleTechKalmanReset(kalman);
        kalman->Mode = (UINT8)kalman_mode;
        WdnpGameBubbleTechErrorWindowReset(&compare->Kalman);
        compare->PendingKalmanUs = 0.0;
        compare->PendingKalmanValid = 0u;
    }
    if (conditional->Mode != conditional_mode) {
        WdnpGameBubbleTechConditionalReset(conditional);
        conditional->Mode = (UINT8)conditional_mode;
        WdnpGameBubbleTechErrorWindowReset(&compare->Conditional);
        compare->PendingConditionalUs = 0.0;
        compare->PendingConditionalValid = 0u;
    }
    if (kalman_mode == 0u && conditional_mode == 0u) {
        WdnpGameBubbleTechExpertCompareReset(compare);
        return;
    }

    /* Score only forecasts published for the previous packet. The baseline
     * is retained independently so Active selection cannot grade itself. */
    WdnpGameBubbleTechExpertCompareScore(compare, (double)actual_us, idle_gap);
    if (kalman_mode != 0u) {
        (void)WdnpGameBubbleTechKalmanScore(
            kalman, (double)actual_us, idle_gap);
        (void)WdnpGameBubbleTechKalmanUpdate(kalman, (double)actual_us,
            (double)dc->PredictionMinIntervalUs,
            (double)dc->PredictionMaxIntervalUs, idle_gap);
    }
    if (conditional_mode != 0u) {
        (void)WdnpGameBubbleTechConditionalScore(
            conditional, (double)actual_us, idle_gap);
        (void)WdnpGameBubbleTechConditionalUpdate(conditional,
            (double)actual_us, (double)dc->PredictionMinIntervalUs,
            (double)dc->PredictionMaxIntervalUs, idle_gap);
        if (idle_gap || actual_us >= (UINT64)dc->BurstIntervalThresholdUs)
            conditional->BurstPosition = 1u;
        else if (conditional->BurstPosition == 0u)
            conditional->BurstPosition = 2u;
        else if (conditional->BurstPosition < 9u)
            conditional->BurstPosition++;
    }
}

static VOID npgb_tech_publish_candidates(WDNP_GB_FLOW *f,
    const WDNP_CFG_GAME_BUBBLE *gc, const NPGB_DIRECTION_CFG *dc,
    BOOL outbound, UINT32 model_logic, UINT32 packet_size,
    double incumbent_us, double *kalman_us, BOOL *kalman_valid,
    double *conditional_us, BOOL *conditional_valid)
{
    WDNP_GB_TECH_KALMAN_STATE *kalman;
    WDNP_GB_TECH_CONDITIONAL_STATE *conditional;
    WDNP_GB_TECH_EXPERT_COMPARE_STATE *compare;
    UINT32 kalman_mode, conditional_mode, position;
    BOOL k_valid = FALSE, c_valid = FALSE;
    double k = 0.0, c = 0.0;
    if (kalman_us) *kalman_us = 0.0;
    if (kalman_valid) *kalman_valid = FALSE;
    if (conditional_us) *conditional_us = 0.0;
    if (conditional_valid) *conditional_valid = FALSE;
    if (!f || !gc || !dc || model_logic < 1u || model_logic > 3u)
        return;
    kalman_mode = outbound ? gc->TechKalmanOutboundMode :
                             gc->TechKalmanInboundMode;
    conditional_mode = outbound ? gc->TechConditionalOutboundMode :
                                  gc->TechConditionalInboundMode;
    if (kalman_mode > 2u) kalman_mode = 0u;
    if (conditional_mode > 2u) conditional_mode = 0u;
    kalman = outbound ? &f->Tech.TxKalman : &f->Tech.RxKalman;
    conditional = outbound ? &f->Tech.TxConditional : &f->Tech.RxConditional;
    compare = outbound ? &f->Tech.TxExpertCompare : &f->Tech.RxExpertCompare;
    if (kalman_mode == 0u && conditional_mode == 0u) {
        WdnpGameBubbleTechExpertCompareReset(compare);
        return;
    }
    if (kalman_mode != 0u)
        k_valid = WdnpGameBubbleTechKalmanPublish(kalman,
            (double)dc->PredictionMinIntervalUs,
            (double)dc->PredictionMaxIntervalUs, &k);
    if (conditional_mode != 0u) {
        position = conditional->BurstPosition;
        if (position == 0u) position = 1u;
        c_valid = WdnpGameBubbleTechConditionalPublish(conditional,
            packet_size, position, (double)dc->PredictionMinIntervalUs,
            (double)dc->PredictionMaxIntervalUs, &c);
    }
    WdnpGameBubbleTechExpertComparePublish(compare, incumbent_us,
        k, k_valid, c, c_valid);
    if (kalman_us) *kalman_us = k;
    if (kalman_valid) *kalman_valid = k_valid;
    if (conditional_us) *conditional_us = c;
    if (conditional_valid) *conditional_valid = c_valid;
}

static double npgb_tech_select_candidate(WDNP_GB_FLOW *f,
    const WDNP_CFG_GAME_BUBBLE *gc, BOOL outbound, UINT32 model_logic,
    double incumbent_us, double kalman_us, double conditional_us)
{
    const WDNP_GB_TECH_EXPERT_COMPARE_STATE *compare;
    UINT32 kalman_mode, conditional_mode;
    if (!f || !gc || (model_logic != 1u && model_logic != 3u))
        return incumbent_us;
    /* Logic 3's incumbent/promotion gate remains authoritative: N1/N6 may
     * only refine a Logic 3 result after that gate has promoted the L3 blend. */
    if (model_logic == 3u &&
        (outbound ? f->TxL3UsingIncumbent : f->RxL3UsingIncumbent))
        return incumbent_us;
    kalman_mode = outbound ? gc->TechKalmanOutboundMode :
                             gc->TechKalmanInboundMode;
    conditional_mode = outbound ? gc->TechConditionalOutboundMode :
                                  gc->TechConditionalInboundMode;
    compare = outbound ? &f->Tech.TxExpertCompare : &f->Tech.RxExpertCompare;
    return WdnpGameBubbleTechExpertCompareSelect(compare,
        kalman_mode, conditional_mode, incumbent_us,
        kalman_us, conditional_us);
}

static VOID npgb_update_flow_schedule_locked(WDNP_GAMEBUBBLE *gb,
                                               WDNP_GB_FLOW *f,
                                               BOOL outbound,
                                               BOOL prediction_allowed,
                                               UINT32 model_logic)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 confidence = 0, min_confidence, base_window, window, ceiling_us;
    UINT64 scaled, multiplier;
    UINT64 old_deadline, new_deadline;

    if (!gb || !f || !gb->Cfg) return;
    old_deadline = outbound ? f->TxEligibleDeadlineUs :
                              f->RxEligibleDeadlineUs;
    gc = &gb->Cfg->GameBubble;
    if (!gc->EnablePredictiveTimer) {
        f->TxEligibleDeadlineUs = 0;
        f->RxEligibleDeadlineUs = 0;
        f->TxArmed = FALSE;
        f->RxArmed = FALSE;
        npgb_recompute_deadline_caches_locked(gb);
        return;
    }

    if (outbound) {
        if (f->TxSamples >= gc->OutboundConfidenceMinSamples &&
            f->TxNextArrivalUs != 0) {
            confidence = npgb_conf(f->TxLevelUs, f->TxVarUs,
                f->TxPredErrEwmaUs, f->TxPredErrors,
                gc->OutboundConfidenceMinPredictionErrors);
        }
        confidence = npgb_apply_calibration_conf(confidence,
            f->TxEnsembleCalHitRatePct, f->TxEnsembleCalSamples, gc, TRUE);
        confidence = npgb_apply_disagreement_guard(confidence, f, gc, TRUE,
            WdnpGameBubbleShouldUseDisagreementGuard(model_logic,
                gc->EnableEnsembleDisagreementGuard));
        if (gc->EnablePredictionErrorRecovery && f->TxRecoveryActive) {
            UINT32 cap = gc->RecoveryMaxConfidencePermille / 10u;
            if (confidence > cap) confidence = cap;
        }
        min_confidence = gc->OutboundMinConfidencePct;
        if (f->TxPredErrEwmaUs > NPGB_CONF_HIGH_ERROR_US &&
            min_confidence > NPGB_CONF_HIGH_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_HIGH_ERROR_MIN_PCT;
        else if (f->TxPredErrEwmaUs > NPGB_CONF_MED_ERROR_US &&
                 min_confidence > NPGB_CONF_MED_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_MED_ERROR_MIN_PCT;

        f->TxConfidencePct = confidence;
        f->TxEligibleDeadlineUs =
            (gc->EnableOutbound && prediction_allowed && confidence != 0 &&
             confidence >= min_confidence) ? f->TxNextArrivalUs : 0;
        if (model_logic == 3u && f->TxEligibleDeadlineUs != 0u &&
            f->TxL3Regime < 4u && gc->L3DeadlineSigmaKPermille != 0u) {
            f->TxEligibleDeadlineUs = npgb_l3_shift_deadline_by_residual_sigma(
                f->TxEligibleDeadlineUs, WdnpNowUs(),
                f->TxL3RegimeResidualVariance[f->TxL3Regime],
                f->TxL3RegimeResidualSamples[f->TxL3Regime],
                f->TxL3RegimeMeanUs[f->TxL3Regime],
                f->TxL3RegimeMeanSamples[f->TxL3Regime],
                gc->L3DeadlineSigmaKPermille,
                gc->L3DeadlineCvReferencePermille);
        }

        base_window = gc->EnableAdaptiveWindow ?
            gb->TxAdaptiveWindowUs : gc->OutboundPreemptWindowUs;
        if (gb->CompensationActive) {
            scaled = ((UINT64)base_window *
                (1000ULL + (UINT64)gc->OutboundHighRttExtraWindowPermille)) / 1000ULL;
            if (scaled > (UINT64)gc->OutboundJitterWindowCeilingUs)
                scaled = gc->OutboundJitterWindowCeilingUs;
            if (scaled > base_window) base_window = (UINT32)scaled;
        }
        window = npgb_effective_window_ext(gb, f->TxVarUs, base_window, TRUE);
        window = npgb_apply_conf_tier_ext(gb, window, confidence, TRUE);
        ceiling_us = gc->OutboundJitterWindowCeilingUs;
        if (confidence < gc->OutboundConfidenceWindowThresholdPct) {
            multiplier = (UINT64)gc->OutboundLowConfidenceWindowMultiplier;
            scaled = (multiplier != 0 && (UINT64)window > (~(UINT64)0) / multiplier) ?
                     (~(UINT64)0) : (UINT64)window * multiplier;
            window = (scaled > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)scaled;
            if (ceiling_us != 0 && window > ceiling_us) window = ceiling_us;
        }
        f->TxEffectiveWindowUs = window;

    } else {
        if (f->RxSamples >= gc->InboundConfidenceMinSamples &&
            f->RxNextArrivalUs != 0) {
            confidence = npgb_conf(f->RxLevelUs, f->RxVarUs,
                f->RxPredErrEwmaUs, f->RxPredErrors,
                gc->InboundConfidenceMinPredictionErrors);
        }
        confidence = npgb_apply_calibration_conf(confidence,
            f->RxEnsembleCalHitRatePct, f->RxEnsembleCalSamples, gc, FALSE);
        confidence = npgb_apply_disagreement_guard(confidence, f, gc, FALSE,
            WdnpGameBubbleShouldUseDisagreementGuard(model_logic,
                gc->EnableEnsembleDisagreementGuard));
        if (gc->EnablePredictionErrorRecovery && f->RxRecoveryActive) {
            UINT32 cap = gc->RecoveryMaxConfidencePermille / 10u;
            if (confidence > cap) confidence = cap;
        }
        min_confidence = gc->InboundMinConfidencePct;
        if (f->RxPredErrEwmaUs > NPGB_CONF_HIGH_ERROR_US &&
            min_confidence > NPGB_CONF_HIGH_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_HIGH_ERROR_MIN_PCT;
        else if (f->RxPredErrEwmaUs > NPGB_CONF_MED_ERROR_US &&
                 min_confidence > NPGB_CONF_MED_ERROR_MIN_PCT)
            min_confidence = NPGB_CONF_MED_ERROR_MIN_PCT;

        f->RxConfidencePct = confidence;
        f->RxEligibleDeadlineUs =
            (gc->EnableInbound && confidence != 0 &&
             confidence >= min_confidence) ? f->RxNextArrivalUs : 0;
        if (model_logic == 3u && f->RxEligibleDeadlineUs != 0u &&
            f->RxL3Regime < 4u && gc->L3DeadlineSigmaKPermille != 0u) {
            f->RxEligibleDeadlineUs = npgb_l3_shift_deadline_by_residual_sigma(
                f->RxEligibleDeadlineUs, WdnpNowUs(),
                f->RxL3RegimeResidualVariance[f->RxL3Regime],
                f->RxL3RegimeResidualSamples[f->RxL3Regime],
                f->RxL3RegimeMeanUs[f->RxL3Regime],
                f->RxL3RegimeMeanSamples[f->RxL3Regime],
                gc->L3DeadlineSigmaKPermille,
                gc->L3DeadlineCvReferencePermille);
        }

        base_window = gc->EnableAdaptiveWindow ?
            gb->RxAdaptiveWindowUs : gc->InboundPreemptWindowUs;
        if (gb->CompensationActive) {
            scaled = ((UINT64)base_window *
                (1000ULL + (UINT64)gc->InboundHighRttExtraWindowPermille)) / 1000ULL;
            if (scaled > (UINT64)gc->InboundJitterWindowCeilingUs)
                scaled = gc->InboundJitterWindowCeilingUs;
            if (scaled > base_window) base_window = (UINT32)scaled;
        }
        window = npgb_effective_window_ext(gb, f->RxVarUs, base_window, FALSE);
        window = npgb_apply_conf_tier_ext(gb, window, confidence, FALSE);
        ceiling_us = gc->InboundJitterWindowCeilingUs;
        if (confidence < gc->InboundConfidenceWindowThresholdPct) {
            multiplier = (UINT64)gc->InboundLowConfidenceWindowMultiplier;
            scaled = (multiplier != 0 && (UINT64)window > (~(UINT64)0) / multiplier) ?
                     (~(UINT64)0) : (UINT64)window * multiplier;
            window = (scaled > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)scaled;
            if (ceiling_us != 0 && window > ceiling_us) window = ceiling_us;
        }
        f->RxEffectiveWindowUs = window;

        npgb_update_rx_lead_error_for_flow_locked(gb, f);
    }

    new_deadline = outbound ? f->TxEligibleDeadlineUs :
                              f->RxEligibleDeadlineUs;
    if (gb->PatternMemory &&
        (outbound ? gc->PatternMemoryOutboundMode : gc->PatternMemoryInboundMode) != 0u) {
        new_deadline = WdnpGbMemoryApplyDeadlineEx(
            gb->PatternMemory, &f->PatternMemory[outbound ? 0u : 1u],
            outbound ? 0u : 1u, model_logic,
            outbound ? gc->PatternMemoryOutboundMode : gc->PatternMemoryInboundMode,
            gc->EnablePredictiveTimer,
            outbound ? gc->EnableOutbound : gc->EnableInbound,
            prediction_allowed, gc->PatternMemoryColdArm,
            gc->PatternMemoryColdPackets, gc->PatternMemoryBlendMode,
            gc->PatternMemoryDriftGuard, WdnpNowUs(), new_deadline);
        if (outbound) f->TxEligibleDeadlineUs = new_deadline;
        else f->RxEligibleDeadlineUs = new_deadline;
    }
    npgb_publish_flow_deadline_locked(gb, f, outbound,
                                      old_deadline, new_deadline);
}




/* Restore the pre-continuity reset for one direction only when its explicit
 * rollback/idle policy is disabled. This only resets model state; packet
 * admission and forwarding are outside GameBubble. */
static VOID npgb_reset_direction_models(WDNP_GB_FLOW *f, BOOL outbound,
    BOOL do_bayes, BOOL do_pll, BOOL do_long, BOOL do_robust)
{
    if (!f) return;
    /* npgb_l3_reset owns the direction-scoped Tech reset for this shared
     * Logic 0/1/3 path. Do not reset it again here. */
    if (outbound) {
        if (do_bayes) npgb_bayes_reset(f, TRUE);
        if (do_pll) npgb_phase_pll_clear(f, TRUE);
        npgb_l3_reset(f, TRUE);
        f->TxLevelUs = f->TxTrendUs = f->TxVarUs = 0.0;
        f->TxSamples = f->TxPredErrors = 0;
        f->TxPredErrSumUs = f->TxNextArrivalUs = 0;
        f->TxEligibleDeadlineUs = 0;
        f->TxPredErrEwmaUs = 0.0;
        f->TxBurstCount = 0;
        f->TxFastLevelUs = f->TxHoltPredIntervalUs = 0.0;
        f->TxFastPredIntervalUs = 0.0;
        f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
        f->TxFastSamples = f->TxHoltErrSamples = f->TxFastErrSamples = 0;
        f->TxShiftUpCount = f->TxShiftDownCount = 0;
        f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
        f->TxEnsembleCalHitRatePct = 0.0;
        f->TxHoltCalSamples = f->TxFastCalSamples = 0;
        f->TxEnsembleCalSamples = 0;
        f->TxEnsemblePredIntervalUs = 0.0;
        if (do_long) {
            f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
            f->TxLongSamples = f->TxLongErrSamples = 0;
        }
        if (do_robust) npgb_robust_reset(TRUE, f, TRUE);
        f->TxArmed = FALSE;
    } else {
        if (do_bayes) npgb_bayes_reset(f, FALSE);
        if (do_pll) npgb_phase_pll_clear(f, FALSE);
        npgb_l3_reset(f, FALSE);
        f->RxLevelUs = f->RxTrendUs = f->RxVarUs = 0.0;
        f->RxSamples = f->RxPredErrors = 0;
        f->RxPredErrSumUs = f->RxNextArrivalUs = 0;
        f->RxEligibleDeadlineUs = 0;
        f->RxPredErrEwmaUs = 0.0;
        f->RxBurstCount = 0;
        f->RxFastLevelUs = f->RxHoltPredIntervalUs = 0.0;
        f->RxFastPredIntervalUs = 0.0;
        f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
        f->RxFastSamples = f->RxHoltErrSamples = f->RxFastErrSamples = 0;
        f->RxShiftUpCount = f->RxShiftDownCount = 0;
        f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
        f->RxEnsembleCalHitRatePct = 0.0;
        f->RxHoltCalSamples = f->RxFastCalSamples = 0;
        f->RxEnsembleCalSamples = 0;
        f->RxEnsemblePredIntervalUs = 0.0;
        if (do_long) {
            f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
            f->RxLongSamples = f->RxLongErrSamples = 0;
        }
        if (do_robust) npgb_robust_reset(TRUE, f, FALSE);
        f->RxArmed = FALSE;
    }
}



static VOID npgb_l2_union_reset(WDNP_GB_FLOW *f, BOOL outbound)
{
    if(!f)return;
    /* npgb_l2_reset_direction_state owns the direction-scoped Tech reset.
     * This helper clears only the legacy L2 union's own state. */
    if(outbound) {
        WdnpGameBubbleTechFixedShareReset(&f->Tech.TxFixedShare);
        WdnpGameBubbleTechMemoryExpertReset(&f->Tech.TxMemoryExpert);
        WdnpZero(f->TxL2ExpertForecastUs,sizeof(f->TxL2ExpertForecastUs));
        WdnpZero(f->TxL2ExpertErrorEwmaUs,sizeof(f->TxL2ExpertErrorEwmaUs));
        WdnpZero(f->TxL2ExpertSamples,sizeof(f->TxL2ExpertSamples));
        WdnpZero(f->TxL2RegimeErrorEwmaUs,sizeof(f->TxL2RegimeErrorEwmaUs));
        WdnpZero(f->TxL2RegimeExpertSamples,sizeof(f->TxL2RegimeExpertSamples));
        WdnpZero(f->TxL2RegimeResidualPreviousUs,sizeof(f->TxL2RegimeResidualPreviousUs));
        WdnpZero(f->TxL2RegimeResidualCovariance,sizeof(f->TxL2RegimeResidualCovariance));
        WdnpZero(f->TxL2RegimeResidualVariance,sizeof(f->TxL2RegimeResidualVariance));
        WdnpZero(f->TxL2RegimeResidualSamples,sizeof(f->TxL2RegimeResidualSamples));
        f->TxL2Regime=f->TxL2PendingRegime=f->TxL2RegimeStreak=0u;
        f->TxL2LegacyForecastUs=0.0;
        WdnpZero(f->TxL2BiasMeanUs,sizeof(f->TxL2BiasMeanUs));
        WdnpZero(f->TxL2BiasSamples,sizeof(f->TxL2BiasSamples));
        f->TxL2BiasPendingForecastUs=0.0; f->TxL2BiasPendingRegime=0u;
        f->TxL2IdleCadenceMeanUs=0.0; f->TxL2IdleCadenceSamples=0u;
        f->TxL2IdleFastAdaptRemaining=0u; f->TxL2IdleWarmStartUsed=0u; f->TxL2IdleFastAdaptUsed=0u;
        f->TxL2GapMeanUs=0.0; f->TxL2GapSamples=0u;
        f->TxL2PostGapHoltLevelUs=f->TxL2PostGapHoltTrendUs=f->TxL2PostGapHoltVarianceUs2=0.0;
        f->TxL2PostGapHoltPredictionUs=0.0; f->TxL2PostGapHoltSamples=f->TxL2PostGapHoltAge=0u;
        f->TxL2PostGapPending=f->TxL2PostGapActive=0u;
        WdnpZero(f->TxL2GridArrivalUs,sizeof(f->TxL2GridArrivalUs));
        f->TxL2GridCount=0u; f->TxL2GridPredictionUs=0.0;
        WdnpZero(f->TxL2LengthCenter,sizeof(f->TxL2LengthCenter));
        WdnpZero(f->TxL2LengthIntervalMeanUs,sizeof(f->TxL2LengthIntervalMeanUs));
        WdnpZero(f->TxL2LengthCenterSamples,sizeof(f->TxL2LengthCenterSamples));
        WdnpZero(f->TxL2LengthIntervalSamples,sizeof(f->TxL2LengthIntervalSamples));
        WdnpZero(f->TxL2LengthTransition,sizeof(f->TxL2LengthTransition));
        f->TxL2LengthLastBucket=f->TxL2LengthLastBucketValid=0u;
        f->TxL2LengthPredictionUs=0.0;
        WdnpZero(f->TxL2ModeMeanUs,sizeof(f->TxL2ModeMeanUs));
        WdnpZero(f->TxL2ModeSamples,sizeof(f->TxL2ModeSamples));
        WdnpZero(f->TxL2ModeTransition,sizeof(f->TxL2ModeTransition));
        f->TxL2ModeLast=f->TxL2ModeLastValid=0u; f->TxL2ModePredictionUs=0.0;
        f->TxL2ReverseLagMeanUs=f->TxL2ReverseLagPredictionUs=0.0;
        f->TxL2ReverseLagSamples=0u;
        WdnpZero(f->TxL2EmpiricalResidualRing,sizeof(f->TxL2EmpiricalResidualRing));
        WdnpZero(f->TxL2EmpiricalResidualCount,sizeof(f->TxL2EmpiricalResidualCount));
        WdnpZero(f->TxL2EmpiricalResidualNext,sizeof(f->TxL2EmpiricalResidualNext));
        WdnpZero(f->TxL2EmpiricalOffsetUs,sizeof(f->TxL2EmpiricalOffsetUs));
        f->TxL2EmpiricalPendingForecastUs=0.0; f->TxL2EmpiricalPendingRegime=0u;
    } else {
        WdnpGameBubbleTechFixedShareReset(&f->Tech.RxFixedShare);
        WdnpGameBubbleTechMemoryExpertReset(&f->Tech.RxMemoryExpert);
        WdnpZero(f->RxL2ExpertForecastUs,sizeof(f->RxL2ExpertForecastUs));
        WdnpZero(f->RxL2ExpertErrorEwmaUs,sizeof(f->RxL2ExpertErrorEwmaUs));
        WdnpZero(f->RxL2ExpertSamples,sizeof(f->RxL2ExpertSamples));
        WdnpZero(f->RxL2RegimeErrorEwmaUs,sizeof(f->RxL2RegimeErrorEwmaUs));
        WdnpZero(f->RxL2RegimeExpertSamples,sizeof(f->RxL2RegimeExpertSamples));
        WdnpZero(f->RxL2RegimeResidualPreviousUs,sizeof(f->RxL2RegimeResidualPreviousUs));
        WdnpZero(f->RxL2RegimeResidualCovariance,sizeof(f->RxL2RegimeResidualCovariance));
        WdnpZero(f->RxL2RegimeResidualVariance,sizeof(f->RxL2RegimeResidualVariance));
        WdnpZero(f->RxL2RegimeResidualSamples,sizeof(f->RxL2RegimeResidualSamples));
        f->RxL2Regime=f->RxL2PendingRegime=f->RxL2RegimeStreak=0u;
        f->RxL2LegacyForecastUs=0.0;
        WdnpZero(f->RxL2BiasMeanUs,sizeof(f->RxL2BiasMeanUs));
        WdnpZero(f->RxL2BiasSamples,sizeof(f->RxL2BiasSamples));
        f->RxL2BiasPendingForecastUs=0.0; f->RxL2BiasPendingRegime=0u;
        f->RxL2IdleCadenceMeanUs=0.0; f->RxL2IdleCadenceSamples=0u;
        f->RxL2IdleFastAdaptRemaining=0u; f->RxL2IdleWarmStartUsed=0u; f->RxL2IdleFastAdaptUsed=0u;
        f->RxL2GapMeanUs=0.0; f->RxL2GapSamples=0u;
        f->RxL2PostGapHoltLevelUs=f->RxL2PostGapHoltTrendUs=f->RxL2PostGapHoltVarianceUs2=0.0;
        f->RxL2PostGapHoltPredictionUs=0.0; f->RxL2PostGapHoltSamples=f->RxL2PostGapHoltAge=0u;
        f->RxL2PostGapPending=f->RxL2PostGapActive=0u;
        WdnpZero(f->RxL2GridArrivalUs,sizeof(f->RxL2GridArrivalUs));
        f->RxL2GridCount=0u; f->RxL2GridPredictionUs=0.0;
        WdnpZero(f->RxL2LengthCenter,sizeof(f->RxL2LengthCenter));
        WdnpZero(f->RxL2LengthIntervalMeanUs,sizeof(f->RxL2LengthIntervalMeanUs));
        WdnpZero(f->RxL2LengthCenterSamples,sizeof(f->RxL2LengthCenterSamples));
        WdnpZero(f->RxL2LengthIntervalSamples,sizeof(f->RxL2LengthIntervalSamples));
        WdnpZero(f->RxL2LengthTransition,sizeof(f->RxL2LengthTransition));
        f->RxL2LengthLastBucket=f->RxL2LengthLastBucketValid=0u;
        f->RxL2LengthPredictionUs=0.0;
        WdnpZero(f->RxL2ModeMeanUs,sizeof(f->RxL2ModeMeanUs));
        WdnpZero(f->RxL2ModeSamples,sizeof(f->RxL2ModeSamples));
        WdnpZero(f->RxL2ModeTransition,sizeof(f->RxL2ModeTransition));
        f->RxL2ModeLast=f->RxL2ModeLastValid=0u; f->RxL2ModePredictionUs=0.0;
        /* TX reverse-lag depends on RX timestamps; reset it with the RX source. */
        f->TxL2ReverseLagMeanUs=f->TxL2ReverseLagPredictionUs=0.0;
        f->TxL2ReverseLagSamples=0u;
        WdnpZero(f->RxL2EmpiricalResidualRing,sizeof(f->RxL2EmpiricalResidualRing));
        WdnpZero(f->RxL2EmpiricalResidualCount,sizeof(f->RxL2EmpiricalResidualCount));
        WdnpZero(f->RxL2EmpiricalResidualNext,sizeof(f->RxL2EmpiricalResidualNext));
        WdnpZero(f->RxL2EmpiricalOffsetUs,sizeof(f->RxL2EmpiricalOffsetUs));
        f->RxL2EmpiricalPendingForecastUs=0.0; f->RxL2EmpiricalPendingRegime=0u;
    }
}

static VOID npgb_l2_union_score(WDNP_GB_FLOW *f, BOOL outbound,
    UINT64 actual, UINT32 memory_mode, UINT32 fixed_share_mode, BOOL idle_gap)
{
    double *forecast,*error,(*regime_error)[WDNP_GB_L2_EXPERT_COUNT];
    UINT32 *samples,(*regime_samples)[WDNP_GB_L2_EXPERT_COUNT];
    UINT8 regime; UINT32 i;
    if(!f||actual==0u)return;
    if(outbound) {
        forecast=f->TxL2ExpertForecastUs; error=f->TxL2ExpertErrorEwmaUs;
        samples=f->TxL2ExpertSamples; regime_error=f->TxL2RegimeErrorEwmaUs;
        regime_samples=f->TxL2RegimeExpertSamples; regime=f->TxL2PendingRegime;
    } else {
        forecast=f->RxL2ExpertForecastUs; error=f->RxL2ExpertErrorEwmaUs;
        samples=f->RxL2ExpertSamples; regime_error=f->RxL2RegimeErrorEwmaUs;
        regime_samples=f->RxL2RegimeExpertSamples; regime=f->RxL2PendingRegime;
    }
    regime=WdnpGameBubbleL3ScoringRegime(regime);
    for(i=0u;i<WDNP_GB_L2_EXPERT_COUNT;i++) {
        if(npgb_double_valid(forecast[i])&&forecast[i]>0.0) {
            WdnpGameBubbleL3ScoreMeanLoss(forecast[i],(double)actual,&error[i],&samples[i]);
            WdnpGameBubbleL3ScoreMeanLoss(forecast[i],(double)actual,
                &regime_error[regime][i],&regime_samples[regime][i]);
        }
        forecast[i]=0.0;
    }
    {
        WDNP_GB_TECH_MEMORY_EXPERT_STATE *memory_state =
            outbound ? &f->Tech.TxMemoryExpert : &f->Tech.RxMemoryExpert;
        WDNP_GB_TECH_FIXED_SHARE_STATE *fixed_state =
            outbound ? &f->Tech.TxFixedShare : &f->Tech.RxFixedShare;
        (void)WdnpGameBubbleTechMemoryExpertScore(
            memory_state, memory_mode, (double)actual, idle_gap);
        if (idle_gap || fixed_share_mode == 0u ||
            fixed_share_mode > 2u || fixed_state->Mode != fixed_share_mode)
            WdnpGameBubbleTechFixedShareReset(fixed_state);
        else
            (void)WdnpGameBubbleTechFixedShareScore(
                fixed_state, (double)actual);
    }
}

static VOID npgb_l2_bias_score(WDNP_GB_FLOW *f, BOOL outbound, UINT64 actual)
{
    double *mean, *pending, residual;
    UINT32 *samples;
    UINT8 *pending_regime, regime;
    if(!f)return;
    if(outbound) {
        mean=f->TxL2BiasMeanUs; samples=f->TxL2BiasSamples;
        pending=&f->TxL2BiasPendingForecastUs;
        pending_regime=&f->TxL2BiasPendingRegime;
    } else {
        mean=f->RxL2BiasMeanUs; samples=f->RxL2BiasSamples;
        pending=&f->RxL2BiasPendingForecastUs;
        pending_regime=&f->RxL2BiasPendingRegime;
    }
    regime=*pending_regime;
    if(actual!=0u && regime<4u && npgb_double_valid(*pending) && *pending>0.0) {
        residual=(double)actual-*pending;
        if(samples[regime]==0u) mean[regime]=residual;
        else mean[regime]=0.85*mean[regime]+0.15*residual;
        if(!npgb_double_valid(mean[regime]))mean[regime]=0.0;
        if(samples[regime]<0xFFFFFFFFu)samples[regime]++;
    }
    *pending=0.0;
    *pending_regime=0u;
}

static double npgb_l2_bias_correct(double base, double mean_residual,
    UINT32 samples, UINT32 min_us, UINT32 max_us)
{
    double confidence, correction, limit, result;
    if(!npgb_double_valid(base)||base<=0.0||
       !npgb_double_valid(mean_residual)||samples<8u)return base;
    confidence=(double)samples/((double)samples+16.0);
    correction=confidence*mean_residual;
    limit=base*0.25;
    if(correction>limit)correction=limit;
    if(correction< -limit)correction= -limit;
    result=base+correction;
    if(min_us==0u)min_us=1u;
    if(max_us<min_us)max_us=min_us;
    if(result<(double)min_us)result=(double)min_us;
    if(result>(double)max_us)result=(double)max_us;
    return result;
}

static UINT8 npgb_l2_union_regime(WDNP_GB_FLOW *f, BOOL outbound,
    UINT64 actual, const NPGB_DIRECTION_CFG *dc)
{
    double level,variance,sigma,cv,deviation,threshold,relative_threshold,sigma_threshold;
    UINT32 burst,*streak; UINT8 *current,candidate;
    if(!f||!dc)return 0u;
    level=outbound?f->TxLevelUs:f->RxLevelUs;
    variance=outbound?f->TxVarUs:f->RxVarUs;
    burst=outbound?f->TxBurstCount:f->RxBurstCount;
    current=outbound?&f->TxL2Regime:&f->RxL2Regime;
    streak=outbound?&f->TxL2RegimeStreak:&f->RxL2RegimeStreak;
    sigma=variance>0.0?sqrt(variance):0.0; cv=level>1.0?sigma/level:0.0;
    deviation=fabs((double)actual-level);
    relative_threshold=level*(double)dc->ChangePointRelativeThresholdPermille/1000.0;
    sigma_threshold=sigma*(double)dc->ChangePointSigmaMultiplierPermille/1000.0;
    threshold=relative_threshold>sigma_threshold?relative_threshold:sigma_threshold;
    if((double)dc->ChangePointAbsoluteThresholdUs>threshold)
        threshold=(double)dc->ChangePointAbsoluteThresholdUs;
    candidate=WdnpGameBubbleL3ClassifyRegime(actual,dc->BurstIntervalThresholdUs,
        burst,deviation,threshold,cv,(double)dc->ChangePointRelativeThresholdPermille/1000.0);
    if(*current==0u&&candidate==2u&&deviation>2.5*threshold) {
        *current=candidate; *streak=0u;
    } else *current=WdnpGameBubbleL3AdvanceRegime(*current,candidate,streak);
    return *current;
}

static VOID npgb_l2_historical_observe(WDNP_GB_FLOW *f, BOOL outbound,
    UINT64 actual, BOOL idle_gap, const WDNP_CFG_GAME_BUBBLE *gc,
    const NPGB_DIRECTION_CFG *dc, double alpha, double beta, double variance_alpha)
{
    double *stable_mean,*gap_mean,*holt_level,*holt_trend,*holt_variance,*holt_prediction;
    UINT32 *stable_samples,*gap_samples,*fast_remaining,*warm_used,*fast_used;
    UINT32 *holt_samples,*holt_age;
    UINT8 *gap_pending,*holt_active;
    UINT8 regime;
    BOOL warm_enabled,holt_enabled;
    if(!f||!gc||!dc)return;
    warm_enabled=(gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_IDLE_WARM_START)==0u;
    holt_enabled=(gc->L2TechniqueDisableMask & WDNP_GB_L2_DISABLE_POST_GAP_HOLT)==0u;
    if(outbound) {
        stable_mean=&f->TxL2IdleCadenceMeanUs; stable_samples=&f->TxL2IdleCadenceSamples;
        gap_mean=&f->TxL2GapMeanUs; gap_samples=&f->TxL2GapSamples;
        fast_remaining=&f->TxL2IdleFastAdaptRemaining;
        warm_used=&f->TxL2IdleWarmStartUsed; fast_used=&f->TxL2IdleFastAdaptUsed;
        holt_level=&f->TxL2PostGapHoltLevelUs; holt_trend=&f->TxL2PostGapHoltTrendUs;
        holt_variance=&f->TxL2PostGapHoltVarianceUs2;
        holt_prediction=&f->TxL2PostGapHoltPredictionUs;
        holt_samples=&f->TxL2PostGapHoltSamples; holt_age=&f->TxL2PostGapHoltAge;
        gap_pending=&f->TxL2PostGapPending; holt_active=&f->TxL2PostGapActive;
        regime=f->TxL2Regime;
    } else {
        stable_mean=&f->RxL2IdleCadenceMeanUs; stable_samples=&f->RxL2IdleCadenceSamples;
        gap_mean=&f->RxL2GapMeanUs; gap_samples=&f->RxL2GapSamples;
        fast_remaining=&f->RxL2IdleFastAdaptRemaining;
        warm_used=&f->RxL2IdleWarmStartUsed; fast_used=&f->RxL2IdleFastAdaptUsed;
        holt_level=&f->RxL2PostGapHoltLevelUs; holt_trend=&f->RxL2PostGapHoltTrendUs;
        holt_variance=&f->RxL2PostGapHoltVarianceUs2;
        holt_prediction=&f->RxL2PostGapHoltPredictionUs;
        holt_samples=&f->RxL2PostGapHoltSamples; holt_age=&f->RxL2PostGapHoltAge;
        gap_pending=&f->RxL2PostGapPending; holt_active=&f->RxL2PostGapActive;
        regime=f->RxL2Regime;
    }
    if(idle_gap) {
        if(holt_enabled && actual!=0u) {
            if(*gap_samples==0u)*gap_mean=(double)actual;
            else *gap_mean=0.85*(*gap_mean)+0.15*(double)actual;
            if(!npgb_double_valid(*gap_mean))*gap_mean=0.0;
            if(*gap_samples<0xFFFFFFFFu)(*gap_samples)++;
        }
        *fast_remaining=warm_enabled?gc->ConfidenceMinSamples:0u;
        if(holt_enabled) {
            *gap_pending=1u; *holt_active=0u; *holt_age=0u;
            *holt_level=*holt_trend=*holt_variance=*holt_prediction=0.0;
            *holt_samples=0u;
        } else {
            *gap_pending=0u; *holt_active=0u; *holt_prediction=0.0;
        }
        return;
    }
    if((warm_enabled||holt_enabled) && regime==0u &&
       actual>=(UINT64)dc->PredictionMinIntervalUs &&
       actual<=(UINT64)dc->PredictionMaxIntervalUs) {
        if(*stable_samples==0u)*stable_mean=(double)actual;
        else *stable_mean=0.85*(*stable_mean)+0.15*(double)actual;
        if(!npgb_double_valid(*stable_mean))*stable_mean=0.0;
        if(*stable_samples<0xFFFFFFFFu)(*stable_samples)++;
    }
    if(!holt_enabled) {
        *gap_pending=0u; *holt_active=0u; *holt_prediction=0.0;
        return;
    }
    if(*gap_pending) {
        if(regime==0u && *stable_samples>=8u && *gap_samples!=0u &&
           npgb_double_valid(*stable_mean) && *stable_mean>0.0 &&
           npgb_double_valid(*gap_mean) && *gap_mean>*stable_mean*4.0 &&
           actual>=(UINT64)dc->PredictionMinIntervalUs &&
           actual<=(UINT64)dc->PredictionMaxIntervalUs) {
            *holt_level=(double)actual; *holt_trend=0.0; *holt_variance=0.0;
            *holt_samples=1u; *holt_age=1u; *holt_prediction=(double)actual;
            *gap_pending=0u; *holt_active=1u;
        }
        return;
    }
    if(*holt_active && regime==0u) {
        WdnpGameBubbleHoltStep(holt_level,holt_trend,holt_variance,
            holt_samples,alpha,beta,variance_alpha,actual);
        if(*holt_age<8u)*holt_prediction=(double)actual;
        else *holt_prediction=*holt_level+*holt_trend;
        if(*holt_age<0xFFFFFFFFu)(*holt_age)++;
        if(!npgb_double_valid(*holt_prediction)||*holt_prediction<=0.0)
            *holt_prediction=0.0;
    } else if(regime!=0u) {
        *holt_prediction=0.0;
    }
}

static VOID npgb_l2_empirical_score(WDNP_GB_FLOW *f, BOOL outbound, UINT64 actual)
{
    double (*ring)[32], *offset, *pending, residual, sorted[32], value;
    UINT32 *count,*next,n,i,j,k;
    UINT8 *pending_regime,regime;
    if(!f)return;
    if(outbound) {
        ring=f->TxL2EmpiricalResidualRing; count=f->TxL2EmpiricalResidualCount;
        next=f->TxL2EmpiricalResidualNext; offset=f->TxL2EmpiricalOffsetUs;
        pending=&f->TxL2EmpiricalPendingForecastUs;
        pending_regime=&f->TxL2EmpiricalPendingRegime;
    } else {
        ring=f->RxL2EmpiricalResidualRing; count=f->RxL2EmpiricalResidualCount;
        next=f->RxL2EmpiricalResidualNext; offset=f->RxL2EmpiricalOffsetUs;
        pending=&f->RxL2EmpiricalPendingForecastUs;
        pending_regime=&f->RxL2EmpiricalPendingRegime;
    }
    regime=*pending_regime;
    if(actual==0u || regime>=4u || !npgb_double_valid(*pending) || *pending<=0.0) {
        *pending=0.0; *pending_regime=0u;
        return;
    }
    residual=(double)actual-*pending;
    *pending=0.0; *pending_regime=0u;
    if(!npgb_double_valid(residual))return;
    ring[regime][next[regime]]=residual;
    next[regime]=(next[regime]+1u)%32u;
    if(count[regime]<32u)count[regime]++;
    n=count[regime];
    if(n<8u) { offset[regime]=0.0; return; }
    for(i=0u;i<n;i++)sorted[i]=ring[regime][i];
    for(i=1u;i<n;i++) {
        value=sorted[i]; j=i;
        while(j>0u && sorted[j-1u]>value) { sorted[j]=sorted[j-1u]; j--; }
        sorted[j]=value;
    }
    k=(UINT32)ceil(0.10*((double)n+1.0));
    if(k>0u)k--;
    if(k>=n)k=n-1u;
    offset[regime]=sorted[k]<0.0?-sorted[k]:0.0;
    if(!npgb_double_valid(offset[regime]))offset[regime]=0.0;
}

static VOID npgb_l2_reverse_lag_observe(WDNP_GB_FLOW *f, UINT64 now_us,
    UINT32 min_us, UINT32 max_us)
{
    double lag, predicted_tx, interval;
    if(!f||now_us==0u)return;
    f->TxL2ReverseLagPredictionUs=0.0;
    if(f->RxLastArrivalUs!=0u && now_us>f->RxLastArrivalUs) {
        lag=(double)(now_us-f->RxLastArrivalUs);
        if(npgb_double_valid(lag) && lag>=(double)min_us && lag<=(double)max_us) {
            if(f->TxL2ReverseLagSamples==0u)f->TxL2ReverseLagMeanUs=lag;
            else f->TxL2ReverseLagMeanUs=0.8*f->TxL2ReverseLagMeanUs+0.2*lag;
            if(!npgb_double_valid(f->TxL2ReverseLagMeanUs))
                f->TxL2ReverseLagMeanUs=0.0;
            if(f->TxL2ReverseLagSamples<0xFFFFFFFFu)f->TxL2ReverseLagSamples++;
        }
    }
    if(f->TxL2ReverseLagSamples<3u || f->RxNextArrivalUs<=now_us ||
       !npgb_double_valid(f->TxL2ReverseLagMeanUs) || f->TxL2ReverseLagMeanUs<=0.0)
        return;
    predicted_tx=(double)f->RxNextArrivalUs+f->TxL2ReverseLagMeanUs;
    interval=predicted_tx-(double)now_us;
    if(!npgb_double_valid(interval)||interval<(double)min_us||interval>(double)max_us)
        return;
    f->TxL2ReverseLagPredictionUs=interval;
}

static VOID npgb_l2_mode_observe(WDNP_GB_FLOW *f, BOOL outbound,
    UINT64 actual, BOOL idle_gap, const NPGB_DIRECTION_CFG *dc)
{
    double *mean,*prediction;
    UINT32 *samples,*transition;
    UINT8 *last_mode,*last_valid;
    UINT32 i,free_mode=4u,best_mode=4u,best_transition=0u;
    double best_distance=1.7976931348623157e308,tolerance;
    UINT8 mode,next_mode=0xFFu;
    if(!f||!dc)return;
    if(outbound) {
        mean=f->TxL2ModeMeanUs; samples=f->TxL2ModeSamples;
        transition=&f->TxL2ModeTransition[0][0];
        last_mode=&f->TxL2ModeLast; last_valid=&f->TxL2ModeLastValid;
        prediction=&f->TxL2ModePredictionUs;
    } else {
        mean=f->RxL2ModeMeanUs; samples=f->RxL2ModeSamples;
        transition=&f->RxL2ModeTransition[0][0];
        last_mode=&f->RxL2ModeLast; last_valid=&f->RxL2ModeLastValid;
        prediction=&f->RxL2ModePredictionUs;
    }
    *prediction=0.0;
    if(idle_gap || actual<(UINT64)dc->PredictionMinIntervalUs ||
       actual>(UINT64)dc->PredictionMaxIntervalUs) {
        *last_valid=0u;
        return;
    }
    for(i=0u;i<4u;i++) {
        if(samples[i]==0u) { if(free_mode==4u)free_mode=i; continue; }
        {
            double distance=fabs(mean[i]-(double)actual);
            if(distance<best_distance) { best_distance=distance; best_mode=i; }
        }
    }
    if(best_mode==4u)mode=(UINT8)(free_mode<4u?free_mode:0u);
    else {
        tolerance=mean[best_mode]*(double)dc->ChangePointRelativeThresholdPermille/1000.0;
        if(tolerance<(double)dc->ChangePointAbsoluteThresholdUs)
            tolerance=(double)dc->ChangePointAbsoluteThresholdUs;
        if(tolerance<1.0)tolerance=1.0;
        if(best_distance>tolerance && free_mode<4u)mode=(UINT8)free_mode;
        else mode=(UINT8)best_mode;
    }
    if(samples[mode]==0u)mean[mode]=(double)actual;
    else mean[mode]=0.8*mean[mode]+0.2*(double)actual;
    if(!npgb_double_valid(mean[mode]))mean[mode]=0.0;
    if(samples[mode]<0xFFFFFFFFu)samples[mode]++;
    if(*last_valid && *last_mode<4u) {
        UINT32 *cell=&transition[(UINT32)(*last_mode)*4u+mode];
        if(*cell<0xFFFFFFFFu)(*cell)++;
    }
    *last_mode=mode; *last_valid=1u;
    for(i=0u;i<4u;i++) {
        UINT32 n=transition[(UINT32)mode*4u+i];
        if(n>best_transition) { best_transition=n; next_mode=(UINT8)i; }
    }
    if(next_mode<4u && best_transition>=3u && samples[next_mode]>=3u &&
       npgb_double_valid(mean[next_mode]) &&
       mean[next_mode]>=(double)dc->PredictionMinIntervalUs &&
       mean[next_mode]<=(double)dc->PredictionMaxIntervalUs)
        *prediction=mean[next_mode];
}

static VOID npgb_l2_length_observe(WDNP_GB_FLOW *f, BOOL outbound,
    UINT32 pkt_len, UINT64 actual, BOOL idle_gap, const NPGB_DIRECTION_CFG *dc)
{
    double *centers,*interval_mean,*prediction;
    UINT32 *center_samples,*interval_samples,*transition;
    UINT8 *last_bucket,*last_valid;
    UINT32 i,free_bucket=4u,best_bucket=4u;
    double best_distance=1.7976931348623157e308,tolerance;
    UINT8 bucket,next_bucket=0xFFu;
    UINT32 best_transition=0u;
    if(!f||!dc||pkt_len==0u)return;
    if(outbound) {
        centers=f->TxL2LengthCenter; interval_mean=f->TxL2LengthIntervalMeanUs;
        center_samples=f->TxL2LengthCenterSamples; interval_samples=f->TxL2LengthIntervalSamples;
        transition=&f->TxL2LengthTransition[0][0];
        last_bucket=&f->TxL2LengthLastBucket; last_valid=&f->TxL2LengthLastBucketValid;
        prediction=&f->TxL2LengthPredictionUs;
    } else {
        centers=f->RxL2LengthCenter; interval_mean=f->RxL2LengthIntervalMeanUs;
        center_samples=f->RxL2LengthCenterSamples; interval_samples=f->RxL2LengthIntervalSamples;
        transition=&f->RxL2LengthTransition[0][0];
        last_bucket=&f->RxL2LengthLastBucket; last_valid=&f->RxL2LengthLastBucketValid;
        prediction=&f->RxL2LengthPredictionUs;
    }
    for(i=0u;i<4u;i++) {
        if(center_samples[i]==0u) { if(free_bucket==4u)free_bucket=i; continue; }
        {
            double distance=fabs(centers[i]-(double)pkt_len);
            if(distance<best_distance) { best_distance=distance; best_bucket=i; }
        }
    }
    if(best_bucket==4u)bucket=(UINT8)(free_bucket<4u?free_bucket:0u);
    else {
        tolerance=centers[best_bucket]*(double)dc->ChangePointRelativeThresholdPermille/1000.0;
        if(tolerance<1.0)tolerance=1.0;
        if(best_distance>tolerance && free_bucket<4u)bucket=(UINT8)free_bucket;
        else bucket=(UINT8)best_bucket;
    }
    if(center_samples[bucket]==0u)centers[bucket]=(double)pkt_len;
    else centers[bucket]=0.8*centers[bucket]+0.2*(double)pkt_len;
    if(center_samples[bucket]<0xFFFFFFFFu)center_samples[bucket]++;
    if(!idle_gap && *last_valid && *last_bucket<4u) {
        UINT32 *cell=&transition[(UINT32)(*last_bucket)*4u+bucket];
        if(*cell<0xFFFFFFFFu)(*cell)++;
    }
    if(!idle_gap && actual>=(UINT64)dc->PredictionMinIntervalUs &&
       actual<=(UINT64)dc->PredictionMaxIntervalUs) {
        if(interval_samples[bucket]==0u)interval_mean[bucket]=(double)actual;
        else interval_mean[bucket]=0.8*interval_mean[bucket]+0.2*(double)actual;
        if(!npgb_double_valid(interval_mean[bucket]))interval_mean[bucket]=0.0;
        if(interval_samples[bucket]<0xFFFFFFFFu)interval_samples[bucket]++;
    }
    *last_bucket=bucket; *last_valid=1u; *prediction=0.0;
    if(idle_gap)return;
    for(i=0u;i<4u;i++) {
        UINT32 transitions=transition[(UINT32)bucket*4u+i];
        if(transitions>best_transition) { best_transition=transitions; next_bucket=(UINT8)i; }
    }
    if(next_bucket<4u && best_transition>=3u && interval_samples[next_bucket]>=3u &&
       npgb_double_valid(interval_mean[next_bucket]) &&
       interval_mean[next_bucket]>=(double)dc->PredictionMinIntervalUs &&
       interval_mean[next_bucket]<=(double)dc->PredictionMaxIntervalUs)
        *prediction=interval_mean[next_bucket];
}

static VOID npgb_l2_grid_observe(WDNP_GB_FLOW *f, BOOL outbound,
    UINT64 now_us, UINT32 min_us, UINT32 max_us, BOOL idle_gap)
{
    UINT64 *arrival;
    UINT32 *count, i, n;
    double *prediction;
    double sum_x=0.0,sum_y=0.0,sum_xx=0.0,sum_xy=0.0;
    double denominator,slope,intercept,next_relative,last_relative,interval;
    UINT64 origin;
    if(!f||now_us==0u)return;
    if(outbound) {
        arrival=f->TxL2GridArrivalUs; count=&f->TxL2GridCount;
        prediction=&f->TxL2GridPredictionUs;
    } else {
        arrival=f->RxL2GridArrivalUs; count=&f->RxL2GridCount;
        prediction=&f->RxL2GridPredictionUs;
    }
    if(idle_gap) { *count=0u; *prediction=0.0; }
    if(*count!=0u && now_us<=arrival[*count-1u]) {
        *count=0u;
        *prediction=0.0;
    }
    if(*count<16u)arrival[(*count)++]=now_us;
    else {
        memmove(&arrival[0],&arrival[1],15u*sizeof(arrival[0]));
        arrival[15]=now_us;
    }
    *prediction=0.0;
    n=*count;
    if(n<4u)return;
    origin=arrival[0];
    for(i=0u;i<n;i++) {
        double x=(double)i;
        double y=(double)(arrival[i]-origin);
        sum_x+=x; sum_y+=y; sum_xx+=x*x; sum_xy+=x*y;
    }
    denominator=(double)n*sum_xx-sum_x*sum_x;
    if(!npgb_double_valid(denominator)||denominator<=0.0)return;
    slope=((double)n*sum_xy-sum_x*sum_y)/denominator;
    intercept=(sum_y-slope*sum_x)/(double)n;
    next_relative=intercept+slope*(double)n;
    last_relative=(double)(arrival[n-1u]-origin);
    interval=next_relative-last_relative;
    if(!npgb_double_valid(slope)||slope<=0.0||
       !npgb_double_valid(interval)||interval<=0.0)return;
    if(min_us==0u)min_us=1u;
    if(max_us<min_us)max_us=min_us;
    if(interval<(double)min_us)interval=(double)min_us;
    if(interval>(double)max_us)interval=(double)max_us;
    *prediction=interval;
}

/* Slots: Holt, Fast, Long, PLL, AR2, Cycle, Bayesian, RX Lag, legacy Pre,
 * Post ensemble, Best-of, adaptive selector, MAD Holt, MAD Fast, post-gap Holt. */
static double npgb_l2_union_predict(WDNP_GB_FLOW *f, BOOL outbound,
    double post, UINT32 min_us, UINT32 max_us, BOOL residual_correction_enabled,
    BOOL bias_correction_enabled, BOOL post_gap_holt_enabled, BOOL grid_enabled,
    BOOL length_enabled, BOOL mode_enabled, BOOL reverse_lag_enabled,
    BOOL empirical_quantile_enabled, double memory_candidate_us,
    UINT32 memory_mode, UINT32 fixed_share_mode, BOOL memory_drift_shadow,
    UINT32 packet_size, const WDNP_CFG_GAME_BUBBLE *gc,
    const NPGB_DIRECTION_CFG *dc)
{
    double candidate[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0};
    double error20[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0};
    double regime_error20[4][WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {{0}};
    double forecast20[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0};
    double fixed_candidates[WDNP_GB_TECH_FIXED_SHARE_EXPERTS] = {0};
    UINT32 samples20[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {0};
    UINT32 regime_samples20[4][WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT] = {{0}};
    double selected, result, fixed_share_prediction = 0.0;
    double *error, *forecast, (*regime_error)[WDNP_GB_L2_EXPERT_COUNT];
    UINT32 *samples, (*regime_samples)[WDNP_GB_L2_EXPERT_COUNT];
    UINT8 regime;
    double previous, covariance, variance;
    UINT32 residual_samples, i, r;
    double *bias_mean, *bias_pending;
    UINT32 *bias_samples;
    UINT8 *bias_pending_regime;
    WDNP_GB_TECH_MEMORY_EXPERT_STATE *memory_state;
    WDNP_GB_TECH_FIXED_SHARE_STATE *fixed_state;
    WDNP_GB_TECH_EXPERT_COMPARE_STATE *compare_state;
    UINT32 kalman_mode, conditional_mode;
    double kalman_candidate = 0.0, conditional_candidate = 0.0;
    BOOL kalman_valid = FALSE, conditional_valid = FALSE;
    BOOL memory_candidate_valid = FALSE;
    if (!f || !gc || !dc) return post;
    if (memory_mode > 2u) memory_mode = 0u;
    if (fixed_share_mode > 2u) fixed_share_mode = 0u;
    kalman_mode = outbound ? gc->TechKalmanOutboundMode : gc->TechKalmanInboundMode;
    conditional_mode = outbound ? gc->TechConditionalOutboundMode : gc->TechConditionalInboundMode;
    if (kalman_mode > 2u) kalman_mode = 0u;
    if (conditional_mode > 2u) conditional_mode = 0u;
    if (outbound) {
        candidate[0]=f->TxHoltPredIntervalUs; candidate[1]=f->TxFastPredIntervalUs;
        candidate[2]=f->TxLongPredIntervalUs; candidate[3]=f->TxPllPredIntervalUs;
        candidate[4]=f->TxAr2PredIntervalUs; candidate[5]=f->TxL2CyclePredIntervalUs;
        candidate[6]=f->TxL2BayesPredIntervalUs; candidate[8]=f->TxL2LegacyForecastUs;
        candidate[9]=post; candidate[10]=f->TxL2BestOfPredIntervalUs;
        candidate[11]=f->TxL2AdaptivePredIntervalUs;
        candidate[12]=f->TxL2Mad.HoltPredictionUs; candidate[13]=f->TxL2Mad.FastPredictionUs;
        candidate[14]=post_gap_holt_enabled?f->TxL2PostGapHoltPredictionUs:0.0;
        candidate[15]=grid_enabled?f->TxL2GridPredictionUs:0.0;
        candidate[16]=length_enabled?f->TxL2LengthPredictionUs:0.0;
        candidate[17]=mode_enabled?f->TxL2ModePredictionUs:0.0;
        candidate[18]=reverse_lag_enabled?f->TxL2ReverseLagPredictionUs:0.0;
        error=f->TxL2ExpertErrorEwmaUs; samples=f->TxL2ExpertSamples;
        regime_error=f->TxL2RegimeErrorEwmaUs; regime_samples=f->TxL2RegimeExpertSamples;
        forecast=f->TxL2ExpertForecastUs; regime=f->TxL2Regime;
        previous=f->TxL2RegimeResidualPreviousUs[regime];
        covariance=f->TxL2RegimeResidualCovariance[regime];
        variance=f->TxL2RegimeResidualVariance[regime];
        residual_samples=f->TxL2RegimeResidualSamples[regime];
        bias_mean=f->TxL2BiasMeanUs; bias_samples=f->TxL2BiasSamples;
        bias_pending=&f->TxL2BiasPendingForecastUs;
        bias_pending_regime=&f->TxL2BiasPendingRegime;
        memory_state=&f->Tech.TxMemoryExpert;
        fixed_state=&f->Tech.TxFixedShare;
        compare_state=&f->Tech.TxExpertCompare;
    } else {
        candidate[0]=f->RxHoltPredIntervalUs; candidate[1]=f->RxFastPredIntervalUs;
        candidate[2]=f->RxLongPredIntervalUs; candidate[3]=f->RxPllPredIntervalUs;
        candidate[4]=f->RxAr2PredIntervalUs; candidate[5]=f->RxL2CyclePredIntervalUs;
        candidate[6]=f->RxL2BayesPredIntervalUs; candidate[7]=f->LagPatternPredIntervalUs;
        candidate[8]=f->RxL2LegacyForecastUs; candidate[9]=post;
        candidate[10]=f->RxL2BestOfPredIntervalUs; candidate[11]=f->RxL2AdaptivePredIntervalUs;
        candidate[12]=f->RxL2Mad.HoltPredictionUs; candidate[13]=f->RxL2Mad.FastPredictionUs;
        candidate[14]=post_gap_holt_enabled?f->RxL2PostGapHoltPredictionUs:0.0;
        candidate[15]=grid_enabled?f->RxL2GridPredictionUs:0.0;
        candidate[16]=length_enabled?f->RxL2LengthPredictionUs:0.0;
        candidate[17]=mode_enabled?f->RxL2ModePredictionUs:0.0;
        candidate[18]=0.0;
        error=f->RxL2ExpertErrorEwmaUs; samples=f->RxL2ExpertSamples;
        regime_error=f->RxL2RegimeErrorEwmaUs; regime_samples=f->RxL2RegimeExpertSamples;
        forecast=f->RxL2ExpertForecastUs; regime=f->RxL2Regime;
        previous=f->RxL2RegimeResidualPreviousUs[regime];
        covariance=f->RxL2RegimeResidualCovariance[regime];
        variance=f->RxL2RegimeResidualVariance[regime];
        residual_samples=f->RxL2RegimeResidualSamples[regime];
        bias_mean=f->RxL2BiasMeanUs; bias_samples=f->RxL2BiasSamples;
        bias_pending=&f->RxL2BiasPendingForecastUs;
        bias_pending_regime=&f->RxL2BiasPendingRegime;
        memory_state=&f->Tech.RxMemoryExpert;
        fixed_state=&f->Tech.RxFixedShare;
        compare_state=&f->Tech.RxExpertCompare;
    }
    if (regime >= 4u) regime = 0u;
    memory_candidate_valid = WdnpGameBubbleTechMemoryExpertPublish(
        memory_state, memory_mode, memory_candidate_us, min_us, max_us);
    if (memory_candidate_valid && memory_mode == 2u &&
        !memory_drift_shadow)
        candidate[19] = memory_candidate_us;
    error20[19] = memory_state->ErrorMeanUs;
    samples20[19] = memory_state->Samples;

    /* N1/N6 are independent candidates. Shadow modes continue to publish and
     * score their forecasts, but only Active candidates enter the L2 union. */
    npgb_tech_publish_candidates(f, gc, dc, outbound, 2u, packet_size,
        post, &kalman_candidate, &kalman_valid,
        &conditional_candidate, &conditional_valid);
    if (kalman_mode == 2u && kalman_valid)
        candidate[20] = kalman_candidate;
    if (conditional_mode == 2u && conditional_valid)
        candidate[21] = conditional_candidate;
    error20[20] = compare_state->Kalman.EwmaUs;
    samples20[20] = compare_state->Kalman.Samples;
    error20[21] = compare_state->Conditional.EwmaUs;
    samples20[21] = compare_state->Conditional.Samples;

    for (i = 0u; i < WDNP_GB_L2_EXPERT_COUNT; ++i) {
        error20[i] = error[i];
        samples20[i] = samples[i];
        for (r = 0u; r < 4u; ++r) {
            regime_error20[r][i] = regime_error[r][i];
            regime_samples20[r][i] = regime_samples[r][i];
        }
        fixed_candidates[i] = candidate[i];
    }
    /* The Memory candidate participates in Active Fixed-Share only when
     * Pattern Memory itself is Active. Shadow Memory remains score-only. */
    if (memory_candidate_valid && !memory_drift_shadow &&
        (memory_mode == 2u || fixed_share_mode == 1u))
        fixed_candidates[19] = memory_candidate_us;
    fixed_candidates[20] = candidate[20];
    fixed_candidates[21] = candidate[21];

    result = WdnpGameBubbleL3BlendWithEvidenceMinN(
        candidate, error20, samples20, &regime_error20[0][0],
        &regime_samples20[0][0], WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT,
        3u, 9u, regime, min_us, max_us, forecast20, post, 1.0);
    memcpy(forecast, forecast20, sizeof(double) * WDNP_GB_L2_EXPERT_COUNT);

    /* Slot 9 remains the Post-path composite fallback, not an independent
     * voter. Best-of remains an ordinary candidate inside Fixed-Share. */
    if (fixed_share_mode == 0u) {
        WdnpGameBubbleTechFixedShareReset(fixed_state);
    } else if (WdnpGameBubbleTechFixedSharePublish(
        fixed_state, fixed_share_mode, fixed_candidates,
        WDNP_GB_TECH_FIXED_SHARE_EXPERTS, min_us, max_us,
        &fixed_share_prediction)) {
        if (fixed_share_mode == 2u)
            result = fixed_share_prediction;
    }
    if (fixed_share_mode != 2u) {
        double override_candidates[WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT];
        memcpy(override_candidates, candidate, sizeof(override_candidates));
        override_candidates[9] = 0.0;
        if (WdnpGameBubbleL3BestExpertOverrideN(
            override_candidates, error20, samples20,
            &regime_error20[0][0], &regime_samples20[0][0],
            WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT, regime,
            min_us, max_us, &selected))
            result = selected;
    }
    /* Unlike L3, Logic 2 applies residual correction in all four regimes and
     * does not apply the L3 0.5% suppression wrapper. */
    if(residual_correction_enabled)
        result=WdnpGameBubbleL3ResidualCorrection(result,previous,covariance,
            variance,residual_samples,min_us,max_us);
    if(bias_correction_enabled && npgb_double_valid(result) && result>0.0) {
        *bias_pending=result;
        *bias_pending_regime=regime;
        result=npgb_l2_bias_correct(result,bias_mean[regime],
            bias_samples[regime],min_us,max_us);
    } else {
        *bias_pending=0.0;
        *bias_pending_regime=0u;
    }
    if(empirical_quantile_enabled && npgb_double_valid(result) && result>0.0) {
        if(outbound) {
            f->TxL2EmpiricalPendingForecastUs=result;
            f->TxL2EmpiricalPendingRegime=regime;
        } else {
            f->RxL2EmpiricalPendingForecastUs=result;
            f->RxL2EmpiricalPendingRegime=regime;
        }
    } else if(outbound) {
        f->TxL2EmpiricalPendingForecastUs=0.0; f->TxL2EmpiricalPendingRegime=0u;
    } else {
        f->RxL2EmpiricalPendingForecastUs=0.0; f->RxL2EmpiricalPendingRegime=0u;
    }
    if(outbound)f->TxL2PendingRegime=regime;
    else f->RxL2PendingRegime=regime;
    return result;
}

static VOID npgb_l2_residual_reset(WDNP_GB_FLOW *f, BOOL outbound)
{
    if (!f) return;
    if (outbound) {
        f->TxL2ResidualMeanUs=f->TxL2ResidualM2Us2=f->TxL2ResidualVarianceUs2=0.0;
        f->TxL2IntervalMeanUs=f->TxL2ResidualPendingForecastUs=0.0;
        f->TxL2ResidualSamples=f->TxL2IntervalSamples=0u;
    } else {
        f->RxL2ResidualMeanUs=f->RxL2ResidualM2Us2=f->RxL2ResidualVarianceUs2=0.0;
        f->RxL2IntervalMeanUs=f->RxL2ResidualPendingForecastUs=0.0;
        f->RxL2ResidualSamples=f->RxL2IntervalSamples=0u;
    }
}
static VOID npgb_l2_residual_score(WDNP_GB_FLOW *f, BOOL outbound, UINT64 actual_us, BOOL learn_autocorrelation)
{
    double forecast, residual, delta, delta2;
    double *residual_mean, *m2, *variance, *interval_mean;
    UINT32 *residual_samples, *interval_samples;
    if (!f || actual_us==0u) return;
    if (outbound) {
        forecast=f->TxL2ResidualPendingForecastUs;
        residual_mean=&f->TxL2ResidualMeanUs; m2=&f->TxL2ResidualM2Us2;
        variance=&f->TxL2ResidualVarianceUs2; interval_mean=&f->TxL2IntervalMeanUs;
        residual_samples=&f->TxL2ResidualSamples; interval_samples=&f->TxL2IntervalSamples;
        f->TxL2ResidualPendingForecastUs=0.0;
    } else {
        forecast=f->RxL2ResidualPendingForecastUs;
        residual_mean=&f->RxL2ResidualMeanUs; m2=&f->RxL2ResidualM2Us2;
        variance=&f->RxL2ResidualVarianceUs2; interval_mean=&f->RxL2IntervalMeanUs;
        residual_samples=&f->RxL2ResidualSamples; interval_samples=&f->RxL2IntervalSamples;
        f->RxL2ResidualPendingForecastUs=0.0;
    }
    if (*interval_samples<0xFFFFFFFFu) {
        (*interval_samples)++;
        delta=(double)actual_us-*interval_mean;
        *interval_mean+=delta/(double)(*interval_samples);
        if (!npgb_double_valid(*interval_mean)||*interval_mean<=0.0) {
            *interval_mean=(double)actual_us;
            *interval_samples=1u;
        }
    }
    if (!npgb_double_valid(forecast)||forecast<=0.0) return;
    residual=(double)actual_us-forecast;
    if (learn_autocorrelation) {
        UINT8 regime=outbound?f->TxL2PendingRegime:f->RxL2PendingRegime;
        double *previous,*covariance,*ar_variance;
        UINT32 *ar_samples;
        if(regime>3u)regime=0u;
        if(outbound) {
            previous=&f->TxL2RegimeResidualPreviousUs[regime];
            covariance=&f->TxL2RegimeResidualCovariance[regime];
            ar_variance=&f->TxL2RegimeResidualVariance[regime];
            ar_samples=&f->TxL2RegimeResidualSamples[regime];
        } else {
            previous=&f->RxL2RegimeResidualPreviousUs[regime];
            covariance=&f->RxL2RegimeResidualCovariance[regime];
            ar_variance=&f->RxL2RegimeResidualVariance[regime];
            ar_samples=&f->RxL2RegimeResidualSamples[regime];
        }
        if(*ar_samples==0u) {
            *covariance=0.0; *ar_variance=(*previous)*(*previous);
        } else {
            const double a=0.20;
            *covariance=(1.0-a)*(*covariance)+a*(*previous)*residual;
            *ar_variance=(1.0-a)*(*ar_variance)+a*(*previous)*(*previous);
        }
        if(!npgb_double_valid(*covariance)||!npgb_double_valid(*ar_variance)||*ar_variance<0.0) {
            *covariance=0.0; *ar_variance=0.0; *ar_samples=0u;
        }
        *previous=residual;
        if(*ar_samples<0xFFFFFFFFu)(*ar_samples)++;
    }
    if (*residual_samples<0xFFFFFFFFu) {
        (*residual_samples)++;
        delta=residual-*residual_mean;
        *residual_mean+=delta/(double)(*residual_samples);
        delta2=residual-*residual_mean;
        *m2+=delta*delta2;
        if (*residual_samples>1u) *variance=*m2/(double)(*residual_samples-1u);
        else *variance=0.0;
        if (!npgb_double_valid(*residual_mean)||!npgb_double_valid(*m2)||
            !npgb_double_valid(*variance)||*variance<0.0) {
            *residual_mean=residual; *m2=0.0; *variance=0.0; *residual_samples=1u;
        }
    }
}
static VOID npgb_l2_residual_publish(WDNP_GB_FLOW *f, BOOL outbound, double base_forecast)
{
    if (!f) return;
    if (!npgb_double_valid(base_forecast)||base_forecast<=0.0) base_forecast=0.0;
    if (outbound) f->TxL2ResidualPendingForecastUs=base_forecast;
    else f->RxL2ResidualPendingForecastUs=base_forecast;
}

static VOID npgb_l2_make_effective_config(const WDNP_CFG_GAME_BUBBLE *src,
                                           WDNP_CFG_GAME_BUBBLE *dst)
{
    UINT32 mask;
    if (!src || !dst) return;
    *dst = *src;
    /* Logic 2 sigma deadline adjustment is ON by owner decision. The old
     * zero K default means unset here; bit 15 is the dedicated disable switch.
     * Preserve all explicit nonzero user values. This is L2-private config. */
    if (dst->L3DeadlineSigmaKPermille == 0u)
        dst->L3DeadlineSigmaKPermille = 180u;
    if (dst->L3DeadlineCvReferencePermille == 0u)
        dst->L3DeadlineCvReferencePermille = 88u;
    mask = src->L2TechniqueDisableMask;
    dst->EnableLongTimescalePrediction = (mask & WDNP_GB_L2_DISABLE_LONG_TIMESCALE) == 0u;
    dst->EnablePhaseLockedPrediction = (mask & WDNP_GB_L2_DISABLE_PHASE_PLL) == 0u;
    dst->EnableBayesianEnsemble = (mask & WDNP_GB_L2_DISABLE_BAYESIAN) == 0u;
    dst->EnableBestOfEnsemble = (mask & WDNP_GB_L2_DISABLE_BEST_OF) == 0u;
    dst->EnableAr2Prediction = (mask & WDNP_GB_L2_DISABLE_AR2) == 0u;
    dst->EnableLagPatternCorrelation = (mask & WDNP_GB_L2_DISABLE_LAG_PATTERN) == 0u;
    dst->EnableRobustStatistics = (mask & WDNP_GB_L2_DISABLE_MAD_CANDIDATES) == 0u;
    dst->EnableAdaptiveModelSelection = (mask & WDNP_GB_L2_DISABLE_ADAPTIVE_SELECTOR) == 0u;

    /* Logic 2 consumes the remaining prediction techniques independently
     * of their shared Enable* switches. These are not new mask-controlled
     * experts: existing config values still define thresholds and rates.
     * Scheduling-side recovery and stable-tick fallback are deliberately
     * preserved from the caller's config (work-order section 2.4), as is
     * the shared disagreement guard. */
    dst->InboundEnablePredictionCalibration = TRUE;
    dst->OutboundEnablePredictionCalibration = TRUE;
    dst->InboundEnableChangePointDetection = TRUE;
    dst->OutboundEnableChangePointDetection = TRUE;
    dst->EnableWilsonConfidenceCalibration = TRUE;
}



















static VOID WdnpGameBubbleOnPacketPost64641ad(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                             const WDNP_FLOW_KEY *key,
                             const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                             UINT32 pkt_len, UINT64 now_us)
{
    WDNP_GB_FLOW *f;
    double measured_rtt_us = 0.0;
    UINT64 idle_limit_us, prev, delta, model_delta, miss_limit_us;
    BOOL idle_gap;
    BOOL tx_prediction_event = FALSE;
    UINT32 model_logic;
    double alpha, beta;
    UINT32 iv_pm, jit_pm;
    double variance_alpha, prediction_error_alpha, arm_jitter_alpha;
    NPGB_DIRECTION_CFG direction_cfg;
    const WDNP_CFG_GAME_BUBBLE *gc;
    const NPGB_DIRECTION_CFG *dc;
    BOOL do_bayes, do_pll, do_long, do_long_state, do_robust, do_robust_state;
    WDNP_GB_AB_COUNTERS *ab = NULL;
    UINT32 ab_slot = 0u, ab_lead = 0u;
    UINT64 ab_deadline = 0u, ab_upper = 0u;
    double ab_error = 0.0;

    if (!gb || !key || !rtt_key || !gb->Cfg || !gb->Cfg->GameBubble.Enabled || now_us == 0) return;
    gc = &gb->Cfg->GameBubble;
    model_logic = (dir == 0) ? gc->OutboundUseResetBasedModelLogic :
                               gc->InboundUseResetBasedModelLogic;
    do_bayes = gc->EnableBayesianEnsemble;
    do_pll = gc->EnablePhaseLockedPrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_long = gc->EnableLongTimescalePrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_long_state = do_long || (gc->L3EnableLongTimescaleExpert &&
        model_logic == 3u && key->Protocol == WDNP_IPPROTO_UDP);
    do_robust = gc->EnableRobustStatistics && key->Protocol == WDNP_IPPROTO_UDP;
    /* Do not feed the legacy MAD clipper into L3's Holt/Fast inputs.
     * L3 learns from raw observations; the old clipper remains available
     * only through the established EnableRobustStatistics setting. */
    do_robust_state = do_robust;
    if ((dir == 0 && !gc->EnableOutbound) ||
        (dir != 0 && !gc->EnableInbound))
        return;
    npgb_get_direction_cfg(gc, dir == 0, &direction_cfg);
    dc = &direction_cfg;
    idle_limit_us = (UINT64)dc->IdleResetMs * 1000ULL;
    miss_limit_us = (UINT64)dc->PreemptMissTimeoutUs;
    /* Core aggregate telemetry keeps legacy shared smoothing coefficients. */
    iv_pm = gc->IntervalEwmaAlphaPermille;
    jit_pm = gc->JitterEwmaAlphaPermille;
    if (iv_pm > 1000u) iv_pm = 1000u;
    if (jit_pm > 1000u) jit_pm = 1000u;
    variance_alpha = (double)dc->VarianceEwmaAlphaPermille / 1000.0;
    prediction_error_alpha = (double)dc->PredictionErrorEwmaAlphaPermille / 1000.0;
    arm_jitter_alpha = (double)gc->ArmJitterEwmaAlphaPermille / 1000.0;
    if (variance_alpha < 0.0) variance_alpha = 0.0;
    if (variance_alpha > 1.5) variance_alpha = 1.5;
    if (prediction_error_alpha < 0.0) prediction_error_alpha = 0.0;
    if (prediction_error_alpha > 1.5) prediction_error_alpha = 1.5;
    if (arm_jitter_alpha < 0.0) arm_jitter_alpha = 0.0;
    if (arm_jitter_alpha > 1.0) arm_jitter_alpha = 1.0;
    alpha = (double)dc->IntervalEwmaAlphaPermille / 1000.0;
    beta  = (double)dc->JitterEwmaAlphaPermille / 1000.0;
    if (beta > alpha) beta = alpha;

    if (core) {
        if (dir == 0) {
            InterlockedIncrement64(&core->GamePacketsTx);
            InterlockedExchangeAdd64(&core->GameBytesTx, (LONG64)pkt_len);
        } else {
            InterlockedIncrement64(&core->GamePacketsRx);
            InterlockedExchangeAdd64(&core->GameBytesRx, (LONG64)pkt_len);
        }

        /* Sample the existing per-flow RTT tracker sparsely. Its RTT values
         * come from matched transport ACK timing, unlike TX/RX arrival gaps. */
        if (gc->EnableHighRttCompensation &&
            (gc->InboundEnableRttAdaptiveLead || gc->OutboundEnableRttAdaptiveLead) &&
            core->Cfg.RttTracker.Enabled &&
            ((InterlockedIncrement(&gb->RttProbeCounter) & 0x3F) == 0)) {
            WDNP_RTT_ENTRY rtt_entry;
            if (WdnpRttGet(&core->Rtt, rtt_key, &rtt_entry) &&
                npgb_double_valid(rtt_entry.MeanRttMs) &&
                rtt_entry.MeanRttMs > 0.0 &&
                rtt_entry.MeanRttMs <= 600000.0) {
                measured_rtt_us = rtt_entry.MeanRttMs * 1000.0;
            }
        }
    }

    EnterCriticalSection(&gb->Lock);
    if (measured_rtt_us > 0.0) {
        double a = (double)gc->RttBaselineAlphaPermille / 1000.0;
        if (a < 0.0) a = 0.0;
        if (a > 1.0) a = 1.0;
        if (gb->RttBaselineSamples == 0)
            gb->RttBaselineEwmaUs = measured_rtt_us;
        else
            gb->RttBaselineEwmaUs = (1.0 - a) * gb->RttBaselineEwmaUs +
                                     a * measured_rtt_us;
        if (gb->RttBaselineSamples < 0xFFFFFFFFu)
            gb->RttBaselineSamples++;
    }
    f = npgb_find(gb, key, TRUE);
    if (!f) { LeaveCriticalSection(&gb->Lock); return; }
    f->LastSeenMs = WdnpNowMs();

    if (dir == 0) {
        /* ─── C2S (TX) ─── */
        prev = f->TxLastArrivalUs;
        InterlockedIncrement64(&gb->TotalPktsTx);
        if (key->Protocol == WDNP_IPPROTO_UDP &&
            (model_logic == 1u || model_logic == 3u)) {
            ab_slot = model_logic == 3u ? 1u : 0u;
            ab = &gb->TxAB[ab_slot];
            ab_deadline = f->TxEligibleDeadlineUs;
            if (ab_deadline != 0u) {
                InterlockedIncrement64(&ab->EligibleAtArrival);
                ab_lead = WdnpGameBubbleGetEffectiveLeadUs(gb,TRUE);
                ab_upper = ab_deadline + (UINT64)dc->PreemptMissTimeoutUs;
                if (now_us >= (ab_deadline > (UINT64)ab_lead ?
                               ab_deadline-(UINT64)ab_lead : 0u) &&
                    now_us <= ab_upper)
                    InterlockedIncrement64(&ab->InsideSpinWindow);
            }
            if (prev != 0u && f->TxNextArrivalUs != 0u) {
                ab_error = (double)npgb_absdiff_u64(now_us,f->TxNextArrivalUs);
                if (ab->FinalForecastMaeSamples == 0u)
                    ab->FinalForecastMaeEwmaUs = ab_error;
                else
                    ab->FinalForecastMaeEwmaUs =
                        0.8*ab->FinalForecastMaeEwmaUs+0.2*ab_error;
                if (ab->FinalForecastMaeSamples < 0xFFFFFFFFFFFFFFFFULL)
                    ab->FinalForecastMaeSamples++;
            }
        }
        if (prev == 0) {
            f->TxLastArrivalUs = now_us;
            f->TxEligibleDeadlineUs = 0;
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        if (now_us <= prev) {
            if (now_us < prev &&
                !WdnpGameBubbleHybridPreservesTimestampRollback(
                    model_logic, dc->TimestampRollbackContinuity)) {
                f->TxLastArrivalUs = now_us;
                if (do_bayes) npgb_bayes_reset(f, TRUE);
                if (do_pll)
                    npgb_phase_pll_clear(f, TRUE);
                npgb_l3_reset(f, TRUE);
                f->TxLevelUs = f->TxTrendUs = f->TxVarUs = 0.0;
                f->TxSamples = f->TxPredErrors = 0;
                f->TxPredErrSumUs = f->TxNextArrivalUs = 0;
                f->TxEligibleDeadlineUs = 0;
                f->TxPredErrEwmaUs = 0.0;
                f->TxBurstCount = 0;
                f->TxFastLevelUs = f->TxHoltPredIntervalUs = 0.0;
                f->TxFastPredIntervalUs = 0.0;
                f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
                f->TxFastSamples = f->TxHoltErrSamples = f->TxFastErrSamples = 0;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
                f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
                f->TxEnsembleCalHitRatePct = 0.0;
                f->TxHoltCalSamples = f->TxFastCalSamples = 0;
                f->TxEnsembleCalSamples = 0;
                f->TxEnsemblePredIntervalUs = 0.0;
                if (do_long_state) {
                    f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                    f->TxLongSamples = f->TxLongErrSamples = 0;
                }
                if (do_robust_state) npgb_robust_reset(TRUE, f, TRUE);
                f->TxArmed = FALSE;
            }
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_error_contribution_locked(gb, f, TRUE);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        f->TxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->TxNextArrivalUs, idle_limit_us);
        if (!idle_gap && model_logic == 3u &&
            f->TxSamples >= dc->PredictionErrorMinSamples && delta >= idle_limit_us)
            idle_gap = TRUE;
        npgb_tech_observe_interval(f, gc, dc, TRUE, model_logic, delta, idle_gap);
        /* Score the forecast even when this arrival is classified as an idle gap.
         * It is still the outcome of the pending deadline; discarding it prevents
         * the recurrence expert from learning whether its gap forecast was right. */
        if (model_logic == 3u) npgb_l3_score(f, TRUE, delta, dc);
        else npgb_l3_discard_pending(f, TRUE, delta, dc, FALSE);
        if (model_logic == 3u && idle_gap)
            npgb_ar2_reset(f, TRUE);
        else
            npgb_ar2_observe(f, gc, TRUE, delta,
                (delta < dc->BurstIntervalThresholdUs ||
                 f->TxBurstCount >= dc->BurstMinConsecutiveIntervals),
                FALSE, dc->PredictionMinIntervalUs,
                dc->PredictionMaxIntervalUs);
        f->TxLastIntervalUs = delta;
        f->TxIntervalObservedAtUs = now_us;
        if (!idle_gap && gc->EnableOutboundTailErrorLead) {
            double prior = f->TxEnsemblePredIntervalUs;
            if (prior > 0.0 && npgb_double_valid(prior))
                npgb_tail_error_record_locked(gb, TRUE,
                    (UINT64)fabs((double)delta - prior));
        }
        if (gc->EnablePredictionErrorRecovery && f->TxRecoveryActive)
            npgb_recovery_observe(TRUE, &f->TxRecoveryActive, &f->TxRecoverySamples,
                f->TxEnsemblePredIntervalUs, delta, gc);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) f->TxBurstCount++;
        }
        else f->TxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, TRUE, do_bayes, do_pll, do_long_state, do_robust_state);
                npgb_recompute_deadline_caches_locked(gb);
                npgb_update_error_contribution_locked(gb, f, TRUE);
                npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
                LeaveCriticalSection(&gb->Lock);
                return;
            }
            f->TxBurstCount = 0;
            if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        /* Mode 2 observes every TX interval, but only grants a scheduling
         * deadline to a qualified burst or a sustained change-point event.
         * Isolated jitter/outliers do not qualify as irregular traffic. */
        if (gc->OutboundUseResetBasedModelLogic == 2u) {
            if (f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
                tx_prediction_event = TRUE;
            } else {
                tx_prediction_event = npgb_change_point((double)delta,
                    f->TxLevelUs, f->TxVarUs,
                    &f->TxShiftUpCount, &f->TxShiftDownCount, dc);
            }
        }

        /* Prediction error + exactly-once armed hit/miss accounting. */
        if (f->TxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->TxNextArrivalUs);
            UINT64 confidence_ae = ae;
            if (model_logic == 3u &&
                npgb_double_valid(f->TxL3LastIncumbentForecastUs) &&
                f->TxL3LastIncumbentForecastUs > 0.0) {
                double incumbent_error = fabs((double)delta -
                    f->TxL3LastIncumbentForecastUs);
                if (npgb_double_valid(incumbent_error) &&
                    incumbent_error < (double)UINT64_MAX)
                    confidence_ae = (UINT64)incumbent_error;
            }
            if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples) {
                npgb_add_u64_sat(&f->TxPredErrSumUs, confidence_ae);
                if (f->TxPredErrors < 0xFFFFFFFFu) f->TxPredErrors++;
                f->TxPredErrEwmaUs = (f->TxPredErrEwmaUs <= 0.0) ?
                    (double)confidence_ae : ((1.0 - prediction_error_alpha) *
                    f->TxPredErrEwmaUs + prediction_error_alpha * (double)confidence_ae);
                if (!npgb_double_valid(f->TxPredErrEwmaUs) || f->TxPredErrEwmaUs < 0.0) f->TxPredErrEwmaUs = 0.0;
            }
            if (f->TxArmed) {
                UINT64 eff_tx_w = (f->TxEffectiveWindowUs != 0)
                                    ? (UINT64)f->TxEffectiveWindowUs
                                    : (gc->EnableAdaptiveWindow ? (UINT64)gb->TxAdaptiveWindowUs : (UINT64)gc->OutboundPreemptWindowUs);
                if (ae <= eff_tx_w) {
                    InterlockedIncrement64(&gb->ArmedHits);
                    InterlockedIncrement64(&gb->TxArmedHits);
                    npgb_add_u64_sat(&f->TxArmedHits, 1ULL);
                    if (!idle_gap)
                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *
                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;
                } else if (ae >= miss_limit_us) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->TxArmedMisses);
                    npgb_add_u64_sat(&f->TxArmedMisses, 1ULL);
                }
            } else if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples) {
                gb->PreArmJitterUs = (1.0 - arm_jitter_alpha) *
                    gb->PreArmJitterUs + arm_jitter_alpha * (double)ae;
            }
        }

        {
            BOOL tx_change_point = FALSE;
            double tx_holt_pred_before = f->TxHoltPredIntervalUs;
            double tx_fast_pred_before = f->TxFastPredIntervalUs;
            double tx_long_pred_before = f->TxLongPredIntervalUs;
            double tx_pll_pred_before = f->TxPllPredIntervalUs;
            double tx_ensemble_pred_before = f->TxEnsemblePredIntervalUs;
            if (idle_gap) {
                tx_change_point = TRUE;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            } else if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) {
                tx_change_point = npgb_change_point((double)delta,
                    f->TxLevelUs, f->TxVarUs,
                    &f->TxShiftUpCount, &f->TxShiftDownCount, dc);
            } else {
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (model_logic == 3u)
                tx_change_point = npgb_bocpd_change_point(
                    f, TRUE, model_logic, now_us, delta, idle_gap, gc) ||
                    tx_change_point;
            if (tx_change_point) {
                if (model_logic == 3u)
                    WdnpGameBubbleTechBocpdReset(&f->Tech.TxBocpd);
                f->TxL3ResidualPreviousUs=0.0;
                f->TxL3ResidualCovariance=0.0;
                f->TxL3ResidualVariance=0.0;
                f->TxL3ResidualSamples=0u;
                npgb_ar2_reset(f, TRUE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->TxRecoveryActive = TRUE;
                    f->TxRecoverySamples = 0;
                }
                /* Seed a long-gap transition from the prior burst cadence.
                 * On the first post-gap sample, preserve that seed as one
                 * prior observation and assimilate the new interval with alpha. */
                {
                    BOOL tx_seed_warm = (model_logic == 3u && delta >= idle_limit_us &&
                        npgb_double_valid(f->TxLevelUs) && f->TxLevelUs > 0.0);
                    BOOL tx_preserve_warm = (model_logic == 3u &&
                        f->TxL3WarmStartPending && delta < idle_limit_us);
                    if (tx_seed_warm) {
                        model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                            (UINT64)f->TxLevelUs, dc->PredictionMinIntervalUs,
                            dc->PredictionMaxIntervalUs);
                        f->TxL3WarmStartPending = TRUE;
                    }
                    if (!tx_preserve_warm) {
                        f->TxLevelUs = (double)model_delta;
                        f->TxFastLevelUs = (double)model_delta;
                        f->TxSamples = tx_seed_warm ? 1u : 0u;
                        f->TxFastSamples = tx_seed_warm ? 1u : 0u;
                    }
                    f->TxTrendUs = f->TxVarUs = 0.0;
                    f->TxHoltPredIntervalUs = f->TxLevelUs;
                    f->TxFastPredIntervalUs = f->TxFastLevelUs;
                    f->TxEnsemblePredIntervalUs = (double)model_delta;
                }
                f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
                f->TxHoltErrSamples = f->TxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
                f->TxEnsembleCalHitRatePct = 0.0;
                f->TxHoltCalSamples = f->TxFastCalSamples = 0;
                f->TxEnsembleCalSamples = 0;
                if (do_long_state) {
                    f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                    f->TxLongSamples = f->TxLongErrSamples = 0;
                }
                f->TxPredErrEwmaUs = 0.0;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (tx_change_point || (!dc->BayesianBurstLearning &&
                    f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, TRUE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!tx_change_point && (dc->BayesianBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (tx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(tx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesHoltHits, &f->TxBayesHoltTrials);
                npgb_bayes_score(tx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesFastHits, &f->TxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(tx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesLongHits, &f->TxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(tx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesPllHits, &f->TxBayesPllTrials);
                }
            }
            if (do_robust_state) {
                if (tx_change_point || (!dc->RobustBurstLearning && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_robust_reset(TRUE, f, TRUE);
                else
                    model_delta = npgb_robust_clip(TRUE, f, TRUE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
            }
            /* Long-timescale cadence learns every raw interval independently of the
             * short-term robust filter; only idle gaps are bounded for reseeding. */
            if (do_long_state && !dc->LongTimescaleBurstLearning &&
                f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                f->TxLongSamples = f->TxLongErrSamples = 0;
            }
            if (do_long_state && (dc->LongTimescaleBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = dc->LongTimescaleRawCadence ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!tx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(tx_long_pred_before) &&
                        tx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - tx_long_pred_before);
                        f->TxLongPredErrEwmaUs = (f->TxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->TxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->TxLongPredErrEwmaUs) || f->TxLongPredErrEwmaUs < 0.0) f->TxLongPredErrEwmaUs = 0.0;
                        if (f->TxLongErrSamples < 0xFFFFFFFFu) f->TxLongErrSamples++;
                    }
                    if (f->TxLongSamples == 0 || !npgb_double_valid(f->TxLongLevelUs) ||
                        f->TxLongLevelUs <= 0.0)
                        f->TxLongLevelUs = (double)long_sample;
                    else
                        f->TxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->TxLongLevelUs;
                    if (f->TxLongSamples < 0xFFFFFFFFu) f->TxLongSamples++;
                    f->TxLongPredIntervalUs = f->TxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && tx_change_point))
                    npgb_phase_pll_clear(f, TRUE);
                else
                    npgb_phase_pll_update(f, TRUE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!idle_gap && (!tx_change_point || dc->ChangePointPriorForecastCalibration)) {
                npgb_calibration_update(tx_holt_pred_before, (double)delta, dc,
                    &f->TxHoltCalHitRatePct, &f->TxHoltCalSamples);
                npgb_calibration_update(tx_fast_pred_before, (double)delta, dc,
                    &f->TxFastCalHitRatePct, &f->TxFastCalSamples);
                npgb_calibration_update(
                    (model_logic == 3u && f->TxL3LastIncumbentForecastUs > 0.0) ?
                        f->TxL3LastIncumbentForecastUs : tx_ensemble_pred_before,
                    (double)delta, dc,
                    &f->TxEnsembleCalHitRatePct, &f->TxEnsembleCalSamples);
            }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_holt_pred_before) &&
            tx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - tx_holt_pred_before);
            f->TxHoltPredErrEwmaUs = (f->TxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxHoltPredErrEwmaUs) || f->TxHoltPredErrEwmaUs < 0.0) f->TxHoltPredErrEwmaUs = 0.0;
            if (f->TxHoltErrSamples < 0xFFFFFFFFu) f->TxHoltErrSamples++;
        }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_fast_pred_before) &&
            tx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - tx_fast_pred_before);
            f->TxFastPredErrEwmaUs = (f->TxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxFastPredErrEwmaUs) || f->TxFastPredErrEwmaUs < 0.0) f->TxFastPredErrEwmaUs = 0.0;
            if (f->TxFastErrSamples < 0xFFFFFFFFu) f->TxFastErrSamples++;
        }
        {
            double fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
            if (fast_alpha < alpha) fast_alpha = alpha;
            WdnpGameBubbleFastStep(&f->TxFastLevelUs,&f->TxFastSamples,
                                  fast_alpha,model_delta);
        }
        }

        npgb_holt(&f->TxLevelUs, &f->TxTrendUs, &f->TxVarUs,
                   &f->TxSamples, alpha, beta, variance_alpha, model_delta);

        /* Burst mode remains authoritative. Otherwise blend Holt/trend and
         * fast EWMA by their independently measured recent forecast errors. */
        {
            double p;
            double holt_p = f->TxLevelUs + f->TxTrendUs;
            double fast_p = f->TxFastLevelUs;
            /* Reset-based prediction keeps Holt/Fast as the short-term base; auxiliary
             * models contribute when their retained history is valid. */
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->TxLongPredIntervalUs,
                    f->TxPllPredIntervalUs,
                    f->TxBayesHoltHits, f->TxBayesHoltTrials,
                    f->TxBayesFastHits, f->TxBayesFastTrials,
                    f->TxBayesLongHits, f->TxBayesLongTrials,
                    f->TxBayesPllHits, f->TxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
            } else if (f->TxHoltErrSamples >= 2 && f->TxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he, fe, holt_weight, fast_weight, denom;
                (void)WdnpGameBubbleHoltFastWeights(
                    f->TxHoltPredErrEwmaUs,f->TxFastPredErrEwmaUs,
                    f->TxHoltErrSamples,f->TxFastErrSamples,
                    f->TxHoltCalHitRatePct,f->TxFastCalHitRatePct,
                    f->TxHoltCalSamples,f->TxFastCalSamples,
                    dc->EnablePredictionCalibration,dc->CalibrationMinSamples,
                    &he,&fe,&holt_weight,&fast_weight,&denom);
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->TxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->TxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->TxLongPredIntervalUs) &&
                        f->TxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxLongPredErrEwmaUs)) {
                        double long_error = f->TxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->TxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->TxPllSamples >= gc->PhasePllMinSamples &&
                        f->TxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->TxPllPredIntervalUs) && f->TxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->TxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->TxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble && do_long && do_pll &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->TxLongPredIntervalUs, f->TxPllPredIntervalUs };
                double errors[4] = { f->TxHoltPredErrEwmaUs,
                    f->TxFastPredErrEwmaUs, f->TxLongPredErrEwmaUs,
                    f->TxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->TxHoltErrSamples,
                    f->TxFastErrSamples,
                    (f->TxLongSamples < f->TxLongErrSamples) ? f->TxLongSamples : f->TxLongErrSamples,
                    (f->TxPllSamples < f->TxPllErrSamples) ? f->TxPllSamples : f->TxPllErrSamples
                };
                double best_prediction;
                if (npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction))
                    p = best_prediction;
            }
            f->TxHoltPredIntervalUs = holt_p;
            f->TxFastPredIntervalUs = fast_p;
            if (model_logic != 3u && WdnpGameBubbleShouldUseAdaptiveModelSelection(
                    model_logic, gc->EnableAdaptiveModelSelection))
                npgb_adaptive_model_select(f, gc, TRUE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    WdnpGameBubbleShouldUseAdaptiveModelSelection(
                        model_logic, gc->EnableAdaptiveModelSelection));
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, TRUE, &p,
                    f->TxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->TxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->TxLevelUs, f->TxVarUs, f->TxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->TxHoltPredIntervalUs = f->TxLevelUs + f->TxTrendUs;
            f->TxFastPredIntervalUs = f->TxFastLevelUs;
            if (model_logic == 3u) {
                UINT8 regime = f->TxL3Regime;
                p = npgb_l3_predict(gb, f, TRUE,
                    key->Protocol == WDNP_IPPROTO_UDP, p,
                    f->TxHoltPredIntervalUs, f->TxFastPredIntervalUs,
                    (do_long_state && regime == 3u) ? f->TxLongPredIntervalUs : 0.0,
                    do_pll ? f->TxPllPredIntervalUs : 0.0,
                    gc->EnableAr2Prediction ? f->TxAr2PredIntervalUs : 0.0,
                    gc->L3EnableCycleExpert ? npgb_l3_cycle_predict(f,TRUE,regime,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs) : 0.0, regime, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs);
            }
            {
                double kalman_candidate = 0.0, conditional_candidate = 0.0;
                BOOL kalman_valid = FALSE, conditional_valid = FALSE;
                npgb_tech_publish_candidates(f, gc, dc, TRUE, model_logic,
                    pkt_len, p, &kalman_candidate, &kalman_valid,
                    &conditional_candidate, &conditional_valid);
                (void)kalman_valid;
                (void)conditional_valid;
                p = npgb_tech_select_candidate(f, gc, TRUE, model_logic,
                    p, kalman_candidate, conditional_candidate);
            }
            f->TxEnsemblePredIntervalUs = p;
            f->TxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }
        f->TxArmed = FALSE;

        if (core) {
            npgb_update_aggregate(core,
                                  &core->GameTxIntervalEwmaUs,
                                  &core->GameTxJitterEwmaUs,
                                  &core->GameTxIntervalSumUs,
                                  &core->GameTxIntervalSamples,
                                  &core->GameTxIntervalMaxUs,
                                  delta, iv_pm, jit_pm);
        }
    } else {
        /* ─── S2C (RX) ─── */
        prev = f->RxLastArrivalUs;
        InterlockedIncrement64(&gb->TotalPktsRx);
        if (model_logic == 1u || model_logic == 3u) {
            ab_slot = model_logic == 3u ? 1u : 0u;
            ab = &gb->RxAB[ab_slot];
            ab_deadline = f->RxEligibleDeadlineUs;
            if (ab_deadline != 0u) {
                InterlockedIncrement64(&ab->EligibleAtArrival);
                ab_lead = WdnpGameBubbleGetEffectiveLeadUs(gb,FALSE);
                ab_upper = ab_deadline + (UINT64)dc->PreemptMissTimeoutUs;
                if (now_us >= (ab_deadline > (UINT64)ab_lead ?
                               ab_deadline-(UINT64)ab_lead : 0u) &&
                    now_us <= ab_upper)
                    InterlockedIncrement64(&ab->InsideSpinWindow);
            }
            if (prev != 0u && f->RxNextArrivalUs != 0u) {
                ab_error = (double)npgb_absdiff_u64(now_us,f->RxNextArrivalUs);
                if (ab->FinalForecastMaeSamples == 0u)
                    ab->FinalForecastMaeEwmaUs = ab_error;
                else
                    ab->FinalForecastMaeEwmaUs =
                        0.8*ab->FinalForecastMaeEwmaUs+0.2*ab_error;
                if (ab->FinalForecastMaeSamples < 0xFFFFFFFFFFFFFFFFULL)
                    ab->FinalForecastMaeSamples++;
            }
        }
        if (prev == 0) {
            f->RxLastArrivalUs = now_us;
            f->RxEligibleDeadlineUs = 0;
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_rx_lead_error_for_flow_locked(gb, f);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        if (now_us <= prev) {
            if (now_us < prev &&
                !WdnpGameBubbleHybridPreservesTimestampRollback(
                    model_logic, dc->TimestampRollbackContinuity)) {
                f->RxLastArrivalUs = now_us;
                if (do_bayes) npgb_bayes_reset(f, FALSE);
                if (do_pll)
                    npgb_phase_pll_clear(f, FALSE);
                npgb_l3_reset(f, FALSE);
                f->RxLevelUs = f->RxTrendUs = f->RxVarUs = 0.0;
                f->RxSamples = f->RxPredErrors = 0;
                f->RxPredErrSumUs = f->RxNextArrivalUs = 0;
                f->RxEligibleDeadlineUs = 0;
                f->RxPredErrEwmaUs = 0.0;
                f->RxBurstCount = 0;
                f->RxFastLevelUs = f->RxHoltPredIntervalUs = 0.0;
                f->RxFastPredIntervalUs = 0.0;
                f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
                f->RxFastSamples = f->RxHoltErrSamples = f->RxFastErrSamples = 0;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
                f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
                f->RxEnsembleCalHitRatePct = 0.0;
                f->RxHoltCalSamples = f->RxFastCalSamples = 0;
                f->RxEnsembleCalSamples = 0;
                f->RxEnsemblePredIntervalUs = 0.0;
                if (do_long_state) {
                    f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                    f->RxLongSamples = f->RxLongErrSamples = 0;
                }
                if (do_robust_state) npgb_robust_reset(TRUE, f, FALSE);
                f->RxArmed = FALSE;
            }
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_error_contribution_locked(gb, f, FALSE);
            npgb_update_rx_lead_error_for_flow_locked(gb, f);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        f->RxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        f->RxLastIntervalUs = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->RxNextArrivalUs, idle_limit_us);
        if (!idle_gap && model_logic == 3u &&
            f->RxSamples >= dc->PredictionErrorMinSamples && delta >= idle_limit_us)
            idle_gap = TRUE;
        npgb_tech_observe_interval(f, gc, dc, FALSE, model_logic, delta, idle_gap);
        /* Inbound idle gaps are scored against the pending prediction too. */
        if (model_logic == 3u) npgb_l3_score(f, FALSE, delta, dc);
        else npgb_l3_discard_pending(f, FALSE, delta, dc, FALSE);
        if (model_logic == 3u && idle_gap)
            npgb_ar2_reset(f, FALSE);
        else
            npgb_ar2_observe(f, gc, FALSE, delta,
                (delta < dc->BurstIntervalThresholdUs ||
                 f->RxBurstCount >= dc->BurstMinConsecutiveIntervals),
                FALSE, dc->PredictionMinIntervalUs,
                dc->PredictionMaxIntervalUs);
        npgb_lag_pattern_observe(f, gc, now_us, delta,
            dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        if (!idle_gap && gc->EnableInboundTailErrorLead) {
            double prior = f->RxEnsemblePredIntervalUs;
            if (prior > 0.0 && npgb_double_valid(prior))
                npgb_tail_error_record_locked(gb, FALSE,
                    (UINT64)fabs((double)delta - prior));
        }
        if (gc->EnablePredictionErrorRecovery && f->RxRecoveryActive)
            npgb_recovery_observe(TRUE, &f->RxRecoveryActive, &f->RxRecoverySamples,
                f->RxEnsemblePredIntervalUs, delta, gc);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) f->RxBurstCount++;
        }
        else f->RxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, FALSE, do_bayes, do_pll, do_long_state, do_robust_state);
                npgb_recompute_deadline_caches_locked(gb);
                npgb_update_error_contribution_locked(gb, f, FALSE);
                npgb_update_rx_lead_error_for_flow_locked(gb, f);
                npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
                LeaveCriticalSection(&gb->Lock);
                return;
            }
            f->RxBurstCount = 0;
            if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        if (f->RxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->RxNextArrivalUs);
            UINT64 confidence_ae = ae;
            if (model_logic == 3u &&
                npgb_double_valid(f->RxL3LastIncumbentForecastUs) &&
                f->RxL3LastIncumbentForecastUs > 0.0) {
                double incumbent_error = fabs((double)delta -
                    f->RxL3LastIncumbentForecastUs);
                if (npgb_double_valid(incumbent_error) &&
                    incumbent_error < (double)UINT64_MAX)
                    confidence_ae = (UINT64)incumbent_error;
            }
            if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples) {
                npgb_add_u64_sat(&f->RxPredErrSumUs, confidence_ae);
                if (f->RxPredErrors < 0xFFFFFFFFu) f->RxPredErrors++;
                f->RxPredErrEwmaUs = (f->RxPredErrEwmaUs <= 0.0) ?
                    (double)confidence_ae : ((1.0 - prediction_error_alpha) *
                    f->RxPredErrEwmaUs + prediction_error_alpha * (double)confidence_ae);
                if (!npgb_double_valid(f->RxPredErrEwmaUs) || f->RxPredErrEwmaUs < 0.0) f->RxPredErrEwmaUs = 0.0;
            }
            if (f->RxArmed) {
                UINT64 eff_rx_w = (f->RxEffectiveWindowUs != 0)
                                    ? (UINT64)f->RxEffectiveWindowUs
                                    : (gc->EnableAdaptiveWindow ? (UINT64)gb->RxAdaptiveWindowUs : (UINT64)gc->InboundPreemptWindowUs);
                if (ae <= eff_rx_w) {
                    InterlockedIncrement64(&gb->ArmedHits);
                    InterlockedIncrement64(&gb->RxArmedHits);
                    npgb_add_u64_sat(&f->RxArmedHits, 1ULL);
                    if (!idle_gap)
                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *
                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;
                } else if (ae >= miss_limit_us) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->RxArmedMisses);
                    npgb_add_u64_sat(&f->RxArmedMisses, 1ULL);
                }
            } else if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples) {
                gb->PreArmJitterUs = (1.0 - arm_jitter_alpha) *
                    gb->PreArmJitterUs + arm_jitter_alpha * (double)ae;
            }
        }

        {
            BOOL rx_change_point = FALSE;
            double rx_holt_pred_before = f->RxHoltPredIntervalUs;
            double rx_fast_pred_before = f->RxFastPredIntervalUs;
            double rx_long_pred_before = f->RxLongPredIntervalUs;
            double rx_pll_pred_before = f->RxPllPredIntervalUs;
            double rx_ensemble_pred_before = f->RxEnsemblePredIntervalUs;
            if (idle_gap) {
                rx_change_point = TRUE;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            } else if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) {
                rx_change_point = npgb_change_point((double)delta,
                    f->RxLevelUs, f->RxVarUs,
                    &f->RxShiftUpCount, &f->RxShiftDownCount, dc);
            } else {
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (model_logic == 3u)
                rx_change_point = npgb_bocpd_change_point(
                    f, FALSE, model_logic, now_us, delta, idle_gap, gc) ||
                    rx_change_point;
            if (rx_change_point) {
                if (model_logic == 3u)
                    WdnpGameBubbleTechBocpdReset(&f->Tech.RxBocpd);
                f->RxL3ResidualPreviousUs=0.0;
                f->RxL3ResidualCovariance=0.0;
                f->RxL3ResidualVariance=0.0;
                f->RxL3ResidualSamples=0u;
                npgb_ar2_reset(f, FALSE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->RxRecoveryActive = TRUE;
                    f->RxRecoverySamples = 0;
                }
                /* Match outbound: retain one prior cadence observation
                 * across a long gap, then assimilate the first new interval. */
                {
                    BOOL rx_seed_warm = (model_logic == 3u && delta >= idle_limit_us &&
                        npgb_double_valid(f->RxLevelUs) && f->RxLevelUs > 0.0);
                    BOOL rx_preserve_warm = (model_logic == 3u &&
                        f->RxL3WarmStartPending && delta < idle_limit_us);
                    if (rx_seed_warm) {
                        model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                            (UINT64)f->RxLevelUs, dc->PredictionMinIntervalUs,
                            dc->PredictionMaxIntervalUs);
                        f->RxL3WarmStartPending = TRUE;
                    }
                    if (!rx_preserve_warm) {
                        f->RxLevelUs = (double)model_delta;
                        f->RxFastLevelUs = (double)model_delta;
                        f->RxSamples = rx_seed_warm ? 1u : 0u;
                        f->RxFastSamples = rx_seed_warm ? 1u : 0u;
                    }
                    f->RxTrendUs = f->RxVarUs = 0.0;
                    f->RxHoltPredIntervalUs = f->RxLevelUs;
                    f->RxFastPredIntervalUs = f->RxFastLevelUs;
                    f->RxEnsemblePredIntervalUs = (double)model_delta;
                }
                f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
                f->RxHoltErrSamples = f->RxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
                f->RxEnsembleCalHitRatePct = 0.0;
                f->RxHoltCalSamples = f->RxFastCalSamples = 0;
                f->RxEnsembleCalSamples = 0;
                if (do_long_state) {
                    f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                    f->RxLongSamples = f->RxLongErrSamples = 0;
                }
                f->RxPredErrEwmaUs = 0.0;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (rx_change_point || (!dc->BayesianBurstLearning &&
                    f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, FALSE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!rx_change_point && (dc->BayesianBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (rx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(rx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesHoltHits, &f->RxBayesHoltTrials);
                npgb_bayes_score(rx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesFastHits, &f->RxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(rx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesLongHits, &f->RxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(rx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesPllHits, &f->RxBayesPllTrials);
                }
            }
            if (do_robust_state) {
                if (rx_change_point || (!dc->RobustBurstLearning && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_robust_reset(TRUE, f, FALSE);
                else
                    model_delta = npgb_robust_clip(TRUE, f, FALSE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
            }
            /* Long-timescale cadence intentionally learns the raw observed
             * interval; robust clipping belongs to the short-term Holt/fast
             * model, while this predictor tracks sustained real cadence. */
            if (do_long && !dc->LongTimescaleBurstLearning &&
                f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                f->RxLongSamples = f->RxLongErrSamples = 0;
            }
            if (do_long && (dc->LongTimescaleBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = dc->LongTimescaleRawCadence ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!rx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(rx_long_pred_before) &&
                        rx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - rx_long_pred_before);
                        f->RxLongPredErrEwmaUs = (f->RxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->RxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->RxLongPredErrEwmaUs) || f->RxLongPredErrEwmaUs < 0.0) f->RxLongPredErrEwmaUs = 0.0;
                        if (f->RxLongErrSamples < 0xFFFFFFFFu) f->RxLongErrSamples++;
                    }
                    if (f->RxLongSamples == 0 || !npgb_double_valid(f->RxLongLevelUs) ||
                        f->RxLongLevelUs <= 0.0)
                        f->RxLongLevelUs = (double)long_sample;
                    else
                        f->RxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->RxLongLevelUs;
                    if (f->RxLongSamples < 0xFFFFFFFFu) f->RxLongSamples++;
                    f->RxLongPredIntervalUs = f->RxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && rx_change_point))
                    npgb_phase_pll_clear(f, FALSE);
                else
                    npgb_phase_pll_update(f, FALSE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!idle_gap && (!rx_change_point || dc->ChangePointPriorForecastCalibration)) {
                npgb_calibration_update(rx_holt_pred_before, (double)delta, dc,
                    &f->RxHoltCalHitRatePct, &f->RxHoltCalSamples);
                npgb_calibration_update(rx_fast_pred_before, (double)delta, dc,
                    &f->RxFastCalHitRatePct, &f->RxFastCalSamples);
                npgb_calibration_update(
                    (model_logic == 3u && f->RxL3LastIncumbentForecastUs > 0.0) ?
                        f->RxL3LastIncumbentForecastUs : rx_ensemble_pred_before,
                    (double)delta, dc,
                    &f->RxEnsembleCalHitRatePct, &f->RxEnsembleCalSamples);
            }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_holt_pred_before) &&
            rx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - rx_holt_pred_before);
            f->RxHoltPredErrEwmaUs = (f->RxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxHoltPredErrEwmaUs) || f->RxHoltPredErrEwmaUs < 0.0) f->RxHoltPredErrEwmaUs = 0.0;
            if (f->RxHoltErrSamples < 0xFFFFFFFFu) f->RxHoltErrSamples++;
        }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_fast_pred_before) &&
            rx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - rx_fast_pred_before);
            f->RxFastPredErrEwmaUs = (f->RxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxFastPredErrEwmaUs) || f->RxFastPredErrEwmaUs < 0.0) f->RxFastPredErrEwmaUs = 0.0;
            if (f->RxFastErrSamples < 0xFFFFFFFFu) f->RxFastErrSamples++;
        }
        {
            double fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
            if (fast_alpha < alpha) fast_alpha = alpha;
            WdnpGameBubbleFastStep(&f->RxFastLevelUs,&f->RxFastSamples,
                                  fast_alpha,model_delta);
        }
        }

        npgb_holt(&f->RxLevelUs, &f->RxTrendUs, &f->RxVarUs,
                   &f->RxSamples, alpha, beta, variance_alpha, model_delta);

        {
            double p;
            double holt_p = f->RxLevelUs + f->RxTrendUs;
            double fast_p = f->RxFastLevelUs;
            /* Reset-based prediction keeps Holt/Fast as the short-term base; auxiliary
             * models contribute when their retained history is valid. */
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->RxLongPredIntervalUs,
                    f->RxPllPredIntervalUs,
                    f->RxBayesHoltHits, f->RxBayesHoltTrials,
                    f->RxBayesFastHits, f->RxBayesFastTrials,
                    f->RxBayesLongHits, f->RxBayesLongTrials,
                    f->RxBayesPllHits, f->RxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
            } else if (f->RxHoltErrSamples >= 2 && f->RxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he, fe, holt_weight, fast_weight, denom;
                (void)WdnpGameBubbleHoltFastWeights(
                    f->RxHoltPredErrEwmaUs,f->RxFastPredErrEwmaUs,
                    f->RxHoltErrSamples,f->RxFastErrSamples,
                    f->RxHoltCalHitRatePct,f->RxFastCalHitRatePct,
                    f->RxHoltCalSamples,f->RxFastCalSamples,
                    dc->EnablePredictionCalibration,dc->CalibrationMinSamples,
                    &he,&fe,&holt_weight,&fast_weight,&denom);
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->RxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->RxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->RxLongPredIntervalUs) &&
                        f->RxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxLongPredErrEwmaUs)) {
                        double long_error = f->RxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->RxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->RxPllSamples >= gc->PhasePllMinSamples &&
                        f->RxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->RxPllPredIntervalUs) && f->RxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->RxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->RxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble && do_long && do_pll &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->RxLongPredIntervalUs, f->RxPllPredIntervalUs };
                double errors[4] = { f->RxHoltPredErrEwmaUs,
                    f->RxFastPredErrEwmaUs, f->RxLongPredErrEwmaUs,
                    f->RxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->RxHoltErrSamples,
                    f->RxFastErrSamples,
                    (f->RxLongSamples < f->RxLongErrSamples) ? f->RxLongSamples : f->RxLongErrSamples,
                    (f->RxPllSamples < f->RxPllErrSamples) ? f->RxPllSamples : f->RxPllErrSamples
                };
                double best_prediction;
                if (npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction))
                    p = best_prediction;
            }
            f->RxHoltPredIntervalUs = holt_p;
            f->RxFastPredIntervalUs = fast_p;
            if (model_logic != 3u && WdnpGameBubbleShouldUseAdaptiveModelSelection(
                    model_logic, gc->EnableAdaptiveModelSelection))
                npgb_adaptive_model_select(f, gc, FALSE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    WdnpGameBubbleShouldUseAdaptiveModelSelection(
                        model_logic, gc->EnableAdaptiveModelSelection));
            if (gc->EnableLagPatternCorrelation)
                npgb_lag_pattern_blend(f, gc, &p, f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, FALSE, &p,
                    f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->RxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->RxLevelUs, f->RxVarUs, f->RxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->RxHoltPredIntervalUs = f->RxLevelUs + f->RxTrendUs;
            f->RxFastPredIntervalUs = f->RxFastLevelUs;
            if (model_logic == 3u) {
                UINT8 regime = f->RxL3Regime;
                p = npgb_l3_predict(gb, f, FALSE,
                    key->Protocol == WDNP_IPPROTO_UDP, p,
                    f->RxHoltPredIntervalUs, f->RxFastPredIntervalUs,
                    (do_long_state && regime == 3u) ? f->RxLongPredIntervalUs : 0.0,
                    do_pll ? f->RxPllPredIntervalUs : 0.0,
                    gc->EnableAr2Prediction ? f->RxAr2PredIntervalUs : 0.0,
                    gc->L3EnableCycleExpert ? npgb_l3_cycle_predict(f,FALSE,regime,dc->PredictionMinIntervalUs,dc->PredictionMaxIntervalUs) : 0.0,
                    regime, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs);
            }
            {
                double kalman_candidate = 0.0, conditional_candidate = 0.0;
                BOOL kalman_valid = FALSE, conditional_valid = FALSE;
                npgb_tech_publish_candidates(f, gc, dc, FALSE, model_logic,
                    pkt_len, p, &kalman_candidate, &kalman_valid,
                    &conditional_candidate, &conditional_valid);
                (void)kalman_valid;
                (void)conditional_valid;
                p = npgb_tech_select_candidate(f, gc, FALSE, model_logic,
                    p, kalman_candidate, conditional_candidate);
            }
            f->RxEnsemblePredIntervalUs = p;
            f->RxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }
        f->RxArmed = FALSE;

        if (core) {
            npgb_update_aggregate(core,
                                  &core->GameRxIntervalEwmaUs,
                                  &core->GameRxJitterEwmaUs,
                                  &core->GameRxIntervalSumUs,
                                  &core->GameRxIntervalSamples,
                                  &core->GameRxIntervalMaxUs,
                                  delta, iv_pm, jit_pm);
        }
    }

    /* ★ Phase 3 — lag EWMA (cross-direction arrival-gap correlation; not RTT). */
    if (gb->Cfg->GameBubble.EnableLagCorrelation &&
        gb->Cfg->GameBubble.EnableOutbound &&
        gb->Cfg->GameBubble.EnableInbound &&
        f->TxLastArrivalUs != 0 && f->RxLastArrivalUs != 0) {
        LONG64 lag = (LONG64)f->RxLastArrivalUs - (LONG64)f->TxLastArrivalUs;
        if (lag > 0 && (UINT64)lag < 5000000ULL) {
            double a = (double)gb->Cfg->GameBubble.LagEwmaAlphaPermille / 1000.0;
            if (a < 0.0) a = 0.0;
            if (a > 1.0) a = 1.0;
            if (f->LagSamples == 0) f->LagEwmaUs = (double)lag;
            else f->LagEwmaUs = (1.0 - a) * f->LagEwmaUs + a * (double)lag;
            if (f->LagSamples < 0xFFFFFFFFu) f->LagSamples++;
        }
    }

    /* Cache the current direction's scheduling decision and publish its deadline. */
    npgb_update_flow_schedule_locked(gb, f, dir == 0,
        (dir != 0 || gc->OutboundUseResetBasedModelLogic != 2u ||
         tx_prediction_event), model_logic);
    npgb_update_error_contribution_locked(gb, f, dir == 0);
    npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);

    LeaveCriticalSection(&gb->Lock);
}




/* ============================================================ */










/* ============================================================ */
/* ★★★ Tick — FIXED: uses BOTH TX and RX predictions            */
/* ============================================================ */

/* Clear all IN/RX-owned predictor, calibration, adaptive, deadline and
 * spin-feedback state while EnableInbound is off. A later re-enable starts
 * with fresh RX observations; the OUT/TX model and counters stay untouched.
 * Caller holds gb->Lock. */

static VOID WdnpGameBubbleOnPacketPre64641ad(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                             const WDNP_FLOW_KEY *key,
                             const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                             UINT32 pkt_len, UINT64 now_us)
{
    WDNP_GB_FLOW *f;
    double measured_rtt_us = 0.0;
    UINT64 idle_limit_us, prev, delta, model_delta, miss_limit_us;
    BOOL idle_gap;
    double alpha, beta;
    UINT32 iv_pm, jit_pm;
    double variance_alpha, prediction_error_alpha, arm_jitter_alpha;
    NPGB_DIRECTION_CFG direction_cfg;
    const WDNP_CFG_GAME_BUBBLE *gc;
    const NPGB_DIRECTION_CFG *dc;
    BOOL do_bayes, do_pll, do_long, do_robust;

    if (!gb || !key || !rtt_key || !gb->Cfg || !gb->Cfg->GameBubble.Enabled || now_us == 0) return;
    gc = &gb->Cfg->GameBubble;
    do_bayes = gc->EnableBayesianEnsemble;
    do_pll = gc->EnablePhaseLockedPrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_long = gc->EnableLongTimescalePrediction && key->Protocol == WDNP_IPPROTO_UDP;
    do_robust = gc->EnableRobustStatistics && key->Protocol == WDNP_IPPROTO_UDP;
    if ((dir == 0 && !gc->EnableOutbound) ||
        (dir != 0 && !gc->EnableInbound))
        return;
    npgb_get_direction_cfg(gc, dir == 0, &direction_cfg);
    dc = &direction_cfg;
    idle_limit_us = (UINT64)dc->IdleResetMs * 1000ULL;
    miss_limit_us = (UINT64)dc->PreemptMissTimeoutUs;
    /* Core aggregate telemetry keeps legacy shared smoothing coefficients. */
    iv_pm = gc->IntervalEwmaAlphaPermille;
    jit_pm = gc->JitterEwmaAlphaPermille;
    if (iv_pm > 1000u) iv_pm = 1000u;
    if (jit_pm > 1000u) jit_pm = 1000u;
    variance_alpha = (double)dc->VarianceEwmaAlphaPermille / 1000.0;
    prediction_error_alpha = (double)dc->PredictionErrorEwmaAlphaPermille / 1000.0;
    arm_jitter_alpha = (double)gc->ArmJitterEwmaAlphaPermille / 1000.0;
    if (variance_alpha < 0.0) variance_alpha = 0.0;
    if (variance_alpha > 1.5) variance_alpha = 1.5;
    if (prediction_error_alpha < 0.0) prediction_error_alpha = 0.0;
    if (prediction_error_alpha > 1.5) prediction_error_alpha = 1.5;
    if (arm_jitter_alpha < 0.0) arm_jitter_alpha = 0.0;
    if (arm_jitter_alpha > 1.0) arm_jitter_alpha = 1.0;
    alpha = (double)dc->IntervalEwmaAlphaPermille / 1000.0;
    beta  = (double)dc->JitterEwmaAlphaPermille / 1000.0;
    if (beta > alpha) beta = alpha;

    if (core) {
        if (dir == 0) {
            InterlockedIncrement64(&core->GamePacketsTx);
            InterlockedExchangeAdd64(&core->GameBytesTx, (LONG64)pkt_len);
        } else {
            InterlockedIncrement64(&core->GamePacketsRx);
            InterlockedExchangeAdd64(&core->GameBytesRx, (LONG64)pkt_len);
        }

        /* Sample the existing per-flow RTT tracker sparsely. Its RTT values
         * come from matched transport ACK timing, unlike TX/RX arrival gaps. */
        if (gc->EnableHighRttCompensation &&
            (gc->InboundEnableRttAdaptiveLead || gc->OutboundEnableRttAdaptiveLead) &&
            core->Cfg.RttTracker.Enabled &&
            ((InterlockedIncrement(&gb->RttProbeCounter) & 0x3F) == 0)) {
            WDNP_RTT_ENTRY rtt_entry;
            if (WdnpRttGet(&core->Rtt, rtt_key, &rtt_entry) &&
                npgb_double_valid(rtt_entry.MeanRttMs) &&
                rtt_entry.MeanRttMs > 0.0 &&
                rtt_entry.MeanRttMs <= 600000.0) {
                measured_rtt_us = rtt_entry.MeanRttMs * 1000.0;
            }
        }
    }

    EnterCriticalSection(&gb->Lock);
    if (measured_rtt_us > 0.0) {
        double a = (double)gc->RttBaselineAlphaPermille / 1000.0;
        if (a < 0.0) a = 0.0;
        if (a > 1.0) a = 1.0;
        if (gb->RttBaselineSamples == 0)
            gb->RttBaselineEwmaUs = measured_rtt_us;
        else
            gb->RttBaselineEwmaUs = (1.0 - a) * gb->RttBaselineEwmaUs +
                                     a * measured_rtt_us;
        if (gb->RttBaselineSamples < 0xFFFFFFFFu)
            gb->RttBaselineSamples++;
    }
    f = npgb_find(gb, key, TRUE);
    if (!f) { LeaveCriticalSection(&gb->Lock); return; }
    f->LastSeenMs = WdnpNowMs();

    if (dir == 0) {
        /* ─── C2S (TX) ─── */
        prev = f->TxLastArrivalUs;
        InterlockedIncrement64(&gb->TotalPktsTx);
        if (prev == 0) {
            f->TxLastArrivalUs = now_us;
            f->TxEligibleDeadlineUs = 0;
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        if (now_us <= prev) {
            if (now_us < prev && !dc->TimestampRollbackContinuity) {
                f->TxLastArrivalUs = now_us;
                npgb_reset_direction_models(f, TRUE, do_bayes, do_pll, do_long, do_robust);
                npgb_recompute_deadline_caches_locked(gb);
            }
            npgb_update_error_contribution_locked(gb, f, TRUE);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        f->TxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->TxNextArrivalUs, idle_limit_us);
        npgb_ar2_observe(f, gc, TRUE, delta,
            (delta < dc->BurstIntervalThresholdUs ||
             f->TxBurstCount >= dc->BurstMinConsecutiveIntervals),
            FALSE, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        f->TxLastIntervalUs = delta;
        f->TxIntervalObservedAtUs = now_us;
        if (!idle_gap && gc->EnableOutboundTailErrorLead) {
            double prior = f->TxEnsemblePredIntervalUs;
            if (prior > 0.0 && npgb_double_valid(prior))
                npgb_tail_error_record_locked(gb, TRUE,
                    (UINT64)fabs((double)delta - prior));
        }
        if (gc->EnablePredictionErrorRecovery && f->TxRecoveryActive)
            npgb_recovery_observe(TRUE, &f->TxRecoveryActive, &f->TxRecoverySamples,
                f->TxEnsemblePredIntervalUs, delta, gc);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) f->TxBurstCount++;
        }
        else f->TxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, TRUE, do_bayes, do_pll, do_long, do_robust);
                npgb_recompute_deadline_caches_locked(gb);
                npgb_update_error_contribution_locked(gb, f, TRUE);
                npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
                LeaveCriticalSection(&gb->Lock);
                return;
            }
            f->TxBurstCount = 0;
            if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        /* Prediction error + exactly-once armed hit/miss accounting. */
        if (f->TxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->TxNextArrivalUs);
            if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples) {
                npgb_add_u64_sat(&f->TxPredErrSumUs, ae);
                if (f->TxPredErrors < 0xFFFFFFFFu) f->TxPredErrors++;
                f->TxPredErrEwmaUs = (f->TxPredErrEwmaUs <= 0.0) ?
                    (double)ae : ((1.0 - prediction_error_alpha) *
                    f->TxPredErrEwmaUs + prediction_error_alpha * (double)ae);
                if (!npgb_double_valid(f->TxPredErrEwmaUs) || f->TxPredErrEwmaUs < 0.0) f->TxPredErrEwmaUs = 0.0;
            }
            if (f->TxArmed) {
                UINT64 eff_tx_w = (f->TxEffectiveWindowUs != 0)
                                    ? (UINT64)f->TxEffectiveWindowUs
                                    : (gc->EnableAdaptiveWindow ? (UINT64)gb->TxAdaptiveWindowUs : (UINT64)gc->OutboundPreemptWindowUs);
                if (ae <= eff_tx_w) {
                    InterlockedIncrement64(&gb->ArmedHits);
                    InterlockedIncrement64(&gb->TxArmedHits);
                    npgb_add_u64_sat(&f->TxArmedHits, 1ULL);
                    if (!idle_gap)
                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *
                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;
                } else if (ae >= miss_limit_us) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->TxArmedMisses);
                    npgb_add_u64_sat(&f->TxArmedMisses, 1ULL);
                }
            } else if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples) {
                gb->PreArmJitterUs = (1.0 - arm_jitter_alpha) *
                    gb->PreArmJitterUs + arm_jitter_alpha * (double)ae;
            }
        }

        {
            BOOL tx_change_point = FALSE;
            double tx_holt_pred_before = f->TxHoltPredIntervalUs;
            double tx_fast_pred_before = f->TxFastPredIntervalUs;
            double tx_long_pred_before = f->TxLongPredIntervalUs;
            double tx_pll_pred_before = f->TxPllPredIntervalUs;
            double tx_ensemble_pred_before = f->TxEnsemblePredIntervalUs;
            if (idle_gap) {
                tx_change_point = TRUE;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            } else if (f->TxBurstCount < dc->BurstMinConsecutiveIntervals) {
                tx_change_point = npgb_change_point((double)delta,
                    f->TxLevelUs, f->TxVarUs,
                    &f->TxShiftUpCount, &f->TxShiftDownCount, dc);
            } else {
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (tx_change_point) {
                npgb_ar2_reset(f, TRUE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->TxRecoveryActive = TRUE;
                    f->TxRecoverySamples = 0;
                }
                /* Rebase predictor state only; diagnostics and burst history remain. */
                f->TxLevelUs = (double)model_delta;
                f->TxTrendUs = f->TxVarUs = 0.0;
                f->TxSamples = 0;
                f->TxFastLevelUs = (double)model_delta;
                f->TxFastSamples = 0;
                f->TxHoltPredIntervalUs = f->TxFastPredIntervalUs = (double)model_delta;
                f->TxEnsemblePredIntervalUs = (double)model_delta;
                f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
                f->TxHoltErrSamples = f->TxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
                f->TxEnsembleCalHitRatePct = 0.0;
                f->TxHoltCalSamples = f->TxFastCalSamples = 0;
                f->TxEnsembleCalSamples = 0;
                if (do_long) {
                    f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                    f->TxLongSamples = f->TxLongErrSamples = 0;
                }
                f->TxPredErrEwmaUs = 0.0;
                f->TxShiftUpCount = f->TxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (tx_change_point || (!dc->BayesianBurstLearning &&
                    f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, TRUE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!tx_change_point && (dc->BayesianBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (tx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(tx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesHoltHits, &f->TxBayesHoltTrials);
                npgb_bayes_score(tx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->TxBayesFastHits, &f->TxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(tx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesLongHits, &f->TxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(tx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->TxBayesPllHits, &f->TxBayesPllTrials);
                }
            }
            if (do_robust) {
                if (tx_change_point || (!dc->RobustBurstLearning && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_robust_reset(TRUE, f, TRUE);
                else
                    model_delta = npgb_robust_clip(TRUE, f, TRUE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
            }
            /* Long-timescale cadence learns every raw interval independently of the
             * short-term robust filter; only idle gaps are bounded for reseeding. */
            if (do_long && !dc->LongTimescaleBurstLearning &&
                f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
                f->TxLongSamples = f->TxLongErrSamples = 0;
            }
            if (do_long && (dc->LongTimescaleBurstLearning || f->TxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = dc->LongTimescaleRawCadence ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!tx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(tx_long_pred_before) &&
                        tx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - tx_long_pred_before);
                        f->TxLongPredErrEwmaUs = (f->TxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->TxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->TxLongPredErrEwmaUs) || f->TxLongPredErrEwmaUs < 0.0) f->TxLongPredErrEwmaUs = 0.0;
                        if (f->TxLongErrSamples < 0xFFFFFFFFu) f->TxLongErrSamples++;
                    }
                    if (f->TxLongSamples == 0 || !npgb_double_valid(f->TxLongLevelUs) ||
                        f->TxLongLevelUs <= 0.0)
                        f->TxLongLevelUs = (double)long_sample;
                    else
                        f->TxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->TxLongLevelUs;
                    if (f->TxLongSamples < 0xFFFFFFFFu) f->TxLongSamples++;
                    f->TxLongPredIntervalUs = f->TxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && tx_change_point))
                    npgb_phase_pll_clear(f, TRUE);
                else
                    npgb_phase_pll_update(f, TRUE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!idle_gap && (!tx_change_point || dc->ChangePointPriorForecastCalibration)) {
                npgb_calibration_update(tx_holt_pred_before, (double)delta, dc,
                    &f->TxHoltCalHitRatePct, &f->TxHoltCalSamples);
                npgb_calibration_update(tx_fast_pred_before, (double)delta, dc,
                    &f->TxFastCalHitRatePct, &f->TxFastCalSamples);
                npgb_calibration_update(tx_ensemble_pred_before, (double)delta, dc,
                    &f->TxEnsembleCalHitRatePct, &f->TxEnsembleCalSamples);
            }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_holt_pred_before) &&
            tx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - tx_holt_pred_before);
            f->TxHoltPredErrEwmaUs = (f->TxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxHoltPredErrEwmaUs) || f->TxHoltPredErrEwmaUs < 0.0) f->TxHoltPredErrEwmaUs = 0.0;
            if (f->TxHoltErrSamples < 0xFFFFFFFFu) f->TxHoltErrSamples++;
        }
        if ((!tx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(tx_fast_pred_before) &&
            tx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - tx_fast_pred_before);
            f->TxFastPredErrEwmaUs = (f->TxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->TxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->TxFastPredErrEwmaUs) || f->TxFastPredErrEwmaUs < 0.0) f->TxFastPredErrEwmaUs = 0.0;
            if (f->TxFastErrSamples < 0xFFFFFFFFu) f->TxFastErrSamples++;
        }
        if (f->TxFastSamples == 0 || !npgb_double_valid(f->TxFastLevelUs) ||
            f->TxFastLevelUs <= 0.0)
            f->TxFastLevelUs = (double)model_delta;
        else
            {
                double fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
                if (fast_alpha < alpha) fast_alpha = alpha;
                f->TxFastLevelUs = fast_alpha * (double)model_delta +
                                   (1.0 - fast_alpha) * f->TxFastLevelUs;
                if (!npgb_double_valid(f->TxFastLevelUs) || f->TxFastLevelUs <= 0.0) f->TxFastLevelUs = (double)model_delta;
            }
        if (f->TxFastSamples < 0xFFFFFFFFu) f->TxFastSamples++;
        }

        npgb_holt(&f->TxLevelUs, &f->TxTrendUs, &f->TxVarUs,
                   &f->TxSamples, alpha, beta, variance_alpha, model_delta);

        /* Keep the ensemble active during bursts; every component continues to
         * learn and its recent forecast error determines its influence. */
        {
            double p;
            double holt_p = f->TxLevelUs + f->TxTrendUs;
            double fast_p = f->TxFastLevelUs;
            if (!dc->EnsembleBurstPrediction && f->TxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                p = (double)delta;
            } else if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->TxLongPredIntervalUs,
                    f->TxPllPredIntervalUs,
                    f->TxBayesHoltHits, f->TxBayesHoltTrials,
                    f->TxBayesFastHits, f->TxBayesFastTrials,
                    f->TxBayesLongHits, f->TxBayesLongTrials,
                    f->TxBayesPllHits, f->TxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
            } else if (f->TxHoltErrSamples >= 2 && f->TxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he = f->TxHoltPredErrEwmaUs;
                double fe = f->TxFastPredErrEwmaUs;
                double holt_weight, fast_weight, denom;
                if (!npgb_double_valid(he) || he < 1.0) he = 1.0;
                if (!npgb_double_valid(fe) || fe < 1.0) fe = 1.0;
                holt_weight = 1.0 / he;
                fast_weight = 1.0 / fe;
                if (dc->EnablePredictionCalibration &&
                    f->TxHoltCalSamples >= dc->CalibrationMinSamples &&
                    f->TxFastCalSamples >= dc->CalibrationMinSamples) {
                    holt_weight *= f->TxHoltCalHitRatePct / 100.0;
                    fast_weight *= f->TxFastCalHitRatePct / 100.0;
                }
                denom = holt_weight + fast_weight;
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->TxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->TxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->TxLongPredIntervalUs) &&
                        f->TxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxLongPredErrEwmaUs)) {
                        double long_error = f->TxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->TxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->TxPllSamples >= gc->PhasePllMinSamples &&
                        f->TxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->TxPllPredIntervalUs) && f->TxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->TxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->TxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->TxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble && do_long && do_pll &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->TxLongPredIntervalUs, f->TxPllPredIntervalUs };
                double errors[4] = { f->TxHoltPredErrEwmaUs,
                    f->TxFastPredErrEwmaUs, f->TxLongPredErrEwmaUs,
                    f->TxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->TxHoltErrSamples,
                    f->TxFastErrSamples,
                    (f->TxLongSamples < f->TxLongErrSamples) ? f->TxLongSamples : f->TxLongErrSamples,
                    (f->TxPllSamples < f->TxPllErrSamples) ? f->TxPllSamples : f->TxPllErrSamples
                };
                double best_prediction;
                if (npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction))
                    p = best_prediction;
            }
            if (gc->EnableAdaptiveModelSelection)
                npgb_adaptive_model_select(f, gc, TRUE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    gc->EnableAdaptiveModelSelection);
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, TRUE, &p,
                    f->TxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->TxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->TxLevelUs, f->TxVarUs, f->TxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->TxHoltPredIntervalUs = f->TxLevelUs + f->TxTrendUs;
            f->TxFastPredIntervalUs = f->TxFastLevelUs;
            f->TxEnsemblePredIntervalUs = p;
            f->TxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }
        f->TxArmed = FALSE;

        if (core) {
            npgb_update_aggregate(core,
                                  &core->GameTxIntervalEwmaUs,
                                  &core->GameTxJitterEwmaUs,
                                  &core->GameTxIntervalSumUs,
                                  &core->GameTxIntervalSamples,
                                  &core->GameTxIntervalMaxUs,
                                  delta, iv_pm, jit_pm);
        }
    } else {
        /* ─── S2C (RX) ─── */
        prev = f->RxLastArrivalUs;
        InterlockedIncrement64(&gb->TotalPktsRx);
        if (prev == 0) {
            f->RxLastArrivalUs = now_us;
            f->RxEligibleDeadlineUs = 0;
            npgb_recompute_deadline_caches_locked(gb);
            npgb_update_rx_lead_error_for_flow_locked(gb, f);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        if (now_us <= prev) {
            if (now_us < prev && !dc->TimestampRollbackContinuity) {
                f->RxLastArrivalUs = now_us;
                npgb_reset_direction_models(f, FALSE, do_bayes, do_pll, do_long, do_robust);
                npgb_recompute_deadline_caches_locked(gb);
            }
            npgb_update_error_contribution_locked(gb, f, FALSE);
            npgb_update_rx_lead_error_for_flow_locked(gb, f);
            npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        f->RxLastArrivalUs = now_us;
        delta = now_us - prev;
        model_delta = delta;
        idle_gap = WdnpGameBubbleIsIdleGap(
            delta, now_us, f->RxNextArrivalUs, idle_limit_us);
        npgb_ar2_observe(f, gc, FALSE, delta,
            (delta < dc->BurstIntervalThresholdUs ||
             f->RxBurstCount >= dc->BurstMinConsecutiveIntervals),
            FALSE, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        npgb_lag_pattern_observe(f, gc, now_us, delta,
            dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        if (!idle_gap && gc->EnableInboundTailErrorLead) {
            double prior = f->RxEnsemblePredIntervalUs;
            if (prior > 0.0 && npgb_double_valid(prior))
                npgb_tail_error_record_locked(gb, FALSE,
                    (UINT64)fabs((double)delta - prior));
        }
        if (gc->EnablePredictionErrorRecovery && f->RxRecoveryActive)
            npgb_recovery_observe(TRUE, &f->RxRecoveryActive, &f->RxRecoverySamples,
                f->RxEnsemblePredIntervalUs, delta, gc);
        if (delta < dc->BurstIntervalThresholdUs) {
            if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) f->RxBurstCount++;
        }
        else f->RxBurstCount = 0;

        if (idle_gap) {
            if (!dc->IdleContinuity) {
                npgb_reset_direction_models(f, FALSE, do_bayes, do_pll, do_long, do_robust);
                npgb_recompute_deadline_caches_locked(gb);
                npgb_update_error_contribution_locked(gb, f, FALSE);
                npgb_update_rx_lead_error_for_flow_locked(gb, f);
                npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);
                LeaveCriticalSection(&gb->Lock);
                return;
            }
            f->RxBurstCount = 0;
            if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
                dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                model_delta = WdnpGameBubbleBoundIdleReseedInterval(
                    delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
        }

        if (f->RxNextArrivalUs != 0) {
            UINT64 ae = npgb_absdiff_u64(now_us, f->RxNextArrivalUs);
            if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples) {
                npgb_add_u64_sat(&f->RxPredErrSumUs, ae);
                if (f->RxPredErrors < 0xFFFFFFFFu) f->RxPredErrors++;
                f->RxPredErrEwmaUs = (f->RxPredErrEwmaUs <= 0.0) ?
                    (double)ae : ((1.0 - prediction_error_alpha) *
                    f->RxPredErrEwmaUs + prediction_error_alpha * (double)ae);
                if (!npgb_double_valid(f->RxPredErrEwmaUs) || f->RxPredErrEwmaUs < 0.0) f->RxPredErrEwmaUs = 0.0;
            }
            if (f->RxArmed) {
                UINT64 eff_rx_w = (f->RxEffectiveWindowUs != 0)
                                    ? (UINT64)f->RxEffectiveWindowUs
                                    : (gc->EnableAdaptiveWindow ? (UINT64)gb->RxAdaptiveWindowUs : (UINT64)gc->InboundPreemptWindowUs);
                if (ae <= eff_rx_w) {
                    InterlockedIncrement64(&gb->ArmedHits);
                    InterlockedIncrement64(&gb->RxArmedHits);
                    npgb_add_u64_sat(&f->RxArmedHits, 1ULL);
                    if (!idle_gap)
                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *
                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;
                } else if (ae >= miss_limit_us) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->RxArmedMisses);
                    npgb_add_u64_sat(&f->RxArmedMisses, 1ULL);
                }
            } else if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples) {
                gb->PreArmJitterUs = (1.0 - arm_jitter_alpha) *
                    gb->PreArmJitterUs + arm_jitter_alpha * (double)ae;
            }
        }

        {
            BOOL rx_change_point = FALSE;
            double rx_holt_pred_before = f->RxHoltPredIntervalUs;
            double rx_fast_pred_before = f->RxFastPredIntervalUs;
            double rx_long_pred_before = f->RxLongPredIntervalUs;
            double rx_pll_pred_before = f->RxPllPredIntervalUs;
            double rx_ensemble_pred_before = f->RxEnsemblePredIntervalUs;
            if (idle_gap) {
                rx_change_point = TRUE;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            } else if (f->RxBurstCount < dc->BurstMinConsecutiveIntervals) {
                rx_change_point = npgb_change_point((double)delta,
                    f->RxLevelUs, f->RxVarUs,
                    &f->RxShiftUpCount, &f->RxShiftDownCount, dc);
            } else {
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (rx_change_point) {
                npgb_ar2_reset(f, FALSE);
                if (gc->EnablePredictionErrorRecovery) {
                    f->RxRecoveryActive = TRUE;
                    f->RxRecoverySamples = 0;
                }
                f->RxLevelUs = (double)model_delta;
                f->RxTrendUs = f->RxVarUs = 0.0;
                f->RxSamples = 0;
                f->RxFastLevelUs = (double)model_delta;
                f->RxFastSamples = 0;
                f->RxHoltPredIntervalUs = f->RxFastPredIntervalUs = (double)model_delta;
                f->RxEnsemblePredIntervalUs = (double)model_delta;
                f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
                f->RxHoltErrSamples = f->RxFastErrSamples = 0;
                /* Old-regime calibration must not bias the new ensemble. */
                f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
                f->RxEnsembleCalHitRatePct = 0.0;
                f->RxHoltCalSamples = f->RxFastCalSamples = 0;
                f->RxEnsembleCalSamples = 0;
                if (do_long) {
                    f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                    f->RxLongSamples = f->RxLongErrSamples = 0;
                }
                f->RxPredErrEwmaUs = 0.0;
                f->RxShiftUpCount = f->RxShiftDownCount = 0;
            }
            if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                if (rx_change_point || (!dc->BayesianBurstLearning &&
                    f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_bayes_reset(f, FALSE);
                /* Score a prior-regime forecast at change-point only when enabled. */
                if ((!rx_change_point && (dc->BayesianBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) ||
                    (rx_change_point && dc->BayesianChangePointPriorForecast)) {
                    npgb_bayes_score(rx_holt_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesHoltHits, &f->RxBayesHoltTrials);
                npgb_bayes_score(rx_fast_pred_before, (double)delta,
                    dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                    &f->RxBayesFastHits, &f->RxBayesFastTrials);
                if (do_long)
                    npgb_bayes_score(rx_long_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesLongHits, &f->RxBayesLongTrials);
                if (do_pll)
                    npgb_bayes_score(rx_pll_pred_before, (double)delta,
                        dc->CalibrationToleranceFloorUs, dc->CalibrationTolerancePermille,
                        &f->RxBayesPllHits, &f->RxBayesPllTrials);
                }
            }
            if (do_robust) {
                if (rx_change_point || (!dc->RobustBurstLearning && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals))
                    npgb_robust_reset(TRUE, f, FALSE);
                else
                    model_delta = npgb_robust_clip(TRUE, f, FALSE, model_delta,
                        gc->RobustStatisticsWindowSamples,
                        gc->RobustOutlierMadMultiplierPermille);
            }
            /* Long-timescale cadence intentionally learns the raw observed
             * interval; robust clipping belongs to the short-term Holt/fast
             * model, while this predictor tracks sustained real cadence. */
            if (do_long && !dc->LongTimescaleBurstLearning &&
                f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
                f->RxLongSamples = f->RxLongErrSamples = 0;
            }
            if (do_long && (dc->LongTimescaleBurstLearning || f->RxBurstCount < dc->BurstMinConsecutiveIntervals)) {
                {
                    UINT64 long_sample = dc->LongTimescaleRawCadence ? delta : model_delta;
                    double long_alpha = (double)gc->LongTimescaleAlphaPermille / 1000.0;
                    if (idle_gap && dc->LongTimescaleIdleReseedBound &&
                        dc->PredictionMaxIntervalUs != 0 &&
                        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
                        long_sample = WdnpGameBubbleBoundIdleReseedInterval(
                            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
                    if ((!rx_change_point || dc->LongTimescaleChangePointPriorError) &&
                        npgb_double_valid(rx_long_pred_before) &&
                        rx_long_pred_before > 0.0) {
                        double long_error = fabs((double)delta - rx_long_pred_before);
                        f->RxLongPredErrEwmaUs = (f->RxLongErrSamples == 0) ? long_error :
                            ((1.0 - prediction_error_alpha) * f->RxLongPredErrEwmaUs +
                             prediction_error_alpha * long_error);
                if (!npgb_double_valid(f->RxLongPredErrEwmaUs) || f->RxLongPredErrEwmaUs < 0.0) f->RxLongPredErrEwmaUs = 0.0;
                        if (f->RxLongErrSamples < 0xFFFFFFFFu) f->RxLongErrSamples++;
                    }
                    if (f->RxLongSamples == 0 || !npgb_double_valid(f->RxLongLevelUs) ||
                        f->RxLongLevelUs <= 0.0)
                        f->RxLongLevelUs = (double)long_sample;
                    else
                        f->RxLongLevelUs = long_alpha * (double)long_sample +
                            (1.0 - long_alpha) * f->RxLongLevelUs;
                    if (f->RxLongSamples < 0xFFFFFFFFu) f->RxLongSamples++;
                    f->RxLongPredIntervalUs = f->RxLongLevelUs;
                }
            }
            if (do_pll) {
                if ((!dc->PllBurstContinuity && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) ||
                    (!dc->PllChangePointContinuity && rx_change_point))
                    npgb_phase_pll_clear(f, FALSE);
                else
                    npgb_phase_pll_update(f, FALSE, now_us, delta, dc->PredictionMinIntervalUs,
                    dc->PredictionMaxIntervalUs, gc->PhasePllFrequencyAlphaPermille,
                    gc->PhasePllPhaseAlphaPermille, gc->PhasePllMaxCorrectionUs,
                    prediction_error_alpha);
            }
            if (!idle_gap && (!rx_change_point || dc->ChangePointPriorForecastCalibration)) {
                npgb_calibration_update(rx_holt_pred_before, (double)delta, dc,
                    &f->RxHoltCalHitRatePct, &f->RxHoltCalSamples);
                npgb_calibration_update(rx_fast_pred_before, (double)delta, dc,
                    &f->RxFastCalHitRatePct, &f->RxFastCalSamples);
                npgb_calibration_update(rx_ensemble_pred_before, (double)delta, dc,
                    &f->RxEnsembleCalHitRatePct, &f->RxEnsembleCalSamples);
            }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_holt_pred_before) &&
            rx_holt_pred_before > 0.0) {
            double e = fabs((double)delta - rx_holt_pred_before);
            f->RxHoltPredErrEwmaUs = (f->RxHoltErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxHoltPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxHoltPredErrEwmaUs) || f->RxHoltPredErrEwmaUs < 0.0) f->RxHoltPredErrEwmaUs = 0.0;
            if (f->RxHoltErrSamples < 0xFFFFFFFFu) f->RxHoltErrSamples++;
        }
        if ((!rx_change_point || dc->ChangePointPriorForecastErrorTracking) &&
            npgb_double_valid(rx_fast_pred_before) &&
            rx_fast_pred_before > 0.0) {
            double e = fabs((double)delta - rx_fast_pred_before);
            f->RxFastPredErrEwmaUs = (f->RxFastErrSamples == 0) ? e :
                ((1.0 - prediction_error_alpha) * f->RxFastPredErrEwmaUs +
                 prediction_error_alpha * e);
                if (!npgb_double_valid(f->RxFastPredErrEwmaUs) || f->RxFastPredErrEwmaUs < 0.0) f->RxFastPredErrEwmaUs = 0.0;
            if (f->RxFastErrSamples < 0xFFFFFFFFu) f->RxFastErrSamples++;
        }
        if (f->RxFastSamples == 0 || !npgb_double_valid(f->RxFastLevelUs) ||
            f->RxFastLevelUs <= 0.0)
            f->RxFastLevelUs = (double)model_delta;
        else
            {
                double fast_alpha = (double)dc->FastEwmaAlphaFloorPermille / 1000.0;
                if (fast_alpha < alpha) fast_alpha = alpha;
                f->RxFastLevelUs = fast_alpha * (double)model_delta +
                                   (1.0 - fast_alpha) * f->RxFastLevelUs;
                if (!npgb_double_valid(f->RxFastLevelUs) || f->RxFastLevelUs <= 0.0) f->RxFastLevelUs = (double)model_delta;
            }
        if (f->RxFastSamples < 0xFFFFFFFFu) f->RxFastSamples++;
        }

        npgb_holt(&f->RxLevelUs, &f->RxTrendUs, &f->RxVarUs,
                   &f->RxSamples, alpha, beta, variance_alpha, model_delta);

        {
            double p;
            double holt_p = f->RxLevelUs + f->RxTrendUs;
            double fast_p = f->RxFastLevelUs;
            if (!dc->EnsembleBurstPrediction && f->RxBurstCount >= dc->BurstMinConsecutiveIntervals) {
                p = (double)delta;
            } else if (do_bayes && key->Protocol == WDNP_IPPROTO_UDP) {
                p = npgb_bayes_predict(holt_p, fast_p, f->RxLongPredIntervalUs,
                    f->RxPllPredIntervalUs,
                    f->RxBayesHoltHits, f->RxBayesHoltTrials,
                    f->RxBayesFastHits, f->RxBayesFastTrials,
                    f->RxBayesLongHits, f->RxBayesLongTrials,
                    f->RxBayesPllHits, f->RxBayesPllTrials,
                    gc->BayesianMinSamples,
                    do_long, do_pll,
                    dc->PredictionMinIntervalUs);
            } else if (f->RxHoltErrSamples >= 2 && f->RxFastErrSamples >= 2 &&
                       npgb_double_valid(holt_p) && holt_p > 0.0 &&
                       npgb_double_valid(fast_p) && fast_p > 0.0) {
                double he = f->RxHoltPredErrEwmaUs;
                double fe = f->RxFastPredErrEwmaUs;
                double holt_weight, fast_weight, denom;
                if (!npgb_double_valid(he) || he < 1.0) he = 1.0;
                if (!npgb_double_valid(fe) || fe < 1.0) fe = 1.0;
                holt_weight = 1.0 / he;
                fast_weight = 1.0 / fe;
                if (dc->EnablePredictionCalibration &&
                    f->RxHoltCalSamples >= dc->CalibrationMinSamples &&
                    f->RxFastCalSamples >= dc->CalibrationMinSamples) {
                    holt_weight *= f->RxHoltCalHitRatePct / 100.0;
                    fast_weight *= f->RxFastCalHitRatePct / 100.0;
                }
                denom = holt_weight + fast_weight;
                if (npgb_double_valid(denom) && denom > DBL_MIN) {
                    if (do_long &&
                        f->RxLongSamples >= gc->LongTimescaleMinSamples &&
                        f->RxLongErrSamples >= gc->LongTimescaleMinSamples &&
                        npgb_double_valid(f->RxLongPredIntervalUs) &&
                        f->RxLongPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxLongPredErrEwmaUs)) {
                        double long_error = f->RxLongPredErrEwmaUs;
                        double long_weight, max_share, max_weight, long_pred;
                        if (long_error < 1.0) long_error = 1.0;
                        long_weight = 1.0 / long_error;
                        max_share = (double)gc->LongTimescaleMaxWeightPermille / 1000.0;
                        if (max_share > 1.0) max_share = 1.0;
                        {
                            double configured_cap = (double)gc->MaxModelSharePermille / 1000.0;
                            if (max_share > configured_cap) max_share = configured_cap;
                        }
                        long_pred = f->RxLongPredIntervalUs;
                        if (long_pred < (double)dc->PredictionMinIntervalUs)
                            long_pred = (double)dc->PredictionMinIntervalUs;
                        if (long_pred > (double)dc->PredictionMaxIntervalUs)
                            long_pred = (double)dc->PredictionMaxIntervalUs;
                        if (max_share >= 1.0) {
                            /* A 100% cap means the long-timescale model owns
                             * the ensemble; avoid an infinite weight/divide by zero. */
                            p = long_pred;
                        } else {
                            max_weight = denom * max_share / (1.0 - max_share);
                            if (long_weight > max_weight) long_weight = max_weight;
                            p = (holt_weight * holt_p + fast_weight * fast_p +
                                 long_weight * long_pred) / (denom + long_weight);
                        }
                    } else {
                        p = WdnpGameBubbleWeightedBlend(holt_p,fast_p,holt_weight,fast_weight);
                    }
                    if (do_pll &&
                        f->RxPllSamples >= gc->PhasePllMinSamples &&
                        f->RxPllErrSamples >= gc->PhasePllMinSamples &&
                        npgb_double_valid(f->RxPllPredIntervalUs) && f->RxPllPredIntervalUs > 0.0 &&
                        npgb_double_valid(f->RxPllPredErrEwmaUs)) {
                        double base_error = (he + fe) * 0.5;
                        double pll_error = f->RxPllPredErrEwmaUs;
                        double base_weight, pll_weight, pll_max_weight, pll_pred;
                        if (base_error < 1.0) base_error = 1.0;
                        if (pll_error < 1.0) pll_error = 1.0;
                        base_weight = 1.0 / base_error;
                        pll_weight = 1.0 / pll_error;
                        pll_max_weight = base_weight * 0.25 / 0.75;
                        if (pll_weight > pll_max_weight) pll_weight = pll_max_weight;
                        pll_pred = f->RxPllPredIntervalUs;
                        if (pll_pred < (double)dc->PredictionMinIntervalUs)
                            pll_pred = (double)dc->PredictionMinIntervalUs;
                        if (pll_pred > (double)dc->PredictionMaxIntervalUs)
                            pll_pred = (double)dc->PredictionMaxIntervalUs;
                        p = (base_weight * p + pll_weight * pll_pred) /
                            (base_weight + pll_weight);
                    }
                } else
                    p = WdnpGameBubbleHoltFastFallback(holt_p,fast_p,he,fe);
            } else {
                p = holt_p;
            }
            if (gc->EnableBestOfEnsemble && do_long && do_pll &&
                key->Protocol == WDNP_IPPROTO_UDP) {
                double candidates[4] = { holt_p, fast_p,
                    f->RxLongPredIntervalUs, f->RxPllPredIntervalUs };
                double errors[4] = { f->RxHoltPredErrEwmaUs,
                    f->RxFastPredErrEwmaUs, f->RxLongPredErrEwmaUs,
                    f->RxPllPredErrEwmaUs };
                UINT32 samples[4] = {
                    f->RxHoltErrSamples,
                    f->RxFastErrSamples,
                    (f->RxLongSamples < f->RxLongErrSamples) ? f->RxLongSamples : f->RxLongErrSamples,
                    (f->RxPllSamples < f->RxPllErrSamples) ? f->RxPllSamples : f->RxPllErrSamples
                };
                double best_prediction;
                if (npgb_best_of_recent(candidates, errors, samples,
                        gc->BayesianMinSamples, dc->PredictionMinIntervalUs,
                        dc->PredictionMaxIntervalUs, &best_prediction))
                    p = best_prediction;
            }
            if (gc->EnableAdaptiveModelSelection)
                npgb_adaptive_model_select(f, gc, FALSE, &p,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs,
                    gc->EnableAdaptiveModelSelection);
            if (gc->EnableLagPatternCorrelation)
                npgb_lag_pattern_blend(f, gc, &p, f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (gc->EnableAr2Prediction)
                npgb_ar2_blend(f, gc, FALSE, &p,
                    f->RxPredErrEwmaUs,
                    dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
            if (!npgb_double_valid(p) || p <= 0.0) {
                if (gc->EnableStableTickFallback && f->RxBurstCount == 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->RxLevelUs, f->RxVarUs, f->RxSamples);
                    if (stable_tick >= dc->PredictionMinIntervalUs &&
                        stable_tick <= dc->PredictionMaxIntervalUs)
                        p = (double)stable_tick;
                }
                if (!npgb_double_valid(p) || p <= 0.0)
                    p = (double)dc->PredictionMinIntervalUs;
            }
            if (p < (double)dc->PredictionMinIntervalUs) p = (double)dc->PredictionMinIntervalUs;
            if (p > (double)dc->PredictionMaxIntervalUs) p = (double)dc->PredictionMaxIntervalUs;
            f->RxHoltPredIntervalUs = f->RxLevelUs + f->RxTrendUs;
            f->RxFastPredIntervalUs = f->RxFastLevelUs;
            f->RxEnsemblePredIntervalUs = p;
            f->RxNextArrivalUs = npgb_prediction_deadline(now_us, p);
        }
        f->RxArmed = FALSE;

        if (core) {
            npgb_update_aggregate(core,
                                  &core->GameRxIntervalEwmaUs,
                                  &core->GameRxJitterEwmaUs,
                                  &core->GameRxIntervalSumUs,
                                  &core->GameRxIntervalSamples,
                                  &core->GameRxIntervalMaxUs,
                                  delta, iv_pm, jit_pm);
        }
    }

    /* ★ Phase 3 — lag EWMA (cross-direction arrival-gap correlation; not RTT). */
    if (gb->Cfg->GameBubble.EnableLagCorrelation &&
        gb->Cfg->GameBubble.EnableOutbound &&
        gb->Cfg->GameBubble.EnableInbound &&
        f->TxLastArrivalUs != 0 && f->RxLastArrivalUs != 0) {
        LONG64 lag = (LONG64)f->RxLastArrivalUs - (LONG64)f->TxLastArrivalUs;
        if (lag > 0 && (UINT64)lag < 5000000ULL) {
            double a = (double)gb->Cfg->GameBubble.LagEwmaAlphaPermille / 1000.0;
            if (a < 0.0) a = 0.0;
            if (a > 1.0) a = 1.0;
            if (f->LagSamples == 0) f->LagEwmaUs = (double)lag;
            else f->LagEwmaUs = (1.0 - a) * f->LagEwmaUs + a * (double)lag;
            if (f->LagSamples < 0xFFFFFFFFu) f->LagSamples++;
        }
    }

    /* Cache the current direction's scheduling decision and publish its deadline. */
    npgb_update_flow_schedule_locked(gb, f, dir == 0, TRUE, 0u);
    npgb_update_error_contribution_locked(gb, f, dir == 0);
    npgb_update_compensation_from_cached_errors_locked(gb, f->LastSeenMs);

    LeaveCriticalSection(&gb->Lock);
}

/* ============================================================ */






/* ============================================================ */
/* ★★★ Tick — FIXED: uses BOTH TX and RX predictions            */
/* ============================================================ */

/* Clear all IN/RX-owned predictor, calibration, adaptive, deadline and
 * spin-feedback state while EnableInbound is off. A later re-enable starts
 * with fresh RX observations; the OUT/TX model and counters stay untouched.
 * Caller holds gb->Lock. */

static VOID WdnpGameBubbleOnPacketLogic2(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core, const WDNP_FLOW_KEY *key, const WDNP_FLOW_KEY *rtt_key, UINT8 dir, UINT32 pkt_len, UINT64 now_us);

VOID WdnpGameBubbleOnPacket(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                             const WDNP_FLOW_KEY *key,
                             const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                             UINT32 pkt_len, UINT64 now_us)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 model_logic;
    BOOL use_post_64641ad;
    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    model_logic = (dir == 0) ?
        gc->OutboundUseResetBasedModelLogic :
        gc->InboundUseResetBasedModelLogic;
    if (model_logic == 2u) {
        WdnpGameBubbleOnPacketLogic2(gb, core, key, rtt_key, dir, pkt_len, now_us);
        return;
    }
    use_post_64641ad = (model_logic != 0u);
    if (key && key->Protocol == WDNP_IPPROTO_UDP &&
        (model_logic == 1u || model_logic == 3u) &&
        ((dir == 0 && gc->EnableOutbound) || (dir != 0 && gc->EnableInbound))) {
        WDNP_GB_AB_COUNTERS *ab = dir == 0 ?
            &gb->TxAB[model_logic == 3u ? 1 : 0] :
            &gb->RxAB[model_logic == 3u ? 1 : 0];
        InterlockedIncrement64(&ab->PacketsSeen);
    }
#ifdef WDNP_GB_TRACE_ARRIVALS
    if (key && key->Protocol == WDNP_IPPROTO_UDP) {
        WdxControlLogAt(CC_LOG_TRACE,
            "GB_TRACE,arrival_us=%llu,direction=%s,selector=%u\n",
            (unsigned long long)now_us,dir==0?"tx":"rx",(unsigned)model_logic);
    }
#endif
    if (use_post_64641ad)
        WdnpGameBubbleOnPacketPost64641ad(gb, core, key, rtt_key, dir, pkt_len, now_us);
    else
        WdnpGameBubbleOnPacketPre64641ad(gb, core, key, rtt_key, dir, pkt_len, now_us);
}
/* Passive TCP RTT observer for known GameBubble flows.
 * Only an exact ACK of one unambiguous outstanding segment produces a sample.
 * A second in-flight segment or retransmission invalidates that sample; no
 * inter-arrival or UDP timing is ever presented as RTT. */
static VOID npgb_observe_tcp_rtt(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                                  const WDNP_FLOW_KEY *key, const WDNP_FLOW_KEY *rtt_key,
                                  UINT8 dir, const UINT8 *raw, UINT l4_off,
                                  UINT pkt_len, UINT64 now_us)
{
    WDNP_GB_FLOW *f;
    UINT tcp_hlen, payload_len;
    UINT32 seq, ack, seq_end;
    UINT64 sample_us = 0;
    UINT16 frag_field;
    UINT8 flags;
    UINT8 ack_dir;
    BOOL have_sample = FALSE;
    WDNP_FLOW_KEY sample_key;
    double sample_ms = 0.0;

    if (!gb || !core || !key || !rtt_key || !raw || dir > 1u ||
        key->Protocol != WDNP_IPPROTO_TCP ||
        !core->Cfg.RttTracker.Enabled ||
        l4_off > pkt_len || pkt_len - l4_off < 20u || now_us == 0)
        return;

    /* Never interpret non-initial or MF IPv4 fragments as TCP segments. */
    if (key->Family == 4u) {
        frag_field = (UINT16)(((UINT16)raw[6] << 8) | raw[7]);
        if ((frag_field & 0x3FFFu) != 0u) return;
    }

    tcp_hlen = (UINT)((raw[l4_off + 12u] >> 4) & 0x0Fu) * 4u;
    if (tcp_hlen < 20u || tcp_hlen > pkt_len - l4_off) return;
    flags = raw[l4_off + 13u];
    seq = WdnpBe32(raw + l4_off + 4u);
    ack = WdnpBe32(raw + l4_off + 8u);
    payload_len = pkt_len - l4_off - tcp_hlen;
    ack_dir = (UINT8)(1u - dir);

    EnterCriticalSection(&gb->Lock);
    f = npgb_find(gb, key, TRUE);
    if (f) {
        if ((flags & 0x10u) != 0u) {
            have_sample = WdnpTcpRttProcessAck(
                &f->TcpRttPending[ack_dir], ack, now_us, &sample_us);
            if (have_sample) {
                sample_ms = (double)sample_us / 1000.0;
                have_sample = (sample_ms > 0.0 && sample_ms <= 10000.0);
            }
        }

        /* Sequence space includes SYN and FIN. Pure ACKs do not create
         * pending samples. The portable helper applies Karn ambiguity rules. */
        if (payload_len != 0u || (flags & 0x02u) != 0u ||
            (flags & 0x01u) != 0u) {
            seq_end = seq + payload_len +
                      (((flags & 0x02u) != 0u) ? 1u : 0u) +
                      (((flags & 0x01u) != 0u) ? 1u : 0u);
            WdnpTcpRttTrackSegment(&f->TcpRttPending[dir], seq_end, now_us);
        }
    }
    LeaveCriticalSection(&gb->Lock);

    if (have_sample) {
        /* The ACK belongs to the opposite data direction. Store the sample
         * under that original directed tuple, matching GameBubble's RTT read. */
        sample_key = *rtt_key;
        WdnpCopy(sample_key.SrcIP, rtt_key->DstIP, sizeof(sample_key.SrcIP));
        WdnpCopy(sample_key.DstIP, rtt_key->SrcIP, sizeof(sample_key.DstIP));
        sample_key.SrcPort = rtt_key->DstPort;
        sample_key.DstPort = rtt_key->SrcPort;
        WdnpRttOnSample(&core->Rtt, &sample_key, sample_ms, now_us / 1000ULL);
    }
}

/* Capture-time Relay wrapper. Hold the GameBubble lock across the stale-time
 * check and the normal observation so concurrent workers cannot race a newer
 * capture timestamp between validation and model update. Critical sections
 * are recursive on Windows; the established Logic 0/1/2/3 handlers keep their
 * original locking and prediction behavior. */
VOID WdnpGameBubbleOnCapturePacket(WDNP_GAMEBUBBLE *gb, WDNP_CORE *core,
                                   const WDNP_FLOW_KEY *key,
                                   const WDNP_FLOW_KEY *rtt_key, UINT8 dir,
                                   const UINT8 *raw, UINT l4_off,
                                   UINT32 pkt_len, UINT64 now_us,
                                   BOOL capture_timestamp)
{
    if (!gb || !gb->Cfg) return;
    if (capture_timestamp && now_us != 0 && key && dir <= 1u) {
        WDNP_GB_FLOW *existing;
        WDNP_GB_FLOW *memory_flow;
        WDNP_GB_FLOW *baseline_flow;
        WDNP_GB_FLOW *hazard_flow;
        UINT32 memory_logic;
        UINT64 baseline_deadline = 0;
        UINT64 last_arrival = 0;
        UINT64 memory_base_interval_us = 0;
        BOOL memory_drift_score_valid = FALSE;
        UINT64 old_n3_minimum = 0;
        EnterCriticalSection(&gb->Lock);
        old_n3_minimum = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)(dir == 0u ?
                &gb->TxEarliestNextArrivalUs : &gb->RxEarliestNextArrivalUs), 0, 0);
        existing = npgb_find(gb, key, FALSE);
        if (existing)
            last_arrival = dir == 0 ? existing->TxLastArrivalUs :
                                      existing->RxLastArrivalUs;
        if (last_arrival != 0 && now_us <= last_arrival) {
            LeaveCriticalSection(&gb->Lock);
            return;
        }
        WdnpGbTraceRecord(gb->TrafficTrace, key, dir, pkt_len, now_us);
        memory_flow = NULL;
        memory_logic = (dir == 0u) ?
            gb->Cfg->GameBubble.OutboundUseResetBasedModelLogic :
            gb->Cfg->GameBubble.InboundUseResetBasedModelLogic;
        if (gb->PatternMemory &&
            ((dir == 0u && gb->Cfg->GameBubble.PatternMemoryOutboundMode != 0u) ||
             (dir != 0u && gb->Cfg->GameBubble.PatternMemoryInboundMode != 0u))) {
            UINT64 idle_limit_us = (UINT64)(dir == 0u ?
                gb->Cfg->GameBubble.OutboundIdleResetMs :
                gb->Cfg->GameBubble.InboundIdleResetMs) * 1000ULL;
            memory_flow = npgb_find(gb, key, TRUE);
            if (existing && last_arrival != 0u && now_us > last_arrival) {
                UINT64 actual_interval_us = now_us - last_arrival;
                memory_drift_score_valid =
                    (idle_limit_us == 0u || actual_interval_us < idle_limit_us);
                if (memory_logic == 2u) {
                    double post_interval = dir == 0u ?
                        existing->TxL2ExpertForecastUs[9] :
                        existing->RxL2ExpertForecastUs[9];
                    if (post_interval > 0.0 && post_interval < 20000000.0)
                        memory_base_interval_us = (UINT64)(post_interval + 0.5);
                } else {
                    UINT64 base_deadline = dir == 0u ?
                        existing->TxNextArrivalUs : existing->RxNextArrivalUs;
                    if (base_deadline > last_arrival)
                        memory_base_interval_us = base_deadline - last_arrival;
                }
                if (memory_base_interval_us == 0u)
                    memory_drift_score_valid = FALSE;
            }
            if (memory_flow)
                WdnpGbMemoryObserveEx(gb->PatternMemory,
                    &memory_flow->PatternMemory[dir], dir, key->Protocol,
                    pkt_len, now_us, memory_logic, memory_base_interval_us,
                    gb->Cfg->GameBubble.PatternMemoryDriftGuard,
                    memory_drift_score_valid);
        }
        hazard_flow = memory_flow ? memory_flow : existing;
        if (hazard_flow) {
            BOOL outbound = (dir == 0u);
            UINT64 interval_us = last_arrival != 0u ? now_us - last_arrival : 0u;
            UINT64 predicted_arrival = outbound ? hazard_flow->TxNextArrivalUs :
                                                  hazard_flow->RxNextArrivalUs;
            UINT64 predicted_interval_us =
                last_arrival != 0u && predicted_arrival > last_arrival ?
                    predicted_arrival - last_arrival : 0u;
            UINT64 idle_limit_us = (UINT64)(outbound ?
                gb->Cfg->GameBubble.OutboundIdleResetMs :
                gb->Cfg->GameBubble.InboundIdleResetMs) * 1000ULL;
            /* An idle gap has no valid preceding cadence forecast. Do not
             * feed it to N2's residual quantile; the normal direction reset
             * below remains the owner of idle lifecycle semantics. */
            if (idle_limit_us == 0u || interval_us < idle_limit_us)
                npgb_conformal_observe(hazard_flow, &gb->Cfg->GameBubble,
                    outbound, now_us, interval_us, predicted_interval_us);
            npgb_hazard_observe(hazard_flow, &gb->Cfg->GameBubble,
                outbound, now_us, interval_us,
                idle_limit_us != 0u && interval_us >= idle_limit_us);
        }
        npgb_observe_tcp_rtt(gb, core, key, rtt_key, dir, raw, l4_off, pkt_len, now_us);
        WdnpGameBubbleOnPacket(gb, core, key, rtt_key, dir, pkt_len, now_us);
        if (!hazard_flow) hazard_flow = npgb_find(gb, key, FALSE);
        npgb_update_n3_spin_cache_locked(gb, dir == 0u,
            old_n3_minimum, hazard_flow);
        /* Keep the shared 0/1/3 scheduler byte-for-byte isolated from the
         * Logic 2 path; N2's post-schedule window selection is applied here.
         * Logic 2 applies the same selector in its own scheduler include. */
        if (memory_logic != 2u)
            npgb_conformal_apply_window(hazard_flow,
                &gb->Cfg->GameBubble, dir == 0u);
        if (gb->TrafficTrace) {
            baseline_flow = memory_flow ? memory_flow : npgb_find(gb, key, FALSE);
            if (baseline_flow) {
                if (gb->PatternMemory &&
                    ((dir == 0u && gb->Cfg->GameBubble.PatternMemoryOutboundMode != 0u) ||
                     (dir != 0u && gb->Cfg->GameBubble.PatternMemoryInboundMode != 0u))) {
                    if (baseline_flow->PatternMemory[dir].MemoryOverrideActive ||
                        baseline_flow->PatternMemory[dir].IncumbentDeadlineUs != 0u) {
                        baseline_deadline =
                            baseline_flow->PatternMemory[dir].IncumbentDeadlineUs;
                    } else {
                        baseline_deadline = (dir == 0u) ?
                            baseline_flow->TxEligibleDeadlineUs :
                            baseline_flow->RxEligibleDeadlineUs;
                    }
                } else {
                    baseline_deadline = (dir == 0u) ?
                        baseline_flow->TxEligibleDeadlineUs :
                        baseline_flow->RxEligibleDeadlineUs;
                }
            }
            WdnpGbTraceRecordBaseline(gb->TrafficTrace, key, dir,
                memory_logic, now_us, baseline_deadline);
        }
        LeaveCriticalSection(&gb->Lock);
        return;
    }
    /* Untimestamped Core fallback is not a trace source: the Relay capture
     * observer owns the single serialized record for each packet. */
    npgb_observe_tcp_rtt(gb, core, key, rtt_key, dir, raw, l4_off, pkt_len, now_us);
    WdnpGameBubbleOnPacket(gb, core, key, rtt_key, dir, pkt_len, now_us);
}

/* Fast post-QoS duplicate check. The pre-QoS observer owns the sample for
 * this capture timestamp; Core must not re-enter the full predictor path. */

BOOL WdnpGameBubbleIsKnownFlow(WDNP_GAMEBUBBLE *gb,
                               const WDNP_FLOW_KEY *key)
{
    BOOL known = FALSE;
    if (!gb || !gb->Cfg || !key || !gb->Cfg->GameBubble.Enabled)
        return FALSE;
    EnterCriticalSection(&gb->Lock);
    known = (npgb_find(gb, key, FALSE) != NULL);
    LeaveCriticalSection(&gb->Lock);
    return known;
}

BOOL WdnpGameBubbleWasCaptureObserved(WDNP_GAMEBUBBLE *gb,
                                      const WDNP_FLOW_KEY *key,
                                      UINT8 dir, UINT64 now_us)
{
    WDNP_GB_FLOW *existing;
    UINT64 last_arrival;
    BOOL observed = FALSE;
    if (!gb || !gb->Cfg || !key || dir > 1u || now_us == 0)
        return FALSE;
    EnterCriticalSection(&gb->Lock);
    existing = npgb_find(gb, key, FALSE);
    if (existing) {
        last_arrival = dir == 0u ? existing->TxLastArrivalUs :
                                   existing->RxLastArrivalUs;
        observed = (last_arrival >= now_us);
    }
    LeaveCriticalSection(&gb->Lock);
    return observed;
}




static VOID npgb_l2_reset_direction_state(WDNP_GB_FLOW *f, BOOL outbound);

static VOID npgb_clear_inbound_state_locked(WDNP_GAMEBUBBLE *gb)
{
    UINT32 i;
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 base_window;

    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    base_window = gc->InboundPreemptWindowUs;
    if (base_window < gc->InboundAdaptiveWindowMinUs)
        base_window = gc->InboundAdaptiveWindowMinUs;
    if (base_window > gc->InboundAdaptiveWindowMaxUs)
        base_window = gc->InboundAdaptiveWindowMaxUs;

    for (i = 0; i < gb->ActiveCount; i++) {
        UINT32 flow_idx = gb->ActiveIndices[i];
        WDNP_GB_FLOW *f;
        if (flow_idx >= WDNP_GB_BUCKETS) continue;
        f = &gb->Flows[flow_idx];
        if (!f->InUse) continue;

        npgb_l3_reset(f, FALSE);
        f->RxLevelUs = f->RxTrendUs = f->RxVarUs = 0.0;
        f->RxLastArrivalUs = f->RxNextArrivalUs = f->RxEligibleDeadlineUs = 0;
        f->RxConfidencePct = f->RxSamples = f->RxPredErrors = 0;
        f->RxPredErrSumUs = 0;
        f->RxArmed = FALSE;
        f->RxArmedHits = f->RxArmedMisses = 0;
        f->RxBurstCount = 0;
        f->RxPredErrEwmaUs = f->RxPredErrContributionUs = 0.0;
        f->RxPredErrContributionActive = FALSE;
        f->RxEffectiveWindowUs = base_window;
        f->RxBurstToBurstUs = 0.0;
        f->RxBurstToBurstSamples = 0;
        f->RxLastBurstEndUs = 0;
        f->LagEwmaUs = 0.0;
        f->LagSamples = 0;

        f->RxFastLevelUs = f->RxHoltPredIntervalUs = 0.0;
        f->RxFastPredIntervalUs = 0.0;
        f->RxHoltPredErrEwmaUs = f->RxFastPredErrEwmaUs = 0.0;
        f->RxFastSamples = f->RxHoltErrSamples = f->RxFastErrSamples = 0;
        f->RxShiftUpCount = f->RxShiftDownCount = 0;
        f->RxHoltCalHitRatePct = f->RxFastCalHitRatePct = 0.0;
        f->RxEnsembleCalHitRatePct = 0.0;
        f->RxHoltCalSamples = f->RxFastCalSamples = 0;
        f->RxEnsembleCalSamples = 0;
        f->RxEnsemblePredIntervalUs = 0.0;
        ZeroMemory(f->RxRobustHistoryUs, sizeof(f->RxRobustHistoryUs));
        f->RxRobustHistoryCount = f->RxRobustHistoryNext = 0;
        f->RxLongLevelUs = f->RxLongPredIntervalUs = f->RxLongPredErrEwmaUs = 0.0;
        f->RxLongSamples = f->RxLongErrSamples = 0;
        npgb_phase_pll_clear(f, FALSE);
        npgb_bayes_reset(f, FALSE);
        npgb_l2_reset_direction_state(f, FALSE);
    }

    InterlockedExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0);
    InterlockedExchange64(&gb->RxDeadlinePublishCount, 0);
    InterlockedExchange64(&gb->TotalPktsRx, 0);
    InterlockedExchange64(&gb->RxArmedHits, 0);
    InterlockedExchange64(&gb->RxArmedMisses, 0);
    gb->RxPredErrContributionSumUs = 0.0;
    gb->RxPredErrContributionCount = 0;
    gb->RxLeadErrorEwmaUs = 0.0;
    gb->RxLeadErrorEwmaSamples = 0;
    gb->RxLeadErrorFlowIdx = 0xFFFFFFFFu;
    gb->RxLeadErrorExactUs = 0.0;
    gb->RxLeadErrorCacheValid = TRUE;
    InterlockedExchange64(&gb->RxLeadErrorUs, 0);

    gb->RxAdaptiveWindowUs = base_window;
    gb->RxLastAdaptiveAdjustMs = 0;
    gb->RxLastAdaptiveHits = gb->RxLastAdaptiveMisses = 0;
    gb->LastRxConfidencePct = 0;
    gb->RxConfidenceLeadTier = gb->RxConfidenceLeadPendingTier = 2u;
    gb->RxConfidenceLeadPendingTicks = 0;
    gb->RxConfidenceLeadScalePermille = 1000u;

    InterlockedExchange(&gb->RxSpinFbEpisodes, 0);
    InterlockedExchange(&gb->RxSpinFbUseful, 0);
    InterlockedExchange(&gb->RxSpinFbEmptyPolls, 0);
    InterlockedExchange(&gb->RxSpinFbMaxBusyUs, 0);
    InterlockedExchange(&gb->RxSpinFbGoodStreak, 0);
    InterlockedExchange(&gb->RxSpinFbBadStreak, 0);
    InterlockedExchange(&gb->RxSpinFbLeadAdjustUs, 0);
    InterlockedExchange64(&gb->RxSpinFbLastAdjustMs, 0);

    /* Tick republishes the combined deadline from TX only after this reset. */
    InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs, 0);
    gb->AdaptiveWindowUs = (gb->TxAdaptiveWindowUs > gb->RxAdaptiveWindowUs) ?
                           gb->TxAdaptiveWindowUs : gb->RxAdaptiveWindowUs;
}

/* Clear all OUT/TX-owned predictor, calibration, adaptive, deadline and
 * spin-feedback state while EnableOutbound is off. RX state is untouched.
 * Caller holds gb->Lock. */
static VOID npgb_clear_outbound_state_locked(WDNP_GAMEBUBBLE *gb)
{
    UINT32 i;
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 base_window;

    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    base_window = gc->OutboundPreemptWindowUs;
    if (base_window < gc->OutboundAdaptiveWindowMinUs)
        base_window = gc->OutboundAdaptiveWindowMinUs;
    if (base_window > gc->OutboundAdaptiveWindowMaxUs)
        base_window = gc->OutboundAdaptiveWindowMaxUs;

    for (i = 0; i < gb->ActiveCount; i++) {
        UINT32 flow_idx = gb->ActiveIndices[i];
        WDNP_GB_FLOW *f;
        if (flow_idx >= WDNP_GB_BUCKETS) continue;
        f = &gb->Flows[flow_idx];
        if (!f->InUse) continue;

        npgb_l3_reset(f, TRUE);
        f->TxLevelUs = f->TxTrendUs = f->TxVarUs = 0.0;
        f->TxLastArrivalUs = f->TxNextArrivalUs = f->TxEligibleDeadlineUs = 0;
        f->TxConfidencePct = f->TxSamples = f->TxPredErrors = 0;
        f->TxPredErrSumUs = 0;
        f->TxArmed = FALSE;
        f->TxArmedHits = f->TxArmedMisses = 0;
        f->TxBurstCount = 0;
        f->TxPredErrEwmaUs = f->TxPredErrContributionUs = 0.0;
        f->TxPredErrContributionActive = FALSE;
        f->TxEffectiveWindowUs = base_window;
        f->TxBurstToBurstUs = 0.0;
        f->TxBurstToBurstSamples = 0;
        f->TxLastBurstEndUs = 0;
        f->LagEwmaUs = 0.0;
        f->LagSamples = 0;

        f->TxFastLevelUs = f->TxHoltPredIntervalUs = 0.0;
        f->TxFastPredIntervalUs = 0.0;
        f->TxHoltPredErrEwmaUs = f->TxFastPredErrEwmaUs = 0.0;
        f->TxFastSamples = f->TxHoltErrSamples = f->TxFastErrSamples = 0;
        f->TxShiftUpCount = f->TxShiftDownCount = 0;
        f->TxHoltCalHitRatePct = f->TxFastCalHitRatePct = 0.0;
        f->TxEnsembleCalHitRatePct = 0.0;
        f->TxHoltCalSamples = f->TxFastCalSamples = 0;
        f->TxEnsembleCalSamples = 0;
        f->TxEnsemblePredIntervalUs = 0.0;
        ZeroMemory(f->TxRobustHistoryUs, sizeof(f->TxRobustHistoryUs));
        f->TxRobustHistoryCount = f->TxRobustHistoryNext = 0;
        f->TxLongLevelUs = f->TxLongPredIntervalUs = f->TxLongPredErrEwmaUs = 0.0;
        f->TxLongSamples = f->TxLongErrSamples = 0;
        npgb_phase_pll_clear(f, TRUE);
        npgb_bayes_reset(f, TRUE);
        npgb_l2_reset_direction_state(f, TRUE);
    }

    InterlockedExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0);
    InterlockedExchange64(&gb->TxDeadlinePublishCount, 0);
    InterlockedExchange64(&gb->TotalPktsTx, 0);
    InterlockedExchange64(&gb->TxArmedHits, 0);
    InterlockedExchange64(&gb->TxArmedMisses, 0);
    gb->TxPredErrContributionSumUs = 0.0;
    gb->TxPredErrContributionCount = 0;

    gb->TxAdaptiveWindowUs = base_window;
    gb->TxLastAdaptiveAdjustMs = 0;
    gb->TxLastAdaptiveHits = gb->TxLastAdaptiveMisses = 0;
    gb->LastTxConfidencePct = 0;
    gb->TxConfidenceLeadTier = gb->TxConfidenceLeadPendingTier = 2u;
    gb->TxConfidenceLeadPendingTicks = 0;
    gb->TxConfidenceLeadScalePermille = 1000u;

    InterlockedExchange(&gb->TxSpinFbEpisodes, 0);
    InterlockedExchange(&gb->TxSpinFbUseful, 0);
    InterlockedExchange(&gb->TxSpinFbEmptyPolls, 0);
    InterlockedExchange(&gb->TxSpinFbMaxBusyUs, 0);
    InterlockedExchange(&gb->TxSpinFbGoodStreak, 0);
    InterlockedExchange(&gb->TxSpinFbBadStreak, 0);
    InterlockedExchange(&gb->TxSpinFbLeadAdjustUs, 0);
    InterlockedExchange64(&gb->TxSpinFbLastAdjustMs, 0);

    /* Tick republishes the combined deadline from RX only after this reset. */
    InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs, 0);
    gb->AdaptiveWindowUs = (gb->TxAdaptiveWindowUs > gb->RxAdaptiveWindowUs) ?
                           gb->TxAdaptiveWindowUs : gb->RxAdaptiveWindowUs;
}

/* Rebuild only the Tick anchor's eligible deadline using the exact
 * selector-specific transforms already used by the packet schedulers.
 * The predictor's NextArrival/Ensemble state is deliberately not modified. */
static VOID npgb_apply_tick_anchor_deadline(
    WDNP_GAMEBUBBLE *gb, WDNP_GB_FLOW *f, BOOL outbound,
    UINT32 model_logic, UINT64 base_deadline,
    const WDNP_CFG_GAME_BUBBLE *gc,
    const WDNP_CFG_GAME_BUBBLE *l2_gc)
{
    UINT64 deadline_us = base_deadline;

    if (!gb || !f || !gc || deadline_us == 0u)
        return;

    if (model_logic == 3u) {
        UINT32 regime = outbound ? f->TxL3Regime : f->RxL3Regime;
        if (regime < 4u && gc->L3DeadlineSigmaKPermille != 0u &&
            gc->L3DeadlineCvReferencePermille != 0u) {
            deadline_us = npgb_l3_shift_deadline_by_residual_sigma(
                deadline_us, WdnpNowUs(),
                outbound ? f->TxL3RegimeResidualVariance[regime] :
                           f->RxL3RegimeResidualVariance[regime],
                outbound ? f->TxL3RegimeResidualSamples[regime] :
                           f->RxL3RegimeResidualSamples[regime],
                outbound ? f->TxL3RegimeMeanUs[regime] :
                           f->RxL3RegimeMeanUs[regime],
                outbound ? f->TxL3RegimeMeanSamples[regime] :
                           f->RxL3RegimeMeanSamples[regime],
                gc->L3DeadlineSigmaKPermille,
                gc->L3DeadlineCvReferencePermille);
        }
    } else if (model_logic == 2u) {
        UINT32 regime, samples, mean_samples;
        double empirical_shift, variance, mean;
        UINT64 now_us, max_shift_us;

        if (!l2_gc) return;
        if ((l2_gc->L2TechniqueDisableMask &
             WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE) == 0u) {
            regime = outbound ? f->TxL2Regime : f->RxL2Regime;
            empirical_shift = regime < 4u ?
                (outbound ? f->TxL2EmpiricalOffsetUs[regime] :
                            f->RxL2EmpiricalOffsetUs[regime]) : 0.0;
            if (empirical_shift > 0.0) {
                now_us = WdnpNowUs();
                if (deadline_us > now_us + 1u) {
                    max_shift_us = deadline_us - now_us - 1u;
                    if (empirical_shift > (double)max_shift_us)
                        empirical_shift = (double)max_shift_us;
                    deadline_us -= (UINT64)empirical_shift;
                }
            }
        }

        if ((l2_gc->L2TechniqueDisableMask &
             WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT) == 0u &&
            l2_gc->L3DeadlineSigmaKPermille != 0u &&
            l2_gc->L3DeadlineCvReferencePermille != 0u) {
            if (outbound) {
                variance = f->TxL2ResidualVarianceUs2;
                samples = f->TxL2ResidualSamples;
                mean = f->TxL2IntervalMeanUs;
                mean_samples = f->TxL2IntervalSamples;
            } else {
                variance = f->RxL2ResidualVarianceUs2;
                samples = f->RxL2ResidualSamples;
                mean = f->RxL2IntervalMeanUs;
                mean_samples = f->RxL2IntervalSamples;
            }
            deadline_us = npgb_l3_shift_deadline_by_residual_sigma(
                deadline_us, WdnpNowUs(), variance, samples, mean,
                mean_samples, l2_gc->L3DeadlineSigmaKPermille,
                l2_gc->L3DeadlineCvReferencePermille);
        }
        if (outbound) f->TxEligibleDeadlineUs = deadline_us;
        else f->RxEligibleDeadlineUs = deadline_us;
        return;
    }

    if (outbound) f->TxEligibleDeadlineUs = deadline_us;
    else f->RxEligibleDeadlineUs = deadline_us;
}

VOID WdnpGameBubbleTick(WDNP_GAMEBUBBLE *gb, UINT64 now_ms)
{
    UINT64 now_us, now_seen_ms, grace_ms, tx_miss_us, rx_miss_us;
    BOOL need_high = FALSE;
    BOOL do_adjust = FALSE;
    BOOL do_anchor = FALSE;
    UINT32 armed = 0, i, memory_generation = 0;
    UINT64 earliest = 0, earliest_rx = 0, earliest_tx = 0;
    UINT32 earliest_idx = 0xFFFFFFFFu;
    UINT32 tx_confidence_for_lead = 0, rx_confidence_for_lead = 0;
    BOOL tx_adaptive_changed = FALSE, rx_adaptive_changed = FALSE;
    double tx_adaptive_hit_rate = 0.0, rx_adaptive_hit_rate = 0.0;
    UINT64 tx_adaptive_hits = 0, tx_adaptive_misses = 0;
    UINT64 rx_adaptive_hits = 0, rx_adaptive_misses = 0;
    UINT32 tx_adaptive_window_log = 0, rx_adaptive_window_log = 0;
    const WDNP_CFG_GAME_BUBBLE *gc;
    WDNP_CFG_GAME_BUBBLE l2_effective_gc;
    BOOL l2_effective_gc_ready = FALSE;

    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    do_anchor = gc->EnableStableTickAnchor && gc->SpinMode > 0;
    if (!gc->Enabled || !gc->EnablePredictiveTimer) {
        EnterCriticalSection(&gb->Lock);
        InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs, 0);
        InterlockedExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0);
        InterlockedExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0);
        InterlockedExchange64(&gb->RxLeadErrorUs, 0);
        gb->RxLeadErrorExactUs = 0.0;
        gb->RxLeadErrorFlowIdx = 0xFFFFFFFFu;
        gb->RxLeadErrorCacheValid = FALSE;
        if ((!gc->Enabled || !gc->EnableHighRttCompensation) &&
            gb->CompensationActive) {
            gb->CompensationActive = FALSE;
            InterlockedIncrement64(&gb->CompensationExits);
        }
        npgb_apply_nt_timer(gb, FALSE);
        if (gb->Count != 0) {
            for (i = 0; i < gb->ActiveCount; i++) {
                UINT32 flow_idx = gb->ActiveIndices[i];
                WDNP_GB_FLOW *flow = &gb->Flows[flow_idx];
                if (!gc->Enabled)
                    npgb_clear_flow_error_contributions_locked(gb, flow);
                flow->TxArmed = FALSE;
                flow->RxArmed = FALSE;
                flow->TxEligibleDeadlineUs = 0;
                flow->RxEligibleDeadlineUs = 0;
            }
        }
        if (gb->CurrentTimerPeriod > 0) {
            timeEndPeriod((UINT)gb->CurrentTimerPeriod);
            gb->CurrentTimerPeriod = 0;
            InterlockedIncrement64(&gb->TimerRestores);
        }
        npgb_set_execution_state(gb, FALSE);
        LeaveCriticalSection(&gb->Lock);
        return;
    }

    now_us = WdnpNowUs();
    now_seen_ms = WdnpNowMs();
    grace_ms = (UINT64)gc->PreemptGraceMs;
    tx_miss_us = (UINT64)gc->OutboundPreemptMissTimeoutUs;
    rx_miss_us = (UINT64)gc->InboundPreemptMissTimeoutUs;

    EnterCriticalSection(&gb->Lock);
    if (do_anchor &&
        (gc->OutboundUseResetBasedModelLogic == 2u ||
         gc->InboundUseResetBasedModelLogic == 2u)) {
        npgb_l2_make_effective_config(gc, &l2_effective_gc);
        l2_effective_gc_ready = TRUE;
    }
    if (gb->PatternMemory &&
        (gc->PatternMemoryOutboundMode == 2u ||
         gc->PatternMemoryInboundMode == 2u))
        memory_generation = WdnpGbMemoryGeneration(gb->PatternMemory);
    if (gb->LastAdjustTickMs == 0 || now_ms < gb->LastAdjustTickMs ||
        now_ms - gb->LastAdjustTickMs >= (UINT64)gc->TickAdjustIntervalMs) {
        do_adjust = TRUE;
        gb->LastAdjustTickMs = now_ms;
    }
    if (!gc->EnableInbound) {
        if (gb->InboundRuntimeEnabled) {
            /* Legacy aggregate counters include both directions. Retain TX
             * history and discard the accumulated RX contribution. */
            InterlockedExchange64(&gb->ArmedHits,
                gc->EnableOutbound ?
                    InterlockedCompareExchange64(&gb->TxArmedHits, 0, 0) : 0);
            InterlockedExchange64(&gb->ArmedMisses,
                gc->EnableOutbound ?
                    InterlockedCompareExchange64(&gb->TxArmedMisses, 0, 0) : 0);
            gb->PreArmJitterUs = 0.0;
            gb->PostArmJitterUs = 0.0;
            gb->InboundRuntimeEnabled = FALSE;
        }
        npgb_clear_inbound_state_locked(gb);
    } else {
        gb->InboundRuntimeEnabled = TRUE;
    }
    if (!gc->EnableOutbound) {
        if (gb->OutboundRuntimeEnabled) {
            /* Symmetric OUT->OFF transition: retain RX history only. */
            InterlockedExchange64(&gb->ArmedHits,
                gc->EnableInbound ?
                    InterlockedCompareExchange64(&gb->RxArmedHits, 0, 0) : 0);
            InterlockedExchange64(&gb->ArmedMisses,
                gc->EnableInbound ?
                    InterlockedCompareExchange64(&gb->RxArmedMisses, 0, 0) : 0);
            gb->PreArmJitterUs = 0.0;
            gb->PostArmJitterUs = 0.0;
            gb->OutboundRuntimeEnabled = FALSE;
        }
        npgb_clear_outbound_state_locked(gb);
    } else {
        gb->OutboundRuntimeEnabled = TRUE;
    }
    if (!gc->EnableHighRttCompensation && gb->CompensationActive) {
        gb->CompensationActive = FALSE;
        InterlockedIncrement64(&gb->CompensationExits);
    }
    if (gb->Count != 0) {
        for (i = 0; i < gb->ActiveCount; i++) {
            UINT32 flow_idx = gb->ActiveIndices[i];
            WDNP_GB_FLOW *f = &gb->Flows[flow_idx];
            UINT64 tx_deadline = 0, rx_deadline = 0;
            UINT64 tx_window = (UINT64)f->TxEffectiveWindowUs;
            UINT64 rx_window = (UINT64)f->RxEffectiveWindowUs;
            UINT64 remaining;

            if (!f->InUse) continue;
            if (f->PatternMemory[0].MemoryOverrideActive &&
                (gc->PatternMemoryOutboundMode != 2u ||
                 f->PatternMemory[0].DatabaseGeneration != memory_generation)) {
                f->TxEligibleDeadlineUs = f->PatternMemory[0].IncumbentDeadlineUs;
                f->PatternMemory[0].MemoryOverrideActive = 0u;
            }
            if (f->PatternMemory[1].MemoryOverrideActive &&
                (gc->PatternMemoryInboundMode != 2u ||
                 f->PatternMemory[1].DatabaseGeneration != memory_generation)) {
                f->RxEligibleDeadlineUs = f->PatternMemory[1].IncumbentDeadlineUs;
                f->PatternMemory[1].MemoryOverrideActive = 0u;
            }
            {
                UINT32 flow_idle_ms = (gc->OutboundIdleResetMs > gc->InboundIdleResetMs) ?
                                      gc->OutboundIdleResetMs : gc->InboundIdleResetMs;
                if (now_seen_ms >= f->LastSeenMs &&
                    now_seen_ms - f->LastSeenMs > (UINT64)flow_idle_ms) {
                    npgb_clear_flow_error_contributions_locked(gb, f);
                    if (gb->RxLeadErrorFlowIdx == flow_idx) {
                        gb->RxLeadErrorFlowIdx = 0xFFFFFFFFu;
                        gb->RxLeadErrorCacheValid = FALSE;
                    }
                    f->TxArmed = FALSE;
                    f->RxArmed = FALSE;
                    f->TxNextArrivalUs = 0;
                    f->RxNextArrivalUs = 0;
                    f->TxEligibleDeadlineUs = 0;
                    f->RxEligibleDeadlineUs = 0;
                    continue;
                }
            }
            /* Expire each directional prediction independently even while
             * the opposite direction keeps this flow active. */
            if (f->TxLastArrivalUs != 0 && now_us >= f->TxLastArrivalUs &&
                now_us - f->TxLastArrivalUs > (UINT64)gc->OutboundIdleResetMs * 1000ULL) {
                f->TxArmed = FALSE;
                f->TxNextArrivalUs = 0;
                f->TxEligibleDeadlineUs = 0;
                f->PatternMemory[0].MemoryOverrideActive = 0u;
            }
            if (f->RxLastArrivalUs != 0 && now_us >= f->RxLastArrivalUs &&
                now_us - f->RxLastArrivalUs > (UINT64)gc->InboundIdleResetMs * 1000ULL) {
                f->RxArmed = FALSE;
                f->RxNextArrivalUs = 0;
                f->RxEligibleDeadlineUs = 0;
                f->PatternMemory[1].MemoryOverrideActive = 0u;
                if (gb->RxLeadErrorFlowIdx == flow_idx) {
                    gb->RxLeadErrorFlowIdx = 0xFFFFFFFFu;
                    gb->RxLeadErrorCacheValid = FALSE;
                }
            }
            /* Restore the old stable-cadence anchor without bypassing the
             * confidence/calibration decision made by OnPacket. Only an
             * already-eligible flow may have its predicted interval snapped. */
            if (do_anchor) {
                if (gc->EnableOutbound &&
                    f->PatternMemory[0].MemoryOverrideActive == 0u &&
                    f->TxBurstCount == 0 && f->TxLastArrivalUs != 0 && f->TxEligibleDeadlineUs != 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->TxLevelUs, f->TxVarUs, f->TxSamples);
                    if (stable_tick >= gc->OutboundPredictionMinIntervalUs &&
                        stable_tick <= gc->OutboundPredictionMaxIntervalUs) {
                        UINT64 base_deadline = npgb_prediction_deadline(
                            f->TxLastArrivalUs, (double)stable_tick);
                        npgb_apply_tick_anchor_deadline(gb, f, TRUE,
                            gc->OutboundUseResetBasedModelLogic,
                            base_deadline, gc,
                            l2_effective_gc_ready ? &l2_effective_gc : NULL);
                    }
                }
                if (gc->EnableInbound &&
                    f->PatternMemory[1].MemoryOverrideActive == 0u &&
                    f->RxBurstCount == 0 && f->RxLastArrivalUs != 0 && f->RxEligibleDeadlineUs != 0) {
                    UINT32 stable_tick = npgb_stable_tick_period(
                        f->RxLevelUs, f->RxVarUs, f->RxSamples);
                    if (stable_tick >= gc->InboundPredictionMinIntervalUs &&
                        stable_tick <= gc->InboundPredictionMaxIntervalUs) {
                        UINT64 base_deadline = npgb_prediction_deadline(
                            f->RxLastArrivalUs, (double)stable_tick);
                        npgb_apply_tick_anchor_deadline(gb, f, FALSE,
                            gc->InboundUseResetBasedModelLogic,
                            base_deadline, gc,
                            l2_effective_gc_ready ? &l2_effective_gc : NULL);
                    }
                }
            }

            /* Expire stale eligibility before it can poison the global
             * earliest-deadline selection for unrelated active flows. */
            if (gc->EnableOutbound) tx_deadline = f->TxEligibleDeadlineUs;
            if (gc->EnableInbound) rx_deadline = f->RxEligibleDeadlineUs;
            if (tx_deadline != 0 && now_us > tx_deadline &&
                now_us - tx_deadline > tx_miss_us) {
                if (f->TxArmed) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->TxArmedMisses);
                    npgb_add_u64_sat(&f->TxArmedMisses, 1ULL);
                }
                f->TxArmed = FALSE;
                f->TxEligibleDeadlineUs = 0;
                f->PatternMemory[0].MemoryOverrideActive = 0u;
                tx_deadline = 0;
            }
            if (rx_deadline != 0 && now_us > rx_deadline &&
                now_us - rx_deadline > rx_miss_us) {
                if (f->RxArmed) {
                    InterlockedIncrement64(&gb->ArmedMisses);
                    InterlockedIncrement64(&gb->RxArmedMisses);
                    npgb_add_u64_sat(&f->RxArmedMisses, 1ULL);
                }
                f->RxArmed = FALSE;
                f->RxEligibleDeadlineUs = 0;
                f->PatternMemory[1].MemoryOverrideActive = 0u;
                rx_deadline = 0;
                if (gb->RxLeadErrorFlowIdx == flow_idx) {
                    gb->RxLeadErrorFlowIdx = 0xFFFFFFFFu;
                    gb->RxLeadErrorCacheValid = FALSE;
                }
            }

            /* Effective windows are cached by OnPacket with the confidence tier applied. */
            if (tx_deadline && (earliest_tx == 0 || tx_deadline < earliest_tx)) {
                earliest_tx = tx_deadline;
                if (gc->EnableConfidenceLead)
                    tx_confidence_for_lead = f->TxConfidencePct;
            }

            if (tx_deadline && (earliest == 0 || tx_deadline < earliest)) {
                earliest = tx_deadline;
                earliest_idx = flow_idx;
            }
            if (rx_deadline) {
                if (earliest == 0 || rx_deadline < earliest) {
                    earliest = rx_deadline;
                    earliest_idx = flow_idx;
                }
                if (earliest_rx == 0 || rx_deadline < earliest_rx) {
                    earliest_rx = rx_deadline;
                    if (gc->EnableConfidenceLead)
                        rx_confidence_for_lead = f->RxConfidencePct;
                }
            }

            if (tx_deadline) {
                if (tx_deadline > now_us) {
                    remaining = tx_deadline - now_us;
                    if (remaining <= tx_window) {
                        need_high = TRUE;
                        if (!f->TxArmed) f->TxArmed = TRUE;
                        armed++;
                    }
                } else {
                    remaining = now_us - tx_deadline;
                    if (f->TxArmed && remaining > tx_miss_us) {
                        f->TxArmed = FALSE;
                        InterlockedIncrement64(&gb->ArmedMisses);
                        InterlockedIncrement64(&gb->TxArmedMisses);
                        npgb_add_u64_sat(&f->TxArmedMisses, 1ULL);
                    }
                }
            } else if (f->TxArmed) {
                f->TxArmed = FALSE;
            }

            if (rx_deadline) {
                if (rx_deadline > now_us) {
                    remaining = rx_deadline - now_us;
                    if (remaining <= rx_window) {
                        need_high = TRUE;
                        if (!f->RxArmed) f->RxArmed = TRUE;
                        armed++;
                    }
                } else {
                    remaining = now_us - rx_deadline;
                    if (f->RxArmed && remaining > rx_miss_us) {
                        f->RxArmed = FALSE;
                        InterlockedIncrement64(&gb->ArmedMisses);
                        InterlockedIncrement64(&gb->RxArmedMisses);
                        npgb_add_u64_sat(&f->RxArmedMisses, 1ULL);
                    }
                }
            } else if (f->RxArmed) {
                f->RxArmed = FALSE;
            }
        }
    }

    /* Adaptive-window and confidence-lead work run at the configured cadence.
     * Deadline publication, expiry, and miss accounting above remain per-Tick. */
    if (do_adjust) {
        rx_adaptive_changed = npgb_adjust_adaptive_window_direction_locked(
            gb, FALSE, now_seen_ms, &rx_adaptive_hit_rate,
            &rx_adaptive_hits, &rx_adaptive_misses);
        tx_adaptive_changed = npgb_adjust_adaptive_window_direction_locked(
            gb, TRUE, now_seen_ms, &tx_adaptive_hit_rate,
            &tx_adaptive_hits, &tx_adaptive_misses);

        if (gc->EnableConfidenceLead) {
            if (gc->EnableOutbound) {
                gb->LastTxConfidencePct = tx_confidence_for_lead;
                npgb_update_confidence_lead_state(gb, TRUE, tx_confidence_for_lead);
            }
            if (gc->EnableInbound) {
                gb->LastRxConfidencePct = rx_confidence_for_lead;
                npgb_update_confidence_lead_state(gb, FALSE, rx_confidence_for_lead);
            }
        }
    }

    InterlockedExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs,
                          (LONG64)earliest_tx);
    InterlockedExchange64((volatile LONG64 *)&gb->EarliestNextArrivalUs,
                          (LONG64)earliest);
    InterlockedExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs,
                          (LONG64)earliest_rx);
    if (gc->EnableInbound && !gb->RxLeadErrorCacheValid)
        npgb_recompute_rx_lead_error_locked(gb);
    {
        double max_rx_lead_error_us = gc->EnableInbound ?
                                      gb->RxLeadErrorExactUs : 0.0;
    if (max_rx_lead_error_us > 0.0) {
        if (gb->RxLeadErrorEwmaSamples == 0)
            gb->RxLeadErrorEwmaUs = max_rx_lead_error_us;
        else
            gb->RxLeadErrorEwmaUs = (1.0 - 0.3) * gb->RxLeadErrorEwmaUs +
                                     0.3 * max_rx_lead_error_us;
        if (gb->RxLeadErrorEwmaSamples < 0xFFFFFFFFu)
            gb->RxLeadErrorEwmaSamples++;
    }
    if (max_rx_lead_error_us >= (double)0x7fffffffffffffffLL)
        InterlockedExchange64(&gb->RxLeadErrorUs, (LONG64)0x7fffffffffffffffLL);
    else
        InterlockedExchange64(&gb->RxLeadErrorUs,
                              (LONG64)max_rx_lead_error_us);
    }
    gb->EarliestFlowIdx = earliest_idx;

    if (need_high)
        gb->TimerHighSinceMs = now_ms;

    if (need_high && gb->CurrentTimerPeriod == 0) {
        UINT32 requested_period = gc->TimerResolutionMs;
        if (timeBeginPeriod((UINT)requested_period) == TIMERR_NOERROR) {
            gb->CurrentTimerPeriod = requested_period;
            gb->TimerHighSinceMs = now_ms;
            InterlockedIncrement64(&gb->TimerBoosts);
            npgb_apply_nt_timer(gb, TRUE);
            WdxControlLogAt(CC_LOG_TRACE,
                "GB timer %ums ON (armed=%u earliest=%lluus)\n",
                (unsigned)requested_period, armed,
                (unsigned long long)earliest);
        }
    } else if (!need_high && gb->CurrentTimerPeriod > 0) {
        if (gb->TimerHighSinceMs == 0 || now_ms < gb->TimerHighSinceMs ||
            now_ms - gb->TimerHighSinceMs > grace_ms) {
            timeEndPeriod((UINT)gb->CurrentTimerPeriod);
            gb->CurrentTimerPeriod = 0;
            InterlockedIncrement64(&gb->TimerRestores);
            npgb_apply_nt_timer(gb, FALSE);
            WdxControlLogAt(CC_LOG_TRACE, "GB timer request OFF\n");
        }
    }

    tx_adaptive_window_log = gb->TxAdaptiveWindowUs;
    rx_adaptive_window_log = gb->RxAdaptiveWindowUs;
    npgb_set_execution_state(gb, need_high);
    LeaveCriticalSection(&gb->Lock);

    if (rx_adaptive_changed) {
        WdxControlLogAt(CC_LOG_INFO,
            "GB adaptive IN/RX: window=%uus hit_rate=%.1f%% (hits=%llu misses=%llu)\n",
            (unsigned)rx_adaptive_window_log, rx_adaptive_hit_rate,
            (unsigned long long)rx_adaptive_hits,
            (unsigned long long)rx_adaptive_misses);
    }
    if (tx_adaptive_changed) {
        WdxControlLogAt(CC_LOG_INFO,
            "GB adaptive OUT/TX: window=%uus hit_rate=%.1f%% (hits=%llu misses=%llu)\n",
            (unsigned)tx_adaptive_window_log, tx_adaptive_hit_rate,
            (unsigned long long)tx_adaptive_hits,
            (unsigned long long)tx_adaptive_misses);
    }
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpGameBubbleStatsJson(WDNP_GAMEBUBBLE *gb)
{
    char *buf;
    SIZE_T cap = 22000;
    int n;
    UINT32 armed = 0, flows = 0, i;
    double red = 0.0;
    UINT64 hits, misses;
    double hit_rate = 0.0;
    double tx_holt_cal_sum = 0.0, tx_fast_cal_sum = 0.0;
    double tx_ensemble_cal_sum = 0.0, rx_holt_cal_sum = 0.0;
    double rx_fast_cal_sum = 0.0, rx_ensemble_cal_sum = 0.0;
    UINT64 tx_holt_cal_n = 0, tx_fast_cal_n = 0, tx_ensemble_cal_n = 0;
    UINT64 rx_holt_cal_n = 0, rx_fast_cal_n = 0, rx_ensemble_cal_n = 0;
    double tx_n3_q10_sum = 0.0, rx_n3_q10_sum = 0.0;
    UINT32 tx_n3_shadow_flows = 0u, rx_n3_shadow_flows = 0u;
    double tx_n2_alpha_sum = 0.0, rx_n2_alpha_sum = 0.0;
    double tx_n2_width_sum = 0.0, rx_n2_width_sum = 0.0;
    UINT32 tx_n2_shadow_flows = 0u, rx_n2_shadow_flows = 0u;

    if (!gb) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&gb->Lock);
    flows = gb->Count;
    for (i = 0; i < gb->ActiveCount; i++) {
        UINT32 flow_idx = gb->ActiveIndices[i];
        WDNP_GB_FLOW *f = &gb->Flows[flow_idx];
        if (!f->InUse) continue;
        if (f->Tech.TxHazard.Mode == 1u &&
            f->Tech.TxHazard.Samples >= WDNP_GB_TECH_HAZARD_MIN_SAMPLES) {
            tx_n3_q10_sum += (double)f->Tech.TxHazard.Q10Us;
            tx_n3_shadow_flows++;
        }
        if (f->Tech.RxHazard.Mode == 1u &&
            f->Tech.RxHazard.Samples >= WDNP_GB_TECH_HAZARD_MIN_SAMPLES) {
            rx_n3_q10_sum += (double)f->Tech.RxHazard.Q10Us;
            rx_n3_shadow_flows++;
        }
        if (f->Tech.TxConformal.Mode == 1u &&
            f->Tech.TxConformal.Samples >= WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES) {
            tx_n2_alpha_sum += f->Tech.TxConformal.Alpha;
            tx_n2_width_sum += (double)f->Tech.TxConformal.WidthUs;
            tx_n2_shadow_flows++;
        }
        if (f->Tech.RxConformal.Mode == 1u &&
            f->Tech.RxConformal.Samples >= WDNP_GB_TECH_CONFORMAL_MIN_SAMPLES) {
            rx_n2_alpha_sum += f->Tech.RxConformal.Alpha;
            rx_n2_width_sum += (double)f->Tech.RxConformal.WidthUs;
            rx_n2_shadow_flows++;
        }
        if (f->TxArmed || f->RxArmed) armed++;
        if (f->TxHoltCalSamples) {
            tx_holt_cal_sum += f->TxHoltCalHitRatePct * (double)f->TxHoltCalSamples;
            tx_holt_cal_n += f->TxHoltCalSamples;
        }
        if (f->TxFastCalSamples) {
            tx_fast_cal_sum += f->TxFastCalHitRatePct * (double)f->TxFastCalSamples;
            tx_fast_cal_n += f->TxFastCalSamples;
        }
        if (f->TxEnsembleCalSamples) {
            tx_ensemble_cal_sum += f->TxEnsembleCalHitRatePct * (double)f->TxEnsembleCalSamples;
            tx_ensemble_cal_n += f->TxEnsembleCalSamples;
        }
        if (f->RxHoltCalSamples) {
            rx_holt_cal_sum += f->RxHoltCalHitRatePct * (double)f->RxHoltCalSamples;
            rx_holt_cal_n += f->RxHoltCalSamples;
        }
        if (f->RxFastCalSamples) {
            rx_fast_cal_sum += f->RxFastCalHitRatePct * (double)f->RxFastCalSamples;
            rx_fast_cal_n += f->RxFastCalSamples;
        }
        if (f->RxEnsembleCalSamples) {
            rx_ensemble_cal_sum += f->RxEnsembleCalHitRatePct * (double)f->RxEnsembleCalSamples;
            rx_ensemble_cal_n += f->RxEnsembleCalSamples;
        }
    }
    if (gb->PreArmJitterUs > 1.0 && gb->PostArmJitterUs > 0.0) {
        red = (gb->PreArmJitterUs - gb->PostArmJitterUs)
              / gb->PreArmJitterUs * 100.0;
        if (red > 100.0) red = 100.0;
        if (red < -100.0) red = -100.0;
    }
    hits   = (UINT64)InterlockedCompareExchange64(&gb->ArmedHits,   0, 0);
    misses = (UINT64)InterlockedCompareExchange64(&gb->ArmedMisses, 0, 0);
    if (hits > (UINT64)~(UINT64)0 - misses) {
        hit_rate = (double)hits /
                   (double)((UINT64)~(UINT64)0) * 100.0;
    } else if (hits + misses > 0) {
        hit_rate = (double)hits / (double)(hits + misses) * 100.0;
    }

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"timer_ms\":%u,"
        "\"flows\":%u,"
        "\"armed\":%u,"
        "\"pkts_tx\":%lld,"
        "\"pkts_rx\":%lld,"
        "\"boosts\":%lld,"
        "\"restores\":%lld,"
        "\"armed_hits\":%lld,"
        "\"armed_misses\":%lld,"
        "\"armed_hit_rate_pct\":%.1f,"
        "\"adaptive_window_us\":%u,"
        "\"direction_control\":{"
        "\"inbound_enabled\":%s,\"outbound_enabled\":%s,"
        "\"influence_in_pct\":%u,\"influence_out_pct\":%u,"
        "\"compensation_weighted_hit_rate_pct\":%u,"
        "\"compensation_avg_pred_err_us\":%u,"
        "\"rx_adaptive_window_us\":%u,\"tx_adaptive_window_us\":%u,"
        "\"rx_hits\":%lld,\"rx_misses\":%lld,"
        "\"tx_hits\":%lld,\"tx_misses\":%lld},"
        "\"predictor_control\":{"
        "\"tx\":{\"alpha_permille\":%u,\"trend_beta_permille\":%u,"
        "\"fast_alpha_floor_permille\":%u,\"min_interval_us\":%u,\"max_interval_us\":%u,"
        "\"change_point_enabled\":%s,\"change_point_min_samples\":%u,"
        "\"jitter_enabled\":%s,\"jitter_k_permille\":%u,\"jitter_floor_us\":%u,\"jitter_ceiling_us\":%u,"
        "\"conf_high_pct\":%u,\"conf_medium_pct\":%u,\"conf_medium_mult_permille\":%u,"
        "\"conf_window_threshold_pct\":%u,\"conf_low_mult\":%u,"
        "\"spin_lead_us\":%u,\"high_rtt_extra_lead_us\":%u,"
        "\"rtt_adaptive_lead_enabled\":%s,\"rtt_scale_permille\":%u,"
        "\"rtt_floor_us\":%u,\"rtt_cap_us\":%u,\"tx_lead_boost_us\":%u,"
        "\"high_rtt_window_extra_permille\":%u,"
        "\"idle_reset_ms\":%u,\"miss_timeout_us\":%u,"
        "\"burst_interval_threshold_us\":%u,\"burst_min_intervals\":%u,"
        "\"min_confidence_pct\":%u},"
        "\"rx\":{\"alpha_permille\":%u,\"trend_beta_permille\":%u,"
        "\"fast_alpha_floor_permille\":%u,\"min_interval_us\":%u,\"max_interval_us\":%u,"
        "\"change_point_enabled\":%s,\"change_point_min_samples\":%u,"
        "\"jitter_enabled\":%s,\"jitter_k_permille\":%u,\"jitter_floor_us\":%u,\"jitter_ceiling_us\":%u,"
        "\"conf_high_pct\":%u,\"conf_medium_pct\":%u,\"conf_medium_mult_permille\":%u,"
        "\"conf_window_threshold_pct\":%u,\"conf_low_mult\":%u,"
        "\"spin_lead_us\":%u,\"high_rtt_extra_lead_us\":%u,"
        "\"rtt_adaptive_lead_enabled\":%s,\"rtt_scale_permille\":%u,"
        "\"rtt_floor_us\":%u,\"rtt_cap_us\":%u,"
        "\"high_rtt_window_extra_permille\":%u,"
        "\"idle_reset_ms\":%u,\"miss_timeout_us\":%u,"
        "\"burst_interval_threshold_us\":%u,\"burst_min_intervals\":%u,"
        "\"min_confidence_pct\":%u}},"
        "\"earliest_arrival_us\":%llu,"
        "\"tx_earliest_deadline_us\":%llu,\"rx_earliest_deadline_us\":%llu,"
        "\"tx_deadline_publish_count\":%lld,\"rx_deadline_publish_count\":%lld,"
        "\"tx_spin_episodes\":%ld,\"rx_spin_episodes\":%ld,"
        "\"tx_spin_useful\":%ld,\"rx_spin_useful\":%ld,"
        "\"tx_empty_polls\":%ld,\"rx_empty_polls\":%ld,"
        "\"tx_spin_max_busy_us\":%ld,\"rx_spin_max_busy_us\":%ld,"
        "\"tx_spin_lead_adjust_us\":%ld,\"rx_spin_lead_adjust_us\":%ld,"
        "\"spin_poll_diagnostics\":{\"enabled\":%s,\"tx_episodes\":%lld,\"rx_episodes\":%lld,"
        "\"tx_buckets\":[%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld],"
        "\"rx_buckets\":[%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld]},"
        "\"exec_state_active\":%s,"
        "\"pre_arm_jitter_us\":%.1f,"
        "\"post_arm_jitter_us\":%.1f,"
        "\"jitter_reduction_pct\":%.1f,"
        "\"prediction_calibration\":{"
        "\"tx\":{\"enabled\":%s,\"min_samples\":%u,\"tolerance_floor_us\":%u,"
        "\"tolerance_permille\":%u,\"ewma_alpha_permille\":%u,"
        "\"holt_hit_rate_pct\":%.1f,\"holt_samples\":%llu,"
        "\"fast_hit_rate_pct\":%.1f,\"fast_samples\":%llu,"
        "\"ensemble_hit_rate_pct\":%.1f,\"ensemble_samples\":%llu},"
        "\"rx\":{\"enabled\":%s,\"min_samples\":%u,\"tolerance_floor_us\":%u,"
        "\"tolerance_permille\":%u,\"ewma_alpha_permille\":%u,"
        "\"holt_hit_rate_pct\":%.1f,\"holt_samples\":%llu,"
        "\"fast_hit_rate_pct\":%.1f,\"fast_samples\":%llu,"
        "\"ensemble_hit_rate_pct\":%.1f,\"ensemble_samples\":%llu}},"
        "\"ab_counters\":{"
        "\"tx\":{\"selector1\":{\"packets_seen\":%lld,\"eligible_at_arrival\":%lld,\"inside_spin_window\":%lld,\"final_forecast_mae_ewma_us\":%.1f,\"l3_fallback_to_incumbent\":%lld},"
        "\"selector3\":{\"packets_seen\":%lld,\"eligible_at_arrival\":%lld,\"inside_spin_window\":%lld,\"final_forecast_mae_ewma_us\":%.1f,\"l3_fallback_to_incumbent\":%lld}},"
        "\"rx\":{\"selector1\":{\"packets_seen\":%lld,\"eligible_at_arrival\":%lld,\"inside_spin_window\":%lld,\"final_forecast_mae_ewma_us\":%.1f,\"l3_fallback_to_incumbent\":%lld},"
        "\"selector3\":{\"packets_seen\":%lld,\"eligible_at_arrival\":%lld,\"inside_spin_window\":%lld,\"final_forecast_mae_ewma_us\":%.1f,\"l3_fallback_to_incumbent\":%lld}}}"
        "}",
        gb->Cfg->GameBubble.Enabled ? "true" : "false",
        (unsigned)gb->CurrentTimerPeriod,
        (unsigned)flows, (unsigned)armed,
        (long long)InterlockedCompareExchange64(&gb->TotalPktsTx, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TotalPktsRx, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TimerBoosts, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TimerRestores, 0, 0),
        (long long)hits,
        (long long)misses,
        hit_rate,
        (unsigned)gb->AdaptiveWindowUs,
        gb->Cfg->GameBubble.EnableInbound ? "true" : "false",
        gb->Cfg->GameBubble.EnableOutbound ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.InboundInfluencePercent,
        (unsigned)gb->Cfg->GameBubble.OutboundInfluencePercent,
        (unsigned)gb->LastAggHitRatePct,
        (unsigned)gb->LastAggAvgPredErrUs,
        (unsigned)gb->RxAdaptiveWindowUs,
        (unsigned)gb->TxAdaptiveWindowUs,
        (long long)InterlockedCompareExchange64(&gb->RxArmedHits, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxArmedMisses, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxArmedHits, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxArmedMisses, 0, 0),
        (unsigned)gb->Cfg->GameBubble.OutboundPredictionAlphaPermille,
        (unsigned)gb->Cfg->GameBubble.OutboundTrendBetaPermille,
        (unsigned)gb->Cfg->GameBubble.OutboundFastEwmaAlphaFloorPermille,
        (unsigned)gb->Cfg->GameBubble.OutboundPredictionMinIntervalUs,
        (unsigned)gb->Cfg->GameBubble.OutboundPredictionMaxIntervalUs,
        gb->Cfg->GameBubble.OutboundEnableChangePointDetection ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.OutboundChangePointMinConsecutiveSamples,
        gb->Cfg->GameBubble.OutboundEnableJitterWindow ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.OutboundJitterWindowKPermille,
        (unsigned)gb->Cfg->GameBubble.OutboundJitterWindowFloorUs,
        (unsigned)gb->Cfg->GameBubble.OutboundJitterWindowCeilingUs,
        (unsigned)gb->Cfg->GameBubble.OutboundConfidenceHighThresholdPct,
        (unsigned)gb->Cfg->GameBubble.OutboundConfidenceMediumThresholdPct,
        (unsigned)gb->Cfg->GameBubble.OutboundMediumConfidenceWindowMultPermille,
        (unsigned)gb->Cfg->GameBubble.OutboundConfidenceWindowThresholdPct,
        (unsigned)gb->Cfg->GameBubble.OutboundLowConfidenceWindowMultiplier,
        (unsigned)gb->Cfg->GameBubble.OutboundSpinLeadUs,
        (unsigned)gb->Cfg->GameBubble.OutboundHighRttExtraLeadUs,
        gb->Cfg->GameBubble.OutboundEnableRttAdaptiveLead ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.OutboundRttLeadScalePermille,
        (unsigned)gb->Cfg->GameBubble.OutboundRttLeadFloorUs,
        (unsigned)gb->Cfg->GameBubble.OutboundRttLeadCapUs,
        (unsigned)gb->Cfg->GameBubble.TxLeadBoostUs,
        (unsigned)gb->Cfg->GameBubble.OutboundHighRttExtraWindowPermille,
        (unsigned)gb->Cfg->GameBubble.OutboundIdleResetMs,
        (unsigned)gb->Cfg->GameBubble.OutboundPreemptMissTimeoutUs,
        (unsigned)gb->Cfg->GameBubble.OutboundBurstIntervalThresholdUs,
        (unsigned)gb->Cfg->GameBubble.OutboundBurstMinConsecutiveIntervals,
        (unsigned)gb->Cfg->GameBubble.OutboundMinConfidencePct,
        (unsigned)gb->Cfg->GameBubble.InboundPredictionAlphaPermille,
        (unsigned)gb->Cfg->GameBubble.InboundTrendBetaPermille,
        (unsigned)gb->Cfg->GameBubble.InboundFastEwmaAlphaFloorPermille,
        (unsigned)gb->Cfg->GameBubble.InboundPredictionMinIntervalUs,
        (unsigned)gb->Cfg->GameBubble.InboundPredictionMaxIntervalUs,
        gb->Cfg->GameBubble.InboundEnableChangePointDetection ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.InboundChangePointMinConsecutiveSamples,
        gb->Cfg->GameBubble.InboundEnableJitterWindow ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.InboundJitterWindowKPermille,
        (unsigned)gb->Cfg->GameBubble.InboundJitterWindowFloorUs,
        (unsigned)gb->Cfg->GameBubble.InboundJitterWindowCeilingUs,
        (unsigned)gb->Cfg->GameBubble.InboundConfidenceHighThresholdPct,
        (unsigned)gb->Cfg->GameBubble.InboundConfidenceMediumThresholdPct,
        (unsigned)gb->Cfg->GameBubble.InboundMediumConfidenceWindowMultPermille,
        (unsigned)gb->Cfg->GameBubble.InboundConfidenceWindowThresholdPct,
        (unsigned)gb->Cfg->GameBubble.InboundLowConfidenceWindowMultiplier,
        (unsigned)gb->Cfg->GameBubble.InboundSpinLeadUs,
        (unsigned)gb->Cfg->GameBubble.InboundHighRttExtraLeadUs,
        gb->Cfg->GameBubble.InboundEnableRttAdaptiveLead ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.InboundRttLeadScalePermille,
        (unsigned)gb->Cfg->GameBubble.InboundRttLeadFloorUs,
        (unsigned)gb->Cfg->GameBubble.InboundRttLeadCapUs,
        (unsigned)gb->Cfg->GameBubble.InboundHighRttExtraWindowPermille,
        (unsigned)gb->Cfg->GameBubble.InboundIdleResetMs,
        (unsigned)gb->Cfg->GameBubble.InboundPreemptMissTimeoutUs,
        (unsigned)gb->Cfg->GameBubble.InboundBurstIntervalThresholdUs,
        (unsigned)gb->Cfg->GameBubble.InboundBurstMinConsecutiveIntervals,
        (unsigned)gb->Cfg->GameBubble.InboundMinConfidencePct,
        (unsigned long long)gb->EarliestNextArrivalUs,
        (unsigned long long)InterlockedCompareExchange64((volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0, 0),
        (unsigned long long)InterlockedCompareExchange64((volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxDeadlinePublishCount, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxDeadlinePublishCount, 0, 0),
        (long)InterlockedCompareExchange(&gb->TxSpinFbEpisodes, 0, 0),
        (long)InterlockedCompareExchange(&gb->RxSpinFbEpisodes, 0, 0),
        (long)InterlockedCompareExchange(&gb->TxSpinFbUseful, 0, 0),
        (long)InterlockedCompareExchange(&gb->RxSpinFbUseful, 0, 0),
        (long)InterlockedCompareExchange(&gb->TxSpinFbEmptyPolls, 0, 0),
        (long)InterlockedCompareExchange(&gb->RxSpinFbEmptyPolls, 0, 0),
        (long)InterlockedCompareExchange(&gb->TxSpinFbMaxBusyUs, 0, 0),
        (long)InterlockedCompareExchange(&gb->RxSpinFbMaxBusyUs, 0, 0),
        (long)InterlockedCompareExchange(&gb->TxSpinFbLeadAdjustUs, 0, 0),
        (long)InterlockedCompareExchange(&gb->RxSpinFbLeadAdjustUs, 0, 0),
        gb->Cfg->GameBubble.EnableSpinPollDiagnostics ? "true" : "false",
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagEpisodes, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagEpisodes, 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[0], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[1], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[2], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[3], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[4], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[5], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[6], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->TxSpinDiagBuckets[7], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[0], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[1], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[2], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[3], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[4], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[5], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[6], 0, 0),
        (long long)InterlockedCompareExchange64(&gb->RxSpinDiagBuckets[7], 0, 0),
        gb->ExecutionStateActive ? "true" : "false",
        gb->PreArmJitterUs, gb->PostArmJitterUs, red,
        gb->Cfg->GameBubble.OutboundEnablePredictionCalibration ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.OutboundCalibrationMinSamples,
        (unsigned)gb->Cfg->GameBubble.OutboundCalibrationToleranceFloorUs,
        (unsigned)gb->Cfg->GameBubble.OutboundCalibrationTolerancePermille,
        (unsigned)gb->Cfg->GameBubble.OutboundCalibrationEwmaAlphaPermille,
        tx_holt_cal_n ? tx_holt_cal_sum / (double)tx_holt_cal_n : 0.0,
        (unsigned long long)tx_holt_cal_n,
        tx_fast_cal_n ? tx_fast_cal_sum / (double)tx_fast_cal_n : 0.0,
        (unsigned long long)tx_fast_cal_n,
        tx_ensemble_cal_n ? tx_ensemble_cal_sum / (double)tx_ensemble_cal_n : 0.0,
        (unsigned long long)tx_ensemble_cal_n,
        gb->Cfg->GameBubble.InboundEnablePredictionCalibration ? "true" : "false",
        (unsigned)gb->Cfg->GameBubble.InboundCalibrationMinSamples,
        (unsigned)gb->Cfg->GameBubble.InboundCalibrationToleranceFloorUs,
        (unsigned)gb->Cfg->GameBubble.InboundCalibrationTolerancePermille,
        (unsigned)gb->Cfg->GameBubble.InboundCalibrationEwmaAlphaPermille,
        rx_holt_cal_n ? rx_holt_cal_sum / (double)rx_holt_cal_n : 0.0,
        (unsigned long long)rx_holt_cal_n,
        rx_fast_cal_n ? rx_fast_cal_sum / (double)rx_fast_cal_n : 0.0,
        (unsigned long long)rx_fast_cal_n,
        rx_ensemble_cal_n ? rx_ensemble_cal_sum / (double)rx_ensemble_cal_n : 0.0,
        (unsigned long long)rx_ensemble_cal_n,
        (long long)InterlockedCompareExchange64(&gb->TxAB[0].PacketsSeen,0,0),
        (long long)InterlockedCompareExchange64(&gb->TxAB[0].EligibleAtArrival,0,0),
        (long long)InterlockedCompareExchange64(&gb->TxAB[0].InsideSpinWindow,0,0),
        gb->TxAB[0].FinalForecastMaeEwmaUs,
        (long long)InterlockedCompareExchange64(&gb->TxAB[0].L3FallbackToIncumbent,0,0),
        (long long)InterlockedCompareExchange64(&gb->TxAB[1].PacketsSeen,0,0),
        (long long)InterlockedCompareExchange64(&gb->TxAB[1].EligibleAtArrival,0,0),
        (long long)InterlockedCompareExchange64(&gb->TxAB[1].InsideSpinWindow,0,0),
        gb->TxAB[1].FinalForecastMaeEwmaUs,
        (long long)InterlockedCompareExchange64(&gb->TxAB[1].L3FallbackToIncumbent,0,0),
        (long long)InterlockedCompareExchange64(&gb->RxAB[0].PacketsSeen,0,0),
        (long long)InterlockedCompareExchange64(&gb->RxAB[0].EligibleAtArrival,0,0),
        (long long)InterlockedCompareExchange64(&gb->RxAB[0].InsideSpinWindow,0,0),
        gb->RxAB[0].FinalForecastMaeEwmaUs,
        (long long)InterlockedCompareExchange64(&gb->RxAB[0].L3FallbackToIncumbent,0,0),
        (long long)InterlockedCompareExchange64(&gb->RxAB[1].PacketsSeen,0,0),
        (long long)InterlockedCompareExchange64(&gb->RxAB[1].EligibleAtArrival,0,0),
        (long long)InterlockedCompareExchange64(&gb->RxAB[1].InsideSpinWindow,0,0),
        gb->RxAB[1].FinalForecastMaeEwmaUs,
        (long long)InterlockedCompareExchange64(&gb->RxAB[1].L3FallbackToIncumbent,0,0));

    if (n > 0 && n < (int)cap && buf[n - 1] == '}') {
        buf[n - 1] = '\0';
        n--;
        n += _snprintf_s(buf + n, cap - (SIZE_T)n, _TRUNCATE,
            ",\"logic2_ab_counters\":{"
            "\"tx\":{\"packets_seen\":%lld,\"eligible_at_arrival\":%lld,\"inside_spin_window\":%lld,\"final_forecast_mae_ewma_us\":%.1f},"
            "\"rx\":{\"packets_seen\":%lld,\"eligible_at_arrival\":%lld,\"inside_spin_window\":%lld,\"final_forecast_mae_ewma_us\":%.1f}}}",
            (long long)InterlockedCompareExchange64(&gb->TxL2AB.PacketsSeen,0,0),
            (long long)InterlockedCompareExchange64(&gb->TxL2AB.EligibleAtArrival,0,0),
            (long long)InterlockedCompareExchange64(&gb->TxL2AB.InsideSpinWindow,0,0),
            gb->TxL2AB.FinalForecastMaeEwmaUs,
            (long long)InterlockedCompareExchange64(&gb->RxL2AB.PacketsSeen,0,0),
            (long long)InterlockedCompareExchange64(&gb->RxL2AB.EligibleAtArrival,0,0),
            (long long)InterlockedCompareExchange64(&gb->RxL2AB.InsideSpinWindow,0,0),
            gb->RxL2AB.FinalForecastMaeEwmaUs);
    }
    if (n > 0 && n < (int)cap && buf[n - 1] == '}') {
        buf[n - 1] = '\0';
        n--;
        n += _snprintf_s(buf + n, cap - (SIZE_T)n, _TRUNCATE,
            ",\"n3_hazard_shadow\":{\"tx_mode\":%u,\"rx_mode\":%u,"
            "\"tx_trained_flows\":%u,\"rx_trained_flows\":%u,"
            "\"tx_q10_avg_us\":%.1f,\"rx_q10_avg_us\":%.1f,"
            "\"tx_active_spin_end_us\":%llu,\"rx_active_spin_end_us\":%llu}}",
            (unsigned)gb->Cfg->GameBubble.TechHazardOutboundMode,
            (unsigned)gb->Cfg->GameBubble.TechHazardInboundMode,
            (unsigned)tx_n3_shadow_flows, (unsigned)rx_n3_shadow_flows,
            tx_n3_shadow_flows ? tx_n3_q10_sum / tx_n3_shadow_flows : 0.0,
            rx_n3_shadow_flows ? rx_n3_q10_sum / rx_n3_shadow_flows : 0.0,
            (unsigned long long)InterlockedCompareExchange64(&gb->TxSpinEndUs, 0, 0),
            (unsigned long long)InterlockedCompareExchange64(&gb->RxSpinEndUs, 0, 0));
    }
    if (n > 0 && n < (int)cap && buf[n - 1] == '}') {
        buf[n - 1] = '\0';
        n--;
        n += _snprintf_s(buf + n, cap - (SIZE_T)n, _TRUNCATE,
            ",\"n2_conformal_shadow\":{\"tx_mode\":%u,\"rx_mode\":%u,"
            "\"tx_trained_flows\":%u,\"rx_trained_flows\":%u,"
            "\"tx_alpha_avg\":%.3f,\"rx_alpha_avg\":%.3f,"
            "\"tx_width_avg_us\":%.1f,\"rx_width_avg_us\":%.1f}}",
            (unsigned)gb->Cfg->GameBubble.TechConformalOutboundMode,
            (unsigned)gb->Cfg->GameBubble.TechConformalInboundMode,
            (unsigned)tx_n2_shadow_flows, (unsigned)rx_n2_shadow_flows,
            tx_n2_shadow_flows ? tx_n2_alpha_sum / tx_n2_shadow_flows : 0.0,
            rx_n2_shadow_flows ? rx_n2_alpha_sum / rx_n2_shadow_flows : 0.0,
            tx_n2_shadow_flows ? tx_n2_width_sum / tx_n2_shadow_flows : 0.0,
            rx_n2_shadow_flows ? rx_n2_width_sum / rx_n2_shadow_flows : 0.0);
    }
    if (n > 0 && n < (int)cap && buf[n - 1] == '}') {
        BOOL trace_enabled = FALSE;
        UINT64 trace_written = 0, trace_dropped = 0, trace_bytes = 0;
        UINT64 baseline_written = 0, baseline_dropped = 0, baseline_bytes = 0;
        /* The periodic worker swaps and closes trace objects. Snapshot
         * trace counters while holding the same lock used for that swap. */
        EnterCriticalSection(&gb->Lock);
        WdnpGbTraceGetStats(gb->TrafficTrace, &trace_enabled,
                            &trace_written, &trace_dropped, &trace_bytes);
        WdnpGbTraceGetBaselineStats(gb->TrafficTrace,
            &baseline_written, &baseline_dropped, &baseline_bytes);
        LeaveCriticalSection(&gb->Lock);
        buf[n - 1] = '\0';
        n--;
        n += _snprintf_s(buf + n, cap - (SIZE_T)n, _TRUNCATE,
            ",\"traffic_trace\":{\"enabled\":%s,\"records_written\":%llu,"
            "\"records_dropped\":%llu,\"file_bytes\":%llu,"
            "\"baseline_records_written\":%llu,\"baseline_records_dropped\":%llu,"
            "\"baseline_file_bytes\":%llu}}",
            trace_enabled ? "true" : "false",
            (unsigned long long)trace_written,
            (unsigned long long)trace_dropped,
            (unsigned long long)trace_bytes,
            (unsigned long long)baseline_written,
            (unsigned long long)baseline_dropped,
            (unsigned long long)baseline_bytes);
    }
    if (n > 0 && n < (int)cap && buf[n - 1] == '}') {
        char *memory_json = WdnpGbMemoryStatsJson(gb->PatternMemory);
        buf[n - 1] = '\0';
        n--;
        n += _snprintf_s(buf + n, cap - (SIZE_T)n, _TRUNCATE,
            ",\\\"pattern_memory\\\":%s}",
            memory_json ? memory_json : "{\\\"database_loaded\\\":false}");
        if (memory_json) HeapFree(GetProcessHeap(), 0, memory_json);
    }
    LeaveCriticalSection(&gb->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}

/* ============================================================ */
/* Spin-Poll API (no duplicate definition here — see np.c)      */
/* ============================================================ */

/* Legacy timer-state query: TRUE means the high-resolution timer request is
 * currently held. It does not mean that a flow is armed; use HasArmedFlows. */
BOOL WdnpGameBubbleIsArmed(WDNP_GAMEBUBBLE *gb)
{
    if (!gb) return FALSE;
    return gb->CurrentTimerPeriod > 0;
}

/* ActiveIndices is maintained under gb->Lock by npgb_find: a new slot is
 * appended once, and eviction reuses the same slot without changing the list.
 * Scan only live slots rather than all 512 buckets. */
BOOL WdnpGameBubbleHasArmedFlows(WDNP_GAMEBUBBLE *gb)
{
    UINT32 i, active_count;
    BOOL armed = FALSE;

    if (!gb) return FALSE;
    EnterCriticalSection(&gb->Lock);
    active_count = gb->ActiveCount;
    if (active_count > WDNP_GB_BUCKETS) active_count = WDNP_GB_BUCKETS;
    for (i = 0; i < active_count; i++) {
        UINT32 flow_idx = gb->ActiveIndices[i];
        const WDNP_GB_FLOW *flow;
        if (flow_idx >= WDNP_GB_BUCKETS) continue;
        flow = &gb->Flows[flow_idx];
        if (flow->InUse && (flow->TxArmed || flow->RxArmed)) {
            armed = TRUE;
            break;
        }
    }
    LeaveCriticalSection(&gb->Lock);
    return armed;
}

UINT64 WdnpGameBubbleGetNextArrivalDeadline(WDNP_GAMEBUBBLE *gb)
{
    if (!gb) return 0;
    return (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&gb->EarliestNextArrivalUs, 0, 0);
}

BOOL WdnpGameBubbleIsCompensating(WDNP_GAMEBUBBLE *gb)
{
    if (!gb) return FALSE;
    return gb->CompensationActive;
}

/* Compatibility helper for callers that have no GameBubble/config context. */
UINT32 WdnpGameBubbleGetConfidenceTier(UINT32 conf_pct)
{
    if (conf_pct == 0) return 0;
    if (conf_pct >= 85) return 2;  /* historical HIGH default */
    if (conf_pct >= 65) return 1;  /* historical MED default */
    return 0;
}

UINT32 WdnpGameBubbleGetConfidenceTierForDirection(
    WDNP_GAMEBUBBLE *gb, UINT32 conf_pct, BOOL outbound)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT32 high_boundary, medium_boundary;

    if (conf_pct == 0 || !gb || !gb->Cfg) return 0;
    gc = &gb->Cfg->GameBubble;
    high_boundary = outbound ? gc->OutboundConfidenceHighThresholdPct :
                               gc->InboundConfidenceHighThresholdPct;
    medium_boundary = outbound ? gc->OutboundConfidenceMediumThresholdPct :
                                  gc->InboundConfidenceMediumThresholdPct;
    if (conf_pct >= high_boundary) return 2;
    if (conf_pct >= medium_boundary) return 1;
    return 0;
}

UINT64 WdnpGameBubbleGetTxEarliestDeadline(WDNP_GAMEBUBBLE *gb)
{
    if (!gb) return 0;
    return (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0, 0);
}

BOOL WdnpGameBubbleHasPendingDeadline(WDNP_GAMEBUBBLE *gb, UINT64 now_us,
                                        BOOL include_outbound)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT64 deadline, lead, rx_miss, tx_miss;

    if (!gb || !gb->Cfg) return FALSE;
    gc = &gb->Cfg->GameBubble;
    if (!gc->EnablePredictiveTimer || !gc->EnableSpinPollApi) return FALSE;

    rx_miss = (UINT64)gc->InboundPreemptMissTimeoutUs;
    tx_miss = (UINT64)gc->OutboundPreemptMissTimeoutUs;

    /* RX is considered only when inbound scheduling is enabled. */
    deadline = (UINT64)InterlockedCompareExchange64(
        (volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0, 0);
    if (gc->EnableInbound && gc->EnableInboundSpinPoll && deadline != 0) {
        lead = (UINT64)WdnpGameBubbleGetSpinLeadUs(gb);
        if (!(now_us < deadline && deadline - now_us > lead) &&
            !(now_us > deadline && now_us - deadline > rx_miss))
            return TRUE;
    }

    /* TX is opt-in for this query and still respects the runtime feature gate. */
    if (include_outbound && gc->EnableOutbound && gc->EnableOutboundSpinPoll) {
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0, 0);
        if (deadline != 0) {
            lead = (UINT64)WdnpGameBubbleGetEffectiveLeadUs(gb, TRUE);
            if (!(now_us < deadline && deadline - now_us > lead) &&
                !(now_us > deadline && now_us - deadline > tx_miss))
                return TRUE;
        }
    }

    return FALSE;
}

/* Keep the lock around this lookup: OnPacket may create or evict an LRU
 * slot concurrently, rewriting both InUse and Key. A lock-free read here
 * could match a torn/reused tuple and misclassify Relay spin-poll usefulness. */
BOOL WdnpGameBubbleContainsFlow(WDNP_GAMEBUBBLE *gb,
                                const WDNP_FLOW_KEY *key)
{
    BOOL found;
    if (!gb || !key || !gb->Cfg || !gb->Cfg->GameBubble.Enabled)
        return FALSE;
    EnterCriticalSection(&gb->Lock);
    found = (npgb_find(gb, key, FALSE) != NULL);
    LeaveCriticalSection(&gb->Lock);
    return found;
}

BOOL WdnpGameBubbleGetSpinPollDecisionEx(WDNP_GAMEBUBBLE *gb,
                                                 UINT64 now_us,
                                                 BOOL outbound,
                                                 UINT32 *wait_ms,
                                                 BOOL *deadline_missed)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT64 deadline, lead, miss, delta, wait_value;
    UINT64 spin_end;
    UINT32 max_wait_ms;

    /* Fail closed to a blocking wait when GameBubble state is unavailable. */
    if (wait_ms) *wait_ms = 100;
    if (deadline_missed) *deadline_missed = FALSE;
    if (!gb || !gb->Cfg) return FALSE;

    gc = &gb->Cfg->GameBubble;

    /* Only FULL preserves the current spin path. OFF and the not-yet-safe
     * CONSERVATIVE mode fail closed to event-driven waiting. Invalid values
     * are also treated as OFF until config sanitization is implemented. */
    if (gc->SpinMode != WDNP_GB_SPIN_FULL) return FALSE;

    max_wait_ms = gc->SpinPollMaxWaitMs;
    if (max_wait_ms == 0) max_wait_ms = 100;
    if (wait_ms) *wait_ms = max_wait_ms;
    if (!gc->EnablePredictiveTimer || !gc->EnableSpinPollApi) {
        if (wait_ms) *wait_ms = max_wait_ms;
        return FALSE;
    }

    if (outbound) {
        if (!gc->EnableOutbound || !gc->EnableOutboundSpinPoll) {
            if (wait_ms) *wait_ms = max_wait_ms;
            return FALSE;
        }
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&gb->TxEarliestNextArrivalUs, 0, 0);
        spin_end = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&gb->TxSpinEndUs, 0, 0);
        lead = (UINT64)WdnpGameBubbleGetEffectiveLeadUs(gb, TRUE);
        miss = (UINT64)gc->OutboundPreemptMissTimeoutUs;
    } else {
        if (!gc->EnableInbound || !gc->EnableInboundSpinPoll) {
            if (wait_ms) *wait_ms = max_wait_ms;
            return FALSE;
        }
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&gb->RxEarliestNextArrivalUs, 0, 0);
        spin_end = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&gb->RxSpinEndUs, 0, 0);
        lead = (UINT64)WdnpGameBubbleGetEffectiveLeadUs(gb, FALSE);
        miss = (UINT64)gc->InboundPreemptMissTimeoutUs;
    }

    if (deadline == 0) {
        if (wait_ms) *wait_ms = max_wait_ms;
        return FALSE;
    }

    if (deadline <= now_us) {
        if ((outbound ? gc->TechHazardOutboundMode :
                        gc->TechHazardInboundMode) == 2u) {
            if (spin_end != 0u && spin_end < deadline) spin_end = deadline;
            if (spin_end != 0u && now_us > spin_end) {
                if (wait_ms) *wait_ms = max_wait_ms;
                return FALSE;
            }
        }
        if (now_us - deadline <= miss) {
            if (wait_ms) *wait_ms = 0;
            return TRUE;
        }
        if (wait_ms) *wait_ms = max_wait_ms;
        if (deadline_missed) *deadline_missed = TRUE;
        return FALSE;
    }

    delta = deadline - now_us;
    if (delta <= lead) {
        if (wait_ms) *wait_ms = 0;
        return TRUE;
    }

    wait_value = (delta - lead) / 1000ULL;
    if (wait_value > max_wait_ms) wait_value = max_wait_ms;
    if (wait_ms) *wait_ms = (UINT32)wait_value;
    return FALSE;
}

/* Compatibility API: callers that only need the boolean decision keep the
 * historical interface; Relay/MT use Ex to retain the exact miss reason from
 * the same deadline snapshot. */
BOOL WdnpGameBubbleGetSpinPollDecision(WDNP_GAMEBUBBLE *gb,
                                       UINT64 now_us,
                                       BOOL outbound,
                                       UINT32 *wait_ms)
{
    return WdnpGameBubbleGetSpinPollDecisionEx(gb, now_us, outbound,
                                               wait_ms, NULL);
}

BOOL WdnpGameBubbleShouldSpinPoll(WDNP_GAMEBUBBLE *gb, UINT64 now_us)
{
    return WdnpGameBubbleShouldSpinPollDirection(gb, now_us, FALSE) ||
           WdnpGameBubbleShouldSpinPollDirection(gb, now_us, TRUE);
}

BOOL WdnpGameBubbleShouldSpinPollDirection(WDNP_GAMEBUBBLE *gb,
                                               UINT64 now_us,
                                               BOOL outbound)
{
    return WdnpGameBubbleGetSpinPollDecision(gb, now_us, outbound, NULL);
}

/* ★ ADDITIVE (round 4) — RTT-scaled extra lead for high-ping (100ms+) PVP.
 *
 * Returns the extra spin lead (microseconds) to add on top of the base lead
 * when high-RTT compensation is active. The existing comp path adds a flat
 * HighRttExtraLeadUs (default 1500us = 1.5ms) which is negligible at 100ms+
 * ping. This helper instead scales the extra lead from a live RTT signal:
 *
 *   extra = rtt_us * RttLeadScalePermille / 1000,   clamped to [floor, cap]
 *
 * RTT source (first valid wins):
 *   1. PingEstimateMs  — manual override (user knows their ping is ~100ms)
 *   2. gb->RttBaselineEwmaUs — sparse samples from the core per-flow RTT
 *      tracker, when enabled. Cross-direction arrival gaps are not accepted.
 *
 * Returns 0 when EnableRttAdaptiveLead is off or no RTT signal is available,
 * so callers fall through to the existing static HighRttExtraLeadUs path. */
static UINT64 npgb_rtt_scaled_extra_lead_us(const WDNP_GAMEBUBBLE *gb,
                                              BOOL outbound)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    UINT64 rtt_us, extra;
    BOOL enabled;
    UINT32 scale, floor_us, cap_us;

    if (!gb || !gb->Cfg) return 0;
    gc = &gb->Cfg->GameBubble;
    enabled = outbound ? gc->OutboundEnableRttAdaptiveLead :
                         gc->InboundEnableRttAdaptiveLead;
    scale = outbound ? gc->OutboundRttLeadScalePermille : gc->InboundRttLeadScalePermille;
    floor_us = outbound ? gc->OutboundRttLeadFloorUs : gc->InboundRttLeadFloorUs;
    cap_us = outbound ? gc->OutboundRttLeadCapUs : gc->InboundRttLeadCapUs;
    if (!enabled) return 0;

    if (gc->PingEstimateMs > 0) {
        rtt_us = (UINT64)gc->PingEstimateMs * 1000ULL;
    } else if (gb->RttBaselineSamples >= 2 &&
               npgb_double_valid(gb->RttBaselineEwmaUs) &&
               gb->RttBaselineEwmaUs > 0.0) {
        rtt_us = (UINT64)gb->RttBaselineEwmaUs;
    } else {
        return 0;
    }

    extra = rtt_us * (UINT64)scale / 1000ULL;
    if (extra < (UINT64)floor_us) extra = (UINT64)floor_us;
    if (extra > (UINT64)cap_us)   extra = (UINT64)cap_us;
    return extra;
}


/* Outcome-driven spin-poll feedback. One call represents one completed episode;
 * counters are updated per episode, not per individual poll. RX and TX are independent. */
static LONG npgb_spin_feedback_atomic_increment(volatile LONG *target)
{
    LONG current, next;
    for (;;) {
        current = InterlockedCompareExchange(target, 0, 0);
        if (current == 0x7FFFFFFF) return current;
        next = current + 1;
        if (InterlockedCompareExchange(target, next, current) == current)
            return next;
    }
}

static VOID npgb_spin_feedback_atomic_add(volatile LONG *target, UINT32 value)
{
    LONG current, next;
    if (!target) return;
    if (value > 100000u) value = 100000u;
    for (;;) {
        current = InterlockedCompareExchange(target, 0, 0);
        if (current > 0x7FFFFFFF - (LONG)value)
            next = 0x7FFFFFFF;
        else
            next = current + (LONG)value;
        if (InterlockedCompareExchange(target, next, current) == current)
            return;
    }
}

static VOID npgb_spin_feedback_atomic_max(volatile LONG *target, UINT32 value)
{
    LONG current;
    if (!target) return;
    if (value > 0x7FFFFFFFu) value = 0x7FFFFFFFu;
    for (;;) {
        current = InterlockedCompareExchange(target, 0, 0);
        if (current >= (LONG)value) return;
        if (InterlockedCompareExchange(target, (LONG)value, current) == current)
            return;
    }
}

static UINT32 npgb_spin_feedback_apply_lead(WDNP_GAMEBUBBLE *gb,
                                             UINT32 lead_us,
                                             BOOL outbound)
{
    LONG adjustment;
    LONG64 adjusted;
    UINT32 max_lead_us;
    if (!gb || !gb->Cfg || !gb->Cfg->GameBubble.EnableSpinPollFeedback)
        return lead_us;
    max_lead_us = npgb_get_lead_hard_ceiling_us(&gb->Cfg->GameBubble, outbound);
    adjustment = outbound ?
        InterlockedCompareExchange(&gb->TxSpinFbLeadAdjustUs, 0, 0) :
        InterlockedCompareExchange(&gb->RxSpinFbLeadAdjustUs, 0, 0);
    adjusted = (LONG64)lead_us + (LONG64)adjustment;
    if (adjusted < 100) adjusted = 100;
    if (adjusted > (LONG64)max_lead_us)
        adjusted = (LONG64)max_lead_us;
    return (UINT32)adjusted;
}

VOID WdnpGameBubbleReportSpinPollEpisodeEx(WDNP_GAMEBUBBLE *gb,
                                            BOOL outbound,
                                            BOOL useful,
                                            BOOL missed,
                                            UINT32 empty_polls,
                                            UINT32 busy_us)
{
    const WDNP_CFG_GAME_BUBBLE *gc;
    volatile LONG *episodes, *useful_count, *empty_total, *max_busy;
    volatile LONG *increase_streak, *decrease_streak, *adjustment;
    volatile LONG64 *last_adjust_ms;
    LONG total_episodes, streak, next_adjustment;
    BOOL increase_lead, decrease_lead;
    UINT32 min_episodes, empty_threshold, max_busy_us, step_us;
    UINT64 now_ms, last_ms;

    if (!gb || !gb->Cfg) return;
    gc = &gb->Cfg->GameBubble;
    if ((outbound && (!gc->EnableOutbound || !gc->EnableOutboundSpinPoll)) ||
        (!outbound && (!gc->EnableInbound || !gc->EnableInboundSpinPoll)))
        return;

    if (outbound) {
        episodes = &gb->TxSpinFbEpisodes;
        useful_count = &gb->TxSpinFbUseful;
        empty_total = &gb->TxSpinFbEmptyPolls;
        max_busy = &gb->TxSpinFbMaxBusyUs;
        increase_streak = &gb->TxSpinFbGoodStreak;
        decrease_streak = &gb->TxSpinFbBadStreak;
        adjustment = &gb->TxSpinFbLeadAdjustUs;
        last_adjust_ms = &gb->TxSpinFbLastAdjustMs;
    } else {
        episodes = &gb->RxSpinFbEpisodes;
        useful_count = &gb->RxSpinFbUseful;
        empty_total = &gb->RxSpinFbEmptyPolls;
        max_busy = &gb->RxSpinFbMaxBusyUs;
        increase_streak = &gb->RxSpinFbGoodStreak;
        decrease_streak = &gb->RxSpinFbBadStreak;
        adjustment = &gb->RxSpinFbLeadAdjustUs;
        last_adjust_ms = &gb->RxSpinFbLastAdjustMs;
    }

    min_episodes = gc->SpinPollFeedbackMinEpisodes;
    empty_threshold = gc->SpinPollFeedbackEmptyPollThreshold;
    max_busy_us = gc->SpinPollFeedbackMaxBusyUs;
    step_us = gc->SpinPollFeedbackAdjustStepUs;

    npgb_spin_diag_record(gb, outbound, busy_us);
    total_episodes = npgb_spin_feedback_atomic_increment(episodes);
    if (gc->EnableAdaptiveSpinPollDuration &&
        (UINT32)total_episodes >= gc->SpinPollDurationMinEpisodes) {
        volatile LONG *duration = outbound ?
            &gb->TxAdaptiveSpinDurationUs : &gb->RxAdaptiveSpinDurationUs;
        LONG current = InterlockedCompareExchange(duration, 0, 0);
        LONG next = current;
        BOOL shrink = (!useful && empty_polls != 0) ||
                      (busy_us >= (UINT32)(current > 0 ? current : 1));
        if (useful && !shrink) next += (LONG)gc->SpinPollDurationAdjustStepUs;
        else if (shrink) next -= (LONG)gc->SpinPollDurationAdjustStepUs;
        if (next < (LONG)gc->SpinPollDurationMinUs)
            next = (LONG)gc->SpinPollDurationMinUs;
        if (next > (LONG)gc->SpinPollDurationMaxUs)
            next = (LONG)gc->SpinPollDurationMaxUs;
        InterlockedExchange(duration, next);
    }
    if (useful) npgb_spin_feedback_atomic_increment(useful_count);
    npgb_spin_feedback_atomic_add(empty_total, empty_polls);
    npgb_spin_feedback_atomic_max(max_busy, busy_us);

    /* Always retain episode telemetry. Only the adaptive lead controller is
     * gated by EnableSpinPollFeedback. */
    if (!gc->EnableSpinPollFeedback) return;
    if ((UINT32)total_episodes < min_episodes) return;

    /* Only a confirmed expired deadline is a miss. An unrelated packet or
     * an I/O error is neutral; useful delivery with excessive polling reduces
     * lead because the controller spun too early/too long. */
    increase_lead = missed && !useful &&
                    empty_polls <= empty_threshold && busy_us <= max_busy_us;
    decrease_lead = useful &&
                    (empty_polls > empty_threshold || busy_us > max_busy_us);
    if (!increase_lead && !decrease_lead) {
        InterlockedExchange(increase_streak, 0);
        InterlockedExchange(decrease_streak, 0);
        return;
    }
    if (increase_lead) {
        InterlockedExchange(decrease_streak, 0);
        streak = npgb_spin_feedback_atomic_increment(increase_streak);
    } else {
        InterlockedExchange(increase_streak, 0);
        streak = npgb_spin_feedback_atomic_increment(decrease_streak);
    }

    if (streak < 2) return;
    now_ms = WdnpNowMs();
    last_ms = (UINT64)InterlockedCompareExchange64(last_adjust_ms, 0, 0);
    if (last_ms != 0 && (now_ms < last_ms || now_ms - last_ms < 1000ULL))
        return;

    next_adjustment = InterlockedCompareExchange(adjustment, 0, 0);
    if (increase_lead) next_adjustment += (LONG)step_us;
    else               next_adjustment -= (LONG)step_us;
    if (next_adjustment > 2000) next_adjustment = 2000;
    if (next_adjustment < gc->SpinFbLeadFloorUs)
        next_adjustment = gc->SpinFbLeadFloorUs;
    InterlockedExchange(adjustment, next_adjustment);
    InterlockedExchange64(last_adjust_ms, (LONG64)now_ms);
    InterlockedExchange(increase_streak, 0);
    InterlockedExchange(decrease_streak, 0);
}

/* Compatibility wrapper: without an explicit miss signal, never infer one
 * from useful=FALSE because that also represents unrelated packet arrivals. */
VOID WdnpGameBubbleReportSpinPollEpisode(WDNP_GAMEBUBBLE *gb,
                                          BOOL outbound,
                                          BOOL useful,
                                          UINT32 empty_polls,
                                          UINT32 busy_us)
{
    WdnpGameBubbleReportSpinPollEpisodeEx(gb, outbound, useful, FALSE,
                                          empty_polls, busy_us);
}

UINT32 WdnpGameBubbleGetEffectiveLeadUs(WDNP_GAMEBUBBLE *gb, BOOL for_outbound)
{
    LONG64 rx_raw;
    double err_for_lead;
    double adaptive_lead_us;
    UINT32 base_lead, lead_max_us;
    const WDNP_CFG_GAME_BUBBLE *gc;

    if (!gb || !gb->Cfg) return 0;
    gc = &gb->Cfg->GameBubble;
    lead_max_us = npgb_get_lead_hard_ceiling_us(gc, for_outbound);

    if (for_outbound) {
        base_lead = gc->OutboundSpinLeadUs;
        if (gc->TxLeadBoostUs > 0) {
            UINT64 b = (UINT64)base_lead + (UINT64)gc->TxLeadBoostUs;
            if (b > (UINT64)lead_max_us) b = (UINT64)lead_max_us;
            base_lead = (UINT32)b;
        }
        if (gc->EnableOutboundTailErrorLead) {
            UINT64 tail = (UINT64)InterlockedCompareExchange64(&gb->TxTailErrorP90Us, 0, 0);
            UINT64 extra = tail * (UINT64)gc->TailErrorLeadScalePermille / 1000ULL;
            if (extra > gc->TailErrorLeadCapUs) extra = gc->TailErrorLeadCapUs;
            if (extra + base_lead > lead_max_us)
                extra = lead_max_us > base_lead ? lead_max_us - base_lead : 0;
            base_lead += (UINT32)extra;
        }
        if (gb->CompensationActive && gc->EnableHighRttCompensation && gc->OutboundEnableRttAdaptiveLead) {
            UINT64 extra = npgb_rtt_scaled_extra_lead_us(gb, TRUE);
            if (extra > 0) {
                UINT64 sum = (UINT64)base_lead + extra;
                if (sum > (UINT64)lead_max_us) sum = (UINT64)lead_max_us;
                base_lead = (UINT32)sum;
                if (gc->EnableConfidenceLead)
                    base_lead = npgb_apply_confidence_lead_scale(gb, base_lead, TRUE);
                return npgb_spin_feedback_apply_lead(gb, base_lead, TRUE);
            }
        }
        if (gb->CompensationActive) {
            UINT64 sum = (UINT64)base_lead + (UINT64)gc->OutboundHighRttExtraLeadUs;
            if (sum > (UINT64)lead_max_us) sum = lead_max_us;
            base_lead = (UINT32)sum;
        }
        if (gc->EnableConfidenceLead)
            base_lead = npgb_apply_confidence_lead_scale(gb, base_lead, TRUE);
        return npgb_spin_feedback_apply_lead(gb, base_lead, TRUE);
    }

    rx_raw = InterlockedCompareExchange64(&gb->RxLeadErrorUs, 0, 0);
    if (gb->RxLeadErrorEwmaSamples >= 4 &&
        npgb_double_valid(gb->RxLeadErrorEwmaUs) &&
        gb->RxLeadErrorEwmaUs > 0.0)
        err_for_lead = gb->RxLeadErrorEwmaUs;
    else if (rx_raw > 0)
        err_for_lead = (double)rx_raw;
    else
        err_for_lead = 0.0;

    if (gc->EnableInboundTailErrorLead) {
        UINT64 tail = (UINT64)InterlockedCompareExchange64(&gb->RxTailErrorP90Us, 0, 0);
        UINT64 extra = tail * (UINT64)gc->TailErrorLeadScalePermille / 1000ULL;
        if (extra > gc->TailErrorLeadCapUs) extra = gc->TailErrorLeadCapUs;
        if (extra + gc->InboundSpinLeadUs > lead_max_us)
            extra = lead_max_us > gc->InboundSpinLeadUs ? lead_max_us - gc->InboundSpinLeadUs : 0;
        base_lead = gc->InboundSpinLeadUs + (UINT32)extra;
    } else if (err_for_lead > NPGB_SPIN_LEAD_JITTER_THRESHOLD_US) {
        adaptive_lead_us = err_for_lead * 0.5;
        if (adaptive_lead_us < NPGB_SPIN_LEAD_MIN_US)
            adaptive_lead_us = NPGB_SPIN_LEAD_MIN_US;
        if (adaptive_lead_us > (double)lead_max_us)
            adaptive_lead_us = (double)lead_max_us;
        base_lead = (UINT32)adaptive_lead_us;
    } else {
        base_lead = gc->InboundSpinLeadUs;
    }

    if (gb->CompensationActive && gc->EnableHighRttCompensation && gc->InboundEnableRttAdaptiveLead) {
        UINT64 extra = npgb_rtt_scaled_extra_lead_us(gb, FALSE);
        if (extra > 0) {
            UINT64 sum = (UINT64)base_lead + extra;
            if (sum > (UINT64)lead_max_us) sum = (UINT64)lead_max_us;
            base_lead = (UINT32)sum;
            if (gc->EnableConfidenceLead)
                base_lead = npgb_apply_confidence_lead_scale(gb, base_lead, FALSE);
            return npgb_spin_feedback_apply_lead(gb, base_lead, FALSE);
        }
    }
    if (gb->CompensationActive) {
        UINT64 sum = (UINT64)base_lead + (UINT64)gc->InboundHighRttExtraLeadUs;
        if (sum > (UINT64)lead_max_us) sum = (UINT64)lead_max_us;
        base_lead = (UINT32)sum;
    }
    if (gc->EnableConfidenceLead)
        base_lead = npgb_apply_confidence_lead_scale(gb, base_lead, FALSE);
    return npgb_spin_feedback_apply_lead(gb, base_lead, FALSE);
}
UINT32 WdnpGameBubbleGetSpinLeadUs(WDNP_GAMEBUBBLE *gb)
{
    /* Keep the legacy inbound accessor, but use the single canonical lead
     * calculation so confidence scaling and feedback apply to RX as well. */
    return WdnpGameBubbleGetEffectiveLeadUs(gb, FALSE);
}

#include "windivert_np_gamebubble_logic2.inc"
