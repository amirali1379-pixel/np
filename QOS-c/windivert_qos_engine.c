/* ═══════════════════════════════════════════════════════════════════════
 *  windivert_qos_engine.c
 *
 *  QoS Engine — Legacy Bridge / Compatibility Shim
 *
 *  این فایل:
 *      - API قدیمی (WqeInit / WqeShutdown / WqeProcess) را حفظ می‌کند
 *      - به wqe_core (موتور جدید) متصل می‌شود
 *      - با relay_core یکپارچه می‌شود
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* When this file is compiled as part of the WinDivert DLL itself (not as
 * an external consumer of the DLL), we must NOT mark WinDivert* symbols
 * as __declspec(dllimport) — that would cause LNK4217 ("symbol defined in
 * windivert.obj is imported by windivert_qos_engine.obj"). Defining
 * WINDIVERTEXPORT to plain `extern` before including windivert.h makes
 * the declarations match the actual definitions in windivert.c. */
#define WINDIVERTEXPORT extern
#include "windivert.h"

#include "relay/windivert_qos_engine.h"

/* Relay owns the NP/CAKE stage for QoS-deferred packets. */
extern BOOL WinDivertRelaySendQueuedPacket(HANDLE wd, const void *pkt,
                                            UINT len, UINT *wlen,
                                            WINDIVERT_ADDRESS *addr,
                                            void *user);
#include "relay/qos_engine/wqe_util.h"   /* ← این خط رو اضافه کن */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Global Bridge State
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct QOS_BRIDGE_STATE_S {
    volatile LONG     initialized;
    volatile LONG     shutting_down;

    HANDLE            wd_handle_out;
    HANDLE            wd_handle_in;

    char              config_path[MAX_PATH];
    char              profiles_dir[MAX_PATH];

    /* ★ function pointer خام — نه typedef داخل struct */
    BOOL (*send_fn)(HANDLE wd, const void *pkt,
                     UINT len, UINT *wlen,
                     WINDIVERT_ADDRESS *addr,
                     void *user);
    void             *send_user;

    volatile LONG64   pkts_seen;
    volatile LONG64   pkts_forwarded;
    volatile LONG64   pkts_dropped;
    volatile LONG64   pkts_queued;
    volatile LONG64   pkts_redirected;
    volatile LONG64   pkts_modified;
    volatile LONG64   send_errors;

    WQE_TIME_MS       start_ms;
} QOS_BRIDGE_STATE;

static QOS_BRIDGE_STATE g_bridge = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Logging helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static void bridge_log(const char *fmt, ...) {
    va_list ap;
    char buf[1024];
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    if (WqeCoreIsRunning()) {
        WqeLog(WQE_LOG_INFO, "[QoS-Bridge] %s", buf);
    } else {
        OutputDebugStringA("[QoS-Bridge] ");
        OutputDebugStringA(buf);
        OutputDebugStringA("\n");
    }
}

/* ★ امضای درست برای WQE_ERROR_FN */
static VOID bridge_error_cb(int code, const char *msg, void *user) {
    (VOID)user;
    if (WqeCoreIsRunning()) {
        WqeLog(WQE_LOG_ERR, "[QoS-Bridge] ERROR %d: %s",
                code, msg ? msg : "(null)");
    } else {
        char buf[512];
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                     "[QoS-Bridge] ERROR %d: %s\n", code, msg ? msg : "?");
        OutputDebugStringA(buf);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Send Callback (deferred send از scheduler)
 * ═══════════════════════════════════════════════════════════════════════ */

static BOOL bridge_send_desc(const WQE_SEND_DESC *desc, void *user) {
    (VOID)user;
    if (!desc || !desc->pkt || desc->len == 0) {
        InterlockedIncrement64(&g_bridge.send_errors);
        WQE_ERR_RL("send_bad_desc", 20,
                   "send rejected: bad desc (pkt=%p len=%u)",
                   desc ? (void*)desc->pkt : NULL,
                   desc ? desc->len : 0);
        return FALSE;
    }

    if (!desc->addr) {
        InterlockedIncrement64(&g_bridge.send_errors);
        WQE_ERR_RL("send_no_addr", 20,
                   "send rejected: NULL addr len=%u line=%u",
                   desc->len, desc->line_id);
        return FALSE;
    }

    /* A scheduler worker can drain IN and OUT concurrently. Never use one
     * mutable global handle: choose the handle from the queued packet's
     * preserved WinDivert direction metadata. */
    HANDLE wd = desc->addr->Outbound
        ? (HANDLE)InterlockedCompareExchangePointer(
              (PVOID volatile *)&g_bridge.wd_handle_out, NULL, NULL)
        : (HANDLE)InterlockedCompareExchangePointer(
              (PVOID volatile *)&g_bridge.wd_handle_in, NULL, NULL);

    if (!wd || wd == INVALID_HANDLE_VALUE) {
        InterlockedIncrement64(&g_bridge.send_errors);
        WQE_ERR_RL("send_no_handle", 20,
                   "send rejected: no %s wd_handle",
                   desc->addr->Outbound ? "OUT" : "IN");
        return FALSE;
    }

    UINT written = 0;
    BOOL ok = FALSE;
    DWORD werr = 0;

    if (g_bridge.send_fn) {
        ok = g_bridge.send_fn(wd, desc->pkt, desc->len,
                                &written, desc->addr,
                                g_bridge.send_user);
        if (!ok) werr = GetLastError();
    } else {
        SetLastError(0);
        ok = WinDivertRelaySendQueuedPacket(wd, desc->pkt, desc->len,
                                             &written, desc->addr, NULL);
        if (!ok) werr = GetLastError();
    }

    if (!ok) {
        InterlockedIncrement64(&g_bridge.send_errors);
        WQE_ERR_RL("send_fail", 20,
                   "WinDivertSend FAILED len=%u written=%u line=%u "
                   "copies=%u delay=%ums lasterr=%lu",
                   desc->len, written, desc->line_id,
                   desc->copies, desc->delay_ms,
                   (unsigned long)werr);
        return FALSE;
    }

    InterlockedIncrement64(&g_bridge.pkts_forwarded);
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — WqeInit
 * ═══════════════════════════════════════════════════════════════════════ */

BOOL WqeInit(const char *config_path) {
    if (InterlockedCompareExchange(&g_bridge.initialized, 0, 0)) {
        return TRUE;
    }

    memset(&g_bridge, 0, sizeof(g_bridge));
    g_bridge.start_ms = GetTickCount64();
    g_bridge.wd_handle_out = INVALID_HANDLE_VALUE;
    g_bridge.wd_handle_in = INVALID_HANDLE_VALUE;

    /* config path */
    if (config_path && config_path[0]) {
        WqeStrCopy(g_bridge.config_path,
                    sizeof(g_bridge.config_path), config_path);
    } else {
        WqeStrCopy(g_bridge.config_path,
                    sizeof(g_bridge.config_path),
                    "PacketConfig\\qos_rules.ini");
    }

    /* profiles_dir = dirname(config) + "\profiles" */
    {
        const char *slash = strrchr(g_bridge.config_path, '\\');
        if (!slash) slash = strrchr(g_bridge.config_path, '/');
        if (slash) {
            size_t dir_len = (size_t)(slash - g_bridge.config_path);
            if (dir_len < sizeof(g_bridge.profiles_dir) - 16) {
                memcpy(g_bridge.profiles_dir,
                        g_bridge.config_path, dir_len);
                g_bridge.profiles_dir[dir_len] = 0;
                WqeStrCat(g_bridge.profiles_dir,
                            sizeof(g_bridge.profiles_dir),
                            "\\profiles");
            }
        } else {
            WqeStrCopy(g_bridge.profiles_dir,
                        sizeof(g_bridge.profiles_dir), "profiles");
        }
    }

    /* ─── QoS Options ─── */
    WQE_OPTIONS opts;
    memset(&opts, 0, sizeof(opts));

    opts.config_path = g_bridge.config_path;
    opts.profiles_dir = g_bridge.profiles_dir;
    opts.default_profile = "balanced";
    opts.log_path = "qos_engine.log";
    opts.log_level = WQE_LOG_INFO;

    opts.enable_dpi = 1;
    opts.enable_features = 1;
    opts.enable_periodicity = 1;
    opts.enable_classify = 1;
    opts.enable_crossflow = 1;
    opts.enable_sched = 1;          /* scheduler روشن — delay/jitter کار می‌کنه */
    opts.enable_lines = 1;
    opts.enable_policy = 1;
    opts.enable_stealth = 1;
    opts.enable_stats = 1;
    opts.enable_profiles = 1;

    opts.enable_scheduler_thread = 1;
    opts.enable_tick_thread = 1;
    opts.enable_export_thread = 0;
    opts.enable_control_pipe = 0;
    opts.control_pipe_name = "\\\\.\\pipe\\wqe_control";

    opts.fail_open = 1;
    opts.log_startup = 1;
    opts.bench_mode = 0;
    opts.worker_threads = 1;
    opts.max_flows = 0;

    /* ★ Drop diagnostics */
    opts.log_drops_verbose = 0;   /* 1 کن تا هر drop جدا لاگ شود */
    opts.log_drops_samples = 5;   /* ۵ نمونه اول هر دلیل کامل لاگ */

    bridge_log("Initializing QoS Engine (config=%s)...",
                g_bridge.config_path);

    WQE_STATUS status = WqeCoreInit(&opts);
    if (status != WQE_OK) {
        char msg[128];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                     "WqeCoreInit failed: %d", (int)status);
        bridge_error_cb((int)status, msg, NULL);
        return FALSE;
    }

    /* ★★ BUG FIX: اگر Core به‌خاطر enabled=0 خودش را disabled
     *     کرده، bridge هم نباید initialized شود. در غیر این صورت
     *     WqeProcessBridge اجرا می‌شود ولی WqeCoreProcessInternal
     *     فوراً PASS برمی‌گرداند — یعنی QoS «روشن» است ولی هیچ
     *     کاری نمی‌کند. حالا صریحاً چک می‌کنیم. */
    {
        const WQE_CONFIG *cur = WqeConfigGet();
        if (cur && !cur->global.enabled) {
            bridge_log("QoS disabled by config ([Global] enabled=0) — "
                        "bridge not initialized");
            return TRUE;   /* موفق، ولی initialized=0 */
        }
    }

    /* wire callbacks */
    WqeSetSendDescCallback(bridge_send_desc, NULL);
    WqeSetErrorCallback(bridge_error_cb, NULL);

    InterlockedExchange(&g_bridge.initialized, 1);

    bridge_log("QoS Engine initialized OK (rules=%u)",
                WqeConfigRuleCount());

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — WqeShutdown
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeShutdown(VOID) {
    if (!InterlockedCompareExchange(&g_bridge.initialized, 0, 0)) {
        return;
    }

    InterlockedExchange(&g_bridge.shutting_down, 1);
    bridge_log("Shutting down QoS Engine...");

    WqeCoreShutdown();
    InterlockedExchangePointer((PVOID volatile *)&g_bridge.wd_handle_out,
                               (PVOID)INVALID_HANDLE_VALUE);
    InterlockedExchangePointer((PVOID volatile *)&g_bridge.wd_handle_in,
                               (PVOID)INVALID_HANDLE_VALUE);

    InterlockedExchange(&g_bridge.initialized, 0);
    InterlockedExchange(&g_bridge.shutting_down, 0);

    bridge_log("QoS Engine shutdown complete");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — WqeProcessBridge (۶-آرگ — relay)
 *
 *  ★ این تابع WqeCoreProcessInternal رو صدا می‌زنه (۸-آرگ core)
 *    نه WqeProcess (۹-آرگ core) — که self-recursion می‌شه.
 *
 *  Renamed from WqeProcess() to WqeProcessBridge() to avoid a name
 *  clash with the canonical 9-arg WqeProcess() defined in wqe_core.c.
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_RESULT WqeProcessBridge(UINT8 *pkt, UINT *len,
                              WINDIVERT_ADDRESS *addr,
                              HANDLE wd_handle,
                              BOOL is_outbound,
                              UINT *out_copies) {
    if (out_copies) *out_copies = 1;

    if (!pkt || !len || !addr) return WQE_RESULT_PASS;
    if (!InterlockedCompareExchange(&g_bridge.initialized, 0, 0))
        return WQE_RESULT_PASS;
    if (InterlockedCompareExchange(&g_bridge.shutting_down, 0, 0))
        return WQE_RESULT_PASS;

    InterlockedIncrement64(&g_bridge.pkts_seen);

    if (is_outbound) {
        InterlockedExchangePointer((PVOID volatile *)&g_bridge.wd_handle_out,
                                   (PVOID)wd_handle);
    } else {
        InterlockedExchangePointer((PVOID volatile *)&g_bridge.wd_handle_in,
                                   (PVOID)wd_handle);
    }

    uint32_t line_id = UINT32_MAX;
    line_id = WqeOnWinDivertRecv(addr, pkt, *len);

    WQE_PROCESS_RESULT result;
    memset(&result, 0, sizeof(result));
    result.line_id = line_id;
    result.fallback_line_id = UINT32_MAX;
    result.copies = 1;
    result.len_out = *len;

    WQE_RESULT rc = WqeCoreProcessInternal(pkt, len, addr, wd_handle,
                                             is_outbound ? 1 : 0,
                                             line_id, 0, &result);

    switch (rc) {
    case WQE_RESULT_PASS:
        InterlockedIncrement64(&g_bridge.pkts_forwarded);
        break;
    case WQE_RESULT_DROP:
        InterlockedIncrement64(&g_bridge.pkts_dropped);
        break;
    case WQE_RESULT_MULTI:
        InterlockedIncrement64(&g_bridge.pkts_forwarded);
        break;
    case WQE_RESULT_MODIFIED:
        InterlockedIncrement64(&g_bridge.pkts_modified);
        InterlockedIncrement64(&g_bridge.pkts_forwarded);
        break;
    case WQE_RESULT_QUEUED:
        InterlockedIncrement64(&g_bridge.pkts_queued);
        break;
    case WQE_RESULT_REDIRECT:
        InterlockedIncrement64(&g_bridge.pkts_redirected);
        InterlockedIncrement64(&g_bridge.pkts_forwarded);
        break;
    case WQE_RESULT_SPLIT:
        InterlockedIncrement64(&g_bridge.pkts_forwarded);
        break;
    default:
        break;
    }

    if (out_copies && result.copies > 0) *out_copies = result.copies;

    return rc;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — WqeSetSendCallback
 * ═══════════════════════════════════════════════════════════════════════ */

BOOL WqeSetSendCallback(QOS_BRIDGE_SEND_CB fn, void *user) {
    if (InterlockedCompareExchange(&g_bridge.initialized, 0, 0)) {
        return FALSE;
    }
    g_bridge.send_fn = (BOOL (*)(HANDLE, const void*, UINT, UINT*,
                                   WINDIVERT_ADDRESS*, void*))fn;
    g_bridge.send_user = user;
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Stats API
 * ═══════════════════════════════════════════════════════════════════════ */

BOOL WqeGetBridgeStats(QOS_BRIDGE_STATS *out) {
    if (!out) return FALSE;
    memset(out, 0, sizeof(*out));

    out->uptime_ms = GetTickCount64() - g_bridge.start_ms;
    out->pkts_seen = (UINT64)InterlockedCompareExchange64(
                        &g_bridge.pkts_seen, 0, 0);
    out->pkts_forwarded = (UINT64)InterlockedCompareExchange64(
                            &g_bridge.pkts_forwarded, 0, 0);
    out->pkts_dropped = (UINT64)InterlockedCompareExchange64(
                        &g_bridge.pkts_dropped, 0, 0);
    out->pkts_queued = (UINT64)InterlockedCompareExchange64(
                        &g_bridge.pkts_queued, 0, 0);
    out->pkts_redirected = (UINT64)InterlockedCompareExchange64(
                            &g_bridge.pkts_redirected, 0, 0);
    out->pkts_modified = (UINT64)InterlockedCompareExchange64(
                            &g_bridge.pkts_modified, 0, 0);
    out->send_errors = (UINT64)InterlockedCompareExchange64(
                        &g_bridge.send_errors, 0, 0);
    out->running = WqeCoreIsRunning() ? TRUE : FALSE;
    out->rule_count = WqeConfigRuleCount();

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Legacy stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeGetStats(UINT64 *total, UINT64 *dropped,
                  UINT64 *duplicated, UINT64 *queued) {
    if (total) *total = (UINT64)InterlockedCompareExchange64(
                            &g_bridge.pkts_seen, 0, 0);
    if (dropped) *dropped = (UINT64)InterlockedCompareExchange64(
                            &g_bridge.pkts_dropped, 0, 0);
    if (duplicated) *duplicated = 0;
    if (queued) *queued = (UINT64)InterlockedCompareExchange64(
                            &g_bridge.pkts_queued, 0, 0);
}

BOOL WqeGetRuleStatsBridge(LPVOID out, UINT32 max) {
    if (!out || max == 0) return FALSE;
    uint32_t n = WqeGetRuleStatsEx((struct WQE_STATS_RULE_S *)out, max);
    return n > 0 ? TRUE : FALSE;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — WqeDumpBridgeState
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeDumpBridgeState(VOID) {
    QOS_BRIDGE_STATS stats;
    WqeGetBridgeStats(&stats);

    bridge_log("═══════════════════════════════════════");
    bridge_log("  QoS Bridge State");
    bridge_log("═══════════════════════════════════════");
    bridge_log("  running: %s", stats.running ? "yes" : "no");
    bridge_log("  uptime: %llu ms", (unsigned long long)stats.uptime_ms);
    bridge_log("  rules loaded: %u", stats.rule_count);
    bridge_log("  pkts seen: %llu", (unsigned long long)stats.pkts_seen);
    bridge_log("  pkts forwarded: %llu",
                (unsigned long long)stats.pkts_forwarded);
    bridge_log("  pkts dropped: %llu",
                (unsigned long long)stats.pkts_dropped);
    bridge_log("  pkts queued: %llu",
                (unsigned long long)stats.pkts_queued);
    bridge_log("  send errors: %llu",
                (unsigned long long)stats.send_errors);
    bridge_log("═══════════════════════════════════════");
}

const char *WqeGetBridgeVersion(VOID) {
    return "2.0.0";
}