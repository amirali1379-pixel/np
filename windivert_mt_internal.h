/*
 * windivert_mt_internal.h
 *
 * Internal declarations for the Multi-Table (MT) subsystem.
 *
 * This header is used by:
 *   - windivert_mt_runtime.c   (implementation)
 *   - windivert_mt_shard.c     (classification + shard)
 *   - windivert_mt.c           (thin export layer that calls *Internal)
 *
 * The public API lives in windivert_mt.h.
 * The lane scheduler lives in windivert_mt_lane.h.
 *
 * Pool layout (4 pools):
 *   0 = GAMING_IN   — dedicated CPU (GamingInCpuMask)
 *   1 = GAMING_OUT  — dedicated CPU (GamingOutCpuMask)
 *   2 = UDP         — normal pool, CPU from CpuMask minus gaming masks
 *   3 = TCP_OTHER   — normal pool, CPU from CpuMask minus gaming masks
 *
 * Packet ownership: NONE.
 */

#ifndef __WINDIVERT_MT_INTERNAL_H
#define __WINDIVERT_MT_INTERNAL_H

#ifndef WINDIVERT_KERNEL

#include <windows.h>

#include "windivert.h"
#include "windivert_mt.h"
#include "windivert_parser.h"
#include "windivert_mt_lane.h"
#include "windivert_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Slot header                                                   */
/*                                                               */
/* Each ring-buffer slot has this header followed by packet data */
/* starting at Data[0]. SlotSize includes this header.           */
/* ============================================================ */

typedef struct {
    UINT32             Len;         /* actual packet length */
    UINT32             Reserved;    /* alignment / future use */
    WINDIVERT_ADDRESS  Addr;        /* send address (incl. instance) */
    UINT8              Data[1];     /* packet bytes follow */
} WDMT_SLOT;

/* ============================================================ */
/* One table                                                     */
/* ============================================================ */

typedef struct {
    UINT32        Index;            /* stable index into runtime Tables[] */
    volatile LONG PoolId;           /* WINDIVERT_MT_POOL_* — may change */
    volatile LONG State;            /* WINDIVERT_MT_TABLE_* */
    UINT32        Priority;         /* scheduling hint */

    /* Ring buffer */
    UINT8        *Buffer;
    UINT64        BufferSize;
    BOOL          BufferLocked;
    UINT64        SlotSize;
    UINT32        SlotCount;
    UINT32        Head;             /* producer index */
    UINT32        Tail;             /* consumer index */
    volatile LONG Lock;             /* spinlock */
    volatile LONG Count;

    /* Worker thread */
    HANDLE        Thread;
    DWORD         ThreadId;
    UINT32        LogicalCpu;
    UINT32        PhysicalCore;
    UINT64        AffinityMask;
    volatile LONG Stop;

    /* Metrics (per-table) */
    volatile LONG64 IdleTicks;
    volatile LONG64 Active;
    volatile LONG64 PacketsRecv;
    volatile LONG64 PacketsSent;
    volatile LONG64 PacketsDropped;
    volatile LONG64 PacketsWaited;
    volatile LONG64 QueueFull;
    volatile LONG64 BytesRecv;
    volatile LONG64 BytesSent;

    /* Manager snapshots (only touched by manager thread) */
    LONG64         SnapQueueFull;
    LONG64         SnapWaited;

    /* Send target for packets whose original handle is unknown */
    HANDLE         WdHandle;
} WDMT_TABLE;

/* ============================================================ */
/* Instance tagging                                              */
/*                                                               */
/* WINDIVERT_ADDRESS::Reserved3 is 64 bytes. We store a UINT32   */
/* instance id at offset 8 (right after IfIdx+SubIfIdx).         */
/*                                                               */
/* This lets the worker thread find which handle to send on,     */
/* without requiring a per-packet side channel.                  */
/* ============================================================ */

#define WDMT_INSTANCE_OFFSET    8

void   wdmt_addr_set_instance(WINDIVERT_ADDRESS *a, UINT32 inst);
UINT32 wdmt_addr_get_instance(const WINDIVERT_ADDRESS *a);

/* ============================================================ */
/* Table lifecycle                                               */
/* ============================================================ */

/*
 * wdmt_table_init — allocate ring buffer and initialize fields.
 *
 *   idx        : index into runtime Tables[] (stable)
 *   pool       : WINDIVERT_MT_POOL_* (PoolId)
 *   prio       : WINDIVERT_MT_PRIO_* (Priority)
 *   ram_bytes  : size of the ring buffer (BufferSize)
 *   slot_size  : size of each slot (SlotSize, must be >= header +
 *                typical MTU). Usual value: 64 * 1024.
 *
 * Returns 1 on success, 0 on failure.
 *
 * After this call the caller must:
 *   - assign LogicalCpu / PhysicalCore / AffinityMask
 *   - set State = WINDIVERT_MT_TABLE_ACTIVE
 *   - create the worker thread
 */
int  wdmt_table_init(WDMT_TABLE *t, UINT32 idx, UINT32 pool,
                     UINT32 prio, UINT64 ram_bytes, UINT32 slot_size);

void wdmt_table_destroy(WDMT_TABLE *t);

int  wdmt_table_push(WDMT_TABLE *t, const void *pkt, UINT len,
                     const WINDIVERT_ADDRESS *addr);

int  wdmt_table_pop(WDMT_TABLE *t, void *pkt, UINT max_len,
                    UINT *out_len, WINDIVERT_ADDRESS *addr);

/* ============================================================ */
/* Thread entry points                                           */
/* ============================================================ */

DWORD WINAPI wdmt_worker_thread(LPVOID param);   /* param = WDMT_TABLE * */
DWORD WINAPI wdmt_reader_thread(LPVOID param);   /* param = (LPVOID)instance */
DWORD WINAPI wdmt_lane_dispatcher(LPVOID param); /* param = NULL */
DWORD WINAPI wdmt_manager_thread(LPVOID param);  /* param = NULL */

/* ============================================================ */
/* Packet classification                                         */
/* ============================================================ */

/*
 * wdmt_is_gaming_packet — TRUE if the packet's src or dst port
 * falls into one of the configured Gaming port ranges.
 *
 * Uses cfg->Mt.GamingUdpPortRanges / GamingTcpPortRanges
 * (set from [MTDynamic] GamingUdpPortRanges / GamingTcpPortRanges).
 */
BOOL   wdmt_is_gaming_packet(const WINDIVERT_PACKET_INFO *info,
                              const WINDIVERT_CONFIG *cfg);

/*
 * wdmt_classify_pool — pick the pool for a packet.
 *
 *   Gaming + Outbound  → GAMING_OUT
 *   Gaming + Inbound   → GAMING_IN
 *   UDP (non-gaming)   → UDP
 *   Other              → TCP_OTHER
 */
UINT32 wdmt_classify_pool(const WINDIVERT_PACKET_INFO *info,
                           BOOL outbound,
                           const WINDIVERT_CONFIG *cfg);

/* ============================================================ */
/* Rendezvous-hash sharding                                      */
/* ============================================================ */

/*
 * wdmt_shard_index_dynamic — pick a table id from a dynamic pool.
 *
 * Uses rendezvous (HRW) hashing over the 5-tuple so that when a
 * table is added or removed from the pool, only flows whose top
 * score was that table get remapped.
 *
 * Returns UINT32_MAX if table_count == 0.
 */
UINT32 wdmt_shard_index_dynamic(const WINDIVERT_PACKET_INFO *info,
                                 const UINT32 *table_ids,
                                 UINT32 table_count,
                                 UINT32 shard_mode);

/* ============================================================ */
/* Process hook (set by the relay layer)                         */
/* ============================================================ */

BOOL WinDivertMtSetProcessHookInternal(WDMT_PROCESS_HOOK hook,
                                        void *user_data);

/* ============================================================ */
/* Internal lifecycle — called by windivert_mt.c (export layer)  */
/* ============================================================ */

BOOL   WinDivertMtInitInternal(VOID);
VOID   WinDivertMtShutdownInternal(VOID);
BOOL   WinDivertMtReloadConfigInternal(VOID);
BOOL   WinDivertMtIsEnabledInternal(VOID);

HANDLE WinDivertMtOpenInternal(const char *filter,
                                WINDIVERT_LAYER layer,
                                INT16 priority,
                                UINT64 flags);

BOOL   WinDivertMtRecvInternal(HANDLE h, VOID *p, UINT pl,
                                UINT *rl, WINDIVERT_ADDRESS *a);

BOOL   WinDivertMtSendInternal(HANDLE h, const VOID *p, UINT pl,
                                UINT *wl, const WINDIVERT_ADDRESS *a);

BOOL   WinDivertMtCloseInternal(HANDLE h);

BOOL   WinDivertMtGetStatsInternal(UINT32 idx,
                                    WINDIVERT_MT_STATS *out);
BOOL   WinDivertMtGetAggregateStatsInternal(WINDIVERT_MT_AGGREGATE_STATS *out);
BOOL   WinDivertMtGetLatencyTelemetryStatsInternal(WINDIVERT_MT_LATENCY_STATS *out);
BOOL   WinDivertMtGetPoolInfoInternal(UINT32 pool,
                                       WINDIVERT_MT_POOL_INFO *out);
UINT32 WinDivertMtClassifyPacketInternal(const VOID *p, UINT l);

#ifdef __cplusplus
}
#endif

#endif /* !WINDIVERT_KERNEL */
#endif /* __WINDIVERT_MT_INTERNAL_H */