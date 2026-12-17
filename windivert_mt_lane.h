/*
 * windivert_mt_lane.h
 *
 * LaneScheduler — inner queue between MT reader and MT tables.
 *
 * Flow:
 *   [reader] → WdmLaneEnqueue → (lane) → WdmLaneDequeue → [dispatcher]
 *
 * Design:
 *   - 7 lanes, one per traffic class:
 *       1 = Control      (ICMP, DNS)
 *       2 = Gaming       (configured gaming ports OR GameBubble-confirmed flows promoted by the MT reader)
 *       3 = VoIP         (SIP, STUN)
 *       4 = Streaming    (RTSP, HLS, etc.)
 *       5 = Interactive  (HTTP/HTTPS browser)
 *       6 = Bulk         (download / everything else)
 *       7 = Background   (lowest priority)
 *
 *   - Weighted Fair Queueing (WFQ) via Deficit Round Robin (DRR):
 *       Each lane gets a quantum = Weight * WDM_DRR_QUANTUM_BASE.
 *       The lane with the largest positive deficit is served next.
 *       Deficit is subtracted by the packet length on service.
 *       Periodic refill keeps all active lanes from starving.
 *
 *   - Anti-starvation: if no lane has positive deficit, pick the
 *     highest priority class with non-empty queue.
 *
 *   - Lane capacity and bulk-lane burst are read from
 *     [MTDynamic] LaneItemMax / LaneBurstMax.
 *
 * Packet ownership: NONE (lanes own the byte copies, and hand them
 * over to the caller of WdmLaneDequeue; caller frees them).
 */

#ifndef __WINDIVERT_MT_LANE_H
#define __WINDIVERT_MT_LANE_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert.h"
#include "windivert_parser.h"
#include "windivert_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                    */
/* ============================================================ */

#define WDM_LANE_MAX          16

/* Priority classes — higher number = higher priority */
#define WDM_CLASS_CONTROL     3
#define WDM_CLASS_REALTIME    2
#define WDM_CLASS_INTERACTIVE 1
#define WDM_CLASS_BULK        0

/* DRR / WFQ tuning */
#define WDM_DRR_QUANTUM_BASE  256
#define WDM_DRR_MAX_DEFICIT   (4 * WDM_DRR_QUANTUM_BASE)

/* Defaults if config has no value */
#define WDM_LANE_DEFAULT_CAP    8192
#define WDM_LANE_DEFAULT_BURST  48

/* ============================================================ */
/* Lane                                                         */
/* ============================================================ */

typedef struct {
    UINT32            Id;          /* 1..7 */
    UINT32            Class;       /* WDM_CLASS_* */
    UINT32            Weight;      /* DRR weight */
    UINT32            BurstMax;    /* max consecutive packets */

    /* Ring buffer */
    UINT32            Head;
    UINT32            Tail;
    UINT32            Count;
    UINT32            Capacity;
    UINT8           **Packets;
    UINT32           *Lens;
    WINDIVERT_ADDRESS *Addrs;
    UINT64            *EnqueueQpc; /* allocated only when latency telemetry is enabled */

    /* DRR state */
    INT64             Deficit;
    UINT64            PacketsDequeued;
    UINT64            PacketsEnqueued;

    /* Burst tracking (for anti-starvation fallback) */
    UINT32            BurstUsed;

} WDM_LANE;

/* ============================================================ */
/* Lane scheduler                                               */
/* ============================================================ */

typedef struct {
    WDM_LANE          Lanes[WDM_LANE_MAX];
    UINT32            LaneCount;
    CRITICAL_SECTION  Lock;

    /* Cumulative stats */
    volatile LONG64   TotalEnqueued;
    volatile LONG64   TotalDequeued;
    volatile LONG64   TotalDroppedFull;

    /* DRR refill timer */
    UINT64            LastRefillMs;
    UINT32            RefillIntervalMs;

    /* Cached config (LaneItemMax, LaneBurstMax) */
    UINT32            ConfiguredCapacity;
    UINT32            ConfiguredBulkBurst;
    BOOL              TelemetryEnabled;

    /* Optional fixed packet pool; the free-list is lock-free. */
    PVOID             PoolBase;
    SIZE_T            PoolBytes;
    UINT32            PoolSlotCount;
    UINT32            PoolSlotBytes;
    UINT32            PoolStride;
    BOOL              PoolLocked;
    SLIST_HEADER      PoolFreeList;
    volatile LONG64   PoolHits;
    volatile LONG64   HeapFallbacks;

} WDM_LANE_SCHED;

/* ============================================================ */
/* API                                                          */
/* ============================================================ */

/*
 * WdmLaneInit — initialize all lanes.
 *
 * Reads LaneItemMax and LaneBurstMax from cfg->Mt.
 * cfg may be NULL, in which case defaults are used.
 *
 * Returns TRUE on success.
 */
BOOL   WdmLaneInit(WDM_LANE_SCHED *sched,
                   const WINDIVERT_CONFIG *cfg);

/*
 * WdmLaneShutdown — free all queued packets and destroy the lock.
 */
void   WdmLaneShutdown(WDM_LANE_SCHED *sched);

/*
 * WdmLaneClassify — map a parsed packet to a lane id (1..7).
 *
 * Uses gaming port ranges from cfg->Mt for gaming detection.
 * ICMP and DNS go to lane 1 (Control).
 * Gaming port match goes to lane 2 (Gaming).
 * VoIP ports go to lane 3.
 * HTTP/HTTPS goes to lane 5.
 * Everything else goes to lane 6 (Bulk).
 *
 * Never returns 0; always returns 1..7.
 */
UINT32 WdmLaneClassify(const WINDIVERT_PACKET_INFO *info,
                       const WINDIVERT_CONFIG *cfg);

/*
 * WdmLaneEnqueue — deep-copy pkt into the lane.
 *
 * The lane owns the copy. If the lane is full, the packet is
 * dropped and sched->TotalDroppedFull is incremented.
 *
 * Returns TRUE on success, FALSE if dropped or invalid args.
 */
BOOL   WdmLaneEnqueue(WDM_LANE_SCHED *sched, UINT32 lane_id,
                      const UINT8 *pkt, UINT len,
                      const void *addr, UINT64 *out_enqueue_qpc);

/*
 * WdmLaneDequeue — pop one packet from the chosen lane.
 *
 * The caller supplies the output buffer (out_pkt, out_cap).
 * The address is copied into out_addr (may be NULL).
 *
 * Returns TRUE on success, FALSE if no lane has a packet.
 */
BOOL   WdmLaneDequeue(WDM_LANE_SCHED *sched, UINT8 *out_pkt,
                      UINT out_cap, UINT *out_len,
                      void *out_addr, UINT64 *out_enqueue_qpc);

/*
 * WdmLaneTotalQueued — total packets across all lanes.
 */
UINT32 WdmLaneTotalQueued(WDM_LANE_SCHED *sched);

/*
 * WdmLaneGetConfig — return cached config values.
 */
void   WdmLaneGetConfig(const WDM_LANE_SCHED *sched,
                         UINT32 *out_capacity,
                         UINT32 *out_bulk_burst);

#ifdef __cplusplus
}
#endif
#endif