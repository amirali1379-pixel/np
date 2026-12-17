/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_flow.h
 *
 *  QoS Engine — Flow tracking.
 *
 *  این فایل مسئول:
 *      1. نگهداری جدول flow با کلید 5-tuple (bidirectional)
 *      2. TCP state machine (RFC 793)
 *      3. شمارنده‌های per-flow (packets, bytes, retrans, ooo)
 *      4. RTT estimation (Karn's algorithm)
 *      5. Rate estimation (pps / bps با sliding window)
 *      6. Feature state pointers (owned by wqe_features.c)
 *      7. Periodicity state pointers (owned by wqe_periodicity.c)
 *      8. Aging / expiry (LRU + idle timeout per protocol)
 *      9. Snapshot API برای observability
 *     10. Reverse-direction lookup (server responses)
 *
 *  Flow table:
 *      - Fixed size (WQE_MAX_FLOWS = 32768)
 *      - Open addressing با 8-probe linear
 *      - Read-mostly: SRW lock برای خواندن، exclusive lock برای create/expire
 *      - LRU eviction وقتی پر شد
 *
 *  Thread safety:
 *      - WqeFlowGet با create=0 فقط SRW shared می‌گیرد
 *      - WqeFlowGet با create=1 ممکن است exclusive lock بگیرد
 *      - شمارنده‌های per-flow atomic (Interlocked)
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_FLOW_H
#define WQE_FLOW_H

#include "wqe_types.h"
#include "wqe_parser.h"
#include "wqe_dpi.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Flow constants
 * ═══════════════════════════════════════════════════════════════════════ */

#define WQE_FLOW_MAGIC           0x5745464C  /* "WEFL" */
#define WQE_FLOW_HASH_SEED       0x9E3779B1u
#define WQE_FLOW_PROBE_COUNT     WQE_FLOW_HASH_PROBES

/* Per-protocol idle timeouts (ms) */
#define WQE_FLOW_IDLE_TCP_EST    300000   /* 5 min established */
#define WQE_FLOW_IDLE_TCP_SYN    30000    /* 30 s half-open */
#define WQE_FLOW_IDLE_TCP_FIN    15000    /* 15 s after FIN */
#define WQE_FLOW_IDLE_TCP_TIME_W 60000    /* 60 s TIME_WAIT */
#define WQE_FLOW_IDLE_UDP        60000    /* 1 min */
#define WQE_FLOW_IDLE_ICMP       10000
#define WQE_FLOW_IDLE_OTHER      30000

/* Counters per second (rate window) */
#define WQE_FLOW_RATE_WINDOW_MS  1000

/* RTT smoothing (RFC 6298) */
#define WQE_RTT_ALPHA            0.125
#define WQE_RTT_BETA             0.25
#define WQE_RTT_MIN_MS           1
#define WQE_RTT_MAX_MS           10000

/* Flow flags */
#define WQE_FLOW_F_ESTABLISHED   (1u << 0)
#define WQE_FLOW_F_HAS_SNI       (1u << 1)
#define WQE_FLOW_F_HAS_JA3       (1u << 2)
#define WQE_FLOW_F_CLASSIFIED    (1u << 3)
#define WQE_FLOW_F_LOCKED_LINE   (1u << 4)
#define WQE_FLOW_F_REORDERED     (1u << 5)
#define WQE_FLOW_F_MARKED        (1u << 6)
#define WQE_FLOW_F_SLOWSTART     (1u << 7)
#define WQE_FLOW_F_CONGESTED     (1u << 8)
#define WQE_FLOW_F_LOSSY         (1u << 9)
#define WQE_FLOW_F_VIP           (1u << 10)  /* game-critical */
#define WQE_FLOW_F_STALE         (1u << 11)  /* awaiting expiry */
#define WQE_FLOW_F_EXPIRED       (1u << 12)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — WQE_FLOW structure
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Layout is cache-line aligned. Hot fields first (updated every packet),
 * cold fields after (updated rarely).
 *
 * Approx 384 bytes total. 32768 flows × 384 = 12 MB. Acceptable.
 */

struct WQE_FLOW_S {
    /* ─── Hot path (read/written per-packet) ─── */
    WQE_TUPLE        tuple;
    uint32_t         hash;              /* pre-computed */
    uint32_t         magic;             /* WQE_FLOW_MAGIC sanity */
    WQE_TIME_MS      last_seen_ms;
    WQE_TIME_MS      last_tx_ms;
    WQE_TIME_MS      first_seen_ms;

    /* ─── Counters (atomic) ─── */
    volatile LONG64  pkt_in;
    volatile LONG64  pkt_out;
    volatile LONG64  bytes_in;
    volatile LONG64  bytes_out;
    volatile LONG64  dup_sent;
    volatile LONG64  drops;
    volatile LONG64  fec_counter;

    /* ─── Flags / state ─── */
    uint32_t         flags;             /* WQE_FLOW_F_* */
    uint8_t          tcp_state;         /* WQE_TCP_STATE */
    uint8_t          direction_forward; /* 1 = src→dst is forward */
    uint8_t          proto;
    uint8_t          _pad0;

    /* ─── Class / rule ─── */
    uint8_t          cls;               /* WQE_CLASS */
    uint8_t          _pad1[3];
    uint16_t         cls_confidence_permille;
    uint16_t         _pad2;
    uint32_t         matched_rule_id;

    /* ─── TCP state ─── */
    uint32_t         seq_last_in;
    uint32_t         seq_last_out;
    uint32_t         ack_last_in;
    uint32_t         ack_last_out;
        uint32_t         prev_payload_in;
    uint32_t         prev_payload_out;
    uint16_t         win_last_in;
    uint16_t         win_last_out;
    uint16_t         win_max_in;

    /* ─── RTT / jitter (RFC 6298) ─── */
    uint32_t         rtt_ms;            /* smoothed */
    uint32_t         rtt_var_ms;        /* smoothed mean deviation */
    uint32_t         rtt_min_ms;
    uint32_t         rtt_max_ms;
    uint32_t         rtt_last_sample_ms;
    uint32_t         ts_echo_pending;   /* TS echo we sent */
    uint8_t          rtt_initialized;

    /* ─── Loss / reorder ─── */
    uint32_t         retrans_count;
    uint32_t         ooo_count;
    uint32_t         seq_gap_count;
    uint32_t         loss_events;

    /* ─── Rate estimation (1 s window) ─── */
    uint32_t         pps_in;
    uint32_t         pps_out;
    uint32_t         bps_in;
    uint32_t         bps_out;
    uint32_t         pps_in_prev;
    uint32_t         pps_out_prev;
    uint32_t         bps_in_prev;
    uint32_t         bps_out_prev;
    WQE_TIME_MS      rate_window_start_ms;
    uint32_t         pkt_count_window_in;
    uint32_t         pkt_count_window_out;
    uint64_t         byte_count_window_in;
    uint64_t         byte_count_window_out;

    /* ─── Peak tracking (for burst detection) ─── */
    uint32_t         pps_peak;
    uint32_t         bps_peak;

    /* ─── Scheduling state ─── */
    uint32_t         sched_level;
    uint32_t         sched_weight;
    uint32_t         aqm_flow_id;       /* assigned FQ slot */
    uint32_t         line_assigned;     /* line id */
    WQE_TIME_MS      line_locked_until_ms;
    uint32_t         line_affinity;     /* sticky line */

    /* ─── Pacing state ─── */
    WQE_TIME_MS      pacing_last_tx_ms;
    uint32_t         pacing_deficit;

    /* ─── Stealth state ─── */
    uint32_t         reorder_pending_count;
    WQE_TIME_MS      reorder_ramp_start_ms;
    uint32_t         corrupt_count;
    uint32_t         frag_count;

    /* ─── FEC / duplicate ─── */
    uint32_t         fec_n;

    /* ═════════════════════════════════════════════════════════════════
     *  SECTION: Flow Controller (Smart Duplicate & HitReg Balance)
     *
     *  این بخش جلوی flood رو می‌گیره، hitreg رو بهتر می‌کنه،
     *  و ACK rate رو با دیتای دریافتی balance می‌کنه.
     *  بدون نیاز به ماژول‌های حذف‌شده کار می‌کنه.
     * ═════════════════════════════════════════════════════════════════ */
    uint32_t         fc_tx_window_pkts;     /* پکت‌های ارسالی در ۱ ثانیه اخیر */
    uint32_t         fc_rx_window_pkts;     /* پکت‌های دریافتی در ۱ ثانیه اخیر */
    WQE_TIME_MS      fc_window_start_ms;     /* شروع پنجره فعلی */
    uint32_t         fc_loss_streak;         /* چند پکت متوالی drop شده */
    WQE_TIME_MS      fc_last_dup_ms;         /* آخرین زمان duplicate مجاز */
    uint8_t          fc_dup_enabled;         /* آیا duplicate فعال است؟ (0/1) */
    uint8_t          fc_throttle;            /* آیا rate limit فعال است؟ (0/1) */
    uint16_t         fc_tx_rate_cap;         /* حداکثر pps مجاز (0 = نامحدود) */

    /* ★ ACK Balancing (HitReg Fix) */
    uint32_t         fc_ack_tx_count;        /* تعداد ACK ارسالی در پنجره */
    uint32_t         fc_data_rx_count;       /* تعداد پکت‌های دیتای دریافتی */
    WQE_TIME_MS      fc_last_ack_tx_ms;      /* زمان آخرین ACK ارسالی */
    uint32_t         fc_ack_deficit;          /* بدهکار ACK (اگه data > ack) */

    /* ★ Burst-Aware Rate Limit */
    uint32_t         fc_burst_credits;       /* اعتبار burst (تو هر ثانیه پر می‌شه) */
    uint32_t         fc_burst_max;            /* حداکثر اعتبار (cap × 2) */
    WQE_TIME_MS      fc_burst_last_fill_ms;   /* آخرین زمان شارژ اعتبار */

    /* PATCH 13 — byte-based rate limiting.
     * Previously rate_limit_bps was parsed from INI but never enforced
     * (the shaper module was deleted from the project). We now track
     * cumulative bytes per second in the flow itself so the Flow
     * Controller can drop packets when rate_limit_bps is exceeded.
     * This gives us per-rule hard bandwidth caps without needing the
     * removed shaper module. */
    uint64_t         fc_tx_window_bytes;      /* bytes sent in current 1s window */
    uint64_t         fc_tx_bytes_cap;          /* cap (0 = unlimited) */
    WQE_TIME_MS      fc_bytes_window_start_ms; /* window start */

    /* PATCH 15+16 — CIR/PIR token-bucket state.
     * The deleted shaper module was supposed to honor cir_kbps/pir_kbps.
     * We now keep a per-flow token bucket here and let WqeSchedEnqueue
     * check it. Tokens refill at CIR bytes/sec, capped at CBS bytes.
     * PIR governs the absolute ceiling (yellow zone). Items above PIR
     * are dropped (red), items above CIR but below PIR are marked
     * yellow (we currently just pass them through with ECN). */
    int64_t          tb_tokens;                /* current tokens (bytes) */
    int64_t          tb_tokens_yellow;         /* yellow-zone tokens */
    WQE_TIME_MS      tb_last_refill_ms;        /* last refill timestamp */
    uint32_t         tb_cir_bps;               /* CIR bytes/sec (cached) */
    uint32_t         tb_pir_bps;               /* PIR bytes/sec (cached) */
    uint32_t         tb_cbs_bytes;              /* committed burst size */
    uint32_t         tb_pbs_bytes;              /* peak burst size */
    uint8_t          tb_tcm_mode;              /* 0=off 1=srtcm 2=trtcm */
    uint8_t          _pad_tb[7];

    /* ─── DPI cache ─── */
    WQE_DPI_RESULT  *dpi;               /* heap; NULL if none */

    /* ─── Feature extraction state (owned by wqe_features.c) ─── */
    void            *feat_state;

    /* ─── Periodicity state (owned by wqe_periodicity.c) ─── */
    void            *period_state;

    /* ─── Classifier state (owned by wqe_classify.c) ─── */
    void            *cls_state;

    /* ─── Per-flow feature vector snapshot (last computed) ─── */
    /* Only filled if WQE_STATS_CFG::per_flow_stats == 1 */
    void            *feat_vec_snapshot;
};

WQE_STATIC_ASSERT(sizeof(WQE_TUPLE) == 16, "WQE_TUPLE must be 16 bytes");

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Flow stats
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_FLOW_STATS_S {
    uint32_t  capacity;             /* WQE_MAX_FLOWS */
    uint32_t  active;
    uint32_t  active_peak;
    uint32_t  created_total;
    uint32_t  expired_total;
    uint32_t  evicted_total;        /* LRU eviction */
    uint32_t  hash_collisions;
    uint32_t  probe_failures;       /* couldn't find free slot */
    uint32_t  tcp_flows;
    uint32_t  udp_flows;
    uint32_t  other_flows;
    uint64_t  total_packets;
    uint64_t  total_bytes;
} WQE_FLOW_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Flow iteration / snapshot
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Snapshot for observability. Contains a shallow copy of flow fields
 * (pointers to heap objects set to NULL). Safe to read after unlock.
 */
typedef struct WQE_FLOW_SNAPSHOT_S {
    WQE_TUPLE     tuple;
    uint32_t      hash;
    uint32_t      flags;
    uint8_t       proto;
    uint8_t       tcp_state;
    uint8_t       cls;
    uint8_t       _pad;
    uint32_t      matched_rule_id;
    uint16_t      cls_confidence_permille;
    uint16_t      _pad2;
    uint64_t      pkt_in;
    uint64_t      pkt_out;
    uint64_t      bytes_in;
    uint64_t      bytes_out;
    uint32_t      pps_in;
    uint32_t      pps_out;
    uint32_t      bps_in;
    uint32_t      bps_out;
    uint32_t      rtt_ms;
    uint32_t      rtt_var_ms;
    uint32_t      retrans_count;
    uint32_t      ooo_count;
    uint32_t      line_assigned;
    WQE_TIME_MS   first_seen_ms;
    WQE_TIME_MS   last_seen_ms;
    WQE_TIME_MS   age_ms;
    char          sni[WQE_MAX_SNI_LEN];
} WQE_FLOW_SNAPSHOT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Initialize flow table. Must be called before any other flow function.
 *   capacity : number of slots (must be power of 2, or will be rounded up)
 *              Pass 0 to use WQE_MAX_FLOWS default.
 */
WQE_STATUS  WqeFlowInit(uint32_t capacity);
VOID        WqeFlowShutdown(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lookup / create
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Look up a flow by 5-tuple.
 *
 *   create = 0 : return existing or NULL (read-only fast path)
 *   create = 1 : create if missing (may take exclusive lock)
 *
 * Returned pointer is stable until flow is expired. Caller must NOT
 * hold the pointer across WqeFlowExpire() or WqeFlowShutdown().
 *
 * Reverse direction: if only the reverse tuple matches, the flow is
 * returned with direction_forward = 0. This lets callers see both
 * directions as one flow.
 */
WQE_FLOW   *WqeFlowGet(const WQE_TUPLE *tuple, int create);

/*
 * Look up by pre-computed hash + tuple. Slightly faster when hash is
 * already known.
 */
WQE_FLOW   *WqeFlowGetByHash(uint32_t hash, const WQE_TUPLE *tuple,
                              int create);

/*
 * Release a flow reference. Currently a no-op (flows are table-owned),
 * but provided for symmetry / future ref-counting.
 */
VOID        WqeFlowRelease(WQE_FLOW *f);

/*
 * Check if two tuples belong to the same flow (either direction).
 */
int         WqeFlowSameFlow(const WQE_TUPLE *a, const WQE_TUPLE *b);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Per-packet update
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Update a flow's state after observing a packet.
 *
 *   f           : flow to update (must be valid)
 *   p           : parsed packet view
 *   pkt_len     : wire length in bytes
 *   is_outbound : 1 if leaving the host, 0 if inbound
 *   now_ms      : current timestamp (caller-supplied for consistency)
 *
 * Side effects:
 *   - increments pkt_in/pkt_out, bytes_in/bytes_out
 *   - updates last_seen_ms
 *   - advances TCP state machine if applicable
 *   - updates RTT sample if TS echo present
 *   - updates rate windows (1 Hz)
 *   - detects retransmissions / OOO
 *   - sets WQE_FLOW_F_* flags as appropriate
 */
VOID        WqeFlowUpdate(WQE_FLOW *f, const WQE_PARSED *p,
                           uint32_t pkt_len, int is_outbound,
                           WQE_TIME_MS now_ms);

/*
 * Update only rate window counters (fast path).
 */
VOID        WqeFlowUpdateRate(WQE_FLOW *f, uint32_t pkt_len,
                               int is_outbound, WQE_TIME_MS now_ms);

/*
 * Record RTT sample for a flow (used by TCP TS echo or SYN-ACK).
 */
VOID        WqeFlowRecordRtt(WQE_FLOW *f, uint32_t rtt_ms);

/*
 * Mark a flow as class / attach matched rule.
 */
VOID        WqeFlowSetClass(WQE_FLOW *f, WQE_CLASS cls,
                             uint16_t confidence_permille);
VOID        WqeFlowSetRule(WQE_FLOW *f, uint32_t rule_id);

/*
 * Mark line assignment (multi-WAN).
 */
VOID        WqeFlowSetLine(WQE_FLOW *f, uint32_t line_id,
                            uint32_t lock_ms);

/*
 * Return current line assignment, or UINT32_MAX if unlocked.
 */
uint32_t    WqeFlowGetLine(const WQE_FLOW *f);

/*
 * Attach a DPI result (heap-allocated copy is stored).
 */
WQE_STATUS  WqeFlowSetDpi(WQE_FLOW *f, const WQE_DPI_RESULT *dpi);

/*
 * Get the flow's cached DPI result (or NULL).
 */
const WQE_DPI_RESULT *WqeFlowGetDpi(const WQE_FLOW *f);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — TCP state machine
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Advance the TCP state machine for a flow.
 * Called internally by WqeFlowUpdate; exposed for tests.
 */
WQE_TCP_STATE WqeFlowTcpAdvance(WQE_TCP_STATE state,
                                 uint8_t tcp_flags,
                                 int from_client);

/*
 * Check if TCP flow is fully established (handshake completed).
 */
WQE_INLINE int wqe_flow_is_established(const WQE_FLOW *f) {
    return (f->flags & WQE_FLOW_F_ESTABLISHED) != 0;
}

/*
 * Compute idle timeout for a flow based on protocol / state.
 */
uint32_t    WqeFlowIdleTimeout(const WQE_FLOW *f);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Expiry / aging
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Expire idle flows. Should be called periodically (~1 Hz) by a timer
 * thread or by the main process loop.
 *
 * Returns number of flows expired.
 */
uint32_t    WqeFlowExpire(WQE_TIME_MS now_ms);

/*
 * Force-expire a specific flow (used on RST / explicit teardown).
 */
VOID        WqeFlowForceExpire(WQE_FLOW *f);

/*
 * Hint that a flow is done; will be expired on next sweep.
 */
VOID        WqeFlowMarkStale(WQE_FLOW *f);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Snapshot / enumerate
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Fill `out` with up to `max` flow snapshots.
 * Returns number written.
 *
 * Optional filter:
 *   filter_class : if != WQE_CLASS_UNKNOWN, only flows of that class
 *   filter_line  : if != UINT32_MAX, only flows on that line
 *   filter_flags : bitmask of required flags (0 = any)
 */
uint32_t    WqeFlowSnapshot(WQE_FLOW_SNAPSHOT *out, uint32_t max,
                             WQE_CLASS filter_class,
                             uint32_t filter_line,
                             uint32_t filter_flags);

/*
 * Count flows matching a filter (no snapshot).
 */
uint32_t    WqeFlowCount(WQE_CLASS filter_class, uint32_t filter_line,
                          uint32_t filter_flags);

/*
 * Iterate over all flows. Callback receives flow + user arg.
 * Return non-zero from callback to stop iteration.
 *
 * WARNING: callback runs while holding an internal lock.
 * Do not call WqeFlowGet/WqeFlowExpire from callback.
 */
typedef int (*WQE_FLOW_ITER_FN)(const WQE_FLOW *f, void *user);
uint32_t    WqeFlowIterate(WQE_FLOW_ITER_FN fn, void *user);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeFlowGetStats(WQE_FLOW_STATS *out);
VOID        WqeFlowResetStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Build tuple from parsed packet (forward direction).
 */
WQE_INLINE void wqe_flow_tuple_from_parsed(const WQE_PARSED *p,
                                             WQE_TUPLE *out) {
    out->src_ip   = p->view.src_ip;
    out->dst_ip   = p->view.dst_ip;
    out->src_port = p->view.src_port;
    out->dst_port = p->view.dst_port;
    out->proto    = p->view.proto;
    out->direction = 0;
}

/*
 * True if flow's src matches the given tuple (forward).
 */
WQE_INLINE int wqe_flow_matches_forward(const WQE_FLOW *f,
                                          const WQE_TUPLE *t) {
    return f->tuple.src_ip   == t->src_ip
        && f->tuple.dst_ip   == t->dst_ip
        && f->tuple.src_port == t->src_port
        && f->tuple.dst_port == t->dst_port;
}

WQE_INLINE int wqe_flow_matches_reverse(const WQE_FLOW *f,
                                          const WQE_TUPLE *t) {
    return f->tuple.src_ip   == t->dst_ip
        && f->tuple.dst_ip   == t->src_ip
        && f->tuple.src_port == t->dst_port
        && f->tuple.dst_port == t->src_port;
}

/*
 * Current instantaneous loss rate (0..1).
 */
WQE_INLINE double wqe_flow_loss_rate(const WQE_FLOW *f) {
    uint64_t total = (uint64_t)f->pkt_in + (uint64_t)f->pkt_out;
    if (total == 0) return 0.0;
    return (double)f->retrans_count / (double)total;
}

/*
 * Current OOO rate (0..1).
 */
WQE_INLINE double wqe_flow_ooo_rate(const WQE_FLOW *f) {
    uint64_t total = (uint64_t)f->pkt_in + (uint64_t)f->pkt_out;
    if (total == 0) return 0.0;
    return (double)f->ooo_count / (double)total;
}

/*
 * Total bytes in both directions.
 */
WQE_INLINE uint64_t wqe_flow_total_bytes(const WQE_FLOW *f) {
    return (uint64_t)f->bytes_in + (uint64_t)f->bytes_out;
}

/*
 * Flow age in ms (now - first_seen).
 */
WQE_INLINE uint32_t wqe_flow_age_ms(const WQE_FLOW *f, WQE_TIME_MS now) {
    if (now < f->first_seen_ms) return 0;
    return (uint32_t)(now - f->first_seen_ms);
}

/*
 * Idle time in ms (now - last_seen).
 */
WQE_INLINE uint32_t wqe_flow_idle_ms(const WQE_FLOW *f, WQE_TIME_MS now) {
    if (now < f->last_seen_ms) return 0;
    return (uint32_t)(now - f->last_seen_ms);
}

/*
 * UL/DL ratio (upload bytes / download bytes).
 * Returns 0 if no down bytes.
 */
WQE_INLINE double wqe_flow_uldl_ratio(const WQE_FLOW *f) {
    if (f->bytes_out == 0) return 0.0;
    return (double)f->bytes_in / (double)f->bytes_out;
}

/*
 * Symmetry (0..1). 1 = perfect bidirectional, 0 = one-sided.
 * Computed as min(in, out) / max(in, out).
 */
WQE_INLINE double wqe_flow_symmetry(const WQE_FLOW *f) {
    uint64_t a = (uint64_t)f->pkt_in;
    uint64_t b = (uint64_t)f->pkt_out;
    uint64_t lo = (a < b) ? a : b;
    uint64_t hi = (a > b) ? a : b;
    if (hi == 0) return 0.0;
    return (double)lo / (double)hi;
}

/*
 * True if flow is considered "small / short" (candidate for fast lane).
 */
WQE_INLINE int wqe_flow_is_small(const WQE_FLOW *f) {
    uint64_t total = wqe_flow_total_bytes(f);
    uint64_t pkts  = (uint64_t)f->pkt_in + (uint64_t)f->pkt_out;
    if (pkts == 0) return 1;
    return (total / pkts) < 200;
}

/*
 * True if flow appears to be a bulk download.
 */
WQE_INLINE int wqe_flow_is_bulk(const WQE_FLOW *f) {
    return (f->bps_in > 1000000) && (wqe_flow_uldl_ratio(f) < 0.2);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_flow.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_FLOW_H */