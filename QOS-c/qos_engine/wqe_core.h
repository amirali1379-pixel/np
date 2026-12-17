/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_core.h
 *
 *  QoS Engine — Main API / Entry point.
 *
 *  این فایل، نقطه‌ی ورود اصلی به QoS Engine است. تمام ماژول‌های دیگر
 *  را یکپارچه می‌کند و API سطح-بالا برای کاربر فراهم می‌کند.
 *
 *  معماری کلی:
 *
 *      ┌─────────────────────────────────────────────────────────┐
 *      │                     WqeInit()                           │
 *      │  ┌───────────────────────────────────────────────────┐  │
 *      │  │  Subsystems (به ترتیب راه‌اندازی):                │  │
 *      │  │   1. WqeUtilInit      (logging, rand, timer)     │  │
 *      │  │   2. WqeConfigLoad    (INI/JSON)                 │  │
 *      │  │   3. WqeParserInit    (packet parsing)           │  │
 *      │  │   4. WqeFlowInit      (flow tracking)            │  │
 *      │  │   5. WqeDpiInit       (SNI/JA3/DNS)              │  │
 *      │  │   6. WqeFeaturesInit  (109 features)             │  │
 *      │  │   7. WqePeriodInit    (tick detection)           │  │
 *      │  │   8. WqeScoreInit     (scoring)                  │  │
 *      │  │   9. WqeClassifyInit  (classification)           │  │
 *      │  │  10. WqeCrossflowInit (multi-flow)               │  │
 *      │  │  11. WqeAqmInit       (AQM algorithms)           │  │
 *      │  │  12. WqeSchedInit     (scheduler)                │  │
 *      │  │  13. WqeShaperInit    (shaping)                  │  │
 *      │  │  14. WqePacingInit    (pacing)                   │  │
 *      │  │  15. WqeLineInit      (multi-WAN)                │  │
 *      │  │  16. WqePolicyInit    (rule engine)              │  │
 *      │  │  17. WqeStealthInit   (anti-DPI)                 │  │
 *      │  │  18. WqeAdaptInit     (adaptive tuning)          │  │
 *      │  │  19. WqeStatsInit     (observability)            │  │
 *      │  │  20. WqeProfilesInit  (profiles)                 │  │
 *      │  │  21. WqeControlInit   (runtime API)              │  │
 *      │  └───────────────────────────────────────────────────┘  │
 *      │  ┌───────────────────────────────────────────────────┐  │
 *      │  │  Threads:                                         │  │
 *      │  │   - Scheduler thread (drain queues)              │  │
 *      │  │   - Tick thread (1 Hz periodic tasks)            │  │
 *      │  │   - Export thread (stats export)                 │  │
 *      │  │   - Control thread (IPC)                          │  │
 *      │  └───────────────────────────────────────────────────┘  │
 *      └─────────────────────────────────────────────────────────┘
 *                              │
 *                              ▼
 *      ┌─────────────────────────────────────────────────────────┐
 *      │  Per-packet processing:                                 │
 *      │                                                         │
 *      │      WqeProcess(pkt, len, addr, ...)                    │
 *      │          ├── WqeParse          (L2/L3/L4)               │
 *      │          ├── WqeFlowGet        (flow lookup)            │
 *      │          ├── WqeDpiProbe       (SNI, JA3, DNS)          │
 *      │          ├── WqeFeatUpdate     (feature extraction)     │
 *      │          ├── WqeClassify       (multi-signal classify)  │
 *      │          ├── WqePolicyEvaluate (rule engine)            │
 *      │          ├── WqeStealthDecide  (anti-DPI decision)      │
 *      │          ├── WqePolicyApply*   (modifications)          │
 *      │          ├── WqeShaperProcess  (shaping/policing)       │
 *      │          ├── WqeSchedEnqueue   (scheduling)             │
 *      │          ├── WqePacingDecide   (pacing)                 │
 *      │          ├── WqeLineSelect     (multi-WAN)              │
 *      │          └── WqeStats*         (record)                 │
 *      └─────────────────────────────────────────────────────────┘
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_CORE_H
#define WQE_CORE_H

#include "wqe_types.h"
#include "wqe_config.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Version
 * ═══════════════════════════════════════════════════════════════════════ */

#define WQE_CORE_VERSION_MAJOR      WQE_VERSION_MAJOR
#define WQE_CORE_VERSION_MINOR      WQE_VERSION_MINOR
#define WQE_CORE_VERSION_PATCH      WQE_VERSION_PATCH
#define WQE_CORE_VERSION            WQE_VERSION_STRING
#define WQE_CORE_ABI                WQE_ABI_TOKEN

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Initialization options
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_OPTIONS_S {
    /* ─── Config ─── */
    const char  *config_path;           /* qos_rules.ini */
    const char  *profiles_dir;          /* profiles/ */
    const char  *default_profile;       /* "balanced" */

    /* ─── Logging ─── */
    const char  *log_path;              /* wqe.log */
    int          log_level;             /* WQE_LOG_LEVEL */

    /* ─── WinDivert handle ─── */
    /*
     * If wd_handle is NULL, the engine will use the process-wide handle
     * via a callback. If provided, the engine sends via it.
     */
    HANDLE       wd_handle;

    /* ─── Callbacks ─── */
    /*
     * Send packet callback. Called by the scheduler when a packet is
     * ready to be sent. If NULL, engine uses WinDivertSend directly
     * on wd_handle.
     */
    BOOL (*send_fn)(HANDLE wd, const void *pkt, UINT len,
                     UINT *wlen, WINDIVERT_ADDRESS *addr,
                     void *user);
    void        *send_user;

    /*
     * Receive filter callback — called at init to install a WinDivert
     * filter. If NULL, engine assumes caller manages WinDivertRecv.
     */
    BOOL (*filter_fn)(HANDLE wd, const char *filter,
                       int priority, void *user);
    void         *filter_user;
    const char   *wd_filter;

    /* ─── Threading ─── */
    int          enable_scheduler_thread;
    int          enable_tick_thread;
    int          enable_export_thread;
    int          enable_control_pipe;
    const char  *control_pipe_name;

    /* ─── Subsystems toggles ─── */
    int          enable_dpi;
    int          enable_features;
    int          enable_periodicity;
    int          enable_classify;
    int          enable_crossflow;
    int          enable_sched;
    int          enable_lines;
    int          enable_policy;
    int          enable_stealth;
    int          enable_stats;
    int          enable_profiles;

    /* ─── Performance ─── */
    int          fast_mode;              /* skip non-essential checks */
    uint32_t     max_flows;
    uint32_t     worker_threads;

    /* ─── Fail behavior ─── */
    int          fail_open;              /* if processing fails → send as-is */
    int          log_startup;            /* log each subsystem init */
    int          bench_mode;             /* benchmark: no thread spawns */

    /* ─── Drop diagnostics ─── */
    int          log_drops_verbose;      /* 0=rate-limited, 1=every drop */
    int          log_drops_samples;      /* how many full logs per reason (def 5) */
} WQE_OPTIONS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Engine handle
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_ENGINE_S WQE_ENGINE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Per-packet processing result
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROCESS_RESULT_S {
    /* ─── Action ─── */
    uint8_t      result;                /* WQE_RESULT_* */
    uint8_t      flags;                 /* WQE_PR_* */
    uint8_t      drop_reason;           /* WQE_DROP_REASON (اگر DROP شد) */
    uint8_t      _pad;

    /* ─── Copies ─── */
    uint32_t     copies;                /* 1 = original only */

    /* ─── Routing ─── */
    uint32_t     line_id;               /* selected egress line */
    uint32_t     fallback_line_id;

    /* ─── Modification info ─── */
    uint32_t     len_out;               /* length after modification */
    int          modified;              /* 1 if packet changed */

    /* ─── Debug ─── */
    uint32_t     rule_id;               /* matched rule */
    uint32_t     class_id;              /* WQE_CLASS */
    uint32_t     process_us;            /* total time */

    /* ─── Drop diagnostics ─── */
    uint32_t     drop_rule_id;          /* rule که drop کرد (0=n/a) */
    uint32_t     drop_value;            /* مقدار واقعی */
    uint32_t     drop_threshold;        /* آستانه */
    char         drop_detail[96];       /* توضیح اضافی */

    /* ─── Second packet (split/dup) ─── */
    uint8_t     *extra_pkt;             /* caller-owned buffer */
    uint32_t     extra_len;

    /* ─── Delay info (if queued) ─── */
    uint32_t     delay_ms;
} WQE_PROCESS_RESULT;

#define WQE_PR_FAST_LANE             (1u << 0)
#define WQE_PR_DEADLINE              (1u << 1)
#define WQE_PR_REORDERED             (1u << 2)
#define WQE_PR_CORRUPTED             (1u << 3)
#define WQE_PR_SPLIT                 (1u << 4)
#define WQE_PR_MODIFIED              (1u << 5)
#define WQE_PR_DUPLICATED            (1u << 6)
#define WQE_PR_SHAPED                (1u << 7)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Lifecycle API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Initialize the QoS engine.
 *
 *   opts : initialization options (NULL = use defaults)
 *
 * Returns WQE_OK on success.
 *
 * On failure, no resources are held (safe to retry).
 */
WQE_STATUS  WqeCoreInit(const WQE_OPTIONS *opts);

/*
 * Shutdown the engine.
 * Flushes queues, stops threads, releases resources.
 *
 * Safe to call multiple times.
 */
VOID        WqeCoreShutdown(VOID);

/*
 * Check if engine is initialized and running.
 */
BOOL        WqeCoreIsRunning(VOID);

/*
 * Get engine handle (for use with lower-level APIs).
 */
WQE_ENGINE *WqeCoreGetEngine(VOID);

/* Get the engine start timestamp (set at successful WqeCoreInit). */
WQE_TIME_MS  WqeCoreStartTime(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Per-packet processing (the hot path)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Process a single packet through the entire QoS pipeline.
 *
 *   pkt          : raw packet buffer (may be modified in-place)
 *   len          : packet length (may be updated)
 *   addr         : WinDivert address (may be modified: ifidx)
 *   wd_handle    : WinDivert handle for deferred sends
 *   is_outbound  : 1 if leaving the host
 *   line_id      : ingress line (UINT32_MAX if unknown)
 *   out_copies   : receives number of copies to send (>= 1)
 *   out_line_id  : receives selected egress line
 *   result       : optional; receives detailed result
 *
 * Returns one of:
 *   WQE_RESULT_PASS      — forward as-is immediately
 *   WQE_RESULT_DROP      — drop the packet
 *   WQE_RESULT_MULTI     — forward *out_copies copies
 *   WQE_RESULT_QUEUED    — engine has queued it (deferred send)
 *   WQE_RESULT_REDIRECT  — forward via *out_line_id (different line)
 *   WQE_RESULT_MODIFIED  — forward after in-place modification
 *   WQE_RESULT_SPLIT     — send both original and result->extra_pkt
 *
 * This function is thread-safe.
 *
 * NOTE: If result is non-NULL, caller is responsible for any extra_pkt
 *       buffer returned (pre-allocated by caller before call).
 */
WQE_RESULT  WqeProcess(uint8_t *pkt, UINT *len,
                        WINDIVERT_ADDRESS *addr,
                        HANDLE wd_handle,
                        BOOL is_outbound,
                        uint32_t line_id,
                        UINT *out_copies,
                        uint32_t *out_line_id,
                        WQE_PROCESS_RESULT *result);

/*
 * Simple variant: returns just the result code; no detailed output.
 */
WQE_RESULT  WqeProcessSimple(uint8_t *pkt, UINT *len,
                               WINDIVERT_ADDRESS *addr,
                               HANDLE wd_handle,
                               BOOL is_outbound);

/*
 * Process a packet that has already been parsed.
 * Skips parsing step (saves time when caller has a WQE_PARSED).
 */
WQE_RESULT  WqeProcessParsed(uint8_t *pkt, UINT *len,
                                WINDIVERT_ADDRESS *addr,
                                HANDLE wd_handle,
                                BOOL is_outbound,
                                uint32_t line_id,
                                const void *parsed_ctx);

/*
 * Process a batch of packets (throughput optimization).
 *   pkts     : array of packet pointers
 *   lens     : array of lengths
 *   addrs    : array of WinDivert addresses
 *   count    : number of packets
 *   results  : array of result codes (output)
 *
 * Returns number of packets processed.
 */
uint32_t    WqeProcessBatch(uint8_t **pkts, UINT *lens,
                              WINDIVERT_ADDRESS *addrs,
                              uint32_t count, HANDLE wd_handle,
                              BOOL *is_outbound,
                              uint32_t *line_ids,
                              WQE_RESULT *results);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — WinDivert integration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Register the WinDivert handle. Must be called before any packet is
 * processed. If wd_handle was set in options, this is optional.
 */
WQE_STATUS  WqeSetWinDivert(HANDLE wd_handle);

/*
 * Set send callback (overrides default WinDivertSend).
 */
WQE_STATUS  WqeSetSendCallback(BOOL (*fn)(HANDLE wd, const void *pkt,
                                            UINT len, UINT *wlen,
                                            WINDIVERT_ADDRESS *addr,
                                            void *user),
                                void *user);

/*
 * Set the WinDivert filter string. If filter_fn was not provided,
 * the engine sets it directly via WinDivertSetParam (rarely useful).
 */
WQE_STATUS  WqeSetWinDivertFilter(const char *filter, int priority);

/*
 * Notify engine that a packet was received from WinDivert, including
 * the line/interface it came from.
 *
 * Returns the line_id assigned (or UINT32_MAX if unknown).
 */
uint32_t    WqeOnWinDivertRecv(const WINDIVERT_ADDRESS *addr,
                                 const uint8_t *pkt, uint32_t len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Configuration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Reload config from file (hot reload).
 * Atomic swap.
 */
WQE_STATUS  WqeReloadConfig(const char *path);

/*
 * Reload config from memory buffer.
 */
WQE_STATUS  WqeReloadConfigBuffer(const char *buf, size_t len);

/*
 * Get the current config (read-only).
 */
const WQE_CONFIG *WqeGetConfig(VOID);

/*
 * Patch a single config field at runtime.
 */
WQE_STATUS  WqeSetConfigField(const char *section, const char *key,
                                const char *value);

/*
 * Apply a profile by name.
 */
WQE_STATUS  WqeApplyProfile(const char *profile_name);

/*
 * Get the active profile name.
 */
const char *WqeGetActiveProfile(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Runtime control
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Pause packet processing (drain queues, then stop).
 * Useful for maintenance.
 */
WQE_STATUS  WqePause(VOID);

/*
 * Resume after pause.
 */
WQE_STATUS  WqeResume(VOID);

/*
 * Check if paused.
 */
BOOL        WqeIsPaused(VOID);

/*
 * Flush all queues (send everything immediately).
 */
WQE_STATUS  WqeFlush(VOID);

/*
 * Emergency drop-all mode (for overload).
 */
WQE_STATUS  WqeSetDropAll(int enable);

/*
 * Request graceful shutdown (returns immediately; shutdown completes async).
 */
VOID        WqeRequestShutdown(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Threading / scheduler
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Manually drive the scheduler tick (call from your own thread if you
 * disabled the scheduler thread).
 */
VOID        WqeCoreTick(WQE_TIME_MS now_ms);

/*
 * Manually drive the scheduler drain loop.
 *   max : maximum packets to drain (0 = unlimited)
 *
 * Returns number of packets drained.
 */
uint32_t    WqeCoreDrain(uint32_t max);

/*
 * Start/stop the internal scheduler thread at runtime.
 */
WQE_STATUS  WqeStartSchedulerThread(VOID);
WQE_STATUS  WqeStopSchedulerThread(VOID);

/*
 * Start/stop tick thread (periodic tasks: flow expire, stats export, etc).
 */
WQE_STATUS  WqeStartTickThread(VOID);
WQE_STATUS  WqeStopTickThread(VOID);

/*
 * Whether the internal threads are running.
 */
BOOL        WqeIsSchedulerRunning(VOID);
BOOL        WqeIsTickRunning(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Main loop convenience
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Main loop helper: runs until WqeRequestShutdown() is called.
 *
 * This function:
 *   1. Continuously drains the scheduler queue
 *   2. Executes periodic ticks
 *   3. Sleeps when idle
 *   4. Returns when shutdown is requested
 *
 * Use this if you want the engine to run in the current thread.
 * Alternatively, use WqeProcess() manually and drive ticks yourself.
 *
 * Returns WQE_OK on graceful shutdown.
 */
WQE_STATUS  WqeRunMainLoop(void);

/*
 * Alternative: run for a single iteration.
 * Returns:
 *   1 if work was done
 *   0 if idle
 *  -1 on error
 */
int         WqeRunOnce(WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Statistics (top-level)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CORE_STATS_S {
    /* ─── Uptime ─── */
    WQE_TIME_MS  start_ms;
    WQE_TIME_MS  uptime_ms;

    /* ─── Packets ─── */
    uint64_t     packets_in;
    uint64_t     packets_parsed;
    uint64_t     packets_classified;
    uint64_t     packets_matched;
    uint64_t     packets_modified;
    uint64_t     packets_dropped;
    uint64_t     packets_queued;
    uint64_t     packets_sent;
    uint64_t     packets_redirected;

    /* ─── Bytes ─── */
    uint64_t     bytes_in;
    uint64_t     bytes_out;

    /* ─── Rates ─── */
    uint32_t     pps_instant;
    uint32_t     bps_instant;

    /* ─── Latency ─── */
    uint32_t     avg_process_us;
    uint32_t     max_process_us;
    uint32_t     p50_process_us;
    uint32_t     p95_process_us;
    uint32_t     p99_process_us;

    /* ─── Subsystems ─── */
    uint32_t     flows_active;
    uint32_t     rules_active;
    uint32_t     profiles_loaded;
    uint32_t     lines_active;

    /* ─── Threads ─── */
    uint32_t     scheduler_thread_running;
    uint32_t     tick_thread_running;
    uint32_t     control_pipe_running;

    /* ─── Errors ─── */
    uint64_t     parse_errors;
    uint64_t     send_errors;
    uint64_t     internal_errors;

    /* ─── Pause / drop-all ─── */
    uint32_t     paused;
    uint32_t     drop_all;
} WQE_CORE_STATS;

VOID        WqeGetCoreStats(WQE_CORE_STATS *out);
VOID        WqeResetCoreStats(VOID);

/*
 * Legacy API — kept for backward compatibility.
 */
VOID        WqeGetStats(UINT64 *total, UINT64 *dropped,
                        UINT64 *duplicated, UINT64 *queued);
struct WQE_STATS_RULE_S;
uint32_t    WqeGetRuleStats(struct WQE_STATS_RULE_S *out, uint32_t max);

/*
 * Per-rule stats (new).
 */
uint32_t    WqeGetRuleStatsEx(struct WQE_STATS_RULE_S *out, uint32_t max);

/*
 * Dump all stats to log.
 */
VOID        WqeDumpStats(WQE_LOG_LEVEL level);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Observability hooks
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Get the underlying stats engine (for advanced queries).
 */
struct WQE_STATS_S *WqeGetStatsEngine(VOID);

/*
 * Get the underlying policy engine.
 */
struct WQE_POLICY_S *WqeGetPolicyEngine(VOID);

/*
 * Get the underlying classifier.
 */
struct WQE_CLS_STATE_S *WqeGetGlobalClassifierState(VOID);

/*
 * Get the underlying flow manager (opaque).
 */
void *WqeGetFlowManager(VOID);

/*
 * Get the underlying line manager.
 */
struct WQE_LINE_MGR_S *WqeGetLineManager(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Self-test / diagnostics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_SELFTEST_RESULT_S {
    uint32_t  tests_run;
    uint32_t  tests_passed;
    uint32_t  tests_failed;
    uint32_t  tests_skipped;
    uint32_t  total_time_us;
    char      failures[16][160];
    uint32_t  failure_count;
} WQE_SELFTEST_RESULT;

/*
 * Run internal self-tests.
 *   level : 0 = quick, 1 = normal, 2 = exhaustive
 */
WQE_STATUS  WqeSelfTest(int level, WQE_SELFTEST_RESULT *out);

VOID        WqeSelfTestPrint(const WQE_SELFTEST_RESULT *r);

/*
 * Generate a health report as JSON.
 */
WQE_STATUS  WqeHealthReport(char *buf, uint32_t buf_sz);

/*
 * Dump full engine state for debugging.
 */
VOID        WqeDumpEngine(WQE_LOG_LEVEL level);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Engine callbacks (integration with host app)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Called when a packet is ready to be sent by the host.
 * The host is responsible for:
 *   - Sending via the appropriate interface
 *   - Preserving timing (delay_ms)
 *   - Handling copies
 */
typedef struct WQE_SEND_DESC_S {
    uint8_t            *pkt;
    uint32_t            len;
    WINDIVERT_ADDRESS  *addr;
    uint32_t            line_id;
    uint32_t            copies;
    uint32_t            delay_ms;
    WQE_TIME_MS         deadline_ms;      /* 0 = no deadline */
} WQE_SEND_DESC;

typedef BOOL (*WQE_SEND_DESC_FN)(const WQE_SEND_DESC *desc, void *user);

/* WQE_SEND_FN — raw send callback (handle + packet + addr).
 * Used by the engine struct for the legacy WqeSetSendCallback path.
 * Matches the prototype of WqeSetSendCallback above. */
typedef BOOL (*WQE_SEND_FN)(HANDLE wd, const void *pkt,
                              UINT len, UINT *wlen,
                              WINDIVERT_ADDRESS *addr,
                              void *user);

/* WQE_OPTIONS_SEND_FN_UNUSED — same shape as WQE_SEND_FN; used by
 * WqeSetSendCallback so the function signature in wqe_core.h and
 * wqe_core.c stay in sync without an extra #define. */
typedef WQE_SEND_FN WQE_OPTIONS_SEND_FN_UNUSED;

/*
 * Set the send callback. All dequeued packets are passed here.
 * If not set, engine uses WinDivertSend on wd_handle.
 */
WQE_STATUS  WqeSetSendDescCallback(WQE_SEND_DESC_FN fn, void *user);

/*
 * Called on errors.
 */
typedef VOID (*WQE_ERROR_FN)(int code, const char *msg, void *user);
WQE_STATUS  WqeSetErrorCallback(WQE_ERROR_FN fn, void *user);

/*
 * Called on lifecycle events (start, stop, pause, resume, etc.).
 */
typedef VOID (*WQE_LIFECYCLE_FN)(int event, void *user);
WQE_STATUS  WqeSetLifecycleCallback(WQE_LIFECYCLE_FN fn, void *user);

#define WQE_EV_STARTED        0
#define WQE_EV_STOPPED        1
#define WQE_EV_PAUSED         2
#define WQE_EV_RESUMED        3
#define WQE_EV_RELOADED       4
#define WQE_EV_PROFILE_SWITCH 5

/*
 * Called for packet-level events (optional, expensive).
 */
typedef VOID (*WQE_PACKET_FN)(const WQE_PROCESS_RESULT *res,
                                const WQE_TUPLE *tuple, void *user);
WQE_STATUS  WqeSetPacketCallback(WQE_PACKET_FN fn, void *user);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Advanced / low-level API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Process a raw packet, bypassing some subsystems.
 * Useful for testing or advanced use cases.
 *
 *   skip_mask : bitmask of subsystems to skip
 */
#define WQE_SKIP_NONE           0
#define WQE_SKIP_DPI            (1u << 0)
#define WQE_SKIP_FEATURES       (1u << 1)
#define WQE_SKIP_CLASSIFY       (1u << 2)
#define WQE_SKIP_POLICY         (1u << 3)
#define WQE_SKIP_SCHED          (1u << 4)
#define WQE_SKIP_SHAPER         (1u << 5)
#define WQE_SKIP_PACING         (1u << 6)
#define WQE_SKIP_LINE           (1u << 7)
#define WQE_SKIP_STEALTH        (1u << 8)
#define WQE_SKIP_STATS          (1u << 9)
/* Convenience mask: skip ALL optional stages (still parses + sends). */
#define WQE_SKIP_ALL            (0xFFFFFFFFu)

WQE_RESULT  WqeProcessEx(uint8_t *pkt, UINT *len,
                           WINDIVERT_ADDRESS *addr,
                           HANDLE wd_handle,
                           BOOL is_outbound,
                           uint32_t line_id,
                           uint32_t skip_mask,
                           WQE_PROCESS_RESULT *result);

/*
 * Query which subsystems are currently enabled.
 */
uint32_t    WqeEnabledSubsystems(VOID);

/*
 * Enable/disable a subsystem at runtime.
 */
WQE_STATUS  WqeSetSubsystemEnabled(uint32_t subsystem, int enable);

#define WQE_SUB_DPI             (1u << 0)
#define WQE_SUB_FEATURES        (1u << 1)
#define WQE_SUB_PERIODICITY     (1u << 2)
#define WQE_SUB_CLASSIFY        (1u << 3)
#define WQE_SUB_CROSSFLOW       (1u << 4)

#define WQE_SUB_SCHED           (1u << 6)


#define WQE_SUB_LINES           (1u << 9)
#define WQE_SUB_POLICY          (1u << 10)
#define WQE_SUB_STEALTH         (1u << 11)

#define WQE_SUB_STATS           (1u << 13)
#define WQE_SUB_PROFILES        (1u << 14)
#define WQE_SUB_ALL             0x7FFFFFFF

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Serialization (state export / import)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Export full engine state to JSON.
 * Includes: config, active profile, stats snapshot, rule hits.
 */
WQE_STATUS  WqeExportStateJson(char *buf, uint32_t buf_sz);

/*
 * Import engine state from JSON.
 * Only safe during init or explicit reset.
 */
WQE_STATUS  WqeImportStateJson(const char *buf, size_t len);

/*
 * Save state to file.
 */
WQE_STATUS  WqeSaveState(const char *path);
WQE_STATUS  WqeLoadState(const char *path);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Version / capability query
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Get version string.
 */
const char *WqeVersionString(VOID);

/*
 * Get version number (packed).
 */
uint32_t    WqeVersionNumber(VOID);

/*
 * Get ABI token.
 */
uint32_t    WqeAbiToken(VOID);

/*
 * Get build date/time.
 */
const char *WqeBuildDate(VOID);
const char *WqeBuildTime(VOID);

/*
 * Capability flags.
 */
#define WQE_CAP_DPI             (1u << 0)
#define WQE_CAP_FEATURES        (1u << 1)
#define WQE_CAP_PERIODICITY     (1u << 2)
#define WQE_CAP_CLASSIFY        (1u << 3)
#define WQE_CAP_CROSSFLOW       (1u << 4)
#define WQE_CAP_AQM             (1u << 5)
#define WQE_CAP_CAKE            (1u << 6)
#define WQE_CAP_FQ_CODEL        (1u << 7)
#define WQE_CAP_SCHED           (1u << 8)
#define WQE_CAP_SHAPER          (1u << 9)
#define WQE_CAP_PACING          (1u << 10)
#define WQE_CAP_MULTILINE       (1u << 11)
#define WQE_CAP_POLICY          (1u << 12)
#define WQE_CAP_STEALTH         (1u << 13)
#define WQE_CAP_ADAPT           (1u << 14)
#define WQE_CAP_STATS           (1u << 15)
#define WQE_CAP_PROFILES        (1u << 16)
#define WQE_CAP_CONTROL_PIPE    (1u << 17)
#define WQE_CAP_ML              (1u << 18)

uint32_t    WqeCapabilities(VOID);
int         WqeHasCapability(uint32_t cap);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Legacy / compatibility shim
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * The old API names (WqeInit / WqeShutdown / WqeReloadConfig)
 * are provided by wqe_core.c as aliases for WqeCoreInit etc.
 *
 * These forward declarations are here so old code compiles.
 */
#ifndef WQE_NO_LEGACY_API
WQE_STATUS  WqeInit(const char *config_path);
VOID        WqeShutdown(VOID);
WQE_RESULT  WqeProcessCompat(uint8_t *pkt, UINT len,
                               WINDIVERT_ADDRESS *addr,
                               HANDLE wd_handle,
                               BOOL is_outbound,
                               UINT *out_copies);
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Internal helpers (exposed for tests)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * These are exposed for unit testing. Not part of stable public API.
 */

/* Init order — call subsystems manually (for tests) */
WQE_STATUS  WqeCoreInitSubsystems(void);
VOID        WqeCoreShutdownSubsystems(void);

/* Thread entry points */
DWORD WINAPI WqeSchedulerThreadProc(LPVOID param);
DWORD WINAPI WqeTickThreadProc(LPVOID param);
DWORD WINAPI WqeExportThreadProc(LPVOID param);

/* Process a single packet through the pipeline (internal) */
WQE_RESULT  WqeCoreProcessInternal(uint8_t *pkt, UINT *len,
                                     WINDIVERT_ADDRESS *addr,
                                     HANDLE wd_handle,
                                     BOOL is_outbound,
                                     uint32_t line_id,
                                     uint32_t skip_mask,
                                     WQE_PROCESS_RESULT *result);

/* Statistics aggregation from all subsystems */
VOID        WqeCoreAggregateStats(WQE_CORE_STATS *out);

/* Global engine pointer (for internal use) */
WQE_ENGINE *WqeCoreEngineInternal(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_result_is_drop(WQE_RESULT r) {
    return r == WQE_RESULT_DROP;
}

WQE_INLINE int wqe_result_is_pass(WQE_RESULT r) {
    return r == WQE_RESULT_PASS || r == WQE_RESULT_MODIFIED;
}

WQE_INLINE int wqe_result_needs_send(WQE_RESULT r) {
    return r == WQE_RESULT_PASS
        || r == WQE_RESULT_MULTI
        || r == WQE_RESULT_MODIFIED
        || r == WQE_RESULT_SPLIT
        || r == WQE_RESULT_REDIRECT;
}

WQE_INLINE int wqe_result_is_queued(WQE_RESULT r) {
    return r == WQE_RESULT_QUEUED;
}

WQE_INLINE uint32_t wqe_core_uptime_ms(VOID) {
    WQE_ENGINE *e = WqeCoreGetEngine();
    if (!e) return 0;
    WQE_TIME_MS now = wqe_now_ms();
    const WQE_TIME_MS start = (const WQE_TIME_MS)WqeCoreStartTime();
    if (now < start) return 0;
    return (uint32_t)(now - start);
}


WQE_INLINE const char *wqe_result_name(WQE_RESULT r) {
    switch (r) {
    case WQE_RESULT_PASS:      return "pass";
    case WQE_RESULT_DROP:      return "drop";
    case WQE_RESULT_MULTI:     return "multi";
    case WQE_RESULT_QUEUED:    return "queued";
    case WQE_RESULT_REDIRECT:  return "redirect";
    case WQE_RESULT_MODIFIED:  return "modified";
    case WQE_RESULT_SPLIT:     return "split";
    default:                   return "?";
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_core.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_CORE_H */