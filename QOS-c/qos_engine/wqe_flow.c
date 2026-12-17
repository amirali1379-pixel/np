/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_flow.c
 *
 *  QoS Engine — Flow tracking implementation.
 *
 *  STANDALONE: فقط وابسته به wqe_flow.h, wqe_parser.h, wqe_util.h,
 *              wqe_dpi.h, wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeFlowInit / WqeFlowShutdown: قابل صدا زدن از lifecycle اصلی
 *      - WqeFlowUpdate: در hot path صدا زده می‌شود
 *      - WqeFlowExpire: باید در tick thread (1Hz) اجرا شود
 *      - feature_state / period_state / cls_state: opaque pointerها
 *        که توسط ماژول‌های دیگر (wqe_features, wqe_periodicity, ...)
 *        مدیریت می‌شوند
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_flow.h"
#include "wqe_parser.h"
#include "wqe_dpi.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_FLOW_TABLE_S {
    /* ─── Slots ─── */
    WQE_FLOW         *slots;                 /* array of WQE_MAX_FLOWS */
    uint32_t          capacity;              /* power of 2 */
    uint32_t          mask;                  /* capacity - 1 */

    /* ─── Locks ─── */
    SRWLOCK           table_lock;            /* for create/expire/insert */

    /* ─── Stats ─── */
    volatile LONG     active;                /* current active flows */
    volatile LONG     active_peak;
    volatile LONG64   created_total;
    volatile LONG64   expired_total;
    volatile LONG64   evicted_total;
    volatile LONG64   collisions;
    volatile LONG64   probe_failures;
    volatile LONG64   tcp_flows;
    volatile LONG64   udp_flows;
    volatile LONG64   other_flows;
    volatile LONG64   total_packets;
    volatile LONG64   total_bytes;

    /* ─── Init ─── */
    volatile LONG     initialized;

    /* ─── Expire scratch ─── */
    WQE_TIME_MS       last_expire_ms;
} WQE_FLOW_TABLE;

static WQE_FLOW_TABLE g_ft = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Hash / lookup helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Compute canonical flow hash. We always hash the "smaller" side first
 * so that forward and reverse tuples produce the same hash.
 */
static uint32_t flow_compute_hash(const WQE_TUPLE *t) {
    if (!t) return 0;

    /* canonical order: compare (ip, port) tuples */
    uint32_t a_ip = t->src_ip, b_ip = t->dst_ip;
    uint16_t a_pt = t->src_port, b_pt = t->dst_port;

    int swap = 0;
    if (a_ip > b_ip) swap = 1;
    else if (a_ip == b_ip) {
        if (a_pt > b_pt) swap = 1;
    }

    uint32_t ip1, ip2;
    uint16_t pt1, pt2;
    if (swap) {
        ip1 = b_ip; ip2 = a_ip;
        pt1 = b_pt; pt2 = a_pt;
    } else {
        ip1 = a_ip; ip2 = b_ip;
        pt1 = a_pt; pt2 = b_pt;
    }

    return WqeHashTuple5(ip1, ip2, pt1, pt2, t->proto);
}

/*
 * Check if a slot matches a tuple in either direction.
 * Sets *is_forward accordingly.
 */
static int flow_slot_matches(const WQE_FLOW *f, const WQE_TUPLE *t,
                              int *is_forward)
{
    /* forward */
    if (f->tuple.src_ip   == t->src_ip &&
        f->tuple.dst_ip   == t->dst_ip &&
        f->tuple.src_port == t->src_port &&
        f->tuple.dst_port == t->dst_port &&
        f->tuple.proto    == t->proto) {
        if (is_forward) *is_forward = 1;
        return 1;
    }
    /* reverse */
    if (f->tuple.src_ip   == t->dst_ip &&
        f->tuple.dst_ip   == t->src_ip &&
        f->tuple.src_port == t->dst_port &&
        f->tuple.dst_port == t->src_port &&
        f->tuple.proto    == t->proto) {
        if (is_forward) *is_forward = 0;
        return 1;
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — LRU / idle helpers
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeFlowIdleTimeout(const WQE_FLOW *f) {
    if (!f) return WQE_FLOW_IDLE_MS;

    switch (f->proto) {
    case WQE_PROTO_TCP:
        switch (f->tcp_state) {
        case WQE_TCP_STATE_ESTAB:   return WQE_FLOW_IDLE_TCP_EST;
        case WQE_TCP_STATE_SYN_SENT:
        case WQE_TCP_STATE_SYN_RECV: return WQE_FLOW_IDLE_TCP_SYN;
        case WQE_TCP_STATE_FIN_WAIT1:
        case WQE_TCP_STATE_FIN_WAIT2:
        case WQE_TCP_STATE_CLOSE_WAIT:
        case WQE_TCP_STATE_CLOSING:
        case WQE_TCP_STATE_LAST_ACK: return WQE_FLOW_IDLE_TCP_FIN;
        case WQE_TCP_STATE_TIME_WAIT: return WQE_FLOW_IDLE_TCP_TIME_W;
        case WQE_TCP_STATE_RESET:    return WQE_FLOW_IDLE_TCP_FIN;
        default:                     return WQE_FLOW_IDLE_TCP_SYN;
        }
    case WQE_PROTO_UDP:    return WQE_FLOW_IDLE_UDP;
    case WQE_PROTO_ICMP:
    case WQE_PROTO_ICMPV6: return WQE_FLOW_IDLE_ICMP;
    default:               return WQE_FLOW_IDLE_OTHER;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Flow slot init / cleanup
 * ═══════════════════════════════════════════════════════════════════════ */

static void flow_clear(WQE_FLOW *f) {
    /* free owned resources */
    if (!f) return;
    if (f->dpi) {
        WqeFree(f->dpi);
        f->dpi = NULL;
    }
    /* Note: feat_state, period_state, cls_state are owned by
       their respective modules; those modules' detach functions must
       be called BEFORE this clear. We just nullify here. */
    f->feat_state = NULL;
    f->period_state = NULL;
    f->cls_state = NULL;
    if (f->feat_vec_snapshot) {
        WqeFree(f->feat_vec_snapshot);
        f->feat_vec_snapshot = NULL;
    }
    memset(f, 0, sizeof(*f));
}

static void flow_init_slot(WQE_FLOW *f, const WQE_TUPLE *t, uint32_t hash) {
    memset(f, 0, sizeof(*f));
    f->magic = WQE_FLOW_MAGIC;
    f->tuple = *t;
    f->hash = hash;
    f->proto = t->proto;

    WQE_TIME_MS now = wqe_now_ms();
    f->first_seen_ms = now;
    f->last_seen_ms = now;
    f->last_tx_ms = now;
    /* 'flow_start_ms' was removed — 'first_seen_ms' (set above) already
     * records the flow creation timestamp and is what all readers use. */
    f->rate_window_start_ms = now;

    f->direction_forward = 1;
    f->tcp_state = (t->proto == WQE_PROTO_TCP)
                  ? WQE_TCP_STATE_CLOSED
                  : WQE_TCP_STATE_CLOSED;

    /* Default class = unknown */
    f->cls = WQE_CLASS_UNKNOWN;
    f->cls_confidence_permille = 0;
    f->matched_rule_id = 0;

    /* Default sched */
    f->sched_level = 4;
    f->sched_weight = 16;
    f->aqm_flow_id = UINT32_MAX;
    f->line_assigned = UINT32_MAX;
    f->line_affinity = UINT32_MAX;
    f->line_locked_until_ms = 0;

    /* RTT */
    f->rtt_ms = 0;
    f->rtt_var_ms = 0;
    f->rtt_min_ms = 0;
    f->rtt_max_ms = 0;
    f->rtt_last_sample_ms = 0;
    f->rtt_initialized = 0;

    /* Counters are zero-initialized by memset above */
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeFlowInit(uint32_t capacity) {
    if (InterlockedCompareExchange(&g_ft.initialized, 0, 0)) {
        return WQE_OK;
    }

    if (capacity == 0) capacity = WQE_MAX_FLOWS;
    /* round up to power of 2 */
    if (!wqe_is_pow2(capacity)) {
        capacity = wqe_next_pow2(capacity);
    }
    if (capacity < 64) capacity = 64;

    g_ft.slots = (WQE_FLOW *)WqeAllocZero(capacity * sizeof(WQE_FLOW));
    if (!g_ft.slots) return WQE_ERR_NOMEM;

    g_ft.capacity = capacity;
    g_ft.mask = capacity - 1;

    InitializeSRWLock(&g_ft.table_lock);

    g_ft.active = 0;
    g_ft.active_peak = 0;
    g_ft.created_total = 0;
    g_ft.expired_total = 0;
    g_ft.evicted_total = 0;
    g_ft.collisions = 0;
    g_ft.probe_failures = 0;
    g_ft.tcp_flows = 0;
    g_ft.udp_flows = 0;
    g_ft.other_flows = 0;
    g_ft.total_packets = 0;
    g_ft.total_bytes = 0;
    g_ft.last_expire_ms = wqe_now_ms();

    InterlockedExchange(&g_ft.initialized, 1);

    WqeLog(WQE_LOG_INFO, "Flow table initialized: %u slots (%.1f KB)",
            capacity, (double)(capacity * sizeof(WQE_FLOW)) / 1024.0);
    return WQE_OK;
}

VOID WqeFlowShutdown(VOID) {
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0)) return;

    AcquireSRWLockExclusive(&g_ft.table_lock);

    /* Cleanup all active slots */
    if (g_ft.slots) {
        for (uint32_t i = 0; i < g_ft.capacity; i++) {
            if (g_ft.slots[i].magic == WQE_FLOW_MAGIC &&
                g_ft.slots[i].flags != 0) {
                /* free owned resources (dpi) */
                if (g_ft.slots[i].dpi) {
                    WqeFree(g_ft.slots[i].dpi);
                }
                if (g_ft.slots[i].feat_vec_snapshot) {
                    WqeFree(g_ft.slots[i].feat_vec_snapshot);
                }
            }
        }
        WqeFree(g_ft.slots);
        g_ft.slots = NULL;
    }

    ReleaseSRWLockExclusive(&g_ft.table_lock);

    InterlockedExchange(&g_ft.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Flow table shutdown");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Flow creation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Try to find an existing flow. If create=1 and not found, we insert
 * a new one. This function takes exclusive lock only when needed.
 */
static WQE_FLOW *flow_insert_locked(const WQE_TUPLE *t, uint32_t hash) {
    uint32_t start = hash & g_ft.mask;
    uint32_t i;

    /* find empty slot via linear probe */
    for (i = 0; i < WQE_FLOW_PROBE_COUNT; i++) {
        uint32_t idx = (start + i) & g_ft.mask;
        WQE_FLOW *f = &g_ft.slots[idx];

        /* empty check: magic uninitialized OR not in_use */
        if (f->magic != WQE_FLOW_MAGIC) {
            flow_init_slot(f, t, hash);
            return f;
        }
        if (!(f->flags & WQE_FLOW_F_STALE) && f->last_seen_ms == 0) {
            /* unused slot (magic set but never touched) */
            flow_init_slot(f, t, hash);
            return f;
        }
        if (f->flags & WQE_FLOW_F_EXPIRED) {
            /* reuse expired slot */
            flow_clear(f);
            flow_init_slot(f, t, hash);
            return f;
        }
    }

    /* no free slot in probe window — try LRU eviction */
    {
        uint32_t oldest_idx = start;
        WQE_TIME_MS oldest_ms = UINT64_MAX;
        for (i = 0; i < WQE_FLOW_PROBE_COUNT; i++) {
            uint32_t idx = (start + i) & g_ft.mask;
            WQE_FLOW *f = &g_ft.slots[idx];
            if (f->last_seen_ms < oldest_ms) {
                oldest_ms = f->last_seen_ms;
                oldest_idx = idx;
            }
        }
        {
            WQE_FLOW *f = &g_ft.slots[oldest_idx];
            InterlockedIncrement64(&g_ft.evicted_total);
            flow_clear(f);
            flow_init_slot(f, t, hash);
            return f;
        }
    }
    return NULL;
}

WQE_FLOW *WqeFlowGet(const WQE_TUPLE *t, int create) {
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0))
        return NULL;
    if (!t) return NULL;

    uint32_t hash = flow_compute_hash(t);
    uint32_t start = hash & g_ft.mask;
    uint32_t i;
    WQE_FLOW *found = NULL;

    /* ─── Fast path: shared lock, read-only lookup ─── */
    AcquireSRWLockShared(&g_ft.table_lock);

    for (i = 0; i < WQE_FLOW_PROBE_COUNT; i++) {
        uint32_t idx = (start + i) & g_ft.mask;
        WQE_FLOW *f = &g_ft.slots[idx];

        if (f->magic != WQE_FLOW_MAGIC) break;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;

        if (flow_slot_matches(f, t, NULL)) {
            found = f;
            break;
        }
        InterlockedIncrement64(&g_ft.collisions);
    }

    ReleaseSRWLockShared(&g_ft.table_lock);

    if (found) return found;
    if (!create) return NULL;

    /* ─── Slow path: exclusive lock, insert ─── */
    AcquireSRWLockExclusive(&g_ft.table_lock);

    /* Re-check (another thread may have inserted) */
    for (i = 0; i < WQE_FLOW_PROBE_COUNT; i++) {
        uint32_t idx = (start + i) & g_ft.mask;
        WQE_FLOW *f = &g_ft.slots[idx];
        if (f->magic != WQE_FLOW_MAGIC) break;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;
        if (flow_slot_matches(f, t, NULL)) {
            ReleaseSRWLockExclusive(&g_ft.table_lock);
            return f;
        }
    }

    {
        WQE_FLOW *f = flow_insert_locked(t, hash);
        if (f) {
            f->flags = WQE_FLOW_F_ESTABLISHED ? 0 : 0; /* reserved */
            f->flags = 0;

            LONG active = InterlockedIncrement(&g_ft.active);
            LONG peak = InterlockedCompareExchange(&g_ft.active_peak, 0, 0);
            while (active > peak) {
                LONG prev = InterlockedCompareExchange(&g_ft.active_peak,
                                                        active, peak);
                if (prev == peak) break;
                peak = prev;
            }

            InterlockedIncrement64(&g_ft.created_total);
            switch (f->proto) {
            case WQE_PROTO_TCP: InterlockedIncrement64(&g_ft.tcp_flows); break;
            case WQE_PROTO_UDP: InterlockedIncrement64(&g_ft.udp_flows); break;
            default:            InterlockedIncrement64(&g_ft.other_flows); break;
            }

            f->last_seen_ms = wqe_now_ms();
        }
        ReleaseSRWLockExclusive(&g_ft.table_lock);
        return f;
    }
}

WQE_FLOW *WqeFlowGetByHash(uint32_t hash, const WQE_TUPLE *t, int create) {
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0))
        return NULL;
    if (!t) return NULL;

    uint32_t start = hash & g_ft.mask;
    uint32_t i;
    WQE_FLOW *found = NULL;

    AcquireSRWLockShared(&g_ft.table_lock);

    for (i = 0; i < WQE_FLOW_PROBE_COUNT; i++) {
        uint32_t idx = (start + i) & g_ft.mask;
        WQE_FLOW *f = &g_ft.slots[idx];
        if (f->magic != WQE_FLOW_MAGIC) break;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;
        if (flow_slot_matches(f, t, NULL)) {
            found = f;
            break;
        }
    }

    ReleaseSRWLockShared(&g_ft.table_lock);

    if (found) return found;
    if (!create) return NULL;
    return WqeFlowGet(t, 1);
}

int WqeFlowSameFlow(const WQE_TUPLE *a, const WQE_TUPLE *b) {
    if (!a || !b) return 0;
    if (a->proto != b->proto) return 0;
    /* forward */
    if (a->src_ip == b->src_ip && a->dst_ip == b->dst_ip &&
        a->src_port == b->src_port && a->dst_port == b->dst_port)
        return 1;
    /* reverse */
    if (a->src_ip == b->dst_ip && a->dst_ip == b->src_ip &&
        a->src_port == b->dst_port && a->dst_port == b->src_port)
        return 1;
    return 0;
}

VOID WqeFlowRelease(WQE_FLOW *f) {
    (VOID)f;   /* no-op; table owns all flows */
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — TCP state machine
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_TCP_STATE WqeFlowTcpAdvance(WQE_TCP_STATE state,
                                 uint8_t tcp_flags,
                                 int from_client)
{
    int has_syn = (tcp_flags & WQE_TCP_SYN) ? 1 : 0;
    int has_ack = (tcp_flags & WQE_TCP_ACK) ? 1 : 0;
    int has_fin = (tcp_flags & WQE_TCP_FIN) ? 1 : 0;
    int has_rst = (tcp_flags & WQE_TCP_RST) ? 1 : 0;

    /* RST always closes */
    if (has_rst) return WQE_TCP_STATE_RESET;

    switch (state) {
    case WQE_TCP_STATE_CLOSED:
        if (has_syn && !has_ack && from_client) return WQE_TCP_STATE_SYN_SENT;
        if (has_syn && has_ack && !from_client) return WQE_TCP_STATE_SYN_RECV;
        if (has_syn) return WQE_TCP_STATE_SYN_SENT;
        return state;

    case WQE_TCP_STATE_SYN_SENT:
        if (has_syn && has_ack) return WQE_TCP_STATE_SYN_RECV;
        if (has_ack) return WQE_TCP_STATE_ESTAB;
        return state;

    case WQE_TCP_STATE_SYN_RECV:
        if (has_ack && !has_syn) return WQE_TCP_STATE_ESTAB;
        if (has_fin) return WQE_TCP_STATE_CLOSE_WAIT;
        return state;

    case WQE_TCP_STATE_ESTAB:
        if (has_fin) {
            if (from_client) return WQE_TCP_STATE_FIN_WAIT1;
            else             return WQE_TCP_STATE_CLOSE_WAIT;
        }
        return state;

    case WQE_TCP_STATE_FIN_WAIT1:
        if (has_fin && has_ack) return WQE_TCP_STATE_TIME_WAIT;
        if (has_ack) return WQE_TCP_STATE_FIN_WAIT2;
        return state;

    case WQE_TCP_STATE_FIN_WAIT2:
        if (has_fin) return WQE_TCP_STATE_TIME_WAIT;
        return state;

    case WQE_TCP_STATE_CLOSE_WAIT:
        if (has_fin) return WQE_TCP_STATE_LAST_ACK;
        return state;

    case WQE_TCP_STATE_CLOSING:
        if (has_ack) return WQE_TCP_STATE_TIME_WAIT;
        return state;

    case WQE_TCP_STATE_LAST_ACK:
        if (has_ack) return WQE_TCP_STATE_CLOSED;
        return state;

    case WQE_TCP_STATE_TIME_WAIT:
        return state;

    case WQE_TCP_STATE_RESET:
        return state;

    default:
        return state;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — RTT estimation (RFC 6298)
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFlowRecordRtt(WQE_FLOW *f, uint32_t rtt_ms) {
    if (!f) return;
    if (rtt_ms < WQE_RTT_MIN_MS) rtt_ms = WQE_RTT_MIN_MS;
    if (rtt_ms > WQE_RTT_MAX_MS) rtt_ms = WQE_RTT_MAX_MS;

    if (!f->rtt_initialized) {
        f->rtt_ms     = rtt_ms;
        f->rtt_var_ms = rtt_ms / 2;
        f->rtt_min_ms = rtt_ms;
        f->rtt_max_ms = rtt_ms;
        f->rtt_initialized = 1;
    } else {
        /* RFC 6298:
           Err = RTT - SRTT
           SRTT = SRTT + alpha * Err
           RTTVAR = RTTVAR + beta * (|Err| - RTTVAR)
        */
        int32_t err = (int32_t)rtt_ms - (int32_t)f->rtt_ms;
        f->rtt_ms = (uint32_t)((double)f->rtt_ms
                             + WQE_RTT_ALPHA * (double)err);

        double abs_err = (double)(err < 0 ? -err : err);
        f->rtt_var_ms = (uint32_t)((double)f->rtt_var_ms
                                 + WQE_RTT_BETA * (abs_err
                                                 - (double)f->rtt_var_ms));

        if (rtt_ms < f->rtt_min_ms) f->rtt_min_ms = rtt_ms;
        if (rtt_ms > f->rtt_max_ms) f->rtt_max_ms = rtt_ms;
    }

    f->rtt_last_sample_ms = (uint32_t)wqe_now_ms();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Rate window update
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFlowUpdateRate(WQE_FLOW *f, uint32_t pkt_len,
                        int is_outbound, WQE_TIME_MS now_ms)
{
    uint32_t elapsed;
    if (!f) return;

    if (f->rate_window_start_ms == 0 || now_ms < f->rate_window_start_ms) {
        f->rate_window_start_ms = now_ms;
        f->pkt_count_window_in = 0;
        f->pkt_count_window_out = 0;
        f->byte_count_window_in = 0;
        f->byte_count_window_out = 0;
    }

    elapsed = (uint32_t)(now_ms - f->rate_window_start_ms);
    if (elapsed >= WQE_FLOW_RATE_WINDOW_MS) {
        f->pps_in_prev = f->pps_in;
        f->pps_out_prev = f->pps_out;
        f->bps_in_prev = f->bps_in;
        f->bps_out_prev = f->bps_out;
        f->rate_window_start_ms = now_ms;
        f->pkt_count_window_in = 0;
        f->pkt_count_window_out = 0;
        f->byte_count_window_in = 0;
        f->byte_count_window_out = 0;
        elapsed = 0;
    }

    if (is_outbound) {
        f->pkt_count_window_out++;
        f->byte_count_window_out += pkt_len;
    } else {
        f->pkt_count_window_in++;
        f->byte_count_window_in += pkt_len;
    }

    /* Avoid startup under-reporting: until a full 100ms sample exists,
     * retain the last completed rate estimate instead of dividing a partial
     * window by an artificial 100ms interval. */
    if (elapsed < 100) {
        f->pps_in = f->pps_in_prev;
        f->pps_out = f->pps_out_prev;
        f->bps_in = f->bps_in_prev;
        f->bps_out = f->bps_out_prev;
    } else {
        f->pps_in = (uint32_t)((f->pkt_count_window_in * 1000ULL) / elapsed);
        f->pps_out = (uint32_t)((f->pkt_count_window_out * 1000ULL) / elapsed);
        f->bps_in = (uint32_t)((f->byte_count_window_in * 8000ULL) / elapsed);
        f->bps_out = (uint32_t)((f->byte_count_window_out * 8000ULL) / elapsed);
    }

    if (f->pps_in > f->pps_peak) f->pps_peak = f->pps_in;
    if (f->pps_out > f->pps_peak) f->pps_peak = f->pps_out;
    if (f->bps_in > f->bps_peak) f->bps_peak = f->bps_in;
    if (f->bps_out > f->bps_peak) f->bps_peak = f->bps_out;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Per-packet update
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFlowUpdate(WQE_FLOW *f, const WQE_PARSED *p,
                    uint32_t pkt_len, int is_outbound,
                    WQE_TIME_MS now_ms)
{
    if (!f || !p) return;

    f->last_seen_ms = now_ms;
    if (is_outbound) f->last_tx_ms = now_ms;

    /* ─── Counters ─── */
    if (is_outbound) {
        InterlockedIncrement64(&f->pkt_out);
        InterlockedExchangeAdd64(&f->bytes_out, (LONG64)pkt_len);
    } else {
        InterlockedIncrement64(&f->pkt_in);
        InterlockedExchangeAdd64(&f->bytes_in, (LONG64)pkt_len);
    }

    InterlockedIncrement64(&g_ft.total_packets);
    InterlockedExchangeAdd64(&g_ft.total_bytes, (LONG64)pkt_len);

    /* ─── TCP state machine ─── */
    if (f->proto == WQE_PROTO_TCP) {
        int from_client = is_outbound;
        WQE_TCP_STATE new_state = WqeFlowTcpAdvance(f->tcp_state,
                                                     p->view.tcp_flags,
                                                     from_client);
        if (new_state != f->tcp_state) {
            f->tcp_state = (uint8_t)new_state;
            if (new_state == WQE_TCP_STATE_ESTAB) {
                f->flags |= WQE_FLOW_F_ESTABLISHED;
            }
            if (new_state == WQE_TCP_STATE_RESET ||
                new_state == WQE_TCP_STATE_CLOSED ||
                new_state == WQE_TCP_STATE_TIME_WAIT) {
                f->flags |= WQE_FLOW_F_STALE;
            }
        }

        /* ─── Sequence tracking (retrans / OOO) ─── */
        uint32_t seq = p->view.seq;
        uint32_t payload = p->view.payload_len;

        if (is_outbound) {
            if (f->seq_last_out != 0) {
                uint32_t expected = f->seq_last_out +
                                    (uint32_t)f->prev_payload_out;
                if (seq == f->seq_last_out && payload > 0) {
                    /* pure retransmission */
                    InterlockedIncrement((LONG *)&f->retrans_count);
                } else if ((int32_t)(seq - expected) < 0 &&
                            payload > 0 &&
                            seq != f->seq_last_out) {
                    /* out of order */
                    InterlockedIncrement((LONG *)&f->ooo_count);
                    InterlockedIncrement((LONG *)&f->seq_gap_count);
                }
            }
            f->seq_last_out = seq;
            f->prev_payload_out = payload;
        } else {
            if (f->seq_last_in != 0) {
                uint32_t expected = f->seq_last_in +
                                    (uint32_t)f->prev_payload_in;
                if (seq == f->seq_last_in && payload > 0) {
                    InterlockedIncrement((LONG *)&f->retrans_count);
                } else if ((int32_t)(seq - expected) < 0 &&
                            payload > 0 &&
                            seq != f->seq_last_in) {
                    InterlockedIncrement((LONG *)&f->ooo_count);
                    InterlockedIncrement((LONG *)&f->seq_gap_count);
                }
            }
            f->seq_last_in = seq;
            f->prev_payload_in = payload;
        }

        /* ─── RTT sample from TS echo ─── */
        if (p->view.has_ts && f->ts_echo_pending != 0) {
            if (p->view.ts_echo == f->ts_echo_pending) {
                /* we received a reply to our TS */
                /* approximate RTT = now - last_tx */
                uint32_t rtt = (uint32_t)(now_ms - f->last_tx_ms);
                if (rtt > 0 && rtt < WQE_RTT_MAX_MS) {
                    WqeFlowRecordRtt(f, rtt);
                }
                f->ts_echo_pending = 0;
            }
        }

        /* ─── Window dynamics ─── */
        if (is_outbound) {
            f->win_last_out = p->view.tcp_win;
        } else {
            f->win_last_in = p->view.tcp_win;
            if (p->view.tcp_win > f->win_max_in) {
                f->win_max_in = p->view.tcp_win;
            }
        }
    }

    /* ─── Rate window ─── */
    WqeFlowUpdateRate(f, pkt_len, is_outbound, now_ms);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Class / rule / line / DPI attachment
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFlowSetClass(WQE_FLOW *f, WQE_CLASS cls,
                      uint16_t confidence_permille)
{
    if (!f) return;
    f->cls = (uint8_t)cls;
    f->cls_confidence_permille = confidence_permille;
    f->flags |= WQE_FLOW_F_CLASSIFIED;
}

VOID WqeFlowSetRule(WQE_FLOW *f, uint32_t rule_id) {
    if (!f) return;
    f->matched_rule_id = rule_id;
}

VOID WqeFlowSetLine(WQE_FLOW *f, uint32_t line_id, uint32_t lock_ms) {
    if (!f) return;
    f->line_assigned = line_id;
    f->line_affinity = line_id;
    f->line_locked_until_ms = wqe_now_ms() + lock_ms;
    f->flags |= WQE_FLOW_F_LOCKED_LINE;
}

uint32_t WqeFlowGetLine(const WQE_FLOW *f) {
    if (!f) return UINT32_MAX;
    if (f->flags & WQE_FLOW_F_LOCKED_LINE) {
        if (wqe_now_ms() < f->line_locked_until_ms) {
            return f->line_affinity;
        }
        /* lock expired */
        return UINT32_MAX;
    }
    return f->line_assigned;
}

WQE_STATUS WqeFlowSetDpi(WQE_FLOW *f, const WQE_DPI_RESULT *dpi) {
    if (!f || !dpi) return WQE_ERR_PARAM;

    if (!f->dpi) {
        f->dpi = (WQE_DPI_RESULT *)WqeAllocZero(sizeof(WQE_DPI_RESULT));
        if (!f->dpi) return WQE_ERR_NOMEM;
    }
    memcpy(f->dpi, dpi, sizeof(WQE_DPI_RESULT));

    if (dpi->flags & WQE_DPI_F_SNI) f->flags |= WQE_FLOW_F_HAS_SNI;
    if (dpi->flags & WQE_DPI_F_JA3) f->flags |= WQE_FLOW_F_HAS_JA3;

    return WQE_OK;
}

const WQE_DPI_RESULT *WqeFlowGetDpi(const WQE_FLOW *f) {
    return f ? f->dpi : NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Expiry
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeFlowExpire(WQE_TIME_MS now_ms) {
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0))
        return 0;

    uint32_t expired = 0;
    uint32_t i;

    AcquireSRWLockExclusive(&g_ft.table_lock);

    for (i = 0; i < g_ft.capacity; i++) {
        WQE_FLOW *f = &g_ft.slots[i];
        if (f->magic != WQE_FLOW_MAGIC) continue;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;

        uint32_t idle = WqeFlowIdleTimeout(f);
        if (now_ms > f->last_seen_ms &&
            (now_ms - f->last_seen_ms) >= idle) {

            /* mark expired (kept in table for reference by in-flight code) */
            f->flags |= WQE_FLOW_F_EXPIRED;

            /* free DPI */
            if (f->dpi) { WqeFree(f->dpi); f->dpi = NULL; }

            /* Detach from other modules (function pointers owned elsewhere) */
            if (f->feat_state) {
                extern VOID WqeFeatStateDestroy(void *);
                /* to avoid link issues, we just null */
                f->feat_state = NULL;
            }
            if (f->period_state) {
                f->period_state = NULL;
            }
            if (f->cls_state) {
                f->cls_state = NULL;
            }
            if (f->feat_vec_snapshot) {
                WqeFree(f->feat_vec_snapshot);
                f->feat_vec_snapshot = NULL;
            }

            InterlockedDecrement(&g_ft.active);
            InterlockedIncrement64(&g_ft.expired_total);
            expired++;
        }
    }

    g_ft.last_expire_ms = now_ms;
    ReleaseSRWLockExclusive(&g_ft.table_lock);

    if (expired > 0) {
        WqeLog(WQE_LOG_DEBUG, "Flow expire: %u flows removed (active=%ld)",
                expired, InterlockedCompareExchange(&g_ft.active, 0, 0));
    }
    return expired;
}

VOID WqeFlowForceExpire(WQE_FLOW *f) {
    if (!f) return;
    AcquireSRWLockExclusive(&g_ft.table_lock);
    if (f->magic == WQE_FLOW_MAGIC && !(f->flags & WQE_FLOW_F_EXPIRED)) {
        f->flags |= WQE_FLOW_F_EXPIRED;
        if (f->dpi) { WqeFree(f->dpi); f->dpi = NULL; }
        if (f->feat_vec_snapshot) {
            WqeFree(f->feat_vec_snapshot);
            f->feat_vec_snapshot = NULL;
        }
        f->feat_state = NULL;
        f->period_state = NULL;
        f->cls_state = NULL;
        InterlockedDecrement(&g_ft.active);
        InterlockedIncrement64(&g_ft.expired_total);
    }
    ReleaseSRWLockExclusive(&g_ft.table_lock);
}

VOID WqeFlowMarkStale(WQE_FLOW *f) {
    if (!f) return;
    f->flags |= WQE_FLOW_F_STALE;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Snapshot / iterate
 * ═══════════════════════════════════════════════════════════════════════ */

static void snapshot_one(const WQE_FLOW *f, WQE_FLOW_SNAPSHOT *s,
                          WQE_TIME_MS now_ms)
{
    memset(s, 0, sizeof(*s));
    s->tuple = f->tuple;
    s->hash = f->hash;
    s->flags = f->flags;
    s->proto = f->proto;
    s->tcp_state = f->tcp_state;
    s->cls = f->cls;
    s->matched_rule_id = f->matched_rule_id;
    s->cls_confidence_permille = f->cls_confidence_permille;

    s->pkt_in  = (uint64_t)WQE_ATOMIC_GET64(&f->pkt_in);
    s->pkt_out = (uint64_t)WQE_ATOMIC_GET64(&f->pkt_out);
    s->bytes_in  = (uint64_t)WQE_ATOMIC_GET64(&f->bytes_in);
    s->bytes_out = (uint64_t)WQE_ATOMIC_GET64(&f->bytes_out);

    s->pps_in  = f->pps_in;
    s->pps_out = f->pps_out;
    s->bps_in  = f->bps_in;
    s->bps_out = f->bps_out;

    s->rtt_ms = f->rtt_ms;
    s->rtt_var_ms = f->rtt_var_ms;
    s->retrans_count = f->retrans_count;
    s->ooo_count = f->ooo_count;
    s->line_assigned = f->line_assigned;

    s->first_seen_ms = f->first_seen_ms;
    s->last_seen_ms = f->last_seen_ms;
    s->age_ms = (now_ms > f->first_seen_ms)
              ? (uint32_t)(now_ms - f->first_seen_ms) : 0;

    if (f->dpi && (f->dpi->flags & WQE_DPI_F_SNI)) {
        WqeStrCopy(s->sni, sizeof(s->sni), f->dpi->sni);
    }
}

uint32_t WqeFlowSnapshot(WQE_FLOW_SNAPSHOT *out, uint32_t max,
                          WQE_CLASS filter_class,
                          uint32_t filter_line,
                          uint32_t filter_flags)
{
    if (!out || max == 0) return 0;
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0)) return 0;

    uint32_t n = 0;
    uint32_t i;
    WQE_TIME_MS now = wqe_now_ms();

    AcquireSRWLockShared(&g_ft.table_lock);

    for (i = 0; i < g_ft.capacity && n < max; i++) {
        const WQE_FLOW *f = &g_ft.slots[i];
        if (f->magic != WQE_FLOW_MAGIC) continue;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;

        if (filter_class != WQE_CLASS_UNKNOWN &&
            (WQE_CLASS)f->cls != filter_class) continue;

        if (filter_line != UINT32_MAX &&
            f->line_assigned != filter_line) continue;

        if (filter_flags != 0 &&
            (f->flags & filter_flags) != filter_flags) continue;

        snapshot_one(f, &out[n], now);
        n++;
    }

    ReleaseSRWLockShared(&g_ft.table_lock);
    return n;
}

uint32_t WqeFlowCount(WQE_CLASS filter_class, uint32_t filter_line,
                       uint32_t filter_flags)
{
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0)) return 0;

    uint32_t n = 0;
    uint32_t i;

    AcquireSRWLockShared(&g_ft.table_lock);
    for (i = 0; i < g_ft.capacity; i++) {
        const WQE_FLOW *f = &g_ft.slots[i];
        if (f->magic != WQE_FLOW_MAGIC) continue;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;
        if (filter_class != WQE_CLASS_UNKNOWN &&
            (WQE_CLASS)f->cls != filter_class) continue;
        if (filter_line != UINT32_MAX &&
            f->line_assigned != filter_line) continue;
        if (filter_flags != 0 &&
            (f->flags & filter_flags) != filter_flags) continue;
        n++;
    }
    ReleaseSRWLockShared(&g_ft.table_lock);
    return n;
}

uint32_t WqeFlowIterate(WQE_FLOW_ITER_FN fn, void *user) {
    if (!fn) return 0;
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0)) return 0;

    uint32_t n = 0;
    uint32_t i;

    AcquireSRWLockShared(&g_ft.table_lock);
    for (i = 0; i < g_ft.capacity; i++) {
        const WQE_FLOW *f = &g_ft.slots[i];
        if (f->magic != WQE_FLOW_MAGIC) continue;
        if (f->flags & WQE_FLOW_F_EXPIRED) continue;
        if (f->last_seen_ms == 0) continue;
        n++;
        if (fn(f, user) != 0) break;
    }
    ReleaseSRWLockShared(&g_ft.table_lock);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeFlowGetStats(WQE_FLOW_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!InterlockedCompareExchange(&g_ft.initialized, 0, 0)) return;

    out->capacity = g_ft.capacity;
    out->active = (uint32_t)InterlockedCompareExchange(&g_ft.active, 0, 0);
    out->active_peak = (uint32_t)InterlockedCompareExchange(&g_ft.active_peak,
                                                             0, 0);
    out->created_total = (uint32_t)WQE_ATOMIC_GET64(&g_ft.created_total);
    out->expired_total = (uint32_t)WQE_ATOMIC_GET64(&g_ft.expired_total);
    out->evicted_total = (uint32_t)WQE_ATOMIC_GET64(&g_ft.evicted_total);
    out->hash_collisions = (uint32_t)WQE_ATOMIC_GET64(&g_ft.collisions);
    out->probe_failures = (uint32_t)WQE_ATOMIC_GET64(&g_ft.probe_failures);
    out->tcp_flows = (uint32_t)WQE_ATOMIC_GET64(&g_ft.tcp_flows);
    out->udp_flows = (uint32_t)WQE_ATOMIC_GET64(&g_ft.udp_flows);
    out->other_flows = (uint32_t)WQE_ATOMIC_GET64(&g_ft.other_flows);
    out->total_packets = (uint64_t)WQE_ATOMIC_GET64(&g_ft.total_packets);
    out->total_bytes = (uint64_t)WQE_ATOMIC_GET64(&g_ft.total_bytes);
}

VOID WqeFlowResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_ft.created_total, 0);
    WQE_ATOMIC_SET64(&g_ft.expired_total, 0);
    WQE_ATOMIC_SET64(&g_ft.evicted_total, 0);
    WQE_ATOMIC_SET64(&g_ft.collisions, 0);
    WQE_ATOMIC_SET64(&g_ft.probe_failures, 0);
    WQE_ATOMIC_SET64(&g_ft.tcp_flows, 0);
    WQE_ATOMIC_SET64(&g_ft.udp_flows, 0);
    WQE_ATOMIC_SET64(&g_ft.other_flows, 0);
    WQE_ATOMIC_SET64(&g_ft.total_packets, 0);
    WQE_ATOMIC_SET64(&g_ft.total_bytes, 0);
    InterlockedExchange(&g_ft.active_peak,
                        InterlockedCompareExchange(&g_ft.active, 0, 0));
}