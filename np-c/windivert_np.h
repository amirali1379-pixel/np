/*
 * windivert_np.h
 *
 * NetPriority (NP) — WinDivert+ port of netpriority-rust.
 *
 * Central API + shared types. All windivert_np_*.h include this.
 *
 * Packet ownership is expressed by WDNP_PACKET_ACTION. FORWARD/MODIFY/DROP
 * keep ownership with the caller; QUEUED transfers ownership to Relay's
 * dequeue/reinject worker. FAST_PATH means no ownership transfer.
 */

#ifndef __WINDIVERT_NP_H
#define __WINDIVERT_NP_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                    */
/* ============================================================ */

#define WDNP_MAX_FLOWS              65534u
#define WDNP_MAX_FREE_FLOWS         2000u
#define WDNP_MAX_PENDING_ACKS       4096u
#define WDNP_MAX_DSCP_MAP           128u
#define WDNP_MAX_GAME_PORTS         128u
#define WDNP_IPPROTO_ICMP           1u
#define WDNP_IPPROTO_TCP            6u
#define WDNP_IPPROTO_UDP            17u

/* ============================================================ */
/* FlowKey                                                       */
/* ============================================================ */

typedef struct {
    UINT32 SrcIP[4];        /* IPv4: [0] host order, [1..3]=0. IPv6: 4 words. */
    UINT32 DstIP[4];
    UINT16 SrcPort;
    UINT16 DstPort;
    UINT8  Protocol;
    UINT8  Family;          /* 4 or 6 */
    UINT8  _pad[2];
} WDNP_FLOW_KEY;

/* ============================================================ */
/* Flow state                                                    */
/* ============================================================ */

typedef enum {
    WDNP_FLOW_ACTIVE = 0,
    WDNP_FLOW_IDLE,
    WDNP_FLOW_PACING,
    WDNP_FLOW_RELIABLE,
    WDNP_FLOW_FLOOD_BLOCKED,
    WDNP_FLOW_EXPIRED,
    WDNP_FLOW_FIN_WAIT,
    WDNP_FLOW_ABORTING,
    WDNP_FLOW_CONNECTING,
    WDNP_FLOW_PERSIST,
} WDNP_FLOW_STATE;

/* ============================================================ */
/* Packet action                                                 */
/* ============================================================ */

#ifndef WDNP_PACKET_ACTION_TYPEDEF
typedef enum {
    WDNP_ACTION_FORWARD = 0,
    WDNP_ACTION_MODIFY = 1,
    WDNP_ACTION_DROP = 2,
    WDNP_ACTION_FAST_PATH = 3,
    WDNP_ACTION_QUEUED = 4
} WDNP_PACKET_ACTION;
#define WDNP_PACKET_ACTION_TYPEDEF
#endif

/* ============================================================ */
/* Pending ACK packet                                            */
/* ============================================================ */

typedef struct {
    UINT32 SrcIP;           /* host-order IPv4 */
    UINT16 SrcPort;
    UINT32 DstIP;
    UINT16 DstPort;
    UINT8  *Payload;
    UINT    PayloadLen;
} WDNP_ACK_PACKET;

/* ============================================================ */
/* Lifecycle                                                     */
/* ============================================================ */

/*
 * Increments internal refcount and, on the FIRST call, loads
 * np_config.ini and initialises all subsystems.
 *
 * path == NULL → <dll_dir>\PacketConfig\np_config.ini
 * Idempotent.
 */
BOOL WinDivertNpInit(const char *config_path);

/*
 * Decrements refcount. Only the LAST close shuts NP down.
 * Called from WinDivertClose().
 */
VOID WinDivertNpOnHandleClosed(HANDLE h);

/* Non-zero when NP is initialised AND enabled in config. */
BOOL WinDivertNpIsEnabled(VOID);

/* Reload config from disk (called from tick or externally). */
BOOL WinDivertNpReloadConfig(VOID);

/* ============================================================ */
/* Per-packet entry points                                       */
/* ============================================================ */

/*
 * L3 (no Ethernet header). `raw` may be modified in-place.
 * Returns what the caller should do with the packet.
 */
WDNP_PACKET_ACTION WinDivertNpProcessL3(UINT8 *raw, UINT len);
/* Relay-only variant: context_id is opaque and returned unchanged by CAKE dequeue. */
WDNP_PACKET_ACTION WinDivertNpProcessL3Ex(UINT8 *raw, UINT len, UINT64 context_id);
/* Relay variant with authoritative capture direction: 0=TX/OUT, 1=RX/IN. */
WDNP_PACKET_ACTION WinDivertNpProcessL3Dir(UINT8 *raw, UINT len,
                                           UINT64 context_id, UINT8 dir);
/* Relay variant that normalizes reverse-NAT FakeIP to the original RealIP
 * in the GameBubble flow key only; other NP tuple consumers stay unchanged. */
WDNP_PACKET_ACTION WinDivertNpProcessL3DirMapped(
    UINT8 *raw, UINT len, UINT64 context_id, UINT8 dir,
    UINT32 relay_fake_ip, UINT32 relay_real_ip);
/* Relay variant that supplies the original WinDivert QPC capture timestamp.
 * A zero timestamp falls back to processing time for legacy callers. */
BOOL WinDivertNpObserveGameBubbleCaptureAt(
    const UINT8 *raw, UINT len, UINT8 dir, UINT32 relay_fake_ip,
    UINT32 relay_real_ip, INT64 capture_qpc_ticks, BOOL pre_nat);
/* Read-only QoS bridge; false when NP or GameBubble is disabled. */
BOOL WinDivertNpIsGameFlow(UINT32 src_ip, UINT16 src_port,
                           UINT32 dst_ip, UINT16 dst_port,
                           UINT8 protocol, BOOL outbound);
WDNP_PACKET_ACTION WinDivertNpProcessL3DirMappedAt(
    UINT8 *raw, UINT len, UINT64 context_id, UINT8 dir,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, INT64 capture_qpc_ticks);

/*
 * L2 (Ethernet + optional VLAN). Returns the action.
 * Only inspects/modifies the inner IP packet.
 */
WDNP_PACKET_ACTION WinDivertNpProcessL2(UINT8 *raw, UINT len);

/* ============================================================ */
/* Pending ACKs                                                  */
/* ============================================================ */

/*
 * Pop queued outbound ACK packets.
 * Caller frees each Payload via HeapFree(GetProcessHeap(),0,p).
 * Returns number written to `out`.
 */
UINT32 WinDivertNpPopPendingAcks(WDNP_ACK_PACKET *out, UINT32 max_out);

/* ============================================================ */
/* Pending retransmits (UDP Reliability)                          */
/* ============================================================ */

/*
 * FIX: previously WdnpReliabilityCollectRetransmits() was called only
 * from WdnpCoreTick (drained and freed inside NP). The caller never
 * saw the buffers and had no way to actually re-inject them on the
 * outbound WinDivert handle.
 *
 * This new entry point drains up to `max_out` retransmit payloads
 * (each a HeapAlloc'd copy of an earlier-outgoing UDP payload that
 * the reliability manager decided must be retransmitted). The caller
 * (typically rly_thread_np_tick_ack in windivert_relay_core.c) wraps
 * each payload in an IP+UDP header and re-injects it on HandleOut.
 *
 * Caller frees each RetxPayload via HeapFree(GetProcessHeap(),0,p).
 *
 * NOTE: the payload here is the *UDP payload* only — it does NOT
 * include the IP or UDP header. The caller must rebuild the L3
 * packet using the FlowKey fields (SrcIP, DstIP, SrcPort, DstPort).
 */
typedef struct {
    UINT32 SrcIP;           /* host-order IPv4 — original sender (us) */
    UINT16 SrcPort;
    UINT32 DstIP;
    UINT16 DstPort;
    UINT8  *Payload;
    UINT    PayloadLen;
    UINT64  OrigSeq;        /* the sequence number this retransmit covers */
} WDNP_RETX_PACKET;

UINT32 WinDivertNpPopPendingRetransmits(WDNP_RETX_PACKET *out, UINT32 max_out);

/* ============================================================ */
/* Periodic tick                                                 */
/* ============================================================ */

/*
 * Flow cleanup, ACK expiry, flood-guard unblock, MTU cache GC,
 * coalesce flush. Cheap enough to call every N packets.
 */
VOID WinDivertNpTick(VOID);
VOID WinDivertNpGameBubbleTick(VOID);
BOOL WinDivertNpGameBubbleContainsFlowKey(const WDNP_FLOW_KEY *key);

/* ============================================================ */
/* Stats / diagnostics (JSON strings; caller frees)              */
/* ============================================================ */

char *WinDivertNpGetStatsJson(VOID);
char *WinDivertNpGetSystemTweaksJson(VOID);

/* ★★ Phase 4 — Performance */
char *WinDivertNpGetDpcJson(VOID);
char *WinDivertNpGetPtiJson(VOID);
char *WinDivertNpGetCpuSteerJson(VOID);
UINT64 WinDivertNpGetLockfreeContention(VOID);

/* ============================================================ */
/* ★★ CAKE Dequeue — relay صدا می‌زند                           */
/* ============================================================ */

/* ★ تعداد پکت‌های pacing شده از CAKE را برمی‌گرداند
 *   caller باید هر PktData را با HeapFree آزاد کند */
typedef struct {
    UINT8  *PktData;
    UINT32  PktLen;
    UINT32  PaceUs;
    UINT32  FlowHash;
    UINT64  ContextId; /* opaque per-packet Relay cookie; never inferred from a flow hash */
    UINT64  PaceAtNs;  /* absolute QPC-derived deadline shared with CAKE clock */
    UINT8   Dropped;   /* CAKE-owned packet was dropped; release metadata only */
} WDNP_DEQUEUED_PKT;

UINT32 WinDivertNpDequeue(WDNP_DEQUEUED_PKT *out, UINT32 max_out);
BOOL WinDivertNpSetQueueConsumerEnabled(BOOL enabled);
BOOL WinDivertNpSetDequeueEnabled(BOOL enabled);
BOOL WinDivertNpQueueConsumerEnabled(VOID);

/* GameBubble-driven receive scheduling for Relay's inbound S2C path. */
BOOL   WinDivertNpGameBubbleShouldSpinPoll(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinWaitMs(UINT64 now_us);
BOOL   WinDivertNpGameBubbleShouldSpinPollInbound(UINT64 now_us);
BOOL   WinDivertNpGameBubbleShouldSpinPollOutbound(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinWaitMsInbound(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinWaitMsOutbound(UINT64 now_us);
UINT32 WinDivertNpGameBubbleGetSpinEpisodeMaxUs(BOOL outbound);
UINT32 WinDivertNpGameBubbleGetSpinPollMaxIter(VOID);
UINT32 WinDivertNpGameBubbleGetSpinPollMaxDurationUs(VOID);
BOOL WinDivertNpGameBubbleGetSpinPollCpuBudget(UINT32 *budget_us, UINT32 *window_ms);
LONG   WinDivertNpGameBubbleGetSpinEpisodePriority(VOID);
BOOL   WinDivertNpGameBubbleGetSpinUsefulDeferred(VOID);
VOID WinDivertNpGameBubbleReportSpinPollEpisodeEx(
    BOOL outbound, BOOL useful, BOOL missed, UINT32 empty_polls, UINT32 busy_us);
BOOL WinDivertNpGameBubbleGetSpinPollState(
    UINT64 now_us, BOOL outbound, UINT32 *wait_ms, BOOL *deadline_missed);

/* ============================================================ */
/* Shared helpers used by all windivert_np_*.c                  */
/* ============================================================ */

VOID   WdnpZero(PVOID p, SIZE_T n);
VOID   WdnpCopy(PVOID d, const VOID *s, SIZE_T n);
BOOL   WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b);
UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *a);
UINT32 WdnpBe32(const UINT8 *p);
UINT16 WdnpBe16(const UINT8 *p);
VOID   WdnpWbe32(UINT8 *p, UINT32 v);
VOID   WdnpWbe16(UINT8 *p, UINT16 v);
UINT64 WdnpNowMs(VOID);
UINT64 WdnpNowUs(VOID);
VOID   WdnpKeyFromIpv4(WDNP_FLOW_KEY *k,
                       UINT32 src_ip_be, UINT16 src_port,
                       UINT32 dst_ip_be, UINT16 dst_port,
                       UINT8  proto);
/* IPv6 address arguments are 16-byte network-order wire representations. */
VOID   WdnpKeyFromIpv6(WDNP_FLOW_KEY *k,
                       const UINT8 src_ip[16], UINT16 src_port,
                       const UINT8 dst_ip[16], UINT16 dst_port,
                       UINT8 proto);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_H */