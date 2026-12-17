/*
 * windivert_mt.h
 *
 * WinDivert+ Multi-Table dynamic packet scheduler — public API.
 *
 * Pools (4):
 *   0 = GAMING_IN   — dedicated CPU, only IN gaming traffic
 *   1 = GAMING_OUT  — dedicated CPU, only OUT gaming traffic
 *   2 = UDP         — non-gaming UDP, CPU from CpuMask minus gaming
 *   3 = TCP_OTHER   — non-gaming TCP/other, CPU from CpuMask minus gaming
 *
 * The pool assignment is done inside MT using the gaming port
 * ranges configured in [MTDynamic] (GamingUdpPortRanges /
 * GamingTcpPortRanges). MT is self-contained: no external caller
 * decides pool membership.
 *
 * Packet ownership: NONE.
 */

#ifndef __WINDIVERT_MT_H
#define __WINDIVERT_MT_H

#ifndef WINDIVERT_KERNEL

#include <windows.h>
#include "windivert.h"
#include "windivert_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Hard bounds                                                  */
/* ============================================================ */

#define WINDIVERT_MT_MIN_TABLES       4
#define WINDIVERT_MT_MAX_TABLES       64

/* ============================================================ */
/* Pool IDs                                                     */
/*                                                              */
/* GAMING_IN and GAMING_OUT each own exactly one table on a     */
/* dedicated CPU. UDP and TCP_OTHER are dynamic pools that can  */
/* grow / shrink between MinTables and MaxTables.               */
/* ============================================================ */

#define WINDIVERT_MT_POOL_GAMING_IN   0u
#define WINDIVERT_MT_POOL_GAMING_OUT  1u
#define WINDIVERT_MT_POOL_UDP         2u
#define WINDIVERT_MT_POOL_TCP_OTHER   3u
#define WINDIVERT_MT_POOL_COUNT       4u

/* ============================================================ */
/* Table states                                                 */
/* ============================================================ */

#define WINDIVERT_MT_TABLE_FREE       0
#define WINDIVERT_MT_TABLE_ACTIVE     1
#define WINDIVERT_MT_TABLE_DRAINING   2
#define WINDIVERT_MT_TABLE_EMPTY      3

/* ============================================================ */
/* Priority classes                                             */
/* ============================================================ */

#define WINDIVERT_MT_PRIO_HIGH        1
#define WINDIVERT_MT_PRIO_MID         2

/* ============================================================ */
/* Per-table stats                                              */
/* ============================================================ */

typedef struct {
    UINT64 PacketsRecv;
    UINT64 PacketsSent;
    UINT64 PacketsDropped;
    UINT64 PacketsWaited;
    UINT64 QueueFull;
    UINT64 BytesRecv;
    UINT64 BytesSent;

    UINT32 QueueDepth;        /* current Count */
    UINT32 QueueCapacity;     /* SlotCount */
    UINT32 ThreadId;
    UINT32 LogicalCpu;
    UINT32 PhysicalCore;
    UINT32 PoolId;            /* WINDIVERT_MT_POOL_* */
    UINT32 Priority;
    UINT32 State;             /* WINDIVERT_MT_TABLE_* */

    UINT8  Reserved[20];
} WINDIVERT_MT_STATS;

/* ============================================================ */
/* Aggregate stats                                              */
/* ============================================================ */

typedef struct {
    UINT64 TotalRecv;
    UINT64 TotalSent;
    UINT64 TotalDropped;
    UINT64 TotalWaited;
    UINT64 TotalQueueFull;

    UINT32 ActiveTables;       /* state == ACTIVE */
    UINT32 TotalTables;        /* allocated slots */

    UINT32 Enabled;
    UINT32 UdpTables;          /* current UDP table count */
    UINT32 TcpTables;          /* current TCP table count */

    UINT32 GamingInTables;     /* should be 1 */
    UINT32 GamingOutTables;    /* should be 1 */

    UINT32 MinTables;
    UINT32 MaxTables;

    UINT32 LastRebalanceMs;    /* duration of last manager cycle */
    UINT32 RebalanceCount;     /* number of topology changes so far */

    UINT8  Reserved[20];
} WINDIVERT_MT_AGGREGATE_STATS;

/* ============================================================ */
/* Optional MT latency telemetry                                */
/* ============================================================ */

#define WINDIVERT_MT_LATENCY_BUCKETS 8

typedef struct {
    UINT32 Enabled;
    UINT32 PageFaultSampleValid;
    UINT64 RecvToEnqueueBuckets[WINDIVERT_MT_LATENCY_BUCKETS];
    UINT64 LaneResidenceBuckets[WINDIVERT_MT_LATENCY_BUCKETS];
    UINT64 LaneResidenceMaxUs;
    UINT64 TotalDroppedFull;
    UINT64 PageFaultCount;
    UINT64 PageFaultDelta;
} WINDIVERT_MT_LATENCY_STATS;

/* ============================================================ */
/* Pool info (dynamic membership)                               */
/* ============================================================ */

typedef struct {
    UINT32 PoolId;                                   /* WINDIVERT_MT_POOL_* */
    UINT32 TableCount;                               /* # tables in pool */
    UINT32 ActiveTables;                             /* non-draining */
    UINT32 TableIds[WINDIVERT_MT_MAX_TABLES];        /* table indices */
} WINDIVERT_MT_POOL_INFO;

/* ============================================================ */
/* Public lifecycle                                             */
/* ============================================================ */

BOOL   WinDivertMtInit(VOID);
VOID   WinDivertMtShutdown(VOID);
BOOL   WinDivertMtReloadConfig(VOID);
BOOL   WinDivertMtIsEnabled(VOID);

/* ============================================================ */
/* Handle open / recv / send / close                            */
/*                                                              */
/* WinDivertMtOpen wraps WinDivertOpen. If MT is enabled, it    */
/* registers the handle and starts a dedicated reader thread    */
/* that feeds packets into the lane scheduler.                  */
/*                                                              */
/* WinDivertMtRecv on an MT-managed handle returns FALSE with   */
/* ERROR_INVALID_PARAMETER to prevent double-recv.              */
/* ============================================================ */

HANDLE WinDivertMtOpen(const char *filter,
                       WINDIVERT_LAYER layer,
                       INT16 priority,
                       UINT64 flags);

BOOL   WinDivertMtRecv(HANDLE handle, VOID *packet, UINT packet_len,
                       UINT *read_len, WINDIVERT_ADDRESS *addr);

BOOL   WinDivertMtSend(HANDLE handle, const VOID *packet,
                       UINT packet_len, UINT *write_len,
                       const WINDIVERT_ADDRESS *addr);

BOOL   WinDivertMtClose(HANDLE handle);

/* ============================================================ */
/* Stats / pool query                                           */
/* ============================================================ */

BOOL   WinDivertMtGetStats(UINT32 table_index,
                            WINDIVERT_MT_STATS *out);

BOOL   WinDivertMtGetAggregateStats(WINDIVERT_MT_AGGREGATE_STATS *out);

BOOL   WinDivertMtGetPoolInfo(UINT32 pool_id,
                               WINDIVERT_MT_POOL_INFO *out);

/*
 * WinDivertMtClassifyPacket — returns the priority class
 * (WINDIVERT_MT_PRIO_HIGH or MID) for a raw packet. Purely a
 * hint for external callers; MT's internal classification does
 * not use this.
 */
UINT32 WinDivertMtClassifyPacket(const VOID *packet, UINT packet_len);

/* ============================================================ */
/* Process hook                                                 */
/*                                                              */
/* The relay layer installs a hook before MT starts processing. */
/* For every packet that pops from a table, MT calls the hook    */
/* with the packet bytes, address (already populated with the   */
/* correct instance id), and the target WinDivert handle.       */
/*                                                              */
/*   WDMT_HOOK_PASS   — packet passes unchanged                 */
/*   WDMT_HOOK_DROP   — packet is dropped                       */
/*   WDMT_HOOK_MODIFY — packet modified in-place                */
/*                                                              */
/* MT ALWAYS performs the final WinDivertSend. It is not the    */
/* hook's responsibility to send.                               */
/* ============================================================ */

typedef enum {
    WDMT_HOOK_PASS   = 0,
    WDMT_HOOK_DROP   = 1,
    WDMT_HOOK_MODIFY = 2,
} WDMT_HOOK_RESULT;

typedef WDMT_HOOK_RESULT (*WDMT_PROCESS_HOOK)(
    UINT8             *packet,
    UINT               packet_len,
    WINDIVERT_ADDRESS *addr,
    HANDLE             wd_handle,
    void              *user_data);

BOOL WinDivertMtSetProcessHook(WDMT_PROCESS_HOOK hook,
                                void *user_data);

/* ============================================================ */
/* Engine helpers (lightweight)                                 */
/*                                                              */
/* Windivert_mt_engine.c used to expose a "decide" and a        */
/* "dispatch" call, but dispatch was a no-op and nothing called */
/* decide. Both are removed. There is no equivalent here.       */
/* ============================================================ */

#ifdef __cplusplus
}
#endif

#endif /* !WINDIVERT_KERNEL */
#endif /* __WINDIVERT_MT_H */