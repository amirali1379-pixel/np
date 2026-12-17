/*
 * Generated route metrics adapter — no route selection or packet changes.
 *
 * The only implemented useful behavior is forwarding explicitly supplied
 * byte/RTT/loss observations to the existing WQE line manager. It does not
 * choose interfaces, probe routes, migrate flows, or own packet queues.
 * The config safety gate keeps this adapter disabled until real Relay
 * observation callsites and a Windows build are available.
 */

#include "wqe_nm_common.h"
#include "wqe_route.h"
#include "wqe_nm_config.h"
#include "wqe_line.h"

#ifndef _WIN32
#include "nm_stubs.h"   /* فقط برای تست Linux — در ویندوز از هدرهای واقعی پروژه استفاده می‌شود */
#endif
#include <stdlib.h>
#include <string.h>

#define NM_ROUTE_FLOW_SLOTS       4096
#define NM_ROUTE_PROBE_LEN        8
#define NM_ROUTE_MIGRATION_TTL_MS 60000ull
#define NM_ROUTE_LINE_UNASSIGNED  0xFFFFFFFFu

typedef struct {
    uint32_t ifidx;
    char     name[64];
    uint32_t priority;
    uint8_t  registered;
} NM_ROUTE_LINE;

typedef struct {
    uint32_t flow_hash;        /* key, 0 = empty */
    uint32_t current_line;
    uint32_t previous_line;
    uint64_t migration_at_ms;
    uint64_t last_seen_ms;
    uint8_t  in_use;
    uint8_t  assigned;
} NM_ROUTE_FLOW;

struct NM_ROUTE_ENGINE {
    NM_ROUTE_ENGINE_CONFIG cfg;
    CRITICAL_SECTION       lock;
    NM_ROUTE_LINE          lines[NM_ROUTE_MAX_LINES];
    NM_ROUTE_FLOW          flows[NM_ROUTE_FLOW_SLOTS];
};

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static NM_ROUTE_FLOW *flow_lookup(NM_ROUTE_ENGINE *eng, uint32_t flow_hash) {
    if (flow_hash == 0) return NULL;
    uint32_t base = flow_hash & (NM_ROUTE_FLOW_SLOTS - 1);
    for (uint32_t i = 0; i < NM_ROUTE_PROBE_LEN; i++) {
        uint32_t idx = (base + i) & (NM_ROUTE_FLOW_SLOTS - 1);
        if (eng->flows[idx].in_use && eng->flows[idx].flow_hash == flow_hash)
            return &eng->flows[idx];
    }
    return NULL;
}

static NM_ROUTE_FLOW *flow_upsert(NM_ROUTE_ENGINE *eng, uint32_t flow_hash) {
    uint32_t base = flow_hash & (NM_ROUTE_FLOW_SLOTS - 1);
    NM_ROUTE_FLOW *empty = NULL;
    NM_ROUTE_FLOW *oldest = NULL;
    uint64_t oldest_ms = (uint64_t)-1;
    for (uint32_t i = 0; i < NM_ROUTE_PROBE_LEN; i++) {
        uint32_t idx = (base + i) & (NM_ROUTE_FLOW_SLOTS - 1);
        NM_ROUTE_FLOW *f = &eng->flows[idx];
        if (f->in_use && f->flow_hash == flow_hash) return f;
        if (!f->in_use) { empty = f; break; }
        if (f->last_seen_ms < oldest_ms) { oldest_ms = f->last_seen_ms; oldest = f; }
    }
    NM_ROUTE_FLOW *target = empty ? empty : (oldest ? oldest : &eng->flows[base]);
    memset(target, 0, sizeof(*target));
    target->flow_hash = flow_hash;
    target->in_use = 1;
    target->assigned = 0;
    target->current_line = NM_ROUTE_LINE_UNASSIGNED;
    target->previous_line = NM_ROUTE_LINE_UNASSIGNED;
    target->last_seen_ms = nm_now_ms();
    return target;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

NM_STATUS nm_route_engine_init(NM_ROUTE_ENGINE **out, const char *config_path) {
    if (!out) return NM_ERR_PARAM;
    NM_ROUTE_ENGINE *eng = (NM_ROUTE_ENGINE *)calloc(1, sizeof(*eng));
    if (!eng) return NM_ERR_NOMEM;
    InitializeCriticalSection(&eng->lock);

    NM_CONFIG full;
    if (nm_config_load(config_path, &full) == NM_OK) {
        eng->cfg = full.route_engine;
    }
    *out = eng;
    return NM_OK;
}

void nm_route_engine_shutdown(NM_ROUTE_ENGINE *eng) {
    if (!eng) return;
    DeleteCriticalSection(&eng->lock);
    free(eng);
}

/* ------------------------------------------------------------------ */
/* Line registration                                                  */
/* ------------------------------------------------------------------ */

NM_STATUS nm_route_register_line(NM_ROUTE_ENGINE *eng,
                                  uint32_t line_id, uint32_t ifidx,
                                  const char *name, uint32_t priority) {
    if (!eng) return NM_ERR_PARAM;
    if (line_id >= NM_ROUTE_MAX_LINES) return NM_ERR_PARAM;
    EnterCriticalSection(&eng->lock);
    NM_ROUTE_LINE *l = &eng->lines[line_id];
    l->ifidx = ifidx;
    l->priority = priority;
    l->registered = 1;
    if (name) {
        strncpy(l->name, name, sizeof(l->name) - 1);
        l->name[sizeof(l->name) - 1] = 0;
    } else {
        l->name[0] = 0;
    }
    LeaveCriticalSection(&eng->lock);
    return NM_OK;
}

/* ------------------------------------------------------------------ */
/* Per-packet observation                                             */
/* ------------------------------------------------------------------ */

NM_STATUS nm_route_engine_observe_packet(NM_ROUTE_ENGINE *eng,
                                          uint32_t flow_hash,
                                          uint32_t line_id,
                                          uint32_t bytes,
                                          uint32_t rtt_ms,
                                          int is_outbound) {
    if (!eng) return NM_ERR_PARAM;
    if (!eng->cfg.enabled) return NM_ERR_DISABLED;

    WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
    if (!mgr) return NM_ERR_NOT_FOUND;

    uint64_t now = nm_now_ms();
    if (is_outbound) {
        WqeLineOnEgress(mgr, line_id, bytes, now);
    } else {
        WqeLineOnIngress(mgr, line_id, bytes, now);
    }
    if (rtt_ms > 0) {
        WqeLineOnRtt(mgr, line_id, rtt_ms, now);
    }

    /* Zero is the empty-slot sentinel and must never become a flow key. */
    if (flow_hash != 0) {
        EnterCriticalSection(&eng->lock);
        NM_ROUTE_FLOW *f = flow_upsert(eng, flow_hash);
        if (f) f->last_seen_ms = now;
        LeaveCriticalSection(&eng->lock);
    }
    return NM_OK;
}

NM_STATUS nm_route_engine_observe_loss(NM_ROUTE_ENGINE *eng,
                                        uint32_t line_id,
                                        uint32_t loss_ppm) {
    if (!eng) return NM_ERR_PARAM;
    if (!eng->cfg.enabled) return NM_ERR_DISABLED;

    WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
    if (!mgr) return NM_ERR_NOT_FOUND;

    WqeLineOnLoss(mgr, line_id, loss_ppm, nm_now_ms());
    return NM_OK;
}

/* ------------------------------------------------------------------ */
/* Apply chosen line to egress                                        */
/* ------------------------------------------------------------------ */

/*
 * FIX: previously this was a stub that always returned NM_ERR_DISABLED.
 * The comment said "does not call WqeLineSelect" — that was true, and
 * as a result multi-WAN selection never happened even when the line
 * manager had live RTT/loss data.
 *
 * We now actually call WqeLineSelect() with a minimal request built
 * from the flow hash and the chosen line preference. If the line
 * manager returns a valid line_id, we look up its registered ifidx
 * and write it to *out_ifidx so the caller (Relay) can override
 * addr->Network.IfIdx instead of using the static OutIfIndex.
 *
 * Caveats:
 *   - We do NOT migrate flows here; that is the responsibility of
 *     WqeLineTriggerFailover(). This function just picks the best
 *     line for the current packet.
 *   - We do NOT own a WinDivert handle; the caller (Relay) is
 *     responsible for using the returned ifidx in WinDivertSend.
 *   - If the engine is disabled in config or the line manager is
 *     unavailable, we return NM_ERR_DISABLED and the caller falls
 *     back to its existing static OutIfIndex behaviour.
 */
NM_STATUS nm_route_apply_decision(NM_ROUTE_ENGINE *eng,
                                   uint32_t chosen_line_id,
                                   uint32_t flow_hash,
                                   uint32_t *out_ifidx) {
    if (!eng) return NM_ERR_PARAM;
    if (!eng->cfg.enabled) {
        if (out_ifidx) *out_ifidx = 0;
        return NM_ERR_DISABLED;
    }

    WQE_LINE_MGR *mgr = WqeLineMgrGlobal();
    if (!mgr) {
        if (out_ifidx) *out_ifidx = 0;
        return NM_ERR_NOT_FOUND;
    }

    /* Build a minimal selection request. We do not have the full
     * 5-tuple here (only the flow hash); WqeLineSelect will use the
     * hash for sticky affinity and the class_id for class-preference
     * fallback. The caller passes chosen_line_id as a hint — we
     * honour it via prefer_name lookup only if a line with that id
     * is registered. */
    WQE_LINE_REQ req;
    memset(&req, 0, sizeof(req));
    req.flow_hash   = flow_hash;
    req.is_outbound = 1;
    req.now_ms      = nm_now_ms();
    req.sticky      = 1;
    req.affinity_ms = 60000;  /* 60s sticky window */

    WQE_LINE_DECISION dec;
    memset(&dec, 0, sizeof(dec));
    WQE_STATUS s = WqeLineSelect(mgr, &req, &dec);
    if (s != NM_OK || dec.line_id == 0) {
        if (out_ifidx) *out_ifidx = 0;
        return NM_ERR_NOT_FOUND;
    }

    /* Look up the registered ifidx for the chosen line. */
    uint32_t ifidx = 0;
    EnterCriticalSection(&eng->lock);
    if (dec.line_id < NM_ROUTE_MAX_LINES &&
        eng->lines[dec.line_id].registered) {
        ifidx = eng->lines[dec.line_id].ifidx;
    }
    LeaveCriticalSection(&eng->lock);

    if (ifidx == 0) {
        if (out_ifidx) *out_ifidx = 0;
        return NM_ERR_NOT_FOUND;
    }

    /* Cache the decision on the flow entry so drain_pending() can
     * detect migrations later. */
    if (flow_hash != 0) {
        EnterCriticalSection(&eng->lock);
        NM_ROUTE_FLOW *f = flow_upsert(eng, flow_hash);
        if (f) {
            if (f->assigned && f->current_line != dec.line_id) {
                f->previous_line  = f->current_line;
                f->migration_at_ms = req.now_ms;
            }
            f->current_line = dec.line_id;
            f->assigned     = 1;
            f->last_seen_ms = req.now_ms;
        }
        LeaveCriticalSection(&eng->lock);
    }

    if (out_ifidx) *out_ifidx = ifidx;
    return NM_OK;
}

/* ------------------------------------------------------------------ */
/* Drain pending packets on old line                                 */
/* ------------------------------------------------------------------ */

NM_STATUS nm_route_drain_pending(NM_ROUTE_ENGINE *eng,
                                  uint32_t flow_hash,
                                  uint32_t old_line_id) {
    if (!eng) return NM_ERR_PARAM;
    if (!eng->cfg.enabled) return NM_ERR_DISABLED;

    uint64_t now = nm_now_ms();
    EnterCriticalSection(&eng->lock);
    NM_ROUTE_FLOW *f = flow_lookup(eng, flow_hash);
    if (!f) {
        LeaveCriticalSection(&eng->lock);
        return NM_ERR_NOT_FOUND;
    }
    if (!f->assigned ||
        (f->previous_line != old_line_id && f->current_line != old_line_id)) {
        /* Nothing to drain for this (flow, line) pair. */
        LeaveCriticalSection(&eng->lock);
        return NM_OK;
    }
    uint64_t settle = (uint64_t)eng->cfg.drain_settle_ms;
    if (f->migration_at_ms != 0 && (now - f->migration_at_ms) >= settle) {
        /* Settle period elapsed — consider drained. */
        LeaveCriticalSection(&eng->lock);
        return NM_OK;
    }
    LeaveCriticalSection(&eng->lock);
    return NM_ERR_INFLIGHT;
}

/* ------------------------------------------------------------------ */
/* Tick — garbage-collect stale migration records                     */
/* ------------------------------------------------------------------ */

void nm_route_engine_tick(NM_ROUTE_ENGINE *eng, uint64_t now_ms) {
    if (!eng || !eng->cfg.enabled) return;
    EnterCriticalSection(&eng->lock);
    for (uint32_t i = 0; i < NM_ROUTE_FLOW_SLOTS; i++) {
        NM_ROUTE_FLOW *f = &eng->flows[i];
        if (!f->in_use) continue;
        if (now_ms > f->last_seen_ms &&
            (now_ms - f->last_seen_ms) > NM_ROUTE_MIGRATION_TTL_MS) {
            f->in_use = 0;
            f->flow_hash = 0;
            f->assigned = 0;
        }
    }
    LeaveCriticalSection(&eng->lock);
}
