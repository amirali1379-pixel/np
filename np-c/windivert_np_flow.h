#ifndef __WINDIVERT_NP_FLOW_H
#define __WINDIVERT_NP_FLOW_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_FLOW_BUCKETS   16384u

typedef struct WDNP_FLOW {
    WDNP_FLOW_KEY       Key;
    SRWLOCK             PacketLock; /* serialize mutable per-flow packet state */
    WDNP_FLOW_STATE     State;

    UINT64              CreatedAtMs;
    UINT64              LastActivityMs;
    UINT64              PacketsObserved; /* serialized by PacketLock */
    /* Transparent game timing observation; never used to alter packet bytes or timing. */
    UINT64              GameLastTxUs;
    UINT64              GameLastRxUs;
    UINT64              GameTxIntervalEwmaUs;
    UINT64              GameRxIntervalEwmaUs;
    UINT64              GameTxJitterEwmaUs;
    UINT64              GameRxJitterEwmaUs;

    UINT64              FinWaitDeadlineMs;
    UINT64              AbortDeadlineMs;
    UINT32              ConnectTimeoutMs;
    UINT32              UserTimeoutMs;
    UINT64              ConnectDeadlineMs;
    UINT64              PersistDeadlineMs;
    UINT64              LingerDeadlineMs;
    UINT64              UserTimeoutDeadlineMs;

    UINT32              AbortTimeoutMs;
    UINT32              PersistTimeoutMs;
    UINT32              LingerTimeoutMs;
    BOOL                LingerEnabled;

    UINT64              TxSeq;
    UINT64              RxSeq;
    UINT64              HighestRx;

    UINT32              Cwnd;
    UINT32              Ssthresh;
    double              RttMs;
    UINT32              LossCount;
    UINT64              Retransmits;

    UINT64              PacketsSent;
    UINT64              PacketsReceived;
    UINT64              BytesSent;
    UINT64              BytesReceived;
    UINT64              AcksSent;
    UINT64              AcksReceived;

    BOOL                ReliabilityEnabled;
    BOOL                FecEnabled;
    UINT8               FecRatio;
    UINT8               AckInterval;
    double              RetransmitTimeoutMs;
    UINT8               DscpValue;
    BOOL                DfBit;
    UINT8               TtlValue;
    UINT32              SndBufSize;
    UINT32              RcvBufSize;
    BOOL                DynamicBufferScaling;
    UINT16              Mss;              /* ★ NEW */
    UINT16              Mtu;              /* ★ NEW */

    /* ★ NEW — Pacing */
    volatile LONG64     PacingTokens;
    volatile LONG64     PacingLastRefillMs;
        
            /* ★★ CPU Steering */
    UINT8               CpuClass;        /* WDNP_CPU_CLASS */
    UINT8               _pad_cpu[3];

    /* ★ NEW — AQM */
    volatile LONG       QueueDepth;

    /* ★ NEW — Process priority */
    UINT32              OwnerProcessId;
    BOOL                ProcessOptimized;
    /* FIX (Valorant): cached process kind so the hot path can skip
     * policy modifications for anti-cheat traffic without re-querying
     * the process table on every packet. Set once when the flow is
     * first classified in WdnpCoreProcessL3Ex. */
    UINT8               OwnerProcessKind;   /* WDNP_PROC_KIND */
    UINT8               _pad_opk[3];

    /* ★ NEW — Rate limiting */
    volatile LONG64     RateTokens;
    volatile LONG64     RateLastRefillMs;

    volatile LONG       RefCount;
    BOOL                Retired;
    struct WDNP_FLOW   *Next;
} WDNP_FLOW;

typedef struct {
    WDNP_FLOW          *Buckets[WDNP_FLOW_BUCKETS];
    UINT32              Count;
    UINT32              PeakCount;
    WDNP_CONFIG        *Cfg;

    WDNP_FLOW          *FreeList;
    WDNP_FLOW          *Retired;
    UINT32              FreeCount;
    UINT32              CleanupCursor;

    struct WDNP_HOST_ENTRY {
        UINT32  SrcIP;
        UINT32  FlowCount;
        UINT32  HalfOpenCount;
        UINT32  OrphanCount;
        UINT64  LastSeenMs;
        BOOL    InUse;

        /* ★ NEW — per-host rate limiting */
        volatile LONG64 RateTokens;
        volatile LONG64 RateLastRefillMs;
    }                   Hosts[4096];
    UINT32              HostCount;

    CRITICAL_SECTION    Lock;
} WDNP_FLOW_TABLE;

/* Shared game-port classifier used by NP Core's fail-open path. */
BOOL        WdnpFlowIsGamePort(const WDNP_CONFIG *cfg, UINT16 port);

/* API */
BOOL        WdnpFlowTableInit(WDNP_FLOW_TABLE *t, WDNP_CONFIG *cfg);
VOID        WdnpFlowTableDestroy(WDNP_FLOW_TABLE *t);

WDNP_FLOW  *WdnpFlowLookupOrCreate(WDNP_FLOW_TABLE *t,
                                   const WDNP_FLOW_KEY *k);
VOID        WdnpFlowRemove(WDNP_FLOW_TABLE *t,
                           const WDNP_FLOW_KEY *k);
UINT32      WdnpFlowCleanupExpired(WDNP_FLOW_TABLE *t, UINT64 now_ms);
UINT32      WdnpFlowCount(WDNP_FLOW_TABLE *t);
VOID        WdnpFlowTouch(WDNP_FLOW *f, UINT64 now_ms);
VOID        WdnpFlowRelease(WDNP_FLOW_TABLE *t, WDNP_FLOW *f);
VOID        WdnpFlowArmConnectDeadline(WDNP_FLOW *f, UINT64 now_ms);

BOOL        WdnpFlowTableAcquireHostSlot(WDNP_FLOW_TABLE *t,
                                          UINT32 src_ip,
                                          UINT64 now_ms,
                                          BOOL   is_half_open);
VOID        WdnpFlowTableReleaseHostSlot(WDNP_FLOW_TABLE *t,
                                          UINT32 src_ip,
                                          BOOL is_half_open);
UINT32      WdnpFlowTableHostFlowCount(WDNP_FLOW_TABLE *t, UINT32 src_ip);

/* ★ NEW — per-host rate limit */
BOOL        WdnpFlowTableHostRateLimit(WDNP_FLOW_TABLE *t,
                                        UINT32 src_ip,
                                        UINT64 now_ms);

/* ★ NEW — arm special deadlines */
VOID        WdnpFlowArmAbortDeadline(WDNP_FLOW *f, UINT64 now_ms);
VOID        WdnpFlowArmPersistDeadline(WDNP_FLOW *f, UINT64 now_ms);
VOID        WdnpFlowArmLingerDeadline(WDNP_FLOW *f, UINT64 now_ms);

UINT32      WdnpFlowTableCleanupHosts(WDNP_FLOW_TABLE *t,
                                      UINT64 now_ms,
                                      UINT64 max_idle_ms);

#ifdef __cplusplus
}
#endif
#endif