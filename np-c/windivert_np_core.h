#ifndef __WINDIVERT_NP_CORE_H
#define __WINDIVERT_NP_CORE_H

#include "windivert_np.h"
#include "windivert_np_config.h"
#include "windivert_np_flow.h"
#include "windivert_np_ack_tracker.h"
#include "windivert_np_reliability.h"
#include "windivert_np_coalesce.h"
#include "windivert_np_flood_guard.h"
#include "windivert_np_mtu_manager.h"
#include "windivert_np_nodelay.h"

/* ★ ماژول‌های تحلیلی پایه */
#include "windivert_np_rtt.h"
#include "windivert_np_process.h"
#include "windivert_np_dedup.h"
#include "windivert_np_adaptive.h"
#include "windivert_np_bbr.h"
#include "windivert_np_ecn.h"
#include "windivert_np_queue.h"

/* ★★ Extended Analyzers & Controllers */
#include "windivert_np_path_trace.h"
#include "windivert_np_queue_residence.h"
#include "windivert_np_bufferbloat.h"
#include "windivert_np_shaper.h"
#include "windivert_np_cake.h"          /* ★ NEW — CAKE در لایه‌ی NP */
#include "windivert_np_tcp_infer.h"
#include "windivert_np_ack_compress.h"
#include "windivert_np_fragment.h"
#include "windivert_np_plpmtud.h"
#include "windivert_np_congestion_fusion.h"
#include "windivert_np_deadline.h"
#include "windivert_np_fairness.h"
#include "windivert_np_fingerprint.h"
#include "windivert_np_cadence.h"
#include "windivert_np_loss_classifier.h"
#include "windivert_np_path_anomaly.h"
#include "windivert_np_feature_score.h"
#include "windivert_np_rollback.h"
#include "windivert_np_profile.h"
#include "windivert_np_feature_matrix.h"
#include "windivert_np_pool.h"
#include "windivert_np_crosslayer.h"
#include "windivert_np_rs_fec.h"
#include "windivert_np_circuit_breaker.h"
#include "windivert_np_ablation.h"
#include "windivert_np_lockfree.h"
#include "windivert_np_dpc.h"
#include "windivert_np_pathtrace_internal.h"
#include "windivert_np_cpusteer.h"
#include "windivert_np_gamebubble.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_CORE_MAX_PENDING_ACKS  256u

/* ============================================================ */
/* Core                                                          */
/* ============================================================ */

typedef struct WDNP_CORE {
    WDNP_CONFIG         Cfg;
    BOOL                Inited;
    volatile LONG       Stopping;       /* ★ برای shutdown امن */
    volatile LONG       RelayFakeIp;
    volatile LONG       RelayRealIp;
        
    /* ---- ماژول‌های اصلی ---- */
    WDNP_FLOW_TABLE     Flows;
    WDNP_ACK_TRACKER    AckTracker;
    WDNP_RELIABILITY    Reliability;
    WDNP_COALESCE       Coalesce;
    WDNP_FLOOD_GUARD    FloodGuard;
    WDNP_MTU_MANAGER    Mtu;
    WDNP_NODELAY        NoDelay;

    /* ---- ماژول‌های تحلیلی پایه ---- */
    WDNP_RTT_TRACKER       Rtt;
    WDNP_PROC_CLASSIFIER   Proc;
    WDNP_DEDUP             Dedup;

    /* ---- مغز متفکر ---- */
    WDNP_ADAPTIVE          Adaptive;

    /* ---- کنترل ازدحام و AQM ---- */
    WDNP_BBR               Bbr;
    WDNP_ECN               Ecn;
    WDNP_QUEUE             Queue;

    /* ---- ★★ Extended: Analysis ---- */
    WDNP_PATH_TRACE         PathTrace;
    WDNP_QUEUE_RESIDENCE    QueueResidence;
    WDNP_BUFFERBLOAT        Bufferbloat;
    WDNP_TCP_INFER          TcpInfer;
    WDNP_ACK_COMPRESS       AckCompress;
    WDNP_FINGERPRINT        Fingerprint;
    WDNP_CADENCE            Cadence;
    WDNP_LOSS_CLASSIFIER    LossClassifier;
    WDNP_PATH_ANOMALY       PathAnomaly;

    /* ---- ★★ Extended: Control ---- */
    WDNP_SHAPER             Shaper;
    WDNP_CAKE               *CakeNp;        /* Core-owned CAKE instance; active packet path is direct */
    volatile LONG64         CakeLastCoordMs;
    volatile LONG64         CakeLastBbrBtlBwBps;
    volatile LONG           CakeLastBufferbloatSeverity;
    WDNP_PLPMTUD            Plpmtud;
    WDNP_CONGESTION_FUSION  Fusion;
    WDNP_DEADLINE           Deadline;
    WDNP_FAIRNESS           Fairness;
    WDNP_PROFILE_SELECTOR   Profile;

    /* ---- ★★ Extended: Self-tuning ---- */
    WDNP_FEATURE_SCORER     FeatureScorer;
    WDNP_ROLLBACK           Rollback;
    WDNP_FEATURE_MATRIX     FeatureMatrix;

    /* ---- ★★ Extended: Performance ---- */
    WDNP_POOL_SET           Pool;
        
    /* ---- ★★ Cross-Layer ---- */
    WDNP_CROSSLAYER         CrossLayer;
        
    /* ---- ★★ Phase 3: Deep capabilities ---- */
    WDNP_RS_FEC             RsFec;
    WDNP_CIRCUIT_BREAKER    CircuitBreaker;
    WDNP_ABLATION           Ablation;

    /* ---- ★★ Phase 4: Performance ---- */
    WDNP_DPC                Dpc;
    WDNP_PTI                Pti;
    WDNP_CPUSTEER           CpuSteer;
	
	WDNP_GAMEBUBBLE         GameBubble;     /* ★ NEW — predictive timer */

    /* ★★ lockfree ACK freelist */
    WDNP_FREELIST           AckFreelist;

    /* ---- ★★ Wiring state ---- */
    UINT64                  LastLoadBytes;      /* bytes counter for Bps */
    volatile LONG64         BytesProcessedTotal;/* for load Bps */
    UINT64                  LastFeatureEvalMs;  /* for auto-disable throttle */
    UINT64                  LastPlpmtudProbeMs; /* for probe scheduling */

    /* ★★ Rollback slot برای Adaptive */
    UINT32                  AdaptiveRollbackSlotId;
    WDNP_RB_SNAPSHOT        AdaptiveLastSnapshot;

    /* Outbound ACKs queued for the caller to emit */
    WDNP_ACK_PACKET     PendingAcks[WDNP_CORE_MAX_PENDING_ACKS];
    UINT32              PendingAckCount;

    /* Retransmit payload copies with the original IPv4 tuple, sequence,
     * and exact payload length. Relay owns each Payload and must release
     * it with HeapFree after reinjection or a terminal send failure. */
    #define WDNP_CORE_MAX_PENDING_RETX  64u
    WDNP_RETX_PACKET    PendingRetransmits[WDNP_CORE_MAX_PENDING_RETX];
    UINT32              PendingRetransmitCount;
    CRITICAL_SECTION    RetxLock;

    /* Counters */
    volatile LONG64     PacketsProcessed;
    volatile LONG64     PacketsDropped;
    volatile LONG64     PacketsPaced;
    volatile LONG64     BytesOptimized;
    /* Passive timing observer for game-class flows; counters only. */
    volatile LONG64     GamePacketsTx;
    volatile LONG64     GamePacketsRx;
    volatile LONG64     GameBytesTx;
    volatile LONG64     GameBytesRx;
    volatile LONG64     GameTxIntervalSumUs;
    volatile LONG64     GameRxIntervalSumUs;
    volatile LONG64     GameTxIntervalSamples;
    volatile LONG64     GameRxIntervalSamples;
    volatile LONG64     GameTxIntervalMaxUs;
    volatile LONG64     GameRxIntervalMaxUs;
    /* Aggregate EWMA across all game flows — the "current network timing
     * state" snapshot. Updated alongside per-flow EWMA in
     * npcore_observe_game_packet via atomic CAS. Read by stats JSON and
     * (future) Adaptive/Shaper consumers without holding any flow lock. */
    volatile LONG64     GameTxIntervalEwmaUs;
    volatile LONG64     GameRxIntervalEwmaUs;
    volatile LONG64     GameTxJitterEwmaUs;
    volatile LONG64     GameRxJitterEwmaUs;

    /* Stats shortcuts */
    UINT32              LastLoadPps;    /* آخرین نرخ پکت محاسبه‌شده */
    UINT32              LastLoadBps;
    UINT64              LastLoadCalcMs;
    UINT64              LastMaintenanceMs; /* bounded stale-table maintenance cadence */

    /* Tick throttling / single-owner maintenance execution.
     * Relay's periodic worker owns the tick; packet processing never
     * enters this routine. */
    volatile LONG       TickCounter;
    volatile LONG       TickRunning;
    UINT32              TickInterval;

    CRITICAL_SECTION    Lock;
} WDNP_CORE;


/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL                WdnpCoreInit(WDNP_CORE *c, const char *config_path);
VOID                WdnpCoreDestroy(WDNP_CORE *c);

BOOL                WdnpCoreReloadConfig(WDNP_CORE *c);

WDNP_PACKET_ACTION  WdnpCoreProcessL3(WDNP_CORE *c, UINT8 *raw, UINT len);
WDNP_PACKET_ACTION  WdnpCoreProcessL3Ex(WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id);
WDNP_PACKET_ACTION  WdnpCoreProcessL3Dir(WDNP_CORE *c, UINT8 *raw, UINT len,
                                          UINT64 context_id, UINT8 direction);
WDNP_PACKET_ACTION  WdnpCoreProcessL3DirMapped(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip);
BOOL                WdnpCoreObserveGameBubbleCaptureAt(
    WDNP_CORE *c, const UINT8 *raw, UINT len, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, UINT64 capture_time_us,
    BOOL pre_nat);
BOOL                WdnpCoreIsGameFlow(
    WDNP_CORE *c, UINT32 src_ip, UINT16 src_port,
    UINT32 dst_ip, UINT16 dst_port, UINT8 protocol, BOOL outbound);
WDNP_PACKET_ACTION  WdnpCoreProcessL3DirMappedAt(
    WDNP_CORE *c, UINT8 *raw, UINT len, UINT64 context_id, UINT8 direction,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, UINT64 capture_time_us);
WDNP_PACKET_ACTION  WdnpCoreProcessL2(WDNP_CORE *c, UINT8 *raw, UINT len);

VOID                WdnpCoreTick(WDNP_CORE *c);

UINT32              WdnpCorePopPendingAcks(WDNP_CORE *c,
                                            WDNP_ACK_PACKET *out,
                                            UINT32 max_out);

VOID                WdnpCoreFreeAckPacket(WDNP_ACK_PACKET *p);

/*
 * Pop queued retransmit records. Each record contains the original IPv4
 * tuple, internal sequence number, exact payload length and a HeapAlloc
 * payload copy. Caller frees each Payload with HeapFree.
 */
UINT32              WdnpCorePopPendingRetransmits(WDNP_CORE *c,
                                                    WDNP_RETX_PACKET *out,
                                                    UINT32 max_out);

/* ============================================================ */
/* JSON diagnostics                                              */
/* ============================================================ */

char               *WdnpCoreStatsJson(WDNP_CORE *c);
char               *WdnpCoreSystemTweaksJson(WDNP_CORE *c);

/* ============================================================ */
/* Internal helpers                                              */
/* ============================================================ */

BOOL WdnpCoreParseIpv4(const UINT8 *raw, UINT len,
                        UINT    *out_ihl,
                        UINT    *out_l4_off,
                        UINT8   *out_proto,
                        UINT32  *out_src_ip,
                        UINT32  *out_dst_ip,
                        UINT16  *out_src_port,
                        UINT16  *out_dst_port);

BOOL WdnpCoreParseIpv6(const UINT8 *raw, UINT len,
                        UINT    *out_l4_off,
                        UINT8   *out_proto,
                        UINT8   *out_src_ip,
                        UINT8   *out_dst_ip,
                        UINT16  *out_src_port,
                        UINT16  *out_dst_port);

/* ============================================================ */
/* 5-tuple shorthand                                             */
/* ============================================================ */

typedef struct {
    UINT32  SrcIp;
    UINT32  DstIp;
    UINT16  SrcPort;
    UINT16  DstPort;
    UINT8   Proto;
} WDNP_TUPLE4;

/* ============================================================ */
/* ★★ Dequeue — برای CAKE pacing                                */
/* ============================================================ */

typedef struct {
    UINT8  *PktData;     /* caller مالک است — باید HeapFree کند */
    UINT32  PktLen;
    UINT32  PaceUs;
    UINT32  FlowHash;
    UINT64  ContextId;
    UINT64  PaceAtNs;
    UINT8   Dropped; /* no PktData; release ContextId's Relay metadata */
} WDNP_DEQUEUED_PACKET;

UINT32 WdnpCoreDequeue(WDNP_CORE *c,
                        WDNP_DEQUEUED_PACKET *out,
                        UINT32 max_out,
                        UINT64 now_ms);

/* ★ قبل از WdnpCoreDestroy صدا بزن — thread-safe */
VOID   WdnpCoreBeginStop(WDNP_CORE *c);

#ifdef __cplusplus
}
#endif
#endif