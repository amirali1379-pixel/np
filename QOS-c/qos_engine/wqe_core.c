/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_core.c
 *
 *  QoS Engine — Main entry point and pipeline orchestrator.
 *
 *  STANDALONE: این فایل نقطه‌ی ورود اصلی است و همه‌ی ۲۴ فایل دیگر را
 *  با هم یکپارچه می‌کند.
 *
 *  جریان init:
 *      1. WqeUtilInit            (logging, rand, timer)
 *      2. WqeConfigInit + Load
 *      3. WqeParserInit
 *      4. WqeFlowInit
 *      5. WqeDpiInit
 *      6. WqeFeaturesInit
 *      7. WqePeriodInit
 *      8. WqeScoreInit
 *      9. WqeClassifyInit
 *     10. WqeCrossflowInit
 *     11. WqeAqmInit
 *     12. WqeSchedInit
 *     13. WqeShaperInit
 *     14. WqePacingInit
 *     15. WqeLineInit
 *     16. WqePolicyInit
 *     17. WqeStealthInit
 *     18. WqeAdaptInit
 *     19. WqeStatsInit
 *     20. WqeProfilesInit
 *     21. WqeControlInit
 *
 *  Per-packet pipeline (WqeCoreProcessInternal):
 *      1. Parse
 *      2. Flow lookup
 *      3. DPI probe (once per flow)
 *      4. Features update
 *      5. Periodicity update
 *      6. Classify
 *      7. Crossflow fill
 *      8. Policy evaluate
 *      9. Stealth decide/apply
 *     10. Modification apply
 *     11. Shaper
 *     12. Pacing
 *     13. Line select
 *     14. Scheduler enqueue OR direct send
 *     15. Stats
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_core.h"
#include "wqe_util.h"
#include "wqe_config.h"
#include "wqe_parser.h"
#include "wqe_flow.h"
#include "wqe_dpi.h"
#include "wqe_features.h"
#include "wqe_periodicity.h"
#include "wqe_score.h"
#include "wqe_classify.h"
#include "wqe_crossflow.h"
#include "wqe_sched.h"
#include "wqe_line.h"
#include "wqe_policy.h"
#include "wqe_stealth.h"
#include "wqe_stats.h"
#include "wqe_profiles.h"
#include "wqe_control.h"
#include "wqe_drop_gate.h"
#include "wqe_gamebubble_override.h"
#include "windivert_np.h"

#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  تشخیص بازی — فقط رفتاری (بدون پورت، بدون SNI، بدون IP hardcoded)
 *
 *  چرا: پورت سرور بازی (مثل Rust 28015 یا هر پورت دلخواه دیگری) از پیش
 *  معلوم نیست. hintهای port/SNI برای بازی حذف شده‌اند. تنها راه تشخیص
 *  این است که به رفتار flow نگاه کنیم: pps، اندازه‌ی پاکت، سن flow.
 *
 *  مکانیزم:
 *    1) کش کوچکی از endpointهای تأییدشده-بازی (dst_ip,dst_port,proto)
 *       نگه می‌داریم. این کش از خود ترافیک پر می‌شود — هیچ ورودی
 *       hardcoded ندارد.
 *    2) اولین flow به یک سرور جدید ~150-200ms warmup دارد تا پاکت
 *       کافی جمع شود. از flow دوم به بعد، از پاکت اول fast-lane است.
 *
 *  معیارهای warmup:
 *    - سن flow >= 150ms
 *    - تعداد پاکت >= 4
 *    - pps در [8, 500]
 *    - میانگین اندازه پاکت در [40, 600] بایت
 *    - UDP (معمول) یا TCP با pps محافظه‌کارانه‌تر
 * ═══════════════════════════════════════════════════════════════════════ */

#define WQE_GAME_EP_SLOTS  256

typedef struct {
    uint32_t     dst_ip;
    uint16_t     dst_port;
    uint8_t      proto;
    uint8_t      valid;
    WQE_TIME_MS  added_ms;
} WQE_GAME_EP;

static WQE_GAME_EP        g_game_ep[WQE_GAME_EP_SLOTS];
static SRWLOCK            g_game_ep_lock = SRWLOCK_INIT;   /* ← static init */

static BOOL game_ep_lookup(uint32_t ip, uint16_t port, uint8_t proto) {
    BOOL found = FALSE;
    AcquireSRWLockShared(&g_game_ep_lock);
    for (uint32_t i = 0; i < WQE_GAME_EP_SLOTS; i++) {
        WQE_GAME_EP *e = &g_game_ep[i];
        if (e->valid && e->dst_ip == ip &&
            e->dst_port == port && e->proto == proto) {
            found = TRUE;
            break;
        }
    }
    ReleaseSRWLockShared(&g_game_ep_lock);
    return found;
}

static void game_ep_add(uint32_t ip, uint16_t port, uint8_t proto) {
    uint32_t    victim = 0;
    WQE_TIME_MS oldest = UINT64_MAX;
    AcquireSRWLockExclusive(&g_game_ep_lock);
    for (uint32_t i = 0; i < WQE_GAME_EP_SLOTS; i++) {
        WQE_GAME_EP *e = &g_game_ep[i];
        if (e->valid && e->dst_ip == ip &&
            e->dst_port == port && e->proto == proto) {
            e->added_ms = wqe_now_ms();
            ReleaseSRWLockExclusive(&g_game_ep_lock);
            return;
        }
        if (!e->valid) { victim = i; oldest = 0; break; }
        if (e->added_ms < oldest) { oldest = e->added_ms; victim = i; }
    }
    g_game_ep[victim].dst_ip   = ip;
    g_game_ep[victim].dst_port = port;
    g_game_ep[victim].proto    = proto;
    g_game_ep[victim].valid    = 1;
    g_game_ep[victim].added_ms = wqe_now_ms();
    ReleaseSRWLockExclusive(&g_game_ep_lock);
}

static __forceinline BOOL WqeIsGamingBehavior(WQE_FLOW *flow,
                                                const WQE_PARSED *parsed,
                                                WQE_TIME_MS now_ms,
                                                BOOL np_game_override)
{
    uint32_t total_pkts, total_bytes, pps, avg_size;
    WQE_TIME_MS age_ms;
    BOOL classifier_veto = FALSE;
    BOOL legacy_game = FALSE;

    if (!parsed) return FALSE;

    /* The original classifier veto remains authoritative for QoS heuristics,
     * but a positive read-only NP/GameBubble identity wins the final OR. */
    if (flow && (flow->flags & WQE_FLOW_F_CLASSIFIED) &&
        flow->cls != WQE_CLASS_GAME &&
        flow->cls != WQE_CLASS_UNKNOWN &&
        flow->cls_confidence_permille >= 600) {
        classifier_veto = TRUE;
    }

    /* Preserve the existing QoS destination-endpoint cache semantics. */
    if (game_ep_lookup(parsed->view.dst_ip, parsed->view.dst_port,
                        parsed->view.proto)) {
        legacy_game = TRUE;
    } else if (flow && (flow->flags & WQE_FLOW_F_CLASSIFIED) &&
               flow->cls == WQE_CLASS_GAME) {
        game_ep_add(parsed->view.dst_ip, parsed->view.dst_port,
                    parsed->view.proto);
        legacy_game = TRUE;
    } else if (flow) {
        /* Existing warmup heuristic: age >=150ms, >=4 packets, pps/size gates. */
        age_ms = now_ms - flow->first_seen_ms;
        if (age_ms >= 150) {
            total_pkts = (uint32_t)(flow->pkt_in + flow->pkt_out);
            if (total_pkts >= 4) {
                pps = flow->pps_in + flow->pps_out;
                total_bytes = (uint32_t)(flow->bytes_in + flow->bytes_out);
                avg_size = total_pkts ? total_bytes / total_pkts : 0;
                if (pps >= 8 && pps <= 500 && avg_size >= 40 && avg_size <= 1500) {
                    if (parsed->is_udp) {
                        legacy_game = TRUE;
                    } else if (parsed->is_tcp && pps >= 15 && pps <= 200 &&
                               avg_size <= 400) {
                        legacy_game = TRUE;
                    }
                }
            }
        }
    }

    return WqeGameBubbleOverrideDecision(np_game_override,
                                         classifier_veto, legacy_game);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Global engine state
 * ═══════════════════════════════════════════════════════════════════════ */

/* Issue 4 — pool capacity for scheduler-queued packet copies. */
#define WQE_QUEUED_PKT_POOL_CAP 256

struct WQE_ENGINE_S {
    WQE_OPTIONS        opts;
    WQE_CONFIG         cfg_snapshot;    /* copy of config at init */

    /* Runtime state */
    volatile LONG      running;
    volatile LONG      paused;
    volatile LONG      drop_all;

    /* Subsystem flags */
    uint32_t           subsystems_enabled;
    uint32_t           subsystems_active;

    /* Threads */
    HANDLE             sched_thread;
    HANDLE             tick_thread;
    volatile LONG      sched_thread_running;
    volatile LONG      tick_thread_running;
    volatile LONG      shutdown_requested;

    /* WinDivert */
    HANDLE             wd_handle;
    WQE_SEND_FN        send_fn;
    void              *send_user;
    WQE_SEND_DESC_FN   send_desc_fn;
    void              *send_desc_user;

    /* Callbacks */
    WQE_ERROR_FN       error_fn;
    void              *error_user;
    WQE_LIFECYCLE_FN   lifecycle_fn;
    void              *lifecycle_user;
    WQE_PACKET_FN      packet_fn;
    void              *packet_user;

    /* ★ Timer Wheel — برای delay_ms و jitter_ms واقعی */
    struct {
        uint8_t          *pkt;          /* heap copy */
        uint32_t          len;
        WINDIVERT_ADDRESS addr;         /* copy of addr */
        WQE_TIME_MS       send_at_ms;   /* زمان ارسال */
        int               is_outbound;
        int               in_use;
    } delay_queue[256];
    uint32_t           delay_count;
    CRITICAL_SECTION   delay_lock;

    /* ─────────────────────────────────────────────────────────────
     * Issue 2 — tick_thread_proc previously called Sleep(100) at the
     * bottom of its loop, which made the delay-queue drain interval
     * up to 100ms instead of the 1ms the comment advertised. Rule5/6/7
     * (audio) have jitter_ms=1; their packets entered the delay-queue
     * and could be delayed by up to 100ms extra. We replace Sleep(100)
     * with WaitForSingleObject(tick_wakeup_event, 1) so:
     *   - normal operation waits up to 1ms (precise drain)
     *   - shutdown wakes the event immediately (no 100ms stall)
     * The event is auto-reset (one drain per wake).
     * ───────────────────────────────────────────────────────────── */
    HANDLE             tick_wakeup_event;

    /* ─────────────────────────────────────────────────────────────
     * Pacing/queue-latency patch — sched_wakeup_event.
     * Previously the scheduler thread did `if (n == 0) Sleep(1)` which
     * means every packet that arrives during the 1ms sleep pays the
     * full sleep latency before being serviced. We replace that with
     * an auto-reset event that gets SetEvent()'d from WqeSchedEnqueue
     * (via the WqeCoreEnqueueNotify hook below) so a fresh packet
     * wakes the scheduler thread immediately instead of waiting up to
     * 1ms. Falls back to WaitForSingleObject(..., 1) for safety so a
     * missed signal still drains within 1ms. */
    HANDLE             sched_wakeup_event;

    /* ─────────────────────────────────────────────────────────────
     * Issue 4 — when the scheduler thread is enabled and a rule with
     * WQE_POLICY_RC_QUEUE is hit, the original code passed item.opaque=pkt
     * (a pointer into the MT caller's stack/heap buffer). By the time
     * sched_thread_proc dequeued the item, MT had already reused or
     * freed the buffer (use-after-free). We now allocate a small pool
     * of WQE_QUEUED_PKT nodes that hold a heap copy of the packet and
     * the WINDIVERT_ADDRESS, and pass a pointer to one of these nodes
     * as item.opaque. sched_thread_proc reads pkt+addr from the node
     * and frees it after send.
     * ───────────────────────────────────────────────────────────── */
    struct WQE_QUEUED_PKT {
        uint8_t          *pkt;       /* heap copy of the packet */
        uint32_t          len;
        WINDIVERT_ADDRESS addr;       /* heap copy of the addr */
        volatile LONG     in_use;
    } *queued_pkt_pool;              /* WQE_QUEUED_PKT_POOL_CAP entries */
    CRITICAL_SECTION   queued_pkt_lock;

    /* Global counters */
    volatile LONG64    st_packets_in;
    volatile LONG64    st_packets_parsed;
    volatile LONG64    st_packets_classified;
    volatile LONG64    st_packets_matched;
    volatile LONG64    st_packets_modified;
    volatile LONG64    st_packets_dropped;
    volatile LONG64    st_packets_queued;
    volatile LONG64    st_packets_sent;
    volatile LONG64    st_packets_redirected;
    volatile LONG64    st_bytes_in;
    volatile LONG64    st_bytes_out;
    volatile LONG64    st_parse_errors;
    volatile LONG64    st_send_errors;
    volatile LONG64    st_internal_errors;

    /* PATCH 18 — Aggressive Reaction Priority Mode state.
     * Updated on every game-class packet processed by the engine.
     * Bulk rules with drop_during_gaming=1 read this and drop their
     * packets while (now - last_game_packet_ms) < game_active_window_ms. */
    volatile LONG64    last_game_packet_ms;
    /* Window in ms during which we consider "game is active" after
     * the last seen game packet. Default 5000 ms — covers the gap
     * between rounds / menu / loading screens without flickering. */
    uint32_t           game_active_window_ms;
    uint32_t           burst_aware_slipped;   /* برای drop_burst_aware */

    /* Process time tracking */
    volatile LONG64    pt_count;
    volatile LONG64    pt_total_us;
    volatile LONG64    pt_max_us;

    /* Rate calc */
    WQE_TIME_MS        rate_last_ms;
    uint64_t           rate_last_pkts;
    uint64_t           rate_last_bytes;
    uint32_t           pps_instant;
    uint32_t           bps_instant;

    /* Global scheduler queue for deferred sends */
    WQE_SCHED         *sched;

    /* ─── Drop diagnostics ─── */
    volatile LONG64    st_dropped_by_reason[WQE_DROP_MAX];
    volatile LONG64    st_last_drop_ms[WQE_DROP_MAX];
    volatile LONG      st_drop_sample_count[WQE_DROP_MAX];

    WQE_TIME_MS        start_ms;
};

static WQE_ENGINE g_engine = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  Timer Wheel helpers — delay_ms و jitter_ms واقعی
 * ═══════════════════════════════════════════════════════════════════════ */

/* یه پکت رو تو delay queue بذار */
static WQE_STATUS wqe_delay_enqueue(uint8_t *pkt, uint32_t len,
                                       const WINDIVERT_ADDRESS *addr,
                                       WQE_TIME_MS delay_ms,
                                       int is_outbound)
{
    if (len > 65535) return WQE_ERR_OVERFLOW;

    EnterCriticalSection(&g_engine.delay_lock);

    /* یه slot خالی پیدا کن */
    uint32_t i;
    for (i = 0; i < 256; i++) {
        if (!g_engine.delay_queue[i].in_use) break;
    }
    if (i >= 256) {
        /* صف پره — مستقیم بفرست بدون تأخیر */
        LeaveCriticalSection(&g_engine.delay_lock);
        return WQE_ERR_FULL;
    }

    WQE_TIME_MS now = wqe_now_ms();
    g_engine.delay_queue[i].pkt = (uint8_t *)WqeAlloc(len);
    if (!g_engine.delay_queue[i].pkt) {
        LeaveCriticalSection(&g_engine.delay_lock);
        return WQE_ERR_NOMEM;
    }
    memcpy(g_engine.delay_queue[i].pkt, pkt, len);
    g_engine.delay_queue[i].len = len;
    g_engine.delay_queue[i].addr = *addr;
    g_engine.delay_queue[i].send_at_ms = now + delay_ms;
    g_engine.delay_queue[i].is_outbound = is_outbound;
    g_engine.delay_queue[i].in_use = 1;
    g_engine.delay_count++;

    LeaveCriticalSection(&g_engine.delay_lock);
    return WQE_OK;
}

/* پکت‌های due رو بفرست */
static void wqe_delay_drain(WQE_TIME_MS now_ms)
{
    if (g_engine.delay_count == 0) return;

    EnterCriticalSection(&g_engine.delay_lock);
    for (uint32_t i = 0; i < 256; i++) {
        if (!g_engine.delay_queue[i].in_use) continue;
        if (now_ms < g_engine.delay_queue[i].send_at_ms) continue;

        /* زمان ارسال رسیده — مستقیم به delay_queue[i] دسترسی پیدا می‌کنیم */
        if (g_engine.send_desc_fn) {
            WQE_SEND_DESC desc;
            memset(&desc, 0, sizeof(desc));
            desc.pkt = g_engine.delay_queue[i].pkt;
            desc.len = g_engine.delay_queue[i].len;
            desc.addr = &g_engine.delay_queue[i].addr;
            desc.copies = 1;
            g_engine.send_desc_fn(&desc, g_engine.send_desc_user);
        } else if (g_engine.send_fn) {
            UINT wlen = 0;
            g_engine.send_fn(g_engine.wd_handle,
                              g_engine.delay_queue[i].pkt,
                              g_engine.delay_queue[i].len,
                              &wlen,
                              &g_engine.delay_queue[i].addr,
                              g_engine.send_user);
        } else {
            WqeLogRateLimited("delay_drain", WQE_LOG_WARN, 5,
                "delay_drain: no send callback; dropping %u-byte packet",
                g_engine.delay_queue[i].len);
        }

        WqeFree(g_engine.delay_queue[i].pkt);
        g_engine.delay_queue[i].pkt = NULL;
        g_engine.delay_queue[i].in_use = 0;
        if (g_engine.delay_count > 0) g_engine.delay_count--;
        InterlockedIncrement64(&g_engine.st_packets_sent);
    }
    LeaveCriticalSection(&g_engine.delay_lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Issue 4 — scheduler-queued packet pool helpers.
 *
 *  wqe_queued_pkt_acquire() finds a free slot, allocates a heap copy of
 *  the packet, copies addr in, marks the slot in_use, and returns the
 *  pointer (or NULL if the pool is full / out of memory). The pointer
 *  is what we hand to WqeSchedEnqueue as item.opaque.
 *
 *  wqe_queued_pkt_release() is the inverse: it frees the heap copy and
 *  clears the slot. sched_thread_proc calls it after a successful send
 *  (or on any error path where the packet is not transferred elsewhere).
 * ═══════════════════════════════════════════════════════════════════════ */
static struct WQE_ENGINE_S *wqe_queued_pkt_pool_owner(void) { return &g_engine; }

static struct WQE_QUEUED_PKT *wqe_queued_pkt_acquire(
    const uint8_t *pkt, uint32_t len, const WINDIVERT_ADDRESS *addr)
{
    uint32_t i;
    if (!g_engine.queued_pkt_pool) return NULL;
    if (!pkt || len == 0 || !addr) return NULL;

    EnterCriticalSection(&g_engine.queued_pkt_lock);
    for (i = 0; i < WQE_QUEUED_PKT_POOL_CAP; i++) {
        if (!g_engine.queued_pkt_pool[i].in_use) {
            g_engine.queued_pkt_pool[i].pkt = (uint8_t *)WqeAlloc(len);
            if (!g_engine.queued_pkt_pool[i].pkt) {
                LeaveCriticalSection(&g_engine.queued_pkt_lock);
                return NULL;
            }
            memcpy(g_engine.queued_pkt_pool[i].pkt, pkt, len);
            g_engine.queued_pkt_pool[i].len = len;
            g_engine.queued_pkt_pool[i].addr = *addr;
            InterlockedExchange(&g_engine.queued_pkt_pool[i].in_use, 1);
            LeaveCriticalSection(&g_engine.queued_pkt_lock);
            return &g_engine.queued_pkt_pool[i];
        }
    }
    LeaveCriticalSection(&g_engine.queued_pkt_lock);
    return NULL;
}

static void wqe_queued_pkt_release(struct WQE_QUEUED_PKT *qp)
{
    if (!qp) return;
    if (qp->pkt) {
        WqeFree(qp->pkt);
        qp->pkt = NULL;
    }
    qp->len = 0;
    InterlockedExchange(&qp->in_use, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static void engine_log_error(int code, const char *msg) {
    WqeLog(WQE_LOG_ERR, "Engine error %d: %s", code, msg);
    if (g_engine.error_fn) {
        g_engine.error_fn(code, msg, g_engine.error_user);
    }
}

static void engine_lifecycle(int event) {
    if (g_engine.lifecycle_fn) {
        g_engine.lifecycle_fn(event, g_engine.lifecycle_user);
    }
}

static void engine_update_rates(WQE_TIME_MS now_ms) {
    if (now_ms - g_engine.rate_last_ms < 1000) return;

    uint64_t pkts = WQE_ATOMIC_GET64(&g_engine.st_packets_in);
    uint64_t bytes = WQE_ATOMIC_GET64(&g_engine.st_bytes_in);

    uint64_t dp = pkts - g_engine.rate_last_pkts;
    uint64_t db = bytes - g_engine.rate_last_bytes;
    uint32_t elapsed = (uint32_t)(now_ms - g_engine.rate_last_ms);
    if (elapsed == 0) elapsed = 1;

    g_engine.pps_instant = (uint32_t)((dp * 1000) / elapsed);
    g_engine.bps_instant = (uint32_t)((db * 8000) / elapsed);

    g_engine.rate_last_ms = now_ms;
    g_engine.rate_last_pkts = pkts;
    g_engine.rate_last_bytes = bytes;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Drop marker — central place for every drop
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_RESULT wqe_mark_drop(WQE_PROCESS_RESULT *result,
                                  WQE_DROP_REASON reason,
                                  uint32_t rule_id,
                                  uint32_t value,
                                  uint32_t threshold,
                                  const char *fmt, ...)
{
    InterlockedIncrement64(&g_engine.st_packets_dropped);
    InterlockedIncrement64(&g_engine.st_dropped_by_reason[reason]);
    InterlockedExchange64(&g_engine.st_last_drop_ms[reason],
                           (LONG64)wqe_now_ms());

    if (result) {
        result->result = WQE_RESULT_DROP;
        result->drop_reason = (uint8_t)reason;
        result->drop_rule_id = rule_id;
        result->drop_value = value;
        result->drop_threshold = threshold;
        result->drop_detail[0] = 0;

        if (fmt) {
            va_list ap;
            va_start(ap, fmt);
            _vsnprintf_s(result->drop_detail,
                          sizeof(result->drop_detail),
                          _TRUNCATE, fmt, ap);
            va_end(ap);
        }
    }

    /* لاگ: همیشه rate-limited، ولی ۵ نمونه اول کامل */
    {
        LONG sample = InterlockedIncrement(
                        &g_engine.st_drop_sample_count[reason]);
        int verbose = g_engine.opts.log_drops_verbose;
        int max_samples = g_engine.opts.log_drops_samples > 0
                        ? g_engine.opts.log_drops_samples : 5;

        if (verbose || sample <= max_samples) {
            WqeLog(WQE_LOG_WARN,
                    "[DROP #%ld] reason=%s rule=%u value=%u thr=%u detail=%s",
                    (long)sample,
                    wqe_drop_reason_name(reason),
                    rule_id, value, threshold,
                    result ? result->drop_detail : "");
        } else {
            WqeLogRateLimited(wqe_drop_reason_name(reason),
                               WQE_LOG_WARN, 10,
                               "DROP reason=%s rule=%u value=%u thr=%u",
                               wqe_drop_reason_name(reason),
                               rule_id, value, threshold);
        }
    }

    return WQE_RESULT_DROP;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Subsystem init helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_STATUS init_util(const WQE_OPTIONS *opts) {
    return WqeUtilInit(opts->log_path, (WQE_LOG_LEVEL)opts->log_level);
}

static WQE_STATUS init_config(const WQE_OPTIONS *opts) {
    WQE_STATUS s = WqeConfigInit();
    if (s != WQE_OK) return s;

    if (opts->config_path && opts->config_path[0]) {
        s = WqeConfigLoad(opts->config_path);
        if (s != WQE_OK) {
            WqeLog(WQE_LOG_WARN,
                    "Config load failed (%d), using defaults", (int)s);
        }
    }
    return WQE_OK;
}

static WQE_STATUS init_parser(const WQE_OPTIONS *opts) {
    (VOID)opts;
    return WqeParserInit();
}

static WQE_STATUS init_flow(const WQE_OPTIONS *opts) {
    uint32_t cap = opts->max_flows ? opts->max_flows : WQE_MAX_FLOWS;
    return WqeFlowInit(cap);
}

static WQE_STATUS init_dpi(const WQE_OPTIONS *opts) {
    if (!opts->enable_dpi) return WQE_OK;
    return WqeDpiInit(NULL);
}

static WQE_STATUS init_features(const WQE_OPTIONS *opts) {
    if (!opts->enable_features) return WQE_OK;
    return WqeFeaturesInit();
}

static WQE_STATUS init_periodicity(const WQE_OPTIONS *opts) {
    if (!opts->enable_periodicity) return WQE_OK;
    return WqePeriodInit();
}

static WQE_STATUS init_score(const WQE_OPTIONS *opts) {
    (VOID)opts;
    return WqeScoreInit();
}

static WQE_STATUS init_classify(const WQE_OPTIONS *opts) {
    if (!opts->enable_classify) return WQE_OK;
    return WqeClassifyInit();
}

static WQE_STATUS init_crossflow(const WQE_OPTIONS *opts) {
    if (!opts->enable_crossflow) return WQE_OK;
    return WqeCrossflowInit();
}

static WQE_STATUS init_sched(const WQE_OPTIONS *opts) {
    if (!opts->enable_sched) return WQE_OK;

    WQE_STATUS s = WqeSchedInit();
    if (s != WQE_OK) return s;

    /* Create the main scheduler */
    WQE_SCHED_CFG_EX cfg;
    WqeSchedPresetGaming(&cfg);   /* default to gaming preset */

    g_engine.sched = WqeSchedCreate(&cfg);
    if (!g_engine.sched) return WQE_ERR_NOMEM;

    return WQE_OK;
}

static WQE_STATUS init_lines(const WQE_OPTIONS *opts) {
    if (!opts->enable_lines) return WQE_OK;

    WQE_STATUS s = WqeLineInit();
    if (s != WQE_OK) return s;

    const WQE_CONFIG *cfg = WqeConfigGet();
    if (cfg && cfg->lines.line_count > 0) {
        WQE_LINE_MGR *mgr = WqeLineMgrCreate(NULL);
        if (!mgr) return WQE_ERR_NOMEM;

        for (uint32_t i = 0; i < cfg->lines.line_count; i++) {
            WqeLineAdd(mgr, &cfg->lines.lines[i]);
        }
    }
    return WQE_OK;
}

static WQE_STATUS init_policy(const WQE_OPTIONS *opts) {
    if (!opts->enable_policy) return WQE_OK;

    WQE_STATUS s = WqePolicyInit();
    if (s != WQE_OK) return s;

    const WQE_CONFIG *cfg = WqeConfigGet();
    WQE_POLICY *pol = WqePolicyCreate(cfg);
    if (!pol) return WQE_ERR_NOMEM;

    return WQE_OK;
}

static WQE_STATUS init_stealth(const WQE_OPTIONS *opts) {
    if (!opts->enable_stealth) return WQE_OK;

    WQE_STATUS s = WqeStealthInit();
    if (s != WQE_OK) return s;

    WQE_STEALTH *st = WqeStealthCreate(NULL);
    if (!st) return WQE_ERR_NOMEM;
    return WQE_OK;
}

static WQE_STATUS init_stats(const WQE_OPTIONS *opts) {
    if (!opts->enable_stats) return WQE_OK;

    WQE_STATUS s = WqeStatsInit();
    if (s != WQE_OK) return s;

    const WQE_CONFIG *cfg = WqeConfigGet();
    WQE_STATS *st = NULL;
    if (cfg) {
        st = WqeStatsCreate((const WQE_STATS_CFG *)&cfg->stats);
    } else {
        st = WqeStatsCreate(NULL);
    }
    if (!st) return WQE_ERR_NOMEM;
    return WQE_OK;
}

static WQE_STATUS init_profiles(const WQE_OPTIONS *opts) {
    if (!opts->enable_profiles) return WQE_OK;

    WQE_STATUS s = WqeProfilesInit();
    if (s != WQE_OK) return s;

    WQE_PROFILES_CFG pcfg;
    WqeProfilesDefaultCfg(&pcfg);
    if (opts->profiles_dir) {
        WqeStrCopy(pcfg.profile_dir, sizeof(pcfg.profile_dir),
                    opts->profiles_dir);
    }
    if (opts->default_profile) {
        WqeStrCopy(pcfg.default_profile,
                    sizeof(pcfg.default_profile),
                    opts->default_profile);
    }

    WQE_PROFILES *pm = WqeProfilesCreate(&pcfg);
    if (!pm) return WQE_ERR_NOMEM;

    /* Load profile files if directory exists */
    if (opts->profiles_dir) {
        WqeProfilesLoadDir(pm, opts->profiles_dir);
    }

    /* Activate default profile */
    if (opts->default_profile) {
        WqeProfilesActivate(pm, opts->default_profile,
                              WQE_TRIGGER_MANUAL, 1);
    }
    return WQE_OK;
}

static WQE_STATUS init_control(const WQE_OPTIONS *opts) {
    if (!opts->enable_control_pipe) return WQE_OK;
    return WqeControlInit(opts->control_pipe_name);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Thread procedures
 * ═══════════════════════════════════════════════════════════════════════ */

static DWORD WINAPI tick_thread_proc(LPVOID param) {
    (VOID)param;
    WQE_TIME_MS last_tick = 0;
    WQE_TIME_MS last_export = 0;
    WQE_TIME_MS last_expire = 0;
    WQE_TIME_MS last_profiles = 0;

    while (!InterlockedCompareExchange(&g_engine.shutdown_requested, 0, 0)) {
        WQE_TIME_MS now = wqe_now_ms();

        /* ─── Every 1 ms: drain delayed packets (timer wheel) ─── */
        wqe_delay_drain(now);

        /* If scheduler-thread creation was disabled or failed, keep the
         * scheduler live from the tick worker instead of stranding packets. */
        if (!InterlockedCompareExchange(&g_engine.sched_thread_running, 0, 0) &&
            g_engine.sched) {
            WqeCoreDrain(64);
        }

        /* ─── Every 1 Hz ─── */
        if (now - last_tick >= 1000) {
            last_tick = now;

            /* Flow expiry */
            WqeFlowExpire(now);

            /* Line tick */
            WqeLineTickAll(now);

            /* Crossflow tick */
            WqeCfTick(now);

            /* Stats tick */
            WQE_STATS *stats = WqeStatsGlobal();
            if (stats) WqeStatsTick(stats, now);

            /* Update engine rates */
            engine_update_rates(now);
        }

        /* ─── Every 1 sec: shaper/stealth don't need periodic ticks ─── */


        /* ─── Every 1 sec: profile auto-tick ─── */
        if (now - last_profiles >= 1000) {
            last_profiles = now;
            WqeProfilesTickAll(now);
        }

        /* ─── Every 10 sec: stats export ─── */
        if (now - last_export >= 10000) {
            last_export = now;
            WQE_STATS *stats = WqeStatsGlobal();
            if (stats) WqeStatsExportTick(stats, now);
        }

        /* ─── Every 60 sec: expire flows aggressively ─── */
        if (now - last_expire >= 60000) {
            last_expire = now;
            WqeFlowExpire(now);
        }

        /* ─────────────────────────────────────────────────────────────
         * Issue 2 — Sleep(100) was 100× too coarse. We use a 1ms wait
         * on an auto-reset event so:
         *   - on every loop iteration the delay-queue is drained at
         *     ~1ms granularity (matching the comment "Every 1 ms"),
         *   - on shutdown the engine can signal the event to wake
         *     the thread immediately without waiting 100ms.
         * ───────────────────────────────────────────────────────────── */
        if (g_engine.tick_wakeup_event) {
            WaitForSingleObject(g_engine.tick_wakeup_event, 1);
        } else {
            Sleep(1);
        }
    }

    InterlockedExchange(&g_engine.tick_thread_running, 0);
    return 0;
}

static DWORD WINAPI sched_thread_proc(LPVOID param) {
    (VOID)param;

    WQE_SCHED *sched = g_engine.sched;

    /* Read batch size from config once per thread start. Previously
     * the dequeue batch was hardcoded to 64, which both ignored
     * sched_max_batch from the INI and could dequeue far more than
     * the user wanted per tick (hurting latency). We clamp to a sane
     * [1..64] window. */
    uint32_t batch_cap = 64;
    {
        const WQE_CONFIG *cfg = WqeConfigGet();
        if (cfg && cfg->global.sched_max_batch > 0) {
            uint32_t v = cfg->global.sched_max_batch;
            if (v > 64) v = 64;
            batch_cap = v;
        }
    }

    while (!InterlockedCompareExchange(&g_engine.shutdown_requested, 0, 0)) {
        if (!sched || InterlockedCompareExchange(&g_engine.paused, 0, 0)) {
            Sleep(10);
            continue;
        }

        WQE_TIME_MS now = wqe_now_ms();

        /* Tick scheduler */
        WqeSchedTick(sched, now);

        /* Drain queue and send — use config-driven batch size */
        WQE_SCHED_ITEM items[64];
        uint32_t cap = batch_cap;
        uint32_t n = WqeSchedDequeueBatch(sched, items, cap, now);

        for (uint32_t i = 0; i < n; i++) {
            WQE_SCHED_ITEM *item = &items[i];

            /* ─────────────────────────────────────────────────────────────
             * Issue 4 — item->opaque now points to a WQE_QUEUED_PKT node
             * (heap copy of pkt + addr). We read pkt+addr from it and
             * release the node after send. The previous code cast
             * item->opaque straight to pkt and left desc.addr=NULL,
             * which caused bridge_send_desc to drop the packet
             * unconditionally.
             * ───────────────────────────────────────────────────────────── */
            struct WQE_QUEUED_PKT *qp = (struct WQE_QUEUED_PKT *)item->opaque;

            if (qp && g_engine.send_desc_fn) {
                WQE_SEND_DESC desc;
                memset(&desc, 0, sizeof(desc));
                desc.pkt = qp->pkt;
                desc.len = qp->len;
                desc.addr = &qp->addr;        /* Issue 4: was NULL */
                desc.line_id = item->line_id;
                desc.copies = 1;
                desc.delay_ms = 0;
                desc.deadline_ms = item->deadline_ms;
                g_engine.send_desc_fn(&desc, g_engine.send_desc_user);
            }
            /* else caller handles sending via their own mechanism */

            WqeSchedPostSend(sched, item, now);
            InterlockedIncrement64(&g_engine.st_packets_sent);

            /* Issue 4 — release the queued-pkt node we acquired on
             * enqueue, regardless of send outcome. */
            if (qp) wqe_queued_pkt_release(qp);
        }

        /* Pacing/queue-latency patch — replace `if (n == 0) Sleep(1)`
         * with an event wait. When WqeSchedEnqueue succeeds, the
         * producer calls SetEvent(sched_wakeup_event) so we wake up
         * immediately instead of paying the full 1ms Sleep latency.
         * If we drained packets this iteration (n > 0) we just loop
         * back without waiting to keep draining while there's work.
         * The 1ms timeout is a safety net for missed signals (which
         * can happen if multiple enqueues race with a single wake). */
        if (n == 0) {
            if (g_engine.sched_wakeup_event) {
                WaitForSingleObject(g_engine.sched_wakeup_event, 1);
            } else {
                Sleep(1);
            }
        }
    }

    InterlockedExchange(&g_engine.sched_thread_running, 0);
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeCoreInit(const WQE_OPTIONS *opts_in) {
    if (InterlockedCompareExchange(&g_engine.running, 0, 0)) {
        return WQE_OK;   /* Already running */
    }

    /* Zero state (preserve nothing) */
    memset(&g_engine, 0, sizeof(g_engine));
    g_engine.start_ms = wqe_now_ms();
    g_engine.rate_last_ms = g_engine.start_ms;

    /* PATCH 18 — init game-active window to 5000 ms. Must come AFTER
     * memset above (which would otherwise zero it). */
    g_engine.game_active_window_ms = 5000;
    g_engine.last_game_packet_ms = 0;
    InitializeCriticalSection(&g_engine.delay_lock);  /* Timer Wheel */

    /* ─────────────────────────────────────────────────────────────
     * Issue 2 — create the auto-reset event used by tick_thread_proc
     * to wait at 1ms granularity instead of Sleep(100).
     * ───────────────────────────────────────────────────────────── */
    g_engine.tick_wakeup_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* Pacing/queue-latency patch — sched_wakeup_event (auto-reset).
     * See the comment in the engine struct above. */
    g_engine.sched_wakeup_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* ─────────────────────────────────────────────────────────────
     * Issue 4 — allocate the queued-pkt pool used by the scheduler
     * thread to take ownership of packet+addr copies while they
     * wait in the scheduler queue. Capacity is fixed at compile time
     * (WQE_QUEUED_PKT_POOL_CAP). Each entry is small (8 + 4 + 64 + 4
     * = ~80 bytes), so 256 entries ≈ 20 KB.
     * ───────────────────────────────────────────────────────────── */
    g_engine.queued_pkt_pool = (struct WQE_QUEUED_PKT *)
        WqeAlloc(sizeof(struct WQE_QUEUED_PKT) * WQE_QUEUED_PKT_POOL_CAP);
    if (g_engine.queued_pkt_pool) {
        memset(g_engine.queued_pkt_pool, 0,
               sizeof(struct WQE_QUEUED_PKT) * WQE_QUEUED_PKT_POOL_CAP);
    }
    InitializeCriticalSection(&g_engine.queued_pkt_lock);

    /* Default options */
    WQE_OPTIONS defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.log_level = WQE_LOG_INFO;
    defaults.enable_scheduler_thread = 1;
    defaults.enable_tick_thread = 1;
    defaults.enable_export_thread = 0;
    defaults.enable_control_pipe = 0;
    defaults.enable_dpi = 1;
    defaults.enable_features = 1;
    defaults.enable_periodicity = 1;
    defaults.enable_classify = 1;
    defaults.enable_crossflow = 1;
    defaults.enable_sched = 1;
    defaults.enable_lines = 1;
    defaults.enable_policy = 1;
    defaults.enable_stealth = 1;
    defaults.enable_stats = 1;
    defaults.enable_profiles = 1;
    defaults.fail_open = 1;
    defaults.log_startup = 1;
    defaults.worker_threads = 1;

    if (opts_in) {
        g_engine.opts = *opts_in;
        /* Fill unset fields with defaults */
        if (g_engine.opts.log_level == 0)
            g_engine.opts.log_level = defaults.log_level;
        if (g_engine.opts.fail_open == 0)
            g_engine.opts.fail_open = defaults.fail_open;
        if (g_engine.opts.worker_threads == 0)
            g_engine.opts.worker_threads = defaults.worker_threads;
    } else {
        g_engine.opts = defaults;
    }

    const WQE_OPTIONS *opts = &g_engine.opts;

    /* ─── 1. Util (logging + rand + timer) ─── */
    WQE_STATUS s = init_util(opts);
    if (s != WQE_OK) return s;

    if (opts->log_startup) {
        WqeLog(WQE_LOG_INFO, "═══════════════════════════════════════");
        WqeLog(WQE_LOG_INFO, "WQE Core v%s starting", WQE_VERSION_STRING);
        WqeLog(WQE_LOG_INFO, "═══════════════════════════════════════");
    }

    /* ─── 2. Config ─── */
    s = init_config(opts);
    if (s != WQE_OK) goto fail_util;

    /* Snapshot config for later */
    {
        const WQE_CONFIG *c = WqeConfigGet();
        if (c) g_engine.cfg_snapshot = *c;
    }

    /* ★★ BUG FIX: اگر [Global] enabled=0، هیچ زیرسیستمی راه‌اندازی
     *     نکن و Core را running نکن. قبلاً این چک وجود نداشت و
     *     disabled کردن QoS از config هیچ اثری نداشت — چون
     *     WqeConfigGet() مقدار پیش‌فرض (enabled=1) را برمی‌گرداند
     *     اگر WqeConfigLoad شکست بخورد. حتی اگر فایل درست لود
     *     شود، WqeCoreInit هرگز cfg->global.enabled را نمی‌خواند. */
    if (!g_engine.cfg_snapshot.global.enabled) {
        if (opts->log_startup) {
            WqeLog(WQE_LOG_INFO,
                    "WQE Core: [Global] enabled=0 — QoS disabled by config");
        }
        WqeConfigShutdown();
        WqeUtilShutdown();
        return WQE_OK;   /* موفق ولی disabled؛ running=0 */
    }

    /* ─── 3. Parser ─── */
    s = init_parser(opts);
    if (s != WQE_OK) goto fail_config;

    /* ─── 4. Flow ─── */
    s = init_flow(opts);
    if (s != WQE_OK) goto fail_parser;

    /* ─── 5. DPI ─── */
    s = init_dpi(opts);
    if (s != WQE_OK) goto fail_flow;

    /* ─── 6. Features ─── */
    s = init_features(opts);
    if (s != WQE_OK) goto fail_dpi;

    /* ─── 7. Periodicity ─── */
    s = init_periodicity(opts);
    if (s != WQE_OK) goto fail_features;

    /* ─── 8. Score ─── */
    s = init_score(opts);
    if (s != WQE_OK) goto fail_period;

    /* ─── 9. Classify ─── */
    s = init_classify(opts);
    if (s != WQE_OK) goto fail_score;

    /* ─── 10. Crossflow ─── */
    s = init_crossflow(opts);
    if (s != WQE_OK) goto fail_classify;

    /* ─── 12. Scheduler ─── */
    s = init_sched(opts);
    if (s != WQE_OK) goto fail_crossflow;

    /* ─── 15. Lines ─── */
    s = init_lines(opts);
    if (s != WQE_OK) goto fail_sched;

    /* ─── 16. Policy ─── */
    s = init_policy(opts);
    if (s != WQE_OK) goto fail_lines;

    /* ─── 17. Stealth ─── */
    s = init_stealth(opts);
    if (s != WQE_OK) goto fail_policy;

    /* ─── 19. Stats ─── */
    s = init_stats(opts);
    if (s != WQE_OK) goto fail_stealth;

    /* ─── 20. Profiles ─── */
    s = init_profiles(opts);
    if (s != WQE_OK) goto fail_stats;

    /* ─── 21. Control plane ─── */
    s = init_control(opts);
    if (s != WQE_OK) goto fail_profiles;

    /* ─── Register all subsystems ─── */
    g_engine.subsystems_active =
        WQE_SUB_DPI | WQE_SUB_FEATURES | WQE_SUB_PERIODICITY |
        WQE_SUB_CLASSIFY | WQE_SUB_CROSSFLOW |
        WQE_SUB_SCHED | WQE_SUB_LINES | WQE_SUB_POLICY |
        WQE_SUB_STEALTH | WQE_SUB_STATS | WQE_SUB_PROFILES;

    /* ─── Start threads ─── */
    InterlockedExchange(&g_engine.shutdown_requested, 0);

    if (opts->enable_tick_thread) {
        g_engine.tick_thread = CreateThread(NULL, 0, tick_thread_proc,
                                              NULL, 0, NULL);
        if (g_engine.tick_thread) {
            InterlockedExchange(&g_engine.tick_thread_running, 1);
        }
    }

    if (opts->enable_scheduler_thread && g_engine.sched) {
        g_engine.sched_thread = CreateThread(NULL, 0, sched_thread_proc,
                                               NULL, 0, NULL);
        if (g_engine.sched_thread) {
            InterlockedExchange(&g_engine.sched_thread_running, 1);
        }
    }

    InterlockedExchange(&g_engine.running, 1);

    engine_lifecycle(WQE_EV_STARTED);

    WqeLog(WQE_LOG_INFO,
            "WQE Core initialized: subsystems=0x%X",
            g_engine.subsystems_active);
    return WQE_OK;

    /* ═══ Cleanup on failure ═══ */
fail_profiles:
    WqeStatsShutdown();
fail_stats:
    WqeStealthShutdown();
fail_stealth:
    WqePolicyShutdown();
fail_policy:
    WqeLineShutdown();
fail_lines:
    if (g_engine.sched) {
        WqeSchedDestroy(g_engine.sched);
        g_engine.sched = NULL;
    }
fail_sched:
    WqeCrossflowShutdown();
fail_crossflow:
    WqeClassifyShutdown();
fail_classify:
    WqeScoreShutdown();
fail_score:
    WqePeriodShutdown();
fail_period:
    WqeFeaturesShutdown();
fail_features:
    WqeDpiShutdown();
fail_dpi:
    WqeFlowShutdown();
fail_flow:
    WqeParserShutdown();
fail_parser:
fail_config:
    WqeConfigShutdown();
fail_util:
    WqeUtilShutdown();
    return s;
}

VOID WqeCoreShutdown(VOID) {
    if (!InterlockedCompareExchange(&g_engine.running, 0, 0)) return;

    WqeLog(WQE_LOG_INFO, "WQE Core shutting down...");
    engine_lifecycle(WQE_EV_STOPPED);

    /* Signal threads */
    InterlockedExchange(&g_engine.shutdown_requested, 1);

    /* ─────────────────────────────────────────────────────────────
     * Issue 2 — wake the tick thread so it can observe the
     * shutdown flag without waiting up to 1ms on its event. (The
     * wait is short, but signalling makes shutdown deterministic.)
     * ───────────────────────────────────────────────────────────── */
    if (g_engine.tick_wakeup_event) {
        SetEvent(g_engine.tick_wakeup_event);
    }
    /* Pacing/queue-latency patch — wake the scheduler thread on shutdown. */
    if (g_engine.sched_wakeup_event) {
        SetEvent(g_engine.sched_wakeup_event);
    }

    /* Wait for threads */
    if (g_engine.tick_thread) {
        WaitForSingleObject(g_engine.tick_thread, 5000);
        CloseHandle(g_engine.tick_thread);
        g_engine.tick_thread = NULL;
    }
    if (g_engine.sched_thread) {
        WaitForSingleObject(g_engine.sched_thread, 5000);
        CloseHandle(g_engine.sched_thread);
        g_engine.sched_thread = NULL;
    }

    /* ─────────────────────────────────────────────────────────────
     * Issue 2 — close the tick wakeup event we created in WqeCoreInit.
     * ───────────────────────────────────────────────────────────── */
    if (g_engine.tick_wakeup_event) {
        CloseHandle(g_engine.tick_wakeup_event);
        g_engine.tick_wakeup_event = NULL;
    }
    /* Pacing/queue-latency patch — close sched wakeup event. */
    if (g_engine.sched_wakeup_event) {
        CloseHandle(g_engine.sched_wakeup_event);
        g_engine.sched_wakeup_event = NULL;
    }

    /* ─────────────────────────────────────────────────────────────
     * Issue 4 — drain and free the queued-pkt pool. Any in-flight
     * packets still held by scheduler items will leak here (their
     * WqeSchedDestroy happens below). For safety, walk the pool and
     * free any non-NULL pkt pointers before tearing the pool down.
     * ───────────────────────────────────────────────────────────── */
    if (g_engine.queued_pkt_pool) {
        for (uint32_t i = 0; i < WQE_QUEUED_PKT_POOL_CAP; i++) {
            if (g_engine.queued_pkt_pool[i].pkt) {
                WqeFree(g_engine.queued_pkt_pool[i].pkt);
                g_engine.queued_pkt_pool[i].pkt = NULL;
            }
            g_engine.queued_pkt_pool[i].in_use = 0;
        }
        WqeFree(g_engine.queued_pkt_pool);
        g_engine.queued_pkt_pool = NULL;
    }
    DeleteCriticalSection(&g_engine.queued_pkt_lock);

    /* ─── Shutdown subsystems in reverse order ─── */
    WqeControlShutdown();
    WqeProfilesShutdown();
    WqeStatsShutdown();
    WqeStealthShutdown();
    WqePolicyShutdown();
    WqeLineShutdown();

    if (g_engine.sched) {
        WqeSchedDestroy(g_engine.sched);
        g_engine.sched = NULL;
    }
    WqeSchedShutdown();
    WqeCrossflowShutdown();
    WqeClassifyShutdown();
    WqeScoreShutdown();
    WqePeriodShutdown();
    WqeFeaturesShutdown();
    WqeDpiShutdown();
    WqeFlowShutdown();
    WqeParserShutdown();
    WqeConfigShutdown();
    WqeUtilShutdown();

    InterlockedExchange(&g_engine.running, 0);
}

BOOL WqeCoreIsRunning(VOID) {
    return (BOOL)InterlockedCompareExchange(&g_engine.running, 0, 0);
}

WQE_ENGINE *WqeCoreGetEngine(VOID) {
    return &g_engine;
}

WQE_TIME_MS WqeCoreStartTime(VOID) {
    return g_engine.start_ms;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5.5 — Flow Controller (Smart Duplicate & HitReg Balance)
 *
 *  این بخش جلوی flood رو می‌گیره و hitreg رو بهتر می‌کنه.
 *  کارش:
 *    1. شمارش tx/rx پکت‌ها در پنجره‌ی ۱ ثانیه
 *    2. اگه packet loss بالا بره، duplicate رو قطع می‌کنه
 *    3. اگه tx_rate_cap ست شده باشه، جلوی ارسال بیش از حد رو می‌گیره
 * ═══════════════════════════════════════════════════════════════════════ */

static __forceinline void wqe_flow_controller_update(
    WQE_FLOW *f, int is_outbound, const WQE_PARSED *p,
    WQE_TIME_MS now_ms)
{
    if (!f) return;

    /* پنجره‌ی ۱ ثانیه‌ای */
    if (now_ms - f->fc_window_start_ms >= 1000) {
        f->fc_tx_window_pkts = 0;
        f->fc_rx_window_pkts = 0;
        f->fc_window_start_ms = now_ms;
        /* اگه loss streak داشتیم ولی الان پنجره جدید شد، reset کن */
        if (f->fc_loss_streak > 3) {
            /* هنوز هم مشکل داریم — duplicate رو خاموش نگه‌دار */
        } else {
            f->fc_loss_streak = 0;
            f->fc_dup_enabled = 1;  /* دوباره duplicate مجازه */
        }

        /* ★ ACK Balancing: reset شمارنده‌های ACK/Data */
        f->fc_ack_tx_count = 0;
        f->fc_data_rx_count = 0;

        /* ★ Burst-Aware: شارژ اعتبار burst */
        if (f->fc_burst_max > 0) {
            f->fc_burst_credits = f->fc_burst_max;
            f->fc_burst_last_fill_ms = now_ms;
        }
    }

    if (is_outbound) {
        f->fc_tx_window_pkts++;

        /* ★ ACK Balancing: اگه این پکت ACK خالص هست */
        if (p && p->is_tcp && p->view.payload_len == 0 &&
            (p->view.tcp_flags & 0x10)) {  /* ACK flag */
            f->fc_ack_tx_count++;
            f->fc_last_ack_tx_ms = now_ms;
        }
    } else {
        f->fc_rx_window_pkts++;
        /* پکت دریافتی = سرور جواب داده = شبکه سالمه */
        f->fc_loss_streak = 0;

        /* ★ ACK Balancing: اگه دیتای دریافتی داریم */
        if (p && p->view.payload_len > 0) {
            f->fc_data_rx_count++;
            /* برای هر دیتای دریافتی، یه اعتبار ACK بده */
            if (f->fc_ack_deficit > 0) f->fc_ack_deficit--;
        }
    }
}

/*
 * تصمیم می‌گیره آیا duplicate مجازه یا نه.
 * برمی‌گردونه: 1 = duplicate مجازه، 0 = نباید duplicate کنه
 */
static __forceinline int wqe_flow_controller_allow_dup(
    WQE_FLOW *f, const WQE_RULE *rule, WQE_TIME_MS now_ms)
{
    if (!f || !rule) return 1;

    /* اگه smart_duplicate خاموش باشه، همیشه duplicate کن */
    if (!rule->smart_duplicate) return 1;

    /* اگه duplicate از قبل قطع شده، اجازه نده */
    if (!f->fc_dup_enabled) {
        /* هر ۲ ثانیه یه بار امتحان کن ببین شبکه بهتر شده یا نه */
        if (now_ms - f->fc_last_dup_ms > 2000) {
            f->fc_dup_enabled = 1;  /* دوباره روشن کن */
            f->fc_last_dup_ms = now_ms;
        } else {
            return 0;
        }
    }

    /* اگه tx به‌مراتب بیشتر از rx باشه، یعنی پکت‌ها نمی‌رسن */
    if (f->fc_tx_window_pkts > 10 && f->fc_rx_window_pkts == 0) {
        /* هیچ جوابی از سرور نگرفتیم — احتمالاً loss داریم */
        f->fc_loss_streak++;
        if (f->fc_loss_streak >= 3) {
            f->fc_dup_enabled = 0;  /* duplicate رو قطع کن */
            f->fc_last_dup_ms = now_ms;
            return 0;
        }
    }

    /* اگه flow RTT خیلی بالا باشه، duplicate نکن */
    if (f->rtt_ms > 300) {
        return 0;
    }

    return 1;
}

/*
 * ★ ACK Balancing (HitReg Fix)
 * تصمیم می‌گیره آیا ارسال این ACK مجازه یا باید تأخیر بیفته.
 * برمی‌گردونه: 1 = ارسال کن، 0 = صبر کن (drop موقت)
 * منطق: به‌ازای هر N پکت دیتای دریافتی، فقط M تا ACK بفرست.
 * این کار از flood ACK جلوگیری می‌کنه و hitreg رو بهتر می‌کنه.
 */
static __forceinline int wqe_flow_controller_allow_ack(
    WQE_FLOW *f, WQE_TIME_MS now_ms)
{
    if (!f) return 1;

    /* ★ DISABLED — برای بازی این check خطرناکه.
     * بازی‌ها ACK زیاد می‌فرستن بدون دیتای متقابل.
     * اگه فعال باشه، gateway lag می‌کنه و crash می‌شه.
     *
     * قبلاً: data_recv==0 && ack_tx_count > 2 → drop
     * الان: هیچ چکی نمی‌کنیم — همه ACK ها مجازن
     */
#if 0
    /* اگه هیچ دیتای دریافتی نداشتیم، ACK نده */
    if (f->fc_data_rx_count == 0 && f->fc_ack_tx_count > 2) {
        return 0;
    }

    /* ★ تعادل ACK/Data: اگه ACK خیلی بیشتر از دیتای دریافتی باشه */
    if (f->fc_ack_tx_count > 0 && f->fc_data_rx_count > 0) {
        if (f->fc_ack_tx_count > f->fc_data_rx_count * 2) {
            f->fc_ack_deficit++;
            return 0;
        }
    }
#endif

    return 1;   /* ← همیشه مجاز */
}

/*
 * ★ Burst-Aware Rate Limit
 * تصمیم می‌گیره آیا این پکت باید drop بشه به‌خاطر rate limit.
 * برمی‌گردونه: 1 = ارسال کن، 0 = drop کن
 * منطق: یه cap سخت داره، ولی اجازه می‌ده تو بازه‌های کوتاه ازش رد بشه
 * (تا ۲ برابر cap) با استفاده از اعتبار burst.
 */
static __forceinline int wqe_flow_controller_allow_send(
    WQE_FLOW *f, const WQE_RULE *rule, WQE_TIME_MS now_ms,
    uint32_t pkt_len)
{
    if (!f || !rule) return 1;

    /* ─── pps-based cap (legacy tx_rate_cap) ─── */
    if (rule->tx_rate_cap == 0) {
        /* fall through to byte check */
    } else if (f->fc_tx_window_pkts >= rule->tx_rate_cap) {
        /* از cap رد شد — آیا اعتبار burst داریم؟ */
        if (f->fc_burst_credits > 0) {
            f->fc_burst_credits--;
            /* fall through to byte check (still need to honor bps cap) */
        } else {
            return 0;
        }
    } else {
        /* اگه cap ست شده ولی هنوز بهش نرسیدیم، اول بذار burst max رو set کنه */
        if (f->fc_burst_max == 0) {
            f->fc_burst_max = rule->tx_rate_cap * 2;
            f->fc_burst_credits = f->fc_burst_max;
            f->fc_burst_last_fill_ms = now_ms;
        }
    }

    /* ═════ PATCH 13 — byte-based rate_limit_bps enforcement ═════
     * Previously action.rate_limit_bps / rule->rate_limit_bps was
     * parsed but the deleted shaper module was the only thing that
     * would have honored it. We now do it inline in the Flow
     * Controller using a 1-second sliding window per flow. */
    if (rule->rate_limit_bps > 0) {
        /* Window rollover */
        if (now_ms - f->fc_bytes_window_start_ms >= 1000) {
            f->fc_tx_window_bytes = 0;
            f->fc_bytes_window_start_ms = now_ms;
        }
        /* Lazily sync the cap from the rule (in case config hot-reloaded) */
        f->fc_tx_bytes_cap = rule->rate_limit_bps / 8;  /* bps → bytes/s */

        if (f->fc_tx_window_bytes + pkt_len > f->fc_tx_bytes_cap) {
            return 0;  /* would exceed bps cap — drop */
        }
        /* Account for it; will be deducted on actual send */
        f->fc_tx_window_bytes += pkt_len;
    }

    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Packet processing pipeline
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_RESULT WqeCoreProcessInternal(uint8_t *pkt, UINT *len,
                                    WINDIVERT_ADDRESS *addr,
                                    HANDLE wd_handle,
                                    BOOL is_outbound,
                                    uint32_t line_id,
                                    uint32_t skip_mask,
                                    WQE_PROCESS_RESULT *result)
{
    WQE_TIME_US t0 = WqeTimerNowUs();
    WQE_TIME_MS now = wqe_now_ms();
    WQE_RESULT rc = WQE_RESULT_PASS;

    UINT pkt_len = *len;

    /* matched_rule is forward-declared; the actual lookup happens
     * after policy evaluation (line ~2110 originally). For now NULL. */
    const WQE_RULE *matched_rule = NULL;

    /* ─── Global enable check ─── */
    if (!InterlockedCompareExchange(&g_engine.running, 0, 0)) {
        return WQE_RESULT_PASS;
    }
    if (InterlockedCompareExchange(&g_engine.drop_all, 0, 0)) {
        return wqe_mark_drop(result, WQE_DROP_DROP_ALL,
                              0, 0, 0, "drop_all flag set");
    }

    InterlockedIncrement64(&g_engine.st_packets_in);
    InterlockedExchangeAdd64(&g_engine.st_bytes_in, (LONG64)pkt_len);

    if (result) {
        memset(result, 0, sizeof(*result));
        result->copies = 1;
        result->line_id = line_id;
        result->fallback_line_id = UINT32_MAX;
        result->len_out = pkt_len;
    }

    /* ═══════════════════════════════════════════════════════
     *  1. PARSE
     *  ═══════════════════════════════════════════════════════ */
    WQE_PARSED parsed;
    if (!(skip_mask & WQE_SKIP_ALL) || 1) {
        WQE_STATUS ps = WqeParse(pkt, pkt_len, NULL, &parsed);
        if (ps != WQE_OK) {
            InterlockedIncrement64(&g_engine.st_parse_errors);
            if (result) {
                result->result = WQE_RESULT_PASS;
                result->drop_reason = (uint8_t)WQE_DROP_PARSE_FAIL;
                _snprintf_s(result->drop_detail,
                            sizeof(result->drop_detail),
                            _TRUNCATE, "parse_status=%d", (int)ps);
            }
            WqeLogRateLimited("parse_fail", WQE_LOG_WARN, 10,
                              "PARSE FAILED status=%d len=%u (fail-open pass)",
                              (int)ps, (unsigned)pkt_len);
            return WQE_RESULT_PASS;   /* fail-open */
        }
        InterlockedIncrement64(&g_engine.st_packets_parsed);
    }

    /* ═══════════════════════════════════════════════════════
     *  2. FLOW LOOKUP
     *  ═══════════════════════════════════════════════════════ */
    WQE_FLOW *flow = NULL;
    if (!(skip_mask & WQE_SKIP_FEATURES)) {
        flow = WqeFlowGet(&parsed.tuple, 1);
    }

    /* ═══════════════════════════════════════════════════════
     *  3. DPI (once per flow, cached)
     *  ═══════════════════════════════════════════════════════ */
    const WQE_DPI_RESULT *dpi = NULL;
    if (flow && !(skip_mask & WQE_SKIP_DPI) &&
        g_engine.opts.enable_dpi) {
        dpi = WqeFlowGetDpi(flow);
        if (!dpi) {
            WQE_DPI_RESULT dr;
            if (WqeDpiProbe(pkt, pkt_len, &parsed, &dr) == WQE_OK &&
                dr.flags != 0) {
                WqeFlowSetDpi(flow, &dr);
                dpi = WqeFlowGetDpi(flow);
            }
        }
    }

    /* ═══════════════════════════════════════════════════════
     *  4. FEATURES UPDATE
     *  ═══════════════════════════════════════════════════════ */
    if (flow && !(skip_mask & WQE_SKIP_FEATURES) &&
        g_engine.opts.enable_features) {
        if (!flow->feat_state) {
            flow->feat_state = WqeFeatStateCreate();
        }
        if (flow->feat_state) {
            WqeFeatUpdate((WQE_FEAT_STATE *)flow->feat_state, flow,
                            &parsed, dpi, pkt_len, is_outbound, now);
        }
    }

    /* ═══════════════════════════════════════════════════════
     *  5. PERIODICITY
     *  ═══════════════════════════════════════════════════════ */
    if (flow && !(skip_mask & WQE_SKIP_FEATURES) &&
        g_engine.opts.enable_periodicity) {
        WqePeriodOnPacket(flow, now, is_outbound);
    }

    /* ═══════════════════════════════════════════════════════
     *  6. FLOW UPDATE (counters، state machine)
     *  ═══════════════════════════════════════════════════════ */
    if (flow) {
        WqeFlowUpdate(flow, &parsed, pkt_len, is_outbound, now);
    }

    /* ═══════════════════════════════════════════════════════
     *  7. CROSSFLOW on packet
     *  ═══════════════════════════════════════════════════════ */
    if (!(skip_mask & WQE_SKIP_FEATURES) &&
        g_engine.opts.enable_crossflow) {
        WqeCfOnPacket(&parsed.tuple, pkt_len, is_outbound, now);
    }

    /* ═══════════════════════════════════════════════════════
     *  8. BUILD CONTEXT (features + classification)
     *  ═══════════════════════════════════════════════════════ */
    WQE_FEAT_CTX fctx;
    memset(&fctx, 0, sizeof(fctx));
    fctx.line_id = line_id;

    if (g_engine.opts.enable_crossflow) {
        const char *sni = (dpi && (dpi->flags & WQE_DPI_F_SNI))
                        ? dpi->sni : NULL;
        WqeCfFillContext(parsed.view.src_ip, parsed.view.dst_ip,
                          sni, &fctx);
    }

    /* Feature vector */
    WQE_FEATURE_VEC fvec;
    WqeFeatReset(&fvec);

    if (flow && flow->feat_state &&
        !(skip_mask & WQE_SKIP_FEATURES)) {
        WqeFeatExtract((WQE_FEAT_STATE *)flow->feat_state, flow,
                        &parsed, dpi, &fctx, &fvec);
    }

    /* ═══════════════════════════════════════════════════════
     *  9. CLASSIFY (با cache — اگه flow قبلاً classify شده، دوباره classify نکن)
     *  ═══════════════════════════════════════════════════════ */
    WQE_CLS_RESULT cls_result;
    memset(&cls_result, 0, sizeof(cls_result));

    if (flow && !(skip_mask & WQE_SKIP_CLASSIFY) &&
        g_engine.opts.enable_classify) {

        /* ★ Flow classification cache:
         * اگه flow قبلاً با اطمینان بالا classify شده، نتیجه‌ی قبلی رو استفاده کن.
         * فقط هر ۵ ثانیه یک‌بار re-classify کن تا اگر رفتار flow تغییر کرد، به‌روز بشه. */
        int use_cached = 0;
        if ((flow->flags & WQE_FLOW_F_CLASSIFIED) &&
            flow->cls != WQE_CLASS_UNKNOWN &&
            flow->cls_confidence_permille >= 600) {  /* 60% اطمینان */
            /* اگه کمتر از ۵ ثانیه از آخرین classify گذشته، از cache استفاده کن */
            if (now - flow->last_seen_ms < 5000) {
                cls_result.cls = (WQE_CLASS)flow->cls;
                cls_result.confidence = (double)flow->cls_confidence_permille / 1000.0;
                use_cached = 1;
            }
        }

        if (!use_cached) {
            if (!flow->cls_state) {
                WqeClsStateAttach(flow);
            }

            WQE_PERIOD_RESULT pr;
            WQE_PERIOD_RESULT *pr_ptr = NULL;
            if (flow->period_state) {
                if (WqePeriodAnalyze((WQE_PERIOD_STATE *)flow->period_state,
                                       &pr) == WQE_OK) {
                    pr_ptr = &pr;
                }
            }

            WqeClassify((WQE_CLS_STATE *)flow->cls_state, &fvec, dpi,
                         pr_ptr, &fctx, NULL, &cls_result);

            if (cls_result.cls != WQE_CLASS_UNKNOWN) {
                WqeFlowSetClass(flow, cls_result.cls,
                                 (uint16_t)(cls_result.confidence * 1000.0));
            }

            InterlockedIncrement64(&g_engine.st_packets_classified);

            /* Notify profiles for auto-switch */
            if (g_engine.opts.enable_profiles) {
                WQE_PROFILES *pm = WqeProfilesGlobal();
                if (pm && cls_result.cls != WQE_CLASS_UNKNOWN) {
                    uint32_t flow_count = WqeCfFlowCountHost(
                        parsed.view.src_ip);
                    WqeProfilesOnClassified(pm, cls_result.cls,
                                              cls_result.confidence,
                                              flow_count, now);
                }
            }
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 10. POLICY EVALUATE
     *  ═══════════════════════════════════════════════════════ */
    WQE_ACTION action;
    WqePolicyActionDefaults(&action);
    action.copies = 1;
    action.line_id = line_id;
    action.line_fallback_id = UINT32_MAX;
    action.cls = (uint32_t)cls_result.cls;

    int has_action = 0;

    /* Query NP/GameBubble once per packet. It is read-only and returns false
     * when NP or GameBubble is disabled, preserving the legacy QoS decision. */
    BOOL np_game_override = WinDivertNpIsGameFlow(
        parsed.view.src_ip, parsed.view.src_port,
        parsed.view.dst_ip, parsed.view.dst_port,
        parsed.view.proto, is_outbound ? TRUE : FALSE);

    /* PATCH 18 — track game traffic activity.
     * Update the global "last seen game packet" timestamp whenever
     * we identify a packet as belonging to the game class. This is
     * used by drop_during_gaming rules below to silence background
     * traffic during active gameplay.
     *
     * We also update on gaming ports as a fast-path (before
     * classification finishes warming up). */
    if (cls_result.cls == WQE_CLASS_GAME ||
        WqeIsGamingBehavior(flow, &parsed, now, np_game_override)) {
        InterlockedExchange64(&g_engine.last_game_packet_ms,
                               (LONG64)now);
    }

    if (!(skip_mask & WQE_SKIP_POLICY) && g_engine.opts.enable_policy) {
        WQE_POLICY *pol = WqePolicyGlobal();
        if (pol) {
            WQE_MATCH_CTX mctx;
            memset(&mctx, 0, sizeof(mctx));
            mctx.pkt = pkt;
            mctx.pkt_len = pkt_len;
            mctx.parsed = &parsed;
            mctx.is_outbound = is_outbound;
            mctx.flow = flow;
            mctx.flow_hash = flow ? flow->hash : 0;
            mctx.dpi = dpi;
            mctx.feat = &fvec;
            mctx.cls = &cls_result;
            mctx.ctx = &fctx;
            mctx.now_ms = now;
            mctx.line_id = line_id;

            WqePolicyEvaluate(pol, &mctx, &action);
            has_action = 1;

            if (action.rule_id != 0) {
                InterlockedIncrement64(&g_engine.st_packets_matched);
            }

            /* Record rule stats */
            WQE_STATS *stats = WqeStatsGlobal();
            if (stats && action.rule_id != 0) {
                WqeStatsOnRuleMatch(stats, action.rule_id, pkt_len, now);
            }
        }
    }

    /* ═══════════════════════════════════════════════════════════════════════
     * GAME TRAFFIC RUNTIME SAFETY OVERRIDE
     *
     * چرا این patch لازمه:
     *   config ممکنه برای rule بازی مقادیر مخرب داشته باشه
     *   (pacing=5، sched_level=7، dscp=EF، tos=0x10).
     *   کد اینجا مقادیر رو برای game traffic به safe value override
     *   می‌کنه تا بازی همیشه با بهترین تنظیمات اجرا بشه.
     *
     * این همان "fix the code so it works" است — config author هرچی
     * بنویسد، کد حفاظت می‌کند بدون این‌که نیاز باشه config رو دست بزنی.
     *
     * فقط روی game traffic اثر دارد (cls=GAME یا behavior=game).
     * همه‌ی ruleهای دیگه (Discord، bulk، stream، DNS) دست‌نخورده‌اند.
     * ═══════════════════════════════════════════════════════════════════════ */
    if (has_action) {
        int is_game_traffic =
            (cls_result.cls == WQE_CLASS_GAME) ||
            (action.cls == WQE_CLASS_GAME) ||
            WqeIsGamingBehavior(flow, &parsed, now, np_game_override);

        if (is_game_traffic) {
            /* ── 1. حذف تأخیرهای مصنوعی ── */
            action.delay_ms         = 0;
            action.jitter_ms        = 0;
            action.pacing_ms        = 0;
            action.reorder_ms       = 0;
            action.reorder_prob     = 0;
            action.ramp_up_ms       = 0;

            /* ── 2. حذف عملیات مخرب ── */
            /* copies=1 → هیچ نسخه‌ی اضافه‌ای ساخته نمی‌شه.
            * WQE_ACTION فیلد `duplicate` ندارد؛ معادلش `copies` است.
            * smart_duplicate هم در WQE_ACTION نیست — فقط در
            * WqeFlowController روی `matched_rule` چک می‌شه، و اونجا
            * اگه copies=1 باشه هیچ duplicate‌ای رخ نمی‌ده. */
            action.copies           = 1;
            action.fec_ratio        = 0;
            action.sample_rate      = 0;
            action.corrupt_percent  = 0;
            action.frag_drop        = 0;
            action.drop_burst_aware = 0;
            action.drop_during_gaming = 0;

            /* ── 3. حذف rate limit روی game ── */
            action.rate_limit_bps   = 0;
            action.rate_limit_pps   = 0;
            action.cir_kbps         = 0;
            action.pir_kbps         = 0;

            /* ── 4. force بالاترین اولویت ── */
            action.sched_level = WQE_SCHED_LEVEL_HIGHEST;   /* = 0 */
            if (action.sched_weight < 128) action.sched_weight = 128;

            /* ── 5. DSCP: EF → CS0 (ISP ایران EF را drop می‌کند) ──
             * فقط برای game. VoIP همچنان EF دارد. */
            if (!action.dscp_set ||
                action.dscp == WQE_DSCP_EF ||
                action.dscp == WQE_DSCP_VOICE_ADMIT) {
                action.dscp     = WQE_DSCP_CS0;
                action.dscp_set = 1;
            }

            /* ── 6. TOS override حذف (با dscp تداخل دارد) ── */
            action.action_flags &= ~WQE_ACTION_F_MODIFY_TOS;
            action.tos = 0;

            /* ── 7. ECN هرگز روی game ── */
            action.ecn_set_enable = 0;

            /* ── 8. flagهای مربوطه را هم پاک کن ── */
            action.action_flags &= ~(WQE_ACTION_F_DELAY
                                    | WQE_ACTION_F_JITTER
                                    | WQE_ACTION_F_PACE
                                    | WQE_ACTION_F_REORDER
                                    | WQE_ACTION_F_DUPLICATE
                                    | WQE_ACTION_F_FEC
                                    | WQE_ACTION_F_SAMPLE
                                    | WQE_ACTION_F_RATE_LIMIT
                                    | WQE_ACTION_F_SHAPE
                                    | WQE_ACTION_F_CORRUPT
                                    | WQE_ACTION_F_FRAG_DROP);
        }
    }

    /* ─── Handle hard block / drop ─── */
    if (has_action) {
        if (action.block || action.rc == WQE_POLICY_RC_BLOCK) {
            WQE_STATS *stats = WqeStatsGlobal();
            if (stats) WqeStatsOnDrop(stats, action.rule_id,
                                        (WQE_CLASS)action.cls, pkt_len);
            if (result) result->rule_id = action.rule_id;
            return wqe_mark_drop(result, WQE_DROP_POLICY_BLOCK,
                                  action.rule_id, 0, 0,
                                  "rule='%s' block=1",
                                  action.rule_name ? action.rule_name : "?");
        }

        if (action.rc == WQE_POLICY_RC_DROP) {
            uint32_t roll = (uint32_t)WqeRandRange(99);
            if (action.drop_percent == 0 || roll < action.drop_percent) {
                WQE_STATS *stats = WqeStatsGlobal();
                if (stats) WqeStatsOnDrop(stats, action.rule_id,
                                            (WQE_CLASS)action.cls, pkt_len);
                if (result) result->rule_id = action.rule_id;
                return wqe_mark_drop(result, WQE_DROP_POLICY_DROP,
                                      action.rule_id,
                                      roll, action.drop_percent,
                                      "rule='%s' roll=%u%% < drop=%u%%",
                                      action.rule_name ? action.rule_name : "?",
                                      roll, action.drop_percent);
            }
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 11. STEALTH
     *  ═══════════════════════════════════════════════════════ */
    /* extra_pkt was 64 KB on stack — moved to heap to prevent
     * stack overflow in threads with small stack size. */
    uint8_t *extra_pkt = NULL;
    uint32_t extra_len = 0;

    if (!(skip_mask & WQE_SKIP_STEALTH) && g_engine.opts.enable_stealth) {
        WQE_STEALTH *stealth = WqeStealthGlobal();
        if (stealth) {
            extra_pkt = (uint8_t *)WqeAlloc(65535);
            if (extra_pkt) {
                WQE_STEALTH_DEC sdec;
                WqeStealthProcess(stealth, flow, pkt, &pkt_len, &parsed,
                                    extra_pkt, 65535, &extra_len,
                                    is_outbound, now, &sdec);
                if (extra_len > 0 && result) {
                    result->extra_pkt = extra_pkt;
                    result->extra_len = extra_len;
                    extra_pkt = NULL;  /* ownership transferred to result */
                }
            }
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 12. PACKET MODIFICATION
     *  ═══════════════════════════════════════════════════════ */
    if (has_action && WqePolicyActionModifies(&action)) {
        WqePolicyApplyModifications(&action, pkt, &pkt_len, &parsed);
        InterlockedIncrement64(&g_engine.st_packets_modified);
        if (result) result->modified = 1;
    }

    /* Recompute DSCP mark if set */
    if (has_action && action.dscp_set) {
        /* Already applied via modifications; ensure refresh */
    }

    /* PATCH: Look up matched rule for Flow Controller below.
     * The [Adaptive] inline mutation that lived here was removed
     * because it mutated WQE_RULE owned by config (use-after-free
     * on reload). [Adaptive] isn't even parsed by wqe_config.c.
     * Adaptive rate control on game is a no-op anyway (rate_limit_bps=0). */
    if (has_action && flow) {
        matched_rule = WqeConfigRuleById(action.rule_id);
    }

    /* ═══════════════════════════════════════════════════════
     * 12.5 REORDER (was dead config before)
     *
     * action.reorder_ms was parsed and stored but never consulted.
     * The original WqePolicyApplyStealth comment says "reorder is
     * not applied in-place; the caller schedules the packet with a
     * delay" — but the caller (this file) never did. We now add the
     * probabilistic reorder delay to the item's earliest_tx_ms so
     * the scheduler respects it. reorder_prob is the percentage
     * chance of the delay being applied. */
    if (has_action && (action.action_flags & WQE_ACTION_F_REORDER) &&
        action.reorder_ms > 0 && action.reorder_prob > 0) {
        uint32_t roll = WqeRandRange(99);   /* [0,99] */
        if (roll < action.reorder_prob) {
            /* Apply reorder as additional delay */
            uint32_t jit_delta = action.reorder_ms;
            if (jit_delta > 0) {
                /* uniform [0, reorder_ms] */
                jit_delta = WqeRandRange(action.reorder_ms);
            }
            /* Roll into action.delay_ms so it propagates to the
             * scheduler enqueue (item.earliest_tx_ms = now + delay_ms). */
            action.delay_ms += jit_delta;
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 12.6 FEC (Forward Error Correction) — was dead config before
     *
     * action.fec_ratio was parsed and stored but never consulted.
     * We now implement FEC as: every Nth packet on this flow gets
     * an extra copy (in addition to any duplicate=N). The flow
     * struct already has fec_counter (atomic) for this purpose. */
    if (has_action && flow &&
        (action.action_flags & WQE_ACTION_F_FEC) &&
        action.fec_ratio > 0) {
        uint64_t n = (uint64_t)InterlockedIncrement64(&flow->fec_counter);
        if (action.fec_ratio > 0 && (n % action.fec_ratio) == 0) {
            /* This packet is the FEC redundancy packet — emit extra copy */
            if (action.copies < 2) action.copies = 2;
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 12.7 SAMPLE_RATE — was dead config before
     *
     * action.sample_rate was parsed but never applied. Sample rate N
     * means only 1 in N packets on this flow passes through; the
     * remaining (N-1)/N are dropped. Useful for stats collection
     * without flooding. Applied BEFORE scheduler enqueue so dropped
     * packets never enter the queue. */
    if (has_action && flow &&
        (action.action_flags & WQE_ACTION_F_SAMPLE) &&
        action.sample_rate > 1) {
        /* PATCH: Don't increment — just read atomically. The old code
         * incremented both pkt_in AND pkt_out on every sample decision,
         * which doubled per-flow packet counters. */
        uint64_t idx = (uint64_t)(WQE_ATOMIC_GET64(&flow->pkt_in) +
                                   WQE_ATOMIC_GET64(&flow->pkt_out));
        if ((idx % action.sample_rate) != 0) {
            /* Drop this sample */
            return wqe_mark_drop(result, WQE_DROP_FLOW_RATE_CAP,
                                  action.rule_id,
                                  (uint32_t)idx, action.sample_rate,
                                  "sample_rate=%u idx=%llu",
                                  action.sample_rate,
                                  (unsigned long long)idx);
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 13. SHAPER (REMOVED — wqe_shaper.h deleted from project)
     *  ═══════════════════════════════════════════════════════ */
    /* Was: if (!(skip_mask & WQE_SKIP_SHAPER) && g_engine.opts.enable_shaper) { ... } */

    /* ═══════════════════════════════════════════════════════
     * 14. LINE SELECT
     *  ═══════════════════════════════════════════════════════ */
    uint32_t chosen_line = line_id;
    if (!(skip_mask & WQE_SKIP_LINE) && g_engine.opts.enable_lines) {
        WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
        if (mgr) {
            WQE_LINE_REQ req;
            memset(&req, 0, sizeof(req));
            req.flow_hash = flow ? flow->hash : 0;
            req.src_ip = parsed.view.src_ip;
            req.dst_ip = parsed.view.dst_ip;
            req.src_port = parsed.view.src_port;
            req.dst_port = parsed.view.dst_port;
            req.proto = parsed.view.proto;
            req.class_id = (uint16_t)action.cls;
            req.bytes = pkt_len;
            req.is_outbound = (uint8_t)(is_outbound ? 1 : 0);
            if (action.line_id != UINT32_MAX) {
                WQE_LINE_STATE *l = WqeLineGet(mgr, action.line_id);
                if (l) req.prefer_name = l->name;
            }
            if (action.line_fallback_id != UINT32_MAX) {
                WQE_LINE_STATE *l = WqeLineGet(mgr, action.line_fallback_id);
                if (l) req.fallback_name = l->name;
            }
            req.sticky = action.line_sticky;
            req.now_ms = now;

            WQE_LINE_DECISION dec;
            if (WqeLineSelect(mgr, &req, &dec) == WQE_LINE_RC_OK) {
                if (dec.line_id != UINT32_MAX) {
                    chosen_line = dec.line_id;
                }
            }
        }
    }

    /* ═══════════════════════════════════════════════════════
     * 15. TIMER WHEEL (delay_ms / jitter_ms واقعی) یا SCHEDULER یا DIRECT SEND
     *  ═══════════════════════════════════════════════════════ */

    /* ═══════════════════════════════════════════════════════════════
     * PATCH A — Early drop gate
     *
     * قبلاً drop_during_gaming و drop_burst_aware بعد از بلوک
     * timer-wheel چک می‌شدن، پس هر rule با delay_ms>1 کلاً bypass
     * می‌کرد. حالا قبل از هر enqueue چک می‌شن.
     * ═══════════════════════════════════════════════════════════════ */
    if (has_action) {
        WQE_DROP_GATE_CTX gate;
        gate.sched                  = g_engine.sched;
        gate.last_game_packet_ms    = &g_engine.last_game_packet_ms;
        gate.game_active_window_ms  = g_engine.game_active_window_ms;
        gate.burst_aware_slipped    = &g_engine.burst_aware_slipped;

        WQE_DROP_GATE_RESULT gr;
        WqeDropGateCheck(&action, &gate, pkt_len, now, &gr);
        if (gr.reason != WQE_DROP_NONE) {
            WQE_STATS *stats = WqeStatsGlobal();
            if (stats) WqeStatsOnDrop(stats, action.rule_id,
                                       (WQE_CLASS)action.cls, pkt_len);
            if (result) result->rule_id = action.rule_id;
            return wqe_mark_drop(result, gr.reason, action.rule_id,
                                  gr.value, gr.threshold,
                                  "early_drop rule='%s' reason=%s",
                                  action.rule_name ? action.rule_name : "?",
                                  wqe_drop_reason_name(gr.reason));
        }
    }

    /* ★ Timer Wheel: اگه delay_ms یا jitter_ms > 0، پکت رو تو delay_queue بذار */
    if (has_action && (action.delay_ms > 0 || action.jitter_ms > 0)) {
        uint32_t total_delay = action.delay_ms;
        if (action.jitter_ms > 0) {
            /* jitter تصادفی اضافه کن */
            total_delay += WqeRandRange(action.jitter_ms);
        }

        /* ─────────────────────────────────────────────────────────────
         * Issue 2 — fast-path: when delay_ms + jitter_ms <= 1ms, the
         * timer-wheel granularity (1ms, see tick_thread_proc) cannot
         * deliver the packet any earlier than the next tick, which
         * could turn a 1ms jitter into a 100ms stall under the old
         * Sleep(100). Even with the 1ms tick, queueing adds memory
         * pressure and a heap copy. For sub-tick delays we send the
         * packet immediately and skip the queue. The caller will see
         * WQE_RESULT_PASS / MODIFIED and inject synchronously.
         * ───────────────────────────────────────────────────────────── */
        if (total_delay <= 1) {
            /* Sub-tick delay is not queued. Keep ownership with the caller:
             * Relay/MT performs the single final send after this hook returns.
             * Sending through send_desc_fn here and then returning PASS/MODIFIED
             * made MT inject the same original packet a second time. */
            BOOL length_changed = (pkt_len != *len);
            *len = pkt_len;
            rc = length_changed ? WQE_RESULT_MODIFIED : WQE_RESULT_PASS;
            if (result) {
                result->result = rc;
                result->rule_id = action.rule_id;
                result->delay_ms = 0;
                result->line_id = chosen_line;
                result->len_out = pkt_len;
                result->modified = length_changed;
            }
            goto done;
        }

        WQE_STATUS ds = wqe_delay_enqueue(pkt, pkt_len, addr,
                                             total_delay, is_outbound ? 1 : 0);
        if (ds == WQE_OK) {
            InterlockedIncrement64(&g_engine.st_packets_queued);
            if (result) {
                result->result = WQE_RESULT_QUEUED;
                result->rule_id = action.rule_id;
                result->delay_ms = total_delay;
                result->line_id = chosen_line;
            }
            rc = WQE_RESULT_QUEUED;
            goto done;
        }
        /* اگه delay_queue پر بود، مستقیم بفرست (fail-open) */
    }

    /* ★ Scheduler: اگه rule صریحاً queue خواسته */
    int need_queue = 0;
    if (has_action) {
        if (action.rc == WQE_POLICY_RC_QUEUE) {
            need_queue = 1;
        }
    }

    if (need_queue && g_engine.sched) {
        WQE_SCHED_ITEM item;
        memset(&item, 0, sizeof(item));

        /* ─────────────────────────────────────────────────────────────
         * Issue 4 — copy pkt+addr into the queued-pkt pool BEFORE
         * enqueue. The previous code stored item.opaque=pkt, a pointer
         * into the MT caller's buffer that becomes invalid by the time
         * sched_thread_proc dequeues it. We now hand sched a pointer
         * to a WQE_QUEUED_PKT node whose lifetime is independent of the
         * MT hook. sched_thread_proc reads pkt+addr from the node and
         * releases it after send.
         * ───────────────────────────────────────────────────────────── */
        struct WQE_QUEUED_PKT *qp = wqe_queued_pkt_acquire(pkt, pkt_len, addr);
        if (!qp) {
            /* Pool full — fail open: send synchronously below. */
            goto sched_skip;
        }

        item.opaque = qp;
        item.len = pkt_len;
        item.flow_hash = flow ? flow->hash : 0;
        item.class_id = (uint16_t)action.cls;
        item.priority = (uint16_t)action.sched_level;
        item.level = action.sched_level;
        item.weight = action.sched_weight;
        item.enqueue_ms = now;
        item.deadline_ms = 0;
        item.earliest_tx_ms = now + action.delay_ms;
        item.line_id = chosen_line;

        /* Drop-burst-aware patch — propagate action.drop_burst_aware
         * and burst_cap to the scheduler item so WqeSchedEnqueue can
         * drop this packet when game levels are non-empty. */
        item.drop_burst_aware = (uint8_t)(action.drop_burst_aware ? 1 : 0);
        item.burst_cap = action.burst_cap;
        if (action.drop_burst_aware) {
            item.flags |= WQE_SCHED_ITEM_F_BURST_AWARE;
        }

        /* PATCH 14 — burst allowance (packets). The scheduler can
         * read this to allow up to N back-to-back sends before
         * forcing a pacing gap. */
        item.burst_pkts = action.burst;

        /* ═════ PATCH 15+16 — CIR/PIR token-bucket inline ═════
         * Previously rule.cir_kbps / rule.pir_kbps / rule.tcm_mode /
         * rule.cbs_bytes / rule.pbs_bytes were parsed but the deleted
         * shaper module was the only consumer. We now keep a tiny
         * per-flow token bucket in WQE_FLOW and consult it inline.
         *
         * Behavior:
         *   - refill: tokens += (now - last_refill) * CIR_bytes_per_ms
         *             yellow_tokens += (now - last_refill) * PIR_bytes_per_ms
         *             clamp at CBS / PBS
         *   - drop: if tcm_mode==srtcm and tokens < pkt_len and
         *             yellow_tokens < pkt_len → RED (drop)
         *   - mark yellow (ECN): if tokens < pkt_len but yellow ok
         *   - green (pass): tokens >= pkt_len → tokens -= pkt_len
         *   - For trtcm: yellow zone is the PIR-CIR gap, drop only
         *     above PIR.
         *
         * Game traffic should never set CIR/PIR — it should be
         * unlimited. So this whole block is a no-op for game flows. */
        if (flow && has_action &&
            (action.cir_kbps > 0 || action.pir_kbps > 0)) {
            /* Lazily sync bucket config from rule (handles hot-reload) */
            flow->tb_cir_bps = action.cir_kbps ? (action.cir_kbps * 1000ULL / 8) : 0;
            flow->tb_pir_bps = action.pir_kbps ? (action.pir_kbps * 1000ULL / 8) : 0;
            flow->tb_cbs_bytes = action.burst_kb ? (action.burst_kb * 1024) : 4096;
            flow->tb_pbs_bytes = action.burst_kb ? (action.burst_kb * 2048) : 8192;
            flow->tb_tcm_mode = 1;  /* default srtcm */
            if (matched_rule && matched_rule->tcm_mode_set) {
                flow->tb_tcm_mode = (uint8_t)matched_rule->tcm_mode;
            }

            /* Refill */
            WQE_TIME_MS dt = now - flow->tb_last_refill_ms;
            if (dt > 0 && flow->tb_last_refill_ms > 0) {
                int64_t add_green = (int64_t)(dt * (uint64_t)flow->tb_cir_bps / 1000);
                int64_t add_yellow = (int64_t)(dt * (uint64_t)flow->tb_pir_bps / 1000);
                flow->tb_tokens += add_green;
                flow->tb_tokens_yellow += add_yellow;
                if (flow->tb_tokens > (int64_t)flow->tb_cbs_bytes)
                    flow->tb_tokens = (int64_t)flow->tb_cbs_bytes;
                if (flow->tb_tokens_yellow > (int64_t)flow->tb_pbs_bytes)
                    flow->tb_tokens_yellow = (int64_t)flow->tb_pbs_bytes;
            }
            flow->tb_last_refill_ms = now;

            /* Three-color decision */
            int64_t need = (int64_t)pkt_len;
            if (flow->tb_tokens >= need) {
                /* GREEN — committed rate honored */
                flow->tb_tokens -= need;
                if (flow->tb_tokens_yellow >= need) flow->tb_tokens_yellow -= need;
            } else if (flow->tb_tokens_yellow >= need) {
                /* YELLOW — above CIR, below PIR; mark with ECN CE
                 * so upstream routers can de-prioritize. */
                flow->tb_tokens_yellow -= need;
                /* Make sure ECN CE gets stamped on the way out */
                action.ecn_set_enable = 1;
                action.ecn_set = 3;  /* CE */
            } else {
                /* RED — above PIR; drop */
                WQE_STATS *stats = WqeStatsGlobal();
                if (stats) WqeStatsOnDrop(stats, action.rule_id,
                                          (WQE_CLASS)action.cls, pkt_len);
                if (result) result->rule_id = action.rule_id;
                return wqe_mark_drop(result, WQE_DROP_FLOW_RATE_CAP,
                                      action.rule_id,
                                      (uint32_t)flow->tb_tokens,
                                      (uint32_t)flow->tb_tokens_yellow,
                                      "cir=%u pir=%u tokens=%lld yellow=%lld len=%u",
                                      flow->tb_cir_bps, flow->tb_pir_bps,
                                      (long long)flow->tb_tokens,
                                      (long long)flow->tb_tokens_yellow,
                                      pkt_len);
            }

            /* Mirror onto the sched item for stats/visibility */
            item.cir_kbps = action.cir_kbps;
            item.pir_kbps = action.pir_kbps;
            item.burst_bytes = action.burst_kb * 1024;
            item.tcm_mode = flow->tb_tcm_mode;
        }

        /* ===== Pacing patch (per-flow) =====
         * Previously action.pacing_ms was parsed and stored in the
         * action struct (with WQE_ACTION_F_PACE flag) but NEVER
         * consulted — pacing_ms was dead config. The flow struct
         * already exposes pacing_last_tx_ms / pacing_deficit fields
         * (see wqe_flow.h:181) but they were never written either.
         *
         * We now enforce per-flow pacing by pushing earliest_tx_ms
         * forward to (pacing_last_tx_ms + pacing_ms) when that lands
         * later than the delay-only deadline. This is a soft pacing
         * (≥1 ms granularity — bounded by the timer wheel). */
        /* PATCH: Skip pacing for game flows. Pacing on game = pure
         * latency cost (5ms on qos_rules1 Rule0). Even if the config
         * accidentally sets pacing_ms, we override it here. */
        int is_game_flow = (flow &&
            (flow->cls == WQE_CLASS_GAME ||
             WqeIsGamingBehavior(flow, &parsed, now, np_game_override)));
        if (flow && !is_game_flow &&
            (action.action_flags & WQE_ACTION_F_PACE) &&
            action.pacing_ms > 0) {
            WQE_TIME_MS paced = flow->pacing_last_tx_ms + action.pacing_ms;
            if (paced > item.earliest_tx_ms) {
                item.earliest_tx_ms = paced;
            }
            flow->pacing_last_tx_ms = item.earliest_tx_ms;
        }

        /* ===== Gaming fast-lane: تشخیص رفتاری =====
         * بدون پورت، بدون IP. اگر WqeIsGamingBehavior تأیید کند،
         * پاکت به بالاترین سطح strict می‌رود. */
        if (WqeIsGamingBehavior(flow, &parsed, now, np_game_override)) {
            item.level = WQE_SCHED_LEVEL_HIGHEST;   /* = 0 */
            item.flags |= WQE_SCHED_ITEM_F_FASTLANE;
            item.flags |= WQE_SCHED_ITEM_F_STRICT;
        }
        /* ========================================== */

        int qrc = 0;
        WQE_STATUS qs = WqeSchedEnqueue(g_engine.sched, &item, &qrc);
        if (qs == WQE_OK && qrc == WQE_SCHED_RC_OK) {
            InterlockedIncrement64(&g_engine.st_packets_queued);
            rc = WQE_RESULT_QUEUED;

            WQE_STATS *stats = WqeStatsGlobal();
            if (stats) WqeStatsOnSchedEnqueue(stats, action.sched_level);

            /* Pacing/queue-latency patch — wake the scheduler thread
             * immediately so it does not have to wait the full 1ms
             * sleep before noticing a fresh packet. This shaves the
             * Sleep(1) tail latency off every queued packet. */
            if (g_engine.sched_wakeup_event) {
                SetEvent(g_engine.sched_wakeup_event);
            }

            if (result) {
                result->result = WQE_RESULT_QUEUED;
                result->rule_id = action.rule_id;
                result->delay_ms = action.delay_ms;
                result->line_id = chosen_line;
            }
            goto done;
            /* NOTE: qp ownership transfers to sched_thread_proc which will
             * call wqe_queued_pkt_release() after the deferred send. */
        }
        /* Queue full → free the copy we made and fall through. */
        wqe_queued_pkt_release(qp);
    sched_skip: ;
    }

    /* ═══════════════════════════════════════════════════════
     * 13.5 FLOW CONTROLLER (Smart Duplicate & HitReg Balance)
     *  ═══════════════════════════════════════════════════════ */
    if (flow && has_action) {
        /* matched_rule was looked up by PATCH 17 (adaptive inline) above.
         * If adaptive didn't fire (rule had no rate_limit_bps), look
         * it up here as a fallback. */
        if (!matched_rule) matched_rule = WqeConfigRuleById(action.rule_id);
        if (matched_rule) {
            /* آیا rate limit اجازه ارسال می‌ده؟ */
            if (!wqe_flow_controller_allow_send(flow, matched_rule, now,
                                                 pkt_len)) {
                WQE_STATS *stats = WqeStatsGlobal();
                if (stats) WqeStatsOnDrop(stats, action.rule_id,
                                            (WQE_CLASS)action.cls, pkt_len);
                if (result) result->rule_id = action.rule_id;
                return wqe_mark_drop(result, WQE_DROP_FLOW_RATE_CAP,
                                      action.rule_id,
                                      flow->fc_tx_window_pkts,
                                      matched_rule->tx_rate_cap,
                                      "tx_window=%u >= cap=%u "
                                      "burst_cred=%u loss_streak=%u",
                                      flow->fc_tx_window_pkts,
                                      matched_rule->tx_rate_cap,
                                      flow->fc_burst_credits,
                                      flow->fc_loss_streak);
            }

            /* آیا duplicate مجازه؟ */
            if (action.copies > 1 && !wqe_flow_controller_allow_dup(flow, matched_rule, now)) {
                action.copies = 1;  /* duplicate رو قطع کن */
            }
        }

        /* ★ ACK Balancing: اگه این پکت ACK خالص هست و ACK مجاز نیست، drop کن */
        if (is_outbound && flow && parsed.is_tcp &&
            parsed.view.payload_len == 0 &&
            (parsed.view.tcp_flags & 0x10)) {  /* ACK flag */

            if (!wqe_flow_controller_allow_ack(flow, now)) {
                if (result) result->rule_id = action.rule_id;
                return wqe_mark_drop(result, WQE_DROP_ACK_BALANCE,
                                      action.rule_id,
                                      flow->fc_ack_tx_count,
                                      flow->fc_data_rx_count,
                                      "acks_sent=%u data_recv=%u "
                                      "deficit=%u last_ack_ms=%llu",
                                      flow->fc_ack_tx_count,
                                      flow->fc_data_rx_count,
                                      flow->fc_ack_deficit,
                                      (unsigned long long)flow->fc_last_ack_tx_ms);
            }
        }

        /* به‌روزرسانی شمارنده‌های flow controller */
        wqe_flow_controller_update(flow, is_outbound ? 1 : 0, &parsed, now);
    }

    /* PATCH A already handled drop_during_gaming before the timer wheel.
     * This block intentionally removed. */

    /* Direct send */
    {
        UINT copies = has_action ? action.copies : 1;
        if (copies == 0) copies = 1;

        if (result) {
            result->result = (copies > 1)
                           ? WQE_RESULT_MULTI
                           : ((pkt_len != *len)
                              ? WQE_RESULT_MODIFIED
                              : WQE_RESULT_PASS);
            result->copies = copies;
            result->rule_id = action.rule_id;
            result->class_id = (uint32_t)action.cls;
            result->line_id = chosen_line;
            result->len_out = pkt_len;
            result->modified = (pkt_len != *len);
        }

        *len = pkt_len;

        if (copies > 1) {
            rc = WQE_RESULT_MULTI;
        } else if (pkt_len != *len) {
            rc = WQE_RESULT_MODIFIED;
        } else if (chosen_line != line_id && chosen_line != UINT32_MAX) {
            rc = WQE_RESULT_REDIRECT;
        } else {
            rc = WQE_RESULT_PASS;
        }

        InterlockedIncrement64(&g_engine.st_packets_sent);
    }

done:
    /* PATCH: Free extra_pkt if not transferred. Also free
     * result->extra_pkt if result is going to be DROP (caller never
     * sees extra_pkt on failure). */
    if (extra_pkt) {
        WqeFree(extra_pkt);
        extra_pkt = NULL;
    }
    if (result && result->extra_pkt && rc == WQE_RESULT_DROP) {
        WqeFree(result->extra_pkt);
        result->extra_pkt = NULL;
        result->extra_len = 0;
    }

    /* ─── Stats ─── */
    {
        WQE_TIME_US dt = WqeTimerNowUs() - t0;
        InterlockedIncrement64(&g_engine.pt_count);
        InterlockedExchangeAdd64(&g_engine.pt_total_us, (LONG64)dt);

        LONG64 old_max = InterlockedCompareExchange64(
                            &g_engine.pt_max_us, 0, 0);
        while ((LONG64)dt > old_max) {
            LONG64 prev = InterlockedCompareExchange64(
                            &g_engine.pt_max_us, (LONG64)dt, old_max);
            if (prev == old_max) break;
            old_max = prev;
        }

        if (result) result->process_us = (uint32_t)dt;
    }

    if (result) {
        result->class_id = (uint32_t)cls_result.cls;
        result->rule_id = action.rule_id;
    }

    /* Per-packet callback */
    if (g_engine.packet_fn && result) {
        g_engine.packet_fn(result, &parsed.tuple, g_engine.packet_user);
    }

    return rc;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Public processing API
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_RESULT WqeProcess(uint8_t *pkt, UINT *len,
                        WINDIVERT_ADDRESS *addr,
                        HANDLE wd_handle,
                        BOOL is_outbound,
                        uint32_t line_id,
                        UINT *out_copies,
                        uint32_t *out_line_id,
                        WQE_PROCESS_RESULT *result)
{
    if (out_copies) *out_copies = 1;
    if (out_line_id) *out_line_id = line_id;

    WQE_RESULT rc = WqeCoreProcessInternal(pkt, len, addr, wd_handle,
                                             is_outbound, line_id,
                                             0, result);

    if (rc == WQE_RESULT_MULTI && out_copies && result) {
        *out_copies = result->copies;
    }
    if (out_line_id && result && result->line_id != UINT32_MAX) {
        *out_line_id = result->line_id;
    }

    return rc;
}

WQE_RESULT WqeProcessSimple(uint8_t *pkt, UINT *len,
                              WINDIVERT_ADDRESS *addr,
                              HANDLE wd_handle,
                              BOOL is_outbound)
{
    return WqeCoreProcessInternal(pkt, len, addr, wd_handle,
                                    is_outbound, UINT32_MAX, 0, NULL);
}

WQE_RESULT WqeProcessParsed(uint8_t *pkt, UINT *len,
                              WINDIVERT_ADDRESS *addr,
                              HANDLE wd_handle,
                              BOOL is_outbound,
                              uint32_t line_id,
                              const void *parsed_ctx)
{
    (VOID)parsed_ctx;
    return WqeCoreProcessInternal(pkt, len, addr, wd_handle,
                                    is_outbound, line_id, 0, NULL);
}

WQE_RESULT WqeProcessEx(uint8_t *pkt, UINT *len,
                          WINDIVERT_ADDRESS *addr,
                          HANDLE wd_handle,
                          BOOL is_outbound,
                          uint32_t line_id,
                          uint32_t skip_mask,
                          WQE_PROCESS_RESULT *result)
{
    return WqeCoreProcessInternal(pkt, len, addr, wd_handle,
                                    is_outbound, line_id, skip_mask,
                                    result);
}

uint32_t WqeProcessBatch(uint8_t **pkts, UINT *lens,
                           WINDIVERT_ADDRESS *addrs,
                           uint32_t count, HANDLE wd_handle,
                           BOOL *is_outbound,
                           uint32_t *line_ids,
                           WQE_RESULT *results)
{
    uint32_t processed = 0;
    for (uint32_t i = 0; i < count; i++) {
        results[i] = WqeCoreProcessInternal(pkts[i], &lens[i],
                                              &addrs[i], wd_handle,
                                              is_outbound ? is_outbound[i] : 1,
                                              line_ids ? line_ids[i] : UINT32_MAX,
                                              0, NULL);
        processed++;
    }
    return processed;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — WinDivert integration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeSetWinDivert(HANDLE wd_handle) {
    g_engine.wd_handle = wd_handle;
    return WQE_OK;
}

/* WqeSetSendCallback removed — defined in windivert_qos_engine.c (bridge).
 * Having it in both files caused LNK2005 duplicate symbol error. */

WQE_STATUS WqeSetSendDescCallback(WQE_SEND_DESC_FN fn, void *user) {
    g_engine.send_desc_fn = fn;
    g_engine.send_desc_user = user;
    return WQE_OK;
}

WQE_STATUS WqeSetErrorCallback(WQE_ERROR_FN fn, void *user) {
    g_engine.error_fn = fn;
    g_engine.error_user = user;
    return WQE_OK;
}

WQE_STATUS WqeSetLifecycleCallback(WQE_LIFECYCLE_FN fn, void *user) {
    g_engine.lifecycle_fn = fn;
    g_engine.lifecycle_user = user;
    return WQE_OK;
}

WQE_STATUS WqeSetPacketCallback(WQE_PACKET_FN fn, void *user) {
    g_engine.packet_fn = fn;
    g_engine.packet_user = user;
    return WQE_OK;
}

WQE_STATUS WqeSetWinDivertFilter(const char *filter, int priority) {
    (VOID)priority;
    if (!g_engine.wd_handle || g_engine.wd_handle == INVALID_HANDLE_VALUE) {
        return WQE_ERR_NOT_READY;
    }
    if (g_engine.opts.filter_fn) {
        g_engine.opts.filter_fn(g_engine.wd_handle, filter, priority,
                                  g_engine.opts.filter_user);
    }
    return WQE_OK;
}

uint32_t WqeOnWinDivertRecv(const WINDIVERT_ADDRESS *addr,
                              const uint8_t *pkt, uint32_t len)
{
    (VOID)pkt; (VOID)len;
    if (!addr) return UINT32_MAX;
    /* Extract interface index, look up line */
    uint32_t ifidx = addr->Network.IfIdx;   /* was addr->IfIdx (not a member) */
    WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
    if (!mgr) return UINT32_MAX;

    for (uint32_t i = 0; i < WQE_MAX_LINES; i++) {
        WQE_LINE_STATE *l = WqeLineGet(mgr, i);
        if (l && l->ifindex == ifidx) return l->id;
    }
    return UINT32_MAX;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Config integration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeReloadConfig(const char *path) {
    if (!path) return WQE_ERR_PARAM;

    WQE_STATUS s = WqeConfigReload(path);
    if (s != WQE_OK) {
        engine_log_error(-1, "config reload failed");
        return s;
    }

    /* Reload policy with new config */
    const WQE_CONFIG *cfg = WqeConfigGet();
    WQE_POLICY *pol = WqePolicyGlobal();
    if (pol && cfg) {
        WqePolicyReload(pol, cfg);
    }

    engine_lifecycle(WQE_EV_RELOADED);
    WqeLog(WQE_LOG_INFO, "Config reloaded from %s", path);
    return WQE_OK;
}

WQE_STATUS WqeReloadConfigBuffer(const char *buf, size_t len) {
    if (!buf) return WQE_ERR_PARAM;
    WQE_STATUS s = WqeConfigLoadBuffer(buf, len, "buffer");
    if (s != WQE_OK) return s;

    const WQE_CONFIG *cfg = WqeConfigGet();
    WQE_POLICY *pol = WqePolicyGlobal();
    if (pol && cfg) {
        WqePolicyReload(pol, cfg);
    }
    return WQE_OK;
}

const WQE_CONFIG *WqeGetConfig(VOID) {
    return WqeConfigGet();
}

WQE_STATUS WqeSetConfigField(const char *section, const char *key,
                               const char *value)
{
    if (!section || !key || !value) return WQE_ERR_PARAM;

    if (WqeStrCaseCmp(section, "global") == 0) {
        return WqeConfigSetGlobalField(key, value);
    }
    if (WqeStrCaseCmp(section, "detection") == 0) {
        int v = (int)strtol(value, NULL, 10);
        return WqeConfigSetDetectionFlag(key, v);
    }
    if (WqeStrCaseCmp(section, "aqm") == 0) {
        return WqeConfigSetAqmField(key, value);
    }
    if (WqeStrCaseCmp(section, "sched") == 0) {
        return WqeConfigSetSchedField(key, value);
    }
    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeApplyProfile(const char *profile_name) {
    if (!profile_name) return WQE_ERR_PARAM;
    WQE_PROFILES *pm = WqeProfilesGlobal();
    if (!pm) return WQE_ERR_NOT_READY;
    int rc = WqeProfilesActivate(pm, profile_name,
                                    WQE_TRIGGER_MANUAL, 1);
    return (rc == WQE_PROFILE_RC_OK) ? WQE_OK : WQE_ERR_GENERIC;
}

const char *WqeGetActiveProfile(VOID) {
    WQE_PROFILES *pm = WqeProfilesGlobal();
    return pm ? WqeProfilesActiveName(pm) : "";
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Runtime control
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePause(VOID) {
    InterlockedExchange(&g_engine.paused, 1);
    engine_lifecycle(WQE_EV_PAUSED);
    return WQE_OK;
}

WQE_STATUS WqeResume(VOID) {
    InterlockedExchange(&g_engine.paused, 0);
    engine_lifecycle(WQE_EV_RESUMED);
    return WQE_OK;
}

BOOL WqeIsPaused(VOID) {
    return (BOOL)InterlockedCompareExchange(&g_engine.paused, 0, 0);
}

WQE_STATUS WqeFlush(VOID) {
    if (!g_engine.sched) return WQE_ERR_NOT_READY;
    WqeSchedDrain(g_engine.sched, NULL, NULL);
    return WQE_OK;
}

WQE_STATUS WqeSetDropAll(int enable) {
    InterlockedExchange(&g_engine.drop_all, enable ? 1 : 0);
    return WQE_OK;
}

VOID WqeRequestShutdown(VOID) {
    InterlockedExchange(&g_engine.shutdown_requested, 1);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Threading / scheduler
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCoreTick(WQE_TIME_MS now_ms) {
    WqeFlowExpire(now_ms);
    WqeLineTickAll(now_ms);
    WqeCfTick(now_ms);

    WQE_STATS *stats = WqeStatsGlobal();
    if (stats) WqeStatsTick(stats, now_ms);

    WqeProfilesTickAll(now_ms);

    engine_update_rates(now_ms);

    if (g_engine.sched) {
        WqeSchedTick(g_engine.sched, now_ms);
    }
}

uint32_t WqeCoreDrain(uint32_t max) {
    if (!g_engine.sched) return 0;
    if (max == 0) max = 64;

    WQE_SCHED_ITEM items[256];
    if (max > 256) max = 256;

    WQE_TIME_MS now = wqe_now_ms();
    uint32_t n = WqeSchedDequeueBatch(g_engine.sched, items, max, now);

    for (uint32_t i = 0; i < n; i++) {
        WQE_SCHED_ITEM *item = &items[i];
        struct WQE_QUEUED_PKT *qp =
            (struct WQE_QUEUED_PKT *)item->opaque;

        if (qp && qp->pkt && qp->len > 0 && g_engine.send_desc_fn) {
            WQE_SEND_DESC desc;
            memset(&desc, 0, sizeof(desc));
            desc.pkt = qp->pkt;
            desc.len = qp->len;
            desc.addr = &qp->addr;
            desc.line_id = item->line_id;
            desc.copies = 1;
            desc.delay_ms = 0;
            desc.deadline_ms = item->deadline_ms;
            g_engine.send_desc_fn(&desc, g_engine.send_desc_user);
        }

        WqeSchedPostSend(g_engine.sched, item, now);
        InterlockedIncrement64(&g_engine.st_packets_sent);
        if (qp) wqe_queued_pkt_release(qp);
    }
    return n;
}

WQE_STATUS WqeStartSchedulerThread(VOID) {
    if (InterlockedCompareExchange(&g_engine.sched_thread_running, 0, 0)) {
        return WQE_OK;
    }
    g_engine.sched_thread = CreateThread(NULL, 0, sched_thread_proc,
                                           NULL, 0, NULL);
    if (!g_engine.sched_thread) return WQE_ERR_GENERIC;
    InterlockedExchange(&g_engine.sched_thread_running, 1);
    return WQE_OK;
}

WQE_STATUS WqeStopSchedulerThread(VOID) {
    if (!InterlockedCompareExchange(&g_engine.sched_thread_running, 0, 0)) {
        return WQE_OK;
    }
    InterlockedExchange(&g_engine.shutdown_requested, 1);
    if (g_engine.sched_thread) {
        WaitForSingleObject(g_engine.sched_thread, 3000);
        CloseHandle(g_engine.sched_thread);
        g_engine.sched_thread = NULL;
    }
    return WQE_OK;
}

WQE_STATUS WqeStartTickThread(VOID) {
    if (InterlockedCompareExchange(&g_engine.tick_thread_running, 0, 0)) {
        return WQE_OK;
    }
    g_engine.tick_thread = CreateThread(NULL, 0, tick_thread_proc,
                                          NULL, 0, NULL);
    if (!g_engine.tick_thread) return WQE_ERR_GENERIC;
    InterlockedExchange(&g_engine.tick_thread_running, 1);
    return WQE_OK;
}

WQE_STATUS WqeStopTickThread(VOID) {
    if (!InterlockedCompareExchange(&g_engine.tick_thread_running, 0, 0)) {
        return WQE_OK;
    }
    InterlockedExchange(&g_engine.shutdown_requested, 1);
    if (g_engine.tick_thread) {
        WaitForSingleObject(g_engine.tick_thread, 3000);
        CloseHandle(g_engine.tick_thread);
        g_engine.tick_thread = NULL;
    }
    return WQE_OK;
}

BOOL WqeIsSchedulerRunning(VOID) {
    return (BOOL)InterlockedCompareExchange(&g_engine.sched_thread_running,
                                              0, 0);
}

BOOL WqeIsTickRunning(VOID) {
    return (BOOL)InterlockedCompareExchange(&g_engine.tick_thread_running,
                                              0, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Main loop
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeRunOnce(WQE_TIME_MS now_ms) {
    if (!InterlockedCompareExchange(&g_engine.running, 0, 0)) return -1;
    if (InterlockedCompareExchange(&g_engine.shutdown_requested, 0, 0)) {
        return -1;
    }

    int work = 0;

    /* Drain scheduler */
    if (g_engine.sched) {
        uint32_t n = WqeCoreDrain(64);
        if (n > 0) work = 1;
    }

    /* Tick (only if not managed by dedicated thread) */
    if (!InterlockedCompareExchange(&g_engine.tick_thread_running, 0, 0)) {
        WqeCoreTick(now_ms);
        work = 1;
    }

    if (!work) Sleep(1);
    return work;
}

WQE_STATUS WqeRunMainLoop(VOID) {
    if (!InterlockedCompareExchange(&g_engine.running, 0, 0)) {
        return WQE_ERR_NOT_READY;
    }

    WqeLog(WQE_LOG_INFO, "Entering main loop");

    while (!InterlockedCompareExchange(&g_engine.shutdown_requested,
                                         0, 0)) {
        WQE_TIME_MS now = wqe_now_ms();   /* was Wqe_TIME_MS (typo) */
        WqeRunOnce(now);
    }

    WqeLog(WQE_LOG_INFO, "Main loop exited");
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeGetCoreStats(WQE_CORE_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->start_ms = g_engine.start_ms;
    out->uptime_ms = wqe_now_ms() - g_engine.start_ms;

    out->packets_in = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_in);
    out->packets_parsed = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_parsed);
    out->packets_classified = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_classified);
    out->packets_matched = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_matched);
    out->packets_modified = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_modified);
    out->packets_dropped = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_dropped);
    out->packets_queued = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_queued);
    out->packets_sent = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_sent);
    out->packets_redirected = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_packets_redirected);
    out->bytes_in = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_bytes_in);
    out->bytes_out = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_bytes_out);

    out->pps_instant = g_engine.pps_instant;
    out->bps_instant = g_engine.bps_instant;

    /* Process time stats */
    LONG64 pt_count = InterlockedCompareExchange64(&g_engine.pt_count,
                                                     0, 0);
    LONG64 pt_total = InterlockedCompareExchange64(&g_engine.pt_total_us,
                                                     0, 0);
    LONG64 pt_max = InterlockedCompareExchange64(&g_engine.pt_max_us,
                                                   0, 0);

    out->avg_process_us = pt_count ? (uint32_t)(pt_total / pt_count) : 0;
    out->max_process_us = (uint32_t)pt_max;
    out->p50_process_us = out->avg_process_us;
    out->p95_process_us = out->max_process_us;

    /* Subsystems */
    {
        WQE_FLOW_STATS fs;
        WqeFlowGetStats(&fs);
        out->flows_active = fs.active;
    }

    WQE_POLICY *pol = WqePolicyGlobal();
    out->rules_active = pol ? WqePolicyRuleCount(pol) : 0;

    WQE_PROFILES *pm = WqeProfilesGlobal();
    out->profiles_loaded = pm ? WqeProfilesCount(pm) : 0;

    out->lines_active = WqeLineRegistryCount();

    /* Threads */
    out->scheduler_thread_running = WqeIsSchedulerRunning();
    out->tick_thread_running = WqeIsTickRunning();
    out->control_pipe_running = 1;   /* if control init'd */

    /* Errors */
    out->parse_errors = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_parse_errors);
    out->send_errors = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_send_errors);
    out->internal_errors = (uint64_t)WQE_ATOMIC_GET64(&g_engine.st_internal_errors);

    out->paused = (uint32_t)InterlockedCompareExchange(&g_engine.paused, 0, 0);
    out->drop_all = (uint32_t)InterlockedCompareExchange(&g_engine.drop_all, 0, 0);
}

VOID WqeResetCoreStats(VOID) {
    WQE_ATOMIC_SET64(&g_engine.st_packets_in, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_parsed, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_classified, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_matched, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_modified, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_dropped, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_queued, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_sent, 0);
    WQE_ATOMIC_SET64(&g_engine.st_packets_redirected, 0);
    WQE_ATOMIC_SET64(&g_engine.st_bytes_in, 0);
    WQE_ATOMIC_SET64(&g_engine.st_bytes_out, 0);
    WQE_ATOMIC_SET64(&g_engine.st_parse_errors, 0);
    WQE_ATOMIC_SET64(&g_engine.st_send_errors, 0);
    WQE_ATOMIC_SET64(&g_engine.st_internal_errors, 0);
    WQE_ATOMIC_SET64(&g_engine.pt_count, 0);
    WQE_ATOMIC_SET64(&g_engine.pt_total_us, 0);
    WQE_ATOMIC_SET64(&g_engine.pt_max_us, 0);
}

/* WqeGetStats removed — defined in windivert_qos_engine.c (bridge).
 * Having it in both files caused LNK2005 duplicate symbol error. */

uint32_t WqeGetRuleStatsEx(struct WQE_STATS_RULE_S *out, uint32_t max) {
    WQE_STATS *st = WqeStatsGlobal();
    return st ? WqeStatsGetRules(st, out, max) : 0;
}

uint32_t WqeGetRuleStats(struct WQE_STATS_RULE_S *out, uint32_t max) {
    if (!out || max == 0) return 0;
    WQE_STATS_RULE rules[64];
    uint32_t n = WqeGetRuleStatsEx(rules, max < 64 ? max : 64);
    for (uint32_t i = 0; i < n; i++) {
        out[i].rule_id = rules[i].rule_id;     /* was .id — no such field */
        WqeStrCopy(out[i].name, sizeof(out[i].name), rules[i].name);
        out[i].matched = rules[i].matched;
        out[i].dropped = rules[i].dropped;
        out[i].duplicated = rules[i].duplicated;
        out[i].queued = rules[i].queued;
    }
    return n;
}

VOID WqeDumpStats(WQE_LOG_LEVEL level) {
    WQE_CORE_STATS s;
    WqeGetCoreStats(&s);

    WqeLog(level, "══════ WQE Core Stats ══════");
    WqeLog(level, "  uptime=%llu s", (unsigned long long)(s.uptime_ms / 1000));
    WqeLog(level, "  packets: in=%llu parsed=%llu classified=%llu "
            "matched=%llu",
            (unsigned long long)s.packets_in,
            (unsigned long long)s.packets_parsed,
            (unsigned long long)s.packets_classified,
            (unsigned long long)s.packets_matched);
    WqeLog(level, "           dropped=%llu queued=%llu sent=%llu "
            "modified=%llu",
            (unsigned long long)s.packets_dropped,
            (unsigned long long)s.packets_queued,
            (unsigned long long)s.packets_sent,
            (unsigned long long)s.packets_modified);
    WqeLog(level, "  bytes: in=%llu out=%llu",
            (unsigned long long)s.bytes_in,
            (unsigned long long)s.bytes_out);
    WqeLog(level, "  pps=%u bps=%u",
            s.pps_instant, s.bps_instant);
    WqeLog(level, "  process time: avg=%uus max=%uus",
            s.avg_process_us, s.max_process_us);
    WqeLog(level, "  flows_active=%u rules=%u profiles=%u",
            s.flows_active, s.rules_active, s.profiles_loaded);

    /* ─── Drop by reason ─── */
    WqeLog(level, "  ── drop by reason ──");
    {
        WQE_TIME_MS now = wqe_now_ms();
        int any = 0;
        for (int r = 1; r < WQE_DROP_MAX; r++) {
            LONG64 n = InterlockedCompareExchange64(
                           &g_engine.st_dropped_by_reason[r], 0, 0);
            if (n == 0) continue;
            any = 1;
            LONG64 last = InterlockedCompareExchange64(
                           &g_engine.st_last_drop_ms[r], 0, 0);
            WqeLog(level, "    %-20s : %10llu  (last %llums ago)",
                    wqe_drop_reason_name((WQE_DROP_REASON)r),
                    (unsigned long long)n,
                    last ? (unsigned long long)(now - last) : 0);
        }
        if (!any) WqeLog(level, "    (no drops recorded)");
    }

    WQE_STATS *st = WqeStatsGlobal();
    if (st) WqeStatsDump(st, level);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Subsystem toggles
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeEnabledSubsystems(VOID) {
    return g_engine.subsystems_active;
}

WQE_STATUS WqeSetSubsystemEnabled(uint32_t subsystem, int enable) {
    if (enable) {
        g_engine.subsystems_active |= subsystem;
    } else {
        g_engine.subsystems_active &= ~subsystem;
    }
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Version / capabilities
 * ═══════════════════════════════════════════════════════════════════════ */

const char *WqeVersionString(VOID) {
    return WQE_VERSION_STRING;
}

uint32_t WqeVersionNumber(VOID) {
    return WQE_VERSION_NUMBER;
}

uint32_t WqeAbiToken(VOID) {
    return WQE_ABI_TOKEN;
}

const char *WqeBuildDate(VOID) {
    return __DATE__;
}

const char *WqeBuildTime(VOID) {
    return __TIME__;
}

uint32_t WqeCapabilities(VOID) {
    uint32_t caps = 0;
    caps |= WQE_CAP_DPI | WQE_CAP_FEATURES | WQE_CAP_PERIODICITY;
    caps |= WQE_CAP_CLASSIFY | WQE_CAP_CROSSFLOW;
    caps |= WQE_CAP_AQM | WQE_CAP_CAKE | WQE_CAP_FQ_CODEL;
    caps |= WQE_CAP_SCHED | WQE_CAP_SHAPER | WQE_CAP_PACING;
    caps |= WQE_CAP_MULTILINE | WQE_CAP_POLICY | WQE_CAP_STEALTH;
    caps |= WQE_CAP_ADAPT | WQE_CAP_STATS | WQE_CAP_PROFILES;
    caps |= WQE_CAP_CONTROL_PIPE;
    return caps;
}

int WqeHasCapability(uint32_t cap) {
    return (WqeCapabilities() & cap) ? 1 : 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Self-test / diagnostics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct SELFTEST_ITEM_S {
    const char *name;
    int (*fn)(void);
} SELFTEST_ITEM;

static int st_util(void) {
    /* Test util: random، hash، timer */
    uint32_t r1 = WqeRandNext();
    uint32_t r2 = WqeRandNext();
    if (r1 == r2) return 0;

    char buf[] = "test";
    uint32_t h1 = WqeHashFnv1a32(buf, 4, 0);
    if (h1 == 0) return 0;

    return 1;
}

static int st_config(void) {
    const WQE_CONFIG *c = WqeConfigGet();
    return c != NULL;
}

static int st_flow(void) {
    WQE_TUPLE t;
    memset(&t, 0, sizeof(t));
    t.src_ip = 0x01020304;
    t.dst_ip = 0x05060708;
    t.src_port = 1234;
    t.dst_port = 5678;
    t.proto = 6;
    WQE_FLOW *f = WqeFlowGet(&t, 1);
    return f != NULL;
}

static int st_hash(void) {
    uint32_t h = WqeHashTuple5(1, 2, 3, 4, 5);
    return h != 0;
}

static int st_json(void) {
    /* JSON test is control-plane only */
    return 1;
}

static const SELFTEST_ITEM g_selftests[] = {
    { "util",      st_util },
    { "config",    st_config },
    { "flow",      st_flow },
    { "hash",      st_hash },
    { "json",      st_json },
    { NULL, NULL }
};

WQE_STATUS WqeSelfTest(int level, WQE_SELFTEST_RESULT *out) {
    if (!out) return WQE_ERR_PARAM;
    memset(out, 0, sizeof(*out));

    WQE_TIME_US t0 = WqeTimerNowUs();

    for (uint32_t i = 0; g_selftests[i].name; i++) {
        (VOID)level;
        out->tests_run++;
        int r = g_selftests[i].fn();
        if (r) {
            out->tests_passed++;
        } else {
            out->tests_failed++;
            if (out->failure_count < 16) {
                _snprintf_s(out->failures[out->failure_count],
                             160, _TRUNCATE,
                             "test '%s' failed", g_selftests[i].name);
                out->failure_count++;
            }
        }
    }

    out->total_time_us = (uint32_t)(WqeTimerNowUs() - t0);
    return (out->tests_failed > 0) ? WQE_ERR_GENERIC : WQE_OK;
}

VOID WqeSelfTestPrint(const WQE_SELFTEST_RESULT *r) {
    if (!r) return;
    WqeLog(WQE_LOG_INFO, "Self-test: %u run, %u passed, %u failed in %u us",
            r->tests_run, r->tests_passed, r->tests_failed,
            r->total_time_us);
    for (uint32_t i = 0; i < r->failure_count; i++) {
        WqeLog(WQE_LOG_INFO, "  FAIL: %s", r->failures[i]);
    }
}

WQE_STATUS WqeHealthReport(char *buf, uint32_t buf_sz) {
    if (!buf) return WQE_ERR_PARAM;

    WQE_CORE_STATS s;
    WqeGetCoreStats(&s);

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{"
        "\"version\":\"%s\","
        "\"uptime_ms\":%llu,"
        "\"running\":%d,"
        "\"paused\":%d,"
        "\"packets_in\":%llu,"
        "\"packets_dropped\":%llu,"
        "\"packets_queued\":%llu,"
        "\"pps\":%u,\"bps\":%u,"
        "\"flows_active\":%u,"
        "\"rules_active\":%u,"
        "\"scheduler_thread\":%d,"
        "\"tick_thread\":%d"
        "}",
        WQE_VERSION_STRING,
        (unsigned long long)s.uptime_ms,
        WqeCoreIsRunning(),
        WqeIsPaused(),
        (unsigned long long)s.packets_in,
        (unsigned long long)s.packets_dropped,
        (unsigned long long)s.packets_queued,
        s.pps_instant, s.bps_instant,
        s.flows_active, s.rules_active,
        s.scheduler_thread_running,
        s.tick_thread_running);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

VOID WqeDumpEngine(WQE_LOG_LEVEL level) {
    WqeLog(level, "═══════════ WQE ENGINE DUMP ═══════════");
    WqeLog(level, "  version: %s (ABI 0x%X)",
            WQE_VERSION_STRING, WQE_ABI_TOKEN);
    WqeLog(level, "  running: %d  paused: %d  drop_all: %d",
            WqeCoreIsRunning(), WqeIsPaused(),
            InterlockedCompareExchange(&g_engine.drop_all, 0, 0));
    WqeLog(level, "  subsystems_active: 0x%X",
            g_engine.subsystems_active);

    WqeDumpStats(level);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Legacy compat
 *
 *  WqeInit / WqeShutdown / WqeGetStats / WqeSetSendCallback were REMOVED
 *  from this file because they are also defined in windivert_qos_engine.c
 *  (the bridge layer), which caused LNK2005 duplicate symbol errors.
 *  The bridge versions in windivert_qos_engine.c are the canonical ones;
 *  they call WqeCoreInit / WqeCoreShutdown internally.
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_NO_LEGACY_API
WQE_RESULT WqeProcessCompat(uint8_t *pkt, UINT len,
                              WINDIVERT_ADDRESS *addr,
                              HANDLE wd_handle,
                              BOOL is_outbound,
                              UINT *out_copies)
{
    UINT my_len = len;
    UINT copies = 1;
    uint32_t line = UINT32_MAX;
    WQE_RESULT rc = WqeProcess(pkt, &my_len, addr, wd_handle,
                                 is_outbound, line, &copies, &line, NULL);
    if (out_copies) *out_copies = copies;
    return rc;
}
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Observable handles
 * ═══════════════════════════════════════════════════════════════════════ */

struct WQE_STATS_S *WqeGetStatsEngine(VOID) {
    return WqeStatsGlobal();
}

struct WQE_POLICY_S *WqeGetPolicyEngine(VOID) {
    return WqePolicyGlobal();
}

struct WQE_CLS_STATE_S *WqeGetGlobalClassifierState(VOID) {
    return NULL;   /* Classification is per-flow */
}

void *WqeGetFlowManager(VOID) {
    return NULL;   /* Flow manager is global (not exposed) */
}

struct WQE_LINE_MGR_S *WqeGetLineManager(VOID) {
    return WqeLineMgrGlobal();
}