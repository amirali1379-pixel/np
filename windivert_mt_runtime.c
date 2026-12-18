/*
 * windivert_mt_runtime.c
 *
 * Multi-Table (MT) runtime — the core scheduler.
 *
 * Architecture:
 *
 *   [WinDivertRecv in reader thread]
 *           ↓
 *   [WdmLaneEnqueue → LaneScheduler (WFQ/DRR)]
 *           ↓
 *   [WdmLaneDequeue in lane dispatcher]
 *           ↓
 *   [wdmt_classify_pool: GAMING_IN/GAMING_OUT/UDP/TCP]
 *           ↓
 *   [wdmt_shard_index_dynamic: pick table within pool]
 *           ↓
 *   [wdmt_table_push → per-table ring buffer]
 *           ↓
 *   [wdmt_worker_thread pops → g_process_hook → WinDivertSend]
 *
 * Pool layout:
 *   Tables[0]  = GAMING_IN   (always 1, dedicated CPU from GamingInCpuMask)
 *   Tables[1]  = GAMING_OUT  (always 1, dedicated CPU from GamingOutCpuMask)
 *   Tables[2..N-1] = UDP + TCP_OTHER (dynamic, rebalanced by manager)
 *
 * Gaming pools are NEVER rebalanced. Their CPUs are dedicated and
 * their tables live for the entire lifetime of MT.
 *
 * Packet ownership: NONE — MT passes packet bytes through its ring
 * buffers and hands them to the worker for WinDivertSend.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "Psapi.lib")
#include <mmsystem.h>
#include <stdint.h>

#pragma comment(lib, "winmm.lib")
#pragma warning(push)
#pragma warning(disable: 4133)

#ifndef WINDIVERTEXPORT
#define WINDIVERTEXPORT extern
#endif

#include "windivert.h"
#include "windivert_mt.h"
#include "windivert_mt_internal.h"
#include "windivert_config.h"
#include "windivert_parser.h"
#include "windivert_mt_lane.h"
/* The source is built from two supported repository layouts:
 *  - flat checkout: source and relay header are both at repository root;
 *  - split checkout: source is under dll/ and relay header is under include/relay/.
 * Prefer the adjacent header, then fall back to the split layout. */
#if defined(__has_include)
#  if __has_include("windivert_relay_core.h")
#    include "windivert_relay_core.h"
#  elif __has_include("../include/relay/windivert_relay_core.h")
#    include "../include/relay/windivert_relay_core.h"
#  else
#    error "windivert_relay_core.h not found in the flat or split repository layout"
#  endif
#else
#  include "windivert_relay_core.h"
#endif
#include "np/windivert_np_gamebubble_lane.h"

/* ★★ NEW — Spin-poll check from NP GameBubble.
 * پیاده‌سازی در windivert_np.c.
 * وقتی TRUE برمی‌گرداند، reader thread به‌جای blocking WinDivertRecv،
 * WinDivertRecvEx با overlapped I/O و non-blocking poll انجام می‌دهد.
 * این kernel wakeup latency (1-15ms) را حذف می‌کند. */
extern BOOL WinDivertNpGameBubbleGetSpinPollState(UINT64 now_us, BOOL outbound, UINT32 *wait_ms, BOOL *deadline_missed);
extern VOID WinDivertNpGameBubbleReportSpinPollEpisodeEx(BOOL outbound, BOOL useful, BOOL missed, UINT32 empty_polls, UINT32 busy_us);
extern UINT32 WinDivertNpGameBubbleGetSpinEpisodeMaxUs(BOOL outbound);
extern LONG WinDivertNpGameBubbleGetSpinEpisodePriority(VOID);
extern BOOL WinDivertNpGameBubbleGetSpinUsefulDeferred(VOID);
extern BOOL WinDivertRelayIsGameBubbleOutboundPacket(const UINT8 *pkt, UINT len);

/* ★ NEW — helper برای timestamp us (هماهنگ با NP) */
extern UINT64 WdnpNowUs(VOID);

static __forceinline UINT64 wdmt_now_us(VOID) {
    return WdnpNowUs();
}

/* Monotonic millisecond clock for runtime budget windows. */
static __forceinline UINT64 wdmt_now_ms(VOID) {
    return GetTickCount64();
}

#ifndef YieldProcessor
#define YieldProcessor() __nop()
#endif

/* ============================================================ */
/* Constants                                                    */
/* ============================================================ */

#define WDMT_DEFAULT_SLOT_SIZE   (64 * 1024)
#define WDMT_MAX_HANDLES         4
#define WDMT_IDLE_SPIN_MAX       100

#define WdmtInc64(p)    _InterlockedIncrement64((volatile LONG64 *)(p))
#define WdmtAdd64(p,v)  _InterlockedExchangeAdd64((volatile LONG64 *)(p), (LONG64)(v))

/* ============================================================ */
/* Types                                                        */
/* ============================================================ */

typedef struct {
    HANDLE        WdHandle;
    HANDLE        ReaderThread;
    DWORD         ReaderThreadId;
    volatile LONG Active;
    volatile LONG InFlight; /* packets received but not yet terminally sent/dropped */
    UINT32        Instance;
} WDMT_HANDLE_SLOT;

typedef struct {
    WDMT_TABLE        Tables[WINDIVERT_MT_MAX_TABLES];
    UINT32            TableCount;       /* total allocated tables */

    SRWLOCK           PoolLock;
    UINT32            PoolTables[WINDIVERT_MT_POOL_COUNT][WINDIVERT_MT_MAX_TABLES];
    UINT32            PoolTableCount[WINDIVERT_MT_POOL_COUNT];

    WINDIVERT_CONFIG  Cfg;
    WINDIVERT_CPU_TOPOLOGY Topology;

    WDMT_HANDLE_SLOT  Handles[WDMT_MAX_HANDLES];
    volatile LONG     HandleCount;

    HANDLE            LaneThread;
    HANDLE            ManagerThread;
    HANDLE            TelemetryThread;

    WDM_LANE_SCHED    LaneSched;

    volatile LONG     Stop;
    volatile LONG     LaneDrained; /* readers and lane dispatcher have fully drained */
    volatile LONG     Enabled;
    volatile LONG     InitDone;

    CRITICAL_SECTION  InitCs;
    CRITICAL_SECTION  HandleCs;

    volatile LONG     RebalanceCount;
    volatile LONG     LastRebalanceMs;

    LARGE_INTEGER     PerfFreq;
    volatile LONG64   RecvToEnqueueBuckets[WINDIVERT_MT_LATENCY_BUCKETS];
    volatile LONG64   LaneResidenceBuckets[WINDIVERT_MT_LATENCY_BUCKETS];
    volatile LONG64   LaneResidenceMaxUs;
    volatile LONG64   PageFaultCount;
    volatile LONG64   PageFaultDelta;
    UINT64            LastPageFaultSampleMs;
    DWORD             LastPageFaultCount;
    volatile LONG     PageFaultSampleValid;
    volatile LONG     PageFaultApiErrorLogged;
} WDMT_RUNTIME;

static WDMT_RUNTIME g_rt;

static HANDLE g_lane_event        = NULL;
static HANDLE g_reader_stop_event = NULL;
static HANDLE g_table_events[WINDIVERT_MT_MAX_TABLES] = {0};

static WDMT_PROCESS_HOOK g_process_hook      = NULL;
static void             *g_process_user_data = NULL;

static UINT32 wdmt_latency_bucket(UINT64 us)
{
    if (us <= 50) return 0;
    if (us <= 100) return 1;
    if (us <= 200) return 2;
    if (us <= 500) return 3;
    if (us <= 1000) return 4;
    if (us <= 2000) return 5;
    if (us <= 5000) return 6;
    return 7;
}

static UINT64 wdmt_qpc_elapsed_us(UINT64 start_qpc, UINT64 end_qpc)
{
    UINT64 delta;
    if (start_qpc == 0 || end_qpc < start_qpc ||
        g_rt.PerfFreq.QuadPart <= 0)
        return 0;
    delta = end_qpc - start_qpc;
    return (delta * 1000000ULL) / (UINT64)g_rt.PerfFreq.QuadPart;
}

static VOID wdmt_record_latency(volatile LONG64 *buckets, UINT64 us)
{
    InterlockedIncrement64(&buckets[wdmt_latency_bucket(us)]);
}

static VOID wdmt_atomic_max64(volatile LONG64 *target, LONG64 value)
{
    LONG64 previous = InterlockedCompareExchange64(target, 0, 0);
    while (value > previous) {
        LONG64 observed = InterlockedCompareExchange64(target, value, previous);
        if (observed == previous) break;
        previous = observed;
    }
}

static VOID wdmt_sample_page_faults(VOID)
{
    PROCESS_MEMORY_COUNTERS counters;
    UINT64 now_ms;
    DWORD current_count;

    if (!g_rt.Cfg.Mt.EnableLatencyTelemetry) return;
    now_ms = GetTickCount64();
    if (g_rt.LastPageFaultSampleMs != 0 &&
        now_ms - g_rt.LastPageFaultSampleMs < 1000)
        return;

    ZeroMemory(&counters, sizeof(counters));
    counters.cb = (DWORD)sizeof(counters);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters,
                              (DWORD)sizeof(counters))) {
        InterlockedExchange(&g_rt.PageFaultSampleValid, 0);
        InterlockedExchange64(&g_rt.PageFaultDelta, 0);
        if (InterlockedCompareExchange(&g_rt.PageFaultApiErrorLogged, 1, 0) == 0) {
            char msg[160];
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                "[MT-TELEMETRY] GetProcessMemoryInfo failed error=%lu\n",
                (unsigned long)GetLastError());
            OutputDebugStringA(msg);
        }
        g_rt.LastPageFaultSampleMs = now_ms;
        return;
    }

    current_count = counters.PageFaultCount;
    if (InterlockedCompareExchange(&g_rt.PageFaultSampleValid, 0, 0)) {
        DWORD delta = current_count - g_rt.LastPageFaultCount;
        InterlockedExchange64(&g_rt.PageFaultDelta, (LONG64)delta);
    } else {
        InterlockedExchange64(&g_rt.PageFaultDelta, 0);
        InterlockedExchange(&g_rt.PageFaultSampleValid, 1);
    }
    g_rt.LastPageFaultCount = current_count;
    InterlockedExchange64(&g_rt.PageFaultCount, (LONG64)current_count);
    g_rt.LastPageFaultSampleMs = now_ms;
}

static DWORD WINAPI wdmt_telemetry_thread(LPVOID param)
{
    (void)param;
    while (!g_rt.Stop) {
        wdmt_sample_page_faults();
        Sleep(1000);
    }
    return 0;
}

/* ============================================================ */
/* Small helpers                                                */
/* ============================================================ */

static void wdmt_zero(void *p, size_t n)
{
    unsigned char *b = (unsigned char *)p;
    while (n--) *b++ = 0;
}

static UINT32 wdmt_popcount64(UINT64 mask)
{
    UINT32 n = 0;
    while (mask) { n += (UINT32)(mask & 1); mask >>= 1; }
    return n;
}

static INT32 wdmt_mask_nth_bit(UINT64 mask, UINT32 n)
{
    UINT32 i, count = 0;
    for (i = 0; i < 64; i++) {
        if (mask & (1ull << i)) {
            if (count == n) return (INT32)i;
            count++;
        }
    }
    return -1;
}

static INT32 wdmt_mask_first_bit(UINT64 mask)
{
    return wdmt_mask_nth_bit(mask, 0);
}

static UINT64 wdmt_affinity_from_logical(UINT32 cpu)
{
    return (cpu < 64) ? (1ull << cpu) : 0;
}

/* ============================================================ */
/* Instance tagging                                             */
/* ============================================================ */

void wdmt_addr_set_instance(WINDIVERT_ADDRESS *a, UINT32 inst)
{
    if (!a) return;
    *(UINT32 *)((UINT8 *)a->Reserved3 + WDMT_INSTANCE_OFFSET) = inst;
}

UINT32 wdmt_addr_get_instance(const WINDIVERT_ADDRESS *a)
{
    if (!a) return 0xFFFFFFFFu;
    return *(const UINT32 *)((const UINT8 *)a->Reserved3 + WDMT_INSTANCE_OFFSET);
}

static VOID wdmt_complete_inflight(UINT32 instance)
{
    volatile LONG *count;
    LONG current;
    if (instance >= WDMT_MAX_HANDLES) return;
    count = &g_rt.Handles[instance].InFlight;
    current = InterlockedCompareExchange(count, 0, 0);
    while (current > 0) {
        LONG previous = InterlockedCompareExchange(count, current - 1, current);
        if (previous == current) return;
        current = previous;
    }
}

/* All MT fail-open fallbacks still pass through the same Relay/NP/QoS hook.
 * Otherwise parser/shard fallback sends would bypass policy and create a
 * parallel egress path. The hook is called exactly once before this send. */
static VOID wdmt_send_fallback(HANDLE h, UINT8 *packet, UINT len,
                               WINDIVERT_ADDRESS *addr)
{
    WDMT_HOOK_RESULT hr;
    UINT wlen = 0;
    UINT32 instance = addr ? wdmt_addr_get_instance(addr) : 0xFFFFFFFFu;

    if (!packet || len == 0 || !addr ||
        !h || h == INVALID_HANDLE_VALUE) {
        wdmt_complete_inflight(instance);
        return;
    }

    if (g_process_hook) {
        hr = g_process_hook(packet, len, addr, h, g_process_user_data);
        if (hr == WDMT_HOOK_DROP) {
            wdmt_complete_inflight(instance);
            return;
        }
    }

    /* Shutdown has stopped receive producers, but egress remains open until
     * the lane/table queues drain. Preserve fail-open delivery for packets
     * already accepted before Stop was set. */
    (void)WinDivertSend(h, packet, len, &wlen, addr);
    wdmt_complete_inflight(instance);
}

/* ============================================================ */
/* Thread priority                                              */
/* ============================================================ */

static int wdmt_apply_thread_priority(HANDLE th, UINT32 level)
{
    int prio;
    switch (level) {
    case WINDIVERT_THREAD_PRIO_NORMAL:         prio = THREAD_PRIORITY_NORMAL; break;
    case WINDIVERT_THREAD_PRIO_ABOVE_NORMAL:   prio = THREAD_PRIORITY_ABOVE_NORMAL; break;
    case WINDIVERT_THREAD_PRIO_HIGHEST:        prio = THREAD_PRIORITY_HIGHEST; break;
    case WINDIVERT_THREAD_PRIO_TIME_CRITICAL:  prio = THREAD_PRIORITY_TIME_CRITICAL; break;
    default:                                   prio = THREAD_PRIORITY_NORMAL; break;
    }
    return SetThreadPriority(th, prio) ? 1 : 0;
}

/* ============================================================ */
/* Pool membership                                              */
/* ============================================================ */

static void wdmt_pool_add(UINT32 pool, UINT32 tid)
{
    if (pool >= WINDIVERT_MT_POOL_COUNT) return;
    AcquireSRWLockExclusive(&g_rt.PoolLock);
    if (g_rt.PoolTableCount[pool] < WINDIVERT_MT_MAX_TABLES)
        g_rt.PoolTables[pool][g_rt.PoolTableCount[pool]++] = tid;
    ReleaseSRWLockExclusive(&g_rt.PoolLock);
}

static void wdmt_pool_remove(UINT32 pool, UINT32 tid)
{
    UINT32 n, i;
    if (pool >= WINDIVERT_MT_POOL_COUNT) return;
    AcquireSRWLockExclusive(&g_rt.PoolLock);
    n = g_rt.PoolTableCount[pool];
    for (i = 0; i < n; i++) {
        if (g_rt.PoolTables[pool][i] == tid) {
            g_rt.PoolTables[pool][i] = g_rt.PoolTables[pool][n - 1];
            g_rt.PoolTableCount[pool] = n - 1;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_rt.PoolLock);
}

/* ============================================================ */
/* CPU assignment                                               */
/* ============================================================ */

static UINT32 wdmt_assign_cpu(UINT32 pool, UINT32 slot,
                               const WINDIVERT_MT_CONFIG *cfg)
{
    /* Gaming pools: exact CPU from config masks */
    if (pool == WINDIVERT_MT_POOL_GAMING_IN) {
        INT32 cpu = wdmt_mask_first_bit(cfg->GamingInCpuMask);
        return (cpu >= 0) ? (UINT32)cpu : 0;
    }
    if (pool == WINDIVERT_MT_POOL_GAMING_OUT) {
        INT32 cpu = wdmt_mask_first_bit(cfg->GamingOutCpuMask);
        return (cpu >= 0) ? (UINT32)cpu : 1;
    }

    /* Normal pools: exclude gaming CPUs */
    {
        UINT64 normal_mask = cfg->CpuMask
                           & ~cfg->GamingInCpuMask
                           & ~cfg->GamingOutCpuMask;
        UINT32 n = wdmt_popcount64(normal_mask);

        if (n == 0) {
            /* Fallback: overlap with gaming CPUs */
            INT32 cpu = wdmt_mask_nth_bit(cfg->CpuMask, slot);
            return (cpu >= 0) ? (UINT32)cpu : 0;
        }

        if (pool == WINDIVERT_MT_POOL_UDP) {
            INT32 cpu = wdmt_mask_nth_bit(normal_mask, slot % n);
            return (cpu >= 0) ? (UINT32)cpu : 0;
        } else {
            UINT32 offset = n / 2;
            INT32 cpu = wdmt_mask_nth_bit(normal_mask, (offset + slot) % n);
            return (cpu >= 0) ? (UINT32)cpu : 0;
        }
    }
}

/* ============================================================ */
/* Table lifecycle                                              */
/* ============================================================ */

static int wdmt_table_alloc(WDMT_TABLE *t, UINT32 idx, UINT32 pool,
                             UINT32 prio, UINT64 ram_bytes, UINT32 slot_size)
{
    if (!t) return 0;

    wdmt_zero(t, sizeof(*t));

    t->Index      = idx;
    t->PoolId     = (LONG)pool;
    t->State      = WINDIVERT_MT_TABLE_FREE;
    t->Priority   = prio;
    t->SlotSize   = slot_size;
    t->BufferSize = ram_bytes;
    t->SlotCount  = (UINT32)(ram_bytes / slot_size);
    if (t->SlotCount < 2) t->SlotCount = 2;

    t->Buffer = (UINT8 *)VirtualAlloc(NULL, (SIZE_T)ram_bytes,
                                       MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
    if (!t->Buffer) return 0;

    WinDivertPrepareMemoryRange(t->Buffer, (SIZE_T)ram_bytes,
        g_rt.Cfg.Mt.PrefaultMemory, g_rt.Cfg.Mt.LockMemory,
        &t->BufferLocked, "MT table buffer");

    t->Active    = 0;
    t->Stop      = 0;
    t->WdHandle  = INVALID_HANDLE_VALUE;
    return 1;
}

static void wdmt_table_free(WDMT_TABLE *t)
{
    if (!t) return;
    if (t->Buffer) {
        WinDivertReleaseMemoryRange(t->Buffer, (SIZE_T)t->BufferSize,
                                    t->BufferLocked, "MT table buffer");
        t->BufferLocked = FALSE;
        VirtualFree(t->Buffer, 0, MEM_RELEASE);
        t->Buffer = NULL;
    }
}

int wdmt_table_init(WDMT_TABLE *t, UINT32 idx, UINT32 pool,
                     UINT32 prio, UINT64 ram_bytes, UINT32 slot_size)
{
    return wdmt_table_alloc(t, idx, pool, prio, ram_bytes, slot_size);
}

void wdmt_table_destroy(WDMT_TABLE *t)
{
    wdmt_table_free(t);
}

int wdmt_table_push(WDMT_TABLE *t, const void *pkt, UINT len,
                     const WINDIVERT_ADDRESS *addr)
{
    UINT32 next;
    WDMT_SLOT *slot;
    UINT8 *dst;
    const UINT8 *src;
    UINT i;

    if (!t || !t->Buffer || !pkt || len == 0) return 0;
    if (t->State != WINDIVERT_MT_TABLE_ACTIVE) return 0;
    if (len > t->SlotSize - sizeof(WDMT_SLOT) - 1) return 0;

    while (InterlockedCompareExchange(&t->Lock, 1, 0) != 0)
        YieldProcessor();

    next = (t->Head + 1) % t->SlotCount;
    if (next == t->Tail) {
        InterlockedExchange(&t->Lock, 0);
        WdmtInc64(&t->QueueFull);
        return 0;
    }

    slot = (WDMT_SLOT *)(t->Buffer + (UINT64)t->Head * t->SlotSize);
    slot->Len = len;
    if (addr) slot->Addr = *addr;
    else wdmt_zero(&slot->Addr, sizeof(slot->Addr));

    dst = slot->Data;
    src = (const UINT8 *)pkt;
    for (i = 0; i < len; i++) dst[i] = src[i];

    t->Head = next;
    InterlockedIncrement(&t->Count);
    InterlockedExchange(&t->Lock, 0);

    if (t->Index < WINDIVERT_MT_MAX_TABLES && g_table_events[t->Index])
        SetEvent(g_table_events[t->Index]);

    return 1;
}

int wdmt_table_pop(WDMT_TABLE *t, void *pkt, UINT max_len,
                    UINT *out_len, WINDIVERT_ADDRESS *addr)
{
    WDMT_SLOT *slot;
    UINT len, i;
    UINT8 *dst;
    const UINT8 *src;

    if (!t || !t->Buffer || !pkt) return 0;

    while (InterlockedCompareExchange(&t->Lock, 1, 0) != 0)
        YieldProcessor();

    if (t->Head == t->Tail) {
        InterlockedExchange(&t->Lock, 0);
        return 0;
    }

    slot = (WDMT_SLOT *)(t->Buffer + (UINT64)t->Tail * t->SlotSize);
    len = slot->Len;
    if (len > max_len) len = max_len;

    dst = (UINT8 *)pkt;
    src = slot->Data;
    for (i = 0; i < len; i++) dst[i] = src[i];

    if (addr) *addr = slot->Addr;

    t->Tail = (t->Tail + 1) % t->SlotCount;
    InterlockedDecrement(&t->Count);
    InterlockedExchange(&t->Lock, 0);

    if (out_len) *out_len = len;
    return 1;
}

/* ============================================================ */
/* Worker thread                                                */
/* ============================================================ */

DWORD WINAPI wdmt_worker_thread(LPVOID param)
{
    WDMT_TABLE *t = (WDMT_TABLE *)param;
    UINT8 packet[65536];
    UINT len;
    WINDIVERT_ADDRESS addr;
    BOOL performance_cpu_sets_applied = FALSE;

    if (!t) return 1;

    t->ThreadId = GetCurrentThreadId();

    if (g_rt.Cfg.Mt.PreferPerformanceCores)
        performance_cpu_sets_applied =
            WinDivertApplyPerformanceCpuSets(GetCurrentThread());
    if (t->AffinityMask && !performance_cpu_sets_applied) {
        GROUP_AFFINITY ga;
        wdmt_zero(&ga, sizeof(ga));
        ga.Mask  = (KAFFINITY)t->AffinityMask;
        ga.Group = (WORD)(t->LogicalCpu / 64);
        SetThreadGroupAffinity(GetCurrentThread(), &ga, NULL);
    }

    for (;;) {
        LONG state;
        UINT32 inst;
        HANDLE target;

        if (InterlockedCompareExchange(&t->Count, 0, 0) == 0 &&
            (t->Stop ||
             (g_rt.Stop &&
              InterlockedCompareExchange(&g_rt.LaneDrained, 0, 0))))
            break;

        state = t->State;
        if (state == WINDIVERT_MT_TABLE_DRAINING && t->Count == 0) {
            InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_EMPTY);
            InterlockedExchange(&t->Active, 0);
            continue;
        }
        if (state == WINDIVERT_MT_TABLE_FREE) {
            if (g_reader_stop_event)
                WaitForSingleObject(g_reader_stop_event, 100);
            else
                Sleep(1);
            continue;
        }

        if (!wdmt_table_pop(t, packet, sizeof(packet), &len, &addr)) {
            WdmtInc64(&t->IdleTicks);
            InterlockedExchange(&t->Active, 0);
            if (t->Index < WINDIVERT_MT_MAX_TABLES && g_table_events[t->Index])
                WaitForSingleObject(g_table_events[t->Index], 100);
            else
                Sleep(1);
            continue;
        }

        InterlockedExchange(&t->Active, 1);
        WdmtInc64(&t->PacketsRecv);
        WdmtAdd64(&t->BytesRecv, len);

        inst = wdmt_addr_get_instance(&addr);
        target = INVALID_HANDLE_VALUE;
        if (inst < WDMT_MAX_HANDLES &&
            g_rt.Handles[inst].WdHandle != INVALID_HANDLE_VALUE)
            target = g_rt.Handles[inst].WdHandle;

        if (g_process_hook) {
            WDMT_HOOK_RESULT hr = g_process_hook(packet, len, &addr,
                                                  target,
                                                  g_process_user_data);
            if (hr == WDMT_HOOK_DROP) {
                WdmtInc64(&t->PacketsDropped);
                wdmt_complete_inflight(inst);
                continue;
            }
        }

        /* A stop request closes admission, not delivery: packets already
         * removed from this ring still have one valid egress owner. */

        if (target != INVALID_HANDLE_VALUE) {
            UINT wlen = 0;
            if (WinDivertSend(target, packet, len, &wlen, &addr)) {
                WdmtInc64(&t->PacketsSent);
                WdmtAdd64(&t->BytesSent, wlen);
            } else {
                WdmtInc64(&t->PacketsDropped);
            }
        } else {
            WdmtInc64(&t->PacketsDropped);
        }
        wdmt_complete_inflight(inst);
    }

    return 0;
}

/* ============================================================ */
/* Lane dispatcher                                              */
/* ============================================================ */

DWORD WINAPI wdmt_lane_dispatcher(LPVOID param)
{
    UINT8  packet[65536];
    UINT64 enqueue_qpc = 0;
    LARGE_INTEGER dequeue_qpc;
    UINT   len;
    WINDIVERT_ADDRESS addr;
    WINDIVERT_PACKET_INFO info;
    (void)param;

    OutputDebugStringA("[MT-LANE] dispatcher started\n");

    for (;;) {
        UINT32 pool;
        UINT32 ids[WINDIVERT_MT_MAX_TABLES];
        UINT32 pool_n;
        UINT32 table_idx;
        UINT32 i;
        BOOL   outbound;

        if (!WdmLaneDequeue(&g_rt.LaneSched, packet, sizeof(packet),
                             &len, &addr,
                             g_rt.LaneSched.TelemetryEnabled ? &enqueue_qpc : NULL)) {
            /* Shutdown sets Stop only after readers are asked to exit. The
             * caller joins readers before joining this dispatcher, so once
             * the lane is empty no producer can add more packets. */
            if (g_rt.Stop) break;
            if (g_lane_event)
                WaitForSingleObject(g_lane_event, 100);
            else
                Sleep(1);
            continue;
        }

        if (g_rt.LaneSched.TelemetryEnabled && enqueue_qpc != 0 &&
            QueryPerformanceCounter(&dequeue_qpc)) {
            UINT64 residence_us = wdmt_qpc_elapsed_us(
                enqueue_qpc, (UINT64)dequeue_qpc.QuadPart);
            wdmt_record_latency(g_rt.LaneResidenceBuckets, residence_us);
            wdmt_atomic_max64(&g_rt.LaneResidenceMaxUs, (LONG64)residence_us);
        }

        if (!WinDivertParserParse(packet, len, &info)) {
            /* Unclassifiable packet: preserve fail-open delivery, but do not
             * bypass the shared Relay/NP/QoS hook. */
            UINT32 inst = wdmt_addr_get_instance(&addr);
            if (inst < WDMT_MAX_HANDLES)
                wdmt_send_fallback(g_rt.Handles[inst].WdHandle,
                                   packet, len, &addr);
            else
                wdmt_complete_inflight(inst);
            continue;
        }

        outbound = addr.Outbound ? TRUE : FALSE;
        pool     = wdmt_classify_pool(&info, outbound, &g_rt.Cfg);

        /* Snapshot pool membership */
        AcquireSRWLockShared(&g_rt.PoolLock);
        pool_n = g_rt.PoolTableCount[pool];
        if (pool_n > WINDIVERT_MT_MAX_TABLES)
            pool_n = WINDIVERT_MT_MAX_TABLES;
        for (i = 0; i < pool_n; i++)
            ids[i] = g_rt.PoolTables[pool][i];
        ReleaseSRWLockShared(&g_rt.PoolLock);

        if (pool_n == 0) {
            UINT32 inst = wdmt_addr_get_instance(&addr);
            if (inst < WDMT_MAX_HANDLES)
                wdmt_send_fallback(g_rt.Handles[inst].WdHandle,
                                   packet, len, &addr);
            continue;
        }

        table_idx = wdmt_shard_index_dynamic(&info, ids, pool_n,
                                              g_rt.Cfg.Mt.ShardMode);
        if (table_idx == UINT32_MAX || table_idx >= g_rt.TableCount) {
            UINT32 inst = wdmt_addr_get_instance(&addr);
            if (inst < WDMT_MAX_HANDLES)
                wdmt_send_fallback(g_rt.Handles[inst].WdHandle,
                                   packet, len, &addr);
            continue;
        }

        if (!wdmt_table_push(&g_rt.Tables[table_idx], packet, len, &addr)) {
            /* Table full — try another in the same pool */
            BOOL pushed = FALSE;
            for (i = 0; i < pool_n && !pushed; i++) {
                WDMT_TABLE *cand = &g_rt.Tables[ids[i]];
                if (cand->Index == table_idx) continue;
                if (cand->State != WINDIVERT_MT_TABLE_ACTIVE) continue;
                if ((UINT32)cand->Count < (cand->SlotCount * 3 / 4)) {
                    if (wdmt_table_push(cand, packet, len, &addr))
                        pushed = TRUE;
                }
            }
            if (!pushed) {
                /* Queue pressure is not permission to lose or bypass this
                 * packet. It has not reached RelayProcessHook yet, so the
                 * common fallback may safely make the single policy/send
                 * decision and retire its per-handle in-flight count. */
                UINT32 inst = wdmt_addr_get_instance(&addr);
                if (inst < WDMT_MAX_HANDLES) {
                    wdmt_send_fallback(g_rt.Handles[inst].WdHandle,
                                       packet, len, &addr);
                } else {
                    wdmt_complete_inflight(inst);
                }
            }
        }
    }

    OutputDebugStringA("[MT-LANE] dispatcher stopped\n");
    return 0;
}

/* ============================================================ */
/* Reader thread                                                */
/* ============================================================ */

DWORD WINAPI wdmt_reader_thread(LPVOID param)
{
    UINT32 instance = (UINT32)(ULONG_PTR)param;
    UINT8 packet[65536];
    UINT len;
    WINDIVERT_ADDRESS addr;
    WINDIVERT_PACKET_INFO info;
    UINT32 fail_strikes = 0;
    BOOL telemetry_enabled = g_rt.LaneSched.TelemetryEnabled;
    LARGE_INTEGER telemetry_recv_qpc;

    /* ★★ NEW — Overlapped I/O برای spin-poll واقعی.
     * WinDivertRecv blocking است — در حلقه spin کار نمی‌کند.
     * WinDivertRecvEx با overlapped I/O اجازه می‌دهد با
     * WaitForSingleObject(event, 0) غیربلاک‌کننده poll کنیم.
     *
     * MT reader thread مسیر OUT (client → server) رو هم هندل می‌کند.
     * spin-poll در این مسیر، latency ارسال input بازی رو کم می‌کند. */
    OVERLAPPED ov;
    HANDLE spin_event = NULL;
    ZeroMemory(&ov, sizeof(ov));
    spin_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    ov.hEvent = spin_event;

    OutputDebugStringA("[MT-READER] started\n");
    /* Read once per reader thread, not on every packet. */
    BOOL spin_useful_deferred = WinDivertNpGameBubbleGetSpinUsefulDeferred();
    LONG spin_episode_priority = WinDivertNpGameBubbleGetSpinEpisodePriority();

    while (!g_rt.Stop) {
        HANDLE h;
        BOOL recv_ok = FALSE;
        BOOL spin_report_pending = FALSE;
        UINT32 spin_report_empty_polls = 0;
        UINT32 spin_report_busy_us = 0;
        if (!InterlockedCompareExchange(&g_rt.Handles[instance].Active, 0, 0))
            break;
        h = g_rt.Handles[instance].WdHandle;
        if (h == INVALID_HANDLE_VALUE) { Sleep(1); continue; }

        /* Keep one overlapped receive pending even outside the spin
         * window. The wait timeout is recalculated from the predicted
         * deadline, allowing this reader to enter spin mode on time without
         * cancelling/restarting the pending receive. */
        if (!spin_event) {
            recv_ok = WinDivertRecv(h, packet, sizeof(packet), &len, &addr);
        } else {
            BOOL io_pending = FALSE;
            BOOL spin_episode_active = FALSE;
            UINT32 spin_episode_empty_polls = 0;
            UINT64 spin_episode_start_us = 0;
            UINT32 spin_limit_us = WinDivertNpGameBubbleGetSpinEpisodeMaxUs(TRUE);
            UINT32 configured_spin_limit_us = WinDivertNpGameBubbleGetSpinPollMaxDurationUs();
            UINT32 spin_max_iter = WinDivertNpGameBubbleGetSpinPollMaxIter();
            UINT32 spin_episode_iterations = 0;
            UINT32 spin_cpu_budget_us = 0, spin_cpu_window_ms = 1000;
            BOOL spin_cpu_budget_enabled = WinDivertNpGameBubbleGetSpinPollCpuBudget(
                &spin_cpu_budget_us, &spin_cpu_window_ms);
            UINT64 spin_cpu_window_start_ms = 0, spin_cpu_used_100ns = 0;
            UINT64 spin_cpu_last_100ns = 0;
            BOOL spin_cpu_budget_exhausted = FALSE;
            if (configured_spin_limit_us != 0 &&
                (spin_limit_us == 0 || configured_spin_limit_us < spin_limit_us))
                spin_limit_us = configured_spin_limit_us;
            BOOL spin_cap_latched = FALSE;
            LONG spin_priority = spin_episode_priority;
            LONG spin_previous_priority = THREAD_PRIORITY_ERROR_RETURN;
            BOOL spin_priority_changed = FALSE;

            for (;;) {
                if (g_rt.Stop ||
                    !InterlockedCompareExchange(&g_rt.Handles[instance].Active, 0, 0))
                    break;
                if (!io_pending) {
                    UINT addrLen = sizeof(addr);
                    len = 0;
                    ZeroMemory(&addr, sizeof(addr));
                    ResetEvent(spin_event);
                    ZeroMemory(&ov, sizeof(ov));
                    ov.hEvent = spin_event;
                    recv_ok = WinDivertRecvEx(h, packet, sizeof(packet),
                                               &len, 0, &addr, &addrLen, &ov);
                    if (recv_ok) {
                        if (len > 0) break;
                        recv_ok = FALSE;
                        continue;
                    }
                    if (GetLastError() != ERROR_IO_PENDING) {
                        recv_ok = WinDivertRecv(h, packet, sizeof(packet), &len, &addr);
                        break;
                    }
                    io_pending = TRUE;
                }
                {
                    UINT64 now_us = wdmt_now_us();
                    UINT32 wait_ms = 0;
                    BOOL spin_deadline_missed = FALSE;
                    BOOL spin_now = WinDivertNpGameBubbleGetSpinPollState(
                        now_us, TRUE, &wait_ms, &spin_deadline_missed);
                    DWORD wr;
                    if (spin_cpu_budget_enabled) {
                        UINT64 now_ms = wdmt_now_ms();
                        FILETIME created, exited, kernel, user;
                        if (spin_cpu_window_start_ms == 0 ||
                            now_ms < spin_cpu_window_start_ms ||
                            now_ms - spin_cpu_window_start_ms >= spin_cpu_window_ms) {
                            spin_cpu_window_start_ms = now_ms;
                            spin_cpu_used_100ns = 0;
                            spin_cpu_budget_exhausted = FALSE;
                        }
                        if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
                            ULARGE_INTEGER k, u;
                            UINT64 cpu_now;
                            k.LowPart=kernel.dwLowDateTime; k.HighPart=kernel.dwHighDateTime;
                            u.LowPart=user.dwLowDateTime; u.HighPart=user.dwHighDateTime;
                            cpu_now=k.QuadPart+u.QuadPart;
                            if (spin_episode_active && spin_cpu_last_100ns != 0 &&
                                cpu_now >= spin_cpu_last_100ns)
                                spin_cpu_used_100ns += cpu_now - spin_cpu_last_100ns;
                            spin_cpu_last_100ns=cpu_now;
                        }
                        if (spin_cpu_used_100ns >= (UINT64)spin_cpu_budget_us * 10ULL)
                            spin_cpu_budget_exhausted = TRUE;
                        if (spin_cpu_budget_exhausted) {
                            spin_now = FALSE;
                            wait_ms = 1;
                        }
                    }

                    /* Cap only an active spin episode. Once capped, remain
                     * event-driven until the prediction leaves its spin window. */
                    if (!spin_now) {
                        spin_cap_latched = FALSE;
                    } else if (spin_cap_latched) {
                        spin_now = FALSE;
                        wait_ms = 1;
                    } else if (spin_episode_active &&
                               ((spin_limit_us != 0 && now_us >= spin_episode_start_us &&
                                 (now_us - spin_episode_start_us) >= spin_limit_us) ||
                                spin_episode_iterations >= spin_max_iter)) {
                        spin_cap_latched = TRUE;
                        spin_now = FALSE;
                        wait_ms = 1;
                    }

                    if (spin_now && !spin_episode_active) {
                        spin_limit_us = WinDivertNpGameBubbleGetSpinEpisodeMaxUs(TRUE);
                        if (configured_spin_limit_us != 0 &&
                            (spin_limit_us == 0 || configured_spin_limit_us < spin_limit_us))
                            spin_limit_us = configured_spin_limit_us;
                        if (spin_priority != 0 && !spin_priority_changed) {
                            LONG previous = GetThreadPriority(GetCurrentThread());
                            if (previous != THREAD_PRIORITY_ERROR_RETURN &&
                                SetThreadPriority(GetCurrentThread(), spin_priority)) {
                                spin_previous_priority = previous;
                                spin_priority_changed = TRUE;
                            }
                        }
                        spin_episode_active = TRUE;
                        spin_episode_start_us = now_us;
                        spin_episode_empty_polls = 0;
                        spin_episode_iterations = 0;
                    } else if (!spin_now && spin_episode_active) {
                        UINT64 elapsed_us = (now_us >= spin_episode_start_us) ?
                                            now_us - spin_episode_start_us : 0;
                        if (elapsed_us > 0xFFFFFFFFULL) elapsed_us = 0xFFFFFFFFULL;
                        WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                            TRUE, FALSE, spin_deadline_missed,
                            spin_episode_empty_polls, (UINT32)elapsed_us);
                        spin_episode_active = FALSE;
                        if (spin_priority_changed) {
                            (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
                            spin_priority_changed = FALSE;
                        }
                    }
                    if (spin_now && spin_episode_iterations < 0xFFFFFFFFu)
                        spin_episode_iterations++;
                                        wr = WaitForSingleObject(spin_event, wait_ms);
                    if (wr == WAIT_TIMEOUT) {
                        if (spin_now) {
                            if (spin_episode_empty_polls < 0xFFFFFFFFu)
                                spin_episode_empty_polls++;
                        }
                        /* Yield for both active spin and zero-ms pre-spin polls.
                         * Keep empty-poll feedback limited to actual spin episodes. */
                        if (spin_now || wait_ms == 0)
                            YieldProcessor();
                        continue;
                    }
                    if (wr == WAIT_OBJECT_0) {
                        if (GetOverlappedResult(h, &ov, (LPDWORD)&len, FALSE)) {
                            recv_ok = TRUE;
                            io_pending = FALSE;
                            break;
                        }
                        if (GetLastError() == ERROR_IO_INCOMPLETE)
                            continue;
                    }
                    CancelIoEx(h, &ov);
                    (void)GetOverlappedResult(h, &ov, (LPDWORD)&len, TRUE);
                    io_pending = FALSE;
                    recv_ok = FALSE;
                    break;
                }
            }
            if (io_pending) {
                CancelIoEx(h, &ov);
                (void)GetOverlappedResult(h, &ov, (LPDWORD)&len, TRUE);
            }
            if (spin_episode_active) {
                UINT64 ended_us = wdmt_now_us();
                UINT64 elapsed_us = (ended_us >= spin_episode_start_us) ?
                                    ended_us - spin_episode_start_us : 0;
                if (elapsed_us > 0xFFFFFFFFULL) elapsed_us = 0xFFFFFFFFULL;
                if (!g_rt.Stop && recv_ok && len > 0 && spin_useful_deferred) {
                    spin_report_pending = TRUE;
                    spin_report_empty_polls = spin_episode_empty_polls;
                    spin_report_busy_us = (UINT32)elapsed_us;
                } else if (!g_rt.Stop && recv_ok && len > 0) {
                    BOOL useful = WinDivertRelayIsGameBubbleOutboundPacket(packet, len);
                    WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                        TRUE, useful, FALSE, spin_episode_empty_polls, (UINT32)elapsed_us);
                } else if (!g_rt.Stop) {
                    WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                        TRUE, FALSE, FALSE, spin_episode_empty_polls, (UINT32)elapsed_us);
                }
            }
            if (spin_priority_changed) {
                (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
                spin_priority_changed = FALSE;
            }
        }
        if (!recv_ok && !g_rt.Stop) {
            fail_strikes++;
            if (fail_strikes > WDMT_IDLE_SPIN_MAX) {
                if (g_reader_stop_event)
                    WaitForSingleObject(g_reader_stop_event, 10);
                else
                    Sleep(1);
            } else {
                SwitchToThread();
            }
            continue;
        }
        fail_strikes = 0;
        telemetry_recv_qpc.QuadPart = 0;
        if (telemetry_enabled)
            QueryPerformanceCounter(&telemetry_recv_qpc);

        InterlockedIncrement(&g_rt.Handles[instance].InFlight);
        wdmt_addr_set_instance(&addr, instance);

        if (!WinDivertParserParse(packet, len, &info)) {
            /* The independent NP observer can still recognize valid IP game
             * traffic when the MT classifier cannot. Keep GameBubble capture
             * prediction before QoS in this fail-open path as well. */
            (VOID)WinDivertRelayObserveGameBubbleCapturePreNat(
                packet, len, &addr);
            /* Parse failure is still a single pass through the common hook
             * before fail-open delivery. */
            wdmt_send_fallback(h, packet, len, &addr);
            if (spin_report_pending) {
                WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                    TRUE, FALSE, FALSE, spin_report_empty_polls, spin_report_busy_us);
                spin_report_pending = FALSE;
            }
            continue;
        }

        /* Sole OUT capture-observation owner: sample once before WFQ/DRR lane
         * residence and fallback dispatch. Relay hook/Core skip this timestamp
         * after the observer records it; packet routing is unchanged. */
        BOOL gamebubble_observed =
            WinDivertRelayObserveGameBubbleCapturePreNat(packet, len, &addr);

        {
            UINT32 lane_id = WdnpGameBubblePromoteMtLane(
                WdmLaneClassify(&info, &g_rt.Cfg), gamebubble_observed);
            {
                UINT64 enqueue_qpc = 0;
                BOOL lane_enqueued = WdmLaneEnqueue(
                    &g_rt.LaneSched, lane_id, packet, len, &addr,
                    telemetry_enabled ? &enqueue_qpc : NULL);
                if (telemetry_enabled && telemetry_recv_qpc.QuadPart != 0 &&
                    enqueue_qpc >= (UINT64)telemetry_recv_qpc.QuadPart &&
                    enqueue_qpc != 0) {
                    UINT64 recv_to_enqueue_us = wdmt_qpc_elapsed_us(
                        (UINT64)telemetry_recv_qpc.QuadPart, enqueue_qpc);
                    wdmt_record_latency(g_rt.RecvToEnqueueBuckets,
                                        recv_to_enqueue_us);
                }
                if (lane_enqueued) {
                    if (g_lane_event) SetEvent(g_lane_event);
                } else {
                /* A full lane queue is still a packet-path decision: send
                 * through the same Relay hook once instead of silently losing
                 * the packet or bypassing policy. */
                wdmt_send_fallback(h, packet, len, &addr);
                }
                if (spin_report_pending) {
                    BOOL useful = lane_enqueued ?
                        WinDivertRelayIsGameBubbleOutboundPacket(packet, len) : FALSE;
                    WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                        TRUE, useful, FALSE, spin_report_empty_polls, spin_report_busy_us);
                    spin_report_pending = FALSE;
                }
            }
        }
    }

    OutputDebugStringA("[MT-READER] stopped\n");

    /* ★★ NEW — cleanup overlapped I/O event */
    if (spin_event) {
        CloseHandle(spin_event);
        spin_event = NULL;
    }

    return 0;
}

/* ============================================================ */
/* Manager thread — rebalance UDP/TCP pools                     */
/* ============================================================ */

typedef struct {
    UINT32 TableCount;
    UINT32 ActiveTables;
    UINT32 TotalSlots;
    UINT32 TotalDepth;
    UINT32 FillPct;
    UINT64 QueueFullDelta;
    UINT64 WaitedDelta;
} WDMT_POOL_PRESSURE;

#define WDMT_PRESSURE_LOW     0
#define WDMT_PRESSURE_MED     1
#define WDMT_PRESSURE_HIGH    2

static void wdmt_compute_pressure(WDMT_POOL_PRESSURE *out, UINT32 pool)
{
    UINT32 n, i;
    UINT32 ids[WINDIVERT_MT_MAX_TABLES];

    wdmt_zero(out, sizeof(*out));

    AcquireSRWLockShared(&g_rt.PoolLock);
    n = g_rt.PoolTableCount[pool];
    if (n > WINDIVERT_MT_MAX_TABLES) n = WINDIVERT_MT_MAX_TABLES;
    for (i = 0; i < n; i++) ids[i] = g_rt.PoolTables[pool][i];
    ReleaseSRWLockShared(&g_rt.PoolLock);

    for (i = 0; i < n; i++) {
        WDMT_TABLE *t = &g_rt.Tables[ids[i]];
        if (t->State == WINDIVERT_MT_TABLE_ACTIVE) out->ActiveTables++;
        out->TableCount++;
        out->TotalSlots += t->SlotCount;
        out->TotalDepth += (UINT32)t->Count;
        out->QueueFullDelta += (UINT64)(t->QueueFull - t->SnapQueueFull);
        out->WaitedDelta    += (UINT64)(t->PacketsWaited - t->SnapWaited);
        t->SnapQueueFull = t->QueueFull;
        t->SnapWaited    = t->PacketsWaited;
    }

    if (out->TotalSlots)
        out->FillPct = (out->TotalDepth * 100) / out->TotalSlots;
}

static UINT32 wdmt_pressure_level(const WDMT_POOL_PRESSURE *p)
{
    UINT32 high = g_rt.Cfg.Mt.HighWatermarkPct;
    UINT32 low  = g_rt.Cfg.Mt.LowWatermarkPct;

    if (p->TableCount == 0) return WDMT_PRESSURE_HIGH;

    if (p->FillPct >= high || p->QueueFullDelta > 0 || p->WaitedDelta > 100)
        return WDMT_PRESSURE_HIGH;
    if (p->FillPct <= low && p->QueueFullDelta == 0 && p->WaitedDelta == 0)
        return WDMT_PRESSURE_LOW;
    return WDMT_PRESSURE_MED;
}

/* Add one table to a pool (UDP or TCP only) */
static BOOL wdmt_add_table(UINT32 pool)
{
    UINT32 idx, slot, cpu, prio_level;
    UINT64 max_by_cpu;
    WDMT_TABLE *t;

    if (pool == WINDIVERT_MT_POOL_GAMING_IN ||
        pool == WINDIVERT_MT_POOL_GAMING_OUT)
        return FALSE;

    if (g_rt.TableCount >= WINDIVERT_MT_MAX_TABLES) return FALSE;
    if (g_rt.TableCount >= g_rt.Cfg.Mt.MaxTables) return FALSE;

    /* Effective max based on CPUs in CpuMask */
    max_by_cpu = wdmt_popcount64(g_rt.Cfg.Mt.CpuMask);
    if (g_rt.TableCount >= max_by_cpu) return FALSE;

    idx = g_rt.TableCount;
    t   = &g_rt.Tables[idx];

    if (!wdmt_table_alloc(t, idx, pool, WINDIVERT_MT_PRIO_MID,
                           g_rt.Cfg.Mt.TableRamBytes,
                           WDMT_DEFAULT_SLOT_SIZE))
        return FALSE;

    /* Assign CPU: slot is the current pool count (before add) */
    AcquireSRWLockShared(&g_rt.PoolLock);
    slot = g_rt.PoolTableCount[pool];
    ReleaseSRWLockShared(&g_rt.PoolLock);

    cpu = wdmt_assign_cpu(pool, slot, &g_rt.Cfg.Mt);
    t->LogicalCpu   = cpu;
    t->PhysicalCore = cpu / 2;
    t->AffinityMask = wdmt_affinity_from_logical(cpu);

    t->Thread = CreateThread(NULL, 0, wdmt_worker_thread,
                              t, 0, &t->ThreadId);
    if (!t->Thread) { wdmt_table_free(t); return FALSE; }
    if (g_rt.Cfg.Mt.ReaderThreadBoost)
        WinDivertDisableThreadPowerThrottling(t->Thread);
    prio_level = g_rt.Cfg.Mt.NonGamingThreadPriority;
    wdmt_apply_thread_priority(t->Thread, prio_level);

    InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_ACTIVE);
    g_rt.TableCount++;
    wdmt_pool_add(pool, idx);
    InterlockedIncrement(&g_rt.RebalanceCount);

    return TRUE;
}

static BOOL wdmt_drain_table(WDMT_TABLE *t, UINT32 timeout_ms)
{
    UINT32 pool, waited = 0;
    if (!t) return FALSE;

    pool = (UINT32)t->PoolId;
    wdmt_pool_remove(pool, t->Index);
    InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_DRAINING);

    while (t->Count > 0 && waited < timeout_ms) {
        Sleep(5);
        waited += 5;
    }
    return (t->Count == 0);
}

static void wdmt_stop_table(WDMT_TABLE *t)
{
    if (!t || !t->Thread) return;
    InterlockedExchange(&t->Stop, 1);
    if (t->Index < WINDIVERT_MT_MAX_TABLES && g_table_events[t->Index])
        SetEvent(g_table_events[t->Index]);
    WaitForSingleObject(t->Thread, INFINITE);
    CloseHandle(t->Thread);
    t->Thread = NULL;
    wdmt_table_free(t);
    InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_FREE);
}

/* Move a table from one pool to another (UDP <-> TCP only) */
static BOOL wdmt_move_table(UINT32 from_pool, UINT32 to_pool)
{
    UINT32 n, victim, slot, cpu;
    WDMT_TABLE *t;
    GROUP_AFFINITY ga;
    BOOL performance_cpu_sets_applied = FALSE;

    if (from_pool == WINDIVERT_MT_POOL_GAMING_IN ||
        from_pool == WINDIVERT_MT_POOL_GAMING_OUT ||
        to_pool   == WINDIVERT_MT_POOL_GAMING_IN ||
        to_pool   == WINDIVERT_MT_POOL_GAMING_OUT)
        return FALSE;

    AcquireSRWLockShared(&g_rt.PoolLock);
    n = g_rt.PoolTableCount[from_pool];
    victim = (n > 0) ? g_rt.PoolTables[from_pool][n - 1] : UINT32_MAX;
    ReleaseSRWLockShared(&g_rt.PoolLock);

    if (victim == UINT32_MAX) return FALSE;

    t = &g_rt.Tables[victim];
    if (!wdmt_drain_table(t, g_rt.Cfg.Mt.TableDrainTimeoutMs)) return FALSE;

    InterlockedExchange(&t->PoolId, (LONG)to_pool);
    InterlockedExchange(&t->Priority, WINDIVERT_MT_PRIO_MID);

    AcquireSRWLockShared(&g_rt.PoolLock);
    slot = g_rt.PoolTableCount[to_pool];
    ReleaseSRWLockShared(&g_rt.PoolLock);

    cpu = wdmt_assign_cpu(to_pool, slot, &g_rt.Cfg.Mt);
    t->LogicalCpu   = cpu;
    t->PhysicalCore = cpu / 2;
    t->AffinityMask = wdmt_affinity_from_logical(cpu);

    if (t->Thread) {
        if (g_rt.Cfg.Mt.PreferPerformanceCores)
            performance_cpu_sets_applied =
                WinDivertApplyPerformanceCpuSets(t->Thread);
        if (!performance_cpu_sets_applied) {
            wdmt_zero(&ga, sizeof(ga));
            ga.Mask  = (KAFFINITY)t->AffinityMask;
            ga.Group = (WORD)(t->LogicalCpu / 64);
            SetThreadGroupAffinity(t->Thread, &ga, NULL);
        }
    }

    wdmt_pool_add(to_pool, victim);
    InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_ACTIVE);
    InterlockedIncrement(&g_rt.RebalanceCount);
    return TRUE;
}

static BOOL wdmt_remove_one(UINT32 pool)
{
    UINT32 n, victim, last;
    WDMT_TABLE *t;
    WDMT_TABLE *src;
    UINT32 old_pool;
    UINT32 prio_level;

    if (pool == WINDIVERT_MT_POOL_GAMING_IN ||
        pool == WINDIVERT_MT_POOL_GAMING_OUT)
        return FALSE;

    if (g_rt.TableCount <= g_rt.Cfg.Mt.MinTables) return FALSE;

    AcquireSRWLockShared(&g_rt.PoolLock);
    n = g_rt.PoolTableCount[pool];
    victim = (n > 1) ? g_rt.PoolTables[pool][n - 1] : UINT32_MAX;
    ReleaseSRWLockShared(&g_rt.PoolLock);

    if (victim == UINT32_MAX) return FALSE;

    t = &g_rt.Tables[victim];
    if (!wdmt_drain_table(t, g_rt.Cfg.Mt.TableDrainTimeoutMs)) return FALSE;

    wdmt_stop_table(t);

    /* Swap the last table into the freed slot */
    last = g_rt.TableCount - 1;
    if (victim != last) {
        src = &g_rt.Tables[last];
        old_pool = (UINT32)src->PoolId;

        wdmt_pool_remove(old_pool, last);
        wdmt_pool_add(old_pool, victim);

        InterlockedExchange(&src->Stop, 1);
        if (src->Thread) {
            if (src->Index < WINDIVERT_MT_MAX_TABLES &&
                g_table_events[src->Index])
                SetEvent(g_table_events[src->Index]);
            WaitForSingleObject(src->Thread, INFINITE);
            CloseHandle(src->Thread);
            src->Thread = NULL;
        }

        g_rt.Tables[victim] = *src;
        g_rt.Tables[victim].Index = victim;
        wdmt_zero(src, sizeof(*src));

        g_rt.Tables[victim].Stop = 0;
        g_rt.Tables[victim].Thread = CreateThread(
            NULL, 0, wdmt_worker_thread,
            &g_rt.Tables[victim], 0,
            &g_rt.Tables[victim].ThreadId);

        if (g_rt.Tables[victim].Thread) {
            if (g_rt.Cfg.Mt.ReaderThreadBoost)
                WinDivertDisableThreadPowerThrottling(g_rt.Tables[victim].Thread);
            prio_level = g_rt.Cfg.Mt.NonGamingThreadPriority;
            wdmt_apply_thread_priority(g_rt.Tables[victim].Thread, prio_level);
        }
    }

    g_rt.TableCount--;
    InterlockedIncrement(&g_rt.RebalanceCount);
    return TRUE;
}

DWORD WINAPI wdmt_manager_thread(LPVOID param)
{
    (void)param;
    OutputDebugStringA("[MT-MGR] manager started\n");

    while (!g_rt.Stop) {
        DWORD t0;
        WDMT_POOL_PRESSURE up, tp;
        UINT32 ul, tl;

        Sleep(g_rt.Cfg.Mt.RebalanceIntervalMs ?
              g_rt.Cfg.Mt.RebalanceIntervalMs : 250);
        if (g_rt.Stop) break;

        t0 = GetTickCount();

        wdmt_compute_pressure(&up, WINDIVERT_MT_POOL_UDP);
        wdmt_compute_pressure(&tp, WINDIVERT_MT_POOL_TCP_OTHER);

        ul = wdmt_pressure_level(&up);
        tl = wdmt_pressure_level(&tp);

        if (ul == WDMT_PRESSURE_HIGH && tl == WDMT_PRESSURE_LOW &&
            tp.TableCount > 1) {
            wdmt_move_table(WINDIVERT_MT_POOL_TCP_OTHER,
                             WINDIVERT_MT_POOL_UDP);
        } else if (tl == WDMT_PRESSURE_HIGH && ul == WDMT_PRESSURE_LOW &&
                   up.TableCount > 1) {
            wdmt_move_table(WINDIVERT_MT_POOL_UDP,
                             WINDIVERT_MT_POOL_TCP_OTHER);
        } else if (ul == WDMT_PRESSURE_HIGH && tl == WDMT_PRESSURE_HIGH) {
            wdmt_add_table(WINDIVERT_MT_POOL_UDP) ||
            wdmt_add_table(WINDIVERT_MT_POOL_TCP_OTHER);
        } else if (ul == WDMT_PRESSURE_LOW && tl == WDMT_PRESSURE_LOW &&
                   g_rt.TableCount > g_rt.Cfg.Mt.MinTables) {
            UINT32 victim = (up.TableCount > tp.TableCount) ?
                WINDIVERT_MT_POOL_UDP : WINDIVERT_MT_POOL_TCP_OTHER;
            wdmt_remove_one(victim);
        }

        InterlockedExchange(&g_rt.LastRebalanceMs,
                             (LONG)(GetTickCount() - t0));
    }

    OutputDebugStringA("[MT-MGR] manager stopped\n");
    return 0;
}

/* ============================================================ */
/* Init                                                         */
/* ============================================================ */

BOOL WinDivertMtInitInternal(VOID)
{
    UINT32 initial, min_tables, remaining, udp_count, tcp_count, i;

    if (InterlockedCompareExchange(&g_rt.InitDone, 1, 0) != 0)
        return (g_rt.Enabled != 0);

    wdmt_zero(&g_rt, sizeof(g_rt));
    InitializeCriticalSection(&g_rt.InitCs);
    InitializeCriticalSection(&g_rt.HandleCs);
    InitializeSRWLock(&g_rt.PoolLock);
    if (!QueryPerformanceFrequency(&g_rt.PerfFreq)) {
        g_rt.PerfFreq.QuadPart = 0;
        OutputDebugStringA("[MT-TELEMETRY] QueryPerformanceFrequency failed; latency histograms unavailable\n");
    }

    g_lane_event        = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_reader_stop_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (i = 0; i < WINDIVERT_MT_MAX_TABLES; i++)
        g_table_events[i] = CreateEventA(NULL, FALSE, FALSE, NULL);

    if (!g_lane_event || !g_reader_stop_event) goto fail;

    for (i = 0; i < WDMT_MAX_HANDLES; i++) {
        g_rt.Handles[i].WdHandle = INVALID_HANDLE_VALUE;
        g_rt.Handles[i].Active   = 0;
    }
    g_rt.HandleCount = 0;

    WinDivertCpuTopology(&g_rt.Topology);

    if (!WinDivertConfigLoad(&g_rt.Cfg)) goto fail;
    if (g_rt.Cfg.Mt.ReaderThreadBoost)
        WinDivertDisableProcessPowerThrottling();
    if (!g_rt.Cfg.Mt.Enabled) { g_rt.Enabled = 0; return TRUE; }

    if (!WdmLaneInit(&g_rt.LaneSched, &g_rt.Cfg)) goto fail;
    if (g_rt.PerfFreq.QuadPart <= 0)
        g_rt.LaneSched.TelemetryEnabled = FALSE;

    if (g_rt.Cfg.Mt.EnableLatencyTelemetry) {
        g_rt.TelemetryThread = CreateThread(NULL, 0, wdmt_telemetry_thread,
                                             NULL, 0, NULL);
        if (!g_rt.TelemetryThread) {
            char msg[160];
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                "[MT-TELEMETRY] sampler thread creation failed error=%lu\n",
                (unsigned long)GetLastError());
            OutputDebugStringA(msg);
        }
    }

    /* Enforce minimum: 2 gaming + 1 UDP + 1 TCP = 4 */
    min_tables = g_rt.Cfg.Mt.MinTables;
    if (min_tables < 4) min_tables = 4;

    initial = g_rt.Cfg.Mt.InitialTables;
    if (initial < min_tables) initial = min_tables;
    if (initial > g_rt.Cfg.Mt.MaxTables) initial = g_rt.Cfg.Mt.MaxTables;

    /* ────────────────────────────────────────────────────────────
     * 1. GAMING_IN table — dedicated CPU
     * ──────────────────────────────────────────────────────────── */
    {
        WDMT_TABLE *t = &g_rt.Tables[0];
        UINT32 cpu = wdmt_assign_cpu(WINDIVERT_MT_POOL_GAMING_IN, 0,
                                       &g_rt.Cfg.Mt);

        if (!wdmt_table_alloc(t, 0, WINDIVERT_MT_POOL_GAMING_IN,
                               WINDIVERT_MT_PRIO_HIGH,
                               g_rt.Cfg.Mt.TableRamBytes,
                               WDMT_DEFAULT_SLOT_SIZE))
            goto fail;

        t->LogicalCpu   = cpu;
        t->PhysicalCore = cpu / 2;
        t->AffinityMask = wdmt_affinity_from_logical(cpu);
        InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_ACTIVE);

        t->Thread = CreateThread(NULL, 0, wdmt_worker_thread,
                                  t, 0, &t->ThreadId);
        if (t->Thread) {
            if (g_rt.Cfg.Mt.ReaderThreadBoost)
                WinDivertDisableThreadPowerThrottling(t->Thread);
            wdmt_apply_thread_priority(t->Thread,
                                        g_rt.Cfg.Mt.GamingThreadPriority);
        }

        g_rt.TableCount = 1;
        wdmt_pool_add(WINDIVERT_MT_POOL_GAMING_IN, 0);
    }

    /* ────────────────────────────────────────────────────────────
     * 2. GAMING_OUT table — dedicated CPU
     * ──────────────────────────────────────────────────────────── */
    {
        WDMT_TABLE *t = &g_rt.Tables[1];
        UINT32 cpu = wdmt_assign_cpu(WINDIVERT_MT_POOL_GAMING_OUT, 0,
                                       &g_rt.Cfg.Mt);

        if (!wdmt_table_alloc(t, 1, WINDIVERT_MT_POOL_GAMING_OUT,
                               WINDIVERT_MT_PRIO_HIGH,
                               g_rt.Cfg.Mt.TableRamBytes,
                               WDMT_DEFAULT_SLOT_SIZE))
            goto fail;

        t->LogicalCpu   = cpu;
        t->PhysicalCore = cpu / 2;
        t->AffinityMask = wdmt_affinity_from_logical(cpu);
        InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_ACTIVE);

        t->Thread = CreateThread(NULL, 0, wdmt_worker_thread,
                                  t, 0, &t->ThreadId);
        if (t->Thread) {
            if (g_rt.Cfg.Mt.ReaderThreadBoost)
                WinDivertDisableThreadPowerThrottling(t->Thread);
            wdmt_apply_thread_priority(t->Thread,
                                        g_rt.Cfg.Mt.GamingThreadPriority);
        }

        g_rt.TableCount = 2;
        wdmt_pool_add(WINDIVERT_MT_POOL_GAMING_OUT, 1);
    }

    /* ────────────────────────────────────────────────────────────
     * 3. UDP + TCP tables — remaining count split 50/50
     * ──────────────────────────────────────────────────────────── */
    remaining = initial - 2;
    if (remaining < 2) remaining = 2;

    udp_count = remaining / 2;
    if (udp_count < 1) udp_count = 1;
    tcp_count = remaining - udp_count;
    if (tcp_count < 1) { tcp_count = 1; udp_count = remaining - 1; }

    for (i = 0; i < remaining; i++) {
        UINT32 pool = (i < udp_count) ?
            WINDIVERT_MT_POOL_UDP : WINDIVERT_MT_POOL_TCP_OTHER;
        UINT32 idx = 2 + i;
        UINT32 slot = (pool == WINDIVERT_MT_POOL_UDP) ? i : (i - udp_count);
        UINT32 cpu = wdmt_assign_cpu(pool, slot, &g_rt.Cfg.Mt);
        WDMT_TABLE *t = &g_rt.Tables[idx];

        if (!wdmt_table_alloc(t, idx, pool, WINDIVERT_MT_PRIO_MID,
                               g_rt.Cfg.Mt.TableRamBytes,
                               WDMT_DEFAULT_SLOT_SIZE))
            goto fail;

        t->LogicalCpu   = cpu;
        t->PhysicalCore = cpu / 2;
        t->AffinityMask = wdmt_affinity_from_logical(cpu);
        InterlockedExchange(&t->State, WINDIVERT_MT_TABLE_ACTIVE);

        t->Thread = CreateThread(NULL, 0, wdmt_worker_thread,
                                  t, 0, &t->ThreadId);
        if (t->Thread) {
            if (g_rt.Cfg.Mt.ReaderThreadBoost)
                WinDivertDisableThreadPowerThrottling(t->Thread);
            wdmt_apply_thread_priority(t->Thread,
                                        g_rt.Cfg.Mt.NonGamingThreadPriority);
        }

        g_rt.TableCount = idx + 1;
        wdmt_pool_add(pool, idx);
    }

    /* Lane dispatcher */
    g_rt.LaneThread = CreateThread(NULL, 0, wdmt_lane_dispatcher,
                                    NULL, 0, NULL);
    if (g_rt.LaneThread) {
        if (g_rt.Cfg.Mt.ReaderThreadBoost)
            WinDivertDisableThreadPowerThrottling(g_rt.LaneThread);
        if (g_rt.Cfg.Mt.PreferPerformanceCores)
            WinDivertApplyPerformanceCpuSets(g_rt.LaneThread);
        SetThreadPriority(g_rt.LaneThread, THREAD_PRIORITY_HIGHEST);
    }

    /* Manager */
    if (g_rt.Cfg.Mt.RebalanceIntervalMs > 0) {
        g_rt.ManagerThread = CreateThread(NULL, 0, wdmt_manager_thread,
                                           NULL, 0, NULL);
        if (g_rt.ManagerThread)
            SetThreadPriority(g_rt.ManagerThread,
                               THREAD_PRIORITY_ABOVE_NORMAL);
    }

    g_rt.Enabled = 1;
    OutputDebugStringA("[MT] runtime up — gaming isolated\n");
    return TRUE;

fail:
    WinDivertMtShutdownInternal();
    return FALSE;
}

/* ============================================================ */
/* Shutdown                                                     */
/* ============================================================ */

VOID WinDivertMtShutdownInternal(VOID)
{
    UINT32 i;

    if (!g_rt.Enabled && !g_rt.InitDone) return;

    InterlockedExchange(&g_rt.Stop, 1);

    if (g_lane_event) SetEvent(g_lane_event);
    if (g_reader_stop_event) SetEvent(g_reader_stop_event);
    if (g_rt.TelemetryThread) {
        WaitForSingleObject(g_rt.TelemetryThread, INFINITE);
        CloseHandle(g_rt.TelemetryThread);
        g_rt.TelemetryThread = NULL;
    }
    for (i = 0; i < WINDIVERT_MT_MAX_TABLES; i++)
        if (g_table_events[i]) SetEvent(g_table_events[i]);

    /* Stop receive only. Workers may still need WinDivertSend while draining
     * packets already accepted into MT lanes; SEND shutdown here would make
     * those final deliveries fail before Relay closes the shared handles. */
    EnterCriticalSection(&g_rt.HandleCs);
    for (i = 0; i < WDMT_MAX_HANDLES; i++) {
        if (g_rt.Handles[i].Active &&
            g_rt.Handles[i].WdHandle != INVALID_HANDLE_VALUE) {
            WinDivertShutdown(g_rt.Handles[i].WdHandle,
                               WINDIVERT_SHUTDOWN_RECV);
        }
    }
    LeaveCriticalSection(&g_rt.HandleCs);

    if (g_rt.ManagerThread) {
        WaitForSingleObject(g_rt.ManagerThread, INFINITE);
        CloseHandle(g_rt.ManagerThread);
        g_rt.ManagerThread = NULL;
    }

    /* Stop all producers before draining consumers: first join readers, then
     * let the lane dispatcher empty its queue, then let table workers empty
     * their rings. This prevents shutdown from silently discarding queued
     * packets or enqueueing into a worker that has already exited. */
    for (i = 0; i < WDMT_MAX_HANDLES; i++) {
        if (g_rt.Handles[i].ReaderThread) {
            WaitForSingleObject(g_rt.Handles[i].ReaderThread, INFINITE);
            CloseHandle(g_rt.Handles[i].ReaderThread);
            g_rt.Handles[i].ReaderThread = NULL;
        }
    }

    if (g_rt.LaneThread) {
        WaitForSingleObject(g_rt.LaneThread, INFINITE);
        CloseHandle(g_rt.LaneThread);
        g_rt.LaneThread = NULL;
    }
    WdmLaneShutdown(&g_rt.LaneSched);

    InterlockedExchange(&g_rt.LaneDrained, 1);
    for (i = 0; i < g_rt.TableCount; i++)
        if (i < WINDIVERT_MT_MAX_TABLES && g_table_events[i])
            SetEvent(g_table_events[i]);

    for (i = 0; i < g_rt.TableCount; i++) {
        if (g_rt.Tables[i].Thread) {
            /* Workers exit only after LaneDrained is set and their ring is
             * empty; do not set per-table Stop before the queue is drained. */
            WaitForSingleObject(g_rt.Tables[i].Thread, INFINITE);
            CloseHandle(g_rt.Tables[i].Thread);
            g_rt.Tables[i].Thread = NULL;
        }
        g_rt.Tables[i].Stop = 1;
    }

    /* Only now are all producers and consumers gone, so invalidate the
     * handles in the MT registry. Relay closes the actual handles later. */
    for (i = 0; i < WDMT_MAX_HANDLES; i++) {
        g_rt.Handles[i].WdHandle = INVALID_HANDLE_VALUE;
        g_rt.Handles[i].Active = 0;
    }
    g_rt.HandleCount = 0;

    for (i = 0; i < g_rt.TableCount; i++)
        wdmt_table_free(&g_rt.Tables[i]);

    if (g_lane_event)        { CloseHandle(g_lane_event);        g_lane_event = NULL; }
    if (g_reader_stop_event) { CloseHandle(g_reader_stop_event); g_reader_stop_event = NULL; }
    for (i = 0; i < WINDIVERT_MT_MAX_TABLES; i++) {
        if (g_table_events[i]) {
            CloseHandle(g_table_events[i]);
            g_table_events[i] = NULL;
        }
    }

    g_rt.TableCount = 0;
    g_rt.Enabled    = 0;
    g_rt.InitDone   = 0;
}

/* ============================================================ */
/* Hook installation                                            */
/* ============================================================ */

BOOL WinDivertMtSetProcessHookInternal(WDMT_PROCESS_HOOK hook,
                                        void *user_data)
{
    g_process_hook      = hook;
    g_process_user_data = user_data;
    OutputDebugStringA("[MT] process hook installed\n");
    return TRUE;
}

/* ============================================================ */
/* Reload config                                                */
/* ============================================================ */

BOOL WinDivertMtReloadConfigInternal(VOID)
{
    WINDIVERT_CONFIG nc;
    UINT32 i;

    if (!WinDivertConfigLoad(&nc)) return FALSE;

    EnterCriticalSection(&g_rt.InitCs);

    g_rt.Cfg.Mt.LaneItemMax    = nc.Mt.LaneItemMax;
    g_rt.Cfg.Mt.LaneBurstMax   = nc.Mt.LaneBurstMax;
    g_rt.Cfg.Mt.PrefaultMemory = nc.Mt.PrefaultMemory;
    g_rt.Cfg.Mt.LockMemory     = nc.Mt.LockMemory;
    g_rt.Cfg.Mt.ReaderThreadBoost = nc.Mt.ReaderThreadBoost;
    g_rt.Cfg.Mt.HighWatermarkPct = nc.Mt.HighWatermarkPct;
    g_rt.Cfg.Mt.LowWatermarkPct  = nc.Mt.LowWatermarkPct;
    g_rt.Cfg.Mt.RebalanceIntervalMs = nc.Mt.RebalanceIntervalMs;
    g_rt.Cfg.Mt.MinTables      = nc.Mt.MinTables;
    g_rt.Cfg.Mt.MaxTables      = nc.Mt.MaxTables;
    g_rt.Cfg.Mt.TableDrainTimeoutMs = nc.Mt.TableDrainTimeoutMs;

    g_rt.Cfg.Mt.GamingUdpPortRangeCount = nc.Mt.GamingUdpPortRangeCount;
    for (i = 0; i < nc.Mt.GamingUdpPortRangeCount; i++)
        g_rt.Cfg.Mt.GamingUdpPortRanges[i] = nc.Mt.GamingUdpPortRanges[i];

    g_rt.Cfg.Mt.GamingTcpPortRangeCount = nc.Mt.GamingTcpPortRangeCount;
    for (i = 0; i < nc.Mt.GamingTcpPortRangeCount; i++)
        g_rt.Cfg.Mt.GamingTcpPortRanges[i] = nc.Mt.GamingTcpPortRanges[i];

    LeaveCriticalSection(&g_rt.InitCs);
    return TRUE;
}

BOOL WinDivertMtIsEnabledInternal(VOID)
{
    return (g_rt.Enabled != 0);
}

/* ============================================================ */
/* Handle management                                            */
/* ============================================================ */

HANDLE WinDivertMtOpenInternal(const char *filter,
                                WINDIVERT_LAYER layer,
                                INT16 priority,
                                UINT64 flags)
{
    HANDLE h = WinDivertOpen(filter, layer, priority, flags);
    UINT32 slot, i;

    if (h == INVALID_HANDLE_VALUE) return h;
    if (!g_rt.Enabled) return h;

    EnterCriticalSection(&g_rt.HandleCs);

    slot = WDMT_MAX_HANDLES;
    for (i = 0; i < WDMT_MAX_HANDLES; i++) {
        if (!g_rt.Handles[i].Active) { slot = i; break; }
    }

    if (slot == WDMT_MAX_HANDLES) {
        LeaveCriticalSection(&g_rt.HandleCs);
        OutputDebugStringA("[MT] handle slots full\n");
        return h;
    }

    g_rt.Handles[slot].WdHandle = h;
    g_rt.Handles[slot].Instance = slot;
    InterlockedExchange(&g_rt.Handles[slot].Active, 1);

    g_rt.Handles[slot].ReaderThread = CreateThread(
        NULL, 0, wdmt_reader_thread,
        (LPVOID)(ULONG_PTR)slot, 0,
        &g_rt.Handles[slot].ReaderThreadId);

    if (g_rt.Handles[slot].ReaderThread) {
        if (g_rt.Cfg.Mt.ReaderThreadBoost)
            WinDivertDisableThreadPowerThrottling(g_rt.Handles[slot].ReaderThread);
        if (g_rt.Cfg.Mt.PreferPerformanceCores)
            WinDivertApplyPerformanceCpuSets(g_rt.Handles[slot].ReaderThread);
        if (g_rt.Cfg.Mt.ReaderAffinityMask != 0)
            WinDivertApplyReaderAffinity(g_rt.Handles[slot].ReaderThread,
                g_rt.Cfg.Mt.ReaderAffinityMask, "MT reader");
        SetThreadPriority(g_rt.Handles[slot].ReaderThread,
                           THREAD_PRIORITY_HIGHEST);
    }

    InterlockedIncrement(&g_rt.HandleCount);
    LeaveCriticalSection(&g_rt.HandleCs);

    OutputDebugStringA("[MT] handle added\n");
    return h;
}

BOOL WinDivertMtRecvInternal(HANDLE handle, VOID *packet, UINT packet_len,
                              UINT *read_len, WINDIVERT_ADDRESS *addr)
{
    if (g_rt.Enabled) {
        BOOL is_mt_handle = FALSE;
        UINT32 i;

        EnterCriticalSection(&g_rt.HandleCs);
        for (i = 0; i < WDMT_MAX_HANDLES; i++) {
            if (g_rt.Handles[i].Active &&
                g_rt.Handles[i].WdHandle == handle) {
                is_mt_handle = TRUE;
                break;
            }
        }
        LeaveCriticalSection(&g_rt.HandleCs);

        if (is_mt_handle) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
    }
    return WinDivertRecv(handle, packet, packet_len, read_len, addr);
}

BOOL WinDivertMtSendInternal(HANDLE handle, const VOID *packet,
                              UINT packet_len, UINT *write_len,
                              const WINDIVERT_ADDRESS *addr)
{
    return WinDivertSend(handle, packet, packet_len, write_len, addr);
}

BOOL WinDivertMtCloseInternal(HANDLE handle)
{
    if (g_rt.Enabled) {
        UINT32 i;
        EnterCriticalSection(&g_rt.HandleCs);
        for (i = 0; i < WDMT_MAX_HANDLES; i++) {
            if (g_rt.Handles[i].Active &&
                g_rt.Handles[i].WdHandle == handle) {

                InterlockedExchange(&g_rt.Handles[i].Active, 0);

                /* Unblock a reader stuck in Recv before joining it. Only
                 * shut down receive; the handle's send side remains valid
                 * until the reader has exited and WinDivertClose runs. */
                WinDivertShutdown(handle, WINDIVERT_SHUTDOWN_RECV);
                if (g_reader_stop_event) SetEvent(g_reader_stop_event);

                if (g_rt.Handles[i].ReaderThread) {
                    WaitForSingleObject(g_rt.Handles[i].ReaderThread, INFINITE);
                    CloseHandle(g_rt.Handles[i].ReaderThread);
                    g_rt.Handles[i].ReaderThread = NULL;
                }

                /* The reader is stopped, but packets already tagged with this
                 * instance may still be in the lane/table queues. Keep the
                 * handle valid until each has reached one terminal outcome. */
                while (InterlockedCompareExchange(&g_rt.Handles[i].InFlight, 0, 0) > 0)
                    Sleep(1);

                g_rt.Handles[i].WdHandle = INVALID_HANDLE_VALUE;
                InterlockedDecrement(&g_rt.HandleCount);
                break;
            }
        }
        LeaveCriticalSection(&g_rt.HandleCs);
    }
    return WinDivertClose(handle);
}

/* ============================================================ */
/* Stats / pool info                                            */
/* ============================================================ */

BOOL WinDivertMtGetStatsInternal(UINT32 idx, WINDIVERT_MT_STATS *out)
{
    WDMT_TABLE *t;

    if (!out || idx >= g_rt.TableCount) return FALSE;

    t = &g_rt.Tables[idx];
    wdmt_zero(out, sizeof(*out));

    out->PacketsRecv    = (UINT64)t->PacketsRecv;
    out->PacketsSent    = (UINT64)t->PacketsSent;
    out->PacketsDropped = (UINT64)t->PacketsDropped;
    out->PacketsWaited  = (UINT64)t->PacketsWaited;
    out->QueueFull      = (UINT64)t->QueueFull;
    out->BytesRecv      = (UINT64)t->BytesRecv;
    out->BytesSent      = (UINT64)t->BytesSent;
    out->QueueDepth     = (UINT32)t->Count;
    out->QueueCapacity  = t->SlotCount;
    out->ThreadId       = t->ThreadId;
    out->LogicalCpu     = t->LogicalCpu;
    out->PhysicalCore   = t->PhysicalCore;
    out->PoolId         = (UINT32)t->PoolId;
    out->Priority       = t->Priority;
    out->State          = (UINT32)t->State;

    return TRUE;
}

BOOL WinDivertMtGetAggregateStatsInternal(WINDIVERT_MT_AGGREGATE_STATS *out)
{
    UINT32 i;

    if (!out) return FALSE;
    wdmt_zero(out, sizeof(*out));

    for (i = 0; i < g_rt.TableCount; i++) {
        WDMT_TABLE *t = &g_rt.Tables[i];
        if (t->State == WINDIVERT_MT_TABLE_FREE) continue;
        out->TotalRecv     += (UINT64)t->PacketsRecv;
        out->TotalSent     += (UINT64)t->PacketsSent;
        out->TotalDropped  += (UINT64)t->PacketsDropped;
        out->TotalWaited   += (UINT64)t->PacketsWaited;
        out->TotalQueueFull += (UINT64)t->QueueFull;
        if (t->State == WINDIVERT_MT_TABLE_ACTIVE) out->ActiveTables++;
    }

    out->TotalTables = g_rt.TableCount;
    out->Enabled     = (UINT32)g_rt.Enabled;
    out->MinTables   = g_rt.Cfg.Mt.MinTables;
    out->MaxTables   = g_rt.Cfg.Mt.MaxTables;

    AcquireSRWLockShared(&g_rt.PoolLock);
    out->UdpTables       = g_rt.PoolTableCount[WINDIVERT_MT_POOL_UDP];
    out->TcpTables       = g_rt.PoolTableCount[WINDIVERT_MT_POOL_TCP_OTHER];
    out->GamingInTables  = g_rt.PoolTableCount[WINDIVERT_MT_POOL_GAMING_IN];
    out->GamingOutTables = g_rt.PoolTableCount[WINDIVERT_MT_POOL_GAMING_OUT];
    ReleaseSRWLockShared(&g_rt.PoolLock);

    out->RebalanceCount  = (UINT32)g_rt.RebalanceCount;
    out->LastRebalanceMs = (UINT32)g_rt.LastRebalanceMs;
    return TRUE;
}

BOOL WinDivertMtGetLatencyTelemetryStatsInternal(WINDIVERT_MT_LATENCY_STATS *out)
{
    UINT32 i;
    if (!out) return FALSE;
    wdmt_zero(out, sizeof(*out));

    out->Enabled = g_rt.LaneSched.TelemetryEnabled ? 1u : 0u;
    out->TotalDroppedFull = (UINT64)InterlockedCompareExchange64(
        &g_rt.LaneSched.TotalDroppedFull, 0, 0);
    out->LaneResidenceMaxUs = (UINT64)InterlockedCompareExchange64(
        &g_rt.LaneResidenceMaxUs, 0, 0);
    out->PageFaultCount = (UINT64)InterlockedCompareExchange64(
        &g_rt.PageFaultCount, 0, 0);
    out->PageFaultDelta = (UINT64)InterlockedCompareExchange64(
        &g_rt.PageFaultDelta, 0, 0);
    out->PageFaultSampleValid = (UINT32)InterlockedCompareExchange(
        &g_rt.PageFaultSampleValid, 0, 0);

    for (i = 0; i < WINDIVERT_MT_LATENCY_BUCKETS; i++) {
        out->RecvToEnqueueBuckets[i] = (UINT64)InterlockedCompareExchange64(
            &g_rt.RecvToEnqueueBuckets[i], 0, 0);
        out->LaneResidenceBuckets[i] = (UINT64)InterlockedCompareExchange64(
            &g_rt.LaneResidenceBuckets[i], 0, 0);
    }
    return TRUE;
}

BOOL WinDivertMtGetPoolInfoInternal(UINT32 pool_id,
                                     WINDIVERT_MT_POOL_INFO *out)
{
    UINT32 n, i;

    if (!out || pool_id >= WINDIVERT_MT_POOL_COUNT) return FALSE;
    wdmt_zero(out, sizeof(*out));
    out->PoolId = pool_id;

    AcquireSRWLockShared(&g_rt.PoolLock);
    n = g_rt.PoolTableCount[pool_id];
    if (n > WINDIVERT_MT_MAX_TABLES) n = WINDIVERT_MT_MAX_TABLES;
    for (i = 0; i < n; i++) {
        UINT32 tid = g_rt.PoolTables[pool_id][i];
        out->TableIds[i] = tid;
        if (g_rt.Tables[tid].State == WINDIVERT_MT_TABLE_ACTIVE)
            out->ActiveTables++;
    }
    out->TableCount = n;
    ReleaseSRWLockShared(&g_rt.PoolLock);
    return TRUE;
}

UINT32 WinDivertMtClassifyPacketInternal(const VOID *packet, UINT packet_len)
{
    WINDIVERT_PACKET_INFO info;
    if (!WinDivertParserParse(packet, packet_len, &info))
        return WINDIVERT_MT_PRIO_MID;
    if (wdmt_is_gaming_packet(&info, &g_rt.Cfg))
        return WINDIVERT_MT_PRIO_HIGH;
    return WINDIVERT_MT_PRIO_MID;
}