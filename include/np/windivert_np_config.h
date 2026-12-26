#ifndef __WINDIVERT_NP_CONFIG_H
#define __WINDIVERT_NP_CONFIG_H
#define WDNP_GB_L2_TECHNIQUE_DISABLE_VALID_MASK 0x1FFFFFFFu
#define WDNP_GB_L2_DISABLE_EXPERT_N1_KALMAN (1u << 22)
#define WDNP_GB_L2_DISABLE_EXPERT_N2_CONFORMAL (1u << 23)
#define WDNP_GB_L2_DISABLE_EXPERT_N3_HAZARD (1u << 24)
#define WDNP_GB_L2_DISABLE_EXPERT_N4_BOCPD (1u << 25)
#define WDNP_GB_L2_DISABLE_EXPERT_N5_FIXED_SHARE (1u << 26)
#define WDNP_GB_L2_DISABLE_EXPERT_N6_CONDITIONAL (1u << 27)
#define WDNP_GB_L2_DISABLE_MEMORY_EXPERT (1u << 28)
#define WDNP_GB_L2_DISABLE_LONG_TIMESCALE (1u << 0)
#define WDNP_GB_L2_DISABLE_PHASE_PLL (1u << 1)
#define WDNP_GB_L2_DISABLE_BAYESIAN (1u << 2)
#define WDNP_GB_L2_DISABLE_BEST_OF (1u << 3)
#define WDNP_GB_L2_DISABLE_AR2 (1u << 4)
#define WDNP_GB_L2_DISABLE_LAG_PATTERN (1u << 5)
#define WDNP_GB_L2_DISABLE_CYCLE (1u << 6)
#define WDNP_GB_L2_DISABLE_MAD_CANDIDATES (1u << 7)
#define WDNP_GB_L2_DISABLE_ADAPTIVE_SELECTOR (1u << 8)
#define WDNP_GB_L2_DISABLE_QUANTILE_OFFSET (1u << 9)
#define WDNP_GB_L2_DISABLE_LEGACY_SHADOW (1u << 10)
#define WDNP_GB_L2_DISABLE_BIAS_CORRECTION (1u << 11)
#define WDNP_GB_L2_DISABLE_IDLE_WARM_START (1u << 12)
#define WDNP_GB_L2_DISABLE_POST_GAP_HOLT (1u << 13)
#define WDNP_GB_L2_DISABLE_RESIDUAL_CORRECTION (1u << 14)
#define WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT (1u << 15)
#define WDNP_GB_L2_DISABLE_N1_GRID (1u << 16)
#define WDNP_GB_L2_DISABLE_N2_PACKET_LENGTH (1u << 17)
#define WDNP_GB_L2_DISABLE_N3_MULTI_MODE (1u << 18)
#define WDNP_GB_L2_DISABLE_N4_REVERSE_LAG (1u << 19)
#define WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE (1u << 20)
#define WDNP_GB_L2_DISABLE_GATE_BYPASS (1u << 21)

#include "windivert_np.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* A1. ConnectionCoreKeys                                        */
/* ============================================================ */
typedef struct {
    UINT32 UdpMaxFlows;
    UINT32 UdpMaxFreeFlows;
    UINT16 UdpMaxUserPort;
    UINT32 UdpEndpointLimit;
    UINT16 UdpFlowTimeout;
    BOOL   UdpDisableFlowTimeout;
    UINT32 UdpAbortTimeout;
    UINT32 UdpConnectTimeout;
    UINT32 UdpInitialConnectTimeout;
    BOOL   UdpEnableConnectionTimeout;
    UINT32 UdpPersistTimeout;
    BOOL   UdpUseUserTimeout;
    BOOL   UdpEnableLingerOnClose;
    UINT16 UdpLingerTimeout;
    UINT32 UdpConnectionLimit;
    UINT32 UdpMaxOrphanedFlows;
    UINT32 UdpMaxPendingFlows;
    BOOL   UdpDynamicBacklog;
    UINT32 UdpMaxDynamicBacklog;
    UINT32 UdpMinDynamicBacklog;
    UINT16 UdpBacklogGrowthDelay;
    BOOL   UdpConnectionRateLimiting;
    UINT32 UdpConnectionRateLimit;
    BOOL   UdpDelayedAcceptance;
    UINT32 UdpHalfOpenLimit;
    UINT32 UdpHalfOpenRetriedLimit;
    UINT8  UdpFloodProtect;
    UINT32 UdpFloodPps;
    UINT64 UdpFloodBps;
    UINT32 UdpMaxFlowsPerHost;
    UINT16 UdpBlockDurationSec;
} WDNP_CFG_CONNECTION_CORE;

/* ============================================================ */
/* A2. AckManagerKeys                                            */
/* ============================================================ */
typedef struct {
    UINT8  UdpAckInterval;
    UINT8  UdpAckTicks;
    UINT16 UdpAckTimeoutMs;
    BOOL   UdpDelayedAckEnabled;
    BOOL   UdpQuickAck;
    UINT16 UdpExtraAckDelay;
    BOOL   UdpFastAck;
    BOOL   UdpFastPathReceive;
    BOOL   UdpFastPathConnection;
    BOOL   UdpUseRttMetric;
} WDNP_CFG_ACK_MANAGER;

/* ============================================================ */
/* A3. RetransmissionKeys                                        */
/* ============================================================ */
typedef struct {
    UINT16 UdpInitialRto;
    UINT16 UdpRtoMin;
    UINT32 UdpRtoMax;
    UINT32 UdpMaxDataRetransmits;
    UINT8  UdpDupAckThreshold;
    BOOL   UdpAdaptiveRto;
    BOOL   UdpConservativeRto;
    BOOL   UdpEnableRack;
    BOOL   UdpEnableTailLossProbe;
} WDNP_CFG_RETRANSMISSION;

/* ============================================================ */
/* A4. WindowBufferKeys                                          */
/* ============================================================ */
typedef struct {
    UINT32 UdpDefaultSendWindow;
    UINT32 UdpDefaultRecvWindow;
    BOOL   UdpEnableDynamicBufferScaling;
} WDNP_CFG_WINDOW_BUFFER;

/* ============================================================ */
/* A5. CongestionKeys                                            */
/* ============================================================ */
typedef struct {
    char   UdpPacingAlgorithm[32];
    UINT16 UdpInitialBurst;
    UINT32 UdpSsthresh;
    BOOL   UdpFlowControlEnabled;
    UINT16 UdpMaxSegmentSize;
} WDNP_CFG_CONGESTION;

/* ============================================================ */
/* A6. KeepaliveQosKeys                                          */
/* ============================================================ */
typedef struct {
    UINT8 UdpDefaultDscp;
} WDNP_CFG_KEEPALIVE_QOS;

/* ============================================================ */
/* A8. PacketUtilsKeys                                           */
/* ============================================================ */
typedef struct {
    BOOL   UdpPmtuDiscovery;
    BOOL   UdpPmtuBhDetect;
    UINT16 UdpMtu;
    UINT16 UdpMss;
    UINT8  UdpDupAckThreshold;
    BOOL   UdpEnableSack;
} WDNP_CFG_PACKET_UTILS;

/* ============================================================ */
/* C. CoreOnlyKeys                                               */
/* ============================================================ */
typedef struct {
    BOOL   UdpDisableCoalescing;
    BOOL   UdpDisableUso;
    BOOL   UdpDisableGso;
    BOOL   UdpDisableRsc;
    BOOL   UdpDisablePacketCoalescing;
    BOOL   UdpDisableInterruptModeration;
    BOOL   UdpPreferRio;
    UINT32 UdpSndBufSize;
    UINT32 UdpRcvBufSize;
    BOOL   UdpEnableFec;
    UINT8  UdpFecRedundancy;
    UINT16 UdpBaseRttMs;
    UINT8  UdpDefaultDscp;
    UINT8  UdpTtlOverride;
    BOOL   UdpDfSet;
    BOOL   UdpDynamicBufferScaling;
    BOOL   UdpAqmEnabled;
    UINT8  UdpAqmTargetMs;
    BOOL   UdpProcessOptimizeEnabled;

    UINT16 UdpPortDscpPort [WDNP_MAX_DSCP_MAP];
    UINT8  UdpPortDscpValue[WDNP_MAX_DSCP_MAP];
    UINT32 UdpPortDscpCount;
} WDNP_CFG_CORE_ONLY;

/* ============================================================ */
/* ★ NEW — Adaptive Brain                                        */
/* ============================================================ */
typedef struct {
    UINT32 AdaptiveMode;                     /* 0=auto, 1=manual, 2=competitive */
    UINT32 AdaptiveTickMs;
    double AdaptiveJitterHighMs;
    double AdaptiveJitterLowMs;
    double AdaptiveLossHighPct;
    double AdaptiveLossLowPct;
    double AdaptiveSpikeMultiplier;
    UINT32 AdaptiveSpikeDurationMs;
    UINT32 AdaptiveTrendWindowSec;
    double AdaptiveTrendThresholdPct;
    UINT32 AdaptiveFecMinRatio;
    UINT32 AdaptiveFecMaxRatio;
    double AdaptiveFecIncreaseFactor;
    double AdaptiveFecDecayPerSec;
    UINT32 AdaptiveAckMinInterval;
    UINT32 AdaptiveAckMaxInterval;
    UINT32 AdaptivePacingBoostPct;
    UINT32 AdaptivePacingReducePct;
    double AdaptiveCwndGrowFactor;
    double AdaptiveCwndReduceFactor;
    UINT32 AdaptiveDscpInBadNet;
    UINT32 AdaptiveDscpInGoodNet;
    BOOL   AdaptiveEcnReaction;
    UINT32 AdaptiveEcnBackoffPct;
    double AdaptiveEcnMarkThresholdPct;
    UINT32 AdaptiveAggressiveThreshold;
    UINT32 AdaptiveWarmupSec;
    UINT32 AdaptiveLogLevel;
    BOOL   AdaptiveKeepHistory;
    UINT32 AdaptiveHistoryLength;
} WDNP_CFG_ADAPTIVE;

/* ============================================================ */
/* ★ NEW — RTT Tracker                                           */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 HistorySize;
    UINT32 Buckets;
    UINT32 MinSamplesForTrend;
    BOOL   SpikeDetectionEnabled;
    double SpikeMultiplier;
    UINT32 SpikeMinMs;
    double LossRateWindowPct;
    BOOL   ReorderDetectionEnabled;
    UINT32 ReorderWindowSeq;
    double AggregateEwmaAlpha;
    double JitterEwmaAlpha;
    double VarianceEwmaAlpha;
    BOOL   MinRttUpdateEnabled;
    UINT32 MaxRttClampMs;
    UINT32 CleanupIdleMs;
    UINT32 CleanupIntervalSec;
    BOOL   PersistAcrossSessions;
    UINT32 SamplingRatePct;
    BOOL   IncludeHandshakeRtt;
} WDNP_CFG_RTT_TRACKER;

/* ============================================================ */
/* ★ NEW — Process Classifier                                    */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 RefreshIntervalMs;
    UINT32 MaxTrackedProcesses;
    UINT32 CacheTTLMs;
    BOOL   DetectGamesByPort;
    BOOL   DetectVoiceByPort;
    BOOL   EnableSteamDetection;
    BOOL   EnableEpicDetection;
    BOOL   EnableRiotDetection;
    UINT32 GamePriority;
    UINT32 VoicePriority;
    UINT32 StreamPriority;
    UINT32 VpnPriority;
    UINT32 DownloadPriority;
    UINT32 UnknownPriority;
    BOOL   BoostGameThread;
    BOOL   LogUnknownProcesses;
} WDNP_CFG_PROCESS;

/* ============================================================ */
/* ★ NEW — Deduplication                                         */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 WindowSize;
    UINT32 MaxFlows;
    UINT32 TTLMs;
    BOOL   DropDuplicates;
    BOOL   TrackReorders;
    double WarnOnHighReorderPct;
    BOOL   AdaptiveWindow;
    UINT32 MinWindowSize;
    UINT32 MaxWindowSize;
} WDNP_CFG_DEDUP;

/* ============================================================ */
/* ★ NEW — Adaptive FEC                                          */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 BaseRatio;
    UINT32 MinRatio;
    UINT32 MaxRatio;
    double IncreaseOnLossPct;
    double DecreaseOnCleanPct;
    double LossThresholdHigh;
    double LossThresholdLow;
    double RttJitterThresholdMs;
    BOOL   UseReedSolomon;
    UINT32 ParityGroupSize;
    UINT32 RecoveryWindowMs;
    BOOL   EnableNack;
    UINT32 NackTimeoutMs;
    UINT32 MaxNackRetries;
} WDNP_CFG_ADAPTIVE_FEC;

/* ============================================================ */
/* ★ NEW — BBR Pacer                                             */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 Mode;                 /* 0=bbr, 1=cubic, 2=adaptive */
    UINT32 ProbeRttIntervalMs;
    UINT32 ProbeRttDurationMs;
    UINT32 MinCwndPackets;
    UINT32 InitialCwndPackets;
    UINT32 InitialBtlBwKbps;
    UINT32 MaxBtlBwMbps;
    UINT32 BtlbwWindowSec;
    UINT32 RtpropWindowSec;
    double PacingGainStartup;
    double PacingGainDrain;
    double PacingGainProbeBw;
    double CwndGainProbeBw;
    double PacingGainProbeRtt;
    double CwndGainProbeRtt;
    BOOL   EnableEcnReaction;
    BOOL   EnableLossReaction;
    UINT32 LossBackoffPct;
    UINT32 EcnBackoffPct;
    BOOL   UseMinRttFromTracker;
    UINT32 SendQuantumBytes;
    UINT64 MinPacingRateBps;
    UINT64 MaxPacingRateBps;
    BOOL   EnablePacingBucket;
    UINT32 BucketSizeMs;
} WDNP_CFG_BBR;

/* ============================================================ */
/* ★ NEW — ECN Engine                                            */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    BOOL   SetEctOnOutgoing;
    BOOL   ReactToCeMarks;
    BOOL   ReactToEct1;
    double EchoThresholdPct;
    UINT32 BackoffPct;
    UINT32 RecoveryPct;
    UINT32 MinBackoffIntervalMs;
    UINT32 MaxBackoffPerSec;
    BOOL   LogEcnEvents;
    BOOL   L4sEnabled;
    UINT32 L4sDscpValue;
    UINT32 ClassicEcnDscp;
    UINT32 CeMarkAction;         /* 0=backoff, 1=log, 2=ignore */
    BOOL   IgnoreInternalEcn;
} WDNP_CFG_ECN;

/* ============================================================ */
/* ★ NEW — Per-Flow Queue (FQ-CoDel)                             */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 MaxQueues;
    char   Algorithm[16];        /* codel | fq_codel | cake | fifo */
    UINT32 TargetDelayMs;
    UINT32 IntervalMs;
    UINT32 QuantumBytes;
    UINT32 CeThresholdMs;
    UINT32 DropBudget;
    BOOL   UseEcnMarking;
    UINT32 MaxQueueDepthPkts;
    UINT32 MinQueueDepthPkts;
    BOOL   AdaptiveQuantum;
    UINT32 FlowHashBuckets;
    BOOL   ScheduleRoundRobin;
    UINT32 WeightGames;
    UINT32 WeightVoice;
    UINT32 WeightStream;
    UINT32 WeightBulk;
    BOOL   EnableBurstAbsorption;
    UINT32 BurstAbsorbBytes;
} WDNP_CFG_QUEUE;

/* ============================================================ */
/* ★ NEW — Stats Engine                                          */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 SnapshotIntervalMs;
    BOOL   KeepHistory;
    UINT32 HistoryLength;
    BOOL   PerFlowStats;
    UINT32 MaxFlowsStats;
    BOOL   ExportJson;
    BOOL   ExportCsv;
    BOOL   PersistToDisk;
    char   StatsFilePath[260];
    BOOL   LogSlowFlows;
    UINT32 SlowRttMs;
    double SlowLossPct;
    BOOL   EnablePrometheus;
    UINT32 PrometheusPort;
    BOOL   PushToWebhook;
    char   WebhookUrl[260];
} WDNP_CFG_STATS;



/* ============================================================ */
/* ★★ Extended Configs — Path Trace                              */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 SlowThresholdUs;      /* default 50000 (50ms) */
    UINT32 DumpIntervalMs;       /* default 5000 */
    BOOL   PerFlowStats;
} WDNP_CFG_PATH_TRACE;

/* ============================================================ */
/* ★★ Extended Configs — Queue Residence                         */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 SlowThresholdUs;      /* default 20000 */
    UINT32 DumpIntervalMs;
    UINT32 RingSamples;
} WDNP_CFG_QUEUE_RESIDENCE;

/* ============================================================ */
/* ★★ Extended Configs — Bufferbloat                             */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 BaselineSamples;
    double ExcessThreshold;      /* ratio (0.2 = 20%) */
    double CorrelationThreshold; /* 0.5 */
    UINT32 RecomputeMs;
} WDNP_CFG_BUFFERBLOAT;

/* ============================================================ */
/* ★★ Extended Configs — Shaper                                  */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT8  SafetyMarginPct;      /* 95 */
    UINT64 CapacityManualBps;    /* 0 = auto */
    UINT64 CapacityMinBps;
    UINT64 CapacityMaxBps;
    BOOL   PreferBbrBtlBw;
} WDNP_CFG_SHAPER;

/* ============================================================ */
/* ★★ Extended Configs — CAKE-NP (NEW!)                          */
/*                                                              */
/* CAKE در لایه‌ی NP — جایگزین CAKE قدیمی در لایه‌ی relay.       */
/* به Shaper وصل می‌شه و token bucket قدیمی رو جایگزین می‌کنه.   */
/* با QoS Engine (WqeProcessBridge) تداخل نداره.                */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 MaxFlows;
    UINT32 MaxHosts;
    UINT32 FlowLimit;
    UINT32 HostLimit;
    UINT32 FlowQuantum;
    UINT32 HostQuantum;
    UINT32 MemLimitKb;
    UINT8  DiffservMode;       /* 0=none, 1=3tin, 2=4tin, 3=8tin, 4=besteffort */
    UINT8  IsolationMode;      /* 8=triple, 10=host_flow */
    UINT8  NatMode;             /* 0=off, 1=wash, 2=ingress, 3=egress */
    UINT8  AckFilterMode;      /* 0=off, 1=acks, 2=aggressive */
    UINT32 CobaltTargetMs;
    UINT32 CobaltIntervalMs;
    BOOL   EcnEnabled;
    UINT64 BandwidthBps;       /* 0 = auto from BBR */
    UINT32 RttMs;
    BOOL   AutorateIngress;
    UINT16 OverheadBytes;
    UINT8  PtmMode;
    BOOL   EnableMpu;
    UINT16 MpuBytes;
    BOOL   SplitGso;
    UINT32 AckBudgetPerSec;
    BOOL   WashDscp;
    UINT32 FwmarkMask;
        BOOL   AutoCalibrate;
} WDNP_CFG_CAKE_NP;

/* ============================================================ */
/* ★★ Extended Configs — TCP Infer                               */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 Buckets;
    UINT32 TTLMs;
    BOOL   DetectRetransmits;
    BOOL   DetectReorders;
    BOOL   DetectDupAcks;
} WDNP_CFG_TCP_INFER;

/* ============================================================ */
/* ★★ Extended Configs — ACK Compression                         */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 BurstWindowUs;        /* 200 */
    UINT32 BurstThreshold;       /* 3 */
    double CompressionAlertPct;  /* 0.15 */
} WDNP_CFG_ACK_COMPRESS;

/* ============================================================ */
/* ★★ Extended Configs — Fragment                                */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    BOOL   ProcessFirstFragment;
    BOOL   DropNonFirstFragment;
    UINT32 MaxIpv6ExtHeaders;    /* 16 */
} WDNP_CFG_FRAGMENT;

/* ============================================================ */
/* ★★ Extended Configs — PLPMTUD                                 */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT16 BaseMtu;              /* 1200 */
    UINT16 MaxMtu;               /* 1500 */
    UINT16 ConfirmCount;         /* 3 */
    UINT16 FailCount;            /* 2 */
    UINT32 ProbeIntervalMs;      /* 2000 */
    UINT32 ProbeTimeoutMs;       /* 3000 */
    UINT16 TunnelOverheadBytes;  /* 0 */
} WDNP_CFG_PLPMTUD;

/* ============================================================ */
/* ★★ Extended Configs — Congestion Fusion                       */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 RecomputeMs;          /* 200 */
    double WeightRtt;
    double WeightJitter;
    double WeightLoss;
    double WeightEcn;
    double WeightQueue;
    double WeightBufferbloat;
    double WeightAckc;
    double WeightTcpRetx;
    double WeightReorder;
    double WeightShaper;
    double RttHighMs;
    double JitterHighMs;
    double LossHighPct;
    double EcnHighPct;
    double QueueHighDepth;
} WDNP_CFG_FUSION;

/* ============================================================ */
/* ★★ Extended Configs — Deadline                                */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT16 DeadlineBulkMs;       /* 1000 */
    UINT16 DeadlineStreamMs;     /* 200 */
    UINT16 DeadlineVoiceMs;      /* 60 */
    UINT16 DeadlineGamingMs;     /* 40 */
    UINT16 DeadlineRealtimeMs;   /* 20 */
    UINT16 ExpireThresholdMs;    /* 2 */
    UINT16 ExpediteThresholdMs;  /* 8 */
} WDNP_CFG_DEADLINE;

/* ============================================================ */
/* ★★ Extended Configs — Fairness                                */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT64 CapacityPps;          /* initial 100000 */
    UINT64 CapacityBps;          /* initial 125000000 */
    UINT32 ThrottleThresholdPct; /* 150 */
    UINT32 BoostThresholdPct;    /* 30 */
    UINT32 StarvationMs;         /* 2000 */
} WDNP_CFG_FAIRNESS;

/* ============================================================ */
/* ★★ Extended Configs — Fingerprint                             */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 MinSamples;           /* 8 */
    UINT32 ReclassifyMs;         /* 2000 */
} WDNP_CFG_FINGERPRINT;

/* ============================================================ */
/* ★★ Extended Configs — Cadence                                 */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 MinSamples;           /* 20 */
    UINT32 MinConfidence;        /* 60 */
    UINT32 IntervalMinUs;        /* 5000 */
    UINT32 IntervalMaxUs;        /* 200000 */

    /* ★ NEW — Preemptive cadence scheduling
     * When a flow's cadence is detected with confidence >= MinConfidence,
     * we predict its next packet arrival and raise Windows timer resolution
     * to 1ms shortly before that arrival, so the packet is processed with
     * minimal local delay. Measurement + timer boost only — no packet
     * modification, no delay injection, no ACK/sequence tampering. */
    BOOL   EnablePreemption;     /* default TRUE */
    UINT32 PreemptWindowUs;      /* arm timer this many µs before expected arrival; default 3000 (3ms) */
    UINT32 PreemptHitToleranceUs;/* |actual - expected| <= this counts as a "hit"; default 2000 (2ms) */
    UINT32 PreemptGraceMs;       /* hold high-res timer this long after last pending expectation; default 100 */
    UINT32 PreemptMissTimeoutUs; /* if expected time passed by more than this and no packet, mark miss; default 10000 (10ms) */
} WDNP_CFG_CADENCE;

/* ============================================================ */
/* ★★ Extended Configs — Loss Classifier                         */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 MinSamples;           /* 10 */
    UINT32 BurstThreshold;       /* 3 */
    UINT32 TimeoutGap;           /* 100 */
} WDNP_CFG_LOSS_CLASSIFIER;

/* ============================================================ */
/* ★★ Extended Configs — Path Anomaly                            */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 BaselineSamples;      /* 64 */
    UINT32 MinSamples;           /* 15 */
    double ZWarn;                /* 2.0 */
    double ZAnomaly;             /* 3.5 */
    double ZCritical;            /* 5.0 */
    UINT32 MinDurationMs;        /* 1000 */
    UINT32 CooldownMs;           /* 5000 */
} WDNP_CFG_PATH_ANOMALY;

/* ============================================================ */
/* ★★ Extended Configs — Feature Scorer                          */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    BOOL   AutoDisableWeak;
    UINT32 MinEvalTimeMs;        /* 10000 */
    UINT32 HistorySamples;       /* 16 */
} WDNP_CFG_FEATURE_SCORER;

/* ============================================================ */
/* ★★ Extended Configs — Rollback                                */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 MinEvalMs;            /* 3000 */
    UINT32 MaxEvalMs;            /* 30000 */
    UINT32 MaxSlots;             /* 32 */
} WDNP_CFG_ROLLBACK;

/* ============================================================ */
/* ★★ Extended Configs — Profile Selector                        */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 HysteresisTicks;      /* 6 */
    UINT32 MinDwellMs;           /* 15000 */
    UINT32 EvalIntervalMs;       /* 2000 */
} WDNP_CFG_PROFILE;

/* ============================================================ */
/* ★★ Extended Configs — Feature Matrix                          */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 RecomputeMs;          /* 15000 */
    double NegThreshold;         /* -0.15 */
    double PosThreshold;         /* 0.15 */
} WDNP_CFG_FEATURE_MATRIX;

/* ============================================================ */
/* ★★ Extended Configs — Pool                                    */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 SmallCount;
    UINT32 MediumCount;
    UINT32 LargeCount;
} WDNP_CFG_POOL;


/* ============================================================ */
/* ★★ Phase 3 — Cross-Layer                                      */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 HistorySize;           /* default 64 */
    double RttQueueThreshold;     /* default 0.5 */
    double RttPathThreshold;      /* default 0.5 */
    double LossQueueThreshold;    /* default 0.2 */
    double CpuRttThreshold;       /* default 0.6 */
    UINT32 QueueDepthHigh;        /* default 30 */
    UINT32 PathLatencyHighUs;     /* default 2000 */
    UINT32 LossHighPct100;        /* default 100 (1%) */
} WDNP_CFG_CROSSLAYER;

/* ============================================================ */
/* ★★ Phase 3 — Reed-Solomon FEC                                 */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 DefaultK;              /* data blocks, 1..16 */
    UINT32 DefaultM;              /* parity blocks, 1..8 */
    UINT32 MaxFlows;              /* default 256 */
    BOOL   AutoParityFromLoss;
    double LossLowPct;
    double LossHighPct;
} WDNP_CFG_RSFEC;

/* ============================================================ */
/* ★★ Phase 3 — Circuit Breaker                                  */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 ElevatedThresholdPps;  /* default 150000 */
    UINT32 HighThresholdPps;      /* default 300000 */
    UINT32 CriticalThresholdPps;  /* default 600000 */
    UINT32 ElevatedCpuPct;        /* default 60 */
    UINT32 HighCpuPct;            /* default 75 */
    UINT32 CriticalCpuPct;        /* default 90 */
    UINT32 HysteresisMs;          /* default 3000 */
} WDNP_CFG_CIRCUIT_BREAKER;

/* ============================================================ */
/* ★★ Phase 3 — Ablation                                         */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 IntervalMs;            /* default 60000 */
    UINT32 AblationDurationMs;    /* default 10000 */
    UINT32 MinSamples;            /* default 20 */
    double BenefitThreshold;      /* default 5.0 (score delta) */
} WDNP_CFG_ABLATION;

/* ============================================================ */
/* ★★ Phase 4 — DPC Monitor                                      */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 SampleIntervalMs;      /* default 1000 */
    double WarnPct;               /* default 2.0 */
    double HighPct;               /* default 5.0 */
    double CriticalPct;           /* default 10.0 */
    UINT32 HistorySize;           /* default 32 */
} WDNP_CFG_DPC;

/* ============================================================ */
/* ★★ Phase 4 — Internal Path Trace                              */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 SampleEvery;           /* default 16 (1 in N packets) */
    UINT32 RingSamples;           /* default 512 */
    UINT32 HistBins;              /* default 64 */
    BOOL   LogBottleneck;
    UINT32 LogIntervalMs;         /* default 30000 */
} WDNP_CFG_PTI;

/* ============================================================ */
/* ★★ Phase 4 — CPU Steering                                     */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT64 GamingMask;            /* default 0x3 (CPU 0,1) */
    UINT64 BulkMask;              /* default 0xC (CPU 2,3) */
    UINT64 BackgroundMask;        /* default 0xF0 */
    UINT32 GamingThresholdPct;    /* ★★ default 60 */
    UINT32 BulkThresholdPct;      /* ★★ default 60 */
    BOOL   AutoRecomputeFromDpc;
} WDNP_CFG_CPUSTEER;

/* ============================================================ */
/* ★★ Phase 4 — Lock-Free                                        */
/* ============================================================ */
typedef struct {
    BOOL   Enabled;
    UINT32 FreelistCapacity;      /* default 512 */
} WDNP_CFG_LOCKFREE;

#define WDNP_GAME_PORTS_MAX 64u
typedef struct {
    BOOL   Enabled;
    UINT32 IntervalEwmaAlphaPermille;
    UINT32 JitterEwmaAlphaPermille;
    UINT32 IdleResetMs;

    /* ★ NEW — Predictive timer management */
    BOOL   EnablePredictiveTimer;   /* default 1 */
    BOOL   EnablePredictiveTimerWasSet; /* internal INI presence sentinel */

    /* Independent direction gates and adaptive-window controls.
     * IN = RX packets arriving at the gaming client; OUT = TX packets leaving it.
     * Directional keys default to the legacy global values when omitted. */
    BOOL   EnableInbound;
    BOOL   EnableOutbound;
    BOOL   EnableInboundSpinPoll;  /* default 1; affects RX spin-poll only */
    BOOL   EnableInboundSpinPollWasSet; /* internal INI presence sentinel */
    UINT32 InboundInfluencePercent;
    UINT32 OutboundInfluencePercent;
    UINT32 InboundPreemptWindowUs;
    UINT32 OutboundPreemptWindowUs;
    UINT32 InboundAdaptiveWindowMinUs;
    UINT32 InboundAdaptiveWindowMaxUs;
    UINT32 InboundAdaptiveAdjustIntervalMs;
    UINT32 InboundAdaptiveTargetHitRatePct;
    UINT32 InboundAdaptiveMinObservations;
    UINT32 InboundAdaptiveIncreasePct;
    UINT32 InboundAdaptiveDecreasePct;
    UINT32 InboundAdaptiveDecreaseMarginPct;
    UINT32 OutboundAdaptiveWindowMinUs;
    UINT32 OutboundAdaptiveWindowMaxUs;
    UINT32 OutboundAdaptiveAdjustIntervalMs;
    UINT32 OutboundAdaptiveTargetHitRatePct;
    UINT32 OutboundAdaptiveMinObservations;
    UINT32 OutboundAdaptiveIncreasePct;
    UINT32 OutboundAdaptiveDecreasePct;
    UINT32 OutboundAdaptiveDecreaseMarginPct;
    UINT32 PreemptWindowUs;         /* default 4000 (4ms) */
    UINT32 PreemptMissTimeoutUs;    /* default 10000 */
    UINT32 PreemptGraceMs;          /* default 100 */
    UINT32 MinConfidencePct;        /* default 50 */

    /* ============================================================ */
    /* ★★ NEW — Advanced latency reduction techniques (10/10)      */
    /*                                                              */
    /* هر کدام یک تکنیک مستقل برای کاهش local latency.              */
    /* ============================================================ */

    /* SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)
     * requests that Windows keep the system awake while this thread runs.
     * It does not control CPU C-states or guarantee a fixed wakeup reduction. */
    BOOL   EnableExecutionState;       /* default 1 */

    /* Self-tuning preempt window بر اساس hit/miss rate.
     * هر AdaptiveAdjustIntervalMs:
     *   hit_rate < target → window +25%
     *   hit_rate > target+10 → window -16% */
    BOOL   EnableAdaptiveWindow;       /* default 1 */
    UINT32 AdaptiveWindowMinUs;        /* default 1000 (1ms) */
    UINT32 AdaptiveWindowMaxUs;        /* default 20000 (20ms) */
    UINT32 AdaptiveAdjustIntervalMs;   /* default 5000 (5s) */
    UINT32 TickAdjustIntervalMs;       /* GameBubble Tick feedback cadence; 1 preserves legacy behavior */
    UINT32 AdaptiveTargetHitRatePct;   /* default 80 */

    /* Spin-Poll API برای Relay.
     * به‌جای blocking WinDivertRecv، non-blocking poll در busy-loop.
     * اثر: حذف 1-15ms kernel→userland wakeup latency.
     * بزرگ‌ترین کاهش latency محلی قابل دستیابی در userland. */
    BOOL   EnableSpinPollApi;          /* default 1 */
    UINT32 SpinPollLeadUs;             /* default 500; validated/runtime max 6000 us */

    /* VirtualLock ساختار GameBubble در physical RAM.
     * از page fault در حین پنجره‌ی بحرانی جلوگیری می‌کند.
     * نیاز به SeLockMemoryPrivilege یا admin. */
    BOOL   EnableVirtualLock;          /* default 0 (opt-in) */
    UINT32 PredictionMinIntervalUs;
    UINT32 PredictionMaxIntervalUs;
    UINT32 VarianceEwmaAlphaPermille;
    UINT32 PredictionErrorEwmaAlphaPermille;
    UINT32 ArmJitterEwmaAlphaPermille;
    UINT32 ConfidenceMinSamples;
    UINT32 PredictionErrorMinSamples;
    UINT32 ConfidenceMinPredictionErrors;
    UINT32 ConfidenceWindowThresholdPct;
    UINT32 LowConfidenceWindowMultiplier;
    UINT32 BurstIntervalThresholdUs;
    UINT32 BurstMinConsecutiveIntervals;
    UINT32 AdaptiveMinObservations;
    UINT32 AdaptiveIncreasePct;
    UINT32 AdaptiveDecreasePct;
    UINT32 AdaptiveDecreaseMarginPct;
    UINT32 TimerResolutionMs; /* 1..15 ms */
    UINT32 SpinPollMaxWaitMs; /* maximum blocking wait when no RX deadline is near */
    UINT32 SpinEpisodeMaxUs; /* 0 = unlimited; caps continuous spin before event wait */
    LONG   SpinEpisodePriority; /* 0 = preserve thread priority; applied only during spin episode */
    BOOL   SpinUsefulDeferred; /* 1 = classify after packet forward/enqueue; 0 = legacy timing */
    UINT32 SpinMode; /* 0=OFF, 1=CONSERVATIVE (reserved until Task 1.4), 2=FULL */

    /* ═══════════════════════════════════════════════════════════ */
    /* ★★ Phase 3 — High-RTT compensation + precision timer      */
    /* ═══════════════════════════════════════════════════════════ */
    BOOL   EnableHighRttCompensation;
    UINT32 RttBaselineAlphaPermille;
    UINT32 HighRttExtraWindowPermille;
    UINT32 HighRttExtraLeadUs;
    UINT32 HighRttEnterStreak;
    UINT32 HighRttExitStreak;
    UINT32 HighRttHitRateLowPct;
    UINT32 HighRttHitRateHighPct;
    UINT32 HighRttAggPredErrThresholdUs;

    BOOL   EnableNtTimerResolution;
    UINT32 NtTimerResolution100ns;


    BOOL   EnableOutboundSpinPoll;
    BOOL   EnableOutboundSpinPollWasSet; /* internal INI presence sentinel */
    UINT32 OutboundSpinLeadUs;

    /* ═══════════════════════════════════════════════════════════ */
    /* ★★ Round 4 — RTT-adaptive lead for high-ping (100ms+) PVP   */
    /* When EnableRttAdaptiveLead is on and compensation is active, */
    /* the extra spin lead is scaled from the LIVE RTT baseline     */
    /* (gb->RttBaselineEwmaUs) instead of the static HighRttExtra-  */
    /* LeadUs, so 100ms+ ping gets proportionally more lead.        */
    /* ═══════════════════════════════════════════════════════════ */
    BOOL   EnableRttAdaptiveLead;     /* default 0 — opt-in */
    UINT32 PingEstimateMs;            /* manual override; 0 = use live baseline */
    UINT32 RttLeadScalePermille;      /* extra = rtt_us * scale / 1000 (default 150) */
    UINT32 RttLeadCapUs;              /* max extra lead from RTT (default 25000) */
    UINT32 RttLeadFloorUs;            /* min extra lead (default 1500) */
    UINT32 TxLeadBoostUs;             /* extra lead added to outbound/TX path only */

    BOOL   EnableJitterWindow;
    UINT32 JitterWindowKPermille;
    UINT32 JitterWindowFloorUs;
    UINT32 JitterWindowCeilingUs;

    UINT32 ConfidenceHighThresholdPct;
    UINT32 ConfidenceMediumThresholdPct;
    UINT32 MediumConfidenceWindowMultPermille;

    BOOL   EnableLagCorrelation;
    UINT32 LagEwmaAlphaPermille;

    /* Empirical prediction calibration; all tolerances are configurable. */
    BOOL   EnablePredictionCalibration;
    UINT32 CalibrationMinSamples;
    UINT32 CalibrationToleranceFloorUs;
    UINT32 CalibrationTolerancePermille;
    UINT32 CalibrationEwmaAlphaPermille;

    /* Configurable regime-shift and fast-model responsiveness controls. */
    BOOL   EnableChangePointDetection;
    UINT32 ChangePointMinConsecutiveSamples;
    UINT32 ChangePointRelativeThresholdPermille;
    UINT32 ChangePointSigmaMultiplierPermille;
    UINT32 ChangePointAbsoluteThresholdUs;
    UINT32 FastEwmaAlphaFloorPermille;

    /* Fully independent IN/RX and OUT/TX predictor + calibration controls.
     * IN = packets entering the gaming client (RX); OUT = packets leaving it (TX).
     * The loader falls back to legacy global values when a directional INI key
     * is absent, preserving behavior for older configuration files. */
    BOOL   InboundEnablePredictionCalibration;
    UINT32 InboundPredictionAlphaPermille;
    UINT32 InboundTrendBetaPermille;
    UINT32 InboundVarianceEwmaAlphaPermille;
    UINT32 InboundPredictionErrorEwmaAlphaPermille;
    UINT32 InboundFastEwmaAlphaFloorPermille;
    UINT32 InboundPredictionMinIntervalUs;
    UINT32 InboundPredictionMaxIntervalUs;
    UINT32 InboundPredictionErrorMinSamples;
    UINT32 InboundConfidenceMinSamples;
    UINT32 InboundConfidenceMinPredictionErrors;
    UINT32 InboundCalibrationMinSamples;
    UINT32 InboundCalibrationToleranceFloorUs;
    UINT32 InboundCalibrationTolerancePermille;
    UINT32 InboundCalibrationEwmaAlphaPermille;
    BOOL   InboundEnableChangePointDetection;
    UINT32 InboundChangePointMinConsecutiveSamples;
    UINT32 InboundChangePointRelativeThresholdPermille;
    UINT32 InboundChangePointSigmaMultiplierPermille;
    UINT32 InboundChangePointAbsoluteThresholdUs;
    /* Complete pre/post-64641ad behavior selector, independent per direction. */
    UINT32 InboundUseResetBasedModelLogic; /* 0=legacy, 1=reset-based, 2=reset-based alias, 3=hybrid */
    UINT32 OutboundUseResetBasedModelLogic; /* 0=legacy, 1=reset-based, 2=burst/change-point only, 3=hybrid */
    UINT32 L2TechniqueDisableMask; /* D7 bits 0..28; bit 21 restores confidence gating */
    /* New per-direction expert selectors; 0=Off, 1=Shadow, 2=Active. */
    UINT32 TechKalmanInboundMode;
    UINT32 TechKalmanOutboundMode;
    UINT32 TechConformalInboundMode;
    UINT32 TechConformalOutboundMode;
    UINT32 TechHazardInboundMode;
    UINT32 TechHazardOutboundMode;
    UINT32 TechBocpdInboundMode;
    UINT32 TechBocpdOutboundMode;
    UINT32 TechFixedShareInboundMode;
    UINT32 TechFixedShareOutboundMode;
    UINT32 TechConditionalInboundMode;
    UINT32 TechConditionalOutboundMode;
    /* Selector 2 is now the isolated unrestricted union for both directions. */
    BOOL   OutboundEnablePredictionCalibration;
    UINT32 OutboundPredictionAlphaPermille;
    UINT32 OutboundTrendBetaPermille;
    UINT32 OutboundVarianceEwmaAlphaPermille;
    UINT32 OutboundPredictionErrorEwmaAlphaPermille;
    UINT32 OutboundFastEwmaAlphaFloorPermille;
    UINT32 OutboundPredictionMinIntervalUs;
    UINT32 OutboundPredictionMaxIntervalUs;
    UINT32 OutboundPredictionErrorMinSamples;
    UINT32 OutboundConfidenceMinSamples;
    UINT32 OutboundConfidenceMinPredictionErrors;
    UINT32 OutboundCalibrationMinSamples;
    UINT32 OutboundCalibrationToleranceFloorUs;
    UINT32 OutboundCalibrationTolerancePermille;
    UINT32 OutboundCalibrationEwmaAlphaPermille;
    BOOL   OutboundEnableChangePointDetection;
    UINT32 OutboundChangePointMinConsecutiveSamples;
    UINT32 OutboundChangePointRelativeThresholdPermille;
    UINT32 OutboundChangePointSigmaMultiplierPermille;
    UINT32 OutboundChangePointAbsoluteThresholdUs;

    /* Direction-specific jitter scaling and confidence-window policy. */
    BOOL   InboundEnableJitterWindow;
    UINT32 InboundJitterWindowKPermille;
    UINT32 InboundJitterWindowFloorUs;
    UINT32 InboundJitterWindowCeilingUs;
    UINT32 InboundConfidenceHighThresholdPct;
    UINT32 InboundConfidenceMediumThresholdPct;
    UINT32 InboundMediumConfidenceWindowMultPermille;
    UINT32 InboundConfidenceWindowThresholdPct;
    UINT32 InboundLowConfidenceWindowMultiplier;
    BOOL   OutboundEnableJitterWindow;
    UINT32 OutboundJitterWindowKPermille;
    UINT32 OutboundJitterWindowFloorUs;
    UINT32 OutboundJitterWindowCeilingUs;
    UINT32 OutboundConfidenceHighThresholdPct;
    UINT32 OutboundConfidenceMediumThresholdPct;
    UINT32 OutboundMediumConfidenceWindowMultPermille;
    UINT32 OutboundConfidenceWindowThresholdPct;
    UINT32 OutboundLowConfidenceWindowMultiplier;

    /* Independent per-direction spin lead and RTT-scaled compensation. */
    UINT32 InboundSpinLeadUs;
    UINT32 InboundHighRttExtraLeadUs;
    BOOL   InboundEnableRttAdaptiveLead;
    UINT32 InboundRttLeadScalePermille;
    UINT32 InboundRttLeadCapUs;
    UINT32 InboundRttLeadFloorUs;
    UINT32 OutboundHighRttExtraLeadUs;
    BOOL   OutboundEnableRttAdaptiveLead;
    UINT32 OutboundRttLeadScalePermille;
    UINT32 OutboundRttLeadCapUs;
    UINT32 OutboundRttLeadFloorUs;
    UINT32 InboundHighRttExtraWindowPermille;
    UINT32 OutboundHighRttExtraWindowPermille;

    /* Direction-specific flow idle, missed-deadline and burst classification. */
    UINT32 InboundIdleResetMs;
    UINT32 OutboundIdleResetMs;
    UINT32 InboundPreemptMissTimeoutUs;
    UINT32 OutboundPreemptMissTimeoutUs;
    UINT32 InboundBurstIntervalThresholdUs;
    UINT32 OutboundBurstIntervalThresholdUs;
    UINT32 InboundBurstMinConsecutiveIntervals;
    UINT32 OutboundBurstMinConsecutiveIntervals;
    UINT32 InboundMinConfidencePct;
    UINT32 OutboundMinConfidencePct;

    /* Optional robust clipping of Holt/Fast interval-model inputs only. */
    BOOL   EnableRobustStatistics;
    /* L3-only opt-in to reuse the existing MAD clipper without changing L0/L1/L2. */
    BOOL   L3EnableRobustStatistics;
    /* L3-only regime-3 winner selection when one trained expert clearly dominates. */
    BOOL   L3EnableBestExpertOverride;
    /* L3-only Cycle expert candidate gate; does not affect Logic 0/1/2. */
    BOOL   L3EnableCycleExpert;
    BOOL   InboundL3UseFastFirst8Fallback;
    BOOL   OutboundL3UseFastFirst8Fallback;
    /* L3-only earlier eligibility deadline: k/1000 of regime residual sigma; 0 disables. */
    UINT32 L3DeadlineSigmaKPermille;
    /* CV reference in permille; k scales linearly below this residual CV. */
    UINT32 L3DeadlineCvReferencePermille;
    UINT32 RobustStatisticsWindowSamples;
    UINT32 RobustOutlierMadMultiplierPermille;

    /* Optional confidence-scaled spin lead with per-direction hysteresis. */
    BOOL   EnableConfidenceLead;
    UINT32 ConfidenceLeadHysteresisTicks;

    /* Optional bounded slow-timescale interval predictor. */
    BOOL   EnableLongTimescalePrediction;
    /* L3-only opt-in: reuse the existing slow cadence expert without changing L0/L1/L2. */
    BOOL   L3EnableLongTimescaleExpert;
    UINT32 LongTimescaleAlphaPermille;
    UINT32 LongTimescaleMinSamples;
    UINT32 LongTimescaleMaxWeightPermille;

    /* Optional absolute-time phase-locked UDP predictor. */
    BOOL   EnablePhaseLockedPrediction;
    UINT32 PhasePllFrequencyAlphaPermille;
    UINT32 PhasePllPhaseAlphaPermille;
    UINT32 PhasePllMaxCorrectionUs;
    UINT32 PhasePllMinSamples;

    /* Optional Bayesian posterior-weighted UDP ensemble. */
    BOOL   EnableBayesianEnsemble;
    /* Opt-in best-of-recent selection across Holt/Fast/Long/PLL after all are trained. */
    BOOL   EnableBestOfEnsemble;
    BOOL   EnableConfidenceLeadTier0Fix;
    BOOL   EnableLeadHardCeilingExt;
    UINT32 SpinLeadHardMaxUs;          /* 0 = legacy ceiling */
    UINT32 InboundSpinLeadHardMaxUs;   /* 0 = generic or legacy */
    UINT32 OutboundSpinLeadHardMaxUs;  /* 0 = generic or legacy */
    UINT32 BayesianMinSamples;
    UINT32 MaxModelSharePermille; /* cap long-timescale model share; 1000 preserves legacy */

    /* Optional outcome-driven spin-poll lead feedback; disabled by default. */
    BOOL   EnableSpinPollFeedback;
    UINT32 SpinPollFeedbackMinEpisodes;
    UINT32 SpinPollFeedbackEmptyPollThreshold;
    UINT32 SpinPollFeedbackMaxBusyUs;
    UINT32 SpinPollFeedbackAdjustStepUs;
    LONG   SpinFbLeadFloorUs; /* signed lower bound for feedback lead adjustment; default -2000 */

    /* Opt-in fallback for a stable tick only when the packet-path forecast is invalid. */
    BOOL   EnableStableTickFallback;
    /* Restore old cadence snapping in Tick; default enabled, only for already-eligible flows and active spin mode. */
    /* Current T2 rollout override: default OFF until performance acceptance; explicit INI=1 opts in. */
    BOOL   EnableStableTickAnchor;
    /* Additional GameBubble predictors, confidence controls and spin-poll policy. */
    UINT32 MinIntervalUs;
    UINT32 MaxIntervalUs;
    BOOL   EnableWilsonConfidenceCalibration;
    UINT32 CalibrationWilsonZPermille;
    UINT32 CalibrationWilsonMinEffectiveSamples;
    BOOL   EnablePredictionErrorRecovery;
    UINT32 RecoveryWarmupSamples;
    UINT32 RecoveryErrorThresholdUs;
    UINT32 RecoveryErrorTolerancePermille;
    UINT32 RecoveryMaxConfidencePermille;
    UINT32 SpinPollMaxIter;
    UINT32 SpinPollMaxDurationUs;
    UINT32 RttCompensationThresholdMs;
    BOOL   EnablePreciseTimerWake;
    UINT32 PreciseTimerLeadUs;
    UINT32 PreciseTimerMaxWaitMs;
    BOOL   EnableLagPatternCorrelation;
    UINT32 LagPatternMinPairs;
    UINT32 LagPatternMaxPairSkewUs;
    UINT32 LagPatternMinAbsCorrelationPermille;
    UINT32 LagPatternErrorAlphaPermille;
    UINT32 LagPatternMaxWeightPermille;
    UINT32 LagPatternMinErrorImprovementPermille;
    BOOL   EnableAr2Prediction;
    UINT32 Ar2AlphaPermille;
    UINT32 Ar2MinSamples;
    UINT32 Ar2MinErrorSamples;
    UINT32 Ar2MaxWeightPermille;
    UINT32 Ar2MinErrorImprovementPermille;
    BOOL   EnableAdaptiveModelSelection;
    UINT32 ModelSelectionMinSamples;
    UINT32 ModelSelectionMinImprovementPermille;
    UINT32 ModelSelectionHysteresisSamples;
    BOOL   EnableEnsembleDisagreementGuard;
    UINT32 EnsembleDisagreementMinModelSamples;
    UINT32 EnsembleDisagreementMinSpreadPermille;
    UINT32 EnsembleDisagreementPenaltyScalePermille;
    UINT32 EnsembleDisagreementMaxPenaltyPermille;
    BOOL   EnableSpinPollDiagnostics;
    BOOL   EnableSpinPollCpuBudget;
    UINT32 SpinPollCpuBudgetUsPerWindow;
    UINT32 SpinPollCpuBudgetWindowMs;
    BOOL   EnableAdaptiveSpinPollDuration;
    UINT32 SpinPollDurationMinUs;
    UINT32 SpinPollDurationMaxUs;
    UINT32 SpinPollDurationAdjustStepUs;
    UINT32 SpinPollDurationMinEpisodes;
    BOOL   EnableInboundTailErrorLead;
    BOOL   EnableOutboundTailErrorLead;
    UINT32 TailErrorLeadScalePermille;
    UINT32 TailErrorLeadCapUs;
    UINT32 TailErrorLeadWindowSamples;
    UINT32 TailErrorLeadPercentilePermille;

    /* Opt-in, metadata-only packet trace capture; disabled by default. */
    BOOL   TrafficTraceEnabled;
    CHAR   TrafficTraceDirectory[260];

    /* Shared Pattern Memory; both directions default Off. */
    UINT32 PatternMemoryInboundMode;  /* 0=Off, 1=Shadow, 2=Active */
    UINT32 PatternMemoryOutboundMode; /* 0=Off, 1=Shadow, 2=Active */
    UINT32 PatternMemoryBlendMode;    /* 0=Off, 1=Shadow, 2=Active */
    BOOL   PatternMemoryDriftGuard;   /* Per-flow 16-sample compare; 256-packet shadow */
    BOOL   PatternMemoryColdArm;
    UINT32 PatternMemoryColdPackets;
    UINT32 PatternMemoryGapSplitUs;
    UINT32 PatternMemoryMinBursts;
    UINT32 PatternMemoryMinSessions;
    UINT32 PatternMemoryMaxCvPermille;
    UINT32 PatternMemoryDecayPermille; /* default 900; 0..1000 */
    UINT32 PatternMemoryTrainingIntervalSeconds; /* default 600; 1..86400 */
    UINT32 PatternMemoryTrainingTimeoutSeconds;  /* default 300; 1..3600 */
    CHAR   PatternMemoryDatabasePath[260];
} WDNP_CFG_GAME_BUBBLE;

/* ============================================================ */
/* Master Config                                                 */
/* ============================================================ */
typedef struct {
    /* [NP] */
    BOOL   Enabled;
    BOOL   EnableFastPath;
    BOOL   EnableQosMarking;
    BOOL   EnableQosMarkingGaming; /* explicit opt-in; default preserves game pass-through */
    BOOL   EnablePacing;
    BOOL   EnableFec;
    BOOL   EnableReliability;
    BOOL   EnableCoalescingControl;
    BOOL   EnableFloodGuard;
    BOOL   EnableMtuManager;
    BOOL   EnableNoDelay;
    BOOL   EnableSystemTweaks;
    BOOL   EnableProcessOptimizer;

    /* Sections */
    WDNP_CFG_CONNECTION_CORE  ConnectionCore;
    WDNP_CFG_ACK_MANAGER      AckManager;
    WDNP_CFG_RETRANSMISSION   Retransmission;
    WDNP_CFG_WINDOW_BUFFER    WindowBuffer;
    WDNP_CFG_CONGESTION       Congestion;
    WDNP_CFG_KEEPALIVE_QOS    KeepaliveQos;
    WDNP_CFG_PACKET_UTILS     PacketUtils;
    WDNP_CFG_CORE_ONLY        CoreOnly;

    /* ★ NEW sections */
    WDNP_CFG_ADAPTIVE         Adaptive;
    WDNP_CFG_RTT_TRACKER      RttTracker;
    WDNP_CFG_PROCESS          Process;
    WDNP_CFG_DEDUP            Deduplication;
    WDNP_CFG_ADAPTIVE_FEC     AdaptiveFec;
    WDNP_CFG_BBR              Bbr;
    WDNP_CFG_ECN              Ecn;
    WDNP_CFG_QUEUE            Queue;
    WDNP_CFG_STATS            Stats;

    /* ★★ Extended sections */
    WDNP_CFG_PATH_TRACE       PathTrace;
    WDNP_CFG_QUEUE_RESIDENCE  QueueResidence;
    WDNP_CFG_BUFFERBLOAT      Bufferbloat;
    WDNP_CFG_SHAPER           ShaperCfg;
    WDNP_CFG_CAKE_NP          CakeNpCfg;      /* ★ NEW — CAKE در لایه‌ی NP */
    WDNP_CFG_TCP_INFER        TcpInfer;
    WDNP_CFG_ACK_COMPRESS     AckCompress;
    WDNP_CFG_FRAGMENT         Fragment;
    WDNP_CFG_PLPMTUD          PlpmtudCfg;
    WDNP_CFG_FUSION           FusionCfg;
    WDNP_CFG_DEADLINE         DeadlineCfg;
    WDNP_CFG_FAIRNESS         FairnessCfg;
    WDNP_CFG_FINGERPRINT      FingerprintCfg;
    WDNP_CFG_CADENCE          CadenceCfg;
    WDNP_CFG_LOSS_CLASSIFIER  LossClassifierCfg;
    WDNP_CFG_PATH_ANOMALY     PathAnomalyCfg;
    WDNP_CFG_FEATURE_SCORER   FeatureScorerCfg;
    WDNP_CFG_ROLLBACK         RollbackCfg;
    WDNP_CFG_PROFILE          ProfileCfg;
    WDNP_CFG_FEATURE_MATRIX   FeatureMatrixCfg;
    WDNP_CFG_POOL             PoolCfg;
        
            /* ★★ Phase 3-4 */
    WDNP_CFG_CROSSLAYER       CrossLayerCfg;
    WDNP_CFG_RSFEC            RsFecCfg;
    WDNP_CFG_CIRCUIT_BREAKER  CircuitBreakerCfg;
    WDNP_CFG_ABLATION         AblationCfg;
    WDNP_CFG_DPC              DpcCfg;
    WDNP_CFG_PTI              PtiCfg;
    WDNP_CFG_CPUSTEER         CpuSteerCfg;
    WDNP_CFG_LOCKFREE         LockfreeCfg;
    WDNP_CFG_GAME_BUBBLE      GameBubble;

    /* [Advanced] */
    UINT32 ConfigReloadIntervalMs;
    UINT32 LogLevel;
} WDNP_CONFIG;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

VOID WinDivertNpConfigDefaults(WDNP_CONFIG *out);
BOOL WinDivertNpConfigLoad(WDNP_CONFIG *out, const char *path);
const char *WinDivertNpConfigLastValidationError(VOID);
BOOL WinDivertNpConfigValidate(WDNP_CONFIG *io);
BOOL WinDivertNpConfigGetDllDir(char *out, UINT out_len);

const void *WinDivertNpSharedCfg(VOID);

BOOL  WinDivertNpConfigIsGamePort(UINT16 port);
UINT8 WinDivertNpConfigDscpForPort(const WDNP_CONFIG *cfg, UINT16 port);

/* ★ System tweaks + process optimization */
BOOL WinDivertNpApplySystemTweaks(const WDNP_CONFIG *cfg);
BOOL WinDivertNpOptimizeProcess(const WDNP_CONFIG *cfg, UINT32 process_id);
BOOL WinDivertNpDisableNicOffloads(const WDNP_CONFIG *cfg, UINT32 if_index);

#ifdef __cplusplus
}
#endif
#endif
