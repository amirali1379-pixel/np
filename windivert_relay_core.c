/*
 * windivert_relay_core.c
 *
 * Spoof NAT Relay — تمام منطق relay داخل DLL.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

/* ★ باید قبل از اولین include داخلی باشه */
#ifndef WINDIVERTEXPORT
#define WINDIVERTEXPORT extern
#endif

#include "windivert.h"
#include "windivert_config.h"
#include "windivert_relay_core.h"
#include "windivert_relay_control_hub.h"
/* ★★ REMOVED: #include "windivert_cake.h" — CAKE moved to NP layer */
#include "windivert_dns_cache.h"
#include "DNSM-C/windivert_dns_mux.h"
/* ─────────────────────────────────────────────────────────────
 * Issue 0 — XDP/eBPF disabled on Windows.
 *
 * The XDP/eBPF source files are left intact (commented out only
 * at the relay call sites). The relay path never calls into them.
 *
 * The RLY_STATE struct no longer holds XdpOut / XdpIn / EbpfProgramId
 * fields, so neither windivert_xdp.h nor windivert_ebpf.h needs to
 * be #included here. This keeps the relay translation unit clean
 * of any XDP/eBPF type dependency.
 * ────────────────────────────────────────────────────────────
 * #include "windivert_xdp.h"     ← removed — see Issue 0 above
 * #include "windivert_ebpf.h"   ← removed — see Issue 0 above
 * ──────────────────────────────────────────────────────────── */
#include "windivert_mt.h"
#include "mirror_buffer.h"
#include "DNSM-C/windivert_engine.h"
#include "DNSM-C/windivert_dispatch.h"
#include "np/windivert_np.h"
#include "DNSM-C/windivert_control_center.h"
#include "DNSM-C/dns_mux/windivert_dns_mux_core.h"
#include "DNSM-C/dns_mux/windivert_dns_mux_parse.h"
#include "DNSM-C/dns_mux/windivert_dns_mux_cache.h"
#include "windivert_relay_dns_async.h"
#include "relay/windivert_qos_engine.h"


extern BOOL WinDivertNpSetQueueConsumerEnabled(BOOL enabled);
extern BOOL WinDivertNpSetDequeueEnabled(BOOL enabled);

/* GameBubble relay integration is implemented in rly_thread_in below. */
extern UINT32 WinDivertNpGameBubbleGetSpinEpisodeMaxUs(BOOL outbound);
extern LONG WinDivertNpGameBubbleGetSpinEpisodePriority(VOID);
extern BOOL WinDivertNpGameBubbleGetSpinUsefulDeferred(VOID);

#ifndef YieldProcessor
#define YieldProcessor() __nop()
#endif


extern BOOL WinDivertMtSetProcessHook(WDMT_PROCESS_HOOK hook, void *user_data);
extern VOID WinDivertSetPolicyBypass(BOOL on);


/* ★ Forward declaration — RelayProcessHook قبل از WinDivertRelayStart تعریف می‌شه */
static WDMT_HOOK_RESULT RelayProcessHook(
    UINT8             *pkt,
    UINT               len,
    WINDIVERT_ADDRESS *addr,
    HANDLE             wd_handle,
    void              *user_data);
static WDNP_PACKET_ACTION rly_np_process_packet(
    UINT8 *pkt, UINT len, WINDIVERT_ADDRESS *addr, HANDLE wd_handle);
static VOID rly_np_observe_gamebubble_capture(
    const UINT8 *pkt, UINT len, const WINDIVERT_ADDRESS *addr, BOOL pre_nat);
static BOOL rly_dns_async_start(VOID);
static BOOL rly_dns_async_enqueue(const char *domain);
static VOID rly_dns_async_stop(VOID);
static DWORD WINAPI rly_thread_dns_resolver(LPVOID context);

        

/* ============================================================ */
/*  LOG LEVELS                                                  */
/* ============================================================ */

#define RLY_LOG_OFF     0   /* هیچ لاگی */
#define RLY_LOG_ERROR   1   /* فقط خطاها */
#define RLY_LOG_INFO    2   /* شروع/توقف + آمار */
#define RLY_LOG_VERBOSE 3   /* فقط بسته‌های مرتبط با رله (HIT) */
#define RLY_LOG_TRACE   4   /* همه بسته‌ها (floody) */

static volatile LONG g_rly_log_level = RLY_LOG_INFO;

#define RLY_LOG(level, ...) \
    do { if (g_rly_log_level >= (level)) dbg_log(__VA_ARGS__); } while(0)


/* ============================================================ */
/*  DEBUG LOG                                                   */
/* ============================================================ */

static FILE *g_dbg = NULL;
static CRITICAL_SECTION g_dbg_lock;
static BOOL g_dbg_lock_init = FALSE;
static volatile LONG g_dbg_lock_state = 0;   /* 0=none 1=initing 2=ready */

static VOID dbg_lock_ensure(VOID)
{
    if (g_dbg_lock_state == 2) return;
    if (InterlockedCompareExchange(&g_dbg_lock_state, 1, 0) == 0) {
        InitializeCriticalSection(&g_dbg_lock);
        g_dbg_lock_init = TRUE;
        InterlockedExchange(&g_dbg_lock_state, 2);
    } else {
        while (g_dbg_lock_state != 2) Sleep(0);
    }
}

static VOID dbg_open(VOID)
{
    if (g_dbg) return;
    char path[MAX_PATH];

    HMODULE hSelf = NULL;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)&dbg_open,
        &hSelf);

    if (!hSelf || !GetModuleFileNameA(hSelf, path, MAX_PATH)) {
        GetModuleFileNameA(NULL, path, MAX_PATH);
    }

    char *p = strrchr(path, '\\');
    if (p) *(p + 1) = 0;
    strcat_s(path, MAX_PATH, "relay_debug.log");
    fopen_s(&g_dbg, path, "a");
}

static VOID dbg_log(const char *fmt, ...)
{
    dbg_lock_ensure();
    EnterCriticalSection(&g_dbg_lock);

    if (!g_dbg) dbg_open();
    if (!g_dbg) { LeaveCriticalSection(&g_dbg_lock); return; }

    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_dbg, fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_dbg, "   [%02d:%02d:%02d.%03d]\n",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    fflush(g_dbg);

    LeaveCriticalSection(&g_dbg_lock);
}

/* ============================================================ */
/*  CRASH LOGGER — يعني اگه relay crash کرد دلیلش تو لاگ می‌مونه */
/* ============================================================ */

static VOID rly_log_addr(const char *tag, PVOID addr)
{
    HMODULE mod = NULL;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &mod) && mod) {
        GetModuleFileNameA(mod, name, MAX_PATH);
    }
    dbg_log("[CRASH] %s %p  module=%s  +0x%llX", tag, addr, name,
            (unsigned long long)((ULONG_PTR)addr - (ULONG_PTR)mod));
}

static LONG WINAPI rly_crash_filter(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    dbg_log("[CRASH] ===== UNHANDLED EXCEPTION code=0x%08lX tid=%lu =====",
            er->ExceptionCode, GetCurrentThreadId());
    rly_log_addr("at", er->ExceptionAddress);
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        er->NumberParameters >= 2) {
        dbg_log("[CRASH] access violation: %s address %p",
                er->ExceptionInformation[0] == 0 ? "READ" :
                er->ExceptionInformation[0] == 1 ? "WRITE" : "EXEC",
                (PVOID)er->ExceptionInformation[1]);
    }
    {
        PVOID frames[24];
        USHORT n = RtlCaptureStackBackTrace(0, 24, frames, NULL);
        for (USHORT i = 0; i < n; i++) rly_log_addr("frame", frames[i]);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}


static VOID dbg_close(VOID)
{
    if (g_dbg) {
        fclose(g_dbg);
        g_dbg = NULL;
    }
    if (g_dbg_lock_init) {
        DeleteCriticalSection(&g_dbg_lock);
        g_dbg_lock_init = FALSE;
    }
}


/* ============================================================ */
/*  ثابت‌ها                                                     */
/* ============================================================ */

#define RLY_HASH_BITS       14
#define RLY_HASH_SIZE       (1u << RLY_HASH_BITS)
#define RLY_HASH_MASK       (RLY_HASH_SIZE - 1)
#define RLY_MAX_PKT         (40 + 0xFFFF)
#define RLY_QUEUE_LEN       16384
#define RLY_QUEUE_TIME_MS   8
#define RLY_QUEUE_SIZE_B    33554432

/* ★ Quick pre-check: set of remote IPs that OUT has talked to */
#define RLY_IPSET_BITS    14
#define RLY_IPSET_SIZE    (1u << RLY_IPSET_BITS)
#define RLY_IPSET_MASK    (RLY_IPSET_SIZE - 1)

/* ============================================================ */
/*  ساختارها                                                    */
/* ============================================================ */

#pragma pack(push, 1)
typedef struct {
    UINT32  SrcIP;
    UINT32  DstIP;
    UINT16  SrcPort;
    UINT16  DstPort;
    UINT8   Proto;
    UINT8   Pad[3];
} RLY_KEY;
#pragma pack(pop)

typedef struct {
    RLY_KEY         Key;
    UINT64          LastSeen;
    volatile LONG   Active;
} RLY_ENTRY;


typedef struct {
    UINT64              Token;      /* unique opaque cookie preserved by NP Core/CAKE */
    UINT64              Hash;       /* legacy FNV hash — kept for diagnostics */
    UINT32              FlowHash;   /* Issue 11: 5-tuple flow hash cookie */
    UINT                Len;
    HANDLE              Handle;
    WINDIVERT_ADDRESS   Addr;
    LONG                State; /* 0=free, 1=reserved while NP runs, 2=CAKE owns packet */
} RLY_NP_TRACK;

#define RLY_NP_TRACK_CAP 4096

typedef struct {
    HANDLE                 ThreadOut;
    HANDLE                 ThreadIn;
    HANDLE                 ThreadWatchdog;
    HANDLE                 ThreadNpDequeue;
    DWORD                  ThreadNpDequeueId;
    HANDLE                 NpDequeueEvent; /* auto-reset wake for enqueue + shutdown */
    volatile LONG          NpDequeueStop;
    CRITICAL_SECTION       NpQueueLock;
    BOOL                   NpQueueLockReady;
    RLY_NP_TRACK           NpTracks[RLY_NP_TRACK_CAP];
    volatile LONG64        NpTrackNextToken;
    DWORD                  ThreadOutId;
    DWORD                  ThreadInId;
    DWORD                  ThreadWatchdogId;

    /* ─────────────────────────────────────────────────────────────
     * Issue 10 — NP tick & ACK injection thread.
     *
     * WinDivertNpTick() runs the periodic NP housekeeping (flow GC,
     * flood-guard unblock, ACK expiry, MTU cache GC, coalesce flush).
     * WinDivertNpPopPendingAcks() retrieves outbound ACK packets
     * generated by NP features (ack-compress, FEC, etc.) that need
     * to be injected through WinDivertSend on the OUT handle.
     *
     * Previously nobody in the DLL called either function — they
     * were exported via windivert.def but unused. The Rust host was
     * expected to call them, but the audit showed it does not. The
     * NP worker now owns housekeeping and pending-ACK reinjection;
     * GameBubble deadline maintenance has a separate worker.
     * ───────────────────────────────────────────────────────────── */
    HANDLE                 ThreadNpTickAck;
    DWORD                  ThreadNpTickAckId;
    volatile LONG          NpTickAckStop;
    HANDLE                 ThreadDnsResolve;
    HANDLE                 DnsResolveEvent;
    CRITICAL_SECTION       DnsResolveLock;
    BOOL                   DnsResolveLockReady;
    volatile LONG          DnsResolveStop;
    RLY_DNS_ASYNC_QUEUE    DnsResolveQueue;
    volatile LONG64        DnsResolveSucceeded;
    volatile LONG64        DnsResolveFailed;
    volatile LONG64        DnsResolveCacheSkipped;
    volatile LONG64        DnsResolveLockCoalesced;
    volatile LONG64        DnsResolveUnavailable;
    volatile LONG64        DnsResolveWakeFailures;
    HANDLE                 ThreadGameBubbleTick;
    DWORD                  ThreadGameBubbleTickId;
    volatile LONG          GameBubbleTickStop;
    volatile LONG64        GameBubbleTickCount;
    volatile LONG64        GameBubbleTickIntervalCount;
    volatile LONG64        GameBubbleTickIntervalSumUs;
    volatile LONG64        GameBubbleTickIntervalMaxUs;
    volatile LONG64        GameBubbleTickLateCount;
    volatile LONG64        GameBubbleTickDurationSumUs;
    volatile LONG64        GameBubbleTickDurationMaxUs;
    volatile LONG64        GameBubbleTickDurationCount;

    volatile LONG64        OutRecvCount;
    volatile LONG64        InRecvCount;
    volatile LONG64        OutRecvFailCount;
    volatile LONG64        InRecvFailCount;
    volatile LONG64        OutSendFailCount;
    volatile LONG64        InSendFailCount;
    volatile LONG64        OutCakeDropCount;
    volatile LONG64        InCakeDropCount;
    volatile LONG64        OutTablePutCount;
    volatile LONG64        InTableHitCount;
    volatile LONG64        InSynDropCount;
    volatile LONG64        OutLastRecvMs;
    volatile LONG64        InLastRecvMs;
    volatile LONG64        OutLastSendMs;
    volatile LONG64        InLastSendMs;
    HANDLE                 HandleOut;
    HANDLE                 HandleIn;
    WINDIVERT_RELAY_CONFIG Cfg;
    volatile LONG          Running;
    volatile LONG          Stop;

    RLY_ENTRY              *Table;
    SIZE_T                 TableBytes;
    BOOL                   TableLocked;
    BOOL                   PrefaultMemory;
    BOOL                   LockMemory;
    BOOL                   ReaderThreadBoost;
    BOOL                   PreferPerformanceCores;
    UINT64                 ReaderAffinityMask;
    volatile LONG64        TableCount;
    CRITICAL_SECTION       TableLock;

    volatile LONG64        OutRewritten;
    volatile LONG64        InRewritten;
    volatile LONG64        OutDropped;
    volatile LONG64        InDropped;
    volatile LONG64        BytesOut;
    volatile LONG64        BytesIn;
    volatile LONG64        OutMinUs;
    volatile LONG64        OutMaxUs;
    volatile LONG64        InMinUs;
    volatile LONG64        InMaxUs;
    volatile LONG64        DecoratedOut;
    volatile LONG64        DecoratedIn;

    /* ─────────────────────────────────────────────────────────────
     * Issue 0 — XDP/eBPF disabled on Windows.
     *
     * The three fields below are commented out so this translation
     * unit no longer needs windivert_xdp.h or windivert_ebpf.h.
     * They are kept here (commented) for documentation only —
     * if XDP/eBPF is ever re-enabled for the relay path in the
     * future, simply uncomment these three lines and re-add the
     * two #include lines at the top of the file.
     * ─────────────────────────────────────────────────────────────
     * WDX_RELAY_XDP          XdpOut;
     * WDX_RELAY_XDP          XdpIn;
     * INT64                  EbpfProgramId;
     * ──────────────────────────────────────────────────────────── */
} RLY_STATE;

static RLY_STATE g_rly;

/* DNS-Mux resolution runs off the packet hook. Only a bounded domain string
 * crosses the queue; the original query continues via normal upstream/NAT. */
static DWORD WINAPI rly_thread_dns_resolver(LPVOID context)
{
    (void)context;
    for (;;) {
        DWORD wait_result = WaitForSingleObject(g_rly.DnsResolveEvent, INFINITE);
        if (wait_result != WAIT_OBJECT_0) {
            InterlockedIncrement64(&g_rly.DnsResolveFailed);
            return 0;
        }
        for (;;) {
            RLY_DNS_ASYNC_QUERY query;
            BOOL have_query, stop_requested;
            EnterCriticalSection(&g_rly.DnsResolveLock);
            have_query = RlyDnsAsyncQueuePop(&g_rly.DnsResolveQueue, &query);
            stop_requested = (g_rly.DnsResolveStop != 0);
            LeaveCriticalSection(&g_rly.DnsResolveLock);
            if (!have_query) {
                if (stop_requested) return 0;
                break;
            }

            if (RlyDnsAsyncQueryExpired(&query, GetTickCount64())) {
                EnterCriticalSection(&g_rly.DnsResolveLock);
                RlyDnsAsyncQueueNoteExpired(&g_rly.DnsResolveQueue);
                RlyDnsAsyncQueueComplete(&g_rly.DnsResolveQueue, query.Domain);
                LeaveCriticalSection(&g_rly.DnsResolveLock);
                continue;
            }

            if (!DnsMuxCoreIsReady()) {
                InterlockedIncrement64(&g_rly.DnsResolveFailed);
            } else {
                UINT32 cached_ips[DNSMUX_MAX_IPS];
                UINT32 cached_count = 0, cached_ttl = 0;
                UINT32 ips[DNSMUX_MAX_IPS];
                UINT32 ip_count = 0, ttl = 300;
                if (!DnsMuxCacheTryLock(query.Domain)) {
                    DnsMuxCacheNoteCoalesced();
                    InterlockedIncrement64(&g_rly.DnsResolveLockCoalesced);
                } else {
                    /* Recheck under the per-domain lock: an upstream DNS
                     * response may have populated this cache after enqueue. */
                    if (g_rly.Cfg.DnsCacheEnabled &&
                        DnsMuxCacheLookup(query.Domain, cached_ips,
                                          &cached_count, &cached_ttl)) {
                        InterlockedIncrement64(&g_rly.DnsResolveCacheSkipped);
                    } else {
                        BOOL resolved = DnsMuxResolveDomain(
                            query.Domain, 0, ips, &ip_count, &ttl);
                        if (resolved && ip_count > 0) {
                            if (g_rly.Cfg.DnsCacheEnabled)
                                DnsMuxCacheInsert(query.Domain, ips, ip_count,
                                                  ttl, DnsMuxIsGameDomain(query.Domain));
                            InterlockedIncrement64(&g_rly.DnsResolveSucceeded);
                        } else {
                            InterlockedIncrement64(&g_rly.DnsResolveFailed);
                        }
                    }
                    /* Keep the domain lock through cache recheck/Resolve/Insert. */
                    DnsMuxCacheUnlock(query.Domain);
                }
            }

            EnterCriticalSection(&g_rly.DnsResolveLock);
            RlyDnsAsyncQueueComplete(&g_rly.DnsResolveQueue, query.Domain);
            LeaveCriticalSection(&g_rly.DnsResolveLock);
        }
    }
}

static BOOL rly_dns_async_start(VOID)
{
    DNSMUX_CONFIG *mux_cfg;
    if (!DnsMuxCoreIsReady()) return TRUE;
    mux_cfg = DnsMuxCoreGetConfig();
    if (!mux_cfg || !mux_cfg->Enabled || mux_cfg->Mode == 0) return TRUE;

    ZeroMemory(&g_rly.DnsResolveQueue, sizeof(g_rly.DnsResolveQueue));
    InitializeCriticalSection(&g_rly.DnsResolveLock);
    g_rly.DnsResolveLockReady = TRUE;
    InterlockedExchange(&g_rly.DnsResolveStop, 0);
    g_rly.DnsResolveEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!g_rly.DnsResolveEvent) goto fail;
    g_rly.ThreadDnsResolve = CreateThread(
        NULL, 0, rly_thread_dns_resolver, NULL, 0, NULL);
    if (!g_rly.ThreadDnsResolve) goto fail;

    RLY_LOG(RLY_LOG_INFO, "[DNS-ASYNC] worker started queue=%u max_age=%ums",
            RLY_DNS_ASYNC_QUEUE_CAPACITY, RLY_DNS_ASYNC_QUEUE_MAX_AGE_MS);
    return TRUE;

fail:
    if (g_rly.DnsResolveEvent) {
        CloseHandle(g_rly.DnsResolveEvent);
        g_rly.DnsResolveEvent = NULL;
    }
    if (g_rly.DnsResolveLockReady) {
        DeleteCriticalSection(&g_rly.DnsResolveLock);
        g_rly.DnsResolveLockReady = FALSE;
    }
    RLY_LOG(RLY_LOG_ERROR,
            "[DNS-ASYNC] worker start failed; original DNS queries remain upstream err=%lu",
            (unsigned long)GetLastError());
    return FALSE;
}

static BOOL rly_dns_async_enqueue(const char *domain)
{
    int result;
    if (!g_rly.DnsResolveLockReady || !g_rly.DnsResolveEvent ||
        !g_rly.ThreadDnsResolve) {
        InterlockedIncrement64(&g_rly.DnsResolveUnavailable);
        return FALSE;
    }

    EnterCriticalSection(&g_rly.DnsResolveLock);
    if (g_rly.DnsResolveStop) {
        ++g_rly.DnsResolveQueue.Rejected;
        result = RLY_DNS_ASYNC_REJECTED;
    } else {
        result = RlyDnsAsyncQueueSubmit(
            &g_rly.DnsResolveQueue, domain, GetTickCount64());
        if (result == RLY_DNS_ASYNC_ENQUEUED &&
            !SetEvent(g_rly.DnsResolveEvent)) {
            RlyDnsAsyncQueueRejectLast(&g_rly.DnsResolveQueue);
            InterlockedIncrement64(&g_rly.DnsResolveWakeFailures);
            result = RLY_DNS_ASYNC_REJECTED;
        }
    }
    LeaveCriticalSection(&g_rly.DnsResolveLock);

    if (result == RLY_DNS_ASYNC_COALESCED) {
        DnsMuxCacheNoteCoalesced();
        return TRUE;
    }
    return result == RLY_DNS_ASYNC_ENQUEUED;
}

static VOID rly_dns_async_stop(VOID)
{
    if (!g_rly.DnsResolveLockReady) return;
    EnterCriticalSection(&g_rly.DnsResolveLock);
    InterlockedExchange(&g_rly.DnsResolveStop, 1);
    RlyDnsAsyncQueueDiscardPending(&g_rly.DnsResolveQueue);
    if (g_rly.DnsResolveEvent) SetEvent(g_rly.DnsResolveEvent);
    LeaveCriticalSection(&g_rly.DnsResolveLock);

    /* Join the active, timeout-bounded resolver before destroying its cache. */
    if (g_rly.ThreadDnsResolve) {
        WaitForSingleObject(g_rly.ThreadDnsResolve, INFINITE);
        CloseHandle(g_rly.ThreadDnsResolve);
        g_rly.ThreadDnsResolve = NULL;
    }

    RLY_LOG(RLY_LOG_INFO,
        "[DNS-ASYNC] accepted=%llu coalesced=%llu rejected=%llu expired=%llu shutdown_dropped=%llu resolved=%llu failed=%llu cache_skip=%llu lock_coalesced=%llu unavailable=%llu wake_fail=%llu",
        (unsigned long long)g_rly.DnsResolveQueue.Accepted,
        (unsigned long long)g_rly.DnsResolveQueue.Coalesced,
        (unsigned long long)g_rly.DnsResolveQueue.Rejected,
        (unsigned long long)g_rly.DnsResolveQueue.Expired,
        (unsigned long long)g_rly.DnsResolveQueue.ShutdownDropped,
        (unsigned long long)g_rly.DnsResolveSucceeded,
        (unsigned long long)g_rly.DnsResolveFailed,
        (unsigned long long)g_rly.DnsResolveCacheSkipped,
        (unsigned long long)g_rly.DnsResolveLockCoalesced,
        (unsigned long long)g_rly.DnsResolveUnavailable,
        (unsigned long long)g_rly.DnsResolveWakeFailures);

    if (g_rly.DnsResolveEvent) {
        CloseHandle(g_rly.DnsResolveEvent);
        g_rly.DnsResolveEvent = NULL;
    }
    DeleteCriticalSection(&g_rly.DnsResolveLock);
    g_rly.DnsResolveLockReady = FALSE;
}


/* WinDivert queue parameter diagnostics. Bit order: OUT length/time/size,
 * then IN length/time/size. A failed non-critical parameter does not abort
 * relay startup; the actual driver values are read back independently. */
static volatile LONG g_queue_param_set_ok_mask;
static volatile LONG g_queue_param_readback_ok_mask;
static volatile LONG64 g_queue_param_actual[6];

static VOID rly_set_queue_param(HANDLE handle, const char *direction,
                                WINDIVERT_PARAM param, UINT64 requested,
                                UINT32 slot, LONG bit)
{
    BOOL set_ok;
    DWORD set_error = ERROR_SUCCESS;
    BOOL read_ok;
    DWORD read_error = ERROR_SUCCESS;
    UINT64 actual = 0;

    set_ok = WinDivertSetParam(handle, param, requested);
    if (set_ok) {
        InterlockedOr(&g_queue_param_set_ok_mask, bit);
    } else {
        set_error = GetLastError();
        InterlockedAnd(&g_queue_param_set_ok_mask, ~bit);
    }

    read_ok = WinDivertGetParam(handle, param, &actual);
    if (read_ok) {
        InterlockedExchange64(&g_queue_param_actual[slot], (LONG64)actual);
        InterlockedOr(&g_queue_param_readback_ok_mask, bit);
    } else {
        read_error = GetLastError();
        InterlockedAnd(&g_queue_param_readback_ok_mask, ~bit);
    }

    if (set_ok) {
        dbg_log("    SetParam %s param=%u requested=%llu OK",
                direction, (unsigned)param, (unsigned long long)requested);
    } else {
        dbg_log("    SetParam %s param=%u requested=%llu FAILED err=%lu",
                direction, (unsigned)param, (unsigned long long)requested,
                (unsigned long)set_error);
    }

    if (read_ok) {
        dbg_log("    GetParam %s param=%u actual=%llu",
                direction, (unsigned)param, (unsigned long long)actual);
    } else {
        dbg_log("    GetParam %s param=%u FAILED err=%lu",
                direction, (unsigned)param, (unsigned long)read_error);
    }
}

BOOL WinDivertRelayGetQueueParamStats(UINT32 *set_ok_mask,
                                       UINT32 *readback_ok_mask,
                                       UINT64 *actual_values,
                                       UINT32 value_count)
{
    UINT32 i;
    if (set_ok_mask) {
        *set_ok_mask = (UINT32)InterlockedCompareExchange(
            &g_queue_param_set_ok_mask, 0, 0);
    }
    if (readback_ok_mask) {
        *readback_ok_mask = (UINT32)InterlockedCompareExchange(
            &g_queue_param_readback_ok_mask, 0, 0);
    }
    if (actual_values) {
        for (i = 0; i < value_count && i < 6; i++) {
            actual_values[i] = (UINT64)InterlockedCompareExchange64(
                &g_queue_param_actual[i], 0, 0);
        }
    }
    return TRUE;
}
static UINT64 rly_np_packet_hash(const UINT8 *p, UINT len)
{
    UINT64 h = 14695981039346656037ULL;
    UINT i;
    if (!p) return 0;
    for (i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static UINT32 rly_flow_hash_5tuple(const UINT8 *pkt, UINT len)
{
    UINT    ihl;
    UINT32  src, dst;
    UINT16  sp, dp;
    UINT8   proto;
    WDNP_FLOW_KEY key;

    if (!pkt || len < 20) return 0;
    if ((pkt[0] >> 4) != 4) return 0;
    ihl = (pkt[0] & 0x0F) * 4;
    if (ihl < 20 || len < ihl) return 0;

    src   = ((UINT32)pkt[12] << 24) | ((UINT32)pkt[13] << 16)
          | ((UINT32)pkt[14] << 8)  | (UINT32)pkt[15];
    dst   = ((UINT32)pkt[16] << 24) | ((UINT32)pkt[17] << 16)
          | ((UINT32)pkt[18] << 8)  | (UINT32)pkt[19];
    proto = pkt[9];
    sp = 0; dp = 0;

    if (proto == 6 && len >= ihl + 20) {
        sp = (UINT16)(((UINT16)pkt[ihl]     << 8) | pkt[ihl + 1]);
        dp = (UINT16)(((UINT16)pkt[ihl + 2] << 8) | pkt[ihl + 3]);
    } else if (proto == 17 && len >= ihl + 8) {
        sp = (UINT16)(((UINT16)pkt[ihl]     << 8) | pkt[ihl + 1]);
        dp = (UINT16)(((UINT16)pkt[ihl + 2] << 8) | pkt[ihl + 3]);
    } else if (proto == 1 && len >= ihl + 8) {
        sp = (UINT16)(((UINT16)pkt[ihl + 4] << 8) | pkt[ihl + 5]);
    }

    /* ★ FIX: Build the same WDNP_FLOW_KEY that CAKE builds, then
     *   hash with WdnpKeyHash — the SAME function NP uses.
     *
     *   The old byte-by-byte FNV-1a was incompatible with
     *   WdnpKeyHash's word-XOR scheme, so no dequeued packet ever
     *   matched a track entry → every packet dropped → no internet.
     */
    WdnpZero(&key, sizeof(key));
    key.SrcIP[0] = src;
    key.DstIP[0] = dst;
    key.SrcPort  = sp;
    key.DstPort  = dp;
    key.Protocol = proto;
    key.Family   = 4;

    return WdnpKeyHash(&key);
}

static UINT64 rly_np_track_begin(HANDLE handle, const WINDIVERT_ADDRESS *addr)
{
    UINT i;
    UINT64 token = 0;
    if (!g_rly.NpQueueLockReady || !addr || handle == INVALID_HANDLE_VALUE)
        return 0;
    EnterCriticalSection(&g_rly.NpQueueLock);
    for (i = 0; i < RLY_NP_TRACK_CAP; i++) {
        if (g_rly.NpTracks[i].State == 0) {
            g_rly.NpTracks[i].State = 1;
            token = (UINT64)InterlockedIncrement64(&g_rly.NpTrackNextToken);
            if (token == 0) token = (UINT64)InterlockedIncrement64(&g_rly.NpTrackNextToken);
            g_rly.NpTracks[i].Token = token;
            g_rly.NpTracks[i].Handle = handle;
            g_rly.NpTracks[i].Addr = *addr;
            g_rly.NpTracks[i].Hash = 0;
            g_rly.NpTracks[i].FlowHash = 0;     /* Issue 11: filled in track_finish */
            g_rly.NpTracks[i].Len = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_rly.NpQueueLock);
    return token;
}

static VOID rly_np_track_finish(UINT64 token, const UINT8 *pkt, UINT len,
                                BOOL queued)
{
    UINT i;
    if (!token || !g_rly.NpQueueLockReady) return;

    EnterCriticalSection(&g_rly.NpQueueLock);
    for (i = 0; i < RLY_NP_TRACK_CAP; i++) {
        RLY_NP_TRACK *t = &g_rly.NpTracks[i];
        if (t->State != 1 || t->Token != token) continue;
        if (queued && pkt && len > 0) {
            /* Hashes remain diagnostic only; routing is by unique packet token. */
            t->Hash = rly_np_packet_hash(pkt, len);
            t->FlowHash = rly_flow_hash_5tuple(pkt, len);
            t->Len = len;
            t->State = 2;
        } else {
            ZeroMemory(t, sizeof(*t));
        }
        break;
    }
    LeaveCriticalSection(&g_rly.NpQueueLock);
}

/* Match queued packets by their exact opaque context cookie. */
static VOID rly_np_track_release(UINT64 context_id)
{
    UINT i;
    if (!g_rly.NpQueueLockReady || context_id == 0) return;
    EnterCriticalSection(&g_rly.NpQueueLock);
    for (i = 0; i < RLY_NP_TRACK_CAP; i++) {
        RLY_NP_TRACK *t = &g_rly.NpTracks[i];
        if (t->State == 2 && t->Token == context_id) {
            if (t->Addr.Outbound)
                InterlockedIncrement64(&g_rly.OutDropped);
            else
                InterlockedIncrement64(&g_rly.InDropped);
            ZeroMemory(t, sizeof(*t));
            break;
        }
    }
    LeaveCriticalSection(&g_rly.NpQueueLock);
}

static BOOL rly_np_track_take(UINT64 context_id, HANDLE *handle,
                              WINDIVERT_ADDRESS *addr)
{
    UINT i;
    BOOL found = FALSE;
    if (!g_rly.NpQueueLockReady || !handle || !addr || context_id == 0)
        return FALSE;
    EnterCriticalSection(&g_rly.NpQueueLock);
    for (i = 0; i < RLY_NP_TRACK_CAP; i++) {
        RLY_NP_TRACK *t = &g_rly.NpTracks[i];
        if ((t->State != 1 && t->State != 2) || t->Token != context_id)
            continue;
        *handle = t->Handle;
        *addr = t->Addr;
        ZeroMemory(t, sizeof(*t));
        found = TRUE;
        break;
    }
    LeaveCriticalSection(&g_rly.NpQueueLock);
    return found;
}

static DWORD WINAPI rly_thread_np_dequeue(LPVOID param)
{
    WDNP_DEQUEUED_PKT packets[64];
    UINT64 idle_after_stop = 0;
    HANDLE pace_timer;
    LARGE_INTEGER qpc_freq;
    (void)param;

    QueryPerformanceFrequency(&qpc_freq);
    if (qpc_freq.QuadPart <= 0) qpc_freq.QuadPart = 1;
    pace_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    RLY_LOG(RLY_LOG_INFO, "[NP-QUEUE] dequeue/reinject worker started");
    for (;;) {
        UINT32 n;
        UINT32 i;
        /* CAKE returns absolute monotonic deadlines; dequeue batches must
         * never convert them into cumulative per-packet sleeps. */
        n = WinDivertNpDequeue(packets, 64);
        if (n == 0) {
            if (g_rly.NpDequeueStop) {
                /* Relay has stopped admitting new CAKE ownership. Keep the
                 * historical 50ms grace for in-flight packet calls, but do
                 * not poll/sleep on the normal idle path. */
                if (++idle_after_stop >= 50) break;
                if (g_rly.NpDequeueEvent)
                    (void)WaitForSingleObject(g_rly.NpDequeueEvent, 1);
                else
                    Sleep(1); /* only the event-creation failure fallback */
            } else if (g_rly.NpDequeueEvent) {
                (void)WaitForSingleObject(g_rly.NpDequeueEvent, INFINITE);
            } else {
                Sleep(1); /* only the event-creation failure fallback */
            }
            continue;
        }
        idle_after_stop = 0;

        for (i = 0; i < n; i++) {
            WDNP_DEQUEUED_PKT *q = &packets[i];
            HANDLE handle = INVALID_HANDLE_VALUE;
            WINDIVERT_ADDRESS addr;
            BOOL matched = FALSE;
            UINT wlen = 0;

            if (q->Dropped) {
                rly_np_track_release(q->ContextId);
                continue;
            }
            if (!q->PktData || q->PktLen == 0) {
                if (q->PktData) HeapFree(GetProcessHeap(), 0, q->PktData);
                continue;
            }

            /* ★★ Handle fragments from NP Core (ContextId == 0) ★★ */
            if (q->ContextId == 0) {
                WINDIVERT_ADDRESS frag_addr;
                ZeroMemory(&frag_addr, sizeof(frag_addr));
                frag_addr.Outbound = 1;
                frag_addr.Inbound = 0;
                frag_addr.Network.IfIdx = g_rly.Cfg.OutIfIndex;
                frag_addr.Network.SubIfIdx = 0;
                UINT fwlen = 0;

                if (!WinDivertSend(g_rly.HandleOut, q->PktData, q->PktLen, &fwlen, &frag_addr)) {
                    InterlockedIncrement64(&g_rly.OutSendFailCount);
                } else {
                    InterlockedExchangeAdd64(&g_rly.BytesOut, q->PktLen);
                }
                HeapFree(GetProcessHeap(), 0, q->PktData);
                q->PktData = NULL;
                continue; /* برو سراغ پکت بعدی */
            }


            /* Exact packet cookie: metadata can be consumed while the entry is
             * reserved (State 1), before the processing hook returns. */
            ZeroMemory(&addr, sizeof(addr));
            matched = rly_np_track_take(q->ContextId, &handle, &addr);

            if (matched && handle != INVALID_HANDLE_VALUE) {
                /* Wait until CAKE's absolute deadline. This keeps pacing
                 * independent of batch order and avoids adding all delays. */
                if (pace_timer && q->PaceAtNs > 0) {
                    LARGE_INTEGER now_qpc, due;
                    UINT64 ticks, freq, now_ns, remaining_ns, remaining_100ns;
                    QueryPerformanceCounter(&now_qpc);
                    ticks = (UINT64)now_qpc.QuadPart;
                    freq = (UINT64)qpc_freq.QuadPart;
                    now_ns = (ticks / freq) * 1000000000ULL +
                             (((ticks % freq) * 1000000000ULL) / freq);
                    if (q->PaceAtNs > now_ns) {
                        remaining_ns = q->PaceAtNs - now_ns;
                        remaining_100ns = remaining_ns / 100ULL;
                        if (remaining_100ns < 1) remaining_100ns = 1;
                        due.QuadPart = -(LONGLONG)remaining_100ns;
                        if (SetWaitableTimer(pace_timer, &due, 0, NULL, NULL, FALSE))
                            WaitForSingleObject(pace_timer, INFINITE);
                    }
                }
                if (!WinDivertSend(handle, q->PktData, q->PktLen, &wlen, &addr)) {
                    if (addr.Outbound)
                        InterlockedIncrement64(&g_rly.OutSendFailCount);
                    else
                        InterlockedIncrement64(&g_rly.InSendFailCount);
                    RLY_LOG(RLY_LOG_ERROR,
                            "[NP-QUEUE] %s reinject failed len=%u err=%lu",
                            addr.Outbound ? "OUT" : "IN",
                            q->PktLen, GetLastError());
                } else {
                    if (addr.Outbound)
                        InterlockedExchangeAdd64(&g_rly.BytesOut, q->PktLen);
                    else
                        InterlockedExchangeAdd64(&g_rly.BytesIn, q->PktLen);
                }
            } else {
                /* Issue 11 — instead of silently dropping, log so the
                 * operator can see when the track table is missing
                 * metadata. The previous code logged the FNV hash; we
                 * now log the flow hash which is much smaller. */
                InterlockedIncrement64(&g_rly.OutDropped);
                RLY_LOG(RLY_LOG_ERROR,
                        "[NP-QUEUE] dequeued packet has no Relay metadata "
                        "len=%u context=0x%llX flow_hash=0x%08X — dropped",
                        q->PktLen, (unsigned long long)q->ContextId, q->FlowHash);
            }

            HeapFree(GetProcessHeap(), 0, q->PktData);
            q->PktData = NULL;
        }
    }

    if (pace_timer) CloseHandle(pace_timer);
    RLY_LOG(RLY_LOG_INFO, "[NP-QUEUE] dequeue/reinject worker stopped");
    return 0;
}


static const char *rly_diag_source(UINT32 source)
{
    switch (source) {
    case 1: return "KERNEL";
    case 2: return "GLUE";
    case 3: return "NPCAP";
    default: return "UNKNOWN";
    }
}

static const char *rly_diag_decision(UINT32 decision)
{
    switch (decision) {
    case 0: return "PASS";
    case 1: return "DROP";
    case 2: return "MODIFY";
    case 3: return "INJECT";
    default: return "UNKNOWN";
    }
}

static void rly_log_recv_failure(const char *side, HANDLE handle,
                                 DWORD err, UINT64 fail_count)
{
    WINDIVERT_RECV_DIAGNOSTIC d;
    ZeroMemory(&d, sizeof(d));

    if (!WinDivertGetRecvDiagnostic(handle, &d)) {
        RLY_LOG(RLY_LOG_ERROR,
                "[%s] RECV_FAIL #%llu err=%lu diag=UNAVAILABLE",
                side, fail_count, err);
        return;
    }

    RLY_LOG(RLY_LOG_ERROR,
            "[%s] RECV_FAIL #%llu err=%lu(0x%08lX) "
            "last_seq=%llu last_len=%u source=%s decision=%s "
            "diag_err=%lu proto=%u src=%08X:%u dst=%08X:%u outbound=%u",
            side, fail_count, err, err,
            d.Sequence, d.PacketLen,
            rly_diag_source(d.LastSource),
            rly_diag_decision(d.LastDecision),
            d.LastError,
            d.Protocol,
            d.SrcIPv4, d.SrcPort,
            d.DstIPv4, d.DstPort,
            d.Outbound);

    if (d.LastDecision == 1 || d.LastDecision == 3) {
        RLY_LOG(RLY_LOG_ERROR,
                "[%s] !!! LAST PACKET WAS CONSUMED BY INTERNAL POLICY: %s",
                side, rly_diag_decision(d.LastDecision));
    }
}


/* ★ IP set globals */
static UINT32  rly_ipset[RLY_IPSET_SIZE];
static volatile LONG rly_ipset_count = 0;


/* ============================================================ */
/*  big-endian helpers                                          */
/* ============================================================ */

static __forceinline UINT16 rly_be16(const UINT8 *p) {
    return ((UINT16)p[0] << 8) | p[1];
}

static __forceinline UINT32 rly_be32(const UINT8 *p) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8)  | (UINT32)p[3];
}

static __forceinline void rly_wbe16(UINT8 *p, UINT16 v) {
    p[0] = (UINT8)(v >> 8);
    p[1] = (UINT8)v;
}

static __forceinline void rly_wbe32(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)(v >> 24);
    p[1] = (UINT8)(v >> 16);
    p[2] = (UINT8)(v >> 8);
    p[3] = (UINT8)v;
}

/* ============================================================ */
/*  Incremental checksum                                        */
/* ============================================================ */

static __forceinline UINT16 rly_csum_repl32(UINT16 old_cs,
                                              UINT32 old_v,
                                              UINT32 new_v)
{
    UINT32 s = (~old_cs) & 0xFFFF;
    s += (~(old_v & 0xFFFF)) & 0xFFFF;
    s += (~((old_v >> 16) & 0xFFFF)) & 0xFFFF;
    s += new_v & 0xFFFF;
    s += (new_v >> 16) & 0xFFFF;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (UINT16)(~s);
}

/* ============================================================ */
/*  IP → string                                                 */
/* ============================================================ */

static void rly_ip_to_str(UINT32 ip_be, char *out, size_t out_len)
{
    _snprintf_s(out, out_len, _TRUNCATE, "%u.%u.%u.%u",
                (unsigned)((ip_be >> 24) & 0xFF),
                (unsigned)((ip_be >> 16) & 0xFF),
                (unsigned)((ip_be >> 8)  & 0xFF),
                (unsigned)(ip_be & 0xFF));
}

/* ============================================================ */
/*  Connection tracking table                                   */
/* ============================================================ */

static BOOL rly_table_init(UINT32 entries)
{
    if (entries == 0) entries = RLY_HASH_SIZE;
    entries = (entries + RLY_HASH_MASK) & ~RLY_HASH_MASK;
    if (entries < RLY_HASH_SIZE) entries = RLY_HASH_SIZE;

    RLY_LOG(RLY_LOG_INFO, "        [table_init] entries=%u size=%u bytes",
            entries, entries * (UINT32)sizeof(RLY_ENTRY));

    g_rly.TableBytes = (SIZE_T)entries * sizeof(RLY_ENTRY);
    g_rly.Table = (RLY_ENTRY *)VirtualAlloc(
        NULL, g_rly.TableBytes,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_rly.Table) return FALSE;

    WinDivertPrepareMemoryRange(g_rly.Table, g_rly.TableBytes,
        g_rly.PrefaultMemory, g_rly.LockMemory,
        &g_rly.TableLocked, "Relay connection table");

    InitializeCriticalSection(&g_rly.TableLock);
    return TRUE;
}

static VOID rly_table_destroy(VOID)
{
    if (g_rly.Table) {
        WinDivertReleaseMemoryRange(g_rly.Table, g_rly.TableBytes,
            g_rly.TableLocked, "Relay connection table");
        g_rly.TableLocked = FALSE;
        g_rly.TableBytes = 0;
        VirtualFree(g_rly.Table, 0, MEM_RELEASE);
        g_rly.Table = NULL;
    }
    DeleteCriticalSection(&g_rly.TableLock);
}

static __forceinline UINT32 rly_hash(const RLY_KEY *k)
{
    UINT32 h = k->SrcPort | ((UINT32)k->DstPort << 16);
    h ^= k->SrcIP;
    h *= 0x9E3779B1u;
    h ^= k->DstIP;
    h *= 0x85EBCA77u;
    h ^= k->Proto;
    h *= 0xC2B2AE3Du;
    return (h ^ (h >> 16)) & RLY_HASH_MASK;
}

static __forceinline BOOL rly_key_eq(const RLY_KEY *a, const RLY_KEY *b)
{
    return a->SrcPort == b->SrcPort &&
           a->DstPort == b->DstPort &&
           a->Proto   == b->Proto   &&
           a->SrcIP   == b->SrcIP   &&
           a->DstIP   == b->DstIP;
}

static __forceinline UINT64 rly_now_ms(VOID) {
    return GetTickCount64();
}

static __forceinline VOID rly_table_put(const RLY_KEY *key, UINT64 now)
{
    UINT32 h = rly_hash(key);
    UINT32 timeout = g_rly.Cfg.TimeoutMs;
    UINT32 i;

    EnterCriticalSection(&g_rly.TableLock);

    for (i = 0; i < 16; i++) {
        RLY_ENTRY *e = &g_rly.Table[(h + i) & RLY_HASH_MASK];

        if (e->Active == 0) {
            e->Key = *key;
            e->LastSeen = now;
            _ReadWriteBarrier();
            InterlockedExchange(&e->Active, 1);
            InterlockedIncrement64(&g_rly.TableCount);
            LeaveCriticalSection(&g_rly.TableLock);
            return;
        }

        if (rly_key_eq(&e->Key, key)) {
            e->LastSeen = now;
            LeaveCriticalSection(&g_rly.TableLock);
            return;
        }

        if (timeout > 0 && (now - e->LastSeen) > timeout) {
            InterlockedExchange(&e->Active, 0);
            _ReadWriteBarrier();
            e->Key = *key;
            e->LastSeen = now;
            _ReadWriteBarrier();
            InterlockedExchange(&e->Active, 1);
            LeaveCriticalSection(&g_rly.TableLock);            return;
        }
    }

    {
        RLY_ENTRY *oldest = &g_rly.Table[h & RLY_HASH_MASK];
        UINT64 oldest_time = oldest->LastSeen;
        UINT32 j;

        for (j = 1; j < 16; j++) {
            RLY_ENTRY *e = &g_rly.Table[(h + j) & RLY_HASH_MASK];
            if (e->LastSeen < oldest_time) {
                oldest = e;
                oldest_time = e->LastSeen;
            }
        }

        InterlockedExchange(&oldest->Active, 0);
        _ReadWriteBarrier();
        oldest->Key = *key;
        oldest->LastSeen = now;
        _ReadWriteBarrier();
        InterlockedExchange(&oldest->Active, 1);
    }

    LeaveCriticalSection(&g_rly.TableLock);
}

static __forceinline BOOL rly_table_get(const RLY_KEY *key, RLY_ENTRY *out)
{
    UINT32 h = rly_hash(key);
    UINT64 now = rly_now_ms();
    UINT32 timeout = g_rly.Cfg.TimeoutMs;
    UINT32 i;
    BOOL found = FALSE;

    EnterCriticalSection(&g_rly.TableLock);

    for (i = 0; i < 16; i++) {
        RLY_ENTRY *e = &g_rly.Table[(h + i) & RLY_HASH_MASK];

        if (e->Active == 0) {
            LeaveCriticalSection(&g_rly.TableLock);
            return FALSE;
        }

        if (rly_key_eq(&e->Key, key)) {
            if (timeout > 0 && (now - e->LastSeen) > timeout) {
                LeaveCriticalSection(&g_rly.TableLock);
                return FALSE;
            }
            /* A valid reverse-NAT hit is activity on this mapping.
             * Refresh while holding TableLock so concurrent lookups and
             * expiry checks observe one consistent timestamp. */
            e->LastSeen = now;
            *out = *e;
            found = TRUE;
            break;
        }
    }

    LeaveCriticalSection(&g_rly.TableLock);
    return found;
}

/* ============================================================ */
/*  Parser                                                      */
/* ============================================================ */

typedef struct {
    UINT    Ihl;
    UINT32  SrcIP;
    UINT32  DstIP;
    UINT8   Proto;
    UINT16  SrcPort;
    UINT16  DstPort;
    UINT    L4Off;
} RLY_PARSED;

static __forceinline BOOL rly_parse(const UINT8 *pkt, UINT len, RLY_PARSED *p)
{
    UINT ihl;
    if (len < 20) return FALSE;
    if ((pkt[0] >> 4) != 4) return FALSE;

    ihl = (pkt[0] & 0x0F) * 4;
    if (ihl < 20 || len < ihl) return FALSE;

    p->Ihl     = ihl;
    p->SrcIP   = rly_be32(pkt + 12);
    p->DstIP   = rly_be32(pkt + 16);
    p->Proto   = pkt[9];
    p->L4Off   = ihl;
    p->SrcPort = 0;
    p->DstPort = 0;

    switch (p->Proto) {
    case 6:
        if (len < ihl + 20) return FALSE;
        p->SrcPort = rly_be16(pkt + ihl);
        p->DstPort = rly_be16(pkt + ihl + 2);
        break;
    case 17:
        if (len < ihl + 8) return FALSE;
        p->SrcPort = rly_be16(pkt + ihl);
        p->DstPort = rly_be16(pkt + ihl + 2);
        break;
    case 1:
        if (len < ihl + 8) return FALSE;
        p->SrcPort = rly_be16(pkt + ihl + 4);
        p->DstPort = 0;
        break;
    default:
        return FALSE;
    }
    return TRUE;
}

/* ============================================================ */
/*  Rewrite src/dst IP                                          */
/* ============================================================ */

static __forceinline void rly_rewrite_src(UINT8 *pkt, const RLY_PARSED *p,
                                            UINT32 new_src)
{
    UINT16 old_ipcs = rly_be16(pkt + 10);
    rly_wbe32(pkt + 12, new_src);
    rly_wbe16(pkt + 10, rly_csum_repl32(old_ipcs, p->SrcIP, new_src));

    if (p->Proto == 6) {
        UINT16 old = rly_be16(pkt + p->L4Off + 16);
        rly_wbe16(pkt + p->L4Off + 16,
                  rly_csum_repl32(old, p->SrcIP, new_src));
    } else if (p->Proto == 17) {
        UINT16 old = rly_be16(pkt + p->L4Off + 6);
        if (old != 0)
            rly_wbe16(pkt + p->L4Off + 6,
                      rly_csum_repl32(old, p->SrcIP, new_src));
    }
}

static __forceinline void rly_rewrite_dst(UINT8 *pkt, const RLY_PARSED *p,
                                            UINT32 new_dst)
{
    UINT16 old_ipcs = rly_be16(pkt + 10);
    rly_wbe32(pkt + 16, new_dst);
    rly_wbe16(pkt + 10, rly_csum_repl32(old_ipcs, p->DstIP, new_dst));

    if (p->Proto == 6) {
        UINT16 old = rly_be16(pkt + p->L4Off + 16);
        rly_wbe16(pkt + p->L4Off + 16,
                  rly_csum_repl32(old, p->DstIP, new_dst));
    } else if (p->Proto == 17) {
        UINT16 old = rly_be16(pkt + p->L4Off + 6);
        if (old != 0)
            rly_wbe16(pkt + p->L4Off + 6,
                      rly_csum_repl32(old, p->DstIP, new_dst));
    }
}

/* ============================================================ */
/*  Timing                                                      */
/* ============================================================ */

static __forceinline UINT64 rly_now_us(VOID) {
    LARGE_INTEGER li, f;
    UINT64 ticks, freq, whole, rem;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&li);
    if (f.QuadPart <= 0 || li.QuadPart < 0) return 0;
    ticks = (UINT64)li.QuadPart;
    freq = (UINT64)f.QuadPart;
    /* Avoid ticks * 1,000,000 overflow after long system uptime. */
    whole = ticks / freq;
    rem = ticks % freq;
    return whole * 1000000ULL + (rem * 1000000ULL) / freq;
}

/* Atomic min/max updates: a plain InterlockedExchange can overwrite a
 * newer extremum when relay workers update the same statistic concurrently. */
static __forceinline VOID rly_atomic_min64(volatile LONG64 *target,
                                            UINT64 value)
{
    LONG64 current = InterlockedCompareExchange64(target, 0, 0);
    while (current == 0 || (UINT64)current > value) {
        LONG64 observed = InterlockedCompareExchange64(
            target, (LONG64)value, current);
        if (observed == current) break;
        current = observed;
    }
}

static __forceinline VOID rly_atomic_max64(volatile LONG64 *target,
                                            UINT64 value)
{
    LONG64 current = InterlockedCompareExchange64(target, 0, 0);
    while ((UINT64)current < value) {
        LONG64 observed = InterlockedCompareExchange64(
            target, (LONG64)value, current);
        if (observed == current) break;
        current = observed;
    }
}

/* ============================================================ */
/*  Thread affinity                                             */
/* ============================================================ */

static BOOL rly_set_affinity(HANDLE t, UINT32 cpu)
{
    GROUP_AFFINITY ga;
    if (cpu == 0xFFFFFFFF) return TRUE;
    ZeroMemory(&ga, sizeof(ga));
    ga.Group = (WORD)(cpu / 64);
    ga.Mask  = (KAFFINITY)(1ULL << (cpu % 64));
    return SetThreadGroupAffinity(t, &ga, NULL);
}

/* ============================================================ */
/*  بررسی پروتکل                                                */
/* ============================================================ */

static __forceinline BOOL rly_proto_enabled(UINT8 proto)
{
    switch (proto) {
    case 6:  return g_rly.Cfg.EnableTCP  != 0;
    case 17: return g_rly.Cfg.EnableUDP  != 0;
    case 1:  return g_rly.Cfg.EnableICMP != 0;
    default: return FALSE;
    }

}



/* ============================================================ */
/*  IP set quick pre-check                                      */
/* ============================================================ */

static VOID rly_log_send_failure(const char *side, HANDLE handle,
                                  DWORD err, UINT64 fail_count,
                                  UINT rlen, UINT wlen,
                                  const WINDIVERT_ADDRESS *addr)
{
    if (fail_count <= 5 || (fail_count % 1000) == 0) {
        RLY_LOG(RLY_LOG_ERROR,
                "[%s] SEND_FAIL #%llu err=%lu(0x%08lX) len=%u wlen=%u out=%u in=%u if=%u subif=%u handle=%p",
                side, fail_count, err, err, rlen, wlen,
                addr ? addr->Outbound : 0, addr ? addr->Inbound : 0,
                addr ? addr->Network.IfIdx : 0, addr ? addr->Network.SubIfIdx : 0, handle);
    }
}

static BOOL rly_send_checked(const char *side, HANDLE handle,
                             const void *packet, UINT packetLen,
                             UINT *writeLen, WINDIVERT_ADDRESS *addr)
{
    BOOL ok = WinDivertSend(handle, packet, packetLen, writeLen, addr);
    if (ok) {
        if (side[0] == 'O') InterlockedExchange64(&g_rly.OutLastSendMs, (LONG64)rly_now_ms());
        else InterlockedExchange64(&g_rly.InLastSendMs, (LONG64)rly_now_ms());
        return TRUE;
    }
    {
        DWORD err = GetLastError();
        UINT64 fail_count = (side[0] == 'O')
            ? (UINT64)InterlockedIncrement64(&g_rly.OutSendFailCount)
            : (UINT64)InterlockedIncrement64(&g_rly.InSendFailCount);
        rly_log_send_failure(side, handle, err, fail_count,
                             packetLen, writeLen ? *writeLen : 0, addr);
    }
    return FALSE;
}

static DWORD WINAPI rly_thread_watchdog(LPVOID param)
{
    (void)param;
    RLY_LOG(RLY_LOG_INFO, "[WATCHDOG] started");
    while (!g_rly.Stop) {
        Sleep(5000);
        if (g_rly.Stop) break;
        {
            UINT64 now = rly_now_ms();

            /* ─────────────────────────────────────────────────────────────
             * Issue 14 — pull counters from the MT runtime instead of
             * the dead relay-side thread state. The previous watchdog
             * read g_rly.OutRecvCount / OutTablePutCount / OutCakeDropCount
             * which were only ever incremented by the relay's own (now
             * disabled) OUT thread. With MT owning the OUT recv path,
             * those counters stayed at 0 even though packets were
             * flowing. We now read from WinDivertMtGetAggregateStats
             * (TotalRecv / TotalSent / TotalDropped) and from the
             * relay's NAT/QoS counters that ARE incremented from the
             * MT hook (OutRewritten, InRewritten, OutDropped, etc.).
             * ───────────────────────────────────────────────────────────── */
            WINDIVERT_MT_AGGREGATE_STATS mt;
            BOOL mt_ok = WinDivertMtGetAggregateStats(&mt) ? TRUE : FALSE;

            UINT64 mt_recv   = mt_ok ? mt.TotalRecv    : 0;
            UINT64 mt_sent   = mt_ok ? mt.TotalSent    : 0;
            UINT64 mt_drop   = mt_ok ? mt.TotalDropped : 0;
            UINT64 orf       = (UINT64)g_rly.OutRecvFailCount;
            UINT64 irf       = (UINT64)g_rly.InRecvFailCount;
            UINT64 osf       = (UINT64)g_rly.OutSendFailCount;
            UINT64 isf       = (UINT64)g_rly.InSendFailCount;
            UINT64 orl       = (UINT64)g_rly.OutLastRecvMs;
            UINT64 irl       = (UINT64)g_rly.InLastRecvMs;
            UINT64 osl       = (UINT64)g_rly.OutLastSendMs;
            UINT64 isl       = (UINT64)g_rly.InLastSendMs;

            /* Issue 14 — surface the relay-local counters that ARE
             * connected to the MT hook path. The old "OutRecvCount"
             * and "OutTablePutCount" are replaced by the MT aggregate
             * and the relay hook counters respectively. */
            UINT64 orl_ago = orl ? (now - orl) : 0;
            UINT64 osl_ago = osl ? (now - osl) : 0;
            UINT64 irl_ago = irl ? (now - irl) : 0;
            UINT64 isl_ago = isl ? (now - isl) : 0;
            UINT64 out_rewritten = (UINT64)g_rly.OutRewritten;
            UINT64 in_rewritten  = (UINT64)g_rly.InRewritten;
            UINT64 out_dropped   = (UINT64)g_rly.OutDropped;
            UINT64 in_dropped    = (UINT64)g_rly.InDropped;
            UINT64 in_hit        = (UINT64)g_rly.InTableHitCount;
            UINT64 in_syn_drop   = (UINT64)g_rly.InSynDropCount;
            UINT64 bytes_out     = (UINT64)g_rly.BytesOut;
            UINT64 bytes_in      = (UINT64)g_rly.BytesIn;

            RLY_LOG(RLY_LOG_INFO,
                    "[WATCHDOG] MT recv=%llu sent=%llu drop=%llu | "
                    "OUT rewritten=%llu dropped=%llu bytes=%llu send_fail=%llu last_recv=%llums | "
                    "IN rewritten=%llu dropped=%llu bytes=%llu send_fail=%llu last_recv=%llums | "
                    "in_hit=%llu syn_drop=%llu",
                    (unsigned long long)mt_recv, (unsigned long long)mt_sent,
                    (unsigned long long)mt_drop,
                    (unsigned long long)out_rewritten, (unsigned long long)out_dropped,
                    (unsigned long long)bytes_out, (unsigned long long)osf,
                    (unsigned long long)orl_ago,
                    (unsigned long long)in_rewritten, (unsigned long long)in_dropped,
                    (unsigned long long)bytes_in, (unsigned long long)isf,
                    (unsigned long long)irl_ago,
                    (unsigned long long)in_hit, (unsigned long long)in_syn_drop);

            if (g_rly.HandleOut != INVALID_HANDLE_VALUE) {
                WINDIVERT_RECV_DIAGNOSTIC d; ZeroMemory(&d,sizeof(d));
                if (WinDivertGetRecvDiagnostic(g_rly.HandleOut,&d))
                    RLY_LOG(RLY_LOG_INFO,"[WATCHDOG] OUT diag seq=%llu len=%u source=%s decision=%s last_err=%lu proto=%u src=%08X:%u dst=%08X:%u",
                            d.Sequence,d.PacketLen,rly_diag_source(d.LastSource),rly_diag_decision(d.LastDecision),d.LastError,d.Protocol,d.SrcIPv4,d.SrcPort,d.DstIPv4,d.DstPort);
            }
            if (g_rly.HandleIn != INVALID_HANDLE_VALUE) {
                WINDIVERT_RECV_DIAGNOSTIC d; ZeroMemory(&d,sizeof(d));
                if (WinDivertGetRecvDiagnostic(g_rly.HandleIn,&d))
                    RLY_LOG(RLY_LOG_INFO,"[WATCHDOG] IN diag seq=%llu len=%u source=%s decision=%s last_err=%lu proto=%u src=%08X:%u dst=%08X:%u",
                            d.Sequence,d.PacketLen,rly_diag_source(d.LastSource),rly_diag_decision(d.LastDecision),d.LastError,d.Protocol,d.SrcIPv4,d.SrcPort,d.DstIPv4,d.DstPort);
            }
        }
    }
    RLY_LOG(RLY_LOG_INFO, "[WATCHDOG] exiting");
    return 0;
}

static VOID rly_ipset_add(UINT32 ip)
{
    UINT32 h1 = ip  & RLY_IPSET_MASK;
    UINT32 h2 = (ip >> 13) & RLY_IPSET_MASK;
    InterlockedOr(&rly_ipset[h1], 1u << (ip & 31));
    InterlockedOr(&rly_ipset[h2], 1u << ((ip >> 3) & 31));
    InterlockedIncrement(&rly_ipset_count);
}

static BOOL rly_ipset_might_contain(UINT32 ip)
{
    UINT32 h1 = ip  & RLY_IPSET_MASK;
    UINT32 h2 = (ip >> 13) & RLY_IPSET_MASK;
    return (rly_ipset[h1] & (1u << (ip & 31))) &&
           (rly_ipset[h2] & (1u << ((ip >> 3) & 31)));
}

/* ============================================================ */
/*  OUT thread                                                  */
/* ============================================================ */

static DWORD WINAPI rly_thread_out(LPVOID param)
{
    UINT8 *pkt;
    WINDIVERT_ADDRESS addr;
    UINT rlen;
    UINT wlen;
    UINT64 pkt_count = 0;
    UINT64 relay_count = 0;   /* ★ فقط بسته‌های رله‌شده */
    UINT64 recv_fail_count = 0;
    BOOL pkt_locked = FALSE;

    (void)param;
    pkt = (UINT8 *)VirtualAlloc(NULL, RLY_MAX_PKT,
                                 MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pkt) return 1;
    WinDivertPrepareMemoryRange(pkt, RLY_MAX_PKT,
        g_rly.PrefaultMemory, g_rly.LockMemory,
        &pkt_locked, "Relay OUT packet buffer");

    RLY_LOG(RLY_LOG_INFO, "[OUT] thread started, HandleOut=%p", g_rly.HandleOut);

    while (!g_rly.Stop) {
        rlen = 0;
        ZeroMemory(&addr, sizeof(addr));

        BOOL recv_ok = WinDivertRecv(g_rly.HandleOut, pkt, RLY_MAX_PKT,
                                      &rlen, &addr);

        if (!recv_ok) {
            DWORD err = GetLastError();
            recv_fail_count++;
            InterlockedIncrement64(&g_rly.InRecvFailCount);
            InterlockedIncrement64(&g_rly.OutRecvFailCount);

            /* Diagnostic: distinguish kernel shutdown from policy/fallback issues. */
            if (!g_rly.Stop &&
                (recv_fail_count <= 5 || (recv_fail_count % 1000) == 0)) {
                rly_log_recv_failure("OUT", g_rly.HandleOut, err, recv_fail_count);
            }

            if (g_rly.Stop) break;
            Sleep(1);
            continue;
        }

        pkt_count++;
        InterlockedIncrement64(&g_rly.OutRecvCount);
        InterlockedExchange64(&g_rly.OutLastRecvMs, (LONG64)rly_now_ms());

        /* ★ فقط در TRACE: هر بسته */
        RLY_LOG(RLY_LOG_TRACE, "[OUT] Recv #%llu len=%u Out=%u In=%u ifIdx=%u",
                pkt_count, rlen, addr.Outbound, addr.Inbound,
                addr.Network.IfIdx);

        /* ★★★ mirror push حذف شد — Npcap mirror thread این کار رو می‌کنه */

        {
            UINT64 t0 = rly_now_us();
            RLY_PARSED p;
            wlen = 0;

            if (!rly_parse(pkt, rlen, &p)) {
                RLY_LOG(RLY_LOG_ERROR, "[OUT] parse FAIL len=%u", rlen);
                rly_send_checked("OUT", g_rly.HandleOut, pkt, rlen, &wlen, &addr);
                continue;
            }

            /* ★ فقط در TRACE: جزئیات هر بسته */
            RLY_LOG(RLY_LOG_TRACE,
                    "[OUT] parsed src=0x%08X dst=0x%08X proto=%u sport=%u dport=%u",
                    p.SrcIP, p.DstIP, p.Proto, p.SrcPort, p.DstPort);

            /* ★★ بسته‌های غیرمرتبط (src != FakeIP) → فقط TRACE ★★ */
            if (p.SrcIP != g_rly.Cfg.FakeIP) {
                RLY_LOG(RLY_LOG_TRACE, "[OUT] src != FakeIP — SKIP (forwarding)");
                rly_send_checked("OUT", g_rly.HandleOut, pkt, rlen, &wlen, &addr);
                continue;
            }

            /* ★★ از اینجا به بعد = بسته‌های مرتبط با رله ★★ */
            RLY_LOG(RLY_LOG_VERBOSE, "[OUT] src == FakeIP — RELAY "
                    "src=0x%08X dst=0x%08X proto=%u sport=%u dport=%u",
                    p.SrcIP, p.DstIP, p.Proto, p.SrcPort, p.DstPort);

            if (!rly_proto_enabled(p.Proto)) {
                RLY_LOG(RLY_LOG_TRACE, "[OUT] proto %u not enabled — SKIP",
                        p.Proto);
                rly_send_checked("OUT", g_rly.HandleOut, pkt, rlen, &wlen, &addr);
                continue;
            }

            /* ─── DNS cache path ─── */
            if (p.Proto == 17 && p.DstPort == 53 && g_rly.Cfg.DnsCacheEnabled) {
                UINT8 reply[2048];
                UINT reply_len = 0;
                if (WinDivertDnsLookupAndBuildReply(pkt, rlen, reply,
                                                     sizeof(reply), &reply_len)) {
                    RLY_LOG(RLY_LOG_VERBOSE,
                            "[OUT] DNS cache hit — reply len=%u", reply_len);

                    addr.Outbound         = 0;
                    addr.Inbound          = 1;
                    addr.Network.IfIdx    = g_rly.Cfg.InIfIndex;
                    addr.Network.SubIfIdx = 0;

                    InterlockedIncrement64(&g_rly.OutRewritten);
                    InterlockedExchangeAdd64(&g_rly.BytesOut, reply_len);
                    rly_send_checked("OUT", g_rly.HandleOut, reply, reply_len,
                                  &wlen, &addr);

                    relay_count++;
                    continue;
                }
            }

            /* ─── CAKE shaping ─── */
    /* ★★ REMOVED: OUT CAKE call — CAKE in NP layer now */

            /* ─── ثبت در connection tracking ─── */
            {
                RLY_KEY key;
                key.SrcIP   = p.SrcIP;
                key.DstIP   = p.DstIP;
                key.SrcPort = p.SrcPort;
                key.DstPort = p.DstPort;
                key.Proto   = p.Proto;
                rly_table_put(&key, rly_now_ms());
                InterlockedIncrement64(&g_rly.OutTablePutCount);
                rly_ipset_add(p.DstIP);
                RLY_LOG(RLY_LOG_TRACE, "[OUT] table_put done");
            }

            /* ─── بازنویسی src ─── */
            rly_rewrite_src(pkt, &p, g_rly.Cfg.RealIP);

            /* ─── مسیریابی: همیشه WAN ─── */
            addr.Network.IfIdx = g_rly.Cfg.OutIfIndex;

            addr.Outbound         = 1;
            addr.Inbound          = 0;
            addr.Network.SubIfIdx = 0;

            InterlockedIncrement64(&g_rly.OutRewritten);
            InterlockedExchangeAdd64(&g_rly.BytesOut, rlen);

            BOOL send_ok = rly_send_checked("OUT", g_rly.HandleOut, pkt, rlen,
                                          &wlen, &addr);

            /* ★★ فقط در VERBOSE: بسته‌های رله‌شده واقعی ★★ */
            RLY_LOG(RLY_LOG_VERBOSE,
                    "[OUT] RELAYED src->0x%08X dst=0x%08X proto=%u "
                    "sport=%u dport=%u len=%u send=%d",
                    g_rly.Cfg.RealIP, p.DstIP, p.Proto,
                    p.SrcPort, p.DstPort, rlen, send_ok);

            if (!send_ok) {
                RLY_LOG(RLY_LOG_ERROR,
                        "[OUT] Send FAILED err=%lu", GetLastError());
            }

            relay_count++;

            WdxControlRelay("OUT", send_ok ? "relayed" : "send_fail", rlen);

            /* ─── آمار زمان ─── */
            {
                UINT64 dt = rly_now_us() - t0;
                rly_atomic_min64(&g_rly.OutMinUs, dt);
                rly_atomic_max64(&g_rly.OutMaxUs, dt);
            }
        }
    }

    RLY_LOG(RLY_LOG_INFO,
            "[OUT] thread exiting, total=%llu relayed=%llu",
            pkt_count, relay_count);
    WinDivertReleaseMemoryRange(pkt, RLY_MAX_PKT, pkt_locked,
                                "Relay OUT packet buffer");
    VirtualFree(pkt, 0, MEM_RELEASE);
    return 0;
}

/* ============================================================ */
/*  IN receive thread — ACTIVE                                  */
/*  HandleIn is opened with WinDivertOpen (not WinDivertMtOpen), */
/*  so this thread is its sole receive owner. MT owns HandleOut. */
/* ============================================================ */
static VOID rly_report_deferred_spin_episode(
    BOOL *pending, const RLY_PARSED *packet, BOOL tuple_valid,
    BOOL packet_forwarded, UINT32 empty_polls, UINT32 busy_us)
{
    BOOL useful = FALSE;
    if (!pending || !*pending) return;
    if (packet_forwarded && tuple_valid && packet &&
        (packet->Proto == 6 || packet->Proto == 17)) {
        RLY_KEY nat_key;
        RLY_ENTRY nat_match;
        nat_key.SrcIP = g_rly.Cfg.FakeIP;
        nat_key.DstIP = packet->SrcIP;
        nat_key.Proto = packet->Proto;
        nat_key.SrcPort = packet->DstPort;
        nat_key.DstPort = packet->SrcPort;
        if (rly_table_get(&nat_key, &nat_match)) {
            WDNP_FLOW_KEY game_key;
            ZeroMemory(&game_key, sizeof(game_key));
            game_key.SrcIP[0] = g_rly.Cfg.RealIP;
            game_key.DstIP[0] = packet->SrcIP;
            game_key.SrcPort = packet->DstPort;
            game_key.DstPort = packet->SrcPort;
            game_key.Protocol = packet->Proto;
            game_key.Family = 4;
            useful = WinDivertNpGameBubbleContainsFlowKey(&game_key);
        }
    }
    WinDivertNpGameBubbleReportSpinPollEpisodeEx(
        FALSE, useful, FALSE, empty_polls, busy_us);
    *pending = FALSE;
}

static DWORD WINAPI rly_thread_in(LPVOID param)
{
    UINT8 *pkt;
    WINDIVERT_ADDRESS addr;
    UINT rlen;
    UINT wlen;
    UINT64 pkt_count = 0;
    UINT64 relay_count = 0;   /* ★ فقط بسته‌های رله‌شده */
    UINT64 recv_fail_count = 0;
    UINT64 syn_drop_count = 0;

    /* ★★ NEW — Overlapped I/O برای spin-poll واقعی.
     * WinDivertRecv blocking است — نمی‌توان در حلقه spin کرد.
     * WinDivertRecvEx با overlapped I/O اجازه می‌دهد با
     * WaitForSingleObject(event, 0) غیربلاک‌کننده poll کنیم. */
    OVERLAPPED ov;
    HANDLE spin_event = NULL;
    BOOL recv_pending = FALSE;
    BOOL recv_ok = FALSE;
    BOOL spin_episode_active = FALSE;
    UINT64 spin_episode_start_us = 0;
    UINT32 spin_episode_empty_polls = 0;
    UINT32 spin_limit_us = WinDivertNpGameBubbleGetSpinEpisodeMaxUs(FALSE);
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
    LONG spin_priority = WinDivertNpGameBubbleGetSpinEpisodePriority();
    LONG spin_previous_priority = THREAD_PRIORITY_ERROR_RETURN;
    BOOL spin_priority_changed = FALSE;
    BOOL spin_report_pending = FALSE;
    BOOL spin_useful_deferred = WinDivertNpGameBubbleGetSpinUsefulDeferred();
    BOOL spin_report_tuple_valid = FALSE;
    UINT32 spin_report_empty_polls = 0;
    UINT32 spin_report_busy_us = 0;
    BOOL pkt_locked = FALSE;
    RLY_PARSED spin_report_packet;
    UINT addr_len = sizeof(addr);
    ZeroMemory(&ov, sizeof(ov));
    spin_event = CreateEventW(NULL, TRUE, FALSE, NULL); /* manual-reset */
    ov.hEvent = spin_event;

    (void)param;
    pkt = (UINT8 *)VirtualAlloc(NULL, RLY_MAX_PKT,
                                 MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pkt) {
        if (spin_event) CloseHandle(spin_event);
        return 1;
    }
    WinDivertPrepareMemoryRange(pkt, RLY_MAX_PKT,
        g_rly.PrefaultMemory, g_rly.LockMemory,
        &pkt_locked, "Relay IN packet buffer");

    RLY_LOG(RLY_LOG_INFO, "[IN] thread started, HandleIn=%p", g_rly.HandleIn);

    while (!g_rly.Stop) {
        recv_ok = FALSE;
        if (!spin_event) {
            rlen = 0;
            ZeroMemory(&addr, sizeof(addr));
            recv_ok = WinDivertRecv(g_rly.HandleIn, pkt, RLY_MAX_PKT, &rlen, &addr);
            if (!recv_ok) {
                DWORD err = GetLastError(); recv_fail_count++;
                if (!g_rly.Stop && (recv_fail_count <= 5 || (recv_fail_count % 1000) == 0))
                    rly_log_recv_failure("IN", g_rly.HandleIn, err, recv_fail_count);
                if (g_rly.Stop) break;
                Sleep(1); continue;
            }
        } else {
            if (!recv_pending) {
                rlen = 0; addr_len = sizeof(addr); ZeroMemory(&addr, sizeof(addr));
                ResetEvent(spin_event); ZeroMemory(&ov, sizeof(ov)); ov.hEvent = spin_event;
                recv_ok = WinDivertRecvEx(g_rly.HandleIn, pkt, RLY_MAX_PKT,
                                           &rlen, 0, &addr, &addr_len, &ov);
                if (!recv_ok) {
                    DWORD err = GetLastError();
                    if (err == ERROR_IO_PENDING) recv_pending = TRUE;
                    else {
                        recv_fail_count++;
                        if (!g_rly.Stop && (recv_fail_count <= 5 || (recv_fail_count % 1000) == 0))
                            rly_log_recv_failure("IN", g_rly.HandleIn, err, recv_fail_count);
                        if (g_rly.Stop) break;
                        Sleep(1); continue;
                    }
                }
            }
            if (recv_pending) {
                UINT64 now_us = rly_now_us();
                UINT32 wait_ms = 0;
                BOOL spin_deadline_missed = FALSE;
                BOOL spin_now = WinDivertNpGameBubbleGetSpinPollState(
                    now_us, FALSE, &wait_ms, &spin_deadline_missed);
                BOOL spin_active = (spin_now || wait_ms == 0);
                DWORD wr;
                if (spin_cpu_budget_enabled) {
                    UINT64 now_ms = rly_now_ms();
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
                        spin_active = FALSE;
                    }
                }

                /* Relay IN treats the zero-ms pre-spin wait as an episode,
                 * matching its existing episode accounting. Cap it by
                 * returning to a short event wait; never cancel the pending I/O. */
                if (!spin_active) {
                    spin_cap_latched = FALSE;
                } else if (spin_cap_latched) {
                    spin_now = FALSE;
                    wait_ms = 1;
                    spin_active = FALSE;
                } else if (spin_episode_active &&
                           ((spin_limit_us != 0 && now_us >= spin_episode_start_us &&
                             (now_us - spin_episode_start_us) >= spin_limit_us) ||
                            spin_episode_iterations >= spin_max_iter)) {
                    spin_cap_latched = TRUE;
                    spin_now = FALSE;
                    wait_ms = 1;
                    spin_active = FALSE;
                }

                if (spin_active) {
                    if (!spin_episode_active) {
                        spin_limit_us = WinDivertNpGameBubbleGetSpinEpisodeMaxUs(FALSE);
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
                    }
                } else if (spin_episode_active) {
                    UINT64 elapsed_us = (now_us >= spin_episode_start_us) ?
                                        now_us - spin_episode_start_us : 0;
                    if (elapsed_us > 0xFFFFFFFFULL) elapsed_us = 0xFFFFFFFFULL;
                    WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                        FALSE, FALSE, spin_deadline_missed,
                        spin_episode_empty_polls, (UINT32)elapsed_us);
                    spin_episode_active = FALSE;
                    if (spin_priority_changed) {
                        (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
                        spin_priority_changed = FALSE;
                    }
                }
                if (spin_active && spin_episode_iterations < 0xFFFFFFFFu)
                    spin_episode_iterations++;
                wr = WaitForSingleObject(spin_event, wait_ms);
                if (wr == WAIT_TIMEOUT) {
                    if (wait_ms == 0) {
                        if (spin_episode_empty_polls < 0xFFFFFFFFu)
                            spin_episode_empty_polls++;
                        YieldProcessor();
                    }
                    continue;
                }
                if (wr != WAIT_OBJECT_0) {
                    DWORD err = GetLastError();
                    if (!g_rly.Stop && spin_episode_active) {
                        UINT64 ended_us = rly_now_us();
                        UINT64 elapsed_us = (ended_us >= spin_episode_start_us) ?
                                            ended_us - spin_episode_start_us : 0;
                        if (elapsed_us > 0xFFFFFFFFULL) elapsed_us = 0xFFFFFFFFULL;
                        WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                            FALSE, FALSE, FALSE, spin_episode_empty_polls,
                            (UINT32)elapsed_us);
                        spin_episode_active = FALSE;
                        if (spin_priority_changed) {
                            (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
                            spin_priority_changed = FALSE;
                        }
                    }
                    CancelIoEx(g_rly.HandleIn, &ov);
                    (void)GetOverlappedResult(g_rly.HandleIn, &ov, (LPDWORD)&rlen, TRUE);
                    recv_pending = FALSE;
                    if (g_rly.Stop) break;
                    RLY_LOG(RLY_LOG_ERROR, "[IN] overlapped wait failed wr=%lu err=%lu", wr, err);
                    Sleep(1); continue;
                }
                if (!GetOverlappedResult(g_rly.HandleIn, &ov, (LPDWORD)&rlen, FALSE)) {
                    DWORD err = GetLastError(); recv_pending = FALSE;
                    if (g_rly.Stop) break;
                    if (spin_episode_active) {
                        UINT64 ended_us = rly_now_us();
                        UINT64 elapsed_us = (ended_us >= spin_episode_start_us) ?
                                            ended_us - spin_episode_start_us : 0;
                        if (elapsed_us > 0xFFFFFFFFULL) elapsed_us = 0xFFFFFFFFULL;
                        WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                            FALSE, FALSE, FALSE, spin_episode_empty_polls,
                            (UINT32)elapsed_us);
                        spin_episode_active = FALSE;
                        if (spin_priority_changed) {
                            (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
                            spin_priority_changed = FALSE;
                        }
                    }
                    if (err != ERROR_OPERATION_ABORTED) {
                        recv_fail_count++;
                        if (recv_fail_count <= 5 || (recv_fail_count % 1000) == 0)
                            rly_log_recv_failure("IN", g_rly.HandleIn, err, recv_fail_count);
                        Sleep(1);
                    }
                    continue;
                }
                recv_pending = FALSE; recv_ok = TRUE;
                if (spin_episode_active) {
                    UINT64 ended_us = rly_now_us();
                    UINT64 elapsed_us = (ended_us >= spin_episode_start_us) ?
                                        ended_us - spin_episode_start_us : 0;
                    if (elapsed_us > 0xFFFFFFFFULL) elapsed_us = 0xFFFFFFFFULL;
                    if (spin_useful_deferred) {
                        spin_report_tuple_valid =
                            (rlen > 0 && rly_parse(pkt, rlen, &spin_report_packet) &&
                             (spin_report_packet.Proto == 6 || spin_report_packet.Proto == 17));
                        spin_report_pending = TRUE;
                        spin_report_empty_polls = spin_episode_empty_polls;
                        spin_report_busy_us = (UINT32)elapsed_us;
                    } else {
                        BOOL useful = FALSE;
                        RLY_PARSED spin_packet;
                        RLY_KEY nat_key;
                        RLY_ENTRY nat_match;
                        if (rlen > 0 && rly_parse(pkt, rlen, &spin_packet) &&
                            (spin_packet.Proto == 6 || spin_packet.Proto == 17)) {
                            nat_key.SrcIP = g_rly.Cfg.FakeIP;
                            nat_key.DstIP = spin_packet.SrcIP;
                            nat_key.Proto = spin_packet.Proto;
                            nat_key.SrcPort = spin_packet.DstPort;
                            nat_key.DstPort = spin_packet.SrcPort;
                            if (rly_table_get(&nat_key, &nat_match)) {
                                WDNP_FLOW_KEY game_key;
                                ZeroMemory(&game_key, sizeof(game_key));
                                game_key.SrcIP[0] = g_rly.Cfg.RealIP;
                                game_key.DstIP[0] = spin_packet.SrcIP;
                                game_key.SrcPort = spin_packet.DstPort;
                                game_key.DstPort = spin_packet.SrcPort;
                                game_key.Protocol = spin_packet.Proto;
                                game_key.Family = 4;
                                useful = WinDivertNpGameBubbleContainsFlowKey(&game_key);
                            }
                        }
                        WinDivertNpGameBubbleReportSpinPollEpisodeEx(
                            FALSE, useful, FALSE, spin_episode_empty_polls, (UINT32)elapsed_us);
                    }
                    spin_episode_active = FALSE;
                    if (spin_priority_changed) {
                        (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
                        spin_priority_changed = FALSE;
                    }
                }
            }
        }
        if (!recv_ok || rlen == 0) {
            rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
            continue;
        }

        pkt_count++;
        InterlockedIncrement64(&g_rly.InRecvCount);
        InterlockedExchange64(&g_rly.InLastRecvMs, (LONG64)rly_now_ms());

        /* ★ فقط TRACE */
        RLY_LOG(RLY_LOG_TRACE, "[IN] Recv #%llu len=%u Out=%u In=%u ifIdx=%u",
                pkt_count, rlen, addr.Outbound, addr.Inbound,
                addr.Network.IfIdx);

        /* NP runs after the inbound NAT rewrite below, not on pre-NAT bytes. */
        /* Npcap mirror has its own worker; no per-packet mirror push here. */

        {
            UINT64 t0 = rly_now_us();
            RLY_PARSED p;
            wlen = 0;

            if (!rly_parse(pkt, rlen, &p)) {
                RLY_LOG(RLY_LOG_ERROR, "[IN] parse FAIL len=%u", rlen);
                rly_send_checked("IN", g_rly.HandleIn, pkt, rlen, &wlen, &addr);
                rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                    spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                continue;
            }

            /* ★ فقط TRACE */
            RLY_LOG(RLY_LOG_TRACE,
                    "[IN] parsed src=0x%08X dst=0x%08X proto=%u sport=%u dport=%u",
                    p.SrcIP, p.DstIP, p.Proto, p.SrcPort, p.DstPort);

            /* ★ پاسخ‌های برگشتی از tun0 (WG) */
            BOOL from_tun = FALSE;
            if (from_tun && p.Proto == 17 &&
                p.SrcPort >= 5055 && p.SrcPort <= 5059) {
                static volatile LONG64 s_game_seen = 0;
                if (InterlockedIncrement64(&s_game_seen) <= 200) {
                    RLY_LOG(RLY_LOG_INFO,
                            "[IN-TUN-GAME] udp reply src=0x%08X:%u dst=0x%08X:%u len=%u",
                            p.SrcIP, p.SrcPort, p.DstIP, p.DstPort, rlen);
                }
            }
            if (from_tun) {
                static volatile LONG64 s_tun_seen = 0;
                LONG64 n = InterlockedIncrement64(&s_tun_seen);
                if (n <= 60 || (n % 2000) == 0) {
                    RLY_LOG(RLY_LOG_INFO,
                            "[IN-TUN] #%lld src=0x%08X dst=0x%08X proto=%u "
                            "sport=%u dport=%u",
                            (long long)n, p.SrcIP, p.DstIP, p.Proto,
                            p.SrcPort, p.DstPort);
                }
            }

            /* ★ multicast/broadcast: بدون پردازش عبور بده */
            if ((p.DstIP & 0xF0000000) == 0xE0000000 || p.DstIP == 0xFFFFFFFFu) {
                rly_send_checked("IN", g_rly.HandleIn, pkt, rlen, &wlen, &addr);
                rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                    spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                continue;
            }

            /* ★★ بسته‌های غیرمرتبط → فقط TRACE ★★ */
            if (p.DstIP != g_rly.Cfg.RealIP) {
                RLY_LOG(RLY_LOG_TRACE, "[IN] dst != RealIP — SKIP (forwarding)");
                rly_send_checked("IN", g_rly.HandleIn, pkt, rlen, &wlen, &addr);
                rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                    spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                continue;
            }

            /* ★★ از اینجا = مرتبط با رله ★★ */
            if (!rly_proto_enabled(p.Proto)) {
                RLY_LOG(RLY_LOG_TRACE, "[IN] proto %u not enabled — SKIP",
                        p.Proto);
                rly_send_checked("IN", g_rly.HandleIn, pkt, rlen, &wlen, &addr);
                rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                    spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                continue;
            }

            /* ─── CAKE ─── */
    /* ★★ REMOVED: IN CAKE call — CAKE in NP layer now */

            /* ─── بررسی جدول ─── */
            {
                RLY_KEY key;
                RLY_ENTRY match;

                key.SrcIP = g_rly.Cfg.FakeIP;
                key.DstIP = p.SrcIP;
                key.Proto = p.Proto;

                if (p.Proto == 1) {
                    key.SrcPort = p.SrcPort;
                    key.DstPort = 0;
                } else {
                    key.SrcPort = p.DstPort;
                    key.DstPort = p.SrcPort;
                }

                RLY_LOG(RLY_LOG_TRACE,
                        "[IN] lookup key src=0x%08X dst=0x%08X sp=%u dp=%u proto=%u",
                        key.SrcIP, key.DstIP, key.SrcPort, key.DstPort, key.Proto);

                /* ★ IP set pre-check disabled: 
                   It causes false negatives for valid game return traffic, 
                   dropping them bypassing NAT. Let NAT table handle it. ★ */

                if (!rly_table_get(&key, &match)) {
                    BOOL is_new_syn = FALSE;
                    if (p.Proto == 6 && rlen >= (UINT)(p.Ihl + 20)) {
                        UINT8 tcp_flags = pkt[p.Ihl + 13];
                        if ((tcp_flags & 0x02) && !(tcp_flags & 0x10)) {
                            is_new_syn = TRUE;
                        }
                    }

                    if (is_new_syn) {
                        RLY_LOG(RLY_LOG_INFO,
                                "[IN] table_get MISS + SYN — real DROP "
                                "src=0x%08X sport=%u dport=%u",
                                p.SrcIP, p.SrcPort, p.DstPort);
                        InterlockedIncrement64(&g_rly.InDropped);
                        InterlockedIncrement64(&g_rly.InSynDropCount);
                        syn_drop_count++;
                        rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                            spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                        continue;
                    }

                    /* ★ FIX: MISS → این پکت مال خود PC2 است (مثل ping خودش) */
                    /* پکت رو با همون مسیر اصلیش (addr دست‌نخورده) رد می‌کنیم */
                    RLY_LOG(RLY_LOG_VERBOSE,
                            "[IN-MISS] src=0x%08X dst=0x%08X proto=%u "
                            "-> NAT MISS, passing to OS (PC2 own traffic)",
                            p.SrcIP, p.DstIP, p.Proto);
                    rly_send_checked("IN", g_rly.HandleIn, pkt, rlen, &wlen, &addr);
                    rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                        spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                    continue;
                }

                InterlockedIncrement64(&g_rly.InTableHitCount);

                /* Learn DNS only after reverse-NAT confirms this packet belongs
                 * to an established outbound flow. */
                if (p.Proto == 17 && p.SrcPort == 53 && g_rly.Cfg.DnsCacheEnabled) {
                    WinDivertDnsInsertResponse(pkt, rlen);
                    RLY_LOG(RLY_LOG_VERBOSE, "[IN] tracked DNS response inspected");
                }

                /* ★★ HIT — مرتبط با رله ★★ */
                RLY_LOG(RLY_LOG_VERBOSE,
                        "[IN] table_get HIT src=0x%08X dst=0x%08X "
                        "sp=%u dp=%u proto=%u",
                        key.SrcIP, key.DstIP, key.SrcPort, key.DstPort, key.Proto);
            }

            /* ─── بازنویسی dst ─── */
            rly_rewrite_dst(pkt, &p, g_rly.Cfg.FakeIP);
            InterlockedIncrement64(&g_rly.InRewritten);

            addr.Outbound         = 0;
            addr.Inbound          = 1;
            addr.Network.IfIdx    = g_rly.Cfg.InIfIndex;
            addr.Network.SubIfIdx = 0;

            /* Same NP action/ownership contract as OUT. CAKE remains inside
             * NP Core; a QUEUED result transfers this exact packet/address to
             * the shared dequeue/reinject worker and must not be sent here. */
            /* The real IN path is rly_thread_in (MT owns OUT only).
             * QoS classifies/queues after reverse-NAT. Deferred packets
             * enter NP/CAKE from the shared QoS send callback. */
            rly_np_observe_gamebubble_capture(pkt, rlen, &addr, FALSE);
            UINT qos_len = rlen;
            UINT qos_copies = 1;
            WQE_RESULT qrc = WqeProcessBridge(pkt, &qos_len, &addr,
                                               g_rly.HandleIn, FALSE,
                                               &qos_copies);
            if (qrc == WQE_RESULT_DROP || qrc == WQE_RESULT_QUEUED) {
                rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                    spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                continue;
            }

            /* The Relay path owns one original datagram; do not multiply it. */
            if (qos_copies > 1) qos_copies = 1;

            if (qrc != WQE_RESULT_PASS &&
                qrc != WQE_RESULT_MODIFIED &&
                qrc != WQE_RESULT_REDIRECT &&
                qrc != WQE_RESULT_MULTI) {
                InterlockedIncrement64(&g_rly.InDropped);
                RLY_LOG(RLY_LOG_ERROR,
                        "[IN] unknown QoS result=%d; blocking ambiguous ownership",
                        (int)qrc);
                rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                    spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                continue;
            }

            {
                WDNP_PACKET_ACTION np =
                    rly_np_process_packet(pkt, qos_len, &addr, g_rly.HandleIn);
                if (np == WDNP_ACTION_DROP || np == WDNP_ACTION_QUEUED) {
                    rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                        spin_report_tuple_valid, FALSE, spin_report_empty_polls, spin_report_busy_us);
                    continue;
                }
            }

            BOOL send_ok = rly_send_checked("IN", g_rly.HandleIn, pkt,
                                          qos_len, &wlen, &addr);
            rly_report_deferred_spin_episode(&spin_report_pending, &spin_report_packet,
                spin_report_tuple_valid, send_ok, spin_report_empty_polls, spin_report_busy_us);
            if (send_ok)
                InterlockedExchangeAdd64(&g_rly.BytesIn, qos_len);

            /* ★★ فقط VERBOSE: بسته‌های رله‌شده واقعی ★★ */
            RLY_LOG(RLY_LOG_VERBOSE,
                    "[IN] RELAYED dst->0x%08X src=0x%08X proto=%u "
                    "sport=%u dport=%u len=%u send=%d",
                    g_rly.Cfg.FakeIP, p.SrcIP, p.Proto,
                    p.SrcPort, p.DstPort, rlen, send_ok);

            if (!send_ok) {
                RLY_LOG(RLY_LOG_ERROR,
                        "[IN] Send FAILED err=%lu", GetLastError());
            }

            relay_count++;

            WdxControlRelay("IN", send_ok ? "relayed" : "send_fail", rlen);

            {
                UINT64 dt = rly_now_us() - t0;
                rly_atomic_min64(&g_rly.InMinUs, dt);
                rly_atomic_max64(&g_rly.InMaxUs, dt);
            }
        }
    }

    RLY_LOG(RLY_LOG_INFO,
            "[IN] thread exiting, total=%llu relayed=%llu syn_dropped=%llu",
            pkt_count, relay_count, syn_drop_count);

    /* Restore original priority on every thread-exit path. */
    if (spin_priority_changed) {
        (void)SetThreadPriority(GetCurrentThread(), spin_previous_priority);
        spin_priority_changed = FALSE;
    }
    /* Complete/cancel pending I/O before releasing packet/address buffers. */
    if (recv_pending) {
        CancelIoEx(g_rly.HandleIn, &ov);
        (void)GetOverlappedResult(g_rly.HandleIn, &ov, (LPDWORD)&rlen, TRUE);
        recv_pending = FALSE;
    }
    if (spin_event) {
        CloseHandle(spin_event);
        spin_event = NULL;
    }
    WinDivertReleaseMemoryRange(pkt, RLY_MAX_PKT, pkt_locked,
                                "Relay IN packet buffer");
    VirtualFree(pkt, 0, MEM_RELEASE);
    return 0;
}

/* ============================================================ */
/*  DetachFastPath                                              */
/* ============================================================ */

extern BOOL WinDivertDetachFastPath(HANDLE handle);

BOOL WinDivertDetachFastPath(HANDLE handle)
{
    if (handle == NULL || handle == INVALID_HANDLE_VALUE)
        return FALSE;
    return TRUE;
}

/* GameBubble has its own cadence thread. It deliberately performs no
 * NP housekeeping or ACK injection; the lifecycle guard inside the API
 * makes this safe against concurrent NP shutdown/reload. */
static VOID rly_atomic_max64(volatile LONG64 *target, UINT64 value)
{
    LONG64 observed;
    if (!target) return;
    observed = InterlockedCompareExchange64(target, 0, 0);
    while ((UINT64)observed < value) {
        LONG64 prior = InterlockedCompareExchange64(
            target, (LONG64)value, observed);
        if (prior == observed) break;
        observed = prior;
    }
}

static UINT64 rly_qpc_delta_us(LONGLONG delta, LONGLONG frequency)
{
    if (delta <= 0 || frequency <= 0) return 0;
    return (UINT64)((delta / frequency) * 1000000LL) +
           (UINT64)(((delta % frequency) * 1000000LL) / frequency);
}

static DWORD WINAPI rly_thread_gamebubble_tick(LPVOID param)
{
    HANDLE timer_event;
    LARGE_INTEGER frequency, previous_tick, tick_start, tick_end;
    UINT64 last_report_ms;
    BOOL have_qpc;
    (VOID)param;

    have_qpc = QueryPerformanceFrequency(&frequency) &&
               frequency.QuadPart > 0;
    ZeroMemory(&previous_tick, sizeof(previous_tick));
    last_report_ms = GetTickCount64();
    timer_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    RLY_LOG(RLY_LOG_INFO, "[GAMEBUBBLE-TICK] worker started qpc=%u",
            have_qpc ? 1u : 0u);

    while (!g_rly.GameBubbleTickStop && !g_rly.Stop) {
        ZeroMemory(&tick_start, sizeof(tick_start));
        if (have_qpc && QueryPerformanceCounter(&tick_start)) {
            if (previous_tick.QuadPart != 0) {
                UINT64 interval_us = rly_qpc_delta_us(
                    tick_start.QuadPart - previous_tick.QuadPart,
                    frequency.QuadPart);
                InterlockedIncrement64(&g_rly.GameBubbleTickIntervalCount);
                InterlockedExchangeAdd64(
                    &g_rly.GameBubbleTickIntervalSumUs,
                    (LONG64)interval_us);
                rly_atomic_max64(&g_rly.GameBubbleTickIntervalMaxUs,
                                 interval_us);
                if (interval_us > 2000u)
                    InterlockedIncrement64(&g_rly.GameBubbleTickLateCount);
            }
            previous_tick = tick_start;
        }

        InterlockedIncrement64(&g_rly.GameBubbleTickCount);
        WinDivertNpGameBubbleTick();

        if (have_qpc && QueryPerformanceCounter(&tick_end) &&
            tick_start.QuadPart != 0) {
            UINT64 duration_us = rly_qpc_delta_us(
                tick_end.QuadPart - tick_start.QuadPart,
                frequency.QuadPart);
            InterlockedIncrement64(&g_rly.GameBubbleTickDurationCount);
            InterlockedExchangeAdd64(
                &g_rly.GameBubbleTickDurationSumUs,
                (LONG64)duration_us);
            rly_atomic_max64(&g_rly.GameBubbleTickDurationMaxUs,
                             duration_us);
        }

        {
            UINT64 now_ms = GetTickCount64();
            if (now_ms - last_report_ms >= 10000u) {
                LONG64 ticks = InterlockedExchange64(
                    &g_rly.GameBubbleTickCount, 0);
                LONG64 intervals = InterlockedExchange64(
                    &g_rly.GameBubbleTickIntervalCount, 0);
                LONG64 interval_sum = InterlockedExchange64(
                    &g_rly.GameBubbleTickIntervalSumUs, 0);
                LONG64 interval_max = InterlockedExchange64(
                    &g_rly.GameBubbleTickIntervalMaxUs, 0);
                LONG64 late = InterlockedExchange64(
                    &g_rly.GameBubbleTickLateCount, 0);
                LONG64 duration_count = InterlockedExchange64(
                    &g_rly.GameBubbleTickDurationCount, 0);
                LONG64 duration_sum = InterlockedExchange64(
                    &g_rly.GameBubbleTickDurationSumUs, 0);
                LONG64 duration_max = InterlockedExchange64(
                    &g_rly.GameBubbleTickDurationMaxUs, 0);
                RLY_LOG(RLY_LOG_INFO,
                    "[GAMEBUBBLE-TICK] 10s ticks=%I64d interval_avg_us=%I64d "
                    "interval_max_us=%I64d late_gt_2ms=%I64d "
                    "duration_avg_us=%I64d duration_max_us=%I64d",
                    ticks,
                    intervals > 0 ? interval_sum / intervals : 0,
                    interval_max, late,
                    duration_count > 0 ? duration_sum / duration_count : 0,
                    duration_max);
                last_report_ms = now_ms;
            }
        }

        if (timer_event)
            (VOID)WaitForSingleObject(timer_event, 1);
        else
            Sleep(1);
    }

    if (timer_event) CloseHandle(timer_event);
    RLY_LOG(RLY_LOG_INFO, "[GAMEBUBBLE-TICK] worker stopped");
    return 0;
}
/* ============================================================ */
/*  rly_thread_np_tick_ack — Issue 10                            */
/* ============================================================ */
/*
 * Dedicated thread that:
 *   1. Calls WinDivertNpTick() at ~1ms cadence. This runs all NP
 *      periodic housekeeping (flow GC, flood-guard unblock, ACK
 *      expiry, MTU cache GC, coalesce flush). Previously nobody in
 *      the DLL called it, so adaptive/BBR/profile subsystems never
 *      observed the wall clock advancing.
 *   2. Calls WinDivertNpPopPendingAcks() and reinjects each popped
 *      ACK through WinDivertSend on the OUT handle. Previously the
 *      pending-ACK queue (ack-compress / FEC generated ACKs) never
 *      drained because nobody popped it, so features that depend on
 *      injecting outbound ACKs were effectively dead.
 *
 * The thread also observes g_rly.Stop and exits cleanly on shutdown.
 */
static DWORD WINAPI rly_thread_np_tick_ack(LPVOID param)
{
    WDNP_ACK_PACKET acks[16];
    UINT64 idle_after_stop = 0;
    HANDLE timer_event;
    (VOID)param;

    /* Issue 2-style event-based 1ms timer (auto-reset). */
    timer_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    RLY_LOG(RLY_LOG_INFO, "[NP-TICK] tick/ACK worker started");

    while (!g_rly.NpTickAckStop || idle_after_stop < 50) {
        if (g_rly.Stop) break;

        /* 1. Tick NP housekeeping (only if NP is enabled). */
        if (WinDivertNpIsEnabled()) {
            /* GameBubble deadline maintenance runs on its own Relay thread. */
            WinDivertNpTick();

            /* 2. Drain pending ACKs and inject them on the OUT handle.
             *    We use HandleOut (real outbound NIC) because pending
             *    ACKs are already in the post-NAT form (src=RealIP).
             *    If HandleOut is invalid (relay stopping), skip the
             *    inject to avoid a use-after-close. */
            if (g_rly.HandleOut != INVALID_HANDLE_VALUE) {
                UINT32 n = WinDivertNpPopPendingAcks(acks, 16);
                for (UINT32 i = 0; i < n; i++) {
                    if (!acks[i].Payload || acks[i].PayloadLen == 0) {
                        if (acks[i].Payload)
                            HeapFree(GetProcessHeap(), 0, acks[i].Payload);
                        continue;
                    }

                    /* The ACK packet payload is an L3 IPv4 packet
                     * that NP prepared for outbound injection. We
                     * send it on HandleOut with a generic OUT address.
                     * IfIdx/SubIfIdx are taken from the relay's
                     * OutIfIndex so the kernel routes it correctly. */
                    WINDIVERT_ADDRESS a;
                    ZeroMemory(&a, sizeof(a));
                    a.Outbound         = 1;
                    a.Inbound          = 0;
                    a.Network.IfIdx    = g_rly.Cfg.OutIfIndex;
                    a.Network.SubIfIdx = 0;

                    UINT wlen = 0;
                    if (!WinDivertSend(g_rly.HandleOut,
                                         acks[i].Payload,
                                         acks[i].PayloadLen,
                                         &wlen, &a)) {
                        InterlockedIncrement64(&g_rly.OutSendFailCount);
                        RLY_LOG(RLY_LOG_VERBOSE,
                                "[NP-TICK] ACK reinject failed len=%u err=%lu",
                                acks[i].PayloadLen, GetLastError());
                    }

                    HeapFree(GetProcessHeap(), 0, acks[i].Payload);
                }

                /* ============================================================ */
                /* FIX (re-inject path, gateway-safe): drain pending            */
                /* retransmits from NP Core.                                     */
                /*                                                              */
                /* The reliability manager tracks payload buffers but does NOT  */
                /* expose the FlowKey / Seq that produced them. We therefore   */
                /* cannot reconstruct the L3 (IP+UDP) envelope needed for      */
                /* WinDivertSend. Two options:                                   */
                /*                                                              */
                /*   (a) Drop the buffer (free it). The reliability state      */
                /*       machine has already advanced, so the segment will      */
                /*       not be re-listed on the next CollectRetransmits call.   */
                /*       The peer sees a lost packet and (if reliability is     */
                /*       end-to-end) the application will eventually timeout    */
                /*       and re-request. This is the SAFE default.             */
                /*                                                              */
                /*   (b) Extend WdnpReliabilityCollectRetransmits to return     */
                /*       (FlowKey, Seq, Payload) triples, then rebuild the L3  */
                /*       header from the flow's NAT state and WinDivertSend it.  */
                /*       This is a future API change (see CHANGES.md).          */
                /*                                                              */
                /* We currently do (a). The drain itself is important: without */
                /* it the queue would fill up (64 deep) and new retransmits    */
                /* would be freed inside NP Core with no visibility here.       */
                /* ============================================================ */
                {
                    WDNP_RETX_PACKET retx[16];
                    UINT32 nr = WinDivertNpPopPendingRetransmits(retx, 16);
                    for (UINT32 i = 0; i < nr; i++) {
                        if (retx[i].Payload) {
                            /* SAFE default: free the buffer. The state
                             * machine has already marked the segment as
                             * retransmitted, so the next RTO will not
                             * re-list it. */
                            HeapFree(GetProcessHeap(), 0, retx[i].Payload);
                        }
                    }
                }
            }
        }

        if (g_rly.NpTickAckStop) idle_after_stop++;

        /* 1ms cadence via auto-reset event (matches QoS tick). */
        if (timer_event) {
            WaitForSingleObject(timer_event, 1);
        } else {
            Sleep(1);
        }
    }

    if (timer_event) CloseHandle(timer_event);
    RLY_LOG(RLY_LOG_INFO, "[NP-TICK] tick/ACK worker stopped");
    return 0;
}

/* ============================================================ */
/*  rly_build_dns_reply_packet — Issue 6 / 7                    */
/* ============================================================ */
/*
 * Build a FULL IPv4+UDP DNS response packet (with valid IP and UDP
 * checksums) that the relay can hand straight to WinDivertSend.
 *
 * Behaviour:
 *   - Copies the IP header and UDP header from the query.
 *   - Swaps src/dst IP and src/dst UDP port so the reply goes back
 *     to the original client.
 *   - Reuses the DNS transaction ID and the question section from
 *     the query, but only copies up to the end of the question
 *     (so OPT pseudo-records in the additional section are stripped
 *     and ARCOUNT is set to 0). This fixes the malformed-response
 *     bug where ARCOUNT=0 was advertised but OPT bytes were copied.
 *   - Writes ANCOUNT A-records (limited to dns_ips_count).
 *   - Sets ANCOUNT to the actual number of A records written.
 *   - Recomputes IP header checksum, UDP length, UDP checksum.
 *
 * Returns TRUE on success and writes the total packet length to
 * *out_len. Returns FALSE on any validation failure.
 */

/* IP-ID allocator for synthesized DNS replies (Issue 6).
 * Defined here (above rly_build_dns_reply_packet) so the helper can
 * use it without a forward declaration. */
static volatile LONG g_dns_next_ip_id = 0;

static BOOL rly_build_dns_reply_packet(
    const UINT8 *query_pkt, UINT query_len,
    const UINT32 *dns_ips, UINT32 dns_ips_count, UINT32 ttl,
    UINT8 *out_pkt, UINT out_cap, UINT *out_len)
{
    UINT ihl, l4_off, dns_off, q_end_off;
    UINT16 src_port, dst_port;
    UINT32 src_ip, dst_ip;
    UINT32 sum;
    UINT16 ip_cs, udp_cs;
    UINT dns_payload_len;
    UINT total_len;
    UINT32 i;
    UINT write_count;

    if (!query_pkt || !out_pkt || !out_len) return FALSE;
    if (query_len < 20 + 8 + 12) return FALSE;     /* IP + UDP + DNS header */
    if ((query_pkt[0] >> 4) != 4) return FALSE;
    ihl = (query_pkt[0] & 0x0F) * 4;
    if (ihl < 20) return FALSE;
    if (query_len < ihl + 8 + 12) return FALSE;
    if (query_pkt[9] != 17) return FALSE;          /* UDP only */

    l4_off  = ihl;
    dns_off = ihl + 8;
    src_ip  = rly_be32(query_pkt + 12);
    dst_ip  = rly_be32(query_pkt + 16);
    src_port = rly_be16(query_pkt + l4_off);
    dst_port = rly_be16(query_pkt + l4_off + 2);

    /* Find the end of the DNS question section (after QNAME+QTYPE+QCLASS).
     * DnsMuxParseQuestion takes (pkt, len, qname, cap, qtype, qclass) and
     * returns the offset past QCLASS, relative to the DNS message start. */
    {
        char qname_tmp[DNSMUX_DOMAIN_MAX];
        UINT16 qtype_local = 0;
        UINT q_after = DnsMuxParseQuestion(query_pkt + dns_off,
                                            query_len - dns_off,
                                            qname_tmp, sizeof(qname_tmp),
                                            &qtype_local, NULL);
        if (q_after == 0) return FALSE;
        /* Only respond to A queries here; other types fall through. */
        if (qtype_local != 1) return FALSE;
        q_end_off = dns_off + q_after;
    }

    /* Each A record is 16 bytes (name ptr + TYPE + CLASS + TTL + RDLEN + RDATA). */
    write_count = dns_ips_count;
    if (write_count > DNSMUX_MAX_IPS) write_count = DNSMUX_MAX_IPS;

    dns_payload_len = (q_end_off - dns_off) + (write_count * 16);
    total_len = l4_off + 8 + dns_payload_len;

    if (total_len > out_cap) return FALSE;

    /* Copy IP header (will be patched below) */
    CopyMemory(out_pkt, query_pkt, ihl);
    /* Copy UDP header (will be patched below) */
    CopyMemory(out_pkt + l4_off, query_pkt + l4_off, 8);
    /* Copy DNS bytes from DNS header through end of question */
    CopyMemory(out_pkt + dns_off, query_pkt + dns_off, q_end_off - dns_off);

    /* ── Patch IP header ── */
    /* Swap src/dst IP */
    rly_wbe32(out_pkt + 12, dst_ip);
    rly_wbe32(out_pkt + 16, src_ip);
    /* Bump IP ID to avoid collisions */
    {
        UINT16 new_id = (UINT16)InterlockedIncrement(&g_dns_next_ip_id);
        rly_wbe16(out_pkt + 4, new_id);
    }
    /* Total length */
    rly_wbe16(out_pkt + 2, (UINT16)total_len);
    /* Clear IP checksum, recompute below */
    out_pkt[10] = 0;
    out_pkt[11] = 0;

    /* ── Patch UDP header ── */
    /* Swap ports */
    rly_wbe16(out_pkt + l4_off,     dst_port);
    rly_wbe16(out_pkt + l4_off + 2, src_port);
    /* UDP length */
    rly_wbe16(out_pkt + l4_off + 4, (UINT16)(8 + dns_payload_len));
    /* Clear UDP checksum, recompute below */
    out_pkt[l4_off + 6] = 0;
    out_pkt[l4_off + 7] = 0;

    /* ── Patch DNS header ── */
    {
        UINT8 *dns = out_pkt + dns_off;
        /* QR=1, Opcode=0, AA=0, TC=0, RD=1 (preserve from query), RA=1, Z=0, RCODE=0 */
        dns[2] = (UINT8)((dns[2] | 0x80) & 0x81);   /* QR=1, RD preserved */
        dns[3] = (UINT8)((dns[3] | 0x80) & 0x80);   /* RA=1, RCODE=0 */
        /* QDCOUNT=1 */
        dns[4] = 0; dns[5] = 1;
        /* ANCOUNT = write_count */
        dns[6] = (UINT8)(write_count >> 8);
        dns[7] = (UINT8)write_count;
        /* NSCOUNT = 0, ARCOUNT = 0 */
        dns[8] = 0; dns[9] = 0;
        dns[10] = 0; dns[11] = 0;
    }

    /* ── Append A records ── */
    {
        UINT off = q_end_off;
        for (i = 0; i < write_count; i++) {
            UINT32 ip = dns_ips[i];
            out_pkt[off++] = 0xC0;            /* name pointer */
            out_pkt[off++] = 0x0C;            /* offset 12 in DNS message */
            out_pkt[off++] = 0x00; out_pkt[off++] = 0x01;   /* TYPE=A */
            out_pkt[off++] = 0x00; out_pkt[off++] = 0x01;   /* CLASS=IN */
            out_pkt[off++] = (UINT8)(ttl >> 24);
            out_pkt[off++] = (UINT8)(ttl >> 16);
            out_pkt[off++] = (UINT8)(ttl >> 8);
            out_pkt[off++] = (UINT8)ttl;
            out_pkt[off++] = 0x00; out_pkt[off++] = 0x04;  /* RDLEN=4 */
            out_pkt[off++] = (UINT8)(ip >> 24);
            out_pkt[off++] = (UINT8)(ip >> 16);
            out_pkt[off++] = (UINT8)(ip >> 8);
            out_pkt[off++] = (UINT8)ip;
        }
    }

    /* ── IP checksum (one's complement over IP header only) ── */
    sum = 0;
    for (i = 0; i < ihl; i += 2) {
        sum += ((UINT32)out_pkt[i] << 8) | out_pkt[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    ip_cs = (UINT16)(~sum);
    out_pkt[10] = (UINT8)(ip_cs >> 8);
    out_pkt[11] = (UINT8)ip_cs;

    /* ── UDP checksum (with pseudo-header) ── */
    {
        UINT32 s2 = 0;
        UINT16 udp_len = (UINT16)(8 + dns_payload_len);
        s2 += ((UINT32)out_pkt[12] << 8) | out_pkt[13];
        s2 += ((UINT32)out_pkt[14] << 8) | out_pkt[15];
        s2 += ((UINT32)out_pkt[16] << 8) | out_pkt[17];
        s2 += ((UINT32)out_pkt[18] << 8) | out_pkt[19];
        s2 += 17;          /* protocol UDP */
        s2 += udp_len;
        for (i = l4_off; i < total_len; i += 2) {
            UINT16 w = ((UINT16)out_pkt[i] << 8)
                     | ((i + 1 < total_len) ? out_pkt[i + 1] : 0);
            s2 += w;
        }
        while (s2 >> 16) s2 = (s2 & 0xFFFF) + (s2 >> 16);
        udp_cs = (UINT16)(~s2);
        if (udp_cs == 0) udp_cs = 0xFFFF;
        out_pkt[l4_off + 6] = (UINT8)(udp_cs >> 8);
        out_pkt[l4_off + 7] = (UINT8)udp_cs;
    }

    *out_len = total_len;
    return TRUE;
}

/* ============================================================ */
/*  Start                                                       */
/* ============================================================ */

BOOL WinDivertRelayStart(const WINDIVERT_RELAY_CONFIG *cfg)
{
    char fake_str[32], real_str[32];
    char filter_out[192], filter_in[256];
    WINDIVERT_CONFIG memory_cfg;

    SetUnhandledExceptionFilter(rly_crash_filter);
    dbg_log(">>> ENTER WinDivertRelayStart");
    InterlockedExchange(&g_queue_param_set_ok_mask, 0);
    InterlockedExchange(&g_queue_param_readback_ok_mask, 0);
    {
        UINT32 qi;
        for (qi = 0; qi < 6; qi++)
            InterlockedExchange64(&g_queue_param_actual[qi], 0);
    }
    dbg_log("    cfg ptr        = %p", cfg);
    dbg_log("    sizeof(struct) = %u", (UINT)sizeof(WINDIVERT_RELAY_CONFIG));

    if (!cfg) {
        dbg_log("    cfg == NULL — return FALSE");
        return FALSE;
    }

    dbg_log("    InIfIndex        = %u", cfg->InIfIndex);
    dbg_log("    OutIfIndex       = %u", cfg->OutIfIndex);
    dbg_log("    FakeIP           = 0x%08X", cfg->FakeIP);
    dbg_log("    RealIP           = 0x%08X", cfg->RealIP);
    dbg_log("    MaxEntries       = %u", cfg->MaxEntries);
    dbg_log("    TimeoutMs        = %u", cfg->TimeoutMs);
    dbg_log("    Priority         = %d", cfg->Priority);
    dbg_log("    CpuOut           = 0x%08X", cfg->CpuOut);
    dbg_log("    CpuIn            = 0x%08X", cfg->CpuIn);
    dbg_log("    EnableTCP        = %u", cfg->EnableTCP);
    dbg_log("    EnableUDP        = %u", cfg->EnableUDP);
    dbg_log("    EnableICMP       = %u", cfg->EnableICMP);
    dbg_log("    EnableIPv6       = %u", cfg->EnableIPv6);
    dbg_log("    DecoratorEnabled = %u", cfg->DecoratorEnabled);
    dbg_log("    DnsCacheEnabled  = %u", cfg->DnsCacheEnabled);
    dbg_log("    ---- cfg read OK ----");

    if (InterlockedCompareExchange(&g_rly.Running, 1, 0) != 0) {
        dbg_log("    already running — return FALSE");
                
        return FALSE;   
    }
    dbg_log("    Running CAS ok");

    ZeroMemory(&g_rly, sizeof(g_rly));
    InitializeCriticalSection(&g_rly.NpQueueLock);
    g_rly.NpQueueLockReady = TRUE;
    g_rly.ThreadNpDequeue = NULL;
    g_rly.NpDequeueEvent = NULL;
    g_rly.NpDequeueStop = 0;
    g_rly.Running = 1;
    g_rly.Cfg     = *cfg;
    ZeroMemory(&memory_cfg, sizeof(memory_cfg));
    if (WinDivertConfigLoad(&memory_cfg)) {
        g_rly.PrefaultMemory = memory_cfg.Mt.PrefaultMemory;
        g_rly.LockMemory = memory_cfg.Mt.LockMemory;
        g_rly.ReaderThreadBoost = memory_cfg.Mt.ReaderThreadBoost;
        g_rly.PreferPerformanceCores = memory_cfg.Mt.PreferPerformanceCores;
        g_rly.ReaderAffinityMask = memory_cfg.Mt.ReaderAffinityMask;
        if (g_rly.ReaderThreadBoost)
            WinDivertDisableProcessPowerThrottling();
    } else {
        dbg_log("[MEM] WinDivertConfigLoad failed; relay memory preparation disabled error=%lu",
                (unsigned long)GetLastError());
    }

    /* Initialize the DNS-cache bridge explicitly. DnsMuxCoreInit owns the
     * shared cache/resolver; this bridge only gates cache lookups and response
     * learning, and must be initialized for WinDivertDnsLookupAndBuildReply
     * and WinDivertDnsInsertResponse to do anything. */
    {
        WINDIVERT_DNS_CONFIG dns_cfg;
        ZeroMemory(&dns_cfg, sizeof(dns_cfg));
        dns_cfg.Enabled        = g_rly.Cfg.DnsCacheEnabled;
        dns_cfg.MaxEntries     = g_rly.Cfg.DnsCacheMaxEntries;
        dns_cfg.DefaultTtlSecs = g_rly.Cfg.DnsCacheDefaultTtlSecs;
        dns_cfg.CacheDelayMs   = g_rly.Cfg.DnsCacheDelayMs;
        if (!WinDivertDnsInit(&dns_cfg))
            RLY_LOG(RLY_LOG_ERROR, "[DNS-CACHE] bridge init failed");
        else
            RLY_LOG(RLY_LOG_INFO, "[DNS-CACHE] bridge initialized enabled=%u",
                    dns_cfg.Enabled);
    }

    /* ─────────────────────────────────────────────────────────────
     * Issue 1 / 13 — connect WINDIVERT_RELAY_CONFIG::LogLevel to the
     * module-global g_rly_log_level. Previously this line redeclared a
     * NEW local static variable of the same name, which shadowed the
     * file-scope one. As a result RLY_LOG(...) always used the default
     * INFO level and the user's configured LogLevel never took effect.
     * ───────────────────────────────────────────────────────────── */
    {
        LONG cfg_level = (LONG)g_rly.Cfg.LogLevel;
        if (cfg_level < RLY_LOG_OFF)   cfg_level = RLY_LOG_OFF;
        if (cfg_level > RLY_LOG_TRACE) cfg_level = RLY_LOG_TRACE;
        InterlockedExchange(&g_rly_log_level, cfg_level);
    }

    RLY_LOG(RLY_LOG_INFO, "    ZeroMemory + Cfg copy OK, log_level=%ld",
            (long)g_rly_log_level);

    if (g_rly.Cfg.MaxEntries == 0) g_rly.Cfg.MaxEntries = RLY_HASH_SIZE;
    if (g_rly.Cfg.Priority   == 0) g_rly.Cfg.Priority   = 1000;
    if (g_rly.Cfg.TimeoutMs  == 0) g_rly.Cfg.TimeoutMs  = 30000;
    g_rly.HandleOut = INVALID_HANDLE_VALUE;
    g_rly.HandleIn  = INVALID_HANDLE_VALUE;
    dbg_log("    defaults OK");
        
            /* ★ Engine init */
    OutputDebugStringA("[Relay] Initializing engine...\n");
    WeInit(NULL);
    if (WeIsEnabled()) {
        OutputDebugStringA("[Relay] Engine enabled\n");
        char dump[1024];
        WeDumpConfig(dump, sizeof(dump));
        OutputDebugStringA(dump);
    } else {
        OutputDebugStringA("[Relay] Engine disabled — using defaults\n");
    }

    /* ★ QoS Engine init */
    OutputDebugStringA("[Relay] Initializing QoS engine...\n");
    {
        char qos_cfg[MAX_PATH];
        char dll_dir[MAX_PATH];
        qos_cfg[0] = '\0';

        if (WinDivertConfigGetDllDir(dll_dir, sizeof(dll_dir))) {
            _snprintf_s(qos_cfg, sizeof(qos_cfg), _TRUNCATE,
                        "%s\\PacketConfig\\qos_rules.ini", dll_dir);
        }

        if (!WqeInit(qos_cfg[0] ? qos_cfg : "PacketConfig\\qos_rules.ini")) {
            dbg_log("    QoS init FAILED — continuing without QoS");
            OutputDebugStringA("[Relay] QoS disabled\n");
        } else {
            dbg_log("    QoS init OK (config=%s)", qos_cfg);
            OutputDebugStringA("[Relay] QoS enabled\n");
        }
    }

    /* RCH lifecycle is retained for compatibility/accounting only.
     * Packet admission is owned by WdShouldAllow above; deliberately do
     * not call RchShouldForward from RelayProcessHook, because its
     * duplicate rate/loop filters must not veto relay egress. */
    if (!RchInit()) {
        dbg_log("    RchInit FAILED — relay will not dedup/rate-limit");
    } else {
        dbg_log("    RchInit OK (control hub online)");
    }

    /* ★ Dispatcher init */
    WdDispatchInit();
    OutputDebugStringA("[Relay] Dispatcher initialized\n");

    /* QoS is initialized once above; do not repeat lifecycle/config work here. */

    dbg_log("    calling rly_table_init(%u)...", g_rly.Cfg.MaxEntries);
    if (!rly_table_init(g_rly.Cfg.MaxEntries)) {
        dbg_log("    rly_table_init FAILED");
        g_rly.Running = 0;
        return FALSE;
        
    }
    dbg_log("    rly_table_init OK");

    /*
     * Optional Npcap mirror.
     * Disabled by default; explicitly enable it in PacketConfig\\mirror.ini.
     * Keep exactly one startup owner to avoid duplicate mirror workers.
     */
    {
        char mirror_cfg[MAX_PATH * 2];
        char dll_dir[MAX_PATH];
        UINT32 mirror_if = 0;
        BOOL mirror_enabled = FALSE;

        mirror_cfg[0] = '\0';
        if (WinDivertConfigGetDllDir(dll_dir, sizeof(dll_dir))) {
            _snprintf_s(mirror_cfg, sizeof(mirror_cfg), _TRUNCATE,
                        "%s\\PacketConfig\\mirror.ini", dll_dir);
        } else {
            _snprintf_s(mirror_cfg, sizeof(mirror_cfg), _TRUNCATE,
                        "PacketConfig\\mirror.ini");
        }

        mirror_enabled = GetPrivateProfileIntA(
            "Mirror", "Enabled", 0, mirror_cfg) != 0;

        if (!mirror_enabled) {
            dbg_log("    Npcap mirror disabled by config (default)");
        } else {
            mirror_if = (UINT32)GetPrivateProfileIntA(
                "Mirror", "InterfaceIndex", 0, mirror_cfg);
            if (mirror_if == 0) mirror_if = g_rly.Cfg.OutIfIndex;
            if (mirror_if == 0) mirror_if = WdxGetPrimaryIfIndex();

            if (mirror_if != 0) {
                if (WinDivertStartNpcapMirror(mirror_if)) {
                    dbg_log("    Npcap mirror started on ifIndex=%u (config=%s)",
                            mirror_if, mirror_cfg);
                } else {
                    dbg_log("    Npcap mirror failed to start on ifIndex=%u",
                            mirror_if);
                }
            } else {
                dbg_log("    Npcap mirror enabled but no interface is available");
            }
        }
    }

    /* ★ DnsMux جدید */
    dbg_log("    calling DnsMuxCoreInit...");
    {
        char mux_path[MAX_PATH * 2];
        char dll_dir[MAX_PATH];
        mux_path[0] = '\0';
        if (WinDivertConfigGetDllDir(dll_dir, sizeof(dll_dir))) {
            _snprintf_s(mux_path, sizeof(mux_path), _TRUNCATE,
                        "%s\\PacketConfig\\dns_mux.ini", dll_dir);
        }
        if (DnsMuxCoreInit(mux_path[0] ? mux_path : NULL)) {
            dbg_log("    DnsMuxCoreInit OK");
        } else {
            dbg_log("    DnsMuxCoreInit FAILED");
        }
    }
    /* Optional DNS cache warm-up is asynchronous; worker failure is fail-open. */
    if (!rly_dns_async_start())
        dbg_log("[DNS-ASYNC] worker unavailable; DNS queries will pass upstream");

    /* ★★ REMOVED: CAKE init — CAKE in NP layer now */

    dbg_log("    calling rly_ip_to_str...");
    rly_ip_to_str(g_rly.Cfg.FakeIP, fake_str, sizeof(fake_str));
    rly_ip_to_str(g_rly.Cfg.RealIP, real_str, sizeof(real_str));
    dbg_log("    fake=%s real=%s", fake_str, real_str);

    _snprintf_s(filter_out, sizeof(filter_out), _TRUNCATE,
                "ip.SrcAddr == %s",
                fake_str);

    _snprintf_s(filter_in, sizeof(filter_in), _TRUNCATE,
                "inbound and ip.DstAddr == %s and ip.SrcAddr != %s",
                real_str, fake_str);

    dbg_log("    filter_out = %s", filter_out);
    dbg_log("    filter_in  = %s", filter_in);

    dbg_log("    calling WinDivertMtInit...");
    /* ─────────────────────────────────────────────────────────────
     * Issue 13 — WinDivertMtInit() can fail (it returns FALSE if
     * MT runtime cannot be initialised). Previously the return value
     * was discarded and the relay proceeded with a dead MT handle,
     * then crashed when WinDivertMtOpen was called next.
     * ───────────────────────────────────────────────────────────── */
    if (!WinDivertMtInit()) {
        dbg_log("    WinDivertMtInit FAILED — aborting relay start");
        goto fail;
    }
    WinDivertMtSetProcessHook(RelayProcessHook, &g_rly);
    WinDivertSetPolicyBypass(TRUE);
    dbg_log("    WinDivertMtInit OK");

    dbg_log("    calling WinDivertOpen(OUT)...");
    g_rly.HandleOut = WinDivertMtOpen(filter_out,
                                       WINDIVERT_LAYER_NETWORK_FORWARD,
                                       (INT16)g_rly.Cfg.Priority, 0);
    dbg_log("    WinDivertOpen OUT returned %p", g_rly.HandleOut);
    if (g_rly.HandleOut == INVALID_HANDLE_VALUE) {
        dbg_log("    OUT open FAILED err=%lu", GetLastError());
        goto fail;
    }

    g_rly.NpDequeueEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_rly.NpDequeueEvent) {
        dbg_log("    NP dequeue wake event creation FAILED err=%lu; worker will use fallback polling", GetLastError());
    }
    g_rly.ThreadNpDequeue = CreateThread(NULL, 0, rly_thread_np_dequeue,
                                         NULL, 0, &g_rly.ThreadNpDequeueId);
    if (!g_rly.ThreadNpDequeue) {
        dbg_log("    NP dequeue worker creation FAILED err=%lu", GetLastError());
        goto fail;
    }
    WinDivertNpSetDequeueEnabled(TRUE);
    WinDivertNpSetQueueConsumerEnabled(TRUE);
    dbg_log("    NP dequeue/reinject consumer enabled");

    /* ─────────────────────────────────────────────────────────────
     * Start the NP housekeeping/ACK worker. GameBubble deadline
     * maintenance is started separately below; the two workers share
     * the NP lifecycle guard but never share packet-handle ownership.
     * ───────────────────────────────────────────────────────────── */
    g_rly.NpTickAckStop = 0;
    g_rly.ThreadNpTickAck = CreateThread(NULL, 0, rly_thread_np_tick_ack,
                                          NULL, 0, &g_rly.ThreadNpTickAckId);
    if (!g_rly.ThreadNpTickAck) {
        dbg_log("    NP tick/ACK worker creation FAILED err=%lu", GetLastError());
        goto fail;
    }
    if (g_rly.ReaderThreadBoost)
        WinDivertDisableThreadPowerThrottling(g_rly.ThreadNpTickAck);
    if (g_rly.PreferPerformanceCores)
        WinDivertApplyPerformanceCpuSets(g_rly.ThreadNpTickAck);
    dbg_log("    NP tick/ACK worker started");

    /* GameBubble deadline maintenance has an independent 1ms cadence so
     * general NP housekeeping and ACK draining cannot delay its wakeups. */
    g_rly.GameBubbleTickStop = 0;
    g_rly.ThreadGameBubbleTick = CreateThread(NULL, 0,
        rly_thread_gamebubble_tick, NULL, 0, &g_rly.ThreadGameBubbleTickId);
    if (!g_rly.ThreadGameBubbleTick) {
        dbg_log("    GameBubble tick worker creation FAILED err=%lu", GetLastError());
        goto fail;
    }
    if (g_rly.ReaderThreadBoost)
        WinDivertDisableThreadPowerThrottling(g_rly.ThreadGameBubbleTick);
    if (g_rly.PreferPerformanceCores)
        WinDivertApplyPerformanceCpuSets(g_rly.ThreadGameBubbleTick);
    dbg_log("    GameBubble tick worker started");

    /* ─────────────────────────────────────────────────────────────
     * Issue 0 — XDP Fast Path intentionally disabled on Windows.
     * WinDivertDetachFastPath is a no-op stub that always returns
     * TRUE; calling it produces misleading "OK" log lines. We keep
     * the stub exported for ABI compatibility but the relay no
     * longer invokes it. WinDivert remains the sole packet-path
     * owner on the OUT direction.
     * ─────────────────────────────────────────────────────────────
     * dbg_log("    calling WinDivertDetachFastPath(OUT)...");
     * WinDivertDetachFastPath(g_rly.HandleOut);
     * dbg_log("    DetachFastPath OUT OK");
     * ──────────────────────────────────────────────────────────── */

    rly_set_queue_param(g_rly.HandleOut, "OUT",
                        WINDIVERT_PARAM_QUEUE_LENGTH, RLY_QUEUE_LEN, 0, 1);
    rly_set_queue_param(g_rly.HandleOut, "OUT",
                        WINDIVERT_PARAM_QUEUE_TIME, RLY_QUEUE_TIME_MS, 1, 2);
    rly_set_queue_param(g_rly.HandleOut, "OUT",
                        WINDIVERT_PARAM_QUEUE_SIZE, RLY_QUEUE_SIZE_B, 2, 4);

    /* XDP intentionally disabled for the Relay path. */
    dbg_log("    [XDP-OUT] disabled — WinDivert remains the packet-path owner");

    dbg_log("    calling WinDivertOpen(IN)...");
    g_rly.HandleIn = WinDivertOpen(filter_in,
                                    WINDIVERT_LAYER_NETWORK,
                                    (INT16)(g_rly.Cfg.Priority + 1), 0);
    dbg_log("    WinDivertOpen IN returned %p", g_rly.HandleIn);
    if (g_rly.HandleIn == INVALID_HANDLE_VALUE) {
        dbg_log("    IN open FAILED err=%lu", GetLastError());
        goto fail;
    }

    /* Issue 0 — DetachFastPath stub intentionally not called (see OUT above). */
    dbg_log("    DetachFastPath IN skipped (XDP disabled)");

    rly_set_queue_param(g_rly.HandleIn, "IN",
                        WINDIVERT_PARAM_QUEUE_LENGTH, RLY_QUEUE_LEN, 3, 8);
    rly_set_queue_param(g_rly.HandleIn, "IN",
                        WINDIVERT_PARAM_QUEUE_TIME, RLY_QUEUE_TIME_MS, 4, 16);
    rly_set_queue_param(g_rly.HandleIn, "IN",
                        WINDIVERT_PARAM_QUEUE_SIZE, RLY_QUEUE_SIZE_B, 5, 32);

    /* XDP intentionally disabled for the Relay path. */
    dbg_log("    [XDP-IN] disabled — WinDivert remains the packet-path owner");

    /* ─────────────────────────────────────────────────────────────
     * Issue 0 — eBPF intentionally disabled on Windows.
     * The "relay.ebpf" eBPF program was loaded on relay start even
     * though eBPF is intentionally disabled in engine_config.ini.
     * We keep the eBPF verifier/runtime source files intact, but
     * the relay no longer calls into them. g_rly.EbpfProgramId
     * stays 0 so the unload path in WinDivertRelayStop is also dead.
     * ─────────────────────────────────────────────────────────────
     * dbg_log("    eBPF load...");
     * {
     *     INT64 pid = 0;
     *     if (WinDivertPlus_EbpfLoadProgram("relay.ebpf", &pid)) {
     *         WinDivertPlus_EbpfAttach(pid);
     *         g_rly.EbpfProgramId = pid;
     *         dbg_log("    eBPF loaded pid=%lld", pid);
     *     } else {
     *         dbg_log("    eBPF not loaded (ok)");
     *     }
     * }
     * ──────────────────────────────────────────────────────────── */
    dbg_log("    eBPF disabled on Windows (relay path)");

    dbg_log("    creating threads...");
    /* MT owns only HandleOut. HandleIn is a separate WinDivert handle
     * and remains exclusively consumed by rly_thread_in below. */
    g_rly.ThreadOut = NULL;
    dbg_log("    ThreadOut disabled (MT handles OUT recv)");

    g_rly.ThreadIn = CreateThread(NULL, 0, rly_thread_in, NULL, 0, &g_rly.ThreadInId);
    dbg_log("    ThreadIn = %p", g_rly.ThreadIn);
    if (!g_rly.ThreadIn) {
        dbg_log("    IN thread creation FAILED err=%lu", GetLastError());
        goto fail;
    }
    if (g_rly.ReaderThreadBoost)
        WinDivertDisableThreadPowerThrottling(g_rly.ThreadIn);
    if (g_rly.PreferPerformanceCores)
        WinDivertApplyPerformanceCpuSets(g_rly.ThreadIn);
    if (g_rly.ReaderAffinityMask != 0)
        WinDivertApplyReaderAffinity(g_rly.ThreadIn,
            g_rly.ReaderAffinityMask, "Relay IN spin reader");

    g_rly.ThreadWatchdog = CreateThread(NULL, 0, rly_thread_watchdog, NULL, 0, &g_rly.ThreadWatchdogId);
    dbg_log("    ThreadWatchdog = %p", g_rly.ThreadWatchdog);
    if (!g_rly.ThreadWatchdog) {
        dbg_log("    watchdog thread creation FAILED err=%lu", GetLastError());
        goto fail;
    }

    dbg_log("<<< EXIT WinDivertRelayStart SUCCESS");
    return TRUE;

fail:
    dbg_log("!!! FAIL path — calling WinDivertRelayStop");
    WinDivertRelayStop();
    dbg_log("!!! WinDivertRelayStop done");
    return FALSE;
}


/* Capture-time GameBubble observer before QoS. It has no packet-action
 * return value and cannot affect QoS classification, queueing or ownership. */
static BOOL rly_np_observe_gamebubble_capture(
    const UINT8 *pkt, UINT len, const WINDIVERT_ADDRESS *addr, BOOL pre_nat)
{
    if (!pkt || len == 0 || !addr ||
        !WinDivertNpIsEnabled() || addr->Timestamp == 0)
        return FALSE;
    return WinDivertNpObserveGameBubbleCaptureAt(
        pkt, len, addr->Outbound ? 0u : 1u,
        g_rly.Cfg.FakeIP, g_rly.Cfg.RealIP, addr->Timestamp, pre_nat);
}

/* Public observer entry for MT's receive thread. TRUE means the capture
 * observer accepted this packet as a known GameBubble flow and updated its
 * model before MT chooses a queue lane. */
BOOL WinDivertRelayObserveGameBubbleCapturePreNat(
    const UINT8 *pkt, UINT len, const WINDIVERT_ADDRESS *addr)
{
    return rly_np_observe_gamebubble_capture(pkt, len, addr, TRUE);
}

/* One Relay-owned NP decision point for both NAT-rewritten directions.
 * CAKE and every other NP submodule remain inside NP Core; Relay only
 * translates the shared action contract into exactly one packet owner:
 * caller (FORWARD/MODIFY/FAST_PATH), drop, or NP dequeue/reinject (QUEUED).
 * If the metadata table is full, context 0 prevents CAKE ownership while
 * non-queue NP policies still run; never silently skip NP in that case. */
static WDNP_PACKET_ACTION rly_np_process_packet(
    UINT8 *pkt, UINT len, WINDIVERT_ADDRESS *addr, HANDLE wd_handle)
{
    UINT64 token;
    WDNP_PACKET_ACTION action;

    if (!pkt || len == 0 || !addr || wd_handle == INVALID_HANDLE_VALUE)
        return WDNP_ACTION_FORWARD;
    if (!WinDivertNpIsEnabled())
        return WDNP_ACTION_FORWARD;

    token = rly_np_track_begin(wd_handle, addr);
    /* Capture metadata is authoritative after Relay/NAT: OUT=TX, IN=RX. */
    /* Preserve the original WinDivert capture clock across QoS-deferred
     * delivery. NP converts this QPC tick value to its WdnpNowUs domain;
     * QoS queue timing therefore cannot masquerade as packet-arrival jitter. */
    action = WinDivertNpProcessL3DirMappedAt(
        pkt, len, token, addr->Outbound ? 0u : 1u,
        g_rly.Cfg.FakeIP, g_rly.Cfg.RealIP, addr->Timestamp);

    if (action == WDNP_ACTION_QUEUED) {
        if (token != 0) {
            /* Register ownership before returning DROP to MT. The dequeue
             * worker uses this opaque cookie to restore handle + address. */
            rly_np_track_finish(token, pkt, len, TRUE);
            if (g_rly.NpDequeueEvent && !SetEvent(g_rly.NpDequeueEvent)) {
                RLY_LOG(RLY_LOG_ERROR, "[NP-QUEUE] failed to signal dequeue worker err=%lu", GetLastError());
            }
            return WDNP_ACTION_QUEUED;
        }

        /* No metadata slot means no safe reinjection route. Do not let the
         * caller send a packet whose NP copy may already be queued. */
        if (addr->Outbound)
            InterlockedIncrement64(&g_rly.OutDropped);
        else
            InterlockedIncrement64(&g_rly.InDropped);
        RLY_LOG(RLY_LOG_ERROR,
                "[NP] CAKE requested queue ownership without a Relay context; dropped len=%u outbound=%u",
                len, addr->Outbound ? 1u : 0u);
        return WDNP_ACTION_DROP;
    }

    if (token != 0)
        rly_np_track_finish(token, pkt, len, FALSE);

    if (action == WDNP_ACTION_DROP) {
        if (addr->Outbound)
            InterlockedIncrement64(&g_rly.OutDropped);
        else
            InterlockedIncrement64(&g_rly.InDropped);
        if (!addr->Outbound) WdxControlHook(1, pkt, len);
        return WDNP_ACTION_DROP;
    }
    if (action == WDNP_ACTION_MODIFY)
        WdxControlHook(2, pkt, len);
    else if (!addr->Outbound)
        WdxControlHook(0, pkt, len);

    return action;
}

/* Scheduler-deferred QoS packets must pass through NP/CAKE before their
 * final WinDivertSend. A QUEUED NP result means NP has copied and assumed
 * ownership; DROP is also a handled terminal policy result. */
BOOL WinDivertRelaySendQueuedPacket(HANDLE wd, const void *pkt,
                                    UINT len, UINT *wlen,
                                    WINDIVERT_ADDRESS *addr, void *user)
{
    WDNP_PACKET_ACTION np;
    (void)user;
    if (wlen) *wlen = 0;
    if (!pkt || len == 0 || !addr ||
        !wd || wd == INVALID_HANDLE_VALUE)
        return FALSE;

    np = rly_np_process_packet((UINT8 *)pkt, len, addr, wd);
    if (np == WDNP_ACTION_DROP || np == WDNP_ACTION_QUEUED)
        return TRUE;

    return WinDivertSend(wd, pkt, len, wlen, addr);
}

static WDMT_HOOK_RESULT RelayProcessHook(
    UINT8             *pkt,
    UINT               len,
    WINDIVERT_ADDRESS *addr,
    HANDLE             wd_handle,
    void              *user_data)
{
    RLY_PARSED p;
    (void)wd_handle;
    (void)user_data;

    /* MT is opened only for OUT. IN is exclusively received by rly_thread_in. */
    if (!addr || !addr->Outbound)
        return WDMT_HOOK_PASS;

    if (!rly_parse(pkt, len, &p))
        return WDMT_HOOK_PASS;

    WdxControlHook(0, pkt, len);

    /* NP runs after NAT rewrite and before QoS. A CAKE-owned packet therefore
     * carries its final wire address and is reinjected once without re-running
     * RelayProcessHook or making a second NP decision. */

    /* ═══ ۲. Dispatcher ═══ */
    if (WeIsEnabled()) {
        if (!WdShouldAllow(pkt, len, addr->Outbound ? TRUE : FALSE))
            return WDMT_HOOK_DROP;
    }

    /* ═══ ۳. Relay ═══ */
    {
        /* OUT: client → internet */
        if (p.SrcIP != g_rly.Cfg.FakeIP)
            return WDMT_HOOK_PASS;

        /* ★ multicast/broadcast نیازی به NAT/WG ندارن */
        if ((p.DstIP & 0xF0000000) == 0xE0000000 || p.DstIP == 0xFFFFFFFFu)
            return WDMT_HOOK_PASS;

        if (!rly_proto_enabled(p.Proto))
            return WDMT_HOOK_PASS;



        /* ★ Route evaluation — فقط BLOCK */
        {
            UINT32 route_dns = 0xFFFFFFFF;
            DNSMUX_ROUTE_ACTION act = DnsMuxEvaluateRoute(
                p.SrcIP, p.DstIP, p.SrcPort, p.DstPort, p.Proto,
                &route_dns);

            if (act == ROUTE_BLOCK) {
                InterlockedIncrement64(&g_rly.OutDropped);
                return WDMT_HOOK_DROP;
            }
        }

        /* ─────────────────────────────────────────────────────────────
         * Issue 8 — DPI fragmentation was previously called here, BEFORE
         * rly_rewrite_src (the NAT step). That meant fragments carried
         * src=FakeIP instead of src=RealIP, so they did not match the
         * NAT table and never saw QoS/NP shaping. The call is now
         * moved to AFTER rly_rewrite_src so fragments use the real
         * source IP and go through the same NP/QoS path as the rest
         * of the OUT traffic.
         * ───────────────────────────────────────────────────────────── */

        /* ★ Whitelist invalidation */
        if (DnsMuxIsIpWhitelisted(p.DstIP) ||
            DnsMuxIsPortWhitelisted(p.DstPort)) {
            DnsMuxInvalidateByIp(p.DstIP);
        }

        /* DNS cache is the first reply path. It is cache-only: on a
         * miss it returns FALSE immediately, then the explicit mux resolver
         * below gets exactly one attempt. A successful cache send returns
         * DROP here so neither mux nor the upstream path sees this query. */
        if (p.Proto == 17 && p.DstPort == 53 && g_rly.Cfg.DnsCacheEnabled) {
            UINT8 reply[2048];
            UINT  reply_len = 0;

            if (WinDivertDnsLookupAndBuildReply(pkt, len, reply,
                                                 sizeof(reply), &reply_len)) {
                /* Issue 5/7: بسته‌ی کامل رو با WinDivertSend بفرست و
                 * بسته‌ی اصلی رو DROP کن. قبلاً CopyMemory به pkt و
                 * MODIFY برمی‌گشت ولی طول reply همیشه بزرگ‌تر از len
                 * بود (query + answerها) پس شرط reply_len <= len همیشه
                 * FALSE می‌شد و cache هیچ‌وقت جواب نمی‌داد. */
                WINDIVERT_ADDRESS raddr = *addr;
                raddr.Outbound         = 0;
                raddr.Inbound          = 1;
                raddr.Network.IfIdx    = g_rly.Cfg.InIfIndex;
                raddr.Network.SubIfIdx = 0;

                UINT wlen = 0;
                if (WinDivertSend(wd_handle, reply, reply_len,
                                    &wlen, &raddr)) {
                    RLY_LOG(RLY_LOG_VERBOSE,
                            "[DNS-CACHE] served reply len=%u", reply_len);
                    return WDMT_HOOK_DROP;
                } else {
                    InterlockedIncrement64(&g_rly.OutSendFailCount);
                    RLY_LOG(RLY_LOG_ERROR,
                            "[DNS-CACHE] WinDivertSend reply failed len=%u err=%lu",
                            reply_len, GetLastError());
                    /* Do not attempt a second local reply; continue normal
                     * NAT/upstream forwarding with the original query. */
                    goto dns_mux_done;
                }
            }
            /* Cache miss → try DNS-Mux once; if that fails, use upstream. */
        }


        /* DNS-Mux cache miss: enqueue a bounded cache-warm task. The original
         * query continues through normal upstream/NAT forwarding immediately.
         * The packet hook never calls the resolver or injects a second reply. */
        if (p.Proto == 17 && p.DstPort == 53 &&
            DnsMuxCoreIsReady()) {
            char qdomain[DNSMUX_DOMAIN_MAX];
            UINT16 qtype = 0;
            if (DnsMuxParseQuery(pkt + p.Ihl + 8,
                                  len - p.Ihl - 8,
                                  qdomain, sizeof(qdomain),
                                  &qtype) &&
                qtype == 1 /* A */) {
                if (!rly_dns_async_enqueue(qdomain)) {
                    RLY_LOG(RLY_LOG_TRACE,
                            "[DNS-ASYNC] queue unavailable/full for %s; forwarding original query",
                            qdomain);
                }
            }
        }

        dns_mux_done:
        /* Register only queries that reached the upstream-forwarding path.
         * The packet still carries the original client source/port and is
         * about to be NAT-rewritten to RealIP. */
        if (p.Proto == 17 && p.DstPort == 53 && g_rly.Cfg.DnsCacheEnabled) {
            if (!WinDivertDnsTrackQuery(pkt, len, g_rly.Cfg.RealIP)) {
                RLY_LOG(RLY_LOG_TRACE,
                        "[DNS-CACHE] pending-query slot/validation unavailable; response will not be cached");
            }
        }

        /* ─── CAKE ─── */
        /* ★★ REMOVED: CAKE in NP layer now (windivert_np_cake.c) */

        /* ─── NAT relay (NIC1) ─── */
        {
            RLY_KEY key;
            key.SrcIP   = p.SrcIP;
            key.DstIP   = p.DstIP;
            key.SrcPort = p.SrcPort;
            key.DstPort = p.DstPort;
            key.Proto   = p.Proto;
            rly_table_put(&key, rly_now_ms());
            rly_ipset_add(p.DstIP);
        }
                
        /* ★ FIX: صریحاً OutIfIndex (13) */
        addr->Network.IfIdx    = g_rly.Cfg.OutIfIndex;
                
        rly_rewrite_src(pkt, &p, g_rly.Cfg.RealIP);

        /* ★ FIX: صریحاً OutIfIndex (13) */
        addr->Network.IfIdx    = g_rly.Cfg.OutIfIndex;
        addr->Network.SubIfIdx = 0;
        addr->Outbound         = 1;
        addr->Inbound          = 0;

        /* ─────────────────────────────────────────────────────────────
         * Issue 8 — DPI Fragmentation, now placed AFTER NAT so the
         * fragments leave with src=RealIP and have their own NAT
         * table entries (created above by rly_table_put). Fragment
         * synthesis itself is also fixed in resolver.c (proper IP
         * checksum, fragment offset for the 2nd fragment, and
         * FragmentEnabled check). The relay still drops the original
         * packet when fragmentation succeeds; the two fragments are
         * sent directly by DnsMuxResolverFragment via WinDivertSend.
         *
         * Note: fragments bypass the QoS/NP path below because
         * they are injected directly. If you need them to also go
         * through CAKE shaping, route them through bridge_send_desc
         * instead of WinDivertSend. For now, fragment-synthesized
         * packets are treated as latency-critical game traffic and
         * bypass the shaper (same behaviour as the original code).
         * ───────────────────────────────────────────────────────────── */
        if (g_rly.Cfg.EnableTCP && p.Proto == 6) {
            if (DnsMuxFragmentPacket(pkt, len, addr, wd_handle)) {
                return WDMT_HOOK_DROP;
            }
        }

        /* ─────────────────────────────────────────────────────────────
         * Issue 1 — per-packet hot-path log was at INFO level. With
         * default LogLevel=INFO this flooded the log with one [NAT-OUT]
         * entry per outbound packet (each entry grabbed a global lock
         * and called fflush). Demote to VERBOSE so it only fires when
         * the user opts into RLY_LOG_VERBOSE / RLY_LOG_TRACE.
         * ───────────────────────────────────────────────────────────── */
        RLY_LOG(RLY_LOG_VERBOSE,
                "[NAT-OUT] forced ifidx=%u dst=0x%08X",
                addr->Network.IfIdx, p.DstIP);


        /* ★ QoS (فقط OUT) + NP — rewritten for issues 3/4/5/9 */
        {
            UINT  qos_len   = len;
            UINT  qos_copies = 1;
            WQE_RESULT qrc;
            /* RCH remains initialized for accounting/loop observations.
             * It must not veto this game packet before QoS has evaluated it. */

            /* OUT capture observation is owned by the MT Reader before lane
             * enqueue. Do not sample again in this post-lane Relay hook. */
            qrc = WqeProcessBridge(pkt, &qos_len, addr, wd_handle,
                                    TRUE, &qos_copies);

            /* This is a game-traffic egress path: policy may classify and
             * schedule, but it must not multiply one original datagram into
             * several wire sends. Preserve the existing config/schema; enforce
             * one final egress copy at the ownership boundary. */
            if (qos_copies > 1)
                qos_copies = 1;

            /* Ownership contract:
             * - DROP: packet is terminal and must not reach MT egress.
             * - QUEUED: QoS owns the deferred packet; MT must not reinject
             *   the original.
             * - PASS/MODIFIED/REDIRECT/MULTI: caller still owns the one
             *   original egress. MULTI is intentionally clamped to one copy
             *   below; REDIRECT must be allowed to preserve the chosen path.
             * - Unknown result: fail closed rather than risk a second send. */
            if (qrc == WQE_RESULT_DROP) {
                InterlockedIncrement64(&g_rly.OutDropped);
                return WDMT_HOOK_DROP;
            }
            if (qrc == WQE_RESULT_QUEUED)
                return WDMT_HOOK_DROP;
            if (qrc != WQE_RESULT_PASS &&
                qrc != WQE_RESULT_MODIFIED &&
                qrc != WQE_RESULT_REDIRECT &&
                qrc != WQE_RESULT_MULTI) {
                InterlockedIncrement64(&g_rly.OutDropped);
                RLY_LOG(RLY_LOG_ERROR,
                        "[OUT] unknown QoS result=%d; blocking ambiguous ownership",
                        (int)qrc);
                return WDMT_HOOK_DROP;
            }

            /* QoS owns classification/queueing first. Only packets that
             * remain in the immediate path enter NP here; packets queued
             * by QoS enter NP/CAKE from WinDivertRelaySendQueuedPacket. */
            {
                WDNP_PACKET_ACTION np =
                    rly_np_process_packet(pkt, qos_len, addr, wd_handle);
                if (np == WDNP_ACTION_DROP || np == WDNP_ACTION_QUEUED)
                    return WDMT_HOOK_DROP;
            }

            /* ─────────────────────────────────────────────────────────
             * Issue 3 — QoS may have QUEUED the packet (delay/jitter
             * or scheduler). The delay-queue takes its own copy and
             * ships it later via bridge_send_desc. The QoS duplicate
             * copies are also issued by the engine directly via
             * bridge_send_desc (out_copies > 1 case below). To avoid
             * MT also injecting the original with the (possibly)
             * wrong length, we DROP here so MT does not send. The
             * deferred copies will be sent by QoS itself.
             * ─────────────────────────────────────────────────────── */
            if (qrc == WQE_RESULT_QUEUED)
                return WDMT_HOOK_DROP;

            /* ─────────────────────────────────────────────────────────
             * Issue 5 — packet length is by-value in the hook ABI.
             * If QoS modified the length (qos_len != len), MT would
             * still send the original length because it cannot see
             * the local len update. When the length differs, we send
             * the (already-modified) buffer ourselves with the new
             * length and tell MT to DROP the stale original. For the
             * duplicate-copy case (qos_copies > 1) we also send each
             * extra copy with the (possibly) new length here.
             * ─────────────────────────────────────────────────────── */
            if (qos_len != len) {
                /* Send the modified-length packet ourselves. */
                UINT wlen0 = 0;
                if (!WinDivertSend(wd_handle, pkt, qos_len, &wlen0, addr)) {
                    InterlockedIncrement64(&g_rly.OutSendFailCount);
                    RLY_LOG(RLY_LOG_ERROR,
                            "[OUT] WinDivertSend(qos_len=%u) failed err=%lu",
                            qos_len, GetLastError());
                } else {
                    InterlockedIncrement64(&g_rly.OutRewritten);
                    InterlockedExchangeAdd64(&g_rly.BytesOut, qos_len);
                }

                /* Extra duplicates use the same new length. */
                for (UINT c = 1; c < qos_copies; c++) {
                    UINT wlen = 0;
                    WinDivertSend(wd_handle, pkt, qos_len, &wlen, addr);
                }

                /* MT must NOT inject the original (stale len). */
                return WDMT_HOOK_DROP;
            }

            /* Length unchanged — let MT inject the modified packet.
             * Duplicates still need to be sent by us (MT only injects
             * one copy). */
            for (UINT c = 1; c < qos_copies; c++) {
                UINT wlen = 0;
                WinDivertSend(wd_handle, pkt, len, &wlen, addr);
            }
        }

        InterlockedIncrement64(&g_rly.OutRewritten);
        InterlockedExchangeAdd64(&g_rly.BytesOut, len);
        return WDMT_HOOK_MODIFY;
    }

}
/* Classify an MT-captured OUT packet against GameBubble's post-NAT
 * canonical tuple. MT sees FakeIP before RelayProcessHook rewrites it to
 * RealIP; the remote endpoint and transport ports are unchanged. */
BOOL WinDivertRelayIsGameBubbleOutboundPacket(const UINT8 *pkt, UINT len)
{
    RLY_PARSED parsed;
    WDNP_FLOW_KEY key;

    if (!pkt || !rly_parse(pkt, len, &parsed))
        return FALSE;
    if ((parsed.Proto != 6 && parsed.Proto != 17) ||
        parsed.SrcIP != g_rly.Cfg.FakeIP)
        return FALSE;

    ZeroMemory(&key, sizeof(key));
    key.SrcIP[0] = g_rly.Cfg.RealIP;
    key.DstIP[0] = parsed.DstIP;
    key.SrcPort = parsed.SrcPort;
    key.DstPort = parsed.DstPort;
    key.Protocol = parsed.Proto;
    key.Family = 4;
    return WinDivertNpGameBubbleContainsFlowKey(&key);
}

/* ============================================================ */
/*  Stop                                                        */
/* ============================================================ */

VOID WinDivertRelayStop(VOID)
{
    RLY_LOG(RLY_LOG_INFO, ">>> ENTER WinDivertRelayStop");

    if (!g_rly.Running) {
        RLY_LOG(RLY_LOG_INFO, "    not running — return");
        return;
    }
    InterlockedExchange(&g_rly.Stop, 1);

    /* FIX: tear down the Control Hub tables. RchShutdown is the
     * counterpart to the RchInit() we added in WinDivertRelayStart.
     * Calling it here releases the dedup/rate-limit/loop state and
     * lets any per-flow memory drain before the rest of the relay
     * comes down. It is safe to call even if RchInit failed. */
    RchShutdown();

    /* Wake both receive loops without disabling send:
     * workers may still need to reinject packets while they drain. */
    if (g_rly.HandleOut != INVALID_HANDLE_VALUE)
        WinDivertShutdown(g_rly.HandleOut, WINDIVERT_SHUTDOWN_RECV);
    if (g_rly.HandleIn != INVALID_HANDLE_VALUE)
        WinDivertShutdown(g_rly.HandleIn, WINDIVERT_SHUTDOWN_RECV);

    /* ─────────────────────────────────────────────────────────────
     * Issue 0 — eBPF unload path. Because the relay no longer loads
     * the eBPF program on start (see WinDivertRelayStart), this code
     * path is now also dead. We keep the body commented out to make
     * the disconnect explicit and to prevent accidental re-enabling.
     * ─────────────────────────────────────────────────────────────
     * if (g_rly.EbpfProgramId) {
     *     WinDivertPlus_EbpfDetach(g_rly.EbpfProgramId);
     *     WinDivertPlus_EbpfUnloadProgram(g_rly.EbpfProgramId);
     *     g_rly.EbpfProgramId = 0;
     * }
     * ──────────────────────────────────────────────────────────── */

    /* Keep policy bypass active while queued packets are reinjected. */

    /* ─────────────────────────────────────────────────────────────
     * Issue 12 — drain QoS before MT shutdown so the QoS tick thread
     * does not call bridge_send_desc with a closed wd_handle.
     *
     * Order of teardown (revised):
     *   1. mark bridge "shutting_down" so WqeProcessBridge returns PASS
     *      immediately (no more deferred packets will be enqueued)
     *   2. stop the NP tick/ACK worker (Issue 10) — it injects ACKs
     *      via WinDivertSend on HandleOut, so it must be dead before
     *      we close HandleOut
     *   3. WinDivertMtShutdown — joins MT workers (already correct
     *      in windivert_mt_runtime.c::WinDivertMtShutdownInternal)
     *   4. join the relay's own threads (ThreadIn, ThreadWatchdog,
     *      ThreadOut, ThreadNpDequeue, ThreadNpTickAck)
     *   5. WqeShutdown — drains the delay queue, stops QoS tick and
     *      scheduler threads (now safe because MT workers are gone)
     *   6. WinDivertClose(OUT) / (IN) — handles are now provably not
     *      used by any thread
     *
     * The previous order closed handles BEFORE WqeShutdown, which
     * meant the QoS tick thread could still be sending on a closed
     * handle (use-after-close).
     * ───────────────────────────────────────────────────────────── */

    /* Stop GameBubble maintenance before NP teardown. The worker has no
     * packet handle ownership, but it must leave the NP lifecycle guard
     * before the Core can be destroyed. */
    InterlockedExchange(&g_rly.GameBubbleTickStop, 1);
    if (g_rly.ThreadGameBubbleTick) {
        WaitForSingleObject(g_rly.ThreadGameBubbleTick, INFINITE);
        CloseHandle(g_rly.ThreadGameBubbleTick);
        g_rly.ThreadGameBubbleTick = NULL;
    }

    /* ── ۲a) Issue 10 — stop the NP tick/ACK worker BEFORE closing
     *     HandleOut, since the worker calls WinDivertSend(HandleOut). ── */
    InterlockedExchange(&g_rly.NpTickAckStop, 1);
    if (g_rly.ThreadNpTickAck) {
        /* Stop is checked in the worker loop; never kill a thread that may
         * own a lock or a packet buffer. */
        WaitForSingleObject(g_rly.ThreadNpTickAck, INFINITE);
        CloseHandle(g_rly.ThreadNpTickAck);
        g_rly.ThreadNpTickAck = NULL;
    }

    /* ── ۲b) Stop new CAKE ownership, but keep dequeue enabled while the
     * worker drains all packets already owned by CAKE. Only after the worker
     * exits do we close the dequeue gate. ── */
    WinDivertNpSetQueueConsumerEnabled(FALSE);
    g_rly.NpDequeueStop = 1;
    if (g_rly.NpDequeueEvent) SetEvent(g_rly.NpDequeueEvent);
    if (g_rly.ThreadNpDequeue) {
        /* Let the queue consumer finish its current packet and exit normally. */
        WaitForSingleObject(g_rly.ThreadNpDequeue, INFINITE);
        CloseHandle(g_rly.ThreadNpDequeue);
        g_rly.ThreadNpDequeue = NULL;
    }
    WinDivertNpSetDequeueEnabled(FALSE);
    if (g_rly.NpDequeueEvent) {
        CloseHandle(g_rly.NpDequeueEvent);
        g_rly.NpDequeueEvent = NULL;
    }

    /* ── ۳) MT shutdown — WinDivertMtShutdownInternal joins its own
     *     worker / reader / lane / manager threads (2-3s timeouts),
     *     so by the time it returns, no MT worker is still in the
     *     relay hook. */
    WinDivertMtShutdown();

    /* ── ۴) threadهای relay خودمان را join کن ── */
    if (g_rly.ThreadIn) {
        WaitForSingleObject(g_rly.ThreadIn, INFINITE);
        CloseHandle(g_rly.ThreadIn);
        g_rly.ThreadIn = NULL;
    }
    if (g_rly.ThreadWatchdog) {
        WaitForSingleObject(g_rly.ThreadWatchdog, INFINITE);
        CloseHandle(g_rly.ThreadWatchdog);
        g_rly.ThreadWatchdog = NULL;
    }
    if (g_rly.ThreadOut) {
        WaitForSingleObject(g_rly.ThreadOut, INFINITE);
        CloseHandle(g_rly.ThreadOut);
        g_rly.ThreadOut = NULL;
    }

    /* Packet producers have all joined above. Stop this cache-only worker
     * before DnsMuxCoreShutdown frees resolver/cache state. */
    rly_dns_async_stop();

    /* ─────────────────────────────────────────────────────────────
     * Issue 12 — tear down QoS BEFORE closing WinDivert handles.
     *
     * WqeShutdown() signals the QoS tick / scheduler threads to stop,
     * joins them, and frees the delay queue / scheduler. After this
     * call returns, no QoS thread will ever call bridge_send_desc()
     * (which dereferences g_bridge.wd_handle). We can then safely
     * close HandleOut / HandleIn below.
     * ───────────────────────────────────────────────────────────── */
    WqeShutdown();

    /* Restore public WinDivert processing only after every Relay/MT/NP/QoS
     * sender has stopped, so reinjected packets cannot enter NP a second time. */
    WinDivertSetPolicyBypass(FALSE);

    /* ── ۵) ★ حالا که همه threadها مرده‌اند، handleها را ببند ── */
    if (g_rly.HandleOut != INVALID_HANDLE_VALUE) {
        WinDivertClose(g_rly.HandleOut);
        g_rly.HandleOut = INVALID_HANDLE_VALUE;
    }
    if (g_rly.HandleIn != INVALID_HANDLE_VALUE) {
        WinDivertClose(g_rly.HandleIn);
        g_rly.HandleIn = INVALID_HANDLE_VALUE;
    }

    if (g_rly.NpQueueLockReady) {
        EnterCriticalSection(&g_rly.NpQueueLock);
        ZeroMemory(g_rly.NpTracks, sizeof(g_rly.NpTracks));
        LeaveCriticalSection(&g_rly.NpQueueLock);
        DeleteCriticalSection(&g_rly.NpQueueLock);
        g_rly.NpQueueLockReady = FALSE;
    }

    /* ── ۶) بقیه shutdown ──
     *
     * Issue 12 — WqeShutdown() was previously called here, AFTER
     * WinDivertClose. It is now called BEFORE WinDivertClose (above)
     * so the QoS tick thread cannot send on a closed handle. We
     * still call the other teardown functions in their original order.
     */
    WinDivertDnsShutdown();
    DnsMuxCoreShutdown();
    WinDivertStopNpcapMirror();
    L2CapMirrorShutdown();
    rly_table_destroy();
    WdDispatchShutdown();
    WeShutdown();

    g_rly.Running = 0;
    g_rly.Stop    = 0;
    dbg_log("<<< EXIT WinDivertRelayStop");
}


/* ============================================================ */
/*  Stats                                                       */
/* ============================================================ */

BOOL WinDivertRelayGetStats(WINDIVERT_RELAY_STATS *out)
{
    if (!out) return FALSE;
    ZeroMemory(out, sizeof(*out));
    out->OutRewritten = (UINT64)g_rly.OutRewritten;
    out->InRewritten  = (UINT64)g_rly.InRewritten;
    out->OutDropped   = (UINT64)g_rly.OutDropped;
    out->InDropped    = (UINT64)g_rly.InDropped;
    out->TableSize    = (UINT64)g_rly.TableCount;
    out->BytesOut     = (UINT64)g_rly.BytesOut;
    out->BytesIn      = (UINT64)g_rly.BytesIn;
    out->CsumErrors   = 0;
    out->OutMinUs     = (UINT64)g_rly.OutMinUs;
    out->OutMaxUs     = (UINT64)g_rly.OutMaxUs;
    out->InMinUs      = (UINT64)g_rly.InMinUs;
    out->InMaxUs      = (UINT64)g_rly.InMaxUs;
    out->DecoratedOut = 0;
    out->DecoratedIn  = 0;
    return TRUE;
}

BOOL WinDivertRelayIsRunning(VOID)
{
    return g_rly.Running != 0;
}


__declspec(dllexport) UINT32 WinDivertRelayConfigSize(VOID)
{
    return (UINT32)sizeof(WINDIVERT_RELAY_CONFIG);
}
