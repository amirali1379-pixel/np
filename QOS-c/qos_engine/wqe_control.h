/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_control.h
 *
 *  QoS Engine — Runtime control plane (named-pipe IPC + JSON RPC).
 *
 *  این هدر API عمومیِ ماژول کنترل رو تعریف می‌کنه:
 *      - WqeControlInit / WqeControlShutdown: از WqeCoreInit
 *      - WqeControlRegister: ثبت handler برای path دلخواه
 *      - WqeControlSet*      : هات‌پچ field ها (rule / global / sched / ...)
 *      - WqeControlGet*Json   : پرس‌وجوی وضعیت به‌صورت JSON
 *      - WqeControlDispatch  : اجرای مستقیم یک JSON request
 *
 *  پیاده‌سازی در wqe_control.c هست و فقط همین هدر رو include می‌کنه.
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_CONTROL_H
#define WQE_CONTROL_H

#include "wqe_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* WQE_CONTROL_PIPE_MAX_NAME is defined in wqe_types.h to keep all
 * engine-wide limits in one place. Don't redefine it here. */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Types
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * JSON request/response handler callback.
 *
 *   path     : dotted path that was registered (e.g. "stats.current")
 *   in_json  : input JSON document (may be NULL for GET-style requests)
 *   out_buf  : caller-provided buffer for the response JSON document
 *   out_sz   : capacity of out_buf, in bytes
 *   user     : opaque pointer registered with WqeControlRegister
 *
 * Returns WQE_OK on success, WQE_ERR_* on failure.
 */
typedef WQE_STATUS (*WQE_JSON_HANDLER)(const char *path,
                                         const char *in_json,
                                         char *out_buf,
                                         uint32_t out_sz,
                                         void *user);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Initialize the control plane. If pipe_name is non-NULL, a named-pipe
 * server is created and a worker thread is started to service clients.
 * If pipe_name is NULL, only the in-process API is enabled (no IPC).
 *
 * Safe to call more than once; subsequent calls are no-ops.
 */
WQE_STATUS  WqeControlInit(const char *pipe_name);

/* Tear down: stops the worker thread, closes the pipe, frees handlers. */
VOID        WqeControlShutdown(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Handler registration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Register a handler for a given dotted path.
 *   path : e.g. "stats.current", "rules.list", "flows.active"
 *   h    : callback invoked when a request matches this path
 *   user : opaque pointer passed back to the callback
 *
 * Returns WQE_ERR_FULL if all handler slots are taken.
 */
WQE_STATUS  WqeControlRegister(const char *path,
                                 WQE_JSON_HANDLER h,
                                 void *user);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Field setters (called from IPC dispatch and from
 *             the in-process API)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeControlSetRuleField(uint32_t rule_id,
                                      const char *key, const char *value);
WQE_STATUS  WqeControlSetGlobalField(const char *key, const char *value);
WQE_STATUS  WqeControlSetDetectionFlag(const char *flag, int value);
WQE_STATUS  WqeControlSetAqmField(const char *key, const char *value);
WQE_STATUS  WqeControlSetSchedField(const char *key, const char *value);
WQE_STATUS  WqeControlSetLineField(uint32_t line_id,
                                      const char *key, const char *value);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Getters (JSON output)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Produce a JSON document describing engine status (counters, uptime,
 * active rules / flows / lines). The buffer must be at least 64 bytes.
 */
WQE_STATUS  WqeControlGetStatusJson(char *out, uint32_t out_sz);

/* JSON list of all configured rules. */
WQE_STATUS  WqeControlGetRulesJson(char *out, uint32_t out_sz);

/* JSON list of currently-active flows. */
WQE_STATUS  WqeControlGetFlowsJson(char *out, uint32_t out_sz);

/* JSON dump of the control plane's own counters (requests_total,
 * requests_ok, requests_err, events_broadcast). */
WQE_STATUS  WqeControlStatsJson(char *out, uint32_t out_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Dispatch
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Dispatch a JSON-RPC-style request string.
 *
 *   request_json : NUL-terminated JSON document (object with "path"
 *                  and optional "args" fields)
 *   resp         : caller-provided buffer for the response JSON
 *   resp_sz      : capacity of resp, in bytes
 *
 * Returns WQE_OK on success, WQE_ERR_* on parse/dispatch failure.
 */
WQE_STATUS  WqeControlDispatch(const char *request_json,
                                 char *resp, uint32_t resp_sz);

#ifdef __cplusplus
}
#endif

#endif /* WQE_CONTROL_H */
