/*
 * windivert_mt_lane.c
 *
 * LaneScheduler implementation with Deficit Round Robin (DRR) /
 * Weighted Fair Queueing (WFQ).
 *
 * Design notes:
 *
 *   1. Each lane has a Weight and a Deficit counter.
 *   2. Every RefillIntervalMs, each non-empty lane gets
 *        Deficit += Weight * WDM_DRR_QUANTUM_BASE
 *      (capped at WDM_DRR_MAX_DEFICIT).
 *   3. WdmLaneDequeue picks the lane with the largest positive
 *      Deficit. Ties are broken by class priority.
 *   4. On service, the lane's Deficit is decreased by the actual
 *      packet length.
 *   5. If no lane has positive Deficit (all just refilled, or
 *      all depleted after a burst), we fall back to picking the
 *      highest priority class with a non-empty queue. This
 *      guarantees forward progress.
 *
 * Gaming lane (id=2) always gets a very large BurstMax and a
 * high weight, so it is never starved even during heavy downloads.
 *
 * Bulk lane (id=6) uses configurable BurstMax so that downloads
 * can be throttled without starving the gaming lane.
 *
 * Packet ownership:
 *   - Enqueue: lane makes a deep copy.
 *   - Dequeue: caller receives the packet bytes into its own
 *     buffer; the lane's internal copy is freed.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_mt_lane.h"
#include "windivert_config.h"
#include "windivert_parser.h"

/* ============================================================ */
/* Helpers                                                      */
/* ============================================================ */

static int wdm_port_in_ranges(UINT16 port,
                               const WINDIVERT_PORT_RANGE *ranges,
                               UINT32 count)
{
    UINT32 i;
    if (!ranges || count == 0) return 0;
    for (i = 0; i < count; i++) {
        if (port >= ranges[i].Start && port <= ranges[i].End)
            return 1;
    }
    return 0;
}

static VOID wdm_lane_packet_free(WDM_LANE_SCHED *sched, UINT8 *packet)
{
    ULONG_PTR base, address;
    if (!packet) return;
    if (sched && sched->PoolBase && sched->PoolStride) {
        base = (ULONG_PTR)sched->PoolBase;
        address = (ULONG_PTR)packet;
        if (address >= base + sizeof(SLIST_ENTRY) &&
            address < base + sched->PoolBytes) {
            SLIST_ENTRY *entry = (SLIST_ENTRY *)(address - sizeof(SLIST_ENTRY));
            InterlockedPushEntrySList(&sched->PoolFreeList, entry);
            return;
        }
    }
    HeapFree(GetProcessHeap(), 0, packet);
}

static UINT8 *wdm_lane_packet_alloc(WDM_LANE_SCHED *sched, UINT len)
{
    SLIST_ENTRY *entry;
    if (sched && sched->PoolBase) {
        if (len <= sched->PoolSlotBytes) {
            entry = InterlockedPopEntrySList(&sched->PoolFreeList);
            if (entry) {
                InterlockedIncrement64(&sched->PoolHits);
                return (UINT8 *)entry + sizeof(SLIST_ENTRY);
            }
        }
        InterlockedIncrement64(&sched->HeapFallbacks);
    }
    return (UINT8 *)HeapAlloc(GetProcessHeap(), 0, len);
}

/* ============================================================ */
/* Init / Shutdown                                              */
/* ============================================================ */

BOOL WdmLaneInit(WDM_LANE_SCHED *sched,
                 const WINDIVERT_CONFIG *cfg)
{
    UINT32 cap;
    UINT32 bulk_burst;

    if (!sched) return FALSE;

    ZeroMemory(sched, sizeof(*sched));
    InitializeCriticalSection(&sched->Lock);

    /* ─── Read config ─── */
    if (cfg) {
        cap        = cfg->Mt.LaneItemMax;
        bulk_burst = cfg->Mt.LaneBurstMax;
    } else {
        cap        = WDM_LANE_DEFAULT_CAP;
        bulk_burst = WDM_LANE_DEFAULT_BURST;
    }

    if (cap < 512)         cap = 512;
    if (cap > 65536)       cap = 65536;
    if (bulk_burst < 1)    bulk_burst = 1;
    if (bulk_burst > 256)  bulk_burst = 256;

    sched->ConfiguredCapacity  = cap;
    sched->ConfiguredBulkBurst = bulk_burst;
    sched->TelemetryEnabled = (cfg && cfg->Mt.EnableLatencyTelemetry) ? TRUE : FALSE;

    /* Optional pool. Allocation failure is non-fatal: legacy heap fallback remains. */
    if (cfg && cfg->Mt.LanePacketPoolSlots != 0) {
        UINT32 slots = cfg->Mt.LanePacketPoolSlots;
        UINT32 slot_bytes = cfg->Mt.LanePacketPoolSlotBytes;
        SIZE_T stride = (sizeof(SLIST_ENTRY) + (SIZE_T)slot_bytes + 15u) & ~(SIZE_T)15u;
        SIZE_T total = (slots != 0 && stride <= ((SIZE_T)-1) / slots) ?
                       stride * (SIZE_T)slots : 0;
        if (total != 0) {
            sched->PoolBase = VirtualAlloc(NULL, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (sched->PoolBase) {
                UINT32 pi;
                sched->PoolBytes = total;
                WinDivertPrepareMemoryRange(sched->PoolBase, total,
                    cfg->Mt.PrefaultMemory, cfg->Mt.LockMemory,
                    &sched->PoolLocked, "MT lane packet pool");
                sched->PoolSlotCount = slots;
                sched->PoolSlotBytes = slot_bytes;
                sched->PoolStride = (UINT32)stride;
                InitializeSListHead(&sched->PoolFreeList);
                for (pi = 0; pi < slots; pi++) {
                    SLIST_ENTRY *entry = (SLIST_ENTRY *)((UINT8 *)sched->PoolBase + ((SIZE_T)pi * stride));
                    InterlockedPushEntrySList(&sched->PoolFreeList, entry);
                }
                {
                    char msg[128];
                    _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                        "[MT-LANE] packet pool enabled slots=%u slot_bytes=%u total_bytes=%llu\\n",
                        (unsigned)slots, (unsigned)slot_bytes, (unsigned long long)total);
                    OutputDebugStringA(msg);
                }
            } else {
                char msg[160];
                _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    "[MT-LANE] packet pool VirtualAlloc failed slots=%u bytes=%llu error=%lu; using heap fallback\\n",
                    (unsigned)slots, (unsigned long long)total, (unsigned long)GetLastError());
                OutputDebugStringA(msg);
            }
        } else {
            OutputDebugStringA("[MT-LANE] packet pool size overflow; using heap fallback\\n");
        }
    }

    /* ─── Lane table ───
     *
     * Weight rationale:
     *   Control      : 8   — ICMP/DNS must be fast
     *   Gaming       : 16  — 2× Control, always highest effective priority
     *   VoIP         : 4
     *   Streaming    : 4
     *   Interactive  : 4
     *   Bulk         : 8   — equal to Control so downloads are never starved
     *   Background   : 1
     *
     * BurstMax rationale:
     *   Control      : 32    (small packets, quick dispatch)
     *   Gaming       : 256   (never throttled; burst up to a full second)
     *   VoIP         : 16
     *   Streaming    : 12
     *   Interactive  : 12
     *   Bulk         : configurable (default 48; typical download)
     *   Background   : 4
     */
    {
        struct {
            UINT32 id;
            UINT32 cls;
            UINT32 weight;
            UINT32 burst;
        } defs[] = {
            /* id  cls                     weight  burst */
            {  1,  WDM_CLASS_CONTROL,         8,    32  },  /* ICMP/DNS */
            {  2,  WDM_CLASS_REALTIME,       16,   256  },  /* Gaming  */
            {  3,  WDM_CLASS_REALTIME,        4,    16  },  /* VoIP    */
            {  4,  WDM_CLASS_INTERACTIVE,     4,    12  },  /* Stream  */
            {  5,  WDM_CLASS_INTERACTIVE,     4,    12  },  /* Browser */
            {  6,  WDM_CLASS_BULK,            8,    bulk_burst }, /* Download */
            {  7,  WDM_CLASS_BULK,            1,     4  },  /* Background */
        };

        UINT32 n = sizeof(defs) / sizeof(defs[0]);
        UINT32 i;

        sched->LaneCount = 0;

        for (i = 0; i < n; i++) {
            WDM_LANE *l = &sched->Lanes[i];

            ZeroMemory(l, sizeof(*l));

            l->Id       = defs[i].id;
            l->Class    = defs[i].cls;
            l->Weight   = defs[i].weight;
            l->BurstMax = defs[i].burst;
            l->Capacity = cap;
            l->Head     = 0;
            l->Tail     = 0;
            l->Count    = 0;
            l->Deficit  = 0;
            l->BurstUsed = 0;
            l->PacketsDequeued = 0;
            l->PacketsEnqueued = 0;

            l->Packets = (UINT8 **)HeapAlloc(
                            GetProcessHeap(), HEAP_ZERO_MEMORY,
                            (SIZE_T)cap * sizeof(UINT8 *));
            l->Lens    = (UINT32 *)HeapAlloc(
                            GetProcessHeap(), HEAP_ZERO_MEMORY,
                            (SIZE_T)cap * sizeof(UINT32));
            l->Addrs   = (WINDIVERT_ADDRESS *)HeapAlloc(
                            GetProcessHeap(), HEAP_ZERO_MEMORY,
                            (SIZE_T)cap * sizeof(WINDIVERT_ADDRESS));

            if (sched->TelemetryEnabled) {
                l->EnqueueQpc = (UINT64 *)HeapAlloc(
                    GetProcessHeap(), HEAP_ZERO_MEMORY,
                    (SIZE_T)cap * sizeof(UINT64));
                if (!l->EnqueueQpc) {
                    UINT32 tj;
                    sched->TelemetryEnabled = FALSE;
                    for (tj = 0; tj <= i; tj++) {
                        if (sched->Lanes[tj].EnqueueQpc) {
                            HeapFree(GetProcessHeap(), 0, sched->Lanes[tj].EnqueueQpc);
                            sched->Lanes[tj].EnqueueQpc = NULL;
                        }
                    }
                    OutputDebugStringA("[MT-LANE] telemetry timestamp allocation failed; telemetry disabled\n");
                }
            }

            if (!l->Packets || !l->Lens || !l->Addrs) {
                sched->LaneCount = i + 1;
                WdmLaneShutdown(sched);
                OutputDebugStringA("[MT-LANE] init FAILED (alloc)\n");
                return FALSE;
            }

            sched->LaneCount = i + 1;
        }
    }

    sched->LastRefillMs     = GetTickCount64();
    sched->RefillIntervalMs = 10;

    {
        char msg[128];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    "[MT-LANE] init: lanes=%u cap=%u bulk_burst=%u\n",
                    (unsigned)sched->LaneCount,
                    (unsigned)cap,
                    (unsigned)bulk_burst);
        OutputDebugStringA(msg);
    }

    return TRUE;
}

void WdmLaneShutdown(WDM_LANE_SCHED *sched)
{
    UINT32 i, k;

    if (!sched) return;

    for (i = 0; i < sched->LaneCount; i++) {
        WDM_LANE *l = &sched->Lanes[i];

        if (l->Packets) {
            for (k = 0; k < l->Capacity; k++) {
                if (l->Packets[k]) {
                    wdm_lane_packet_free(sched, l->Packets[k]);
                    l->Packets[k] = NULL;
                }
            }
            HeapFree(GetProcessHeap(), 0, l->Packets);
            l->Packets = NULL;
        }
        if (l->Lens)  { HeapFree(GetProcessHeap(), 0, l->Lens);  l->Lens = NULL;  }
        if (l->Addrs) { HeapFree(GetProcessHeap(), 0, l->Addrs); l->Addrs = NULL; }
        if (l->EnqueueQpc) { HeapFree(GetProcessHeap(), 0, l->EnqueueQpc); l->EnqueueQpc = NULL; }
    }

    if (sched->PoolBase) {
        char msg[160];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
            "[MT-LANE] packet pool stats hits=%llu heap_fallbacks=%llu\\n",
            (unsigned long long)InterlockedCompareExchange64(&sched->PoolHits, 0, 0),
            (unsigned long long)InterlockedCompareExchange64(&sched->HeapFallbacks, 0, 0));
        OutputDebugStringA(msg);
        WinDivertReleaseMemoryRange(sched->PoolBase, sched->PoolBytes,
                                    sched->PoolLocked, "MT lane packet pool");
        sched->PoolLocked = FALSE;
        if (!VirtualFree(sched->PoolBase, 0, MEM_RELEASE)) {
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                "[MT-LANE] packet pool VirtualFree failed error=%lu\\n", (unsigned long)GetLastError());
            OutputDebugStringA(msg);
        }
        sched->PoolBase = NULL;
        sched->PoolBytes = 0;
        sched->PoolSlotCount = 0;
    }
    DeleteCriticalSection(&sched->Lock);
    sched->LaneCount = 0;

    OutputDebugStringA("[MT-LANE] shutdown\n");
}

/* ============================================================ */
/* Classification                                               */
/* ============================================================ */

UINT32 WdmLaneClassify(const WINDIVERT_PACKET_INFO *info,
                       const WINDIVERT_CONFIG *cfg)
{
    if (!info) return 6;

    /* ─── 1. Control: ICMP, ICMPv6 ─── */
    if (info->Protocol == 1 || info->Protocol == 58)
        return 1;

    /* ─── 2. Control: DNS (UDP port 53) ─── */
    if (info->HasUDP &&
        (info->SrcPort == 53 || info->DstPort == 53))
        return 1;

    /* ─── 3. Gaming: port ranges from [MTDynamic] ─── */
    if (cfg) {
        if (info->HasUDP) {
            if (wdm_port_in_ranges(info->SrcPort,
                                    cfg->Mt.GamingUdpPortRanges,
                                    cfg->Mt.GamingUdpPortRangeCount) ||
                wdm_port_in_ranges(info->DstPort,
                                    cfg->Mt.GamingUdpPortRanges,
                                    cfg->Mt.GamingUdpPortRangeCount))
                return 2;
        }
        if (info->HasTCP) {
            if (wdm_port_in_ranges(info->SrcPort,
                                    cfg->Mt.GamingTcpPortRanges,
                                    cfg->Mt.GamingTcpPortRangeCount) ||
                wdm_port_in_ranges(info->DstPort,
                                    cfg->Mt.GamingTcpPortRanges,
                                    cfg->Mt.GamingTcpPortRangeCount))
                return 2;
        }
    }

    /* ─── 4. VoIP: SIP / STUN ─── */
    if (info->HasUDP) {
        static const UINT16 voip_ports[] = { 5060, 5061, 3478, 3479, 3480 };
        UINT32 i;
        for (i = 0; i < sizeof(voip_ports) / sizeof(voip_ports[0]); i++) {
            if (info->SrcPort == voip_ports[i] ||
                info->DstPort == voip_ports[i])
                return 3;
        }
    }

    /* ─── 5. Streaming: RTSP, HLS ─── */
    if (info->HasTCP) {
        if (info->DstPort == 554 || info->SrcPort == 554)
            return 4;
    }

    /* ─── 6. Interactive: HTTP / HTTPS ─── */
    if (info->HasTCP) {
        if (info->DstPort == 80  || info->SrcPort == 80  ||
            info->DstPort == 443 || info->SrcPort == 443)
            return 5;
    }

    /* ─── 7. Bulk: everything else ─── */
    return 6;
}

/* ============================================================ */
/* Enqueue                                                      */
/* ============================================================ */

BOOL WdmLaneEnqueue(WDM_LANE_SCHED *sched, UINT32 lane_id,
                     const UINT8 *pkt, UINT len,
                     const void *addr, UINT64 *out_enqueue_qpc)
{
    WDM_LANE *lane = NULL;
    UINT8 *copy;
    UINT32 i, idx;

    if (out_enqueue_qpc) *out_enqueue_qpc = 0;
    if (!sched || !pkt || len == 0) return FALSE;
    if (lane_id == 0) return FALSE;

    for (i = 0; i < sched->LaneCount; i++) {
        if (sched->Lanes[i].Id == lane_id) {
            lane = &sched->Lanes[i];
            break;
        }
    }
    if (!lane) return FALSE;

    /* Alloc copy BEFORE taking the lock so we don't hold the lock
     * during potentially slow heap work. */
    copy = wdm_lane_packet_alloc(sched, len);
    if (!copy) return FALSE;
    CopyMemory(copy, pkt, len);

    EnterCriticalSection(&sched->Lock);

    if (lane->Count >= lane->Capacity) {
        if (sched->TelemetryEnabled && out_enqueue_qpc) {
            LARGE_INTEGER enqueue_time;
            if (QueryPerformanceCounter(&enqueue_time))
                *out_enqueue_qpc = (UINT64)enqueue_time.QuadPart;
        }
        wdm_lane_packet_free(sched, copy);
        InterlockedIncrement64(&sched->TotalDroppedFull);
        LeaveCriticalSection(&sched->Lock);
        return FALSE;
    }

    idx = lane->Tail;
    lane->Packets[idx] = copy;
    lane->Lens[idx]    = len;
    if (addr) {
        lane->Addrs[idx] = *(const WINDIVERT_ADDRESS *)addr;
    } else {
        ZeroMemory(&lane->Addrs[idx], sizeof(WINDIVERT_ADDRESS));
    }

    lane->Tail = (lane->Tail + 1) % lane->Capacity;
    lane->Count++;
    lane->PacketsEnqueued++;

    if (sched->TelemetryEnabled && lane->EnqueueQpc) {
        LARGE_INTEGER enqueue_time;
        lane->EnqueueQpc[idx] = QueryPerformanceCounter(&enqueue_time) ?
            (UINT64)enqueue_time.QuadPart : 0;
        if (out_enqueue_qpc) *out_enqueue_qpc = lane->EnqueueQpc[idx];
    }

    InterlockedIncrement64(&sched->TotalEnqueued);

    LeaveCriticalSection(&sched->Lock);
    return TRUE;
}

/* ============================================================ */
/* Dequeue — DRR / WFQ                                          */
/* ============================================================ */

/*
 * Refill deficits for all non-empty lanes.
 * Called under sched->Lock.
 */
static void wdm_lane_refill_deficits(WDM_LANE_SCHED *sched,
                                      UINT64 now_ms)
{
    UINT32 i;

    if (now_ms - sched->LastRefillMs < sched->RefillIntervalMs)
        return;

    for (i = 0; i < sched->LaneCount; i++) {
        WDM_LANE *l = &sched->Lanes[i];
        if (l->Count == 0) {
            /* Reset deficit for empty lanes so they don't accumulate
             * credit while idle. */
            l->Deficit = 0;
            continue;
        }
        l->Deficit += (INT64)l->Weight *
                      (INT64)WDM_DRR_QUANTUM_BASE;
        if (l->Deficit > (INT64)WDM_DRR_MAX_DEFICIT)
            l->Deficit = (INT64)WDM_DRR_MAX_DEFICIT;
    }

    sched->LastRefillMs = now_ms;
}

BOOL WdmLaneDequeue(WDM_LANE_SCHED *sched, UINT8 *out_pkt,
                     UINT out_cap, UINT *out_len,
                     void *out_addr, UINT64 *out_enqueue_qpc)
{
    WDM_LANE *chosen = NULL;
    UINT64 now_ms;
    UINT32 idx, len, i;

    if (out_enqueue_qpc) *out_enqueue_qpc = 0;
    if (!sched || !out_pkt) return FALSE;

    EnterCriticalSection(&sched->Lock);

    /* ─── 1. Periodic DRR refill ─── */
    now_ms = GetTickCount64();
    wdm_lane_refill_deficits(sched, now_ms);

    /* ─── 2. Pick the lane with the largest positive deficit ─── */
    {
        INT64 best_deficit = 0;

        for (i = 0; i < sched->LaneCount; i++) {
            WDM_LANE *l = &sched->Lanes[i];

            if (l->Count == 0) continue;
            if (l->Deficit <= 0) continue;

            if (l->Deficit > best_deficit ||
                (l->Deficit == best_deficit && chosen &&
                 l->Class > chosen->Class)) {
                best_deficit = l->Deficit;
                chosen = l;
            }
        }
    }

    /* ─── 3. Fallback: no positive deficit → pick by class ─── */
    if (!chosen) {
        UINT32 best_class = 0;
        BOOL   have = FALSE;

        for (i = 0; i < sched->LaneCount; i++) {
            WDM_LANE *l = &sched->Lanes[i];
            if (l->Count == 0) continue;
            if (!have || l->Class > best_class) {
                best_class = l->Class;
                chosen = l;
                have = TRUE;
            }
        }
    }

    /* ─── 4. Nothing to serve ─── */
    if (!chosen) {
        LeaveCriticalSection(&sched->Lock);
        return FALSE;
    }

    /* ─── 5. Pop the head packet ─── */
    idx = chosen->Head;
    len = chosen->Lens[idx];

    if (len > out_cap) len = out_cap;
    CopyMemory(out_pkt, chosen->Packets[idx], len);
    if (out_addr) {
        *(WINDIVERT_ADDRESS *)out_addr = chosen->Addrs[idx];
    }
    if (out_len) *out_len = len;
    if (out_enqueue_qpc && sched->TelemetryEnabled && chosen->EnqueueQpc)
        *out_enqueue_qpc = chosen->EnqueueQpc[idx];

    wdm_lane_packet_free(sched, chosen->Packets[idx]);
    chosen->Packets[idx] = NULL;

    chosen->Head = (chosen->Head + 1) % chosen->Capacity;
    chosen->Count--;
    chosen->PacketsDequeued++;
    chosen->BurstUsed++;

    /* DRR accounting: subtract actual packet length */
    chosen->Deficit -= (INT64)len;
    if (chosen->Deficit < -(INT64)(WDM_DRR_QUANTUM_BASE * 8))
        chosen->Deficit = -(INT64)(WDM_DRR_QUANTUM_BASE * 8);

    /*
     * Reset BurstUsed if this lane exceeded its burst.
     * Not strictly required for DRR but kept for backward
     * compatibility with the original anti-starvation logic
     * and for any external observer that reads BurstUsed.
     */
    if (chosen->BurstUsed >= chosen->BurstMax) {
        chosen->BurstUsed = 0;
    }

    InterlockedIncrement64(&sched->TotalDequeued);

    LeaveCriticalSection(&sched->Lock);
    return TRUE;
}

/* ============================================================ */
/* Misc                                                         */
/* ============================================================ */

UINT32 WdmLaneTotalQueued(WDM_LANE_SCHED *sched)
{
    UINT32 total = 0;
    UINT32 i;

    if (!sched) return 0;

    EnterCriticalSection(&sched->Lock);
    for (i = 0; i < sched->LaneCount; i++)
        total += sched->Lanes[i].Count;
    LeaveCriticalSection(&sched->Lock);

    return total;
}

void WdmLaneGetConfig(const WDM_LANE_SCHED *sched,
                       UINT32 *out_capacity,
                       UINT32 *out_bulk_burst)
{
    if (!sched) {
        if (out_capacity)   *out_capacity   = 0;
        if (out_bulk_burst) *out_bulk_burst = 0;
        return;
    }
    if (out_capacity)   *out_capacity   = sched->ConfiguredCapacity;
    if (out_bulk_burst) *out_bulk_burst = sched->ConfiguredBulkBurst;
}