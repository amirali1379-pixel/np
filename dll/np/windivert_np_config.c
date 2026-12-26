/*
 * windivert_np_config.c
 *
 * NetPriority (NP) — Config loader for np_config.ini
 *
 * Sections supported:
 *   [NP], [ConnectionCore], [AckManager], [Retransmission],
 *   [WindowBuffer], [Congestion], [KeepaliveQos], [PacketUtils],
 *   [CoreOnly], [Advanced],
 *   [Adaptive], [RttTracker], [ProcessClassifier], [Deduplication],
 *   [AdaptiveFec], [BbrPacer], [EcnEngine], [PerFlowQueue],
 *   [StatsEngine], [Multipath], [LatencyBudget], [WindowsTweaks],
 *   [Safety], [GameBubble]
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "windivert_np_config.h"
#include "windivert_np_config_validation.h"
#include "windivert_np_cake.h"       /* ★ برای WDNP_CAKE_DEFAULT_* constants */
#include "windivert_config.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static VOID npcfg_zero(VOID *p, SIZE_T n)
{
    UINT8 *b = (UINT8 *)p;
    while (n--) *b++ = 0;
}

static VOID npcfg_strcpy(char *d, SIZE_T dn, const char *s)
{
    SIZE_T i = 0;
    if (!d || !dn) return;
    if (!s) { d[0] = '\0'; return; }
    for (; i + 1 < dn && s[i]; i++) d[i] = s[i];
    d[i] = '\0';
}

static UINT32 npcfg_u32(const char *file, const char *sec,
                        const char *key, UINT32 def)
{
    return (UINT32)GetPrivateProfileIntA(sec, key, (INT)def, file);
}

static LONG npcfg_i32(const char *file, const char *sec,
                      const char *key, LONG def)
{
    return (LONG)GetPrivateProfileIntA(sec, key, (INT)def, file);
}

static UINT16 npcfg_u16(const char *file, const char *sec,
                        const char *key, UINT16 def)
{
    return (UINT16)GetPrivateProfileIntA(sec, key, (INT)def, file);
}

static UINT8 npcfg_u8(const char *file, const char *sec,
                      const char *key, UINT8 def)
{
    return (UINT8)GetPrivateProfileIntA(sec, key, (INT)def, file);
}

static BOOL npcfg_bool(const char *file, const char *sec,
                       const char *key, BOOL def)
{
    return GetPrivateProfileIntA(sec, key, def ? 1 : 0, file) ? TRUE : FALSE;
}

/* Distinguish an omitted legacy key from an explicitly configured FALSE. */
static BOOL npcfg_key_present(const char *file, const char *sec, const char *key)
{
    char value[8];
    DWORD length = GetPrivateProfileStringA(sec, key, "\x01",
        value, (DWORD)sizeof(value), file);
    return !(length == 1 && value[0] == '\x01');
}

static VOID npcfg_str(const char *file, const char *sec,
                      const char *key, const char *def,
                      char *out, UINT out_len)
{
    out[0] = '\0';
    GetPrivateProfileStringA(sec, key, def ? def : "",
                             out, (DWORD)out_len, file);
    out[out_len - 1] = '\0';
}

/* ★ NEW — double */
static double npcfg_f64(const char *file, const char *sec,
                        const char *key, double def)
{
    char buf[64];
    char *end = NULL;
    double v;

    buf[0] = '\0';
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf), file);
    if (buf[0] == '\0') return def;

    v = strtod(buf, &end);
    if (end == buf) return def;
    return v;
}

/* ★ NEW — uint64 */
static UINT64 npcfg_u64(const char *file, const char *sec,
                        const char *key, UINT64 def)
{
    char buf[64];
    char *end = NULL;
    UINT64 v;

    buf[0] = '\0';
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf), file);
    if (buf[0] == '\0') return def;

    v = _strtoui64(buf, &end, 10);
    if (end == buf) return def;
    return v;
}

/* ---- Macros for compact loading ---- */

#define CFG_BOOL(dst, sec, key, def) \
    (dst) = npcfg_bool(path, sec, key, (def) ? 1 : 0)

#define CFG_U8(dst, sec, key, def) \
    (dst) = npcfg_u8(path, sec, key, (UINT8)(def))

#define CFG_U16(dst, sec, key, def) \
    (dst) = npcfg_u16(path, sec, key, (UINT16)(def))

#define CFG_U32(dst, sec, key, def) \
    (dst) = npcfg_u32(path, sec, key, (UINT32)(def))

#define CFG_I32(dst, sec, key, def) \
    (dst) = npcfg_i32(path, sec, key, (LONG)(def))

#define CFG_U64(dst, sec, key, def) \
    (dst) = npcfg_u64(path, sec, key, (UINT64)(def))

#define CFG_F64(dst, sec, key, def) \
    (dst) = npcfg_f64(path, sec, key, (def))

#define CFG_STR(dst, sec, key, def) \
    npcfg_str(path, sec, key, def, (dst), (UINT)sizeof(dst))

/* ---- DSCP map parser (unchanged) ---- */

static VOID npcfg_collapse_continuations(char *buf)
{
    char *r = buf, *w = buf;
    while (*r) {
        if (*r == '\\' && (r[1] == '\n' || r[1] == '\r')) {
            r++;
            while (*r == '\n' || *r == '\r' || *r == ' ' || *r == '\t') r++;
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
}

static VOID npcfg_parse_dscp_map(const char *file,
                                  WDNP_CFG_CORE_ONLY *co)
{
    char buf[8192];
    char *p;
    UINT32 n = 0;

    buf[0] = '\0';
    GetPrivateProfileStringA("CoreOnly", "UdpPortDscpMap",
                              "", buf, sizeof(buf), file);
    npcfg_collapse_continuations(buf);

    p = buf;
    while (p && *p && n < WDNP_MAX_DSCP_MAP) {
        char *tok = p;
        char *sep;

        while (*p && *p != ',') p++;
        if (*p == ',') { *p = '\0'; p++; }
        else p = NULL;

        while (*tok == ' ' || *tok == '\t') tok++;
        {
            char *e = tok + strlen(tok);
            while (e > tok && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
        }

        sep = tok;
        while (*sep && *sep != ':' && *sep != '=') sep++;
        if (*sep == '\0') continue;
        *sep = '\0';
        sep++;

        {
            UINT32 port = (UINT32)strtoul(tok, NULL, 10);
            UINT32 dscp = (UINT32)strtoul(sep, NULL, 10);
            if (port > 0xFFFFu) continue;
            if (dscp > 63u) continue;
            co->UdpPortDscpPort [n] = (UINT16)port;
            co->UdpPortDscpValue[n] = (UINT8)dscp;
            n++;
        }
    }
    co->UdpPortDscpCount = n;
}

/* ============================================================ */
/* Defaults                                                      */
/* ============================================================ */

VOID WinDivertNpConfigDefaults(WDNP_CONFIG *out)
{
    if (!out) return;
    npcfg_zero(out, sizeof(*out));

    /* ---------------- [NP] ---------------- */
    out->Enabled                 = FALSE;
    out->EnableFastPath          = TRUE;
    out->EnableQosMarking        = TRUE;
    out->EnableQosMarkingGaming  = FALSE;
    out->EnablePacing            = FALSE;
    out->EnableFec               = FALSE;
    out->EnableReliability       = FALSE;
    out->EnableCoalescingControl = FALSE;
    out->EnableFloodGuard        = TRUE;
    out->EnableMtuManager        = TRUE;
    out->EnableNoDelay           = FALSE;
    out->EnableSystemTweaks      = FALSE;
    out->EnableProcessOptimizer  = FALSE;

    /* ---------------- [ConnectionCore] ---------------- */
    out->ConnectionCore.UdpMaxFlows              = WDNP_MAX_FLOWS;
    out->ConnectionCore.UdpMaxFreeFlows          = WDNP_MAX_FREE_FLOWS;
    out->ConnectionCore.UdpMaxUserPort           = 65534;
    out->ConnectionCore.UdpEndpointLimit         = WDNP_MAX_FLOWS;
    out->ConnectionCore.UdpFlowTimeout           = 60;
    out->ConnectionCore.UdpDisableFlowTimeout    = FALSE;
    out->ConnectionCore.UdpAbortTimeout          = 60000;
    out->ConnectionCore.UdpConnectTimeout        = 5000;
    out->ConnectionCore.UdpInitialConnectTimeout = 3000;
    out->ConnectionCore.UdpEnableConnectionTimeout = TRUE;
    out->ConnectionCore.UdpPersistTimeout        = 5000;
    out->ConnectionCore.UdpUseUserTimeout        = FALSE;
    out->ConnectionCore.UdpEnableLingerOnClose   = FALSE;
    out->ConnectionCore.UdpLingerTimeout         = 0;
    out->ConnectionCore.UdpConnectionLimit       = WDNP_MAX_FLOWS;
    out->ConnectionCore.UdpMaxOrphanedFlows      = WDNP_MAX_FLOWS;
    out->ConnectionCore.UdpMaxPendingFlows       = 0xFFFFFFFFu;
    out->ConnectionCore.UdpDynamicBacklog        = FALSE;
    out->ConnectionCore.UdpMaxDynamicBacklog     = 1000;
    out->ConnectionCore.UdpMinDynamicBacklog     = 20;
    out->ConnectionCore.UdpBacklogGrowthDelay    = 10;
    out->ConnectionCore.UdpConnectionRateLimiting= FALSE;
    out->ConnectionCore.UdpConnectionRateLimit   = 5000;
    out->ConnectionCore.UdpDelayedAcceptance     = FALSE;
    out->ConnectionCore.UdpHalfOpenLimit         = 500;
    out->ConnectionCore.UdpHalfOpenRetriedLimit  = 400;
    out->ConnectionCore.UdpFloodProtect          = 1;
    out->ConnectionCore.UdpFloodPps              = 500000;
    out->ConnectionCore.UdpFloodBps              = 1250000000ULL;
    out->ConnectionCore.UdpMaxFlowsPerHost       = 200;
    out->ConnectionCore.UdpBlockDurationSec      = 60;

    /* ---------------- [AckManager] ---------------- */
    out->AckManager.UdpAckInterval        = 2;
    out->AckManager.UdpAckTicks           = 2;
    out->AckManager.UdpAckTimeoutMs       = 200;
    out->AckManager.UdpDelayedAckEnabled  = TRUE;
    out->AckManager.UdpQuickAck           = FALSE;
    out->AckManager.UdpExtraAckDelay      = 0;
    out->AckManager.UdpFastAck            = FALSE;
    out->AckManager.UdpFastPathReceive    = FALSE;
    out->AckManager.UdpFastPathConnection = FALSE;
    out->AckManager.UdpUseRttMetric       = FALSE;

    /* ---------------- [Retransmission] ---------------- */
    out->Retransmission.UdpInitialRto         = 1000;
    out->Retransmission.UdpRtoMin             = 100;
    out->Retransmission.UdpRtoMax             = 30000;
    out->Retransmission.UdpMaxDataRetransmits = 5;
    out->Retransmission.UdpDupAckThreshold    = 2;
    out->Retransmission.UdpAdaptiveRto        = FALSE;
    out->Retransmission.UdpConservativeRto    = FALSE;
    out->Retransmission.UdpEnableRack         = TRUE;
    out->Retransmission.UdpEnableTailLossProbe= TRUE;

    /* ---------------- [WindowBuffer] ---------------- */
    out->WindowBuffer.UdpDefaultSendWindow          = 1048576;
    out->WindowBuffer.UdpDefaultRecvWindow          = 1048576;
    out->WindowBuffer.UdpEnableDynamicBufferScaling = FALSE;

    /* ---------------- [Congestion] ---------------- */
    npcfg_strcpy(out->Congestion.UdpPacingAlgorithm,
                 sizeof(out->Congestion.UdpPacingAlgorithm), "cubic");
    out->Congestion.UdpInitialBurst       = 10;
    out->Congestion.UdpSsthresh           = 0xFFFF;
    out->Congestion.UdpFlowControlEnabled = TRUE;
    out->Congestion.UdpMaxSegmentSize     = 1472;

    /* ---------------- [KeepaliveQos] ---------------- */
    out->KeepaliveQos.UdpDefaultDscp = 0;

    /* ---------------- [PacketUtils] ---------------- */
    out->PacketUtils.UdpPmtuDiscovery   = TRUE;
    out->PacketUtils.UdpPmtuBhDetect    = FALSE;
    out->PacketUtils.UdpMtu             = 1500;
    out->PacketUtils.UdpMss             = 1472;
    out->PacketUtils.UdpDupAckThreshold = 2;
    out->PacketUtils.UdpEnableSack      = TRUE;

    /* ---------------- [CoreOnly] ---------------- */
    out->CoreOnly.UdpDisableCoalescing          = FALSE;
    out->CoreOnly.UdpDisableUso                 = TRUE;
    out->CoreOnly.UdpDisableGso                 = TRUE;
    out->CoreOnly.UdpDisableRsc                 = TRUE;
    out->CoreOnly.UdpDisablePacketCoalescing    = FALSE;
    out->CoreOnly.UdpDisableInterruptModeration = FALSE;
    out->CoreOnly.UdpPreferRio                  = FALSE;
    out->CoreOnly.UdpSndBufSize                 = 1048576;
    out->CoreOnly.UdpRcvBufSize                 = 1048576;
    out->CoreOnly.UdpEnableFec                  = FALSE;
    out->CoreOnly.UdpFecRedundancy              = 5;
    out->CoreOnly.UdpBaseRttMs                  = 30;
    out->CoreOnly.UdpDefaultDscp                = 0;
    out->CoreOnly.UdpTtlOverride                = 0;
    out->CoreOnly.UdpDfSet                      = TRUE;
    out->CoreOnly.UdpDynamicBufferScaling       = FALSE;
    out->CoreOnly.UdpAqmEnabled                 = FALSE;
    out->CoreOnly.UdpAqmTargetMs                = 5;
    out->CoreOnly.UdpProcessOptimizeEnabled     = FALSE;
    out->CoreOnly.UdpPortDscpCount              = 0;

    out->GameBubble.Enabled = TRUE;
    out->GameBubble.L2TechniqueDisableMask = 0u;
    out->GameBubble.TechKalmanInboundMode = 0u;
    out->GameBubble.TechKalmanOutboundMode = 0u;
    out->GameBubble.TechConformalInboundMode = 0u;
    out->GameBubble.TechConformalOutboundMode = 0u;
    out->GameBubble.TechHazardInboundMode = 0u;
    out->GameBubble.TechHazardOutboundMode = 0u;
    out->GameBubble.TechBocpdInboundMode = 0u;
    out->GameBubble.TechBocpdOutboundMode = 0u;
    out->GameBubble.TechFixedShareInboundMode = 0u;
    out->GameBubble.TechFixedShareOutboundMode = 0u;
    out->GameBubble.TechConditionalInboundMode = 0u;
    out->GameBubble.TechConditionalOutboundMode = 0u;
    out->GameBubble.EnableRobustStatistics = FALSE;
    out->GameBubble.L3EnableRobustStatistics = FALSE;
    out->GameBubble.L3EnableBestExpertOverride = FALSE;
    out->GameBubble.L3EnableCycleExpert = FALSE;
    out->GameBubble.InboundL3UseFastFirst8Fallback = FALSE;
    out->GameBubble.OutboundL3UseFastFirst8Fallback = FALSE;
    out->GameBubble.L3DeadlineSigmaKPermille = 0;
    out->GameBubble.L3DeadlineCvReferencePermille = 88;
    out->GameBubble.RobustStatisticsWindowSamples = 9;
    out->GameBubble.RobustOutlierMadMultiplierPermille = 3500;
    out->GameBubble.EnableConfidenceLead = FALSE;
    out->GameBubble.ConfidenceLeadHysteresisTicks = 3;
    out->GameBubble.EnableLongTimescalePrediction = FALSE;
    out->GameBubble.L3EnableLongTimescaleExpert = FALSE;
    out->GameBubble.LongTimescaleAlphaPermille = 25;
    out->GameBubble.LongTimescaleMinSamples = 24;
    out->GameBubble.LongTimescaleMaxWeightPermille = 250;
    out->GameBubble.EnablePhaseLockedPrediction = FALSE;
    out->GameBubble.PhasePllFrequencyAlphaPermille = 50;
    out->GameBubble.PhasePllPhaseAlphaPermille = 200;
    out->GameBubble.PhasePllMaxCorrectionUs = 2000;
    out->GameBubble.PhasePllMinSamples = 24;
    out->GameBubble.EnableBayesianEnsemble = FALSE;
    out->GameBubble.EnableBestOfEnsemble = FALSE;
    out->GameBubble.EnableConfidenceLeadTier0Fix = FALSE;
    out->GameBubble.EnableLeadHardCeilingExt = FALSE;
    out->GameBubble.SpinLeadHardMaxUs = 0;
    out->GameBubble.InboundSpinLeadHardMaxUs = 0;
    out->GameBubble.OutboundSpinLeadHardMaxUs = 0;
    out->GameBubble.BayesianMinSamples = 24;
    out->GameBubble.MaxModelSharePermille = 1000;
    out->GameBubble.EnableStableTickFallback = FALSE;
    out->GameBubble.EnableStableTickAnchor = TRUE;
    out->GameBubble.EnableSpinPollFeedback = FALSE;
    out->GameBubble.SpinPollFeedbackMinEpisodes = 8;
    out->GameBubble.SpinPollFeedbackEmptyPollThreshold = 64;
    out->GameBubble.SpinPollFeedbackMaxBusyUs = 2000;
    out->GameBubble.SpinPollFeedbackAdjustStepUs = 100;
    out->GameBubble.SpinFbLeadFloorUs = -2000;
    out->GameBubble.IntervalEwmaAlphaPermille = 125;
    out->GameBubble.JitterEwmaAlphaPermille = 125;
    out->GameBubble.IdleResetMs = 2000;
    /* ★ NEW */
    out->GameBubble.EnablePredictiveTimer = TRUE;
    out->GameBubble.PreemptWindowUs       = 4000;
    out->GameBubble.PreemptMissTimeoutUs  = 10000;
    out->GameBubble.PreemptGraceMs        = 100;
    out->GameBubble.MinConfidencePct      = 50;

    /* ============================================================ */
    /* ★★ NEW — Advanced latency reduction defaults (10/10)         */
    /* ============================================================ */
    out->GameBubble.EnableExecutionState     = TRUE;
    out->GameBubble.EnableAdaptiveWindow     = TRUE;
    out->GameBubble.EnableSpinPollApi        = TRUE;
    out->GameBubble.EnableVirtualLock        = FALSE;   /* opt-in, needs privilege */
    out->GameBubble.AdaptiveWindowMinUs      = 1000;
    out->GameBubble.AdaptiveWindowMaxUs      = 20000;
    out->GameBubble.AdaptiveAdjustIntervalMs = 5000;
    out->GameBubble.TickAdjustIntervalMs = 1;
    out->GameBubble.AdaptiveTargetHitRatePct = 80;
    out->GameBubble.SpinPollLeadUs           = 500;
    out->GameBubble.PredictionMinIntervalUs = 500;
    out->GameBubble.PredictionMaxIntervalUs = 2000000;
    out->GameBubble.VarianceEwmaAlphaPermille = 125;
    out->GameBubble.PredictionErrorEwmaAlphaPermille = 200;
    out->GameBubble.ArmJitterEwmaAlphaPermille = 100;
    out->GameBubble.ConfidenceMinSamples = 3;
    out->GameBubble.PredictionErrorMinSamples = 2;
    out->GameBubble.ConfidenceMinPredictionErrors = 4;
    out->GameBubble.ConfidenceWindowThresholdPct = 70;
    out->GameBubble.LowConfidenceWindowMultiplier = 2;
    out->GameBubble.BurstIntervalThresholdUs = 2000;
    out->GameBubble.BurstMinConsecutiveIntervals = 2;
    out->GameBubble.InboundUseResetBasedModelLogic = 0u;
    out->GameBubble.OutboundUseResetBasedModelLogic = 0u;
    out->GameBubble.AdaptiveMinObservations = 10;
    out->GameBubble.AdaptiveIncreasePct = 25;
    out->GameBubble.AdaptiveDecreasePct = 16;
    out->GameBubble.AdaptiveDecreaseMarginPct = 10;
    out->GameBubble.TimerResolutionMs = 1;
    out->GameBubble.SpinPollMaxWaitMs = 100;
    out->GameBubble.SpinEpisodeMaxUs = 0; /* disabled by default; preserve existing behavior */
    out->GameBubble.SpinEpisodePriority = 0; /* preserve existing thread priority */
    out->GameBubble.SpinUsefulDeferred = TRUE; /* defer useful-flow lookup until packet ownership is settled */
    out->GameBubble.SpinMode = 0; /* fail-closed default: spin OFF until explicitly selected */

    /* ★★ Phase 3 — High-RTT + precision timer defaults */
    out->GameBubble.EnableHighRttCompensation      = TRUE;
    out->GameBubble.RttBaselineAlphaPermille       = 100;
    out->GameBubble.HighRttExtraWindowPermille     = 500;
    out->GameBubble.HighRttExtraLeadUs             = 1500;
    out->GameBubble.HighRttEnterStreak             = 3;
    out->GameBubble.HighRttExitStreak              = 6;
    out->GameBubble.HighRttHitRateLowPct           = 60;
    out->GameBubble.HighRttHitRateHighPct          = 75;
    out->GameBubble.HighRttAggPredErrThresholdUs   = 8000;

    out->GameBubble.EnableNtTimerResolution        = TRUE;
    out->GameBubble.NtTimerResolution100ns         = 5000;


    out->GameBubble.EnableOutboundSpinPoll         = TRUE;
    out->GameBubble.OutboundSpinLeadUs             = 800;

    /* ★★ Round 4 — RTT-adaptive lead for high-ping PVP */
    out->GameBubble.EnableRttAdaptiveLead  = FALSE;  /* opt-in */
    out->GameBubble.PingEstimateMs         = 0;      /* 0 = use live baseline */
    out->GameBubble.RttLeadScalePermille   = 150;    /* extra = rtt * 0.15 */
    out->GameBubble.RttLeadCapUs           = 25000;  /* 25ms max extra */
    out->GameBubble.RttLeadFloorUs         = 1500;   /* 1.5ms min */
    out->GameBubble.TxLeadBoostUs          = 0;      /* TX-only boost, off */

    out->GameBubble.EnableJitterWindow             = TRUE;
    out->GameBubble.JitterWindowKPermille          = 1500;
    out->GameBubble.JitterWindowFloorUs            = 1000;
    out->GameBubble.JitterWindowCeilingUs          = 50000;

    out->GameBubble.ConfidenceHighThresholdPct     = 85;
    out->GameBubble.ConfidenceMediumThresholdPct   = 65;
    out->GameBubble.MediumConfidenceWindowMultPermille = 1500;

    out->GameBubble.EnableLagCorrelation           = TRUE;
    out->GameBubble.LagEwmaAlphaPermille           = 200;
    out->GameBubble.EnablePredictionCalibration    = TRUE;
    out->GameBubble.CalibrationMinSamples          = 8;
    out->GameBubble.CalibrationToleranceFloorUs    = 1000;
    out->GameBubble.CalibrationTolerancePermille   = 150;
    out->GameBubble.CalibrationEwmaAlphaPermille   = 200;
    out->GameBubble.EnableChangePointDetection     = TRUE;
    out->GameBubble.ChangePointMinConsecutiveSamples = 3;
    out->GameBubble.ChangePointRelativeThresholdPermille = 250;
    out->GameBubble.ChangePointSigmaMultiplierPermille = 3000;
    out->GameBubble.ChangePointAbsoluteThresholdUs = 1000;
    out->GameBubble.FastEwmaAlphaFloorPermille     = 500;

    /* New GameBubble controls: defaults mirror np_config.ini. */
    out->GameBubble.MinIntervalUs = 500u;
    out->GameBubble.MaxIntervalUs = 200000u;
    out->GameBubble.EnableWilsonConfidenceCalibration = 0;
    out->GameBubble.CalibrationWilsonZPermille = 1960u;
    out->GameBubble.CalibrationWilsonMinEffectiveSamples = 8u;
    out->GameBubble.EnablePredictionErrorRecovery = 0;
    out->GameBubble.RecoveryWarmupSamples = 8u;
    out->GameBubble.RecoveryErrorThresholdUs = 2000u;
    out->GameBubble.RecoveryErrorTolerancePermille = 200u;
    out->GameBubble.RecoveryMaxConfidencePermille = 500u;
    out->GameBubble.SpinPollMaxIter = 8000u;
    out->GameBubble.SpinPollMaxDurationUs = 0u;
    out->GameBubble.RttCompensationThresholdMs = 30u;
    out->GameBubble.EnablePreciseTimerWake = 0;
    out->GameBubble.PreciseTimerLeadUs = 800u;
    out->GameBubble.PreciseTimerMaxWaitMs = 50u;
    out->GameBubble.EnableLagPatternCorrelation = 0;
    out->GameBubble.LagPatternMinPairs = 16u;
    out->GameBubble.LagPatternMaxPairSkewUs = 5000u;
    out->GameBubble.LagPatternMinAbsCorrelationPermille = 600u;
    out->GameBubble.LagPatternErrorAlphaPermille = 200u;
    out->GameBubble.LagPatternMaxWeightPermille = 200u;
    out->GameBubble.LagPatternMinErrorImprovementPermille = 100u;
    out->GameBubble.EnableAr2Prediction = 0;
    out->GameBubble.Ar2AlphaPermille = 100u;
    out->GameBubble.Ar2MinSamples = 24u;
    out->GameBubble.Ar2MinErrorSamples = 12u;
    out->GameBubble.Ar2MaxWeightPermille = 200u;
    out->GameBubble.Ar2MinErrorImprovementPermille = 100u;
    out->GameBubble.EnableAdaptiveModelSelection = 0;
    out->GameBubble.ModelSelectionMinSamples = 24u;
    out->GameBubble.ModelSelectionMinImprovementPermille = 100u;
    out->GameBubble.ModelSelectionHysteresisSamples = 3u;
    out->GameBubble.EnableEnsembleDisagreementGuard = 1;
    out->GameBubble.EnsembleDisagreementMinModelSamples = 4u;
    out->GameBubble.EnsembleDisagreementMinSpreadPermille = 100u;
    out->GameBubble.EnsembleDisagreementPenaltyScalePermille = 1250u;
    out->GameBubble.EnsembleDisagreementMaxPenaltyPermille = 500u;
    out->GameBubble.EnableSpinPollDiagnostics = 0;
    out->GameBubble.TrafficTraceEnabled = FALSE;
    out->GameBubble.TrafficTraceDirectory[0] = '\0';
    out->GameBubble.PatternMemoryInboundMode = 0u;
    out->GameBubble.PatternMemoryOutboundMode = 0u;
    out->GameBubble.PatternMemoryBlendMode = 0u;
    out->GameBubble.PatternMemoryDriftGuard = FALSE;
    out->GameBubble.PatternMemoryColdArm = FALSE;
    out->GameBubble.PatternMemoryColdPackets = 8u;
    out->GameBubble.PatternMemoryGapSplitUs = 200000u;
    out->GameBubble.PatternMemoryMinBursts = 5u;
    out->GameBubble.PatternMemoryMinSessions = 2u;
    out->GameBubble.PatternMemoryMaxCvPermille = 500u;
    out->GameBubble.PatternMemoryDecayPermille = 900u;
    out->GameBubble.PatternMemoryTrainingIntervalSeconds = 600u;
    out->GameBubble.PatternMemoryTrainingTimeoutSeconds = 300u;
    out->GameBubble.PatternMemoryDatabasePath[0] = '\0';
    out->GameBubble.EnableSpinPollCpuBudget = 0;
    out->GameBubble.SpinPollCpuBudgetUsPerWindow = 50000u;
    out->GameBubble.SpinPollCpuBudgetWindowMs = 1000u;
    out->GameBubble.EnableAdaptiveSpinPollDuration = 0;
    out->GameBubble.SpinPollDurationMinUs = 250u;
    out->GameBubble.SpinPollDurationMaxUs = 3000u;
    out->GameBubble.SpinPollDurationAdjustStepUs = 250u;
    out->GameBubble.SpinPollDurationMinEpisodes = 8u;
    out->GameBubble.EnableInboundTailErrorLead = 1;
    out->GameBubble.EnableOutboundTailErrorLead = 1;
    out->GameBubble.TailErrorLeadScalePermille = 250u;
    out->GameBubble.TailErrorLeadCapUs = 1500u;
    out->GameBubble.TailErrorLeadWindowSamples = 32u;
    out->GameBubble.TailErrorLeadPercentilePermille = 900u;

    /* Directional controls inherit legacy global settings by default. */
#define NPGB_INIT_DIRECTION(P) do { \
    out->GameBubble.P##EnablePredictionCalibration = out->GameBubble.EnablePredictionCalibration; \
    out->GameBubble.P##PredictionAlphaPermille = out->GameBubble.IntervalEwmaAlphaPermille; \
    out->GameBubble.P##TrendBetaPermille = out->GameBubble.JitterEwmaAlphaPermille; \
    out->GameBubble.P##VarianceEwmaAlphaPermille = out->GameBubble.VarianceEwmaAlphaPermille; \
    out->GameBubble.P##PredictionErrorEwmaAlphaPermille = out->GameBubble.PredictionErrorEwmaAlphaPermille; \
    out->GameBubble.P##FastEwmaAlphaFloorPermille = out->GameBubble.FastEwmaAlphaFloorPermille; \
    out->GameBubble.P##PredictionMinIntervalUs = out->GameBubble.PredictionMinIntervalUs; \
    out->GameBubble.P##PredictionMaxIntervalUs = out->GameBubble.PredictionMaxIntervalUs; \
    out->GameBubble.P##PredictionErrorMinSamples = out->GameBubble.PredictionErrorMinSamples; \
    out->GameBubble.P##ConfidenceMinSamples = out->GameBubble.ConfidenceMinSamples; \
    out->GameBubble.P##ConfidenceMinPredictionErrors = out->GameBubble.ConfidenceMinPredictionErrors; \
    out->GameBubble.P##CalibrationMinSamples = out->GameBubble.CalibrationMinSamples; \
    out->GameBubble.P##CalibrationToleranceFloorUs = out->GameBubble.CalibrationToleranceFloorUs; \
    out->GameBubble.P##CalibrationTolerancePermille = out->GameBubble.CalibrationTolerancePermille; \
    out->GameBubble.P##CalibrationEwmaAlphaPermille = out->GameBubble.CalibrationEwmaAlphaPermille; \
    out->GameBubble.P##EnableChangePointDetection = out->GameBubble.EnableChangePointDetection; \
    out->GameBubble.P##ChangePointMinConsecutiveSamples = out->GameBubble.ChangePointMinConsecutiveSamples; \
    out->GameBubble.P##ChangePointRelativeThresholdPermille = out->GameBubble.ChangePointRelativeThresholdPermille; \
    out->GameBubble.P##ChangePointSigmaMultiplierPermille = out->GameBubble.ChangePointSigmaMultiplierPermille; \
    out->GameBubble.P##ChangePointAbsoluteThresholdUs = out->GameBubble.ChangePointAbsoluteThresholdUs; \
} while (0)
    NPGB_INIT_DIRECTION(Inbound);
    NPGB_INIT_DIRECTION(Outbound);
#undef NPGB_INIT_DIRECTION
    out->GameBubble.InboundEnableJitterWindow = out->GameBubble.EnableJitterWindow;
    out->GameBubble.InboundJitterWindowKPermille = out->GameBubble.JitterWindowKPermille;
    out->GameBubble.InboundJitterWindowFloorUs = out->GameBubble.JitterWindowFloorUs;
    out->GameBubble.InboundJitterWindowCeilingUs = out->GameBubble.JitterWindowCeilingUs;
    out->GameBubble.InboundConfidenceHighThresholdPct = out->GameBubble.ConfidenceHighThresholdPct;
    out->GameBubble.InboundConfidenceMediumThresholdPct = out->GameBubble.ConfidenceMediumThresholdPct;
    out->GameBubble.InboundMediumConfidenceWindowMultPermille = out->GameBubble.MediumConfidenceWindowMultPermille;
    out->GameBubble.InboundConfidenceWindowThresholdPct = out->GameBubble.ConfidenceWindowThresholdPct;
    out->GameBubble.InboundLowConfidenceWindowMultiplier = out->GameBubble.LowConfidenceWindowMultiplier;
    out->GameBubble.OutboundEnableJitterWindow = out->GameBubble.EnableJitterWindow;
    out->GameBubble.OutboundJitterWindowKPermille = out->GameBubble.JitterWindowKPermille;
    out->GameBubble.OutboundJitterWindowFloorUs = out->GameBubble.JitterWindowFloorUs;
    out->GameBubble.OutboundJitterWindowCeilingUs = out->GameBubble.JitterWindowCeilingUs;
    out->GameBubble.OutboundConfidenceHighThresholdPct = out->GameBubble.ConfidenceHighThresholdPct;
    out->GameBubble.OutboundConfidenceMediumThresholdPct = out->GameBubble.ConfidenceMediumThresholdPct;
    out->GameBubble.OutboundMediumConfidenceWindowMultPermille = out->GameBubble.MediumConfidenceWindowMultPermille;
    out->GameBubble.OutboundConfidenceWindowThresholdPct = out->GameBubble.ConfidenceWindowThresholdPct;
    out->GameBubble.OutboundLowConfidenceWindowMultiplier = out->GameBubble.LowConfidenceWindowMultiplier;
    out->GameBubble.InboundSpinLeadUs = out->GameBubble.SpinPollLeadUs;
    out->GameBubble.InboundHighRttExtraLeadUs = out->GameBubble.HighRttExtraLeadUs;
    out->GameBubble.InboundEnableRttAdaptiveLead = out->GameBubble.EnableRttAdaptiveLead;
    out->GameBubble.InboundRttLeadScalePermille = out->GameBubble.RttLeadScalePermille;
    out->GameBubble.InboundRttLeadCapUs = out->GameBubble.RttLeadCapUs;
    out->GameBubble.InboundRttLeadFloorUs = out->GameBubble.RttLeadFloorUs;
    out->GameBubble.OutboundHighRttExtraLeadUs = out->GameBubble.HighRttExtraLeadUs;
    out->GameBubble.OutboundEnableRttAdaptiveLead = out->GameBubble.EnableRttAdaptiveLead;
    out->GameBubble.OutboundRttLeadScalePermille = out->GameBubble.RttLeadScalePermille;
    out->GameBubble.OutboundRttLeadCapUs = out->GameBubble.RttLeadCapUs;
    out->GameBubble.OutboundRttLeadFloorUs = out->GameBubble.RttLeadFloorUs;
    out->GameBubble.InboundHighRttExtraWindowPermille = out->GameBubble.HighRttExtraWindowPermille;
    out->GameBubble.OutboundHighRttExtraWindowPermille = out->GameBubble.HighRttExtraWindowPermille;
    out->GameBubble.InboundIdleResetMs = out->GameBubble.IdleResetMs;
    out->GameBubble.OutboundIdleResetMs = out->GameBubble.IdleResetMs;
    out->GameBubble.InboundPreemptMissTimeoutUs = out->GameBubble.PreemptMissTimeoutUs;
    out->GameBubble.OutboundPreemptMissTimeoutUs = out->GameBubble.PreemptMissTimeoutUs;
    out->GameBubble.InboundBurstIntervalThresholdUs = out->GameBubble.BurstIntervalThresholdUs;
    out->GameBubble.OutboundBurstIntervalThresholdUs = out->GameBubble.BurstIntervalThresholdUs;
    out->GameBubble.InboundBurstMinConsecutiveIntervals = out->GameBubble.BurstMinConsecutiveIntervals;
    out->GameBubble.OutboundBurstMinConsecutiveIntervals = out->GameBubble.BurstMinConsecutiveIntervals;
    out->GameBubble.InboundMinConfidencePct = out->GameBubble.MinConfidencePct;
    out->GameBubble.OutboundMinConfidencePct = out->GameBubble.MinConfidencePct;
    out->GameBubble.EnableInbound = TRUE;
    out->GameBubble.EnableOutbound = TRUE;
    out->GameBubble.EnableInboundSpinPoll = TRUE;
    out->GameBubble.InboundInfluencePercent = 50;
    out->GameBubble.OutboundInfluencePercent = 50;
    out->GameBubble.InboundPreemptWindowUs = out->GameBubble.PreemptWindowUs;
    out->GameBubble.OutboundPreemptWindowUs = out->GameBubble.PreemptWindowUs;
    out->GameBubble.InboundAdaptiveWindowMinUs = out->GameBubble.AdaptiveWindowMinUs;
    out->GameBubble.InboundAdaptiveWindowMaxUs = out->GameBubble.AdaptiveWindowMaxUs;
    out->GameBubble.InboundAdaptiveAdjustIntervalMs = out->GameBubble.AdaptiveAdjustIntervalMs;
    out->GameBubble.InboundAdaptiveTargetHitRatePct = out->GameBubble.AdaptiveTargetHitRatePct;
    out->GameBubble.InboundAdaptiveMinObservations = out->GameBubble.AdaptiveMinObservations;
    out->GameBubble.InboundAdaptiveIncreasePct = out->GameBubble.AdaptiveIncreasePct;
    out->GameBubble.InboundAdaptiveDecreasePct = out->GameBubble.AdaptiveDecreasePct;
    out->GameBubble.InboundAdaptiveDecreaseMarginPct = out->GameBubble.AdaptiveDecreaseMarginPct;
    out->GameBubble.OutboundAdaptiveWindowMinUs = out->GameBubble.AdaptiveWindowMinUs;
    out->GameBubble.OutboundAdaptiveWindowMaxUs = out->GameBubble.AdaptiveWindowMaxUs;
    out->GameBubble.OutboundAdaptiveAdjustIntervalMs = out->GameBubble.AdaptiveAdjustIntervalMs;
    out->GameBubble.OutboundAdaptiveTargetHitRatePct = out->GameBubble.AdaptiveTargetHitRatePct;
    out->GameBubble.OutboundAdaptiveMinObservations = out->GameBubble.AdaptiveMinObservations;
    out->GameBubble.OutboundAdaptiveIncreasePct = out->GameBubble.AdaptiveIncreasePct;
    out->GameBubble.OutboundAdaptiveDecreasePct = out->GameBubble.AdaptiveDecreasePct;
    out->GameBubble.OutboundAdaptiveDecreaseMarginPct = out->GameBubble.AdaptiveDecreaseMarginPct;

    /* ============================================================ */
    /* ★ NEW SECTIONS — Defaults                                    */
    /* ============================================================ */

    /* ---------------- [Adaptive] ---------------- */
    out->Adaptive.AdaptiveMode              = 0;
    out->Adaptive.AdaptiveTickMs            = 10;
    out->Adaptive.AdaptiveJitterHighMs      = 30.0;
    out->Adaptive.AdaptiveJitterLowMs       = 5.0;
    out->Adaptive.AdaptiveLossHighPct       = 5.0;
    out->Adaptive.AdaptiveLossLowPct        = 0.5;
    out->Adaptive.AdaptiveSpikeMultiplier   = 3.0;
    out->Adaptive.AdaptiveSpikeDurationMs   = 500;
    out->Adaptive.AdaptiveTrendWindowSec    = 30;
    out->Adaptive.AdaptiveTrendThresholdPct = 10.0;
    out->Adaptive.AdaptiveFecMinRatio       = 3;
    out->Adaptive.AdaptiveFecMaxRatio       = 50;
    out->Adaptive.AdaptiveFecIncreaseFactor = 2.0;
    out->Adaptive.AdaptiveFecDecayPerSec    = 0.9;
    out->Adaptive.AdaptiveAckMinInterval    = 1;
    out->Adaptive.AdaptiveAckMaxInterval    = 8;
    out->Adaptive.AdaptivePacingBoostPct    = 20;
    out->Adaptive.AdaptivePacingReducePct   = 50;
    out->Adaptive.AdaptiveCwndGrowFactor    = 1.5;
    out->Adaptive.AdaptiveCwndReduceFactor  = 0.7;
    out->Adaptive.AdaptiveDscpInBadNet      = 0;
    out->Adaptive.AdaptiveDscpInGoodNet     = 0;
    out->Adaptive.AdaptiveEcnReaction       = TRUE;
    out->Adaptive.AdaptiveEcnBackoffPct     = 30;
    out->Adaptive.AdaptiveEcnMarkThresholdPct = 5.0;
    out->Adaptive.AdaptiveAggressiveThreshold= 90;
    out->Adaptive.AdaptiveWarmupSec         = 5;
    out->Adaptive.AdaptiveLogLevel          = 1;
    out->Adaptive.AdaptiveKeepHistory       = TRUE;
    out->Adaptive.AdaptiveHistoryLength     = 60;

    /* ---------------- [RttTracker] ---------------- */
    out->RttTracker.Enabled                = TRUE;
    out->RttTracker.HistorySize            = 60;
    out->RttTracker.Buckets                = 4096;
    out->RttTracker.MinSamplesForTrend     = 10;
    out->RttTracker.SpikeDetectionEnabled  = TRUE;
    out->RttTracker.SpikeMultiplier        = 3.0;
    out->RttTracker.SpikeMinMs             = 100;
    out->RttTracker.LossRateWindowPct      = 0.05;
    out->RttTracker.ReorderDetectionEnabled= TRUE;
    out->RttTracker.ReorderWindowSeq       = 32;
    out->RttTracker.AggregateEwmaAlpha     = 0.01;
    out->RttTracker.JitterEwmaAlpha        = 0.125;
    out->RttTracker.VarianceEwmaAlpha      = 0.25;
    out->RttTracker.MinRttUpdateEnabled    = TRUE;
    out->RttTracker.MaxRttClampMs          = 10000;
    out->RttTracker.CleanupIdleMs          = 300000;
    out->RttTracker.CleanupIntervalSec     = 5;
    out->RttTracker.PersistAcrossSessions  = FALSE;
    out->RttTracker.SamplingRatePct        = 100;
    out->RttTracker.IncludeHandshakeRtt    = TRUE;

    /* ---------------- [ProcessClassifier] ---------------- */
    out->Process.Enabled                   = TRUE;
    out->Process.RefreshIntervalMs         = 2000;
    out->Process.MaxTrackedProcesses       = 512;
    out->Process.CacheTTLMs                = 2000;
    out->Process.DetectGamesByPort         = TRUE;
    out->Process.DetectVoiceByPort         = TRUE;
    out->Process.EnableSteamDetection      = TRUE;
    out->Process.EnableEpicDetection       = TRUE;
    out->Process.EnableRiotDetection       = TRUE;
    out->Process.GamePriority              = 7;
    out->Process.VoicePriority             = 6;
    out->Process.StreamPriority            = 4;
    out->Process.VpnPriority               = 5;
    out->Process.DownloadPriority          = 1;
    out->Process.UnknownPriority           = 2;
    out->Process.BoostGameThread           = FALSE;
    out->Process.LogUnknownProcesses       = FALSE;

    /* ---------------- [Deduplication] ---------------- */
    out->Deduplication.Enabled             = TRUE;
    out->Deduplication.WindowSize          = 128;
    out->Deduplication.MaxFlows            = 2048;
    out->Deduplication.TTLMs               = 30000;
    out->Deduplication.DropDuplicates      = TRUE;
    out->Deduplication.TrackReorders       = TRUE;
    out->Deduplication.WarnOnHighReorderPct= 5.0;
    out->Deduplication.AdaptiveWindow      = TRUE;
    out->Deduplication.MinWindowSize       = 32;
    out->Deduplication.MaxWindowSize       = 512;

    /* ---------------- [AdaptiveFec] ---------------- */
    out->AdaptiveFec.Enabled               = TRUE;
    out->AdaptiveFec.BaseRatio             = 5;
    out->AdaptiveFec.MinRatio              = 1;
    out->AdaptiveFec.MaxRatio              = 50;
    out->AdaptiveFec.IncreaseOnLossPct     = 2.0;
    out->AdaptiveFec.DecreaseOnCleanPct    = 10.0;
    out->AdaptiveFec.LossThresholdHigh     = 5.0;
    out->AdaptiveFec.LossThresholdLow      = 0.5;
    out->AdaptiveFec.RttJitterThresholdMs  = 20.0;
    out->AdaptiveFec.UseReedSolomon        = FALSE;
    out->AdaptiveFec.ParityGroupSize       = 8;
    out->AdaptiveFec.RecoveryWindowMs      = 200;
    out->AdaptiveFec.EnableNack            = TRUE;
    out->AdaptiveFec.NackTimeoutMs         = 50;
    out->AdaptiveFec.MaxNackRetries        = 2;

    /* ---------------- [BbrPacer] ---------------- */
    out->Bbr.Enabled                       = TRUE;
    out->Bbr.Mode                          = 0;
    out->Bbr.ProbeRttIntervalMs            = 10000;
    out->Bbr.ProbeRttDurationMs            = 200;
    out->Bbr.MinCwndPackets                = 4;
    out->Bbr.InitialCwndPackets            = 10;
    out->Bbr.InitialBtlBwKbps              = 1000;
    out->Bbr.MaxBtlBwMbps                  = 10000;
    out->Bbr.BtlbwWindowSec                = 10;
    out->Bbr.RtpropWindowSec               = 10;
    out->Bbr.PacingGainStartup             = 2.89;
    out->Bbr.PacingGainDrain               = 0.35;
    out->Bbr.PacingGainProbeBw             = 1.25;
    out->Bbr.CwndGainProbeBw               = 2.0;
    out->Bbr.PacingGainProbeRtt            = 1.0;
    out->Bbr.CwndGainProbeRtt              = 1.0;
    out->Bbr.EnableEcnReaction             = TRUE;
    out->Bbr.EnableLossReaction            = TRUE;
    out->Bbr.LossBackoffPct                = 30;
    out->Bbr.EcnBackoffPct                 = 20;
    out->Bbr.UseMinRttFromTracker          = TRUE;
    out->Bbr.SendQuantumBytes              = 1500;
    out->Bbr.MinPacingRateBps              = 100000ULL;
    out->Bbr.MaxPacingRateBps              = 10000000000ULL;
    out->Bbr.EnablePacingBucket            = TRUE;
    out->Bbr.BucketSizeMs                  = 5;

    /* ---------------- [EcnEngine] ---------------- */
    out->Ecn.Enabled                       = FALSE;
    out->Ecn.SetEctOnOutgoing              = FALSE;
    out->Ecn.ReactToCeMarks                = TRUE;
    out->Ecn.ReactToEct1                   = TRUE;
    out->Ecn.EchoThresholdPct              = 5.0;
    out->Ecn.BackoffPct                    = 30;
    out->Ecn.RecoveryPct                   = 10;
    out->Ecn.MinBackoffIntervalMs          = 100;
    out->Ecn.MaxBackoffPerSec              = 5;
    out->Ecn.LogEcnEvents                  = FALSE;
    out->Ecn.L4sEnabled                    = FALSE;
    out->Ecn.L4sDscpValue                  = 45;
    out->Ecn.ClassicEcnDscp                = 46;
    out->Ecn.CeMarkAction                  = 0;
    out->Ecn.IgnoreInternalEcn             = TRUE;

    /* ---------------- [PerFlowQueue] ---------------- */
    out->Queue.Enabled                     = TRUE;
    out->Queue.MaxQueues                   = 1024;
    npcfg_strcpy(out->Queue.Algorithm,
                 sizeof(out->Queue.Algorithm), "fq_codel");
    out->Queue.TargetDelayMs               = 5;
    out->Queue.IntervalMs                  = 100;
    out->Queue.QuantumBytes                = 1514;
    out->Queue.CeThresholdMs               = 3;
    out->Queue.DropBudget                  = 5;
    out->Queue.UseEcnMarking               = TRUE;
    out->Queue.MaxQueueDepthPkts           = 64;
    out->Queue.MinQueueDepthPkts           = 8;
    out->Queue.AdaptiveQuantum             = TRUE;
    out->Queue.FlowHashBuckets             = 4096;
    out->Queue.ScheduleRoundRobin          = TRUE;
    out->Queue.WeightGames                 = 8;
    out->Queue.WeightVoice                 = 6;
    out->Queue.WeightStream                = 2;
    out->Queue.WeightBulk                  = 1;
    out->Queue.EnableBurstAbsorption       = TRUE;
    out->Queue.BurstAbsorbBytes            = 8192;

    /* ---------------- [StatsEngine] ---------------- */
    out->Stats.Enabled                     = TRUE;
    out->Stats.SnapshotIntervalMs          = 1000;
    out->Stats.KeepHistory                 = TRUE;
    out->Stats.HistoryLength               = 300;
    out->Stats.PerFlowStats                = TRUE;
    out->Stats.MaxFlowsStats               = 256;
    out->Stats.ExportJson                  = TRUE;
    out->Stats.ExportCsv                   = FALSE;
    out->Stats.PersistToDisk               = FALSE;
    npcfg_strcpy(out->Stats.StatsFilePath,
                 sizeof(out->Stats.StatsFilePath), "np_stats.json");
    out->Stats.LogSlowFlows                = TRUE;
    out->Stats.SlowRttMs                   = 100;
    out->Stats.SlowLossPct                 = 2.0;
    out->Stats.EnablePrometheus            = FALSE;
    out->Stats.PrometheusPort              = 9100;
    out->Stats.PushToWebhook               = FALSE;
    out->Stats.WebhookUrl[0]               = '\0';

    /* ============================================================ */
    /* ★★ Extended sections — Defaults                              */
    /* ============================================================ */

    /* ---- PathTrace ---- */
    out->PathTrace.Enabled         = FALSE;
    out->PathTrace.SlowThresholdUs = 50000;
    out->PathTrace.DumpIntervalMs  = 5000;
    out->PathTrace.PerFlowStats    = TRUE;

    /* ---- QueueResidence ---- */
    out->QueueResidence.Enabled         = FALSE;
    out->QueueResidence.SlowThresholdUs = 20000;
    out->QueueResidence.DumpIntervalMs  = 5000;
    out->QueueResidence.RingSamples     = 64;

    /* ---- Bufferbloat ---- */
    out->Bufferbloat.Enabled              = TRUE;
    out->Bufferbloat.BaselineSamples      = 64;
    out->Bufferbloat.ExcessThreshold      = 0.20;
    out->Bufferbloat.CorrelationThreshold = 0.5;
    out->Bufferbloat.RecomputeMs          = 500;

    /* ---- Shaper ---- */
    out->ShaperCfg.Enabled          = TRUE;
    out->ShaperCfg.SafetyMarginPct  = 95;
    out->ShaperCfg.CapacityManualBps = 0;
    out->ShaperCfg.CapacityMinBps   = 1000000ULL;
    out->ShaperCfg.CapacityMaxBps   = 100000000000ULL;
    out->ShaperCfg.PreferBbrBtlBw   = TRUE;

    /* ---- CakeNp ---- */
    out->CakeNpCfg.Enabled           = FALSE;
    out->CakeNpCfg.MaxFlows          = WDNP_CAKE_DEFAULT_FLOWS;
    out->CakeNpCfg.MaxHosts          = WDNP_CAKE_DEFAULT_HOSTS;
    out->CakeNpCfg.FlowLimit         = 8;
    out->CakeNpCfg.HostLimit         = 256;
    out->CakeNpCfg.FlowQuantum       = WDNP_CAKE_DEFAULT_FLOW_QUANTUM;
    out->CakeNpCfg.HostQuantum       = WDNP_CAKE_DEFAULT_HOST_QUANTUM;
    out->CakeNpCfg.MemLimitKb        = WDNP_CAKE_DEFAULT_MEMLIMIT_KB;
    out->CakeNpCfg.DiffservMode      = 3;
    out->CakeNpCfg.IsolationMode     = 8;
    out->CakeNpCfg.NatMode           = 2;
    out->CakeNpCfg.AckFilterMode     = 2;
    out->CakeNpCfg.CobaltTargetMs    = WDNP_CAKE_COBALT_TARGET_MS;
    out->CakeNpCfg.CobaltIntervalMs  = WDNP_CAKE_COBALT_INTERVAL_MS;
    out->CakeNpCfg.EcnEnabled        = TRUE;
    out->CakeNpCfg.BandwidthBps      = 0;
    out->CakeNpCfg.RttMs             = 90;
    out->CakeNpCfg.AutorateIngress   = FALSE;
    out->CakeNpCfg.OverheadBytes     = 0;
    out->CakeNpCfg.PtmMode           = 0;
    out->CakeNpCfg.EnableMpu         = TRUE;
    out->CakeNpCfg.MpuBytes          = 64;
    out->CakeNpCfg.SplitGso          = FALSE;
    out->CakeNpCfg.AckBudgetPerSec   = 64;
    out->CakeNpCfg.WashDscp          = FALSE;
    out->CakeNpCfg.FwmarkMask        = 0;

    /* ---- TCP Infer ---- */
    out->TcpInfer.Enabled            = TRUE;
    out->TcpInfer.Buckets            = 4096;
    out->TcpInfer.TTLMs              = 120000;
    out->TcpInfer.DetectRetransmits  = TRUE;
    out->TcpInfer.DetectReorders     = TRUE;
    out->TcpInfer.DetectDupAcks      = TRUE;

    /* ---- ACK Compression ---- */
    out->AckCompress.Enabled            = TRUE;
    out->AckCompress.BurstWindowUs      = 200;
    out->AckCompress.BurstThreshold     = 3;
    out->AckCompress.CompressionAlertPct = 0.15;

    /* ---- Fragment ---- */
    out->Fragment.Enabled              = TRUE;
    out->Fragment.ProcessFirstFragment = TRUE;
    out->Fragment.DropNonFirstFragment = FALSE;
    out->Fragment.MaxIpv6ExtHeaders    = 16;

    /* ---- PLPMTUD ---- */
    out->PlpmtudCfg.Enabled             = TRUE;
    out->PlpmtudCfg.BaseMtu             = 1200;
    out->PlpmtudCfg.MaxMtu              = 1500;
    out->PlpmtudCfg.ConfirmCount        = 3;
    out->PlpmtudCfg.FailCount           = 2;
    out->PlpmtudCfg.ProbeIntervalMs     = 2000;
    out->PlpmtudCfg.ProbeTimeoutMs      = 3000;
    out->PlpmtudCfg.TunnelOverheadBytes = 0;

    /* ---- Fusion ---- */
    out->FusionCfg.Enabled           = TRUE;
    out->FusionCfg.RecomputeMs       = 200;
    out->FusionCfg.WeightRtt         = 1.5;
    out->FusionCfg.WeightJitter      = 1.0;
    out->FusionCfg.WeightLoss        = 1.8;
    out->FusionCfg.WeightEcn         = 1.2;
    out->FusionCfg.WeightQueue       = 0.8;
    out->FusionCfg.WeightBufferbloat = 1.6;
    out->FusionCfg.WeightAckc        = 0.5;
    out->FusionCfg.WeightTcpRetx     = 1.4;
    out->FusionCfg.WeightReorder     = 0.6;
    out->FusionCfg.WeightShaper      = 0.9;
    out->FusionCfg.RttHighMs         = 200.0;
    out->FusionCfg.JitterHighMs      = 40.0;
    out->FusionCfg.LossHighPct       = 5.0;
    out->FusionCfg.EcnHighPct        = 10.0;
    out->FusionCfg.QueueHighDepth    = 64.0;

    /* ---- Deadline ---- */
    out->DeadlineCfg.Enabled            = TRUE;
    out->DeadlineCfg.DeadlineBulkMs     = 1000;
    out->DeadlineCfg.DeadlineStreamMs   = 200;
    out->DeadlineCfg.DeadlineVoiceMs    = 60;
    out->DeadlineCfg.DeadlineGamingMs   = 40;
    out->DeadlineCfg.DeadlineRealtimeMs = 20;
    out->DeadlineCfg.ExpireThresholdMs  = 2;
    out->DeadlineCfg.ExpediteThresholdMs= 8;

    /* ---- Fairness ---- */
    out->FairnessCfg.Enabled            = TRUE;
    out->FairnessCfg.CapacityPps        = 100000ULL;
    out->FairnessCfg.CapacityBps        = 125000000ULL;
    out->FairnessCfg.ThrottleThresholdPct = 150;
    out->FairnessCfg.BoostThresholdPct  = 30;
    out->FairnessCfg.StarvationMs       = 2000;

    /* ---- Fingerprint ---- */
    out->FingerprintCfg.Enabled      = TRUE;
    out->FingerprintCfg.MinSamples   = 8;
    out->FingerprintCfg.ReclassifyMs = 2000;

    /* ---- Cadence ---- */
    out->CadenceCfg.Enabled        = TRUE;
    out->CadenceCfg.MinSamples     = 20;
    out->CadenceCfg.MinConfidence  = 60;
    out->CadenceCfg.IntervalMinUs  = 5000;
    out->CadenceCfg.IntervalMaxUs  = 200000;
    /* ★ NEW — Preemptive scheduling defaults */
    out->CadenceCfg.EnablePreemption      = TRUE;
    out->CadenceCfg.PreemptWindowUs       = 3000;     /* arm 3ms before expected arrival */
    out->CadenceCfg.PreemptHitToleranceUs = 2000;     /* ±2ms = hit */
    out->CadenceCfg.PreemptGraceMs        = 100;      /* hold high-res 100ms after last pending */
    out->CadenceCfg.PreemptMissTimeoutUs  = 10000;    /* 10ms past expected with no packet = miss */

    /* ---- Loss Classifier ---- */
    out->LossClassifierCfg.Enabled        = TRUE;
    out->LossClassifierCfg.MinSamples     = 10;
    out->LossClassifierCfg.BurstThreshold = 3;
    out->LossClassifierCfg.TimeoutGap     = 100;

    /* ---- Path Anomaly ---- */
    out->PathAnomalyCfg.Enabled         = TRUE;
    out->PathAnomalyCfg.BaselineSamples = 64;
    out->PathAnomalyCfg.MinSamples      = 15;
    out->PathAnomalyCfg.ZWarn           = 2.0;
    out->PathAnomalyCfg.ZAnomaly        = 3.5;
    out->PathAnomalyCfg.ZCritical       = 5.0;
    out->PathAnomalyCfg.MinDurationMs   = 1000;
    out->PathAnomalyCfg.CooldownMs      = 5000;

    /* ---- Feature Scorer ---- */
    out->FeatureScorerCfg.Enabled        = TRUE;
    out->FeatureScorerCfg.AutoDisableWeak = FALSE;
    out->FeatureScorerCfg.MinEvalTimeMs  = 10000;
    out->FeatureScorerCfg.HistorySamples = 16;

    /* ---- Rollback ---- */
    out->RollbackCfg.Enabled   = TRUE;
    out->RollbackCfg.MinEvalMs = 3000;
    out->RollbackCfg.MaxEvalMs = 30000;
    out->RollbackCfg.MaxSlots  = 32;

    /* ---- Profile ---- */
    out->ProfileCfg.Enabled         = TRUE;
    out->ProfileCfg.HysteresisTicks = 6;
    out->ProfileCfg.MinDwellMs      = 15000;
    out->ProfileCfg.EvalIntervalMs  = 2000;

    /* ---- Feature Matrix ---- */
    out->FeatureMatrixCfg.Enabled       = TRUE;
    out->FeatureMatrixCfg.RecomputeMs   = 15000;
    out->FeatureMatrixCfg.NegThreshold  = -0.15;
    out->FeatureMatrixCfg.PosThreshold  = 0.15;

    /* ---- Pool ---- */
    out->PoolCfg.Enabled     = TRUE;
    out->PoolCfg.SmallCount  = 4096;
    out->PoolCfg.MediumCount = 2048;
    out->PoolCfg.LargeCount  = 256;
        
            /* ---- CrossLayer ---- */
    out->CrossLayerCfg.Enabled            = TRUE;
    out->CrossLayerCfg.HistorySize        = 64;
    out->CrossLayerCfg.RttQueueThreshold  = 0.5;
    out->CrossLayerCfg.RttPathThreshold   = 0.5;
    out->CrossLayerCfg.LossQueueThreshold = 0.2;
    out->CrossLayerCfg.CpuRttThreshold    = 0.6;
    out->CrossLayerCfg.QueueDepthHigh     = 30;
    out->CrossLayerCfg.PathLatencyHighUs  = 2000;
    out->CrossLayerCfg.LossHighPct100     = 100;

    /* ---- RS FEC ---- */
    out->RsFecCfg.Enabled             = FALSE;   /* opt-in */
    out->RsFecCfg.DefaultK            = 16;
    out->RsFecCfg.DefaultM            = 2;
    out->RsFecCfg.MaxFlows            = 256;
    out->RsFecCfg.AutoParityFromLoss  = TRUE;
    out->RsFecCfg.LossLowPct          = 0.5;
    out->RsFecCfg.LossHighPct         = 5.0;

    /* ---- Circuit Breaker ---- */
    out->CircuitBreakerCfg.Enabled              = TRUE;
    out->CircuitBreakerCfg.ElevatedThresholdPps = 150000;
    out->CircuitBreakerCfg.HighThresholdPps     = 300000;
    out->CircuitBreakerCfg.CriticalThresholdPps = 600000;
    out->CircuitBreakerCfg.ElevatedCpuPct       = 60;
    out->CircuitBreakerCfg.HighCpuPct           = 75;
    out->CircuitBreakerCfg.CriticalCpuPct       = 90;
    out->CircuitBreakerCfg.HysteresisMs         = 3000;

    /* ---- Ablation ---- */
    out->AblationCfg.Enabled            = FALSE;  /* opt-in — ممکنه بازی رو مختل کنه */
    out->AblationCfg.IntervalMs         = 60000;
    out->AblationCfg.AblationDurationMs = 10000;
    out->AblationCfg.MinSamples         = 20;
    out->AblationCfg.BenefitThreshold   = 5.0;

    /* ---- DPC ---- */
    out->DpcCfg.Enabled          = TRUE;
    out->DpcCfg.SampleIntervalMs = 1000;
    out->DpcCfg.WarnPct          = 2.0;
    out->DpcCfg.HighPct          = 5.0;
    out->DpcCfg.CriticalPct      = 10.0;
    out->DpcCfg.HistorySize      = 32;

    /* ---- PTI ---- */
    out->PtiCfg.Enabled         = TRUE;
    out->PtiCfg.SampleEvery     = 16;
    out->PtiCfg.RingSamples     = 512;
    out->PtiCfg.HistBins        = 64;
    out->PtiCfg.LogBottleneck   = TRUE;
    out->PtiCfg.LogIntervalMs   = 30000;

    /* ---- CpuSteer ---- */
    out->CpuSteerCfg.Enabled               = TRUE;
    out->CpuSteerCfg.GamingMask            = 0x3ULL;
    out->CpuSteerCfg.BulkMask              = 0xCULL;
    out->CpuSteerCfg.BackgroundMask        = 0xF0ULL;
    out->CpuSteerCfg.AutoRecomputeFromDpc  = TRUE;

    /* ---- Lockfree ---- */
    out->LockfreeCfg.Enabled          = TRUE;
    out->LockfreeCfg.FreelistCapacity = 512;

    /* [Advanced] */
    out->ConfigReloadIntervalMs = 5000;
    out->LogLevel               = 1;

    /* T2 rollout override: anchor remains OFF until performance acceptance. */
    out->GameBubble.EnableStableTickAnchor = FALSE;
}

/* ============================================================ */
/* DLL directory                                                 */
/* ============================================================ */

BOOL WinDivertNpConfigGetDllDir(char *out, UINT out_len)
{
    HMODULE mod = NULL;
    DWORD n;
    char path[MAX_PATH];
    char *p;

    if (!out || out_len == 0) return FALSE;

    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)&WinDivertNpConfigGetDllDir,
        &mod);

    n = GetModuleFileNameA(mod, path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return FALSE;

    p = strrchr(path, '\\');
    if (!p) return FALSE;
    *p = '\0';

    npcfg_strcpy(out, out_len, path);
    return TRUE;

}

/* ============================================================ */
/* Load from one file                                            */
/* ============================================================ */

static BOOL npcfg_load_file(const char *path, WDNP_CONFIG *out)
{
    if (!path || GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return FALSE;

    /* ---------------- [NP] ---------------- */
    CFG_BOOL(out->Enabled,                 "NP", "Enabled",                 0);
    CFG_BOOL(out->EnableFastPath,          "NP", "EnableFastPath",          1);
    CFG_BOOL(out->EnableQosMarking,        "NP", "EnableQosMarking",        1);
    CFG_BOOL(out->EnableQosMarkingGaming,  "NP", "EnableQosMarkingGaming",  0);
    CFG_BOOL(out->EnablePacing,            "NP", "EnablePacing",            0);
    CFG_BOOL(out->EnableFec,               "NP", "EnableFec",               0);
    CFG_BOOL(out->EnableReliability,       "NP", "EnableReliability",       0);
    CFG_BOOL(out->EnableCoalescingControl, "NP", "EnableCoalescingControl", 0);
    CFG_BOOL(out->EnableFloodGuard,        "NP", "EnableFloodGuard",        1);
    CFG_BOOL(out->EnableMtuManager,        "NP", "EnableMtuManager",        1);
    CFG_BOOL(out->EnableNoDelay,           "NP", "EnableNoDelay",           0);
    CFG_BOOL(out->EnableSystemTweaks,      "NP", "EnableSystemTweaks",      0);
    CFG_BOOL(out->EnableProcessOptimizer,  "NP", "EnableProcessOptimizer",  0);

    /* ---------------- [ConnectionCore] ---------------- */
    CFG_U32 (out->ConnectionCore.UdpMaxFlows,               "ConnectionCore", "UdpMaxFlows",              WDNP_MAX_FLOWS);
    CFG_U32 (out->ConnectionCore.UdpMaxFreeFlows,           "ConnectionCore", "UdpMaxFreeFlows",          WDNP_MAX_FREE_FLOWS);
    CFG_U16 (out->ConnectionCore.UdpMaxUserPort,            "ConnectionCore", "UdpMaxUserPort",           65534);
    CFG_U32 (out->ConnectionCore.UdpEndpointLimit,          "ConnectionCore", "UdpEndpointLimit",         WDNP_MAX_FLOWS);
    CFG_U16 (out->ConnectionCore.UdpFlowTimeout,            "ConnectionCore", "UdpFlowTimeout",           60);
    CFG_BOOL(out->ConnectionCore.UdpDisableFlowTimeout,     "ConnectionCore", "UdpDisableFlowTimeout",    0);
    CFG_U32 (out->ConnectionCore.UdpAbortTimeout,           "ConnectionCore", "UdpAbortTimeout",          60000);
    CFG_U32 (out->ConnectionCore.UdpConnectTimeout,         "ConnectionCore", "UdpConnectTimeout",        5000);
    CFG_U32 (out->ConnectionCore.UdpInitialConnectTimeout,  "ConnectionCore", "UdpInitialConnectTimeout", 3000);
    CFG_BOOL(out->ConnectionCore.UdpEnableConnectionTimeout,"ConnectionCore", "UdpEnableConnectionTimeout",1);
    CFG_U32 (out->ConnectionCore.UdpPersistTimeout,         "ConnectionCore", "UdpPersistTimeout",        5000);
    CFG_BOOL(out->ConnectionCore.UdpUseUserTimeout,         "ConnectionCore", "UdpUseUserTimeout",        0);
    CFG_BOOL(out->ConnectionCore.UdpEnableLingerOnClose,    "ConnectionCore", "UdpEnableLingerOnClose",   0);
    CFG_U16 (out->ConnectionCore.UdpLingerTimeout,          "ConnectionCore", "UdpLingerTimeout",         0);
    CFG_U32 (out->ConnectionCore.UdpConnectionLimit,        "ConnectionCore", "UdpConnectionLimit",       WDNP_MAX_FLOWS);
    CFG_U32 (out->ConnectionCore.UdpMaxOrphanedFlows,       "ConnectionCore", "UdpMaxOrphanedFlows",      WDNP_MAX_FLOWS);
    CFG_U32 (out->ConnectionCore.UdpMaxPendingFlows,        "ConnectionCore", "UdpMaxPendingFlows",       0xFFFFFFFFu);
    CFG_BOOL(out->ConnectionCore.UdpDynamicBacklog,         "ConnectionCore", "UdpDynamicBacklog",        0);
    CFG_U32 (out->ConnectionCore.UdpMaxDynamicBacklog,      "ConnectionCore", "UdpMaxDynamicBacklog",     1000);
    CFG_U32 (out->ConnectionCore.UdpMinDynamicBacklog,      "ConnectionCore", "UdpMinDynamicBacklog",     20);
    CFG_U16 (out->ConnectionCore.UdpBacklogGrowthDelay,     "ConnectionCore", "UdpBacklogGrowthDelay",    10);
    CFG_BOOL(out->ConnectionCore.UdpConnectionRateLimiting, "ConnectionCore", "UdpConnectionRateLimiting",0);
    CFG_U32 (out->ConnectionCore.UdpConnectionRateLimit,    "ConnectionCore", "UdpConnectionRateLimit",   5000);
    CFG_BOOL(out->ConnectionCore.UdpDelayedAcceptance,      "ConnectionCore", "UdpDelayedAcceptance",     0);
    CFG_U32 (out->ConnectionCore.UdpHalfOpenLimit,          "ConnectionCore", "UdpHalfOpenLimit",         500);
    CFG_U32 (out->ConnectionCore.UdpHalfOpenRetriedLimit,   "ConnectionCore", "UdpHalfOpenRetriedLimit",  400);
    CFG_U8  (out->ConnectionCore.UdpFloodProtect,           "ConnectionCore", "UdpFloodProtect",          1);
    CFG_U32 (out->ConnectionCore.UdpFloodPps,               "ConnectionCore", "UdpFloodPps",              500000);
    CFG_U64 (out->ConnectionCore.UdpFloodBps,               "ConnectionCore", "UdpFloodBps",              1250000000ULL);
    CFG_U32 (out->ConnectionCore.UdpMaxFlowsPerHost,        "ConnectionCore", "UdpMaxFlowsPerHost",       200);
    CFG_U16 (out->ConnectionCore.UdpBlockDurationSec,       "ConnectionCore", "UdpBlockDurationSec",      60);

    /* ---------------- [AckManager] ---------------- */
    CFG_U8  (out->AckManager.UdpAckInterval,       "AckManager", "UdpAckInterval",       2);
    CFG_U8  (out->AckManager.UdpAckTicks,          "AckManager", "UdpAckTicks",          2);
    CFG_U16 (out->AckManager.UdpAckTimeoutMs,      "AckManager", "UdpAckTimeoutMs",      200);
    CFG_BOOL(out->AckManager.UdpDelayedAckEnabled, "AckManager", "UdpDelayedAckEnabled", 1);
    CFG_BOOL(out->AckManager.UdpQuickAck,          "AckManager", "UdpQuickAck",          0);
    CFG_U16 (out->AckManager.UdpExtraAckDelay,     "AckManager", "UdpExtraAckDelay",     0);
    CFG_BOOL(out->AckManager.UdpFastAck,           "AckManager", "UdpFastAck",           0);
    CFG_BOOL(out->AckManager.UdpFastPathReceive,   "AckManager", "UdpFastPathReceive",   0);
    CFG_BOOL(out->AckManager.UdpFastPathConnection,"AckManager", "UdpFastPathConnection",0);
    CFG_BOOL(out->AckManager.UdpUseRttMetric,      "AckManager", "UdpUseRttMetric",      0);

    /* ---------------- [Retransmission] ---------------- */
    CFG_U16 (out->Retransmission.UdpInitialRto,         "Retransmission", "UdpInitialRto",         1000);
    CFG_U16 (out->Retransmission.UdpRtoMin,             "Retransmission", "UdpRtoMin",             100);
    CFG_U32 (out->Retransmission.UdpRtoMax,             "Retransmission", "UdpRtoMax",             30000);
    CFG_U32 (out->Retransmission.UdpMaxDataRetransmits, "Retransmission", "UdpMaxDataRetransmits", 5);
    CFG_U8  (out->Retransmission.UdpDupAckThreshold,    "Retransmission", "UdpDupAckThreshold",    2);
    CFG_BOOL(out->Retransmission.UdpAdaptiveRto,        "Retransmission", "UdpAdaptiveRto",        0);
    CFG_BOOL(out->Retransmission.UdpConservativeRto,    "Retransmission", "UdpConservativeRto",    0);
    CFG_BOOL(out->Retransmission.UdpEnableRack,         "Retransmission", "UdpEnableRack",         1);
    CFG_BOOL(out->Retransmission.UdpEnableTailLossProbe,"Retransmission", "UdpEnableTailLossProbe",1);

    /* ---------------- [WindowBuffer] ---------------- */
    CFG_U32 (out->WindowBuffer.UdpDefaultSendWindow,         "WindowBuffer", "UdpDefaultSendWindow",          1048576);
    CFG_U32 (out->WindowBuffer.UdpDefaultRecvWindow,         "WindowBuffer", "UdpDefaultRecvWindow",          1048576);
    CFG_BOOL(out->WindowBuffer.UdpEnableDynamicBufferScaling,"WindowBuffer", "UdpEnableDynamicBufferScaling", 0);

    /* ---------------- [Congestion] ---------------- */
    CFG_STR (out->Congestion.UdpPacingAlgorithm,  "Congestion", "UdpPacingAlgorithm", "cubic");
    CFG_U16 (out->Congestion.UdpInitialBurst,     "Congestion", "UdpInitialBurst",    10);
    CFG_U32 (out->Congestion.UdpSsthresh,         "Congestion", "UdpSsthresh",        0xFFFF);
    CFG_BOOL(out->Congestion.UdpFlowControlEnabled,"Congestion","UdpFlowControlEnabled",1);
    CFG_U16 (out->Congestion.UdpMaxSegmentSize,   "Congestion", "UdpMaxSegmentSize",  1472);

    /* ---------------- [KeepaliveQos] ---------------- */
    CFG_U8  (out->KeepaliveQos.UdpDefaultDscp, "KeepaliveQos", "UdpDefaultDscp", 0);

    /* ---------------- [PacketUtils] ---------------- */
    CFG_BOOL(out->PacketUtils.UdpPmtuDiscovery,   "PacketUtils", "UdpPmtuDiscovery",   1);
    CFG_BOOL(out->PacketUtils.UdpPmtuBhDetect,    "PacketUtils", "UdpPmtuBhDetect",    0);
    CFG_U16 (out->PacketUtils.UdpMtu,             "PacketUtils", "UdpMtu",             1500);
    CFG_U16 (out->PacketUtils.UdpMss,             "PacketUtils", "UdpMss",             1472);
    CFG_U8  (out->PacketUtils.UdpDupAckThreshold, "PacketUtils", "UdpDupAckThreshold", 2);
    CFG_BOOL(out->PacketUtils.UdpEnableSack,      "PacketUtils", "UdpEnableSack",      1);

    /* ---------------- [CoreOnly] ---------------- */
    CFG_BOOL(out->CoreOnly.UdpDisableCoalescing,          "CoreOnly", "UdpDisableCoalescing",          0);
    CFG_BOOL(out->CoreOnly.UdpDisableUso,                 "CoreOnly", "UdpDisableUso",                 1);
    CFG_BOOL(out->CoreOnly.UdpDisableGso,                 "CoreOnly", "UdpDisableGso",                 1);
    CFG_BOOL(out->CoreOnly.UdpDisableRsc,                 "CoreOnly", "UdpDisableRsc",                 1);
    CFG_BOOL(out->CoreOnly.UdpDisablePacketCoalescing,    "CoreOnly", "UdpDisablePacketCoalescing",    0);
    CFG_BOOL(out->CoreOnly.UdpDisableInterruptModeration, "CoreOnly", "UdpDisableInterruptModeration", 0);
    CFG_BOOL(out->CoreOnly.UdpPreferRio,                  "CoreOnly", "UdpPreferRio",                  0);
    CFG_U32 (out->CoreOnly.UdpSndBufSize,                 "CoreOnly", "UdpSndBufSize",                 1048576);
    CFG_U32 (out->CoreOnly.UdpRcvBufSize,                 "CoreOnly", "UdpRcvBufSize",                 1048576);
    CFG_BOOL(out->CoreOnly.UdpEnableFec,                  "CoreOnly", "UdpEnableFec",                  0);
    CFG_U8  (out->CoreOnly.UdpFecRedundancy,              "CoreOnly", "UdpFecRedundancy",              5);
    CFG_U16 (out->CoreOnly.UdpBaseRttMs,                  "CoreOnly", "UdpBaseRttMs",                  30);
    CFG_U8  (out->CoreOnly.UdpDefaultDscp,                "CoreOnly", "UdpDefaultDscp",                0);
    CFG_U8  (out->CoreOnly.UdpTtlOverride,                "CoreOnly", "UdpTtlOverride",                0);
    CFG_BOOL(out->CoreOnly.UdpDfSet,                      "CoreOnly", "UdpDfSet",                      1);
    CFG_BOOL(out->CoreOnly.UdpDynamicBufferScaling,       "CoreOnly", "UdpDynamicBufferScaling",       0);
    CFG_BOOL(out->CoreOnly.UdpAqmEnabled,                 "CoreOnly", "UdpAqmEnabled",                 0);
    CFG_U8  (out->CoreOnly.UdpAqmTargetMs,                "CoreOnly", "UdpAqmTargetMs",                5);
    CFG_BOOL(out->CoreOnly.UdpProcessOptimizeEnabled,     "CoreOnly", "UdpProcessOptimizeEnabled",     0);
    npcfg_parse_dscp_map(path, &out->CoreOnly);

    /* ============================================================ */
    /* ★ NEW SECTIONS — Load                                        */
    /* ============================================================ */

    /* ---------------- [Adaptive] ---------------- */
    CFG_U32 (out->Adaptive.AdaptiveMode,               "Adaptive", "AdaptiveMode",              0);
    CFG_U32 (out->Adaptive.AdaptiveTickMs,             "Adaptive", "AdaptiveTickMs",            10);
    CFG_F64 (out->Adaptive.AdaptiveJitterHighMs,       "Adaptive", "AdaptiveJitterHighMs",      30.0);
    CFG_F64 (out->Adaptive.AdaptiveJitterLowMs,        "Adaptive", "AdaptiveJitterLowMs",       5.0);
    CFG_F64 (out->Adaptive.AdaptiveLossHighPct,        "Adaptive", "AdaptiveLossHighPct",       5.0);
    CFG_F64 (out->Adaptive.AdaptiveLossLowPct,         "Adaptive", "AdaptiveLossLowPct",        0.5);
    CFG_F64 (out->Adaptive.AdaptiveSpikeMultiplier,    "Adaptive", "AdaptiveSpikeMultiplier",   3.0);
    CFG_U32 (out->Adaptive.AdaptiveSpikeDurationMs,    "Adaptive", "AdaptiveSpikeDurationMs",   500);
    CFG_U32 (out->Adaptive.AdaptiveTrendWindowSec,     "Adaptive", "AdaptiveTrendWindowSec",    30);
    CFG_F64 (out->Adaptive.AdaptiveTrendThresholdPct,  "Adaptive", "AdaptiveTrendThresholdPct", 10.0);
    CFG_U32 (out->Adaptive.AdaptiveFecMinRatio,        "Adaptive", "AdaptiveFecMinRatio",       3);
    CFG_U32 (out->Adaptive.AdaptiveFecMaxRatio,        "Adaptive", "AdaptiveFecMaxRatio",       50);
    CFG_F64 (out->Adaptive.AdaptiveFecIncreaseFactor,  "Adaptive", "AdaptiveFecIncreaseFactor", 2.0);
    CFG_F64 (out->Adaptive.AdaptiveFecDecayPerSec,     "Adaptive", "AdaptiveFecDecayPerSec",    0.9);
    CFG_U32 (out->Adaptive.AdaptiveAckMinInterval,     "Adaptive", "AdaptiveAckMinInterval",    1);
    CFG_U32 (out->Adaptive.AdaptiveAckMaxInterval,     "Adaptive", "AdaptiveAckMaxInterval",    8);
    CFG_U32 (out->Adaptive.AdaptivePacingBoostPct,     "Adaptive", "AdaptivePacingBoostPct",    20);
    CFG_U32 (out->Adaptive.AdaptivePacingReducePct,    "Adaptive", "AdaptivePacingReducePct",   50);
    CFG_F64 (out->Adaptive.AdaptiveCwndGrowFactor,     "Adaptive", "AdaptiveCwndGrowFactor",    1.5);
    CFG_F64 (out->Adaptive.AdaptiveCwndReduceFactor,   "Adaptive", "AdaptiveCwndReduceFactor",  0.7);
    CFG_U32 (out->Adaptive.AdaptiveDscpInBadNet,       "Adaptive", "AdaptiveDscpInBadNet",      0);
    CFG_U32 (out->Adaptive.AdaptiveDscpInGoodNet,      "Adaptive", "AdaptiveDscpInGoodNet",     0);
    CFG_BOOL(out->Adaptive.AdaptiveEcnReaction,        "Adaptive", "AdaptiveEcnReaction",       1);
    CFG_U32 (out->Adaptive.AdaptiveEcnBackoffPct,      "Adaptive", "AdaptiveEcnBackoffPct",     30);
    CFG_F64 (out->Adaptive.AdaptiveEcnMarkThresholdPct,"Adaptive", "AdaptiveEcnMarkThresholdPct",5.0);
    CFG_U32 (out->Adaptive.AdaptiveAggressiveThreshold,"Adaptive", "AdaptiveAggressiveThreshold",90);
    CFG_U32 (out->Adaptive.AdaptiveWarmupSec,          "Adaptive", "AdaptiveWarmupSec",         5);
    CFG_U32 (out->Adaptive.AdaptiveLogLevel,           "Adaptive", "AdaptiveLogLevel",          0);
        
            /* ============================================================ */
    /* ★★ Extended sections — Load                                  */
    /* ============================================================ */

    CFG_BOOL(out->PathTrace.Enabled,        "PathTrace", "Enabled", 0);
    CFG_U32 (out->PathTrace.SlowThresholdUs,"PathTrace", "SlowThresholdUs", 50000);
    CFG_U32 (out->PathTrace.DumpIntervalMs, "PathTrace", "DumpIntervalMs", 5000);
    CFG_BOOL(out->PathTrace.PerFlowStats,   "PathTrace", "PerFlowStats", 1);

    CFG_BOOL(out->QueueResidence.Enabled,         "QueueResidence", "Enabled", 0);
    CFG_U32 (out->QueueResidence.SlowThresholdUs, "QueueResidence", "SlowThresholdUs", 20000);
    CFG_U32 (out->QueueResidence.DumpIntervalMs,  "QueueResidence", "DumpIntervalMs", 5000);
    CFG_U32 (out->QueueResidence.RingSamples,     "QueueResidence", "RingSamples", 64);

    CFG_BOOL(out->Bufferbloat.Enabled,               "Bufferbloat", "Enabled", 1);
    CFG_U32 (out->Bufferbloat.BaselineSamples,       "Bufferbloat", "BaselineSamples", 64);
    CFG_F64 (out->Bufferbloat.ExcessThreshold,       "Bufferbloat", "ExcessThreshold", 0.20);
    CFG_F64 (out->Bufferbloat.CorrelationThreshold,  "Bufferbloat", "CorrelationThreshold", 0.5);
    CFG_U32 (out->Bufferbloat.RecomputeMs,           "Bufferbloat", "RecomputeMs", 500);

    CFG_BOOL(out->ShaperCfg.Enabled,           "Shaper", "Enabled", 1);
    CFG_U8  (out->ShaperCfg.SafetyMarginPct,   "Shaper", "SafetyMarginPct", 95);
    CFG_U64 (out->ShaperCfg.CapacityManualBps, "Shaper", "CapacityManualBps", 0);
    CFG_U64 (out->ShaperCfg.CapacityMinBps,    "Shaper", "CapacityMinBps", 1000000ULL);
    CFG_U64 (out->ShaperCfg.CapacityMaxBps,    "Shaper", "CapacityMaxBps", 100000000000ULL);
    CFG_BOOL(out->ShaperCfg.PreferBbrBtlBw,    "Shaper", "PreferBbrBtlBw", 1);


    /* ---- CakeNp ---- */
    CFG_BOOL(out->CakeNpCfg.Enabled,           "CakeNp", "Enabled",           0);
    CFG_U32 (out->CakeNpCfg.MaxFlows,          "CakeNp", "MaxFlows",          WDNP_CAKE_DEFAULT_FLOWS);
    CFG_U32 (out->CakeNpCfg.MaxHosts,          "CakeNp", "MaxHosts",          WDNP_CAKE_DEFAULT_HOSTS);
    CFG_U32 (out->CakeNpCfg.FlowLimit,         "CakeNp", "FlowLimit",         8);
    CFG_U32 (out->CakeNpCfg.HostLimit,         "CakeNp", "HostLimit",         256);
    CFG_U32 (out->CakeNpCfg.FlowQuantum,       "CakeNp", "FlowQuantum",       WDNP_CAKE_DEFAULT_FLOW_QUANTUM);
    CFG_U32 (out->CakeNpCfg.HostQuantum,       "CakeNp", "HostQuantum",       WDNP_CAKE_DEFAULT_HOST_QUANTUM);
    CFG_U32 (out->CakeNpCfg.MemLimitKb,        "CakeNp", "MemLimitKb",        WDNP_CAKE_DEFAULT_MEMLIMIT_KB);
    CFG_U32 (out->CakeNpCfg.DiffservMode,      "CakeNp", "DiffservMode",      3);
    CFG_U32 (out->CakeNpCfg.IsolationMode,     "CakeNp", "IsolationMode",     8);
    CFG_U32 (out->CakeNpCfg.NatMode,           "CakeNp", "NatMode",           2);
    CFG_U32 (out->CakeNpCfg.AckFilterMode,     "CakeNp", "AckFilterMode",     2);
    CFG_U32 (out->CakeNpCfg.CobaltTargetMs,    "CakeNp", "CobaltTargetMs",    WDNP_CAKE_COBALT_TARGET_MS);
    CFG_U32 (out->CakeNpCfg.CobaltIntervalMs,  "CakeNp", "CobaltIntervalMs",  WDNP_CAKE_COBALT_INTERVAL_MS);
    CFG_BOOL(out->CakeNpCfg.EcnEnabled,        "CakeNp", "EcnEnabled",        1);
    CFG_U64 (out->CakeNpCfg.BandwidthBps,      "CakeNp", "BandwidthBps",      0);
    CFG_U32 (out->CakeNpCfg.RttMs,             "CakeNp", "RttMs",             90);
    CFG_BOOL(out->CakeNpCfg.AutorateIngress,   "CakeNp", "AutorateIngress",   0);
    CFG_U16 (out->CakeNpCfg.OverheadBytes,     "CakeNp", "OverheadBytes",     0);
    CFG_U8  (out->CakeNpCfg.PtmMode,           "CakeNp", "PtmMode",           0);
    CFG_BOOL(out->CakeNpCfg.EnableMpu,         "CakeNp", "EnableMpu",         1);
    CFG_U16 (out->CakeNpCfg.MpuBytes,          "CakeNp", "MpuBytes",          64);
    CFG_BOOL(out->CakeNpCfg.SplitGso,          "CakeNp", "SplitGso",          0);
    CFG_U32 (out->CakeNpCfg.AckBudgetPerSec,   "CakeNp", "AckBudgetPerSec",   64);
    CFG_BOOL(out->CakeNpCfg.WashDscp,          "CakeNp", "WashDscp",          0);
    CFG_U32 (out->CakeNpCfg.FwmarkMask,        "CakeNp", "FwmarkMask",        0);


    CFG_BOOL(out->TcpInfer.Enabled,           "TcpInfer", "Enabled", 1);
    CFG_U32 (out->TcpInfer.Buckets,           "TcpInfer", "Buckets", 4096);
    CFG_U32 (out->TcpInfer.TTLMs,             "TcpInfer", "TTLMs", 120000);
    CFG_BOOL(out->TcpInfer.DetectRetransmits, "TcpInfer", "DetectRetransmits", 1);
    CFG_BOOL(out->TcpInfer.DetectReorders,    "TcpInfer", "DetectReorders", 1);
    CFG_BOOL(out->TcpInfer.DetectDupAcks,     "TcpInfer", "DetectDupAcks", 1);

    CFG_BOOL(out->AckCompress.Enabled,             "AckCompress", "Enabled", 1);
    CFG_U32 (out->AckCompress.BurstWindowUs,       "AckCompress", "BurstWindowUs", 200);
    CFG_U32 (out->AckCompress.BurstThreshold,      "AckCompress", "BurstThreshold", 3);
    CFG_F64 (out->AckCompress.CompressionAlertPct, "AckCompress", "CompressionAlertPct", 0.15);

    CFG_BOOL(out->Fragment.Enabled,              "Fragment", "Enabled", 1);
    CFG_BOOL(out->Fragment.ProcessFirstFragment, "Fragment", "ProcessFirstFragment", 1);
    CFG_BOOL(out->Fragment.DropNonFirstFragment, "Fragment", "DropNonFirstFragment", 0);
    CFG_U32 (out->Fragment.MaxIpv6ExtHeaders,    "Fragment", "MaxIpv6ExtHeaders", 16);

    CFG_BOOL(out->PlpmtudCfg.Enabled,             "Plpmtud", "Enabled", 1);
    CFG_U16 (out->PlpmtudCfg.BaseMtu,             "Plpmtud", "BaseMtu", 1200);
    CFG_U16 (out->PlpmtudCfg.MaxMtu,              "Plpmtud", "MaxMtu", 1500);
    CFG_U16 (out->PlpmtudCfg.ConfirmCount,        "Plpmtud", "ConfirmCount", 3);
    CFG_U16 (out->PlpmtudCfg.FailCount,           "Plpmtud", "FailCount", 2);
    CFG_U32 (out->PlpmtudCfg.ProbeIntervalMs,     "Plpmtud", "ProbeIntervalMs", 2000);
    CFG_U32 (out->PlpmtudCfg.ProbeTimeoutMs,      "Plpmtud", "ProbeTimeoutMs", 3000);
    CFG_U16 (out->PlpmtudCfg.TunnelOverheadBytes, "Plpmtud", "TunnelOverheadBytes", 0);

    CFG_BOOL(out->FusionCfg.Enabled,           "CongestionFusion", "Enabled", 1);
    CFG_U32 (out->FusionCfg.RecomputeMs,       "CongestionFusion", "RecomputeMs", 200);
    CFG_F64 (out->FusionCfg.WeightRtt,         "CongestionFusion", "WeightRtt", 1.5);
    CFG_F64 (out->FusionCfg.WeightJitter,      "CongestionFusion", "WeightJitter", 1.0);
    CFG_F64 (out->FusionCfg.WeightLoss,        "CongestionFusion", "WeightLoss", 1.8);
    CFG_F64 (out->FusionCfg.WeightEcn,         "CongestionFusion", "WeightEcn", 1.2);
    CFG_F64 (out->FusionCfg.WeightQueue,       "CongestionFusion", "WeightQueue", 0.8);
    CFG_F64 (out->FusionCfg.WeightBufferbloat, "CongestionFusion", "WeightBufferbloat", 1.6);
    CFG_F64 (out->FusionCfg.WeightAckc,        "CongestionFusion", "WeightAckc", 0.5);
    CFG_F64 (out->FusionCfg.WeightTcpRetx,     "CongestionFusion", "WeightTcpRetx", 1.4);
    CFG_F64 (out->FusionCfg.WeightReorder,     "CongestionFusion", "WeightReorder", 0.6);
    CFG_F64 (out->FusionCfg.WeightShaper,      "CongestionFusion", "WeightShaper", 0.9);
    CFG_F64 (out->FusionCfg.RttHighMs,         "CongestionFusion", "RttHighMs", 200.0);
    CFG_F64 (out->FusionCfg.JitterHighMs,      "CongestionFusion", "JitterHighMs", 40.0);
    CFG_F64 (out->FusionCfg.LossHighPct,       "CongestionFusion", "LossHighPct", 5.0);
    CFG_F64 (out->FusionCfg.EcnHighPct,        "CongestionFusion", "EcnHighPct", 10.0);
    CFG_F64 (out->FusionCfg.QueueHighDepth,    "CongestionFusion", "QueueHighDepth", 64.0);

    CFG_BOOL(out->DeadlineCfg.Enabled,             "Deadline", "Enabled", 1);
    CFG_U16 (out->DeadlineCfg.DeadlineBulkMs,      "Deadline", "DeadlineBulkMs", 1000);
    CFG_U16 (out->DeadlineCfg.DeadlineStreamMs,    "Deadline", "DeadlineStreamMs", 200);
    CFG_U16 (out->DeadlineCfg.DeadlineVoiceMs,     "Deadline", "DeadlineVoiceMs", 60);
    CFG_U16 (out->DeadlineCfg.DeadlineGamingMs,    "Deadline", "DeadlineGamingMs", 40);
    CFG_U16 (out->DeadlineCfg.DeadlineRealtimeMs,  "Deadline", "DeadlineRealtimeMs", 20);
    CFG_U16 (out->DeadlineCfg.ExpireThresholdMs,   "Deadline", "ExpireThresholdMs", 2);
    CFG_U16 (out->DeadlineCfg.ExpediteThresholdMs, "Deadline", "ExpediteThresholdMs", 8);

    CFG_BOOL(out->FairnessCfg.Enabled,             "Fairness", "Enabled", 1);
    CFG_U64 (out->FairnessCfg.CapacityPps,         "Fairness", "CapacityPps", 100000ULL);
    CFG_U64 (out->FairnessCfg.CapacityBps,         "Fairness", "CapacityBps", 125000000ULL);
    CFG_U32 (out->FairnessCfg.ThrottleThresholdPct,"Fairness", "ThrottleThresholdPct", 150);
    CFG_U32 (out->FairnessCfg.BoostThresholdPct,   "Fairness", "BoostThresholdPct", 30);
    CFG_U32 (out->FairnessCfg.StarvationMs,        "Fairness", "StarvationMs", 2000);

    CFG_BOOL(out->FingerprintCfg.Enabled,      "Fingerprint", "Enabled", 1);
    CFG_U32 (out->FingerprintCfg.MinSamples,   "Fingerprint", "MinSamples", 8);
    CFG_U32 (out->FingerprintCfg.ReclassifyMs, "Fingerprint", "ReclassifyMs", 2000);

    CFG_BOOL(out->CadenceCfg.Enabled,       "Cadence", "Enabled", 1);
    CFG_U32 (out->CadenceCfg.MinSamples,    "Cadence", "MinSamples", 20);
    CFG_U32 (out->CadenceCfg.MinConfidence, "Cadence", "MinConfidence", 60);
    CFG_U32 (out->CadenceCfg.IntervalMinUs, "Cadence", "IntervalMinUs", 5000);
    CFG_U32 (out->CadenceCfg.IntervalMaxUs, "Cadence", "IntervalMaxUs", 200000);
    /* ★ NEW — Preemptive scheduling fields */
    CFG_BOOL(out->CadenceCfg.EnablePreemption,      "Cadence", "EnablePreemption", 1);
    CFG_U32 (out->CadenceCfg.PreemptWindowUs,       "Cadence", "PreemptWindowUs", 3000);
    CFG_U32 (out->CadenceCfg.PreemptHitToleranceUs, "Cadence", "PreemptHitToleranceUs", 2000);
    CFG_U32 (out->CadenceCfg.PreemptGraceMs,        "Cadence", "PreemptGraceMs", 100);
    CFG_U32 (out->CadenceCfg.PreemptMissTimeoutUs,  "Cadence", "PreemptMissTimeoutUs", 10000);

    CFG_BOOL(out->LossClassifierCfg.Enabled,        "LossClassifier", "Enabled", 1);
    CFG_U32 (out->LossClassifierCfg.MinSamples,     "LossClassifier", "MinSamples", 10);
    CFG_U32 (out->LossClassifierCfg.BurstThreshold, "LossClassifier", "BurstThreshold", 3);
    CFG_U32 (out->LossClassifierCfg.TimeoutGap,     "LossClassifier", "TimeoutGap", 100);

    CFG_BOOL(out->PathAnomalyCfg.Enabled,         "PathAnomaly", "Enabled", 1);
    CFG_U32 (out->PathAnomalyCfg.BaselineSamples, "PathAnomaly", "BaselineSamples", 64);
    CFG_U32 (out->PathAnomalyCfg.MinSamples,      "PathAnomaly", "MinSamples", 15);
    CFG_F64 (out->PathAnomalyCfg.ZWarn,           "PathAnomaly", "ZWarn", 2.0);
    CFG_F64 (out->PathAnomalyCfg.ZAnomaly,        "PathAnomaly", "ZAnomaly", 3.5);
    CFG_F64 (out->PathAnomalyCfg.ZCritical,       "PathAnomaly", "ZCritical", 5.0);
    CFG_U32 (out->PathAnomalyCfg.MinDurationMs,   "PathAnomaly", "MinDurationMs", 1000);
    CFG_U32 (out->PathAnomalyCfg.CooldownMs,      "PathAnomaly", "CooldownMs", 5000);

    CFG_BOOL(out->FeatureScorerCfg.Enabled,         "FeatureScorer", "Enabled", 1);
    CFG_BOOL(out->FeatureScorerCfg.AutoDisableWeak, "FeatureScorer", "AutoDisableWeak", 0);
    CFG_U32 (out->FeatureScorerCfg.MinEvalTimeMs,   "FeatureScorer", "MinEvalTimeMs", 10000);
    CFG_U32 (out->FeatureScorerCfg.HistorySamples,  "FeatureScorer", "HistorySamples", 16);

    CFG_BOOL(out->RollbackCfg.Enabled,   "Rollback", "Enabled", 1);
    CFG_U32 (out->RollbackCfg.MinEvalMs, "Rollback", "MinEvalMs", 3000);
    CFG_U32 (out->RollbackCfg.MaxEvalMs, "Rollback", "MaxEvalMs", 30000);
    CFG_U32 (out->RollbackCfg.MaxSlots,  "Rollback", "MaxSlots", 32);

    CFG_BOOL(out->ProfileCfg.Enabled,         "Profile", "Enabled", 1);
    CFG_U32 (out->ProfileCfg.HysteresisTicks, "Profile", "HysteresisTicks", 6);
    CFG_U32 (out->ProfileCfg.MinDwellMs,      "Profile", "MinDwellMs", 15000);
    CFG_U32 (out->ProfileCfg.EvalIntervalMs,  "Profile", "EvalIntervalMs", 2000);

    CFG_BOOL(out->FeatureMatrixCfg.Enabled,      "FeatureMatrix", "Enabled", 1);
    CFG_U32 (out->FeatureMatrixCfg.RecomputeMs,  "FeatureMatrix", "RecomputeMs", 15000);
    CFG_F64 (out->FeatureMatrixCfg.NegThreshold, "FeatureMatrix", "NegThreshold", -0.15);
    CFG_F64 (out->FeatureMatrixCfg.PosThreshold, "FeatureMatrix", "PosThreshold", 0.15);

    CFG_BOOL(out->PoolCfg.Enabled,     "Pool", "Enabled", 1);
    CFG_U32 (out->PoolCfg.SmallCount,  "Pool", "SmallCount", 4096);
    CFG_U32 (out->PoolCfg.MediumCount, "Pool", "MediumCount", 2048);
    CFG_U32 (out->PoolCfg.LargeCount,  "Pool", "LargeCount", 256);
        
    CFG_BOOL(out->Adaptive.AdaptiveKeepHistory,        "Adaptive", "AdaptiveKeepHistory",       1);
    CFG_U32 (out->Adaptive.AdaptiveHistoryLength,      "Adaptive", "AdaptiveHistoryLength",     60);

    /* ---------------- [RttTracker] ---------------- */
    CFG_BOOL(out->RttTracker.Enabled,                 "RttTracker", "Enabled",                1);
    CFG_U32 (out->RttTracker.HistorySize,             "RttTracker", "HistorySize",            60);
    CFG_U32 (out->RttTracker.Buckets,                 "RttTracker", "Buckets",                4096);
    CFG_U32 (out->RttTracker.MinSamplesForTrend,      "RttTracker", "MinSamplesForTrend",     10);
    CFG_BOOL(out->RttTracker.SpikeDetectionEnabled,   "RttTracker", "SpikeDetectionEnabled",  1);
    CFG_F64 (out->RttTracker.SpikeMultiplier,         "RttTracker", "SpikeMultiplier",        3.0);
    CFG_U32 (out->RttTracker.SpikeMinMs,              "RttTracker", "SpikeMinMs",             100);
    CFG_F64 (out->RttTracker.LossRateWindowPct,       "RttTracker", "LossRateWindowPct",      0.05);
    CFG_BOOL(out->RttTracker.ReorderDetectionEnabled, "RttTracker", "ReorderDetectionEnabled",1);
    CFG_U32 (out->RttTracker.ReorderWindowSeq,        "RttTracker", "ReorderWindowSeq",       32);
    CFG_F64 (out->RttTracker.AggregateEwmaAlpha,      "RttTracker", "AggregateEwmaAlpha",     0.01);
    CFG_F64 (out->RttTracker.JitterEwmaAlpha,         "RttTracker", "JitterEwmaAlpha",        0.125);
    CFG_F64 (out->RttTracker.VarianceEwmaAlpha,       "RttTracker", "VarianceEwmaAlpha",      0.25);
    CFG_BOOL(out->RttTracker.MinRttUpdateEnabled,     "RttTracker", "MinRttUpdateEnabled",    1);
    CFG_U32 (out->RttTracker.MaxRttClampMs,           "RttTracker", "MaxRttClampMs",          10000);
    CFG_U32 (out->RttTracker.CleanupIdleMs,           "RttTracker", "CleanupIdleMs",          300000);
    CFG_U32 (out->RttTracker.CleanupIntervalSec,      "RttTracker", "CleanupIntervalSec",     5);
    CFG_BOOL(out->RttTracker.PersistAcrossSessions,   "RttTracker", "PersistAcrossSessions",  0);
    CFG_U32 (out->RttTracker.SamplingRatePct,         "RttTracker", "SamplingRatePct",        100);
    CFG_BOOL(out->RttTracker.IncludeHandshakeRtt,     "RttTracker", "IncludeHandshakeRtt",    1);

    /* ---------------- [ProcessClassifier] ---------------- */
    CFG_BOOL(out->Process.Enabled,              "ProcessClassifier", "Enabled",              1);
    CFG_U32 (out->Process.RefreshIntervalMs,    "ProcessClassifier", "RefreshIntervalMs",    2000);
    CFG_U32 (out->Process.MaxTrackedProcesses,  "ProcessClassifier", "MaxTrackedProcesses",  512);
    CFG_U32 (out->Process.CacheTTLMs,           "ProcessClassifier", "CacheTTLMs",           2000);
    CFG_BOOL(out->Process.DetectGamesByPort,    "ProcessClassifier", "DetectGamesByPort",    1);
    CFG_BOOL(out->Process.DetectVoiceByPort,    "ProcessClassifier", "DetectVoiceByPort",    1);
    CFG_BOOL(out->Process.EnableSteamDetection, "ProcessClassifier", "EnableSteamDetection", 1);
    CFG_BOOL(out->Process.EnableEpicDetection,  "ProcessClassifier", "EnableEpicDetection",  1);
    CFG_BOOL(out->Process.EnableRiotDetection,  "ProcessClassifier", "EnableRiotDetection",  1);
    CFG_U32 (out->Process.GamePriority,         "ProcessClassifier", "GamePriority",         7);
    CFG_U32 (out->Process.VoicePriority,        "ProcessClassifier", "VoicePriority",        6);
    CFG_U32 (out->Process.StreamPriority,       "ProcessClassifier", "StreamPriority",       4);
    CFG_U32 (out->Process.VpnPriority,          "ProcessClassifier", "VpnPriority",          5);
    CFG_U32 (out->Process.DownloadPriority,     "ProcessClassifier", "DownloadPriority",     1);
    CFG_U32 (out->Process.UnknownPriority,      "ProcessClassifier", "UnknownPriority",      2);
    CFG_BOOL(out->Process.BoostGameThread,      "ProcessClassifier", "BoostGameThread",      0);
    CFG_BOOL(out->Process.LogUnknownProcesses,  "ProcessClassifier", "LogUnknownProcesses",  0);

    /* ---------------- [Deduplication] ---------------- */
    CFG_BOOL(out->Deduplication.Enabled,              "Deduplication", "Enabled",              1);
    CFG_U32 (out->Deduplication.WindowSize,           "Deduplication", "WindowSize",           128);
    CFG_U32 (out->Deduplication.MaxFlows,             "Deduplication", "MaxFlows",             2048);
    CFG_U32 (out->Deduplication.TTLMs,                "Deduplication", "TTLMs",                30000);
    CFG_BOOL(out->Deduplication.DropDuplicates,       "Deduplication", "DropDuplicates",       1);
    CFG_BOOL(out->Deduplication.TrackReorders,        "Deduplication", "TrackReorders",        1);
    CFG_F64 (out->Deduplication.WarnOnHighReorderPct, "Deduplication", "WarnOnHighReorderPct", 5.0);
    CFG_BOOL(out->Deduplication.AdaptiveWindow,       "Deduplication", "AdaptiveWindow",       1);
    CFG_U32 (out->Deduplication.MinWindowSize,        "Deduplication", "MinWindowSize",        32);
    CFG_U32 (out->Deduplication.MaxWindowSize,        "Deduplication", "MaxWindowSize",        512);

    /* ---------------- [AdaptiveFec] ---------------- */
    CFG_BOOL(out->AdaptiveFec.Enabled,              "AdaptiveFec", "Enabled",              1);
    CFG_U32 (out->AdaptiveFec.BaseRatio,            "AdaptiveFec", "BaseRatio",            5);
    CFG_U32 (out->AdaptiveFec.MinRatio,             "AdaptiveFec", "MinRatio",             1);
    CFG_U32 (out->AdaptiveFec.MaxRatio,             "AdaptiveFec", "MaxRatio",             50);
    CFG_F64 (out->AdaptiveFec.IncreaseOnLossPct,    "AdaptiveFec", "IncreaseOnLossPct",    2.0);
    CFG_F64 (out->AdaptiveFec.DecreaseOnCleanPct,   "AdaptiveFec", "DecreaseOnCleanPct",   10.0);
    CFG_F64 (out->AdaptiveFec.LossThresholdHigh,    "AdaptiveFec", "LossThresholdHigh",    5.0);
    CFG_F64 (out->AdaptiveFec.LossThresholdLow,     "AdaptiveFec", "LossThresholdLow",     0.5);
    CFG_F64 (out->AdaptiveFec.RttJitterThresholdMs, "AdaptiveFec", "RttJitterThresholdMs", 20.0);
    CFG_BOOL(out->AdaptiveFec.UseReedSolomon,       "AdaptiveFec", "UseReedSolomon",       0);
    CFG_U32 (out->AdaptiveFec.ParityGroupSize,      "AdaptiveFec", "ParityGroupSize",      8);
    CFG_U32 (out->AdaptiveFec.RecoveryWindowMs,     "AdaptiveFec", "RecoveryWindowMs",     200);
    CFG_BOOL(out->AdaptiveFec.EnableNack,           "AdaptiveFec", "EnableNack",           1);
    CFG_U32 (out->AdaptiveFec.NackTimeoutMs,        "AdaptiveFec", "NackTimeoutMs",        50);
    CFG_U32 (out->AdaptiveFec.MaxNackRetries,       "AdaptiveFec", "MaxNackRetries",       2);

    /* ---------------- [BbrPacer] ---------------- */
    CFG_BOOL(out->Bbr.Enabled,               "BbrPacer", "Enabled",               1);
    CFG_U32 (out->Bbr.Mode,                  "BbrPacer", "Mode",                  0);
    CFG_U32 (out->Bbr.ProbeRttIntervalMs,    "BbrPacer", "ProbeRttIntervalMs",    10000);
    CFG_U32 (out->Bbr.ProbeRttDurationMs,    "BbrPacer", "ProbeRttDurationMs",    200);
    CFG_U32 (out->Bbr.MinCwndPackets,        "BbrPacer", "MinCwndPackets",        4);
    CFG_U32 (out->Bbr.InitialCwndPackets,    "BbrPacer", "InitialCwndPackets",    10);
    CFG_U32 (out->Bbr.InitialBtlBwKbps,      "BbrPacer", "InitialBtlBwKbps",      1000);
    CFG_U32 (out->Bbr.MaxBtlBwMbps,          "BbrPacer", "MaxBtlBwMbps",          10000);
    CFG_U32 (out->Bbr.BtlbwWindowSec,        "BbrPacer", "BtlbwWindowSec",        10);
    CFG_U32 (out->Bbr.RtpropWindowSec,       "BbrPacer", "RtpropWindowSec",       10);
    CFG_F64 (out->Bbr.PacingGainStartup,     "BbrPacer", "PacingGainStartup",     2.89);
    CFG_F64 (out->Bbr.PacingGainDrain,       "BbrPacer", "PacingGainDrain",       0.35);
    CFG_F64 (out->Bbr.PacingGainProbeBw,     "BbrPacer", "PacingGainProbeBw",     1.25);
    CFG_F64 (out->Bbr.CwndGainProbeBw,       "BbrPacer", "CwndGainProbeBw",       2.0);
    CFG_F64 (out->Bbr.PacingGainProbeRtt,    "BbrPacer", "PacingGainProbeRtt",    1.0);
    CFG_F64 (out->Bbr.CwndGainProbeRtt,      "BbrPacer", "CwndGainProbeRtt",      1.0);
    CFG_BOOL(out->Bbr.EnableEcnReaction,     "BbrPacer", "EnableEcnReaction",     1);
    CFG_BOOL(out->Bbr.EnableLossReaction,    "BbrPacer", "EnableLossReaction",    1);
    CFG_U32 (out->Bbr.LossBackoffPct,        "BbrPacer", "LossBackoffPct",        30);
    CFG_U32 (out->Bbr.EcnBackoffPct,         "BbrPacer", "EcnBackoffPct",         20);
    CFG_BOOL(out->Bbr.UseMinRttFromTracker,  "BbrPacer", "UseMinRttFromTracker",  1);
    CFG_U32 (out->Bbr.SendQuantumBytes,      "BbrPacer", "SendQuantumBytes",      1500);
    CFG_U64 (out->Bbr.MinPacingRateBps,      "BbrPacer", "MinPacingRateBps",      100000ULL);
    CFG_U64 (out->Bbr.MaxPacingRateBps,      "BbrPacer", "MaxPacingRateBps",      10000000000ULL);
    CFG_BOOL(out->Bbr.EnablePacingBucket,    "BbrPacer", "EnablePacingBucket",    1);
    CFG_U32 (out->Bbr.BucketSizeMs,          "BbrPacer", "BucketSizeMs",          5);

    /* ---------------- [EcnEngine] ---------------- */
    CFG_BOOL(out->Ecn.Enabled,                "EcnEngine", "Enabled",                0);
    CFG_BOOL(out->Ecn.SetEctOnOutgoing,       "EcnEngine", "SetEctOnOutgoing",       0);
    CFG_BOOL(out->Ecn.ReactToCeMarks,         "EcnEngine", "ReactToCeMarks",         1);
    CFG_BOOL(out->Ecn.ReactToEct1,            "EcnEngine", "ReactToEct1",            1);
    CFG_F64 (out->Ecn.EchoThresholdPct,       "EcnEngine", "EchoThresholdPct",       5.0);
    CFG_U32 (out->Ecn.BackoffPct,             "EcnEngine", "BackoffPct",             30);
    CFG_U32 (out->Ecn.RecoveryPct,            "EcnEngine", "RecoveryPct",            10);
    CFG_U32 (out->Ecn.MinBackoffIntervalMs,   "EcnEngine", "MinBackoffIntervalMs",   100);
    CFG_U32 (out->Ecn.MaxBackoffPerSec,       "EcnEngine", "MaxBackoffPerSec",       5);
    CFG_BOOL(out->Ecn.LogEcnEvents,           "EcnEngine", "LogEcnEvents",           0);
    CFG_BOOL(out->Ecn.L4sEnabled,             "EcnEngine", "L4sEnabled",             0);
    CFG_U32 (out->Ecn.L4sDscpValue,           "EcnEngine", "L4sDscpValue",           45);
    CFG_U32 (out->Ecn.ClassicEcnDscp,         "EcnEngine", "ClassicEcnDscp",         46);
    CFG_U32 (out->Ecn.CeMarkAction,           "EcnEngine", "CeMarkAction",           0);
    CFG_BOOL(out->Ecn.IgnoreInternalEcn,      "EcnEngine", "IgnoreInternalEcn",      1);

    /* ---------------- [PerFlowQueue] ---------------- */
    CFG_BOOL(out->Queue.Enabled,                "PerFlowQueue", "Enabled",                1);
    CFG_U32 (out->Queue.MaxQueues,              "PerFlowQueue", "MaxQueues",              1024);
    CFG_STR (out->Queue.Algorithm,              "PerFlowQueue", "Algorithm",              "fq_codel");
    CFG_U32 (out->Queue.TargetDelayMs,          "PerFlowQueue", "TargetDelayMs",          5);
    CFG_U32 (out->Queue.IntervalMs,             "PerFlowQueue", "IntervalMs",             100);
    CFG_U32 (out->Queue.QuantumBytes,           "PerFlowQueue", "QuantumBytes",           1514);
    CFG_U32 (out->Queue.CeThresholdMs,          "PerFlowQueue", "CeThresholdMs",          3);
    CFG_U32 (out->Queue.DropBudget,             "PerFlowQueue", "DropBudget",             5);
    CFG_BOOL(out->Queue.UseEcnMarking,          "PerFlowQueue", "UseEcnMarking",          1);
    CFG_U32 (out->Queue.MaxQueueDepthPkts,      "PerFlowQueue", "MaxQueueDepthPkts",      64);
    CFG_U32 (out->Queue.MinQueueDepthPkts,      "PerFlowQueue", "MinQueueDepthPkts",      8);
    CFG_BOOL(out->Queue.AdaptiveQuantum,        "PerFlowQueue", "AdaptiveQuantum",        1);
    CFG_U32 (out->Queue.FlowHashBuckets,        "PerFlowQueue", "FlowHashBuckets",        4096);
    CFG_BOOL(out->Queue.ScheduleRoundRobin,     "PerFlowQueue", "ScheduleRoundRobin",     1);
    CFG_U32 (out->Queue.WeightGames,            "PerFlowQueue", "WeightGames",            8);
    CFG_U32 (out->Queue.WeightVoice,            "PerFlowQueue", "WeightVoice",            6);
    CFG_U32 (out->Queue.WeightStream,           "PerFlowQueue", "WeightStream",           2);
    CFG_U32 (out->Queue.WeightBulk,             "PerFlowQueue", "WeightBulk",             1);
    CFG_BOOL(out->Queue.EnableBurstAbsorption,  "PerFlowQueue", "EnableBurstAbsorption",  1);
    CFG_U32 (out->Queue.BurstAbsorbBytes,       "PerFlowQueue", "BurstAbsorbBytes",       8192);

    /* ---------------- [StatsEngine] ---------------- */
    CFG_BOOL(out->Stats.Enabled,               "StatsEngine", "Enabled",               1);
    CFG_U32 (out->Stats.SnapshotIntervalMs,    "StatsEngine", "SnapshotIntervalMs",    1000);
    CFG_BOOL(out->Stats.KeepHistory,           "StatsEngine", "KeepHistory",           1);
    CFG_U32 (out->Stats.HistoryLength,         "StatsEngine", "HistoryLength",         300);
    CFG_BOOL(out->Stats.PerFlowStats,          "StatsEngine", "PerFlowStats",          1);
    CFG_U32 (out->Stats.MaxFlowsStats,         "StatsEngine", "MaxFlowsStats",         256);
    CFG_BOOL(out->Stats.ExportJson,            "StatsEngine", "ExportJson",            1);
    CFG_BOOL(out->Stats.ExportCsv,             "StatsEngine", "ExportCsv",             0);
    CFG_BOOL(out->Stats.PersistToDisk,         "StatsEngine", "PersistToDisk",         0);
    CFG_STR (out->Stats.StatsFilePath,         "StatsEngine", "StatsFilePath",         "np_stats.json");
    CFG_BOOL(out->Stats.LogSlowFlows,          "StatsEngine", "LogSlowFlows",          1);
    CFG_U32 (out->Stats.SlowRttMs,             "StatsEngine", "SlowRttMs",             100);
    CFG_F64 (out->Stats.SlowLossPct,           "StatsEngine", "SlowLossPct",           2.0);
    CFG_BOOL(out->Stats.EnablePrometheus,      "StatsEngine", "EnablePrometheus",      0);
    CFG_U32 (out->Stats.PrometheusPort,        "StatsEngine", "PrometheusPort",        9100);
    CFG_BOOL(out->Stats.PushToWebhook,         "StatsEngine", "PushToWebhook",         0);
    CFG_STR (out->Stats.WebhookUrl,            "StatsEngine", "WebhookUrl",            "");


    /* ---------------- [CrossLayer] ---------------- */
    CFG_BOOL(out->CrossLayerCfg.Enabled,           "CrossLayer", "Enabled", 1);
    CFG_U32 (out->CrossLayerCfg.HistorySize,       "CrossLayer", "HistorySize", 64);
    CFG_F64 (out->CrossLayerCfg.RttQueueThreshold, "CrossLayer", "RttQueueThreshold", 0.5);
    CFG_F64 (out->CrossLayerCfg.RttPathThreshold,  "CrossLayer", "RttPathThreshold", 0.5);
    CFG_F64 (out->CrossLayerCfg.LossQueueThreshold,"CrossLayer", "LossQueueThreshold", 0.2);
    CFG_F64 (out->CrossLayerCfg.CpuRttThreshold,   "CrossLayer", "CpuRttThreshold", 0.6);
    CFG_U32 (out->CrossLayerCfg.QueueDepthHigh,    "CrossLayer", "QueueDepthHigh", 30);
    CFG_U32 (out->CrossLayerCfg.PathLatencyHighUs, "CrossLayer", "PathLatencyHighUs", 2000);
    CFG_U32 (out->CrossLayerCfg.LossHighPct100,    "CrossLayer", "LossHighPct100", 100);

    /* ---------------- [RsFec] ---------------- */
    CFG_BOOL(out->RsFecCfg.Enabled,            "RsFec", "Enabled", 0);
    CFG_U32 (out->RsFecCfg.DefaultK,           "RsFec", "DefaultK", 16);
    CFG_U32 (out->RsFecCfg.DefaultM,           "RsFec", "DefaultM", 2);
    CFG_U32 (out->RsFecCfg.MaxFlows,           "RsFec", "MaxFlows", 256);
    CFG_BOOL(out->RsFecCfg.AutoParityFromLoss, "RsFec", "AutoParityFromLoss", 1);
    CFG_F64 (out->RsFecCfg.LossLowPct,         "RsFec", "LossLowPct", 0.5);
    CFG_F64 (out->RsFecCfg.LossHighPct,        "RsFec", "LossHighPct", 5.0);

    /* ---------------- [CircuitBreaker] ---------------- */
    CFG_BOOL(out->CircuitBreakerCfg.Enabled,              "CircuitBreaker", "Enabled", 1);
    CFG_U32 (out->CircuitBreakerCfg.ElevatedThresholdPps, "CircuitBreaker", "ElevatedThresholdPps", 150000);
    CFG_U32 (out->CircuitBreakerCfg.HighThresholdPps,     "CircuitBreaker", "HighThresholdPps", 300000);
    CFG_U32 (out->CircuitBreakerCfg.CriticalThresholdPps, "CircuitBreaker", "CriticalThresholdPps", 600000);
    CFG_U32 (out->CircuitBreakerCfg.ElevatedCpuPct,       "CircuitBreaker", "ElevatedCpuPct", 60);
    CFG_U32 (out->CircuitBreakerCfg.HighCpuPct,           "CircuitBreaker", "HighCpuPct", 75);
    CFG_U32 (out->CircuitBreakerCfg.CriticalCpuPct,       "CircuitBreaker", "CriticalCpuPct", 90);
    CFG_U32 (out->CircuitBreakerCfg.HysteresisMs,         "CircuitBreaker", "HysteresisMs", 3000);

    /* ---------------- [Ablation] ---------------- */
    CFG_BOOL(out->AblationCfg.Enabled,            "Ablation", "Enabled", 0);
    CFG_U32 (out->AblationCfg.IntervalMs,         "Ablation", "IntervalMs", 60000);
    CFG_U32 (out->AblationCfg.AblationDurationMs, "Ablation", "AblationDurationMs", 10000);
    CFG_U32 (out->AblationCfg.MinSamples,         "Ablation", "MinSamples", 20);
    CFG_F64 (out->AblationCfg.BenefitThreshold,   "Ablation", "BenefitThreshold", 5.0);

    /* ---------------- [Dpc] ---------------- */
    CFG_BOOL(out->DpcCfg.Enabled,          "Dpc", "Enabled", 1);
    CFG_U32 (out->DpcCfg.SampleIntervalMs, "Dpc", "SampleIntervalMs", 1000);
    CFG_F64 (out->DpcCfg.WarnPct,          "Dpc", "WarnPct", 2.0);
    CFG_F64 (out->DpcCfg.HighPct,          "Dpc", "HighPct", 5.0);
    CFG_F64 (out->DpcCfg.CriticalPct,      "Dpc", "CriticalPct", 10.0);
    CFG_U32 (out->DpcCfg.HistorySize,      "Dpc", "HistorySize", 32);

    /* ---------------- [Pti] ---------------- */
    CFG_BOOL(out->PtiCfg.Enabled,        "Pti", "Enabled", 1);
    CFG_U32 (out->PtiCfg.SampleEvery,    "Pti", "SampleEvery", 16);
    CFG_U32 (out->PtiCfg.RingSamples,    "Pti", "RingSamples", 512);
    CFG_U32 (out->PtiCfg.HistBins,       "Pti", "HistBins", 64);
    CFG_BOOL(out->PtiCfg.LogBottleneck,  "Pti", "LogBottleneck", 1);
    CFG_U32 (out->PtiCfg.LogIntervalMs,  "Pti", "LogIntervalMs", 30000);

    /* ---------------- [CpuSteer] ---------------- */
    CFG_BOOL(out->CpuSteerCfg.Enabled,              "CpuSteer", "Enabled", 1);
    CFG_U64 (out->CpuSteerCfg.GamingMask,           "CpuSteer", "GamingMask", 0x3ULL);
    CFG_U64 (out->CpuSteerCfg.BulkMask,             "CpuSteer", "BulkMask", 0xCULL);
    CFG_U64 (out->CpuSteerCfg.BackgroundMask,       "CpuSteer", "BackgroundMask", 0xF0ULL);
    CFG_BOOL(out->CpuSteerCfg.AutoRecomputeFromDpc, "CpuSteer", "AutoRecomputeFromDpc", 1);

    /* ---------------- [Lockfree] ---------------- */
    CFG_BOOL(out->LockfreeCfg.Enabled,          "Lockfree", "Enabled", 1);
    CFG_U32 (out->LockfreeCfg.FreelistCapacity, "Lockfree", "FreelistCapacity", 512);


    /* ---------------- [Advanced] ---------------- */
    CFG_U32 (out->ConfigReloadIntervalMs, "Advanced", "ConfigReloadIntervalMs", 5000);
    CFG_U32 (out->LogLevel,               "Advanced", "LogLevel",               1);

    /* ---------------- [GameBubble] ---------------- */
    CFG_BOOL(out->GameBubble.Enabled, "GameBubble", "Enabled", 1);
    CFG_U32(out->GameBubble.L2TechniqueDisableMask, "GameBubble", "L2TechniqueDisableMask", 0u);
    CFG_U32(out->GameBubble.TechKalmanInboundMode, "GameBubble", "TechKalmanInboundMode", 0u);
    CFG_U32(out->GameBubble.TechKalmanOutboundMode, "GameBubble", "TechKalmanOutboundMode", 0u);
    CFG_U32(out->GameBubble.TechConformalInboundMode, "GameBubble", "TechConformalInboundMode", 0u);
    CFG_U32(out->GameBubble.TechConformalOutboundMode, "GameBubble", "TechConformalOutboundMode", 0u);
    CFG_U32(out->GameBubble.TechHazardInboundMode, "GameBubble", "TechHazardInboundMode", 0u);
    CFG_U32(out->GameBubble.TechHazardOutboundMode, "GameBubble", "TechHazardOutboundMode", 0u);
    CFG_U32(out->GameBubble.TechBocpdInboundMode, "GameBubble", "TechBocpdInboundMode", 0u);
    CFG_U32(out->GameBubble.TechBocpdOutboundMode, "GameBubble", "TechBocpdOutboundMode", 0u);
    CFG_U32(out->GameBubble.TechFixedShareInboundMode, "GameBubble", "TechFixedShareInboundMode", 0u);
    CFG_U32(out->GameBubble.TechFixedShareOutboundMode, "GameBubble", "TechFixedShareOutboundMode", 0u);
    CFG_U32(out->GameBubble.TechConditionalInboundMode, "GameBubble", "TechConditionalInboundMode", 0u);
    CFG_U32(out->GameBubble.TechConditionalOutboundMode, "GameBubble", "TechConditionalOutboundMode", 0u);
    CFG_BOOL(out->GameBubble.EnableRobustStatistics, "GameBubble", "EnableRobustStatistics", 0);
    CFG_BOOL(out->GameBubble.L3EnableRobustStatistics, "GameBubble", "L3EnableRobustStatistics", 0);
    CFG_BOOL(out->GameBubble.L3EnableBestExpertOverride, "GameBubble", "L3EnableBestExpertOverride", 0);
    CFG_BOOL(out->GameBubble.L3EnableCycleExpert, "GameBubble", "L3EnableCycleExpert", 0);
    CFG_BOOL(out->GameBubble.InboundL3UseFastFirst8Fallback, "GameBubble", "InboundL3UseFastFirst8Fallback", 0);
    CFG_BOOL(out->GameBubble.OutboundL3UseFastFirst8Fallback, "GameBubble", "OutboundL3UseFastFirst8Fallback", 0);
    CFG_U32(out->GameBubble.L3DeadlineSigmaKPermille, "GameBubble", "L3DeadlineSigmaKPermille", 0);
    CFG_U32(out->GameBubble.L3DeadlineCvReferencePermille, "GameBubble", "L3DeadlineCvReferencePermille", 88);
    CFG_U32(out->GameBubble.RobustStatisticsWindowSamples, "GameBubble", "RobustStatisticsWindowSamples", 9);
    CFG_U32(out->GameBubble.RobustOutlierMadMultiplierPermille, "GameBubble", "RobustOutlierMadMultiplierPermille", 3500);
    CFG_BOOL(out->GameBubble.EnableConfidenceLead, "GameBubble", "EnableConfidenceLead", 0);
    CFG_U32(out->GameBubble.ConfidenceLeadHysteresisTicks, "GameBubble", "ConfidenceLeadHysteresisTicks", 3);
    CFG_BOOL(out->GameBubble.EnableLongTimescalePrediction, "GameBubble", "EnableLongTimescalePrediction", 0);
    CFG_BOOL(out->GameBubble.L3EnableLongTimescaleExpert, "GameBubble", "L3EnableLongTimescaleExpert", 0);
    CFG_U32(out->GameBubble.LongTimescaleAlphaPermille, "GameBubble", "LongTimescaleAlphaPermille", 25);
    CFG_U32(out->GameBubble.LongTimescaleMinSamples, "GameBubble", "LongTimescaleMinSamples", 24);
    CFG_U32(out->GameBubble.LongTimescaleMaxWeightPermille, "GameBubble", "LongTimescaleMaxWeightPermille", 250);
    CFG_BOOL(out->GameBubble.EnablePhaseLockedPrediction, "GameBubble", "EnablePhaseLockedPrediction", 0);
    CFG_U32(out->GameBubble.PhasePllFrequencyAlphaPermille, "GameBubble", "PhasePllFrequencyAlphaPermille", 50);
    CFG_U32(out->GameBubble.PhasePllPhaseAlphaPermille, "GameBubble", "PhasePllPhaseAlphaPermille", 200);
    CFG_U32(out->GameBubble.PhasePllMaxCorrectionUs, "GameBubble", "PhasePllMaxCorrectionUs", 2000);
    CFG_U32(out->GameBubble.PhasePllMinSamples, "GameBubble", "PhasePllMinSamples", 24);
    CFG_BOOL(out->GameBubble.EnableBayesianEnsemble, "GameBubble", "EnableBayesianEnsemble", 0);
    CFG_BOOL(out->GameBubble.EnableBestOfEnsemble, "GameBubble", "EnableBestOfEnsemble", 0);
    CFG_BOOL(out->GameBubble.EnableConfidenceLeadTier0Fix, "GameBubble", "EnableConfidenceLeadTier0Fix", 0);
    CFG_BOOL(out->GameBubble.EnableLeadHardCeilingExt, "GameBubble", "EnableLeadHardCeilingExt", 0);
    CFG_U32(out->GameBubble.SpinLeadHardMaxUs, "GameBubble", "SpinLeadHardMaxUs", 0);
    CFG_U32(out->GameBubble.InboundSpinLeadHardMaxUs, "GameBubble", "InboundSpinLeadHardMaxUs", 0);
    CFG_U32(out->GameBubble.OutboundSpinLeadHardMaxUs, "GameBubble", "OutboundSpinLeadHardMaxUs", 0);
    CFG_U32(out->GameBubble.BayesianMinSamples, "GameBubble", "BayesianMinSamples", 24);
    CFG_U32(out->GameBubble.MaxModelSharePermille, "GameBubble", "MaxModelSharePermille", 1000);
    CFG_BOOL(out->GameBubble.EnableStableTickFallback, "GameBubble", "EnableStableTickFallback", 0);
    CFG_BOOL(out->GameBubble.EnableStableTickAnchor, "GameBubble", "EnableStableTickAnchor", 1);
    /* Keep explicit INI opt-in; absent key stays disabled until T2 acceptance. */
    if (!npcfg_key_present(path, "GameBubble", "EnableStableTickAnchor"))
        out->GameBubble.EnableStableTickAnchor = FALSE;
    CFG_BOOL(out->GameBubble.EnableSpinPollFeedback, "GameBubble", "EnableSpinPollFeedback", 0);
    CFG_U32(out->GameBubble.SpinPollFeedbackMinEpisodes, "GameBubble", "SpinPollFeedbackMinEpisodes", 8);
    CFG_U32(out->GameBubble.SpinPollFeedbackEmptyPollThreshold, "GameBubble", "SpinPollFeedbackEmptyPollThreshold", 64);
    CFG_U32(out->GameBubble.SpinPollFeedbackMaxBusyUs, "GameBubble", "SpinPollFeedbackMaxBusyUs", 2000);
    CFG_U32(out->GameBubble.SpinPollFeedbackAdjustStepUs, "GameBubble", "SpinPollFeedbackAdjustStepUs", 100);
    CFG_I32(out->GameBubble.SpinFbLeadFloorUs, "GameBubble", "SpinFbLeadFloorUs", -2000);
    CFG_U32(out->GameBubble.IntervalEwmaAlphaPermille,
            "GameBubble", "IntervalEwmaAlphaPermille", 125);
    CFG_U32(out->GameBubble.JitterEwmaAlphaPermille,
            "GameBubble", "JitterEwmaAlphaPermille", 125);
    CFG_U32(out->GameBubble.IdleResetMs,
            "GameBubble", "IdleResetMs", 2000);

    /* ============================================================ */
    /* ★★ NEW — Advanced latency reduction config load (10/10)      */
    /* ============================================================ */
    CFG_BOOL(out->GameBubble.EnableExecutionState,
             "GameBubble", "EnableExecutionState", 1);
    CFG_BOOL(out->GameBubble.EnableAdaptiveWindow,
             "GameBubble", "EnableAdaptiveWindow", 1);
    CFG_BOOL(out->GameBubble.EnableInbound, "GameBubble", "EnableInbound", 1);
    CFG_BOOL(out->GameBubble.EnableOutbound, "GameBubble", "EnableOutbound", 1);
    CFG_BOOL(out->GameBubble.EnableInboundSpinPoll,
             "GameBubble", "EnableInboundSpinPoll", 1);
    out->GameBubble.EnableInboundSpinPollWasSet =
        npcfg_key_present(path, "GameBubble", "EnableInboundSpinPoll");
    CFG_U32(out->GameBubble.InboundInfluencePercent, "GameBubble", "InboundInfluencePercent", 50);
    CFG_U32(out->GameBubble.OutboundInfluencePercent, "GameBubble", "OutboundInfluencePercent", 50);
    CFG_BOOL(out->GameBubble.EnableSpinPollApi,
             "GameBubble", "EnableSpinPollApi", 1);
    CFG_BOOL(out->GameBubble.EnableVirtualLock,
             "GameBubble", "EnableVirtualLock", 0);
    CFG_U32 (out->GameBubble.AdaptiveWindowMinUs,
             "GameBubble", "AdaptiveWindowMinUs", 1000);
    CFG_U32 (out->GameBubble.AdaptiveWindowMaxUs,
             "GameBubble", "AdaptiveWindowMaxUs", 20000);
    CFG_U32 (out->GameBubble.AdaptiveAdjustIntervalMs,
             "GameBubble", "AdaptiveAdjustIntervalMs", 5000);
    CFG_U32 (out->GameBubble.TickAdjustIntervalMs,
             "GameBubble", "TickAdjustIntervalMs", 1);
    CFG_U32 (out->GameBubble.AdaptiveTargetHitRatePct,
             "GameBubble", "AdaptiveTargetHitRatePct", 80);
    CFG_BOOL(out->GameBubble.EnablePredictiveTimer, "GameBubble", "EnablePredictiveTimer", 1);
    out->GameBubble.EnablePredictiveTimerWasSet =
        npcfg_key_present(path, "GameBubble", "EnablePredictiveTimer");
    CFG_U32(out->GameBubble.PreemptWindowUs, "GameBubble", "PreemptWindowUs", 4000);
    CFG_U32(out->GameBubble.PreemptMissTimeoutUs, "GameBubble", "PreemptMissTimeoutUs", 10000);
    CFG_U32(out->GameBubble.PreemptGraceMs, "GameBubble", "PreemptGraceMs", 100);
    CFG_U32(out->GameBubble.MinConfidencePct, "GameBubble", "MinConfidencePct", 50);
    CFG_U32(out->GameBubble.SpinPollLeadUs, "GameBubble", "SpinPollLeadUs", 500);
    CFG_U32(out->GameBubble.PredictionMinIntervalUs, "GameBubble", "PredictionMinIntervalUs", 500);
    CFG_U32(out->GameBubble.PredictionMaxIntervalUs, "GameBubble", "PredictionMaxIntervalUs", 2000000);
    CFG_U32(out->GameBubble.VarianceEwmaAlphaPermille, "GameBubble", "VarianceEwmaAlphaPermille", 125);
    CFG_U32(out->GameBubble.PredictionErrorEwmaAlphaPermille, "GameBubble", "PredictionErrorEwmaAlphaPermille", 200);
    CFG_U32(out->GameBubble.ArmJitterEwmaAlphaPermille, "GameBubble", "ArmJitterEwmaAlphaPermille", 100);
    CFG_U32(out->GameBubble.ConfidenceMinSamples, "GameBubble", "ConfidenceMinSamples", 3);
    CFG_U32(out->GameBubble.PredictionErrorMinSamples, "GameBubble", "PredictionErrorMinSamples", 2);
    CFG_U32(out->GameBubble.ConfidenceMinPredictionErrors, "GameBubble", "ConfidenceMinPredictionErrors", 4);
    CFG_U32(out->GameBubble.ConfidenceWindowThresholdPct, "GameBubble", "ConfidenceWindowThresholdPct", 70);
    CFG_U32(out->GameBubble.LowConfidenceWindowMultiplier, "GameBubble", "LowConfidenceWindowMultiplier", 2);
    CFG_U32(out->GameBubble.BurstIntervalThresholdUs, "GameBubble", "BurstIntervalThresholdUs", 2000);
    CFG_U32(out->GameBubble.BurstMinConsecutiveIntervals, "GameBubble", "BurstMinConsecutiveIntervals", 2);
    CFG_U32(out->GameBubble.AdaptiveMinObservations, "GameBubble", "AdaptiveMinObservations", 10);
    CFG_U32(out->GameBubble.AdaptiveIncreasePct, "GameBubble", "AdaptiveIncreasePct", 25);
    CFG_U32(out->GameBubble.AdaptiveDecreasePct, "GameBubble", "AdaptiveDecreasePct", 16);
    CFG_U32(out->GameBubble.AdaptiveDecreaseMarginPct, "GameBubble", "AdaptiveDecreaseMarginPct", 10);

    /* Additional GameBubble predictor and spin-poll controls. */
    CFG_U32(out->GameBubble.MinIntervalUs, "GameBubble", "MinIntervalUs", 500);
    CFG_U32(out->GameBubble.MaxIntervalUs, "GameBubble", "MaxIntervalUs", 200000);
    CFG_BOOL(out->GameBubble.EnableWilsonConfidenceCalibration, "GameBubble", "EnableWilsonConfidenceCalibration", 0);
    CFG_U32(out->GameBubble.CalibrationWilsonZPermille, "GameBubble", "CalibrationWilsonZPermille", 1960);
    CFG_U32(out->GameBubble.CalibrationWilsonMinEffectiveSamples, "GameBubble", "CalibrationWilsonMinEffectiveSamples", 8);
    CFG_BOOL(out->GameBubble.EnablePredictionErrorRecovery, "GameBubble", "EnablePredictionErrorRecovery", 0);
    CFG_U32(out->GameBubble.RecoveryWarmupSamples, "GameBubble", "RecoveryWarmupSamples", 8);
    CFG_U32(out->GameBubble.RecoveryErrorThresholdUs, "GameBubble", "RecoveryErrorThresholdUs", 2000);
    CFG_U32(out->GameBubble.RecoveryErrorTolerancePermille, "GameBubble", "RecoveryErrorTolerancePermille", 200);
    CFG_U32(out->GameBubble.RecoveryMaxConfidencePermille, "GameBubble", "RecoveryMaxConfidencePermille", 500);
    CFG_U32(out->GameBubble.SpinPollMaxIter, "GameBubble", "SpinPollMaxIter", 8000);
    CFG_U32(out->GameBubble.SpinPollMaxDurationUs, "GameBubble", "SpinPollMaxDurationUs", 0);
    CFG_U32(out->GameBubble.RttCompensationThresholdMs, "GameBubble", "RttCompensationThresholdMs", 30);
    CFG_BOOL(out->GameBubble.EnablePreciseTimerWake, "GameBubble", "EnablePreciseTimerWake", 0);
    CFG_U32(out->GameBubble.PreciseTimerLeadUs, "GameBubble", "PreciseTimerLeadUs", 800);
    CFG_U32(out->GameBubble.PreciseTimerMaxWaitMs, "GameBubble", "PreciseTimerMaxWaitMs", 50);
    CFG_BOOL(out->GameBubble.EnableLagPatternCorrelation, "GameBubble", "EnableLagPatternCorrelation", 0);
    CFG_U32(out->GameBubble.LagPatternMinPairs, "GameBubble", "LagPatternMinPairs", 16);
    CFG_U32(out->GameBubble.LagPatternMaxPairSkewUs, "GameBubble", "LagPatternMaxPairSkewUs", 5000);
    CFG_U32(out->GameBubble.LagPatternMinAbsCorrelationPermille, "GameBubble", "LagPatternMinAbsCorrelationPermille", 600);
    CFG_U32(out->GameBubble.LagPatternErrorAlphaPermille, "GameBubble", "LagPatternErrorAlphaPermille", 200);
    CFG_U32(out->GameBubble.LagPatternMaxWeightPermille, "GameBubble", "LagPatternMaxWeightPermille", 200);
    CFG_U32(out->GameBubble.LagPatternMinErrorImprovementPermille, "GameBubble", "LagPatternMinErrorImprovementPermille", 100);
    CFG_BOOL(out->GameBubble.EnableAr2Prediction, "GameBubble", "EnableAr2Prediction", 0);
    CFG_U32(out->GameBubble.Ar2AlphaPermille, "GameBubble", "Ar2AlphaPermille", 100);
    CFG_U32(out->GameBubble.Ar2MinSamples, "GameBubble", "Ar2MinSamples", 24);
    CFG_U32(out->GameBubble.Ar2MinErrorSamples, "GameBubble", "Ar2MinErrorSamples", 12);
    CFG_U32(out->GameBubble.Ar2MaxWeightPermille, "GameBubble", "Ar2MaxWeightPermille", 200);
    CFG_U32(out->GameBubble.Ar2MinErrorImprovementPermille, "GameBubble", "Ar2MinErrorImprovementPermille", 100);
    CFG_BOOL(out->GameBubble.EnableAdaptiveModelSelection, "GameBubble", "EnableAdaptiveModelSelection", 0);
    CFG_U32(out->GameBubble.ModelSelectionMinSamples, "GameBubble", "ModelSelectionMinSamples", 24);
    CFG_U32(out->GameBubble.ModelSelectionMinImprovementPermille, "GameBubble", "ModelSelectionMinImprovementPermille", 100);
    CFG_U32(out->GameBubble.ModelSelectionHysteresisSamples, "GameBubble", "ModelSelectionHysteresisSamples", 3);
    CFG_BOOL(out->GameBubble.EnableEnsembleDisagreementGuard, "GameBubble", "EnableEnsembleDisagreementGuard", 1);
    CFG_U32(out->GameBubble.EnsembleDisagreementMinModelSamples, "GameBubble", "EnsembleDisagreementMinModelSamples", 4);
    CFG_U32(out->GameBubble.EnsembleDisagreementMinSpreadPermille, "GameBubble", "EnsembleDisagreementMinSpreadPermille", 100);
    CFG_U32(out->GameBubble.EnsembleDisagreementPenaltyScalePermille, "GameBubble", "EnsembleDisagreementPenaltyScalePermille", 1250);
    CFG_U32(out->GameBubble.EnsembleDisagreementMaxPenaltyPermille, "GameBubble", "EnsembleDisagreementMaxPenaltyPermille", 500);
    CFG_BOOL(out->GameBubble.EnableSpinPollDiagnostics, "GameBubble", "EnableSpinPollDiagnostics", 0);
    CFG_BOOL(out->GameBubble.TrafficTraceEnabled, "GameBubble", "TrafficTraceEnabled", 0);
    CFG_STR(out->GameBubble.TrafficTraceDirectory, "GameBubble", "TrafficTraceDirectory", "");
    CFG_U32(out->GameBubble.PatternMemoryInboundMode, "GameBubble", "PatternMemoryInboundMode", 0);
    CFG_U32(out->GameBubble.PatternMemoryOutboundMode, "GameBubble", "PatternMemoryOutboundMode", 0);
    CFG_U32(out->GameBubble.PatternMemoryBlendMode, "GameBubble", "PatternMemoryBlendMode", 0);
    CFG_BOOL(out->GameBubble.PatternMemoryDriftGuard, "GameBubble", "PatternMemoryDriftGuard", 0);
    CFG_BOOL(out->GameBubble.PatternMemoryColdArm, "GameBubble", "PatternMemoryColdArm", 0);
    CFG_U32(out->GameBubble.PatternMemoryColdPackets, "GameBubble", "PatternMemoryColdPackets", 8);
    CFG_U32(out->GameBubble.PatternMemoryGapSplitUs, "GameBubble", "PatternMemoryGapSplitUs", 200000);
    CFG_U32(out->GameBubble.PatternMemoryMinBursts, "GameBubble", "PatternMemoryMinBursts", 5);
    CFG_U32(out->GameBubble.PatternMemoryMinSessions, "GameBubble", "PatternMemoryMinSessions", 2);
    CFG_U32(out->GameBubble.PatternMemoryMaxCvPermille, "GameBubble", "PatternMemoryMaxCvPermille", 500);
    CFG_U32(out->GameBubble.PatternMemoryDecayPermille, "GameBubble", "PatternMemoryDecayPermille", 900);
    CFG_U32(out->GameBubble.PatternMemoryTrainingIntervalSeconds, "GameBubble", "PatternMemoryTrainingIntervalSeconds", 600);
    CFG_U32(out->GameBubble.PatternMemoryTrainingTimeoutSeconds, "GameBubble", "PatternMemoryTrainingTimeoutSeconds", 300);
    CFG_STR(out->GameBubble.PatternMemoryDatabasePath, "GameBubble", "PatternMemoryDatabasePath", "");
    CFG_BOOL(out->GameBubble.EnableSpinPollCpuBudget, "GameBubble", "EnableSpinPollCpuBudget", 0);
    CFG_U32(out->GameBubble.SpinPollCpuBudgetUsPerWindow, "GameBubble", "SpinPollCpuBudgetUsPerWindow", 50000);
    CFG_U32(out->GameBubble.SpinPollCpuBudgetWindowMs, "GameBubble", "SpinPollCpuBudgetWindowMs", 1000);
    CFG_BOOL(out->GameBubble.EnableAdaptiveSpinPollDuration, "GameBubble", "EnableAdaptiveSpinPollDuration", 0);
    CFG_U32(out->GameBubble.SpinPollDurationMinUs, "GameBubble", "SpinPollDurationMinUs", 250);
    CFG_U32(out->GameBubble.SpinPollDurationMaxUs, "GameBubble", "SpinPollDurationMaxUs", 3000);
    CFG_U32(out->GameBubble.SpinPollDurationAdjustStepUs, "GameBubble", "SpinPollDurationAdjustStepUs", 250);
    CFG_U32(out->GameBubble.SpinPollDurationMinEpisodes, "GameBubble", "SpinPollDurationMinEpisodes", 8);
    CFG_BOOL(out->GameBubble.EnableInboundTailErrorLead, "GameBubble", "EnableInboundTailErrorLead", 1);
    CFG_BOOL(out->GameBubble.EnableOutboundTailErrorLead, "GameBubble", "EnableOutboundTailErrorLead", 1);
    CFG_U32(out->GameBubble.TailErrorLeadScalePermille, "GameBubble", "TailErrorLeadScalePermille", 250);
    CFG_U32(out->GameBubble.TailErrorLeadCapUs, "GameBubble", "TailErrorLeadCapUs", 1500);
    CFG_U32(out->GameBubble.TailErrorLeadWindowSamples, "GameBubble", "TailErrorLeadWindowSamples", 32);
    CFG_U32(out->GameBubble.TailErrorLeadPercentilePermille, "GameBubble", "TailErrorLeadPercentilePermille", 900);

    /* Directional keys fall back to legacy global values for old INI files. */
    CFG_U32(out->GameBubble.InboundPreemptWindowUs, "GameBubble", "InboundPreemptWindowUs", out->GameBubble.PreemptWindowUs);
    CFG_U32(out->GameBubble.OutboundPreemptWindowUs, "GameBubble", "OutboundPreemptWindowUs", out->GameBubble.PreemptWindowUs);
    CFG_U32(out->GameBubble.InboundAdaptiveWindowMinUs, "GameBubble", "InboundAdaptiveWindowMinUs", out->GameBubble.AdaptiveWindowMinUs);
    CFG_U32(out->GameBubble.InboundAdaptiveWindowMaxUs, "GameBubble", "InboundAdaptiveWindowMaxUs", out->GameBubble.AdaptiveWindowMaxUs);
    CFG_U32(out->GameBubble.InboundAdaptiveAdjustIntervalMs, "GameBubble", "InboundAdaptiveAdjustIntervalMs", out->GameBubble.AdaptiveAdjustIntervalMs);
    CFG_U32(out->GameBubble.InboundAdaptiveTargetHitRatePct, "GameBubble", "InboundAdaptiveTargetHitRatePct", out->GameBubble.AdaptiveTargetHitRatePct);
    CFG_U32(out->GameBubble.InboundAdaptiveMinObservations, "GameBubble", "InboundAdaptiveMinObservations", out->GameBubble.AdaptiveMinObservations);
    CFG_U32(out->GameBubble.InboundAdaptiveIncreasePct, "GameBubble", "InboundAdaptiveIncreasePct", out->GameBubble.AdaptiveIncreasePct);
    CFG_U32(out->GameBubble.InboundAdaptiveDecreasePct, "GameBubble", "InboundAdaptiveDecreasePct", out->GameBubble.AdaptiveDecreasePct);
    CFG_U32(out->GameBubble.InboundAdaptiveDecreaseMarginPct, "GameBubble", "InboundAdaptiveDecreaseMarginPct", out->GameBubble.AdaptiveDecreaseMarginPct);
    CFG_U32(out->GameBubble.OutboundAdaptiveWindowMinUs, "GameBubble", "OutboundAdaptiveWindowMinUs", out->GameBubble.AdaptiveWindowMinUs);
    CFG_U32(out->GameBubble.OutboundAdaptiveWindowMaxUs, "GameBubble", "OutboundAdaptiveWindowMaxUs", out->GameBubble.AdaptiveWindowMaxUs);
    CFG_U32(out->GameBubble.OutboundAdaptiveAdjustIntervalMs, "GameBubble", "OutboundAdaptiveAdjustIntervalMs", out->GameBubble.AdaptiveAdjustIntervalMs);
    CFG_U32(out->GameBubble.OutboundAdaptiveTargetHitRatePct, "GameBubble", "OutboundAdaptiveTargetHitRatePct", out->GameBubble.AdaptiveTargetHitRatePct);
    CFG_U32(out->GameBubble.OutboundAdaptiveMinObservations, "GameBubble", "OutboundAdaptiveMinObservations", out->GameBubble.AdaptiveMinObservations);
    CFG_U32(out->GameBubble.OutboundAdaptiveIncreasePct, "GameBubble", "OutboundAdaptiveIncreasePct", out->GameBubble.AdaptiveIncreasePct);
    CFG_U32(out->GameBubble.OutboundAdaptiveDecreasePct, "GameBubble", "OutboundAdaptiveDecreasePct", out->GameBubble.AdaptiveDecreasePct);
    CFG_U32(out->GameBubble.OutboundAdaptiveDecreaseMarginPct, "GameBubble", "OutboundAdaptiveDecreaseMarginPct", out->GameBubble.AdaptiveDecreaseMarginPct);
    CFG_U32(out->GameBubble.TimerResolutionMs, "GameBubble", "TimerResolutionMs", 1);
    CFG_U32(out->GameBubble.SpinPollMaxWaitMs, "GameBubble", "SpinPollMaxWaitMs", 100);
    CFG_U32(out->GameBubble.SpinEpisodeMaxUs, "GameBubble", "SpinEpisodeMaxUs", 0);
    CFG_U32(out->GameBubble.SpinEpisodePriority, "GameBubble", "SpinEpisodePriority", 0);
    CFG_BOOL(out->GameBubble.SpinUsefulDeferred, "GameBubble", "SpinUsefulDeferred", 1);
    CFG_U32(out->GameBubble.SpinMode, "GameBubble", "SpinMode", 0);

    /* ★★ Phase 3 — GameBubble extensions */
    CFG_BOOL(out->GameBubble.EnableHighRttCompensation,    "GameBubble", "EnableHighRttCompensation",    1);
    CFG_U32 (out->GameBubble.RttBaselineAlphaPermille,     "GameBubble", "RttBaselineAlphaPermille",     100);
    CFG_U32 (out->GameBubble.HighRttExtraWindowPermille,   "GameBubble", "HighRttExtraWindowPermille",   500);
    CFG_U32 (out->GameBubble.HighRttExtraLeadUs,           "GameBubble", "HighRttExtraLeadUs",           1500);
    CFG_U32 (out->GameBubble.HighRttEnterStreak,           "GameBubble", "HighRttEnterStreak",           3);
    CFG_U32 (out->GameBubble.HighRttExitStreak,            "GameBubble", "HighRttExitStreak",            6);
    CFG_U32 (out->GameBubble.HighRttHitRateLowPct,         "GameBubble", "HighRttHitRateLowPct",         60);
    CFG_U32 (out->GameBubble.HighRttHitRateHighPct,        "GameBubble", "HighRttHitRateHighPct",        75);
    CFG_U32 (out->GameBubble.HighRttAggPredErrThresholdUs, "GameBubble", "HighRttAggPredErrThresholdUs", 8000);

    CFG_BOOL(out->GameBubble.EnableNtTimerResolution,      "GameBubble", "EnableNtTimerResolution",      1);
    CFG_U32 (out->GameBubble.NtTimerResolution100ns,       "GameBubble", "NtTimerResolution100ns",       5000);


    CFG_BOOL(out->GameBubble.EnableOutboundSpinPoll,       "GameBubble", "EnableOutboundSpinPoll",       1);
    out->GameBubble.EnableOutboundSpinPollWasSet =
        npcfg_key_present(path, "GameBubble", "EnableOutboundSpinPoll");
    CFG_U32 (out->GameBubble.OutboundSpinLeadUs,           "GameBubble", "OutboundSpinLeadUs",           800);

    /* ★★ Round 4 — RTT-adaptive lead for high-ping PVP */
    CFG_BOOL(out->GameBubble.EnableRttAdaptiveLead, "GameBubble", "EnableRttAdaptiveLead", 0);
    CFG_U32 (out->GameBubble.PingEstimateMs,        "GameBubble", "PingEstimateMs",        0);
    CFG_U32 (out->GameBubble.RttLeadScalePermille,  "GameBubble", "RttLeadScalePermille",  150);
    CFG_U32 (out->GameBubble.RttLeadCapUs,          "GameBubble", "RttLeadCapUs",          25000);
    CFG_U32 (out->GameBubble.RttLeadFloorUs,        "GameBubble", "RttLeadFloorUs",        1500);
    CFG_U32 (out->GameBubble.TxLeadBoostUs,         "GameBubble", "TxLeadBoostUs",         0);

    CFG_BOOL(out->GameBubble.EnableJitterWindow,           "GameBubble", "EnableJitterWindow",           1);
    CFG_U32 (out->GameBubble.JitterWindowKPermille,        "GameBubble", "JitterWindowKPermille",        1500);
    CFG_U32 (out->GameBubble.JitterWindowFloorUs,          "GameBubble", "JitterWindowFloorUs",          1000);
    CFG_U32 (out->GameBubble.JitterWindowCeilingUs,        "GameBubble", "JitterWindowCeilingUs",        50000);

    CFG_U32 (out->GameBubble.ConfidenceHighThresholdPct,   "GameBubble", "ConfidenceHighThresholdPct",   85);
    CFG_U32 (out->GameBubble.ConfidenceMediumThresholdPct, "GameBubble", "ConfidenceMediumThresholdPct", 65);
    CFG_U32 (out->GameBubble.MediumConfidenceWindowMultPermille, "GameBubble", "MediumConfidenceWindowMultPermille", 1500);

    CFG_BOOL(out->GameBubble.EnableLagCorrelation,         "GameBubble", "EnableLagCorrelation",         1);
    CFG_U32 (out->GameBubble.LagEwmaAlphaPermille,         "GameBubble", "LagEwmaAlphaPermille",         200);
    CFG_BOOL(out->GameBubble.EnablePredictionCalibration,  "GameBubble", "EnablePredictionCalibration",  1);
    CFG_U32 (out->GameBubble.CalibrationMinSamples,        "GameBubble", "CalibrationMinSamples",        8);
    CFG_U32 (out->GameBubble.CalibrationToleranceFloorUs,  "GameBubble", "CalibrationToleranceFloorUs",  1000);
    CFG_U32 (out->GameBubble.CalibrationTolerancePermille, "GameBubble", "CalibrationTolerancePermille", 150);
    CFG_U32 (out->GameBubble.CalibrationEwmaAlphaPermille, "GameBubble", "CalibrationEwmaAlphaPermille", 200);
    CFG_BOOL(out->GameBubble.EnableChangePointDetection, "GameBubble", "EnableChangePointDetection", 1);
    /* IN remains a boolean selector. OUT supports 0=legacy, 1=reset-based,
     * 2=reset-based learning with burst/change-point-only scheduling. */
    CFG_U32 (out->GameBubble.InboundUseResetBasedModelLogic, "GameBubble", "InboundUseResetBasedModelLogic", 0);
    CFG_U32 (out->GameBubble.OutboundUseResetBasedModelLogic, "GameBubble", "OutboundUseResetBasedModelLogic", 0);
    CFG_U32 (out->GameBubble.ChangePointMinConsecutiveSamples, "GameBubble", "ChangePointMinConsecutiveSamples", 3);
    CFG_U32 (out->GameBubble.ChangePointRelativeThresholdPermille, "GameBubble", "ChangePointRelativeThresholdPermille", 250);
    CFG_U32 (out->GameBubble.ChangePointSigmaMultiplierPermille, "GameBubble", "ChangePointSigmaMultiplierPermille", 3000);
    CFG_U32 (out->GameBubble.ChangePointAbsoluteThresholdUs, "GameBubble", "ChangePointAbsoluteThresholdUs", 1000);
    CFG_U32 (out->GameBubble.FastEwmaAlphaFloorPermille, "GameBubble", "FastEwmaAlphaFloorPermille", 500);

    /* Directional predictor/calibration keys inherit legacy settings when absent. */
#define NPGB_LOAD_DIRECTION(P) do { \
    CFG_BOOL(out->GameBubble.P##EnablePredictionCalibration, "GameBubble", #P "EnablePredictionCalibration", out->GameBubble.EnablePredictionCalibration); \
    CFG_U32(out->GameBubble.P##PredictionAlphaPermille, "GameBubble", #P "PredictionAlphaPermille", out->GameBubble.IntervalEwmaAlphaPermille); \
    CFG_U32(out->GameBubble.P##TrendBetaPermille, "GameBubble", #P "TrendBetaPermille", out->GameBubble.JitterEwmaAlphaPermille); \
    CFG_U32(out->GameBubble.P##VarianceEwmaAlphaPermille, "GameBubble", #P "VarianceEwmaAlphaPermille", out->GameBubble.VarianceEwmaAlphaPermille); \
    CFG_U32(out->GameBubble.P##PredictionErrorEwmaAlphaPermille, "GameBubble", #P "PredictionErrorEwmaAlphaPermille", out->GameBubble.PredictionErrorEwmaAlphaPermille); \
    CFG_U32(out->GameBubble.P##FastEwmaAlphaFloorPermille, "GameBubble", #P "FastEwmaAlphaFloorPermille", out->GameBubble.FastEwmaAlphaFloorPermille); \
    CFG_U32(out->GameBubble.P##PredictionMinIntervalUs, "GameBubble", #P "PredictionMinIntervalUs", out->GameBubble.PredictionMinIntervalUs); \
    CFG_U32(out->GameBubble.P##PredictionMaxIntervalUs, "GameBubble", #P "PredictionMaxIntervalUs", out->GameBubble.PredictionMaxIntervalUs); \
    CFG_U32(out->GameBubble.P##PredictionErrorMinSamples, "GameBubble", #P "PredictionErrorMinSamples", out->GameBubble.PredictionErrorMinSamples); \
    CFG_U32(out->GameBubble.P##ConfidenceMinSamples, "GameBubble", #P "ConfidenceMinSamples", out->GameBubble.ConfidenceMinSamples); \
    CFG_U32(out->GameBubble.P##ConfidenceMinPredictionErrors, "GameBubble", #P "ConfidenceMinPredictionErrors", out->GameBubble.ConfidenceMinPredictionErrors); \
    CFG_U32(out->GameBubble.P##CalibrationMinSamples, "GameBubble", #P "CalibrationMinSamples", out->GameBubble.CalibrationMinSamples); \
    CFG_U32(out->GameBubble.P##CalibrationToleranceFloorUs, "GameBubble", #P "CalibrationToleranceFloorUs", out->GameBubble.CalibrationToleranceFloorUs); \
    CFG_U32(out->GameBubble.P##CalibrationTolerancePermille, "GameBubble", #P "CalibrationTolerancePermille", out->GameBubble.CalibrationTolerancePermille); \
    CFG_U32(out->GameBubble.P##CalibrationEwmaAlphaPermille, "GameBubble", #P "CalibrationEwmaAlphaPermille", out->GameBubble.CalibrationEwmaAlphaPermille); \
    CFG_BOOL(out->GameBubble.P##EnableChangePointDetection, "GameBubble", #P "EnableChangePointDetection", out->GameBubble.EnableChangePointDetection); \
    CFG_U32(out->GameBubble.P##ChangePointMinConsecutiveSamples, "GameBubble", #P "ChangePointMinConsecutiveSamples", out->GameBubble.ChangePointMinConsecutiveSamples); \
    CFG_U32(out->GameBubble.P##ChangePointRelativeThresholdPermille, "GameBubble", #P "ChangePointRelativeThresholdPermille", out->GameBubble.ChangePointRelativeThresholdPermille); \
    CFG_U32(out->GameBubble.P##ChangePointSigmaMultiplierPermille, "GameBubble", #P "ChangePointSigmaMultiplierPermille", out->GameBubble.ChangePointSigmaMultiplierPermille); \
    CFG_U32(out->GameBubble.P##ChangePointAbsoluteThresholdUs, "GameBubble", #P "ChangePointAbsoluteThresholdUs", out->GameBubble.ChangePointAbsoluteThresholdUs); \
} while (0)
    NPGB_LOAD_DIRECTION(Inbound);
    NPGB_LOAD_DIRECTION(Outbound);
#undef NPGB_LOAD_DIRECTION
    CFG_BOOL(out->GameBubble.InboundEnableJitterWindow, "GameBubble", "InboundEnableJitterWindow", out->GameBubble.EnableJitterWindow);
    CFG_U32(out->GameBubble.InboundJitterWindowKPermille, "GameBubble", "InboundJitterWindowKPermille", out->GameBubble.JitterWindowKPermille);
    CFG_U32(out->GameBubble.InboundJitterWindowFloorUs, "GameBubble", "InboundJitterWindowFloorUs", out->GameBubble.JitterWindowFloorUs);
    CFG_U32(out->GameBubble.InboundJitterWindowCeilingUs, "GameBubble", "InboundJitterWindowCeilingUs", out->GameBubble.JitterWindowCeilingUs);
    CFG_U32(out->GameBubble.InboundConfidenceHighThresholdPct, "GameBubble", "InboundConfidenceHighThresholdPct", out->GameBubble.ConfidenceHighThresholdPct);
    CFG_U32(out->GameBubble.InboundConfidenceMediumThresholdPct, "GameBubble", "InboundConfidenceMediumThresholdPct", out->GameBubble.ConfidenceMediumThresholdPct);
    CFG_U32(out->GameBubble.InboundMediumConfidenceWindowMultPermille, "GameBubble", "InboundMediumConfidenceWindowMultPermille", out->GameBubble.MediumConfidenceWindowMultPermille);
    CFG_U32(out->GameBubble.InboundConfidenceWindowThresholdPct, "GameBubble", "InboundConfidenceWindowThresholdPct", out->GameBubble.ConfidenceWindowThresholdPct);
    CFG_U32(out->GameBubble.InboundLowConfidenceWindowMultiplier, "GameBubble", "InboundLowConfidenceWindowMultiplier", out->GameBubble.LowConfidenceWindowMultiplier);
    CFG_BOOL(out->GameBubble.OutboundEnableJitterWindow, "GameBubble", "OutboundEnableJitterWindow", out->GameBubble.EnableJitterWindow);
    CFG_U32(out->GameBubble.OutboundJitterWindowKPermille, "GameBubble", "OutboundJitterWindowKPermille", out->GameBubble.JitterWindowKPermille);
    CFG_U32(out->GameBubble.OutboundJitterWindowFloorUs, "GameBubble", "OutboundJitterWindowFloorUs", out->GameBubble.JitterWindowFloorUs);
    CFG_U32(out->GameBubble.OutboundJitterWindowCeilingUs, "GameBubble", "OutboundJitterWindowCeilingUs", out->GameBubble.JitterWindowCeilingUs);
    CFG_U32(out->GameBubble.OutboundConfidenceHighThresholdPct, "GameBubble", "OutboundConfidenceHighThresholdPct", out->GameBubble.ConfidenceHighThresholdPct);
    CFG_U32(out->GameBubble.OutboundConfidenceMediumThresholdPct, "GameBubble", "OutboundConfidenceMediumThresholdPct", out->GameBubble.ConfidenceMediumThresholdPct);
    CFG_U32(out->GameBubble.OutboundMediumConfidenceWindowMultPermille, "GameBubble", "OutboundMediumConfidenceWindowMultPermille", out->GameBubble.MediumConfidenceWindowMultPermille);
    CFG_U32(out->GameBubble.OutboundConfidenceWindowThresholdPct, "GameBubble", "OutboundConfidenceWindowThresholdPct", out->GameBubble.ConfidenceWindowThresholdPct);
    CFG_U32(out->GameBubble.OutboundLowConfidenceWindowMultiplier, "GameBubble", "OutboundLowConfidenceWindowMultiplier", out->GameBubble.LowConfidenceWindowMultiplier);
    CFG_U32(out->GameBubble.InboundAdaptiveWindowMinUs, "GameBubble", "InboundAdaptiveWindowMinUs", out->GameBubble.AdaptiveWindowMinUs);
    CFG_U32(out->GameBubble.InboundAdaptiveWindowMaxUs, "GameBubble", "InboundAdaptiveWindowMaxUs", out->GameBubble.AdaptiveWindowMaxUs);
    CFG_U32(out->GameBubble.InboundAdaptiveAdjustIntervalMs, "GameBubble", "InboundAdaptiveAdjustIntervalMs", out->GameBubble.AdaptiveAdjustIntervalMs);
    CFG_U32(out->GameBubble.InboundAdaptiveTargetHitRatePct, "GameBubble", "InboundAdaptiveTargetHitRatePct", out->GameBubble.AdaptiveTargetHitRatePct);
    CFG_U32(out->GameBubble.InboundAdaptiveMinObservations, "GameBubble", "InboundAdaptiveMinObservations", out->GameBubble.AdaptiveMinObservations);
    CFG_U32(out->GameBubble.InboundAdaptiveIncreasePct, "GameBubble", "InboundAdaptiveIncreasePct", out->GameBubble.AdaptiveIncreasePct);
    CFG_U32(out->GameBubble.InboundAdaptiveDecreasePct, "GameBubble", "InboundAdaptiveDecreasePct", out->GameBubble.AdaptiveDecreasePct);
    CFG_U32(out->GameBubble.InboundAdaptiveDecreaseMarginPct, "GameBubble", "InboundAdaptiveDecreaseMarginPct", out->GameBubble.AdaptiveDecreaseMarginPct);
    CFG_U32(out->GameBubble.OutboundAdaptiveWindowMinUs, "GameBubble", "OutboundAdaptiveWindowMinUs", out->GameBubble.AdaptiveWindowMinUs);
    CFG_U32(out->GameBubble.OutboundAdaptiveWindowMaxUs, "GameBubble", "OutboundAdaptiveWindowMaxUs", out->GameBubble.AdaptiveWindowMaxUs);
    CFG_U32(out->GameBubble.OutboundAdaptiveAdjustIntervalMs, "GameBubble", "OutboundAdaptiveAdjustIntervalMs", out->GameBubble.AdaptiveAdjustIntervalMs);
    CFG_U32(out->GameBubble.OutboundAdaptiveTargetHitRatePct, "GameBubble", "OutboundAdaptiveTargetHitRatePct", out->GameBubble.AdaptiveTargetHitRatePct);
    CFG_U32(out->GameBubble.OutboundAdaptiveMinObservations, "GameBubble", "OutboundAdaptiveMinObservations", out->GameBubble.AdaptiveMinObservations);
    CFG_U32(out->GameBubble.OutboundAdaptiveIncreasePct, "GameBubble", "OutboundAdaptiveIncreasePct", out->GameBubble.AdaptiveIncreasePct);
    CFG_U32(out->GameBubble.OutboundAdaptiveDecreasePct, "GameBubble", "OutboundAdaptiveDecreasePct", out->GameBubble.AdaptiveDecreasePct);
    CFG_U32(out->GameBubble.OutboundAdaptiveDecreaseMarginPct, "GameBubble", "OutboundAdaptiveDecreaseMarginPct", out->GameBubble.AdaptiveDecreaseMarginPct);
    CFG_U32(out->GameBubble.InboundSpinLeadUs, "GameBubble", "InboundSpinLeadUs", out->GameBubble.SpinPollLeadUs);
    CFG_U32(out->GameBubble.InboundHighRttExtraLeadUs, "GameBubble", "InboundHighRttExtraLeadUs", out->GameBubble.HighRttExtraLeadUs);
    CFG_BOOL(out->GameBubble.InboundEnableRttAdaptiveLead, "GameBubble", "InboundEnableRttAdaptiveLead", out->GameBubble.EnableRttAdaptiveLead);
    CFG_U32(out->GameBubble.InboundRttLeadScalePermille, "GameBubble", "InboundRttLeadScalePermille", out->GameBubble.RttLeadScalePermille);
    CFG_U32(out->GameBubble.InboundRttLeadCapUs, "GameBubble", "InboundRttLeadCapUs", out->GameBubble.RttLeadCapUs);
    CFG_U32(out->GameBubble.InboundRttLeadFloorUs, "GameBubble", "InboundRttLeadFloorUs", out->GameBubble.RttLeadFloorUs);
    CFG_U32(out->GameBubble.OutboundHighRttExtraLeadUs, "GameBubble", "OutboundHighRttExtraLeadUs", out->GameBubble.HighRttExtraLeadUs);
    CFG_BOOL(out->GameBubble.OutboundEnableRttAdaptiveLead, "GameBubble", "OutboundEnableRttAdaptiveLead", out->GameBubble.EnableRttAdaptiveLead);
    CFG_U32(out->GameBubble.OutboundRttLeadScalePermille, "GameBubble", "OutboundRttLeadScalePermille", out->GameBubble.RttLeadScalePermille);
    CFG_U32(out->GameBubble.OutboundRttLeadCapUs, "GameBubble", "OutboundRttLeadCapUs", out->GameBubble.RttLeadCapUs);
    CFG_U32(out->GameBubble.OutboundRttLeadFloorUs, "GameBubble", "OutboundRttLeadFloorUs", out->GameBubble.RttLeadFloorUs);
    CFG_U32(out->GameBubble.InboundHighRttExtraWindowPermille, "GameBubble", "InboundHighRttExtraWindowPermille", out->GameBubble.HighRttExtraWindowPermille);
    CFG_U32(out->GameBubble.OutboundHighRttExtraWindowPermille, "GameBubble", "OutboundHighRttExtraWindowPermille", out->GameBubble.HighRttExtraWindowPermille);
    CFG_U32(out->GameBubble.InboundIdleResetMs, "GameBubble", "InboundIdleResetMs", out->GameBubble.IdleResetMs);
    CFG_U32(out->GameBubble.OutboundIdleResetMs, "GameBubble", "OutboundIdleResetMs", out->GameBubble.IdleResetMs);
    CFG_U32(out->GameBubble.InboundPreemptMissTimeoutUs, "GameBubble", "InboundPreemptMissTimeoutUs", out->GameBubble.PreemptMissTimeoutUs);
    CFG_U32(out->GameBubble.OutboundPreemptMissTimeoutUs, "GameBubble", "OutboundPreemptMissTimeoutUs", out->GameBubble.PreemptMissTimeoutUs);
    CFG_U32(out->GameBubble.InboundBurstIntervalThresholdUs, "GameBubble", "InboundBurstIntervalThresholdUs", out->GameBubble.BurstIntervalThresholdUs);
    CFG_U32(out->GameBubble.OutboundBurstIntervalThresholdUs, "GameBubble", "OutboundBurstIntervalThresholdUs", out->GameBubble.BurstIntervalThresholdUs);
    CFG_U32(out->GameBubble.InboundBurstMinConsecutiveIntervals, "GameBubble", "InboundBurstMinConsecutiveIntervals", out->GameBubble.BurstMinConsecutiveIntervals);
    CFG_U32(out->GameBubble.OutboundBurstMinConsecutiveIntervals, "GameBubble", "OutboundBurstMinConsecutiveIntervals", out->GameBubble.BurstMinConsecutiveIntervals);
    CFG_U32(out->GameBubble.InboundMinConfidencePct, "GameBubble", "InboundMinConfidencePct", out->GameBubble.MinConfidencePct);
    CFG_U32(out->GameBubble.OutboundMinConfidencePct, "GameBubble", "OutboundMinConfidencePct", out->GameBubble.MinConfidencePct);

    /* ❌ REMOVED: buggy block with 'c->Rtt' and 'c->Adaptive.Input' */

    return TRUE;
}

/* ============================================================ */
/* Validate                                                      */
/* ============================================================ */

BOOL WinDivertNpConfigValidate(WDNP_CONFIG *io)
{
    if (!io) return FALSE;
    if (io->GameBubble.ConfidenceLeadHysteresisTicks < 1)
        io->GameBubble.ConfidenceLeadHysteresisTicks = 1;
    if (io->GameBubble.ConfidenceLeadHysteresisTicks > 40)
        io->GameBubble.ConfidenceLeadHysteresisTicks = 40;
    io->GameBubble.EnableLongTimescalePrediction =
        io->GameBubble.EnableLongTimescalePrediction ? TRUE : FALSE;
    if (io->GameBubble.LongTimescaleAlphaPermille < 1)
        io->GameBubble.LongTimescaleAlphaPermille = 1;
    if (io->GameBubble.LongTimescaleAlphaPermille > 1000)
        io->GameBubble.LongTimescaleAlphaPermille = 1000;
    if (io->GameBubble.LongTimescaleMinSamples < 8)
        io->GameBubble.LongTimescaleMinSamples = 8;
    if (io->GameBubble.LongTimescaleMinSamples > 2000)
        io->GameBubble.LongTimescaleMinSamples = 2000;
    if (io->GameBubble.LongTimescaleMaxWeightPermille < 1)
        io->GameBubble.LongTimescaleMaxWeightPermille = 1;
    if (io->GameBubble.LongTimescaleMaxWeightPermille > 1000)
        io->GameBubble.LongTimescaleMaxWeightPermille = 1000;
    io->GameBubble.EnablePhaseLockedPrediction = io->GameBubble.EnablePhaseLockedPrediction ? TRUE : FALSE;
    if (io->GameBubble.PhasePllFrequencyAlphaPermille < 1) io->GameBubble.PhasePllFrequencyAlphaPermille = 1;
    if (io->GameBubble.PhasePllFrequencyAlphaPermille > 1000) io->GameBubble.PhasePllFrequencyAlphaPermille = 1000;
    if (io->GameBubble.PhasePllPhaseAlphaPermille < 1) io->GameBubble.PhasePllPhaseAlphaPermille = 1;
    if (io->GameBubble.PhasePllPhaseAlphaPermille > 1000) io->GameBubble.PhasePllPhaseAlphaPermille = 1000;
    if (io->GameBubble.PhasePllMaxCorrectionUs < 1) io->GameBubble.PhasePllMaxCorrectionUs = 1;
    if (io->GameBubble.PhasePllMaxCorrectionUs > 200000) io->GameBubble.PhasePllMaxCorrectionUs = 200000;
    if (io->GameBubble.PhasePllMinSamples < 8) io->GameBubble.PhasePllMinSamples = 8;
    if (io->GameBubble.PhasePllMinSamples > 2000) io->GameBubble.PhasePllMinSamples = 2000;
    io->GameBubble.EnableBayesianEnsemble = io->GameBubble.EnableBayesianEnsemble ? TRUE : FALSE;
    io->GameBubble.EnableBestOfEnsemble = io->GameBubble.EnableBestOfEnsemble ? TRUE : FALSE;
    io->GameBubble.EnableConfidenceLeadTier0Fix = io->GameBubble.EnableConfidenceLeadTier0Fix ? TRUE : FALSE;
    io->GameBubble.EnableLeadHardCeilingExt = io->GameBubble.EnableLeadHardCeilingExt ? TRUE : FALSE;
    if (io->GameBubble.SpinLeadHardMaxUs > 0 && io->GameBubble.SpinLeadHardMaxUs < 1000)
        io->GameBubble.SpinLeadHardMaxUs = 1000;
    if (io->GameBubble.SpinLeadHardMaxUs > 200000)
        io->GameBubble.SpinLeadHardMaxUs = 200000;
    if (io->GameBubble.InboundSpinLeadHardMaxUs > 0 && io->GameBubble.InboundSpinLeadHardMaxUs < 1000)
        io->GameBubble.InboundSpinLeadHardMaxUs = 1000;
    if (io->GameBubble.InboundSpinLeadHardMaxUs > 200000)
        io->GameBubble.InboundSpinLeadHardMaxUs = 200000;
    if (io->GameBubble.OutboundSpinLeadHardMaxUs > 0 && io->GameBubble.OutboundSpinLeadHardMaxUs < 1000)
        io->GameBubble.OutboundSpinLeadHardMaxUs = 1000;
    if (io->GameBubble.OutboundSpinLeadHardMaxUs > 200000)
        io->GameBubble.OutboundSpinLeadHardMaxUs = 200000;
    if (io->GameBubble.SpinLeadHardMaxUs > 20000 ||
        io->GameBubble.InboundSpinLeadHardMaxUs > 20000 ||
        io->GameBubble.OutboundSpinLeadHardMaxUs > 20000)
        OutputDebugStringA("[GameBubble] Spin lead hard ceiling exceeds 20ms; this can increase CPU use\\n");
    io->GameBubble.EnableStableTickFallback = io->GameBubble.EnableStableTickFallback ? TRUE : FALSE;
    io->GameBubble.EnableStableTickAnchor = io->GameBubble.EnableStableTickAnchor ? TRUE : FALSE;
    if (io->GameBubble.BayesianMinSamples < 8) io->GameBubble.BayesianMinSamples = 8;
    if (io->GameBubble.BayesianMinSamples > 2000) io->GameBubble.BayesianMinSamples = 2000;
    if (io->GameBubble.MaxModelSharePermille > 1000) io->GameBubble.MaxModelSharePermille = 1000;
    io->GameBubble.EnableSpinPollFeedback = io->GameBubble.EnableSpinPollFeedback ? TRUE : FALSE;
    if (io->GameBubble.SpinPollFeedbackMinEpisodes < 2) io->GameBubble.SpinPollFeedbackMinEpisodes = 2;
    if (io->GameBubble.SpinPollFeedbackMinEpisodes > 2000) io->GameBubble.SpinPollFeedbackMinEpisodes = 2000;
    if (io->GameBubble.SpinPollFeedbackEmptyPollThreshold > 200000) io->GameBubble.SpinPollFeedbackEmptyPollThreshold = 200000;
    if (io->GameBubble.SpinPollFeedbackMaxBusyUs < 100) io->GameBubble.SpinPollFeedbackMaxBusyUs = 100;
    if (io->GameBubble.SpinPollFeedbackMaxBusyUs > 200000) io->GameBubble.SpinPollFeedbackMaxBusyUs = 200000;
    if (io->GameBubble.SpinPollFeedbackAdjustStepUs < 1) io->GameBubble.SpinPollFeedbackAdjustStepUs = 1;
    if (io->GameBubble.SpinPollFeedbackAdjustStepUs > 1000) io->GameBubble.SpinPollFeedbackAdjustStepUs = 1000;
    if (io->GameBubble.SpinFbLeadFloorUs < -2000) io->GameBubble.SpinFbLeadFloorUs = -2000;
    if (io->GameBubble.SpinFbLeadFloorUs > 0) io->GameBubble.SpinFbLeadFloorUs = 0;
    if (io->GameBubble.RttLeadScalePermille > 2000) io->GameBubble.RttLeadScalePermille = 2000;
    if (io->GameBubble.RttLeadCapUs > 200000) io->GameBubble.RttLeadCapUs = 200000;
    if (io->GameBubble.RttLeadFloorUs > 200000) io->GameBubble.RttLeadFloorUs = 200000;
    if (io->GameBubble.IntervalEwmaAlphaPermille < 10) io->GameBubble.IntervalEwmaAlphaPermille = 10;
    if (io->GameBubble.IntervalEwmaAlphaPermille > 1000) io->GameBubble.IntervalEwmaAlphaPermille = 1000;
    if (io->GameBubble.JitterEwmaAlphaPermille < 10) io->GameBubble.JitterEwmaAlphaPermille = 10;
    if (io->GameBubble.JitterEwmaAlphaPermille > 1000) io->GameBubble.JitterEwmaAlphaPermille = 1000;
    if (io->GameBubble.IdleResetMs < 100) io->GameBubble.IdleResetMs = 100;
    if (io->GameBubble.IdleResetMs > 120000) io->GameBubble.IdleResetMs = 120000;
    /* ---------------- ConnectionCore ---------------- */
    if (io->ConnectionCore.UdpMaxFlows < 2) io->ConnectionCore.UdpMaxFlows = 2;
    if (io->ConnectionCore.UdpMaxFlows > 0x200000u) io->ConnectionCore.UdpMaxFlows = 0x200000u;
    if (io->ConnectionCore.UdpMaxFreeFlows > io->ConnectionCore.UdpMaxFlows)
        io->ConnectionCore.UdpMaxFreeFlows = io->ConnectionCore.UdpMaxFlows;
    if (io->ConnectionCore.UdpFlowTimeout == 0) io->ConnectionCore.UdpFlowTimeout = 60;
    if (io->ConnectionCore.UdpMaxUserPort == 0) io->ConnectionCore.UdpMaxUserPort = 65534;
    if (io->ConnectionCore.UdpBlockDurationSec == 0) io->ConnectionCore.UdpBlockDurationSec = 60;
    if (io->ConnectionCore.UdpMaxFlowsPerHost == 0) io->ConnectionCore.UdpMaxFlowsPerHost = 200;
    if (io->ConnectionCore.UdpFloodProtect > 1) io->ConnectionCore.UdpFloodProtect = 1;
    if (io->ConnectionCore.UdpFloodPps < 1000) io->ConnectionCore.UdpFloodPps = 1000;
    if (io->ConnectionCore.UdpFloodPps > 20000000) io->ConnectionCore.UdpFloodPps = 20000000;
    if (io->ConnectionCore.UdpFloodBps < 10000000ULL) io->ConnectionCore.UdpFloodBps = 10000000ULL;
    if (io->ConnectionCore.UdpConnectionRateLimit == 0) io->ConnectionCore.UdpConnectionRateLimit = 5000;

    /* ---------------- AckManager ---------------- */
    if (io->AckManager.UdpAckInterval == 0)  io->AckManager.UdpAckInterval = 1;
    if (io->AckManager.UdpAckTicks == 0)     io->AckManager.UdpAckTicks = 1;
    if (io->AckManager.UdpAckTimeoutMs == 0) io->AckManager.UdpAckTimeoutMs = 200;

    /* ---------------- Retransmission ---------------- */
    if (io->Retransmission.UdpRtoMin == 0) io->Retransmission.UdpRtoMin = 100;
    if (io->Retransmission.UdpRtoMax == 0) io->Retransmission.UdpRtoMax = 30000;
    if (io->Retransmission.UdpRtoMin > io->Retransmission.UdpRtoMax) {
        UINT16 t = io->Retransmission.UdpRtoMin;
        io->Retransmission.UdpRtoMin = (UINT16)io->Retransmission.UdpRtoMax;
        io->Retransmission.UdpRtoMax = t;
    }
    if (io->Retransmission.UdpInitialRto < io->Retransmission.UdpRtoMin)
        io->Retransmission.UdpInitialRto = io->Retransmission.UdpRtoMin;
    if ((UINT32)io->Retransmission.UdpInitialRto > io->Retransmission.UdpRtoMax)
        io->Retransmission.UdpInitialRto = (UINT16)io->Retransmission.UdpRtoMax;
    if (io->Retransmission.UdpDupAckThreshold == 0)
        io->Retransmission.UdpDupAckThreshold = 2;

    /* ---------------- PacketUtils ---------------- */
    if (io->PacketUtils.UdpMtu < 576)  io->PacketUtils.UdpMtu = 576;
    if (io->PacketUtils.UdpMtu > 9000) io->PacketUtils.UdpMtu = 9000;
    {
        UINT16 max_mss = (UINT16)(io->PacketUtils.UdpMtu - 28);
        if (io->PacketUtils.UdpMss == 0) io->PacketUtils.UdpMss = 1472;
        if (io->PacketUtils.UdpMss > max_mss) io->PacketUtils.UdpMss = max_mss;
    }
    if (io->PacketUtils.UdpDupAckThreshold == 0)
        io->PacketUtils.UdpDupAckThreshold = 2;

    /* ---------------- Congestion ---------------- */
    if (io->Congestion.UdpPacingAlgorithm[0] == '\0')
        npcfg_strcpy(io->Congestion.UdpPacingAlgorithm,
                     sizeof(io->Congestion.UdpPacingAlgorithm), "cubic");
    if (io->Congestion.UdpInitialBurst == 0) io->Congestion.UdpInitialBurst = 10;
    if (io->Congestion.UdpMaxSegmentSize == 0)
        io->Congestion.UdpMaxSegmentSize = io->PacketUtils.UdpMss;
    if (io->Congestion.UdpMaxSegmentSize > io->PacketUtils.UdpMss)
        io->Congestion.UdpMaxSegmentSize = io->PacketUtils.UdpMss;

    /* ---------------- CoreOnly ---------------- */
    if (io->CoreOnly.UdpBaseRttMs == 0) io->CoreOnly.UdpBaseRttMs = 30;
    if ((UINT32)io->CoreOnly.UdpBaseRttMs > io->Retransmission.UdpRtoMax)
        io->CoreOnly.UdpBaseRttMs = (UINT16)io->Retransmission.UdpRtoMax;
    if (io->CoreOnly.UdpDefaultDscp > 63) io->CoreOnly.UdpDefaultDscp = 0;
    /* UdpTtlOverride == 0 means preserve the packet's original TTL. */
    if (io->CoreOnly.UdpFecRedundancy > 100) io->CoreOnly.UdpFecRedundancy = 100;

    /* ============================================================ */
    /* ★ NEW SECTIONS — Validate                                    */
    /* ============================================================ */

    /* ---------------- Adaptive ---------------- */
    if (io->Adaptive.AdaptiveTickMs < 5)   io->Adaptive.AdaptiveTickMs = 5;
    if (io->Adaptive.AdaptiveTickMs > 200) io->Adaptive.AdaptiveTickMs = 200;
    if (io->Adaptive.AdaptiveJitterLowMs < 1.0) io->Adaptive.AdaptiveJitterLowMs = 1.0;
    if (io->Adaptive.AdaptiveJitterHighMs < io->Adaptive.AdaptiveJitterLowMs)
        io->Adaptive.AdaptiveJitterHighMs = io->Adaptive.AdaptiveJitterLowMs + 1.0;
    if (io->Adaptive.AdaptiveLossLowPct < 0.01)  io->Adaptive.AdaptiveLossLowPct = 0.01;
    if (io->Adaptive.AdaptiveLossHighPct < io->Adaptive.AdaptiveLossLowPct)
        io->Adaptive.AdaptiveLossHighPct = io->Adaptive.AdaptiveLossLowPct + 1.0;
    if (io->Adaptive.AdaptiveSpikeMultiplier < 1.5) io->Adaptive.AdaptiveSpikeMultiplier = 1.5;
    if (io->Adaptive.AdaptiveSpikeMultiplier > 20) io->Adaptive.AdaptiveSpikeMultiplier = 20;
    if (io->Adaptive.AdaptiveFecMinRatio < 1)   io->Adaptive.AdaptiveFecMinRatio = 1;
    if (io->Adaptive.AdaptiveFecMaxRatio < io->Adaptive.AdaptiveFecMinRatio)
        io->Adaptive.AdaptiveFecMaxRatio = io->Adaptive.AdaptiveFecMinRatio + 1;
    if (io->Adaptive.AdaptiveFecMaxRatio > 100) io->Adaptive.AdaptiveFecMaxRatio = 100;
    if (io->Adaptive.AdaptiveFecIncreaseFactor < 1.1) io->Adaptive.AdaptiveFecIncreaseFactor = 1.1;
    if (io->Adaptive.AdaptiveFecIncreaseFactor > 10) io->Adaptive.AdaptiveFecIncreaseFactor = 10;
    if (io->Adaptive.AdaptiveFecDecayPerSec < 0.5) io->Adaptive.AdaptiveFecDecayPerSec = 0.5;
    if (io->Adaptive.AdaptiveFecDecayPerSec > 1.0) io->Adaptive.AdaptiveFecDecayPerSec = 1.0;
    if (io->Adaptive.AdaptiveAckMinInterval < 1) io->Adaptive.AdaptiveAckMinInterval = 1;
    if (io->Adaptive.AdaptiveAckMaxInterval < io->Adaptive.AdaptiveAckMinInterval)
        io->Adaptive.AdaptiveAckMaxInterval = io->Adaptive.AdaptiveAckMinInterval;
    if (io->Adaptive.AdaptiveAckMaxInterval > 40) io->Adaptive.AdaptiveAckMaxInterval = 40;
    if (io->Adaptive.AdaptiveDscpInBadNet  > 63) io->Adaptive.AdaptiveDscpInBadNet  = 0;
    if (io->Adaptive.AdaptiveDscpInGoodNet > 63) io->Adaptive.AdaptiveDscpInGoodNet = 0;
    if (io->Adaptive.AdaptiveEcnBackoffPct < 5)  io->Adaptive.AdaptiveEcnBackoffPct = 5;
    if (io->Adaptive.AdaptiveEcnBackoffPct > 80) io->Adaptive.AdaptiveEcnBackoffPct = 80;
    if (io->Adaptive.AdaptiveEcnMarkThresholdPct < 0.1) io->Adaptive.AdaptiveEcnMarkThresholdPct = 0.1;
    if (io->Adaptive.AdaptiveEcnMarkThresholdPct > 50.0) io->Adaptive.AdaptiveEcnMarkThresholdPct = 50.0;
    if (io->Adaptive.AdaptiveAggressiveThreshold < 50)  io->Adaptive.AdaptiveAggressiveThreshold = 50;
    if (io->Adaptive.AdaptiveAggressiveThreshold > 100) io->Adaptive.AdaptiveAggressiveThreshold = 100;
    if (io->Adaptive.AdaptiveHistoryLength < 10)   io->Adaptive.AdaptiveHistoryLength = 10;
    if (io->Adaptive.AdaptiveHistoryLength > 2000) io->Adaptive.AdaptiveHistoryLength = 2000;

    /* ---------------- RttTracker ---------------- */
    if (io->RttTracker.HistorySize < 10)   io->RttTracker.HistorySize = 10;
    if (io->RttTracker.HistorySize > 2000) io->RttTracker.HistorySize = 2000;
    if (io->RttTracker.Buckets < 256)      io->RttTracker.Buckets = 256;
    if (io->RttTracker.Buckets > 131072)    io->RttTracker.Buckets = 131072;
    {
        UINT32 b = io->RttTracker.Buckets;
        if ((b & (b - 1)) != 0) io->RttTracker.Buckets = 4096;   /* power of two */
    }
    if (io->RttTracker.MinSamplesForTrend < 5)  io->RttTracker.MinSamplesForTrend = 5;
    if (io->RttTracker.MinSamplesForTrend > 200) io->RttTracker.MinSamplesForTrend = 200;
    if (io->RttTracker.SpikeMultiplier < 1.5) io->RttTracker.SpikeMultiplier = 1.5;
    if (io->RttTracker.SpikeMultiplier > 20) io->RttTracker.SpikeMultiplier = 20;
    if (io->RttTracker.SpikeMinMs < 50)   io->RttTracker.SpikeMinMs = 50;
    if (io->RttTracker.SpikeMinMs > 2000) io->RttTracker.SpikeMinMs = 2000;
    if (io->RttTracker.LossRateWindowPct < 0.001) io->RttTracker.LossRateWindowPct = 0.001;
    if (io->RttTracker.LossRateWindowPct > 1.0)   io->RttTracker.LossRateWindowPct = 1.0;
    if (io->RttTracker.ReorderWindowSeq < 8)   io->RttTracker.ReorderWindowSeq = 8;
    if (io->RttTracker.ReorderWindowSeq > 512) io->RttTracker.ReorderWindowSeq = 512;
    if (io->RttTracker.AggregateEwmaAlpha < 0.001) io->RttTracker.AggregateEwmaAlpha = 0.001;
    if (io->RttTracker.AggregateEwmaAlpha > 1.0)   io->RttTracker.AggregateEwmaAlpha = 1.0;
    if (io->RttTracker.JitterEwmaAlpha < 0.01) io->RttTracker.JitterEwmaAlpha = 0.01;
    if (io->RttTracker.JitterEwmaAlpha > 1.0)  io->RttTracker.JitterEwmaAlpha = 1.0;
    if (io->RttTracker.VarianceEwmaAlpha < 0.01) io->RttTracker.VarianceEwmaAlpha = 0.01;
    if (io->RttTracker.VarianceEwmaAlpha > 1.0)  io->RttTracker.VarianceEwmaAlpha = 1.0;
    if (io->RttTracker.MaxRttClampMs < 1000)   io->RttTracker.MaxRttClampMs = 1000;
    if (io->RttTracker.MaxRttClampMs > 120000)  io->RttTracker.MaxRttClampMs = 120000;
    if (io->RttTracker.CleanupIdleMs < 10000)  io->RttTracker.CleanupIdleMs = 10000;
    if (io->RttTracker.CleanupIdleMs > 7200000) io->RttTracker.CleanupIdleMs = 7200000;
    if (io->RttTracker.CleanupIntervalSec < 1)  io->RttTracker.CleanupIntervalSec = 1;
    if (io->RttTracker.CleanupIntervalSec > 120) io->RttTracker.CleanupIntervalSec = 120;
    if (io->RttTracker.SamplingRatePct < 1)   io->RttTracker.SamplingRatePct = 1;
    if (io->RttTracker.SamplingRatePct > 100) io->RttTracker.SamplingRatePct = 100;

    /* ---------------- ProcessClassifier ---------------- */
    if (io->Process.RefreshIntervalMs < 500)   io->Process.RefreshIntervalMs = 500;
    if (io->Process.RefreshIntervalMs > 60000) io->Process.RefreshIntervalMs = 60000;
    if (io->Process.MaxTrackedProcesses < 64)    io->Process.MaxTrackedProcesses = 64;
    if (io->Process.MaxTrackedProcesses > 8192)  io->Process.MaxTrackedProcesses = 8192;
    if (io->Process.CacheTTLMs < 500)   io->Process.CacheTTLMs = 500;
    if (io->Process.CacheTTLMs > 120000) io->Process.CacheTTLMs = 120000;
    if (io->Process.GamePriority     > 7) io->Process.GamePriority = 7;
    if (io->Process.VoicePriority    > 7) io->Process.VoicePriority = 7;
    if (io->Process.StreamPriority   > 7) io->Process.StreamPriority = 7;
    if (io->Process.VpnPriority      > 7) io->Process.VpnPriority = 7;
    if (io->Process.DownloadPriority > 7) io->Process.DownloadPriority = 7;
    if (io->Process.UnknownPriority  > 7) io->Process.UnknownPriority = 7;

    /* ---------------- Deduplication ---------------- */
    if (io->Deduplication.WindowSize < 16)    io->Deduplication.WindowSize = 16;
    if (io->Deduplication.WindowSize > 1024)   io->Deduplication.WindowSize = 1024;
    if (io->Deduplication.MaxFlows < 256)     io->Deduplication.MaxFlows = 256;
    if (io->Deduplication.MaxFlows > 32768)   io->Deduplication.MaxFlows = 32768;
    if (io->Deduplication.TTLMs < 1000)       io->Deduplication.TTLMs = 1000;
    if (io->Deduplication.TTLMs > 600000)     io->Deduplication.TTLMs = 600000;
    if (io->Deduplication.MinWindowSize < 8)  io->Deduplication.MinWindowSize = 8;
    if (io->Deduplication.MaxWindowSize < io->Deduplication.MinWindowSize)
        io->Deduplication.MaxWindowSize = io->Deduplication.MinWindowSize * 2;
    if (io->Deduplication.MaxWindowSize > 2048) io->Deduplication.MaxWindowSize = 2048;

    /* ---------------- AdaptiveFec ---------------- */
    if (io->AdaptiveFec.MinRatio < 1)  io->AdaptiveFec.MinRatio = 1;
    if (io->AdaptiveFec.MaxRatio < io->AdaptiveFec.MinRatio)
        io->AdaptiveFec.MaxRatio = io->AdaptiveFec.MinRatio + 1;
    if (io->AdaptiveFec.MaxRatio > 100) io->AdaptiveFec.MaxRatio = 100;
    if (io->AdaptiveFec.BaseRatio < io->AdaptiveFec.MinRatio) io->AdaptiveFec.BaseRatio = io->AdaptiveFec.MinRatio;
    if (io->AdaptiveFec.BaseRatio > io->AdaptiveFec.MaxRatio) io->AdaptiveFec.BaseRatio = io->AdaptiveFec.MaxRatio;
    if (io->AdaptiveFec.ParityGroupSize < 2)  io->AdaptiveFec.ParityGroupSize = 2;
    if (io->AdaptiveFec.ParityGroupSize > 32) io->AdaptiveFec.ParityGroupSize = 32;
    if (io->AdaptiveFec.NackTimeoutMs < 10)   io->AdaptiveFec.NackTimeoutMs = 10;
    if (io->AdaptiveFec.NackTimeoutMs > 1000)  io->AdaptiveFec.NackTimeoutMs = 1000;
    if (io->AdaptiveFec.MaxNackRetries > 20)  io->AdaptiveFec.MaxNackRetries = 20;

    /* ---------------- BbrPacer ---------------- */
    if (io->Bbr.ProbeRttIntervalMs < 1000)   io->Bbr.ProbeRttIntervalMs = 1000;
    if (io->Bbr.ProbeRttIntervalMs > 120000)  io->Bbr.ProbeRttIntervalMs = 120000;
    if (io->Bbr.ProbeRttDurationMs < 50)     io->Bbr.ProbeRttDurationMs = 50;
    if (io->Bbr.ProbeRttDurationMs > 2000)   io->Bbr.ProbeRttDurationMs = 2000;
    if (io->Bbr.MinCwndPackets < 2)          io->Bbr.MinCwndPackets = 2;
    if (io->Bbr.InitialCwndPackets < io->Bbr.MinCwndPackets)
        io->Bbr.InitialCwndPackets = io->Bbr.MinCwndPackets;
    if (io->Bbr.PacingGainStartup < 2.0) io->Bbr.PacingGainStartup = 2.0;
    if (io->Bbr.PacingGainStartup > 8) io->Bbr.PacingGainStartup = 8;
    if (io->Bbr.PacingGainDrain < 0.1)   io->Bbr.PacingGainDrain = 0.1;
    if (io->Bbr.PacingGainDrain > 1.0)   io->Bbr.PacingGainDrain = 1.0;
    if (io->Bbr.PacingGainProbeBw < 1.0) io->Bbr.PacingGainProbeBw = 1.0;
    if (io->Bbr.PacingGainProbeBw > 4) io->Bbr.PacingGainProbeBw = 4;
    if (io->Bbr.CwndGainProbeBw < 1.5)   io->Bbr.CwndGainProbeBw = 1.5;
    if (io->Bbr.CwndGainProbeBw > 6)   io->Bbr.CwndGainProbeBw = 6;
    if (io->Bbr.LossBackoffPct < 10) io->Bbr.LossBackoffPct = 10;
    if (io->Bbr.LossBackoffPct > 80) io->Bbr.LossBackoffPct = 80;
    if (io->Bbr.EcnBackoffPct < 5)   io->Bbr.EcnBackoffPct = 5;
    if (io->Bbr.EcnBackoffPct > 60)  io->Bbr.EcnBackoffPct = 60;
    if (io->Bbr.SendQuantumBytes < 500)   io->Bbr.SendQuantumBytes = 500;
    if (io->Bbr.SendQuantumBytes > 30000) io->Bbr.SendQuantumBytes = 30000;
    if (io->Bbr.MinPacingRateBps < 1000)  io->Bbr.MinPacingRateBps = 1000;
    if (io->Bbr.MaxPacingRateBps < io->Bbr.MinPacingRateBps)
        io->Bbr.MaxPacingRateBps = io->Bbr.MinPacingRateBps * 10;
    if (io->Bbr.BucketSizeMs < 1)  io->Bbr.BucketSizeMs = 1;
    if (io->Bbr.BucketSizeMs > 100) io->Bbr.BucketSizeMs = 100;

    /* ---------------- EcnEngine ---------------- */
    if (io->Ecn.EchoThresholdPct < 0.1)  io->Ecn.EchoThresholdPct = 0.1;
    if (io->Ecn.EchoThresholdPct > 50.0) io->Ecn.EchoThresholdPct = 50.0;
    if (io->Ecn.BackoffPct < 5)  io->Ecn.BackoffPct = 5;
    if (io->Ecn.BackoffPct > 80) io->Ecn.BackoffPct = 80;
    if (io->Ecn.RecoveryPct < 1)  io->Ecn.RecoveryPct = 1;
    if (io->Ecn.RecoveryPct > 50) io->Ecn.RecoveryPct = 50;
    if (io->Ecn.MinBackoffIntervalMs < 10)   io->Ecn.MinBackoffIntervalMs = 10;
    if (io->Ecn.MinBackoffIntervalMs > 2000) io->Ecn.MinBackoffIntervalMs = 2000;
    if (io->Ecn.MaxBackoffPerSec < 1)  io->Ecn.MaxBackoffPerSec = 1;
    if (io->Ecn.MaxBackoffPerSec > 100) io->Ecn.MaxBackoffPerSec = 100;
    if (io->Ecn.L4sDscpValue > 63)   io->Ecn.L4sDscpValue = 45;
    if (io->Ecn.ClassicEcnDscp > 63) io->Ecn.ClassicEcnDscp = 46;

    /* ---------------- PerFlowQueue ---------------- */
    if (io->Queue.MaxQueues < 64)    io->Queue.MaxQueues = 64;
    if (io->Queue.MaxQueues > 131072) io->Queue.MaxQueues = 131072;
    if (io->Queue.TargetDelayMs < 1)   io->Queue.TargetDelayMs = 1;
    if (io->Queue.TargetDelayMs > 200) io->Queue.TargetDelayMs = 200;
    if (io->Queue.IntervalMs < 10)   io->Queue.IntervalMs = 10;
    if (io->Queue.IntervalMs > 2000) io->Queue.IntervalMs = 2000;
    if (io->Queue.QuantumBytes < 500)   io->Queue.QuantumBytes = 500;
    if (io->Queue.QuantumBytes > 30000) io->Queue.QuantumBytes = 30000;
    if (io->Queue.MaxQueueDepthPkts < 8)   io->Queue.MaxQueueDepthPkts = 8;
    if (io->Queue.MaxQueueDepthPkts > 1024) io->Queue.MaxQueueDepthPkts = 1024;
    if (io->Queue.MinQueueDepthPkts < 2)   io->Queue.MinQueueDepthPkts = 2;
    if (io->Queue.MinQueueDepthPkts > io->Queue.MaxQueueDepthPkts)
        io->Queue.MinQueueDepthPkts = io->Queue.MaxQueueDepthPkts / 2;
    if (io->Queue.FlowHashBuckets < 256)   io->Queue.FlowHashBuckets = 256;
    if (io->Queue.FlowHashBuckets > 131072) io->Queue.FlowHashBuckets = 131072;
    {
        UINT32 b = io->Queue.FlowHashBuckets;
        if ((b & (b - 1)) != 0) io->Queue.FlowHashBuckets = 4096;
    }
    if (io->Queue.WeightGames  < 1) io->Queue.WeightGames  = 1;
    if (io->Queue.WeightGames  > 32) io->Queue.WeightGames  = 32;
    if (io->Queue.WeightVoice  < 1) io->Queue.WeightVoice  = 1;
    if (io->Queue.WeightVoice  > 32) io->Queue.WeightVoice  = 32;
    if (io->Queue.WeightStream < 1) io->Queue.WeightStream = 1;
    if (io->Queue.WeightStream > 32) io->Queue.WeightStream = 32;
    if (io->Queue.WeightBulk   < 1) io->Queue.WeightBulk   = 1;
    if (io->Queue.WeightBulk   > 32) io->Queue.WeightBulk   = 32;
    if (io->Queue.BurstAbsorbBytes < 1000)   io->Queue.BurstAbsorbBytes = 1000;
    if (io->Queue.BurstAbsorbBytes > 200000) io->Queue.BurstAbsorbBytes = 200000;

    /* ---------------- StatsEngine ---------------- */
    if (io->Stats.SnapshotIntervalMs < 100)    io->Stats.SnapshotIntervalMs = 100;
    if (io->Stats.SnapshotIntervalMs > 120000)  io->Stats.SnapshotIntervalMs = 120000;
    if (io->Stats.HistoryLength < 10)    io->Stats.HistoryLength = 10;
    if (io->Stats.HistoryLength > 7200)  io->Stats.HistoryLength = 7200;
    if (io->Stats.MaxFlowsStats < 10)    io->Stats.MaxFlowsStats = 10;
    if (io->Stats.MaxFlowsStats > 8192)  io->Stats.MaxFlowsStats = 8192;
    if (io->Stats.SlowRttMs < 50)   io->Stats.SlowRttMs = 50;
    if (io->Stats.SlowRttMs > 2000) io->Stats.SlowRttMs = 2000;
    if (io->Stats.SlowLossPct < 0.1)  io->Stats.SlowLossPct = 0.1;
    if (io->Stats.SlowLossPct > 50.0) io->Stats.SlowLossPct = 50.0;
    if (io->Stats.PrometheusPort < 1024)  io->Stats.PrometheusPort = 1024;
    if (io->Stats.PrometheusPort > 65535) io->Stats.PrometheusPort = 65535;
    if (io->Stats.StatsFilePath[0] == '\0')
        npcfg_strcpy(io->Stats.StatsFilePath,
                     sizeof(io->Stats.StatsFilePath), "np_stats.json");

    /* ---------------- Advanced ---------------- */
    if (io->ConfigReloadIntervalMs < 1000)   io->ConfigReloadIntervalMs = 1000;
    if (io->ConfigReloadIntervalMs > 1200000) io->ConfigReloadIntervalMs = 1200000;

    /* ============================================================ */
    /* ★★ Extended sections — Validate                              */
    /* ============================================================ */

    if (io->PathTrace.SlowThresholdUs < 1000)   io->PathTrace.SlowThresholdUs = 1000;
    if (io->PathTrace.SlowThresholdUs > 2000000) io->PathTrace.SlowThresholdUs = 2000000;
    if (io->PathTrace.DumpIntervalMs < 1000)    io->PathTrace.DumpIntervalMs = 1000;

    if (io->QueueResidence.SlowThresholdUs < 1000) io->QueueResidence.SlowThresholdUs = 1000;
    if (io->QueueResidence.RingSamples < 8)        io->QueueResidence.RingSamples = 8;
    if (io->QueueResidence.RingSamples > 512)      io->QueueResidence.RingSamples = 512;

    if (io->Bufferbloat.BaselineSamples < 16) io->Bufferbloat.BaselineSamples = 16;
    if (io->Bufferbloat.BaselineSamples > 512) io->Bufferbloat.BaselineSamples = 512;
    if (io->Bufferbloat.ExcessThreshold < 0.05) io->Bufferbloat.ExcessThreshold = 0.05;
    if (io->Bufferbloat.ExcessThreshold > 4)  io->Bufferbloat.ExcessThreshold = 4;

    if (io->ShaperCfg.SafetyMarginPct < 50) io->ShaperCfg.SafetyMarginPct = 50;
    if (io->ShaperCfg.SafetyMarginPct > 100) io->ShaperCfg.SafetyMarginPct = 100;

    if (io->PlpmtudCfg.BaseMtu < 576)  io->PlpmtudCfg.BaseMtu = 576;
    if (io->PlpmtudCfg.BaseMtu > 1500) io->PlpmtudCfg.BaseMtu = 1500;
    if (io->PlpmtudCfg.MaxMtu < io->PlpmtudCfg.BaseMtu)
        io->PlpmtudCfg.MaxMtu = io->PlpmtudCfg.BaseMtu;
    if (io->PlpmtudCfg.MaxMtu > 9000) io->PlpmtudCfg.MaxMtu = 9000;
    if (io->PlpmtudCfg.TunnelOverheadBytes > 200)
        io->PlpmtudCfg.TunnelOverheadBytes = 200;

    if (io->DeadlineCfg.DeadlineGamingMs < 5)   io->DeadlineCfg.DeadlineGamingMs = 5;
    if (io->DeadlineCfg.DeadlineRealtimeMs < 5) io->DeadlineCfg.DeadlineRealtimeMs = 5;
    if (io->DeadlineCfg.ExpireThresholdMs < 1)  io->DeadlineCfg.ExpireThresholdMs = 1;
    if (io->DeadlineCfg.ExpediteThresholdMs < io->DeadlineCfg.ExpireThresholdMs + 1)
        io->DeadlineCfg.ExpediteThresholdMs = io->DeadlineCfg.ExpireThresholdMs + 1;

    if (io->FairnessCfg.ThrottleThresholdPct < 100)
        io->FairnessCfg.ThrottleThresholdPct = 100;
    if (io->FairnessCfg.ThrottleThresholdPct > 1000)
        io->FairnessCfg.ThrottleThresholdPct = 1000;
    if (io->FairnessCfg.BoostThresholdPct < 5)
        io->FairnessCfg.BoostThresholdPct = 5;

    if (io->CadenceCfg.IntervalMinUs < 1000) io->CadenceCfg.IntervalMinUs = 1000;
    if (io->CadenceCfg.IntervalMaxUs < io->CadenceCfg.IntervalMinUs + 1000)
        io->CadenceCfg.IntervalMaxUs = io->CadenceCfg.IntervalMinUs + 1000;
    /* ★ NEW — Preemptive scheduling validation */
    if (io->CadenceCfg.PreemptWindowUs < 500)         io->CadenceCfg.PreemptWindowUs = 500;
    if (io->CadenceCfg.PreemptWindowUs > 40000)       io->CadenceCfg.PreemptWindowUs = 40000;
    if (io->CadenceCfg.PreemptHitToleranceUs < 200)   io->CadenceCfg.PreemptHitToleranceUs = 200;
    if (io->CadenceCfg.PreemptHitToleranceUs > 100000) io->CadenceCfg.PreemptHitToleranceUs = 100000;
    if (io->CadenceCfg.PreemptGraceMs < 10)           io->CadenceCfg.PreemptGraceMs = 10;
    if (io->CadenceCfg.PreemptGraceMs > 2000)         io->CadenceCfg.PreemptGraceMs = 2000;
    if (io->CadenceCfg.PreemptMissTimeoutUs < 1000)   io->CadenceCfg.PreemptMissTimeoutUs = 1000;
    if (io->CadenceCfg.PreemptMissTimeoutUs > 120000000) io->CadenceCfg.PreemptMissTimeoutUs = 120000000;

    if (io->PathAnomalyCfg.ZWarn < 1.0)      io->PathAnomalyCfg.ZWarn = 1.0;
    if (io->PathAnomalyCfg.ZAnomaly < io->PathAnomalyCfg.ZWarn)
        io->PathAnomalyCfg.ZAnomaly = io->PathAnomalyCfg.ZWarn + 0.5;
    if (io->PathAnomalyCfg.ZCritical < io->PathAnomalyCfg.ZAnomaly)
        io->PathAnomalyCfg.ZCritical = io->PathAnomalyCfg.ZAnomaly + 0.5;

    if (io->RollbackCfg.MinEvalMs < 500)   io->RollbackCfg.MinEvalMs = 500;
    if (io->RollbackCfg.MaxEvalMs < io->RollbackCfg.MinEvalMs * 2)
        io->RollbackCfg.MaxEvalMs = io->RollbackCfg.MinEvalMs * 2;

    if (io->ProfileCfg.HysteresisTicks < 2)  io->ProfileCfg.HysteresisTicks = 2;
    if (io->ProfileCfg.HysteresisTicks > 60) io->ProfileCfg.HysteresisTicks = 60;
    if (io->ProfileCfg.MinDwellMs < 3000)    io->ProfileCfg.MinDwellMs = 3000;

    if (io->PoolCfg.SmallCount < 256)   io->PoolCfg.SmallCount = 256;
    if (io->PoolCfg.MediumCount < 128)  io->PoolCfg.MediumCount = 128;
    if (io->PoolCfg.LargeCount < 16)    io->PoolCfg.LargeCount = 16;

    /* ---- CrossLayer ---- */
    if (io->CrossLayerCfg.HistorySize < 16)   io->CrossLayerCfg.HistorySize = 16;
    if (io->CrossLayerCfg.HistorySize > 1024)  io->CrossLayerCfg.HistorySize = 1024;
    if (io->CrossLayerCfg.RttQueueThreshold < -1.0) io->CrossLayerCfg.RttQueueThreshold = -1.0;
    if (io->CrossLayerCfg.RttQueueThreshold >  1.0) io->CrossLayerCfg.RttQueueThreshold =  1.0;
    if (io->CrossLayerCfg.RttPathThreshold < -1.0)  io->CrossLayerCfg.RttPathThreshold = -1.0;
    if (io->CrossLayerCfg.RttPathThreshold >  1.0)  io->CrossLayerCfg.RttPathThreshold =  1.0;
    if (io->CrossLayerCfg.LossQueueThreshold < -1.0) io->CrossLayerCfg.LossQueueThreshold = -1.0;
    if (io->CrossLayerCfg.LossQueueThreshold >  1.0) io->CrossLayerCfg.LossQueueThreshold =  1.0;
    if (io->CrossLayerCfg.CpuRttThreshold < -1.0)   io->CrossLayerCfg.CpuRttThreshold = -1.0;
    if (io->CrossLayerCfg.CpuRttThreshold >  1.0)   io->CrossLayerCfg.CpuRttThreshold =  1.0;

    /* ---- RS FEC ---- */
    if (io->RsFecCfg.DefaultK < 1)  io->RsFecCfg.DefaultK = 1;
    if (io->RsFecCfg.DefaultK > 32) io->RsFecCfg.DefaultK = 32;
    if (io->RsFecCfg.DefaultM < 1)  io->RsFecCfg.DefaultM = 1;
    if (io->RsFecCfg.DefaultM > 16) io->RsFecCfg.DefaultM = 16;
    if (io->RsFecCfg.MaxFlows < 16) io->RsFecCfg.MaxFlows = 16;
    if (io->RsFecCfg.MaxFlows > 512) io->RsFecCfg.MaxFlows = 512;
    if (io->RsFecCfg.LossLowPct < 0.01) io->RsFecCfg.LossLowPct = 0.01;
    if (io->RsFecCfg.LossHighPct < io->RsFecCfg.LossLowPct)
        io->RsFecCfg.LossHighPct = io->RsFecCfg.LossLowPct + 1.0;

    /* ---- Circuit Breaker ---- */
    if (io->CircuitBreakerCfg.ElevatedThresholdPps < 1000)
        io->CircuitBreakerCfg.ElevatedThresholdPps = 1000;
    if (io->CircuitBreakerCfg.HighThresholdPps < io->CircuitBreakerCfg.ElevatedThresholdPps)
        io->CircuitBreakerCfg.HighThresholdPps = io->CircuitBreakerCfg.ElevatedThresholdPps * 2;
    if (io->CircuitBreakerCfg.CriticalThresholdPps < io->CircuitBreakerCfg.HighThresholdPps)
        io->CircuitBreakerCfg.CriticalThresholdPps = io->CircuitBreakerCfg.HighThresholdPps * 2;
    if (io->CircuitBreakerCfg.ElevatedCpuPct < 30) io->CircuitBreakerCfg.ElevatedCpuPct = 30;
    if (io->CircuitBreakerCfg.ElevatedCpuPct > 90) io->CircuitBreakerCfg.ElevatedCpuPct = 90;
    if (io->CircuitBreakerCfg.HighCpuPct < io->CircuitBreakerCfg.ElevatedCpuPct + 5)
        io->CircuitBreakerCfg.HighCpuPct = io->CircuitBreakerCfg.ElevatedCpuPct + 5;
    if (io->CircuitBreakerCfg.HighCpuPct > 95) io->CircuitBreakerCfg.HighCpuPct = 95;
    if (io->CircuitBreakerCfg.CriticalCpuPct < io->CircuitBreakerCfg.HighCpuPct + 3)
        io->CircuitBreakerCfg.CriticalCpuPct = io->CircuitBreakerCfg.HighCpuPct + 3;
    if (io->CircuitBreakerCfg.CriticalCpuPct > 99) io->CircuitBreakerCfg.CriticalCpuPct = 99;
    if (io->CircuitBreakerCfg.HysteresisMs < 500) io->CircuitBreakerCfg.HysteresisMs = 500;
    if (io->CircuitBreakerCfg.HysteresisMs > 60000) io->CircuitBreakerCfg.HysteresisMs = 60000;

    /* ---- Ablation ---- */
    if (io->AblationCfg.IntervalMs < 10000)   io->AblationCfg.IntervalMs = 10000;
    if (io->AblationCfg.IntervalMs > 1200000)  io->AblationCfg.IntervalMs = 1200000;
    if (io->AblationCfg.AblationDurationMs < 2000)  io->AblationCfg.AblationDurationMs = 2000;
    if (io->AblationCfg.AblationDurationMs > 120000) io->AblationCfg.AblationDurationMs = 120000;
    if (io->AblationCfg.MinSamples < 5)  io->AblationCfg.MinSamples = 5;
    if (io->AblationCfg.MinSamples > 400) io->AblationCfg.MinSamples = 400;

    /* ---- DPC ---- */
    if (io->DpcCfg.SampleIntervalMs < 200)  io->DpcCfg.SampleIntervalMs = 200;
    if (io->DpcCfg.SampleIntervalMs > 20000) io->DpcCfg.SampleIntervalMs = 20000;
    if (io->DpcCfg.HistorySize < 8)   io->DpcCfg.HistorySize = 8;
    if (io->DpcCfg.HistorySize > 512) io->DpcCfg.HistorySize = 512;
    if (io->DpcCfg.WarnPct < 0.1)     io->DpcCfg.WarnPct = 0.1;
    if (io->DpcCfg.HighPct < io->DpcCfg.WarnPct + 0.5)
        io->DpcCfg.HighPct = io->DpcCfg.WarnPct + 0.5;
    if (io->DpcCfg.CriticalPct < io->DpcCfg.HighPct + 1.0)
        io->DpcCfg.CriticalPct = io->DpcCfg.HighPct + 1.0;

    /* ---- PTI ---- */
    if (io->PtiCfg.SampleEvery < 1)     io->PtiCfg.SampleEvery = 1;
    if (io->PtiCfg.SampleEvery > 2048)  io->PtiCfg.SampleEvery = 2048;
    if (io->PtiCfg.RingSamples < 64)    io->PtiCfg.RingSamples = 64;
    if (io->PtiCfg.RingSamples > 8192)  io->PtiCfg.RingSamples = 8192;
    if (io->PtiCfg.HistBins < 16)       io->PtiCfg.HistBins = 16;
    if (io->PtiCfg.HistBins > 512)      io->PtiCfg.HistBins = 512;
    if (io->PtiCfg.LogIntervalMs < 5000)  io->PtiCfg.LogIntervalMs = 5000;
    if (io->PtiCfg.LogIntervalMs > 600000) io->PtiCfg.LogIntervalMs = 600000;

    /* ---- CpuSteer ---- */
    if (io->CpuSteerCfg.GamingMask == 0)     io->CpuSteerCfg.GamingMask = 0x1ULL;
    if (io->CpuSteerCfg.BulkMask == 0)       io->CpuSteerCfg.BulkMask = 0x2ULL;
    if (io->CpuSteerCfg.BackgroundMask == 0) io->CpuSteerCfg.BackgroundMask = 0x4ULL;

    /* ---- Lockfree ---- */
    if (io->LockfreeCfg.FreelistCapacity < 64)   io->LockfreeCfg.FreelistCapacity = 64;
    if (io->LockfreeCfg.FreelistCapacity > 8192) io->LockfreeCfg.FreelistCapacity = 8192;

    /* ---- CakeNp ---- */
    if (io->CakeNpCfg.Enabled) {
        if (io->CakeNpCfg.MaxFlows == 0)  io->CakeNpCfg.MaxFlows  = WDNP_CAKE_DEFAULT_FLOWS;
        if (io->CakeNpCfg.MaxHosts == 0)  io->CakeNpCfg.MaxHosts  = WDNP_CAKE_DEFAULT_HOSTS;
        if (io->CakeNpCfg.MemLimitKb == 0) io->CakeNpCfg.MemLimitKb = WDNP_CAKE_DEFAULT_MEMLIMIT_KB;
        if (io->CakeNpCfg.CobaltTargetMs == 0) io->CakeNpCfg.CobaltTargetMs = WDNP_CAKE_COBALT_TARGET_MS;
        if (io->CakeNpCfg.CobaltIntervalMs == 0) io->CakeNpCfg.CobaltIntervalMs = WDNP_CAKE_COBALT_INTERVAL_MS;
        if (io->CakeNpCfg.MpuBytes == 0) io->CakeNpCfg.MpuBytes = 64;
        if (io->CakeNpCfg.BandwidthBps == 0 && !io->CakeNpCfg.AutoCalibrate) {
            io->CakeNpCfg.BandwidthBps = io->ShaperCfg.CapacityManualBps;
        }
    }

    /* GameBubble predictive timer validation */
    if (io->GameBubble.EnableRobustStatistics != FALSE) io->GameBubble.EnableRobustStatistics = TRUE;
    if (io->GameBubble.RobustStatisticsWindowSamples < 5) io->GameBubble.RobustStatisticsWindowSamples = 5;
    if (io->GameBubble.RobustStatisticsWindowSamples > 18) io->GameBubble.RobustStatisticsWindowSamples = 18;
    if (io->GameBubble.RobustOutlierMadMultiplierPermille < 1000) io->GameBubble.RobustOutlierMadMultiplierPermille = 1000;
    if (io->GameBubble.RobustOutlierMadMultiplierPermille > 20000) io->GameBubble.RobustOutlierMadMultiplierPermille = 20000;
    if (io->GameBubble.PreemptWindowUs < 1000) io->GameBubble.PreemptWindowUs = 1000;
    if (io->GameBubble.PreemptWindowUs > 40000) io->GameBubble.PreemptWindowUs = 40000;
    if (io->GameBubble.PreemptMissTimeoutUs < 1000) io->GameBubble.PreemptMissTimeoutUs = 1000;
    if (io->GameBubble.PreemptMissTimeoutUs > 2000000) io->GameBubble.PreemptMissTimeoutUs = 2000000;
    if (io->GameBubble.PreemptGraceMs < 10)
        io->GameBubble.PreemptGraceMs = 10;
    if (io->GameBubble.PreemptGraceMs > 2000)
        io->GameBubble.PreemptGraceMs = 2000;
    if (io->GameBubble.MinConfidencePct > 100)
        io->GameBubble.MinConfidencePct = 100;

    /* ============================================================ */
    /* ★★ NEW — Advanced latency reduction validation (10/10)       */
    /* ============================================================ */
    if (io->GameBubble.AdaptiveWindowMinUs < 500)
        io->GameBubble.AdaptiveWindowMinUs = 500;
    if (io->GameBubble.AdaptiveWindowMinUs > 100000)
        io->GameBubble.AdaptiveWindowMinUs = 100000;
    if (io->GameBubble.AdaptiveWindowMaxUs > 100000)
        io->GameBubble.AdaptiveWindowMaxUs = 100000;
    if (io->GameBubble.AdaptiveWindowMaxUs < io->GameBubble.AdaptiveWindowMinUs)
        io->GameBubble.AdaptiveWindowMaxUs = io->GameBubble.AdaptiveWindowMinUs + 1;
    if (io->GameBubble.AdaptiveAdjustIntervalMs < 1000)
        io->GameBubble.AdaptiveAdjustIntervalMs = 1000;
    if (io->GameBubble.AdaptiveAdjustIntervalMs > 120000)
        io->GameBubble.AdaptiveAdjustIntervalMs = 120000;
    if (io->GameBubble.TickAdjustIntervalMs < 1)
        io->GameBubble.TickAdjustIntervalMs = 1;
    if (io->GameBubble.TickAdjustIntervalMs > 2000)
        io->GameBubble.TickAdjustIntervalMs = 2000;
    if (io->GameBubble.AdaptiveTargetHitRatePct > 100)
        io->GameBubble.AdaptiveTargetHitRatePct = 100;
    if (io->GameBubble.SpinPollLeadUs < 100)
        io->GameBubble.SpinPollLeadUs = 100;
    if (io->GameBubble.SpinPollLeadUs > 12000) io->GameBubble.SpinPollLeadUs = 12000;
    if (io->GameBubble.PredictionMinIntervalUs < 100) io->GameBubble.PredictionMinIntervalUs = 100;
    if (io->GameBubble.PredictionMinIntervalUs > 2000000) io->GameBubble.PredictionMinIntervalUs = 2000000;
    if (io->GameBubble.PredictionMaxIntervalUs < io->GameBubble.PredictionMinIntervalUs)
        io->GameBubble.PredictionMaxIntervalUs = io->GameBubble.PredictionMinIntervalUs;
    if (io->GameBubble.PredictionMaxIntervalUs > 20000000) io->GameBubble.PredictionMaxIntervalUs = 20000000;
    if (io->GameBubble.VarianceEwmaAlphaPermille < 1) io->GameBubble.VarianceEwmaAlphaPermille = 1;
    if (io->GameBubble.VarianceEwmaAlphaPermille > 1000) io->GameBubble.VarianceEwmaAlphaPermille = 1000;
    if (io->GameBubble.PredictionErrorEwmaAlphaPermille < 1) io->GameBubble.PredictionErrorEwmaAlphaPermille = 1;
    if (io->GameBubble.PredictionErrorEwmaAlphaPermille > 1000) io->GameBubble.PredictionErrorEwmaAlphaPermille = 1000;
    if (io->GameBubble.ArmJitterEwmaAlphaPermille < 1) io->GameBubble.ArmJitterEwmaAlphaPermille = 1;
    if (io->GameBubble.ArmJitterEwmaAlphaPermille > 1000) io->GameBubble.ArmJitterEwmaAlphaPermille = 1000;
    if (io->GameBubble.ConfidenceMinSamples < 2) io->GameBubble.ConfidenceMinSamples = 2;
    if (io->GameBubble.ConfidenceMinSamples > 2000) io->GameBubble.ConfidenceMinSamples = 2000;
    if (io->GameBubble.PredictionErrorMinSamples < 1) io->GameBubble.PredictionErrorMinSamples = 1;
    if (io->GameBubble.PredictionErrorMinSamples > 2000) io->GameBubble.PredictionErrorMinSamples = 2000;
    if (io->GameBubble.ConfidenceMinPredictionErrors < 1) io->GameBubble.ConfidenceMinPredictionErrors = 1;
    if (io->GameBubble.ConfidenceMinPredictionErrors > 2000) io->GameBubble.ConfidenceMinPredictionErrors = 2000;
    if (io->GameBubble.EnablePredictionCalibration != FALSE)
        io->GameBubble.EnablePredictionCalibration = TRUE;
    if (io->GameBubble.CalibrationMinSamples < 2)
        io->GameBubble.CalibrationMinSamples = 2;
    if (io->GameBubble.CalibrationMinSamples > 2000)
        io->GameBubble.CalibrationMinSamples = 2000;
    if (io->GameBubble.CalibrationToleranceFloorUs < 50)
        io->GameBubble.CalibrationToleranceFloorUs = 50;
    if (io->GameBubble.CalibrationToleranceFloorUs > 100000)
        io->GameBubble.CalibrationToleranceFloorUs = 100000;
    if (io->GameBubble.CalibrationTolerancePermille < 1)
        io->GameBubble.CalibrationTolerancePermille = 1;
    if (io->GameBubble.CalibrationTolerancePermille > 1000)
        io->GameBubble.CalibrationTolerancePermille = 1000;
    if (io->GameBubble.CalibrationEwmaAlphaPermille < 1)
        io->GameBubble.CalibrationEwmaAlphaPermille = 1;
    if (io->GameBubble.CalibrationEwmaAlphaPermille > 1000)
        io->GameBubble.CalibrationEwmaAlphaPermille = 1000;
    if (io->GameBubble.EnableChangePointDetection != FALSE)
        io->GameBubble.EnableChangePointDetection = TRUE;
    if (io->GameBubble.ChangePointMinConsecutiveSamples < 3)
        io->GameBubble.ChangePointMinConsecutiveSamples = 3;
    if (io->GameBubble.ChangePointMinConsecutiveSamples > 64)
        io->GameBubble.ChangePointMinConsecutiveSamples = 64;
    if (io->GameBubble.ChangePointRelativeThresholdPermille < 1)
        io->GameBubble.ChangePointRelativeThresholdPermille = 1;
    if (io->GameBubble.ChangePointRelativeThresholdPermille > 2000)
        io->GameBubble.ChangePointRelativeThresholdPermille = 2000;
    if (io->GameBubble.ChangePointSigmaMultiplierPermille < 1000)
        io->GameBubble.ChangePointSigmaMultiplierPermille = 1000;
    if (io->GameBubble.ChangePointSigmaMultiplierPermille > 20000)
        io->GameBubble.ChangePointSigmaMultiplierPermille = 20000;
    if (io->GameBubble.ChangePointAbsoluteThresholdUs < 50)
        io->GameBubble.ChangePointAbsoluteThresholdUs = 50;
    if (io->GameBubble.ChangePointAbsoluteThresholdUs > 100000)
        io->GameBubble.ChangePointAbsoluteThresholdUs = 100000;
    if (io->GameBubble.FastEwmaAlphaFloorPermille < 1)
        io->GameBubble.FastEwmaAlphaFloorPermille = 1;
    if (io->GameBubble.FastEwmaAlphaFloorPermille > 1000)
        io->GameBubble.FastEwmaAlphaFloorPermille = 1000;
    if (io->GameBubble.ConfidenceWindowThresholdPct > 100) io->GameBubble.ConfidenceWindowThresholdPct = 100;
    if (io->GameBubble.LowConfidenceWindowMultiplier < 1) io->GameBubble.LowConfidenceWindowMultiplier = 1;
    if (io->GameBubble.LowConfidenceWindowMultiplier > 16) io->GameBubble.LowConfidenceWindowMultiplier = 16;
    if (io->GameBubble.BurstIntervalThresholdUs < 100) io->GameBubble.BurstIntervalThresholdUs = 100;
    if (io->GameBubble.BurstIntervalThresholdUs > 200000) io->GameBubble.BurstIntervalThresholdUs = 200000;
    if (io->GameBubble.BurstMinConsecutiveIntervals < 1) io->GameBubble.BurstMinConsecutiveIntervals = 1;
    if (io->GameBubble.BurstMinConsecutiveIntervals > 32) io->GameBubble.BurstMinConsecutiveIntervals = 32;
    if (io->GameBubble.AdaptiveMinObservations < 1) io->GameBubble.AdaptiveMinObservations = 1;
    if (io->GameBubble.AdaptiveMinObservations > 20000) io->GameBubble.AdaptiveMinObservations = 20000;
    if (io->GameBubble.AdaptiveIncreasePct < 1) io->GameBubble.AdaptiveIncreasePct = 1;
    if (io->GameBubble.AdaptiveIncreasePct > 100) io->GameBubble.AdaptiveIncreasePct = 100;
    if (io->GameBubble.AdaptiveDecreasePct < 1) io->GameBubble.AdaptiveDecreasePct = 1;
    if (io->GameBubble.AdaptiveDecreasePct > 100) io->GameBubble.AdaptiveDecreasePct = 100;
    if (io->GameBubble.AdaptiveDecreaseMarginPct > 100) io->GameBubble.AdaptiveDecreaseMarginPct = 100;
    if (io->GameBubble.TimerResolutionMs < 1) io->GameBubble.TimerResolutionMs = 1;
    if (io->GameBubble.TimerResolutionMs > 15) io->GameBubble.TimerResolutionMs = 15;
    if (io->GameBubble.SpinPollMaxWaitMs < 1) io->GameBubble.SpinPollMaxWaitMs = 1;
    if (io->GameBubble.SpinPollMaxWaitMs > 2000) io->GameBubble.SpinPollMaxWaitMs = 2000;
    if (io->GameBubble.SpinEpisodePriority < -15) io->GameBubble.SpinEpisodePriority = -15;
    if (io->GameBubble.SpinEpisodePriority > 15) io->GameBubble.SpinEpisodePriority = 15;

    /* Directional controls: validate independently; never merge their feedback. */
    io->GameBubble.EnableInbound = io->GameBubble.EnableInbound ? TRUE : FALSE;
    io->GameBubble.EnableOutbound = io->GameBubble.EnableOutbound ? TRUE : FALSE;
    io->GameBubble.EnableInboundSpinPoll =
        io->GameBubble.EnableInboundSpinPoll ? TRUE : FALSE;
    if (io->GameBubble.InboundInfluencePercent > 100)
        io->GameBubble.InboundInfluencePercent = 100;
    if (io->GameBubble.OutboundInfluencePercent > 100)
        io->GameBubble.OutboundInfluencePercent = 100;
    {
        UINT32 weight_sum = io->GameBubble.InboundInfluencePercent +
                            io->GameBubble.OutboundInfluencePercent;
        if (weight_sum == 0) {
            io->GameBubble.InboundInfluencePercent = 50;
            io->GameBubble.OutboundInfluencePercent = 50;
        } else if (weight_sum != 100) {
            io->GameBubble.InboundInfluencePercent =
                (io->GameBubble.InboundInfluencePercent * 100u + weight_sum / 2u) / weight_sum;
            if (io->GameBubble.InboundInfluencePercent > 100)
                io->GameBubble.InboundInfluencePercent = 100;
            io->GameBubble.OutboundInfluencePercent =
                100u - io->GameBubble.InboundInfluencePercent;
        }
    }
#define NPGB_CLAMP_DIR(v, lo, hi, fallback) do { \
    if ((v) < (lo)) (v) = (fallback); \
    if ((v) > (hi)) (v) = (hi); \
} while (0)
    NPGB_CLAMP_DIR(io->GameBubble.InboundPreemptWindowUs, 500, 40000, io->GameBubble.PreemptWindowUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundPreemptWindowUs, 500, 40000, io->GameBubble.PreemptWindowUs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveWindowMinUs, 500, 100000, io->GameBubble.AdaptiveWindowMinUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveWindowMinUs, 500, 100000, io->GameBubble.AdaptiveWindowMinUs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveWindowMaxUs, 500, 200000, io->GameBubble.AdaptiveWindowMaxUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveWindowMaxUs, 500, 100000, io->GameBubble.AdaptiveWindowMaxUs);
    if (io->GameBubble.InboundAdaptiveWindowMaxUs < io->GameBubble.InboundAdaptiveWindowMinUs)
        io->GameBubble.InboundAdaptiveWindowMaxUs = io->GameBubble.InboundAdaptiveWindowMinUs;
    if (io->GameBubble.OutboundAdaptiveWindowMaxUs < io->GameBubble.OutboundAdaptiveWindowMinUs)
        io->GameBubble.OutboundAdaptiveWindowMaxUs = io->GameBubble.OutboundAdaptiveWindowMinUs;
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveAdjustIntervalMs, 1000, 120000, io->GameBubble.AdaptiveAdjustIntervalMs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveAdjustIntervalMs, 1000, 120000, io->GameBubble.AdaptiveAdjustIntervalMs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveTargetHitRatePct, 0, 100, io->GameBubble.AdaptiveTargetHitRatePct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveTargetHitRatePct, 0, 100, io->GameBubble.AdaptiveTargetHitRatePct);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveMinObservations, 1, 20000, io->GameBubble.AdaptiveMinObservations);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveMinObservations, 1, 20000, io->GameBubble.AdaptiveMinObservations);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveIncreasePct, 1, 100, io->GameBubble.AdaptiveIncreasePct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveIncreasePct, 1, 100, io->GameBubble.AdaptiveIncreasePct);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveDecreasePct, 1, 100, io->GameBubble.AdaptiveDecreasePct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveDecreasePct, 1, 100, io->GameBubble.AdaptiveDecreasePct);
    NPGB_CLAMP_DIR(io->GameBubble.InboundAdaptiveDecreaseMarginPct, 0, 100, io->GameBubble.AdaptiveDecreaseMarginPct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundAdaptiveDecreaseMarginPct, 0, 100, io->GameBubble.AdaptiveDecreaseMarginPct);

#define NPGB_VALIDATE_DIRECTION(P) do { \
    NPGB_CLAMP_DIR(io->GameBubble.P##PredictionAlphaPermille, 10, 1500, io->GameBubble.IntervalEwmaAlphaPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##TrendBetaPermille, 0, 1500, io->GameBubble.JitterEwmaAlphaPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##VarianceEwmaAlphaPermille, 1, 1500, io->GameBubble.VarianceEwmaAlphaPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##PredictionErrorEwmaAlphaPermille, 1, 1500, io->GameBubble.PredictionErrorEwmaAlphaPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##FastEwmaAlphaFloorPermille, 10, 1500, io->GameBubble.FastEwmaAlphaFloorPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##PredictionMinIntervalUs, 100, 2000000, io->GameBubble.PredictionMinIntervalUs); \
    NPGB_CLAMP_DIR(io->GameBubble.P##PredictionMaxIntervalUs, 101, 20000000, io->GameBubble.PredictionMaxIntervalUs); \
    if (io->GameBubble.P##PredictionMaxIntervalUs <= io->GameBubble.P##PredictionMinIntervalUs) \
        io->GameBubble.P##PredictionMaxIntervalUs = io->GameBubble.P##PredictionMinIntervalUs + 1; \
    NPGB_CLAMP_DIR(io->GameBubble.P##PredictionErrorMinSamples, 1, 20000, io->GameBubble.PredictionErrorMinSamples); \
    NPGB_CLAMP_DIR(io->GameBubble.P##ConfidenceMinSamples, 1, 20000, io->GameBubble.ConfidenceMinSamples); \
    NPGB_CLAMP_DIR(io->GameBubble.P##ConfidenceMinPredictionErrors, 1, 20000, io->GameBubble.ConfidenceMinPredictionErrors); \
    NPGB_CLAMP_DIR(io->GameBubble.P##CalibrationMinSamples, 1, 20000, io->GameBubble.CalibrationMinSamples); \
    NPGB_CLAMP_DIR(io->GameBubble.P##CalibrationToleranceFloorUs, 1, 2000000, io->GameBubble.CalibrationToleranceFloorUs); \
    NPGB_CLAMP_DIR(io->GameBubble.P##CalibrationTolerancePermille, 1, 1000, io->GameBubble.CalibrationTolerancePermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##CalibrationEwmaAlphaPermille, 1, 1000, io->GameBubble.CalibrationEwmaAlphaPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##ChangePointMinConsecutiveSamples, 3, 200, io->GameBubble.ChangePointMinConsecutiveSamples); \
    NPGB_CLAMP_DIR(io->GameBubble.P##ChangePointRelativeThresholdPermille, 10, 10000, io->GameBubble.ChangePointRelativeThresholdPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##ChangePointSigmaMultiplierPermille, 100, 20000, io->GameBubble.ChangePointSigmaMultiplierPermille); \
    NPGB_CLAMP_DIR(io->GameBubble.P##ChangePointAbsoluteThresholdUs, 1, 2000000, io->GameBubble.ChangePointAbsoluteThresholdUs); \
} while (0)
    NPGB_VALIDATE_DIRECTION(Inbound);
    NPGB_VALIDATE_DIRECTION(Outbound);
#undef NPGB_VALIDATE_DIRECTION
    NPGB_CLAMP_DIR(io->GameBubble.InboundJitterWindowKPermille, 100, 10000, io->GameBubble.JitterWindowKPermille);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundJitterWindowKPermille, 100, 10000, io->GameBubble.JitterWindowKPermille);
    NPGB_CLAMP_DIR(io->GameBubble.InboundJitterWindowFloorUs, 100, 200000, io->GameBubble.JitterWindowFloorUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundJitterWindowFloorUs, 100, 200000, io->GameBubble.JitterWindowFloorUs);
    /* Keep directional jitter ceilings consistent with the shared 50ms
     * default. The former 1ms cap silently disabled most configured jitter
     * adaptation even when the adaptive preempt window allowed more. */
    NPGB_CLAMP_DIR(io->GameBubble.InboundJitterWindowCeilingUs, 100, 50000, io->GameBubble.JitterWindowCeilingUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundJitterWindowCeilingUs, 100, 50000, io->GameBubble.JitterWindowCeilingUs);
    if (io->GameBubble.InboundJitterWindowCeilingUs < io->GameBubble.InboundJitterWindowFloorUs)
        io->GameBubble.InboundJitterWindowCeilingUs = io->GameBubble.InboundJitterWindowFloorUs;
    if (io->GameBubble.OutboundJitterWindowCeilingUs < io->GameBubble.OutboundJitterWindowFloorUs)
        io->GameBubble.OutboundJitterWindowCeilingUs = io->GameBubble.OutboundJitterWindowFloorUs;
    NPGB_CLAMP_DIR(io->GameBubble.InboundConfidenceHighThresholdPct, 0, 100, io->GameBubble.ConfidenceHighThresholdPct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundConfidenceHighThresholdPct, 0, 100, io->GameBubble.ConfidenceHighThresholdPct);
    NPGB_CLAMP_DIR(io->GameBubble.InboundConfidenceMediumThresholdPct, 0, 100, io->GameBubble.ConfidenceMediumThresholdPct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundConfidenceMediumThresholdPct, 0, 100, io->GameBubble.ConfidenceMediumThresholdPct);
    if (io->GameBubble.InboundConfidenceMediumThresholdPct > io->GameBubble.InboundConfidenceHighThresholdPct)
        io->GameBubble.InboundConfidenceMediumThresholdPct = io->GameBubble.InboundConfidenceHighThresholdPct;
    if (io->GameBubble.OutboundConfidenceMediumThresholdPct > io->GameBubble.OutboundConfidenceHighThresholdPct)
        io->GameBubble.OutboundConfidenceMediumThresholdPct = io->GameBubble.OutboundConfidenceHighThresholdPct;
    NPGB_CLAMP_DIR(io->GameBubble.InboundMediumConfidenceWindowMultPermille, 1000, 6000, io->GameBubble.MediumConfidenceWindowMultPermille);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundMediumConfidenceWindowMultPermille, 1000, 6000, io->GameBubble.MediumConfidenceWindowMultPermille);
    NPGB_CLAMP_DIR(io->GameBubble.InboundConfidenceWindowThresholdPct, 0, 100, io->GameBubble.ConfidenceWindowThresholdPct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundConfidenceWindowThresholdPct, 0, 100, io->GameBubble.ConfidenceWindowThresholdPct);
    NPGB_CLAMP_DIR(io->GameBubble.InboundLowConfidenceWindowMultiplier, 1, 16, io->GameBubble.LowConfidenceWindowMultiplier);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundLowConfidenceWindowMultiplier, 1, 16, io->GameBubble.LowConfidenceWindowMultiplier);
    NPGB_CLAMP_DIR(io->GameBubble.InboundSpinLeadUs, 100, 12000, io->GameBubble.SpinPollLeadUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundSpinLeadUs, 100, 12000, io->GameBubble.SpinPollLeadUs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundHighRttExtraLeadUs, 0, 100000, io->GameBubble.HighRttExtraLeadUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundHighRttExtraLeadUs, 0, 100000, io->GameBubble.HighRttExtraLeadUs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundHighRttExtraWindowPermille, 0, 4000, io->GameBubble.HighRttExtraWindowPermille);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundHighRttExtraWindowPermille, 0, 4000, io->GameBubble.HighRttExtraWindowPermille);
    NPGB_CLAMP_DIR(io->GameBubble.InboundIdleResetMs, 100, 120000, io->GameBubble.IdleResetMs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundIdleResetMs, 100, 120000, io->GameBubble.IdleResetMs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundPreemptMissTimeoutUs, 100, 2000000, io->GameBubble.PreemptMissTimeoutUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundPreemptMissTimeoutUs, 100, 2000000, io->GameBubble.PreemptMissTimeoutUs);
    if (io->GameBubble.L3DeadlineSigmaKPermille > 1000u)
        io->GameBubble.L3DeadlineSigmaKPermille = 1000u;
    if (io->GameBubble.L3DeadlineCvReferencePermille < 1u)
        io->GameBubble.L3DeadlineCvReferencePermille = 1u;
    if (io->GameBubble.L3DeadlineCvReferencePermille > 1000u)
        io->GameBubble.L3DeadlineCvReferencePermille = 1000u;
    NPGB_CLAMP_DIR(io->GameBubble.InboundBurstIntervalThresholdUs, 100, 200000, io->GameBubble.BurstIntervalThresholdUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundBurstIntervalThresholdUs, 100, 200000, io->GameBubble.BurstIntervalThresholdUs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundBurstMinConsecutiveIntervals, 1, 200, io->GameBubble.BurstMinConsecutiveIntervals);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundBurstMinConsecutiveIntervals, 1, 200, io->GameBubble.BurstMinConsecutiveIntervals);
    if (io->GameBubble.InboundUseResetBasedModelLogic > 3u)
        io->GameBubble.InboundUseResetBasedModelLogic = 3u;
    if (io->GameBubble.OutboundUseResetBasedModelLogic > 3u)
        io->GameBubble.OutboundUseResetBasedModelLogic = 3u;
    NPGB_CLAMP_DIR(io->GameBubble.InboundMinConfidencePct, 0, 100, io->GameBubble.MinConfidencePct);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundMinConfidencePct, 0, 100, io->GameBubble.MinConfidencePct);
    NPGB_CLAMP_DIR(io->GameBubble.InboundRttLeadScalePermille, 0, 2000, io->GameBubble.RttLeadScalePermille);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundRttLeadScalePermille, 0, 2000, io->GameBubble.RttLeadScalePermille);
    NPGB_CLAMP_DIR(io->GameBubble.InboundRttLeadCapUs, 0, 200000, io->GameBubble.RttLeadCapUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundRttLeadCapUs, 0, 200000, io->GameBubble.RttLeadCapUs);
    NPGB_CLAMP_DIR(io->GameBubble.InboundRttLeadFloorUs, 0, 200000, io->GameBubble.RttLeadFloorUs);
    NPGB_CLAMP_DIR(io->GameBubble.OutboundRttLeadFloorUs, 0, 200000, io->GameBubble.RttLeadFloorUs);
    if (io->GameBubble.InboundRttLeadFloorUs > io->GameBubble.InboundRttLeadCapUs)
        io->GameBubble.InboundRttLeadFloorUs = io->GameBubble.InboundRttLeadCapUs;
    if (io->GameBubble.OutboundRttLeadFloorUs > io->GameBubble.OutboundRttLeadCapUs)
        io->GameBubble.OutboundRttLeadFloorUs = io->GameBubble.OutboundRttLeadCapUs;
#undef NPGB_CLAMP_DIR

    if (io->GameBubble.MinIntervalUs < 1u) io->GameBubble.MinIntervalUs = 1u;
    if (io->GameBubble.MinIntervalUs > 20000000u) io->GameBubble.MinIntervalUs = 20000000u;
    if (io->GameBubble.MaxIntervalUs < io->GameBubble.MinIntervalUs) io->GameBubble.MaxIntervalUs = io->GameBubble.MinIntervalUs;
    if (io->GameBubble.MaxIntervalUs > 20000000u) io->GameBubble.MaxIntervalUs = 20000000u;
    if (io->GameBubble.CalibrationWilsonZPermille > 10000u) io->GameBubble.CalibrationWilsonZPermille = 10000u;
    if (io->GameBubble.CalibrationWilsonMinEffectiveSamples < 1u) io->GameBubble.CalibrationWilsonMinEffectiveSamples = 1u;
    if (io->GameBubble.CalibrationWilsonMinEffectiveSamples > 200000u) io->GameBubble.CalibrationWilsonMinEffectiveSamples = 200000u;
    if (io->GameBubble.RecoveryWarmupSamples < 1u) io->GameBubble.RecoveryWarmupSamples = 1u;
    if (io->GameBubble.RecoveryWarmupSamples > 200000u) io->GameBubble.RecoveryWarmupSamples = 200000u;
    if (io->GameBubble.RecoveryErrorThresholdUs > 20000000u) io->GameBubble.RecoveryErrorThresholdUs = 20000000u;
    if (io->GameBubble.RecoveryErrorTolerancePermille > 1000u) io->GameBubble.RecoveryErrorTolerancePermille = 1000u;
    if (io->GameBubble.RecoveryMaxConfidencePermille > 1000u) io->GameBubble.RecoveryMaxConfidencePermille = 1000u;
    if (io->GameBubble.SpinPollMaxIter < 1u) io->GameBubble.SpinPollMaxIter = 1u;
    if (io->GameBubble.SpinPollMaxIter > 20000000u) io->GameBubble.SpinPollMaxIter = 20000000u;
    if (io->GameBubble.SpinPollMaxDurationUs > 2000000u) io->GameBubble.SpinPollMaxDurationUs = 2000000u;
    if (io->GameBubble.RttCompensationThresholdMs > 120000u) io->GameBubble.RttCompensationThresholdMs = 120000u;
    if (io->GameBubble.PreciseTimerLeadUs > 200000u) io->GameBubble.PreciseTimerLeadUs = 200000u;
    if (io->GameBubble.PreciseTimerMaxWaitMs < 1u) io->GameBubble.PreciseTimerMaxWaitMs = 1u;
    if (io->GameBubble.PreciseTimerMaxWaitMs > 2000u) io->GameBubble.PreciseTimerMaxWaitMs = 2000u;
    if (io->GameBubble.LagPatternMinPairs < 3u) io->GameBubble.LagPatternMinPairs = 3u;
    if (io->GameBubble.LagPatternMinPairs > 200000u) io->GameBubble.LagPatternMinPairs = 200000u;
    if (io->GameBubble.LagPatternMaxPairSkewUs > 2000000u) io->GameBubble.LagPatternMaxPairSkewUs = 2000000u;
    if (io->GameBubble.LagPatternMinAbsCorrelationPermille > 1000u) io->GameBubble.LagPatternMinAbsCorrelationPermille = 1000u;
    if (io->GameBubble.LagPatternErrorAlphaPermille > 1000u) io->GameBubble.LagPatternErrorAlphaPermille = 1000u;
    if (io->GameBubble.LagPatternMaxWeightPermille > 1000u) io->GameBubble.LagPatternMaxWeightPermille = 1000u;
    if (io->GameBubble.LagPatternMinErrorImprovementPermille > 1000u) io->GameBubble.LagPatternMinErrorImprovementPermille = 1000u;
    if (io->GameBubble.Ar2AlphaPermille > 1000u) io->GameBubble.Ar2AlphaPermille = 1000u;
    if (io->GameBubble.Ar2MinSamples < 3u) io->GameBubble.Ar2MinSamples = 3u;
    if (io->GameBubble.Ar2MinSamples > 200000u) io->GameBubble.Ar2MinSamples = 200000u;
    if (io->GameBubble.Ar2MinErrorSamples < 1u) io->GameBubble.Ar2MinErrorSamples = 1u;
    if (io->GameBubble.Ar2MinErrorSamples > 200000u) io->GameBubble.Ar2MinErrorSamples = 200000u;
    if (io->GameBubble.Ar2MaxWeightPermille > 1000u) io->GameBubble.Ar2MaxWeightPermille = 1000u;
    if (io->GameBubble.Ar2MinErrorImprovementPermille > 1000u) io->GameBubble.Ar2MinErrorImprovementPermille = 1000u;
    if (io->GameBubble.ModelSelectionMinSamples < 1u) io->GameBubble.ModelSelectionMinSamples = 1u;
    if (io->GameBubble.ModelSelectionMinSamples > 200000u) io->GameBubble.ModelSelectionMinSamples = 200000u;
    if (io->GameBubble.ModelSelectionMinImprovementPermille > 1000u) io->GameBubble.ModelSelectionMinImprovementPermille = 1000u;
    if (io->GameBubble.ModelSelectionHysteresisSamples < 1u) io->GameBubble.ModelSelectionHysteresisSamples = 1u;
    if (io->GameBubble.ModelSelectionHysteresisSamples > 2000u) io->GameBubble.ModelSelectionHysteresisSamples = 2000u;
    if (io->GameBubble.EnsembleDisagreementMinModelSamples < 1u) io->GameBubble.EnsembleDisagreementMinModelSamples = 1u;
    if (io->GameBubble.EnsembleDisagreementMinModelSamples > 200000u) io->GameBubble.EnsembleDisagreementMinModelSamples = 200000u;
    if (io->GameBubble.EnsembleDisagreementMinSpreadPermille > 1000u) io->GameBubble.EnsembleDisagreementMinSpreadPermille = 1000u;
    if (io->GameBubble.EnsembleDisagreementPenaltyScalePermille > 20000u) io->GameBubble.EnsembleDisagreementPenaltyScalePermille = 20000u;
    if (io->GameBubble.EnsembleDisagreementMaxPenaltyPermille > 1000u) io->GameBubble.EnsembleDisagreementMaxPenaltyPermille = 1000u;
    if (io->GameBubble.SpinPollCpuBudgetUsPerWindow > 20000000u) io->GameBubble.SpinPollCpuBudgetUsPerWindow = 20000000u;
    if (io->GameBubble.SpinPollCpuBudgetWindowMs < 1u) io->GameBubble.SpinPollCpuBudgetWindowMs = 1u;
    if (io->GameBubble.SpinPollCpuBudgetWindowMs > 120000u) io->GameBubble.SpinPollCpuBudgetWindowMs = 120000u;
    if (io->GameBubble.SpinPollDurationMinUs < 1u) io->GameBubble.SpinPollDurationMinUs = 1u;
    if (io->GameBubble.SpinPollDurationMaxUs < io->GameBubble.SpinPollDurationMinUs) io->GameBubble.SpinPollDurationMaxUs = io->GameBubble.SpinPollDurationMinUs;
    if (io->GameBubble.SpinPollDurationMaxUs > 2000000u) io->GameBubble.SpinPollDurationMaxUs = 2000000u;
    if (io->GameBubble.SpinPollDurationAdjustStepUs < 1u) io->GameBubble.SpinPollDurationAdjustStepUs = 1u;
    if (io->GameBubble.SpinPollDurationAdjustStepUs > 200000u) io->GameBubble.SpinPollDurationAdjustStepUs = 200000u;
    if (io->GameBubble.SpinPollDurationMinEpisodes < 1u) io->GameBubble.SpinPollDurationMinEpisodes = 1u;
    if (io->GameBubble.SpinPollDurationMinEpisodes > 200000u) io->GameBubble.SpinPollDurationMinEpisodes = 200000u;
    if (io->GameBubble.TailErrorLeadScalePermille > 10000u) io->GameBubble.TailErrorLeadScalePermille = 10000u;
    if (io->GameBubble.TailErrorLeadCapUs > 200000u) io->GameBubble.TailErrorLeadCapUs = 200000u;
    if (io->GameBubble.TailErrorLeadWindowSamples < 1u) io->GameBubble.TailErrorLeadWindowSamples = 1u;
    if (io->GameBubble.TailErrorLeadWindowSamples > 64u) io->GameBubble.TailErrorLeadWindowSamples = 64u;
    if (io->GameBubble.TailErrorLeadPercentilePermille > 1000u) io->GameBubble.TailErrorLeadPercentilePermille = 1000u;
    if (io->GameBubble.TechKalmanInboundMode > 2u) io->GameBubble.TechKalmanInboundMode = 0u;
    if (io->GameBubble.TechKalmanOutboundMode > 2u) io->GameBubble.TechKalmanOutboundMode = 0u;
    if (io->GameBubble.TechConformalInboundMode > 2u) io->GameBubble.TechConformalInboundMode = 0u;
    if (io->GameBubble.TechConformalOutboundMode > 2u) io->GameBubble.TechConformalOutboundMode = 0u;
    if (io->GameBubble.TechHazardInboundMode > 2u) io->GameBubble.TechHazardInboundMode = 0u;
    if (io->GameBubble.TechHazardOutboundMode > 2u) io->GameBubble.TechHazardOutboundMode = 0u;
    if (io->GameBubble.TechBocpdInboundMode > 2u) io->GameBubble.TechBocpdInboundMode = 0u;
    if (io->GameBubble.TechBocpdOutboundMode > 2u) io->GameBubble.TechBocpdOutboundMode = 0u;
    if (io->GameBubble.TechFixedShareInboundMode > 2u) io->GameBubble.TechFixedShareInboundMode = 0u;
    if (io->GameBubble.TechFixedShareOutboundMode > 2u) io->GameBubble.TechFixedShareOutboundMode = 0u;
    if (io->GameBubble.TechConditionalInboundMode > 2u) io->GameBubble.TechConditionalInboundMode = 0u;
    if (io->GameBubble.TechConditionalOutboundMode > 2u) io->GameBubble.TechConditionalOutboundMode = 0u;
    if (io->GameBubble.PatternMemoryInboundMode > 2u) io->GameBubble.PatternMemoryInboundMode = 0u;
    if (io->GameBubble.PatternMemoryOutboundMode > 2u) io->GameBubble.PatternMemoryOutboundMode = 0u;
    if (io->GameBubble.PatternMemoryBlendMode > 2u) io->GameBubble.PatternMemoryBlendMode = 0u;
    if (io->GameBubble.PatternMemoryColdPackets < 1u) io->GameBubble.PatternMemoryColdPackets = 1u;
    if (io->GameBubble.PatternMemoryColdPackets > 8u) io->GameBubble.PatternMemoryColdPackets = 8u;
    if (io->GameBubble.PatternMemoryGapSplitUs < 1000u) io->GameBubble.PatternMemoryGapSplitUs = 1000u;
    if (io->GameBubble.PatternMemoryGapSplitUs > 20000000u) io->GameBubble.PatternMemoryGapSplitUs = 20000000u;
    if (io->GameBubble.PatternMemoryMinBursts < 1u) io->GameBubble.PatternMemoryMinBursts = 1u;
    if (io->GameBubble.PatternMemoryMinBursts > 100000u) io->GameBubble.PatternMemoryMinBursts = 100000u;
    if (io->GameBubble.PatternMemoryMinSessions < 1u) io->GameBubble.PatternMemoryMinSessions = 1u;
    if (io->GameBubble.PatternMemoryMinSessions > 1000u) io->GameBubble.PatternMemoryMinSessions = 1000u;
    if (io->GameBubble.PatternMemoryMaxCvPermille < 1u) io->GameBubble.PatternMemoryMaxCvPermille = 1u;
    if (io->GameBubble.PatternMemoryMaxCvPermille > 1000u) io->GameBubble.PatternMemoryMaxCvPermille = 1000u;
    if (io->GameBubble.PatternMemoryDecayPermille > 1000u) io->GameBubble.PatternMemoryDecayPermille = 1000u;
    if (io->GameBubble.PatternMemoryTrainingIntervalSeconds < 1u)
        io->GameBubble.PatternMemoryTrainingIntervalSeconds = 1u;
    if (io->GameBubble.PatternMemoryTrainingIntervalSeconds > 86400u)
        io->GameBubble.PatternMemoryTrainingIntervalSeconds = 86400u;
    if (io->GameBubble.PatternMemoryTrainingTimeoutSeconds < 1u)
        io->GameBubble.PatternMemoryTrainingTimeoutSeconds = 1u;
    if (io->GameBubble.PatternMemoryTrainingTimeoutSeconds > 3600u)
        io->GameBubble.PatternMemoryTrainingTimeoutSeconds = 3600u;

    return TRUE;
}

/* ============================================================ */
/* Public load                                                   */
/* ============================================================ */

static char g_npcfg_last_validation_error[512];

const char *WinDivertNpConfigLastValidationError(VOID)
{
    return g_npcfg_last_validation_error;
}

BOOL WinDivertNpConfigLoad(WDNP_CONFIG *out, const char *path)
{
    char full[MAX_PATH * 2];
    char validation_error[512];
    BOOL ok;

    g_npcfg_last_validation_error[0] = '\0';
    if (!out) return FALSE;

    /* Never leave defaults behind when a supplied INI fails validation. */
    memset(out, 0, sizeof(*out));

    if (path && path[0] != '\0') {
        npcfg_strcpy(full, sizeof(full), path);
    } else {
        char dir[MAX_PATH];
        if (!WinDivertNpConfigGetDllDir(dir, sizeof(dir))) {
            return FALSE;
        }
        _snprintf_s(full, sizeof(full), _TRUNCATE,
                    "%s\\PacketConfig\\np_config.ini", dir);
    }

    if (!NpConfigValidateGameBubbleIni(full, validation_error,
                                       sizeof(validation_error))) {
        strncpy_s(g_npcfg_last_validation_error,
                  sizeof(g_npcfg_last_validation_error),
                  validation_error, _TRUNCATE);
        OutputDebugStringA("[NP CONFIG] ");
        OutputDebugStringA(validation_error);
        OutputDebugStringA("\n");
        SetLastError(ERROR_INVALID_DATA);
        return FALSE;
    }

    WinDivertNpConfigDefaults(out);
    ok = npcfg_load_file(full, out);
    if (!ok) {
        memset(out, 0, sizeof(*out));
        return FALSE;
    }
    WinDivertNpConfigValidate(out);
    return TRUE;
}

/* ============================================================ */
/* Shared config (unchanged)                                    */
/* ============================================================ */

static WINDIVERT_CONFIG  g_np_shared;
static BOOL              g_np_shared_loaded = FALSE;
static CRITICAL_SECTION  g_np_shared_lock;
static BOOL              g_np_shared_lock_inited = FALSE;

static VOID NpSharedEnsureInit(VOID)
{
    if (!g_np_shared_lock_inited) {
        InitializeCriticalSection(&g_np_shared_lock);
        g_np_shared_lock_inited = TRUE;
    }
}

const void *WinDivertNpSharedCfg(VOID)
{
    NpSharedEnsureInit();
    EnterCriticalSection(&g_np_shared_lock);
    if (!g_np_shared_loaded) {
        WinDivertConfigLoad(&g_np_shared);
        g_np_shared_loaded = TRUE;
    }
    LeaveCriticalSection(&g_np_shared_lock);
    return (const void *)&g_np_shared;
}

BOOL WinDivertNpConfigIsGamePort(UINT16 port)
{
    const WINDIVERT_CONFIG *c = (const WINDIVERT_CONFIG *)WinDivertNpSharedCfg();
    if (!c) return FALSE;
    return WinDivertPortInRanges(port,
                                  c->Mt.GamingUdpPortRanges,
                                  c->Mt.GamingUdpPortRangeCount) ||
           WinDivertPortInRanges(port,
                                  c->Mt.GamingTcpPortRanges,
                                  c->Mt.GamingTcpPortRangeCount);
}

UINT8 WinDivertNpConfigDscpForPort(const WDNP_CONFIG *cfg, UINT16 port)
{
    UINT32 i;
    if (!cfg) return 0;
    for (i = 0; i < cfg->CoreOnly.UdpPortDscpCount; i++) {
        if (cfg->CoreOnly.UdpPortDscpPort[i] == port)
            return cfg->CoreOnly.UdpPortDscpValue[i];
    }
    return 0;
}

/* ============================================================ */
/* System Tweaks (unchanged)                                    */
/* ============================================================ */

static BOOL NpSetRegDword(HKEY root, const char *subkey,
                          const char *name, DWORD val)
{
    HKEY k;
    LONG r = RegCreateKeyExA(root, subkey, 0, NULL, 0, KEY_SET_VALUE,
                              NULL, &k, NULL);
    if (r != ERROR_SUCCESS) return FALSE;
    r = RegSetValueExA(k, name, 0, REG_DWORD,
                        (const BYTE *)&val, sizeof(val));
    RegCloseKey(k);
    return (r == ERROR_SUCCESS);
}

BOOL WinDivertNpApplySystemTweaks(const WDNP_CONFIG *cfg)
{
    if (!cfg || !cfg->EnableSystemTweaks) return TRUE;

    NpSetRegDword(HKEY_LOCAL_MACHINE,
        "SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
        "TcpAckFrequency", 1);
    NpSetRegDword(HKEY_LOCAL_MACHINE,
        "SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
        "TCPNoDelay", 1);
    NpSetRegDword(HKEY_LOCAL_MACHINE,
        "SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
        "TcpDelAckTicks", 0);
    NpSetRegDword(HKEY_LOCAL_MACHINE,
        "SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces",
        "TcpAckFrequency", 1);

    OutputDebugStringA("[NP] system tweaks applied\n");
    return TRUE;
}

BOOL WinDivertNpOptimizeProcess(const WDNP_CONFIG *cfg, UINT32 process_id)
{
    HANDLE h;
    if (!cfg || !cfg->EnableProcessOptimizer) return FALSE;
    if (process_id == 0) return FALSE;

    h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION,
                    FALSE, process_id);
    if (!h) return FALSE;

    SetPriorityClass(h, HIGH_PRIORITY_CLASS);
    CloseHandle(h);
    return TRUE;
}

BOOL WinDivertNpDisableNicOffloads(const WDNP_CONFIG *cfg, UINT32 if_index)
{
    if (!cfg || !cfg->CoreOnly.UdpDisableUso) return TRUE;
    (void)if_index;

    OutputDebugStringA("[NP] NIC offload disable is advisory — "
                       "run scripts\\np_nic_tweaks.ps1 as Admin\n");
    return TRUE;
}
