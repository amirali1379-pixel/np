/*
 * windivert_np.c
 *
 * NetPriority entry point.
 *
 * Owns the global WDNP_CORE instance, provides refcounted lifecycle,
 * and exposes the shared low-level helpers used by all other
 * windivert_np_*.c files.
 *
 * Packets are handed in from windivert.c on the recv/send paths.
 * NP never allocates or owns packets; it only inspects or modifies
 * them in-place, and queues ACK payloads for the caller to send.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "windivert_np.h"
#include "windivert_np_flow_key.h"
#include "windivert_np_config.h"
#include "windivert_np_core.h"
#include "windivert_np_gamebubble_trace.h"
#include "windivert_np_gamebubble_memory.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* ★★ QPC init-once — رفع باگ syscall در هر پکت                  */
/* ============================================================ */

static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_qpc_freq;

static BOOL CALLBACK WdnpQpcInitOnce(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (VOID)once; (VOID)param; (VOID)ctx;
    QueryPerformanceFrequency(&g_qpc_freq);
    if (g_qpc_freq.QuadPart == 0) g_qpc_freq.QuadPart = 1;
    return TRUE;
}


/* ============================================================ */
/* Global state                                                  */
/* ============================================================ */

static WDNP_CORE        g_np_core;
static volatile LONG    g_np_refcount  = 0;
static volatile LONG    g_np_inited    = 0;
static CRITICAL_SECTION g_np_init_lock;
static BOOL             g_np_lock_ready = FALSE;
/* CAKE queue ownership is enabled only while Relay's dequeue consumer is alive. */
static volatile LONG    g_np_queue_consumer_enabled = 0;
/* Dequeue remains enabled while Relay drains packets after enqueue is disabled. */
static volatile LONG    g_np_dequeue_enabled = 0;
/* In-flight context-aware packet calls; shutdown waits before stopping CAKE drain. */
static volatile LONG    g_np_active_context_calls = 0;
static HANDLE           g_np_active_zero_event = NULL;
static volatile LONG    g_np_active_dequeue_calls = 0;
static HANDLE           g_np_dequeue_zero_event = NULL;
static char             g_np_config_path[MAX_PATH * 2];
static BOOL             g_np_trace_enabled;

/* Best-effort startup status beside the loaded DLL. Diagnostic I/O must
 * never alter NP initialization or packet-processing behavior. */
static VOID NpWriteGbMemStatus(const char *event, const char *config_path, const char *validation,
                              BOOL np_init, BOOL gb_init, BOOL trace_enabled,
                              WDNP_GB_TRACE *trace, DWORD error)
{
    DWORD saved_error = GetLastError();
    HMODULE module = NULL;
    char module_path[MAX_PATH], status_path[MAX_PATH];
    WCHAR trace_path[MAX_PATH] = L"<not started>";
    WCHAR trace_directory[MAX_PATH] = L"";
    char trace_stage[96] = "not-attempted";
    char trace_directory_utf8[MAX_PATH * 3] = "";
    DWORD trace_start_error = trace_enabled ? WdnpGbTraceGetStartError() : ERROR_SUCCESS;
    UINT64 written = 0, dropped = 0, bytes = 0;
    BOOL trace_active = FALSE;
    DWORD writer_error = trace_enabled ?
        WdnpGbTraceGetLastWriteError(trace) : ERROR_SUCCESS;
    char trace_path_utf8[MAX_PATH * 3] = "<not started>";
    char key[160] = "none";
    char database_path_utf8[MAX_PATH * 3] = "";
    char database_result[32] = "not-attempted";
    char database_stage[96] = "not-attempted";
    DWORD database_error = ERROR_SUCCESS;
    UINT32 database_nodes = 0, database_eligible_nodes = 0;
    BOOL shutdown_event = (event && strcmp(event, "shutdown") == 0);
    FILE *fp = NULL;
    const char *key_at;
    if (validation && (key_at = strstr(validation, "key '")) != NULL) {
        const char *key_end;
        key_at += 5;
        key_end = strchr(key_at, '\'');
        if (key_end && (size_t)(key_end - key_at) < sizeof(key)) {
            memcpy(key, key_at, (size_t)(key_end - key_at));
            key[key_end - key_at] = '\0';
        }
    }
    WdnpGbMemoryGetDiagnostic(database_path_utf8, (UINT32)sizeof(database_path_utf8),
        database_result, (UINT32)sizeof(database_result), database_stage,
        (UINT32)sizeof(database_stage), &database_error, &database_nodes,
        &database_eligible_nodes);
    if (!database_path_utf8[0])
        strcpy_s(database_path_utf8, sizeof(database_path_utf8), "<unresolved>");
    if (trace_enabled) {
        WdnpGbTraceGetStartDiagnostic(trace_stage, sizeof(trace_stage),
                                       trace_directory, MAX_PATH);
        if (trace_directory[0])
            WideCharToMultiByte(CP_UTF8, 0, trace_directory, -1,
                                trace_directory_utf8,
                                (int)sizeof(trace_directory_utf8), NULL, NULL);
        WdnpGbTraceGetStats(trace, &trace_active, &written, &dropped, &bytes);
    }
    if (trace_enabled && WdnpGbTraceGetPath(trace, trace_path, MAX_PATH)) {
        WideCharToMultiByte(CP_UTF8, 0, trace_path, -1, trace_path_utf8,
                            (int)sizeof(trace_path_utf8), NULL, NULL);
    }
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)(ULONG_PTR)&NpWriteGbMemStatus, &module) || !module)
        { SetLastError(saved_error); return; }
    {
        DWORD module_path_length = GetModuleFileNameA(module, module_path, MAX_PATH);
        if (!module_path_length || module_path_length >= MAX_PATH) {
            SetLastError(saved_error);
            return;
        }
    }
    module_path[MAX_PATH - 1] = '\0';
    {
        char *slash = strrchr(module_path, '\\');
        if (!slash) slash = strrchr(module_path, '/');
        if (!slash) { SetLastError(saved_error); return; }
        *slash = '\0';
        int status_path_length = snprintf(status_path, sizeof(status_path),
            "%s\\gbmem-status.txt", module_path);
        if (status_path_length < 0 ||
            (size_t)status_path_length >= sizeof(status_path)) {
            SetLastError(saved_error);
            return;
        }
    }
    if (fopen_s(&fp, status_path, "a") != 0 || !fp) { SetLastError(saved_error); return; }
    fprintf(fp, "event=%s\n", shutdown_event ? "shutdown" : "startup");
    fprintf(fp, "config_path=%s\n", config_path ? config_path : "<default>");
    fprintf(fp, "validation=%s\n", shutdown_event ? "OK" :
        (validation && validation[0] ? validation : "OK"));
    fprintf(fp, "validation_key=%s\n", key);
    fprintf(fp, "np_init=%s\n", np_init ? "success" : "failed");
    fprintf(fp, "gamebubble_init=%s\n", gb_init ? "success" : "failed");
    fprintf(fp, "TrafficTraceEnabled=%u\n", trace_enabled ? 1u : 0u);
    fprintf(fp, "trace_started=%u\n", trace_active ? 1u : 0u);
    fprintf(fp, "trace_start_stage=%s\n", trace_stage);
    fprintf(fp, "trace_start_error=%lu\n", (unsigned long)trace_start_error);
    fprintf(fp, "trace_directory=%s\n", trace_directory_utf8);
    fprintf(fp, "trace_path=%s\n", trace_path_utf8);
    fprintf(fp, "records_written=%llu\n", (unsigned long long)written);
    fprintf(fp, "records_dropped=%llu\n", (unsigned long long)dropped);
    fprintf(fp, "trace_bytes=%llu\n", (unsigned long long)bytes);
    fprintf(fp, "writer_WriteFile_error=%lu\n", (unsigned long)writer_error);
    fprintf(fp, "database_path=%s\n", database_path_utf8);
    fprintf(fp, "database_result=%s\n", database_result);
    fprintf(fp, "database_stage=%s\n", database_stage);
    fprintf(fp, "database_error=%lu\n", (unsigned long)database_error);
    fprintf(fp, "database_nodes=%u\n", (unsigned)database_nodes);
    fprintf(fp, "database_eligible_nodes=%u\n", (unsigned)database_eligible_nodes);
    fprintf(fp, "GetLastError=%lu\n---\n", (unsigned long)error);
    fflush(fp);
    fclose(fp);
    SetLastError(saved_error);
}
/* ============================================================ */
/* Shared helpers (used by every windivert_np_*.c)               */
/* ============================================================ */

VOID WdnpZero(PVOID p, SIZE_T n)
{
    UINT8 *b = (UINT8 *)p;
    while (n--) *b++ = 0;
}

VOID WdnpCopy(PVOID d, const VOID *s, SIZE_T n)
{
    UINT8 *dd = (UINT8 *)d;
    const UINT8 *ss = (const UINT8 *)s;
    while (n--) *dd++ = *ss++;
}

UINT32 WdnpBe32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) |
           ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8)  |
           ((UINT32)p[3]);
}

UINT16 WdnpBe16(const UINT8 *p)
{
    return (UINT16)(((UINT16)p[0] << 8) | (UINT16)p[1]);
}

VOID WdnpWbe32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v >> 24);
    p[1] = (UINT8)(v >> 16);
    p[2] = (UINT8)(v >> 8);
    p[3] = (UINT8)(v);
}

VOID WdnpWbe16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v >> 8);
    p[1] = (UINT8)(v);
}

UINT64 WdnpNowMs(VOID)
{
    return (UINT64)GetTickCount64();
}

UINT64 WdnpNowUs(VOID)
{
    LARGE_INTEGER cnt;
    InitOnceExecuteOnce(&g_qpc_once, WdnpQpcInitOnce, NULL, NULL);
    QueryPerformanceCounter(&cnt);
    if (cnt.QuadPart < 0 || g_qpc_freq.QuadPart <= 0) return 0;
    return ((UINT64)cnt.QuadPart / (UINT64)g_qpc_freq.QuadPart) * 1000000ULL +
           (((UINT64)cnt.QuadPart % (UINT64)g_qpc_freq.QuadPart) * 1000000ULL) /
               (UINT64)g_qpc_freq.QuadPart;
}

/* WinDivert ADDRESS.Timestamp is a QueryPerformanceCounter tick value.
 * Convert with the same frequency/domain used by WdnpNowUs so GameBubble
 * intervals remain comparable across Relay and NP worker scheduling. */
static UINT64 WdnpQpcTicksToUs(INT64 qpc_ticks)
{
    UINT64 ticks, frequency;
    if (qpc_ticks <= 0)
        return 0;
    InitOnceExecuteOnce(&g_qpc_once, WdnpQpcInitOnce, NULL, NULL);
    if (g_qpc_freq.QuadPart <= 0)
        return 0;
    ticks = (UINT64)qpc_ticks;
    frequency = (UINT64)g_qpc_freq.QuadPart;
    return (ticks / frequency) * 1000000ULL +
           ((ticks % frequency) * 1000000ULL) / frequency;
}

/* ---- Flow key helpers (shared by flow/ack/rel tables) ---- */

BOOL WdnpKeyEqual(const WDNP_FLOW_KEY *a, const WDNP_FLOW_KEY *b)
{
    if (a->SrcPort  != b->SrcPort)  return FALSE;
    if (a->DstPort  != b->DstPort)  return FALSE;
    if (a->Protocol != b->Protocol) return FALSE;
    if (a->Family   != b->Family)   return FALSE;

    return (a->SrcIP[0] == b->SrcIP[0]) &&
           (a->SrcIP[1] == b->SrcIP[1]) &&
           (a->SrcIP[2] == b->SrcIP[2]) &&
           (a->SrcIP[3] == b->SrcIP[3]) &&
           (a->DstIP[0] == b->DstIP[0]) &&
           (a->DstIP[1] == b->DstIP[1]) &&
           (a->DstIP[2] == b->DstIP[2]) &&
           (a->DstIP[3] == b->DstIP[3]);
}

UINT32 WdnpKeyHash(const WDNP_FLOW_KEY *a)
{
    UINT32 h = 2166136261u;
    UINT32 i;

    for (i = 0; i < 4; i++) { h ^= a->SrcIP[i]; h *= 16777619u; }
    for (i = 0; i < 4; i++) { h ^= a->DstIP[i]; h *= 16777619u; }
    h ^= (UINT32)a->SrcPort;  h *= 16777619u;
    h ^= (UINT32)a->DstPort;  h *= 16777619u;
    h ^= (UINT32)a->Protocol; h *= 16777619u;
    h ^= (UINT32)a->Family;   h *= 16777619u;

    return h ^ (h >> 16);
}

VOID WdnpKeyFromIpv4(WDNP_FLOW_KEY *k,
                     UINT32 src_ip_be, UINT16 src_port,
                     UINT32 dst_ip_be, UINT16 dst_port,
                     UINT8  proto)
{
    WdnpZero(k, sizeof(*k));
    k->SrcIP[0] = src_ip_be;
    k->DstIP[0] = dst_ip_be;
    k->SrcPort  = src_port;
    k->DstPort  = dst_port;
    k->Protocol = proto;
    k->Family   = 4;
}

/* IPv6 addresses are supplied as the exact 16 bytes present on the wire.
 * The helper converts them to the same four-word representation consumed by
 * WdnpKeyHash/WdnpKeyEqual; ports and protocol retain their existing host
 * representation. No IPv4-mapped folding or scope-id guessing is performed. */
VOID WdnpKeyFromIpv6(WDNP_FLOW_KEY *k,
                     const UINT8 src_ip[16], UINT16 src_port,
                     const UINT8 dst_ip[16], UINT16 dst_port,
                     UINT8 proto)
{
    if (!k) return;
    WdnpZero(k, sizeof(*k));
    if (!WdnpFlowKeyDecodeIpv6(k->SrcIP, src_ip) ||
        !WdnpFlowKeyDecodeIpv6(k->DstIP, dst_ip)) {
        WdnpZero(k, sizeof(*k));
        return;
    }
    k->SrcPort = src_port;
    k->DstPort = dst_port;
    k->Protocol = proto;
    k->Family = 6;
}

/* ============================================================ */
/* Internal lifecycle                                            */
/* ============================================================ */

static INIT_ONCE g_np_init_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK NpInitLockOnce(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    (VOID)once;
    (VOID)parameter;
    (VOID)context;
    InitializeCriticalSection(&g_np_init_lock);
    g_np_active_zero_event = CreateEventA(NULL, TRUE, TRUE, NULL);
    g_np_dequeue_zero_event = CreateEventA(NULL, TRUE, TRUE, NULL);
    g_np_lock_ready = TRUE;
    return TRUE;
}

static VOID NpEnsureLock(VOID)
{
    (VOID)InitOnceExecuteOnce(&g_np_init_once, NpInitLockOnce, NULL, NULL);
}

static VOID NpLeaveCoreCall(VOID)
{
    if (InterlockedDecrement(&g_np_active_context_calls) == 0 &&
        g_np_active_zero_event)
        SetEvent(g_np_active_zero_event);
}

static BOOL NpEnterCoreCall(VOID)
{
    if (InterlockedIncrement(&g_np_active_context_calls) == 1 &&
        g_np_active_zero_event)
        ResetEvent(g_np_active_zero_event);

    if (InterlockedCompareExchange(&g_np_inited, 0, 0) != 1) {
        NpLeaveCoreCall();
        return FALSE;
    }
    return TRUE;
}

static VOID NpWaitCoreCalls(VOID)
{
    if (g_np_active_zero_event)
        (VOID)WaitForSingleObject(g_np_active_zero_event, INFINITE);
    else
        while (InterlockedCompareExchange(&g_np_active_context_calls, 0, 0) != 0)
            Sleep(1);
}

static VOID NpLeaveDequeueCall(VOID)
{
    if (InterlockedDecrement(&g_np_active_dequeue_calls) == 0 &&
        g_np_dequeue_zero_event)
        SetEvent(g_np_dequeue_zero_event);
}

static BOOL NpEnterDequeueCall(VOID)
{
    if (InterlockedIncrement(&g_np_active_dequeue_calls) == 1 &&
        g_np_dequeue_zero_event)
        ResetEvent(g_np_dequeue_zero_event);

    if (InterlockedCompareExchange(&g_np_dequeue_enabled, 0, 0) == 0) {
        NpLeaveDequeueCall();
        return FALSE;
    }
    return TRUE;
}

static VOID NpWaitDequeueCalls(VOID)
{
    if (g_np_dequeue_zero_event)
        (VOID)WaitForSingleObject(g_np_dequeue_zero_event, INFINITE);
    else
        while (InterlockedCompareExchange(&g_np_active_dequeue_calls, 0, 0) != 0)
            Sleep(1);
}

static BOOL NpStartCore(const char *config_path)
{
    /* Caller holds g_np_init_lock, so initialization is already serialized.
     * Publish the ready flag only after every core subsystem is initialized. */
    if (g_np_inited)
        return TRUE;

    if (!WdnpCoreInit(&g_np_core, config_path)) {
        DWORD error = GetLastError();
        WdxControlLogAt(CC_LOG_ERROR,
            "[NP INIT] WdnpCoreInit failed; GameBubble initialization was not reached (err=%lu).\n",
            (unsigned long)error);
        SetLastError(error);
        return FALSE;
    }

    InterlockedExchange(&g_np_inited, 1);
    return TRUE;
}

static VOID NpStopCore(VOID)
{
    BOOL trace_enabled;
    if (InterlockedCompareExchange(&g_np_inited, 0, 1) == 0)
        return;
    NpWaitCoreCalls();
    trace_enabled = g_np_core.Cfg.GameBubble.TrafficTraceEnabled;
    WdnpCoreDestroy(&g_np_core);
    /* CoreDestroy has now joined the trace writer and captured its final
     * counters; NULL selects that immutable post-stop snapshot. */
    NpWriteGbMemStatus("shutdown", g_np_config_path[0] ? g_np_config_path : "<default>",
        "OK", TRUE, TRUE, trace_enabled, NULL, ERROR_SUCCESS);
}

/* ============================================================ */
/* Public lifecycle                                              */
/* ============================================================ */

BOOL WinDivertNpInit(const char *config_path)
{
    LONG prev;
    BOOL ok;

    NpEnsureLock();
    EnterCriticalSection(&g_np_init_lock);

    prev = InterlockedIncrement(&g_np_refcount);
    if (prev > 1) {
        LeaveCriticalSection(&g_np_init_lock);
        return (g_np_inited != 0);
    }

    {
        WDNP_CONFIG cfg;
        DWORD load_error;

        /*
         * Config-load failure is fatal. Do not inspect the zeroed config and
         * accidentally hide the validation/open error as merely "disabled".
         * WdnpCoreInit loads again, but this early gate must fail closed too.
         */
        if (!WinDivertNpConfigLoad(&cfg, config_path)) {
            char dll_dir[MAX_PATH], resolved_config[MAX_PATH * 2];
            char validation[512] = "configuration load/validation failed";
            load_error = GetLastError();
            if (!config_path || !config_path[0]) {
                if (WinDivertNpConfigGetDllDir(dll_dir, sizeof(dll_dir)))
                    _snprintf_s(resolved_config, sizeof(resolved_config), _TRUNCATE,
                                "%s\\PacketConfig\\np_config.ini", dll_dir);
                else
                    _snprintf_s(resolved_config, sizeof(resolved_config), _TRUNCATE,
                                "<DLL directory unavailable>");
            } else {
                _snprintf_s(resolved_config, sizeof(resolved_config), _TRUNCATE,
                            "%s", config_path);
            }
            NpWriteGbMemStatus("startup", resolved_config,
                WinDivertNpConfigLastValidationError()[0] ?
                    WinDivertNpConfigLastValidationError() : validation,
                FALSE, FALSE, FALSE, NULL, load_error);
            WdxControlLogAt(CC_LOG_ERROR,
                "[NP INIT] WinDivertNpConfigLoad failed; refusing NP startup. "
                "See [NP CONFIG] diagnostics for the validation error.\n");
            OutputDebugStringA(
                "[NP INIT] WinDivertNpConfigLoad failed; refusing NP startup. "
                "See [NP CONFIG] diagnostics for the validation error.\n");
            InterlockedDecrement(&g_np_refcount);
            LeaveCriticalSection(&g_np_init_lock);
            SetLastError(load_error);
            return FALSE;
        }

        {
            char config_source[MAX_PATH * 2];
            if (config_path && config_path[0]) {
                _snprintf_s(config_source, sizeof(config_source), _TRUNCATE,
                            "%s", config_path);
            } else {
                char dll_dir[MAX_PATH];
                if (WinDivertNpConfigGetDllDir(dll_dir, sizeof(dll_dir))) {
                    _snprintf_s(config_source, sizeof(config_source), _TRUNCATE,
                                "%s\\PacketConfig\\np_config.ini", dll_dir);
                } else {
                    _snprintf_s(config_source, sizeof(config_source), _TRUNCATE,
                                "<DLL directory unavailable>");
                }
            }
            strncpy_s(g_np_config_path, sizeof(g_np_config_path),
                      config_source, _TRUNCATE);
            g_np_trace_enabled = cfg.GameBubble.TrafficTraceEnabled;
            WdxControlLogAt(CC_LOG_INFO,
                "[NP INIT] config='%s' enabled=%u trace=%u memory_in=%u memory_out=%u database='%s'\n",
                config_source, (unsigned)cfg.Enabled,
                (unsigned)cfg.GameBubble.TrafficTraceEnabled,
                (unsigned)cfg.GameBubble.PatternMemoryInboundMode,
                (unsigned)cfg.GameBubble.PatternMemoryOutboundMode,
                cfg.GameBubble.PatternMemoryDatabasePath);
        }

        if (!cfg.Enabled) {
            NpWriteGbMemStatus("startup", g_np_config_path[0] ? g_np_config_path : config_path,
                               "OK; NP Enabled=0", FALSE, FALSE,
                               cfg.GameBubble.TrafficTraceEnabled, NULL, ERROR_SUCCESS);
            WdxControlLogAt(CC_LOG_ERROR,
                "[NP INIT] loaded config has Enabled=0; NP/GameBubble startup skipped.\n");
            InterlockedDecrement(&g_np_refcount);
            LeaveCriticalSection(&g_np_init_lock);
            return FALSE;
        }
    }

    ok = NpStartCore(config_path);
    NpWriteGbMemStatus("startup", g_np_config_path[0] ? g_np_config_path : config_path,
                       "OK", ok, ok, g_np_trace_enabled,
                       ok ? g_np_core.GameBubble.TrafficTrace : NULL,
                       ok ? ERROR_SUCCESS : GetLastError());
    if (!ok) {
        InterlockedDecrement(&g_np_refcount);
    }

    LeaveCriticalSection(&g_np_init_lock);
    return ok;
}

VOID WinDivertNpOnHandleClosed(HANDLE h)
{
    LONG prev;

    (VOID)h;

    if (!g_np_lock_ready) return;

    EnterCriticalSection(&g_np_init_lock);

    prev = InterlockedDecrement(&g_np_refcount);
    if (prev <= 0) {
        InterlockedExchange(&g_np_refcount, 0);
        NpStopCore();
    }

    LeaveCriticalSection(&g_np_init_lock);
}

BOOL WinDivertNpIsEnabled(VOID)
{
    BOOL enabled;
    if (!NpEnterCoreCall()) return FALSE;
    enabled = (g_np_core.Cfg.Enabled != 0);
    NpLeaveCoreCall();
    return enabled;
}

BOOL WinDivertNpSetQueueConsumerEnabled(BOOL enabled)
{
    InterlockedExchange(&g_np_queue_consumer_enabled, enabled ? 1 : 0);
    if (!enabled) {
        /* Stop new packet ownership, then wait for packet calls that may
         * already have passed the CAKE gate. Dequeue intentionally remains
         * enabled so Relay can drain packets already owned by CAKE. */
        NpWaitCoreCalls();
    }
    return TRUE;
}

BOOL WinDivertNpSetDequeueEnabled(BOOL enabled)
{
    InterlockedExchange(&g_np_dequeue_enabled, enabled ? 1 : 0);
    if (!enabled) NpWaitDequeueCalls();
    return TRUE;
}

BOOL WinDivertNpQueueConsumerEnabled(VOID)
{
    return InterlockedCompareExchange(&g_np_queue_consumer_enabled, 0, 0) != 0;
}

BOOL WinDivertNpReloadConfig(VOID)
{
    BOOL ok;

    NpEnsureLock();
    EnterCriticalSection(&g_np_init_lock);
    if (!g_np_inited) {
        LeaveCriticalSection(&g_np_init_lock);
        return FALSE;
    }

    /* Config fields are read directly on the packet hot path. Quiesce all
     * core/dequeue calls before replacing the live config snapshot. */
    InterlockedExchange(&g_np_inited, 0);
    NpWaitCoreCalls();
    ok = WdnpCoreReloadConfig(&g_np_core);
    InterlockedExchange(&g_np_inited, 1);

    LeaveCriticalSection(&g_np_init_lock);
    return ok;
}

/* ============================================================ */
/* Per-packet entry points                                       */
/* ============================================================ */

WDNP_PACKET_ACTION WinDivertNpProcessL3(UINT8 *raw, UINT len)
{
    return WinDivertNpProcessL3Ex(raw, len, 0);
}

/* Relay-only explicit-direction entry point. dir: 0=TX/OUT, 1=RX/IN. */
WDNP_PACKET_ACTION WinDivertNpProcessL3Dir(
    UINT8 *raw, UINT len, UINT64 context_id, UINT8 dir)
{
    WDNP_PACKET_ACTION np_act;
    if (dir > 1u || !NpEnterCoreCall())
        return WDNP_ACTION_FORWARD;
    np_act = WdnpCoreProcessL3Dir(&g_np_core, raw, len, context_id, dir);
    /*
     * PASS is the common hot path. Do not synchronously log every packet:
     * that turns packet processing into file/log-lock work at game PPS rates.
     * Keep exceptional actions visible for diagnostics.
     */
    if (np_act == WDNP_ACTION_DROP)
        WdxControlLog("NP L3 DROP len=%u\n", len);
    else if (np_act == WDNP_ACTION_MODIFY)
        WdxControlLog("NP L3 MODIFY len=%u\n", len);
    NpLeaveCoreCall();
    return np_act;
}

/* Relay-aware variant: translate reverse-NAT identity only for GameBubble. */
WDNP_PACKET_ACTION WinDivertNpProcessL3DirMapped(
    UINT8 *raw, UINT len, UINT64 context_id, UINT8 dir,
    UINT32 relay_fake_ip, UINT32 relay_real_ip)
{
    WDNP_PACKET_ACTION np_act;
    if (dir > 1u || !NpEnterCoreCall())
        return WDNP_ACTION_FORWARD;
    np_act = WdnpCoreProcessL3DirMapped(&g_np_core, raw, len, context_id, dir,
                                        relay_fake_ip, relay_real_ip);
    if (np_act == WDNP_ACTION_DROP)
        WdxControlLog("NP L3 DROP len=%u\n", len);
    else if (np_act == WDNP_ACTION_MODIFY)
        WdxControlLog("NP L3 MODIFY len=%u\n", len);
    NpLeaveCoreCall();
    return np_act;
}

/* Read-only GameBubble flow query used by QoS's existing game-safety override. */
BOOL WinDivertNpIsGameFlow(UINT32 src_ip, UINT16 src_port,
                           UINT32 dst_ip, UINT16 dst_port,
                           UINT8 protocol, BOOL outbound)
{
    BOOL is_game = FALSE;
    if (!NpEnterCoreCall())
        return FALSE;
    is_game = WdnpCoreIsGameFlow(&g_np_core, src_ip, src_port,
                                 dst_ip, dst_port, protocol, outbound);
    NpLeaveCoreCall();
    return is_game;
}

/* Capture-time-aware Relay entry. The WinDivert timestamp is converted to
 * QPC-derived microseconds once, then propagated without changing packet
 * ownership or any NP action semantics. */
WDNP_PACKET_ACTION WinDivertNpProcessL3DirMappedAt(
    UINT8 *raw, UINT len, UINT64 context_id, UINT8 dir,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, INT64 capture_qpc_ticks)
{
    WDNP_PACKET_ACTION np_act;
    UINT64 capture_time_us;
    if (dir > 1u || !NpEnterCoreCall())
        return WDNP_ACTION_FORWARD;
    capture_time_us = WdnpQpcTicksToUs(capture_qpc_ticks);
    np_act = WdnpCoreProcessL3DirMappedAt(
        &g_np_core, raw, len, context_id, dir,
        relay_fake_ip, relay_real_ip, capture_time_us);
    if (np_act == WDNP_ACTION_DROP)
        WdxControlLog("NP L3 DROP len=%u\n", len);
    else if (np_act == WDNP_ACTION_MODIFY)
        WdxControlLog("NP L3 MODIFY len=%u\n", len);
    NpLeaveCoreCall();
    return np_act;
}

/* Pre-QoS observer-only entry. It cannot make NP packet decisions or
 * acquire packet ownership; it only feeds a recognized game flow to GameBubble. */
BOOL WinDivertNpObserveGameBubbleCaptureAt(
    const UINT8 *raw, UINT len, UINT8 dir,
    UINT32 relay_fake_ip, UINT32 relay_real_ip, INT64 capture_qpc_ticks,
    BOOL pre_nat)
{
    BOOL observed = FALSE;
    UINT64 capture_time_us;
    if (dir > 1u || !NpEnterCoreCall())
        return FALSE;
    capture_time_us = WdnpQpcTicksToUs(capture_qpc_ticks);
    if (capture_time_us != 0)
        observed = WdnpCoreObserveGameBubbleCaptureAt(
            &g_np_core, raw, len, dir, relay_fake_ip, relay_real_ip,
            capture_time_us, pre_nat);
    NpLeaveCoreCall();
    return observed;
}

/* Backward-compatible API for callers without capture-direction metadata. */
WDNP_PACKET_ACTION WinDivertNpProcessL3Ex(UINT8 *raw, UINT len, UINT64 context_id)
{
    WDNP_PACKET_ACTION np_act;
    if (!NpEnterCoreCall())
        return WDNP_ACTION_FORWARD;
    np_act = WdnpCoreProcessL3Ex(&g_np_core, raw, len, context_id);
    if (np_act == WDNP_ACTION_DROP)
        WdxControlLog("NP L3 DROP len=%u\n", len);
    else if (np_act == WDNP_ACTION_MODIFY)
        WdxControlLog("NP L3 MODIFY len=%u\n", len);
    NpLeaveCoreCall();
    return np_act;
}

WDNP_PACKET_ACTION WinDivertNpProcessL2(UINT8 *raw, UINT len)
{
    WDNP_PACKET_ACTION np_act;
    if (!NpEnterCoreCall()) return WDNP_ACTION_FORWARD;
    np_act = WdnpCoreProcessL2(&g_np_core, raw, len);
    if (np_act == WDNP_ACTION_DROP)
        WdxControlLog("NP L2 DROP len=%u\n", len);
    else if (np_act == WDNP_ACTION_MODIFY)
        WdxControlLog("NP L2 MODIFY len=%u\n", len);
    NpLeaveCoreCall();
    return np_act;
}

VOID WinDivertNpTick(VOID)
{
    if (!NpEnterCoreCall()) return;
    WdnpCoreTick(&g_np_core);
    NpLeaveCoreCall();
}

/* Dedicated GameBubble tick; Relay schedules this independently from NP
 * housekeeping so GameBubble cadence is not coupled to WdnpCoreTick. */
VOID WinDivertNpGameBubbleTick(VOID)
{
    if (!NpEnterCoreCall()) return;
    if (g_np_core.Cfg.GameBubble.Enabled)
        WdnpGameBubbleTick(&g_np_core.GameBubble, WdnpNowMs());
    NpLeaveCoreCall();
}

BOOL WinDivertNpGameBubbleContainsFlowKey(const WDNP_FLOW_KEY *key)
{
    BOOL found;
    if (!key || !NpEnterCoreCall()) return FALSE;
    found = WdnpGameBubbleContainsFlow(&g_np_core.GameBubble, key);
    NpLeaveCoreCall();
    return found;
}

/* ============================================================ */
/* Pending ACKs                                                  */
/* ============================================================ */

UINT32 WinDivertNpPopPendingAcks(WDNP_ACK_PACKET *out, UINT32 max_out)
{
    UINT32 n;
    if (!NpEnterCoreCall()) return 0;
    n = WdnpCorePopPendingAcks(&g_np_core, out, max_out);
    NpLeaveCoreCall();
    return n;
}

/* ============================================================ */
/* Pending retransmits (UDP Reliability)                          */
/* ============================================================ */

/*
 * Drain retransmit records collected by the NP tick worker. Each record
 * carries the original IPv4 tuple, sequence number and exact payload length.
 * Payload ownership transfers to Relay; caller frees it with HeapFree.
 */
UINT32 WinDivertNpPopPendingRetransmits(WDNP_RETX_PACKET *out, UINT32 max_out)
{
    UINT32 n;
    if (!out || max_out == 0) return 0;
    if (!NpEnterCoreCall())
        return 0;

    /* Retransmits are collected by the tick worker with full tuple/length
     * metadata, then drained here. Never expose an unknown sentinel length. */
    n = WdnpCorePopPendingRetransmits(&g_np_core, out, max_out);
    NpLeaveCoreCall();
    return n;
}

/* ============================================================ */
/* Diagnostics (aggregate)                                       */
/* ============================================================ */

char *WinDivertNpGetStatsJson(VOID)
{
    char *buf;
    if (!NpEnterCoreCall()) {
        buf = (char *)HeapAlloc(GetProcessHeap(), 0, 64);
        if (!buf) return NULL;
        _snprintf_s(buf, 64, _TRUNCATE,
                    "{\"enabled\":false,\"reason\":\"not initialized\"}");
        return buf;
    }
    buf = WdnpCoreStatsJson(&g_np_core);
    NpLeaveCoreCall();
    return buf;
}

char *WinDivertNpGetSystemTweaksJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpCoreSystemTweaksJson(&g_np_core);
    NpLeaveCoreCall();
    return result;
}

/* ============================================================ */
/* ★ NEW — Per-subsystem diagnostics                             */
/* ============================================================ */

char *WinDivertNpGetAdaptiveJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpAdaptiveStatsJson(&g_np_core.Adaptive);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetBbrJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpBbrStatsJson(&g_np_core.Bbr);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetEcnJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpEcnStatsJson(&g_np_core.Ecn);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetQueueJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpQueueStatsJson(&g_np_core.Queue);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetDedupJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpDedupStatsJson(&g_np_core.Dedup);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetProcessJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpProcStatsJson(&g_np_core.Proc);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetRttJson(VOID)
{
    char *buf;
    if (!NpEnterCoreCall()) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, 128);
    if (!buf) { NpLeaveCoreCall(); return NULL; }
    {
        UINT32 count;
        double aggregate;
        EnterCriticalSection(&g_np_core.Rtt.Lock);
        count = g_np_core.Rtt.Count;
        aggregate = g_np_core.Rtt.AggregateRtt;
        LeaveCriticalSection(&g_np_core.Rtt.Lock);
        _snprintf_s(buf, 128, _TRUNCATE,
                    "{\"flows_tracked\":%u,\"aggregate_rtt\":%.2f}",
                    (unsigned)count, aggregate);
    }
    NpLeaveCoreCall();
    return buf;
}

/* ============================================================ */
/* ★ NEW — Runtime control                                       */
/* ============================================================ */

VOID WinDivertNpSetTuningMode(UINT32 mode)
{
    if (!NpEnterCoreCall()) return;
    EnterCriticalSection(&g_np_core.Adaptive.Lock);
    g_np_core.Adaptive.TuningMode = mode;
    LeaveCriticalSection(&g_np_core.Adaptive.Lock);
    NpLeaveCoreCall();
}

UINT32 WinDivertNpGetTuningMode(VOID)
{
    UINT32 mode;
    if (!NpEnterCoreCall()) return 0;
    EnterCriticalSection(&g_np_core.Adaptive.Lock);
    mode = g_np_core.Adaptive.TuningMode;
    LeaveCriticalSection(&g_np_core.Adaptive.Lock);
    NpLeaveCoreCall();
    return mode;
}

VOID WinDivertNpForceQuality(UINT32 quality)
{
    if (!NpEnterCoreCall()) return;
    EnterCriticalSection(&g_np_core.Adaptive.Lock);
    g_np_core.Adaptive.Output.Quality = (WDNP_NET_QUALITY)quality;
    g_np_core.Adaptive.TuningMode     = 1;
    LeaveCriticalSection(&g_np_core.Adaptive.Lock);
    NpLeaveCoreCall();
}

VOID WinDivertNpClearForcedQuality(VOID)
{
    if (!NpEnterCoreCall()) return;
    EnterCriticalSection(&g_np_core.Adaptive.Lock);
    g_np_core.Adaptive.TuningMode = 0;
    LeaveCriticalSection(&g_np_core.Adaptive.Lock);
    NpLeaveCoreCall();
}

VOID WinDivertNpResetCounters(VOID)
{
    if (!NpEnterCoreCall()) return;
    InterlockedExchange64(&g_np_core.PacketsProcessed, 0);
    InterlockedExchange64(&g_np_core.PacketsDropped,   0);
    InterlockedExchange64(&g_np_core.PacketsPaced,     0);
    InterlockedExchange64(&g_np_core.BytesOptimized,   0);
    NpLeaveCoreCall();
}

/* ============================================================ */
/* ★★ Phase 4 — Performance JSON                                 */
/* ============================================================ */

char *WinDivertNpGetDpcJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpDpcStatsJson(&g_np_core.Dpc);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetPtiJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpPtiStatsJson(&g_np_core.Pti);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetCpuSteerJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpCpuSteerStatsJson(&g_np_core.CpuSteer);
    NpLeaveCoreCall();
    return result;
}

UINT64 WinDivertNpGetLockfreeContention(VOID)
{
    UINT64 value;
    if (!NpEnterCoreCall()) return 0;
    value = (UINT64)InterlockedCompareExchange64(
        &g_np_core.AckFreelist.Free.TotalContention, 0, 0);
    NpLeaveCoreCall();
    return value;
}


/* ============================================================ */
/* ★★ Missing exports — پیاده‌سازی ۳۶ تابعی که در .def هستن     */
/* ============================================================ */

/* ---- Profile ---- */
VOID WinDivertNpForceProfile(UINT32 profile_id)
{
    if (!NpEnterCoreCall()) return;
    WdnpProfileForce(&g_np_core.Profile,
                     (WDNP_PR_PROFILE)profile_id,
                     WdnpNowMs());
    NpLeaveCoreCall();
}

VOID WinDivertNpClearForcedProfile(VOID)
{
    if (!NpEnterCoreCall()) return;
    WdnpProfileClearForce(&g_np_core.Profile);
    NpLeaveCoreCall();
}

const char *WinDivertNpGetProfileName(VOID)
{
    const char *name;
    if (!NpEnterCoreCall()) return "unknown";
    name = WdnpProfileGetCurrentName(&g_np_core.Profile);
    NpLeaveCoreCall();
    return name;
}

/* ---- JSON diagnostics ---- */
char *WinDivertNpGetProfileJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpProfileStatsJson(&g_np_core.Profile);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetAblationJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpAblationStatsJson(&g_np_core.Ablation);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetAckCompressJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpAckCompressStatsJson(&g_np_core.AckCompress);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetBufferbloatJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpBufferbloatStatsJson(&g_np_core.Bufferbloat);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetCadenceJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpCadenceStatsJson(&g_np_core.Cadence);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetCircuitBreakerJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpCircuitBreakerStatsJson(&g_np_core.CircuitBreaker);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetCongestionFusionJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpCongestionFusionStatsJson(&g_np_core.Fusion);
    NpLeaveCoreCall();
    return result;
}

double WinDivertNpGetCongestionScore(VOID)
{
    double value;
    if (!NpEnterCoreCall()) return 0.0;
    value = WdnpCongestionFusionGetScore(&g_np_core.Fusion);
    NpLeaveCoreCall();
    return value;
}

UINT32 WinDivertNpGetCongestionVerdict(VOID)
{
    UINT32 value;
    if (!NpEnterCoreCall()) return 0;
    value = (UINT32)WdnpCongestionFusionGetVerdict(&g_np_core.Fusion);
    NpLeaveCoreCall();
    return value;
}

char *WinDivertNpGetCrossLayerJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpCrossLayerStatsJson(&g_np_core.CrossLayer);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetDeadlineJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpDeadlineStatsJson(&g_np_core.Deadline);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetFairnessJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpFairnessStatsJson(&g_np_core.Fairness);
    NpLeaveCoreCall();
    return result;
}

UINT8 WinDivertNpGetFeatureBenefit(UINT32 feature_id)
{
    UINT8 value;
    if (!NpEnterCoreCall()) return 0;
    value = WdnpFeatureScorerGetBenefit(&g_np_core.FeatureScorer,
                                        (WDNP_FS_FEATURE_ID)feature_id);
    NpLeaveCoreCall();
    return value;
}

char *WinDivertNpGetFeatureMatrixJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpFeatureMatrixStatsJson(&g_np_core.FeatureMatrix);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetFeatureScorerJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpFeatureScorerStatsJson(&g_np_core.FeatureScorer);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetFingerprintJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpFingerprintStatsJson(&g_np_core.Fingerprint);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetFragmentJson(VOID)
{
    char *buf;
    WDNP_FRAG_STATS st;
    int n;

    if (!NpEnterCoreCall()) return NULL;

    WdnpFragGetStats(&st);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, 512);
    if (!buf) { NpLeaveCoreCall(); return NULL; }

    n = _snprintf_s(buf, 512, _TRUNCATE,
        "{"
        "\"ipv4_fragments\":%lld,"
        "\"ipv6_fragments\":%lld,"
        "\"first_fragments\":%lld,"
        "\"nonfirst_fragments\":%lld,"
        "\"ipv6_ext_walked\":%lld,"
        "\"ipv6_ext_too_many\":%lld,"
        "\"malformed\":%lld"
        "}",
        (long long)InterlockedCompareExchange64(&st.TotalIpv4Fragments, 0, 0),
        (long long)InterlockedCompareExchange64(&st.TotalIpv6Fragments, 0, 0),
        (long long)InterlockedCompareExchange64(&st.TotalFirstFragments, 0, 0),
        (long long)InterlockedCompareExchange64(&st.TotalNonFirstFragments, 0, 0),
        (long long)InterlockedCompareExchange64(&st.TotalIpv6ExtWalked, 0, 0),
        (long long)InterlockedCompareExchange64(&st.TotalIpv6ExtTooMany, 0, 0),
        (long long)InterlockedCompareExchange64(&st.TotalMalformed, 0, 0));

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); NpLeaveCoreCall(); return NULL; }
    NpLeaveCoreCall();
    return buf;
}

char *WinDivertNpGetLossClassifierJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpLossClassifierStatsJson(&g_np_core.LossClassifier);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetPathAnomalyJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpPathAnomalyStatsJson(&g_np_core.PathAnomaly);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetPathTraceJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpPathTraceStatsJson(&g_np_core.PathTrace);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetPlpmtudJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpPlpmtudStatsJson(&g_np_core.Plpmtud);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetPoolJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpPoolStatsJson(&g_np_core.Pool);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetQueueResidenceJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpQueueResidenceStatsJson(&g_np_core.QueueResidence);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetRollbackJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpRollbackStatsJson(&g_np_core.Rollback);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetRsFecJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpRsFecStatsJson(&g_np_core.RsFec);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetShaperJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpShaperStatsJson(&g_np_core.Shaper);
    NpLeaveCoreCall();
    return result;
}

char *WinDivertNpGetTcpInferJson(VOID)
{
    char *result;
    if (!NpEnterCoreCall()) return NULL;
    result = WdnpTcpInferStatsJson(&g_np_core.TcpInfer);
    NpLeaveCoreCall();
    return result;
}

/* ---- Reset ---- */
BOOL WinDivertNpResetFingerprint(VOID)
{
    if (!NpEnterCoreCall()) return FALSE;

    EnterCriticalSection(&g_np_core.Fingerprint.Lock);
    WdnpZero(g_np_core.Fingerprint.Flows,
             sizeof(g_np_core.Fingerprint.Flows));
    g_np_core.Fingerprint.Count = 0;
    InterlockedExchange64(&g_np_core.Fingerprint.TotalClassified, 0);
    InterlockedExchange64(&g_np_core.Fingerprint.TotalReclassified, 0);
    InterlockedExchange64(&g_np_core.Fingerprint.TotalGamingDetected, 0);
    InterlockedExchange64(&g_np_core.Fingerprint.TotalRealtimeDetected, 0);
    LeaveCriticalSection(&g_np_core.Fingerprint.Lock);
    NpLeaveCoreCall();
    return TRUE;
}

BOOL WinDivertNpResetPlpmtud(VOID)
{
    if (!NpEnterCoreCall()) return FALSE;
    WdnpPlpmtudResetAll(&g_np_core.Plpmtud);
    NpLeaveCoreCall();
    return TRUE;
}

BOOL WinDivertNpResetPoolStats(VOID)
{
    if (!NpEnterCoreCall()) return FALSE;
    WdnpPoolResetStats(&g_np_core.Pool);
    NpLeaveCoreCall();
    return TRUE;
}

BOOL WinDivertNpResetRollback(VOID)
{
    if (!NpEnterCoreCall()) return FALSE;
    WdnpRollbackResetAll(&g_np_core.Rollback);
    NpLeaveCoreCall();
    return TRUE;
}

/* ---- Setters ---- */
VOID WinDivertNpSetShaperCapacity(UINT64 capacity_bps)
{
    if (!NpEnterCoreCall()) return;
    WdnpShaperSetCapacity(&g_np_core.Shaper, capacity_bps);
    NpLeaveCoreCall();
}

VOID WinDivertNpSetTunnelOverhead(UINT16 overhead_bytes)
{
    if (!NpEnterCoreCall()) return;
    WdnpPlpmtudSetTunnelOverhead(&g_np_core.Plpmtud, overhead_bytes);
    NpLeaveCoreCall();
}


/* ============================================================ */
/* ★★ CAKE Dequeue — برای relay                                  */
/* ============================================================ */

UINT32 WinDivertNpDequeue(WDNP_DEQUEUED_PKT *out, UINT32 max_out)
{
    WDNP_DEQUEUED_PACKET tmp[64];
    UINT32 n, i, total = 0;
    UINT32 chunk;

    if (!out || max_out == 0) return 0;
    if (!NpEnterCoreCall()) return 0;
    if (!NpEnterDequeueCall()) {
        NpLeaveCoreCall();
        return 0;
    }

    while (total < max_out) {
        chunk = max_out - total;
        if (chunk > 64) chunk = 64;

        n = WdnpCoreDequeue(&g_np_core, tmp, chunk, WdnpNowMs());
        if (n == 0) break;

        for (i = 0; i < n; i++) {
            out[total].PktData  = tmp[i].PktData;
            out[total].PktLen   = tmp[i].PktLen;
            out[total].PaceUs   = tmp[i].PaceUs;
            out[total].FlowHash = tmp[i].FlowHash;
            out[total].ContextId = tmp[i].ContextId;
            out[total].PaceAtNs = tmp[i].PaceAtNs;
            out[total].Dropped = tmp[i].Dropped;
            total++;
        }
    }

    NpLeaveDequeueCall();
    NpLeaveCoreCall();
    return total;
}


/* ============================================================ */
/* ★★ NEW — GameBubble spin-poll wrapper for Relay              */
/* ============================================================ */
/*
 * Relay این تابع را در حلقه‌ی recv خود صدا می‌زند تا بفهمد آیا
 * باید spin-poll کند (non-blocking WinDivertRecv در busy-loop)
 * یا blocking recv. وقتی TRUE برمی‌گرداند، یک game packet به‌زودی
 * می‌رسد و Relay باید آماده منتظر بماند تا kernel wakeup latency
 * (1-15ms) حذف شود.
 *
 * g_np_core در همین فایل static تعریف شده، پس wrapper باید اینجا
 * باشد — نه در windivert_np_gamebubble.c.
 */
/* ============================================================ */
/* GameBubble spin-poll wrappers                                 */
/*                                                              */
/* Each entry participates in NpEnterCoreCall/LeaveCoreCall so  */
/* config reload cannot replace the GameBubble config/state     */
/* while a reader is evaluating a deadline or reporting a poll. */
/* ============================================================ */
BOOL WinDivertNpGameBubbleShouldSpinPollInbound(UINT64 now_us)
{
    BOOL result;
    if (!NpEnterCoreCall()) return FALSE;
    result = WdnpGameBubbleShouldSpinPollDirection(&g_np_core.GameBubble, now_us, FALSE);
    NpLeaveCoreCall();
    return result;
}

BOOL WinDivertNpGameBubbleShouldSpinPollOutbound(UINT64 now_us)
{
    BOOL result;
    if (!NpEnterCoreCall()) return FALSE;
    result = WdnpGameBubbleShouldSpinPollDirection(&g_np_core.GameBubble, now_us, TRUE);
    NpLeaveCoreCall();
    return result;
}

UINT32 WinDivertNpGameBubbleGetSpinWaitMsInbound(UINT64 now_us)
{
    UINT32 wait_ms = 0;
    if (!NpEnterCoreCall()) return 100;
    (VOID)WdnpGameBubbleGetSpinPollDecision(&g_np_core.GameBubble, now_us, FALSE, &wait_ms);
    NpLeaveCoreCall();
    return wait_ms;
}

UINT32 WinDivertNpGameBubbleGetSpinWaitMsOutbound(UINT64 now_us)
{
    UINT32 wait_ms = 0;
    if (!NpEnterCoreCall()) return 100;
    (VOID)WdnpGameBubbleGetSpinPollDecision(&g_np_core.GameBubble, now_us, TRUE, &wait_ms);
    NpLeaveCoreCall();
    return wait_ms;
}

/* One read of the directional deadline returns both wait policy and the
 * exact miss reason, avoiding a race with Tick clearing an expired cache. */
BOOL WinDivertNpGameBubbleGetSpinPollState(UINT64 now_us, BOOL outbound,
                                            UINT32 *wait_ms,
                                            BOOL *deadline_missed)
{
    BOOL spin;
    if (wait_ms) *wait_ms = 100;
    if (deadline_missed) *deadline_missed = FALSE;
    if (!NpEnterCoreCall()) return FALSE;
    spin = WdnpGameBubbleGetSpinPollDecisionEx(
        &g_np_core.GameBubble, now_us, outbound, wait_ms, deadline_missed);
    NpLeaveCoreCall();
    return spin;
}

/* Read the configured cap through the same NP lifecycle guard as other
 * relay-facing GameBubble accessors. Zero deliberately means no cap. */
UINT32 WinDivertNpGameBubbleGetSpinEpisodeMaxUs(BOOL outbound)
{
    UINT32 limit_us = 0;
    (VOID)outbound; /* Reserved for future direction-specific limits. */
    if (!NpEnterCoreCall()) return 0;
    limit_us = g_np_core.Cfg.GameBubble.SpinEpisodeMaxUs;
    if (g_np_core.Cfg.GameBubble.EnableAdaptiveSpinPollDuration) {
        LONG adaptive = outbound ?
            InterlockedCompareExchange(&g_np_core.GameBubble.TxAdaptiveSpinDurationUs, 0, 0) :
            InterlockedCompareExchange(&g_np_core.GameBubble.RxAdaptiveSpinDurationUs, 0, 0);
        if (adaptive > 0 && (limit_us == 0 || (UINT32)adaptive < limit_us))
            limit_us = (UINT32)adaptive;
    }
    NpLeaveCoreCall();
    return limit_us;
}

/* Read the GameBubble hard spin limits under the NP lifecycle guard.
 * A zero duration means unlimited; the iteration cap is always positive. */
UINT32 WinDivertNpGameBubbleGetSpinPollMaxIter(VOID)
{
    UINT32 value = 8000u;
    if (!NpEnterCoreCall()) return value;
    value = g_np_core.Cfg.GameBubble.SpinPollMaxIter;
    NpLeaveCoreCall();
    return value ? value : 1u;
}

UINT32 WinDivertNpGameBubbleGetSpinPollMaxDurationUs(VOID)
{
    UINT32 value = 0;
    if (!NpEnterCoreCall()) return 0;
    value = g_np_core.Cfg.GameBubble.SpinPollMaxDurationUs;
    NpLeaveCoreCall();
    return value;
}

/* Zero preserves the current thread priority; callers restore the captured
 * priority when the corresponding spin episode ends. */
BOOL WinDivertNpGameBubbleGetSpinPollCpuBudget(UINT32 *budget_us, UINT32 *window_ms)
{
    BOOL enabled = FALSE;
    if (budget_us) *budget_us = 0;
    if (window_ms) *window_ms = 1000;
    if (!NpEnterCoreCall()) return FALSE;
    enabled = g_np_core.Cfg.GameBubble.EnableSpinPollCpuBudget;
    if (budget_us) *budget_us = g_np_core.Cfg.GameBubble.SpinPollCpuBudgetUsPerWindow;
    if (window_ms) *window_ms = g_np_core.Cfg.GameBubble.SpinPollCpuBudgetWindowMs;
    NpLeaveCoreCall();
    return enabled;
}

LONG WinDivertNpGameBubbleGetSpinEpisodePriority(VOID)
{
    LONG priority = 0;
    if (!NpEnterCoreCall()) return 0;
    priority = g_np_core.Cfg.GameBubble.SpinEpisodePriority;
    NpLeaveCoreCall();
    return priority;
}

BOOL WinDivertNpGameBubbleGetSpinUsefulDeferred(VOID)
{
    BOOL deferred = TRUE;
    if (!NpEnterCoreCall()) return TRUE;
    deferred = g_np_core.Cfg.GameBubble.SpinUsefulDeferred;
    NpLeaveCoreCall();
    return deferred;
}

VOID WinDivertNpGameBubbleReportSpinPollEpisode(BOOL outbound, BOOL useful,
                                                 UINT32 empty_polls,
                                                 UINT32 busy_us)
{
    if (!NpEnterCoreCall()) return;
    WdnpGameBubbleReportSpinPollEpisode(&g_np_core.GameBubble, outbound, useful,
                                        empty_polls, busy_us);
    NpLeaveCoreCall();
}

VOID WinDivertNpGameBubbleReportSpinPollEpisodeEx(BOOL outbound, BOOL useful,
                                                   BOOL missed, UINT32 empty_polls,
                                                   UINT32 busy_us)
{
    if (!NpEnterCoreCall()) return;
    WdnpGameBubbleReportSpinPollEpisodeEx(&g_np_core.GameBubble, outbound,
                                          useful, missed, empty_polls, busy_us);
    NpLeaveCoreCall();
}

BOOL WinDivertNpGameBubbleShouldSpinPoll(UINT64 now_us)
{
    return WinDivertNpGameBubbleShouldSpinPollInbound(now_us) ||
           WinDivertNpGameBubbleShouldSpinPollOutbound(now_us);
}

UINT32 WinDivertNpGameBubbleGetSpinWaitMs(UINT64 now_us)
{
    UINT32 inbound = WinDivertNpGameBubbleGetSpinWaitMsInbound(now_us);
    UINT32 outbound = WinDivertNpGameBubbleGetSpinWaitMsOutbound(now_us);
    return (inbound < outbound) ? inbound : outbound;
}

/* ============================================================ */
/* Debug: install/uninstall a manual test core (optional)        */
/* ============================================================ */

BOOL WinDivertNpForceEnable(VOID)
{
    NpEnsureLock();
    EnterCriticalSection(&g_np_init_lock);

    if (g_np_inited) {
        LeaveCriticalSection(&g_np_init_lock);
        return TRUE;
    }

    g_np_core.Cfg.Enabled = TRUE;
    if (!WdnpCoreInit(&g_np_core, NULL)) {
        LeaveCriticalSection(&g_np_init_lock);
        return FALSE;
    }
    InterlockedExchange(&g_np_inited, 1);

    LeaveCriticalSection(&g_np_init_lock);
    return TRUE;
}