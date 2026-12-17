/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_crossflow.c
 *
 *  QoS Engine — Cross-flow analysis implementation.
 *
 *  STANDALONE: وابسته به wqe_crossflow.h, wqe_flow.h, wqe_parser.h,
 *              wqe_dpi.h, wqe_util.h, wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeCrossflowInit: از WqeCoreInit
 *      - WqeCfOnFlowCreate/Expire: از flow lifecycle
 *      - WqeCfOnPacket: از hot path
 *      - WqeCfFillContext: از classifier قبل از WqeClassify
 *      - WqeCfTick: از tick thread (1 Hz)
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_crossflow.h"
#include "wqe_flow.h"
#include "wqe_parser.h"
#include "wqe_dpi.h"
#include "wqe_features.h"   /* WQE_FEAT_CTX used by WqeCrossflowFillCtx */
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct CF_STATE_S {
    CRITICAL_SECTION  lock;
    volatile LONG     initialized;

    /* Config */
    WQE_CF_OPTS       opts;

    /* ─── Host table ─── */
    WQE_CF_HOST      *hosts;
    uint32_t          host_capacity;
    uint32_t          host_count;

    /* ─── Subnet table ─── */
    WQE_CF_SUBNET    *subnets;
    uint32_t          subnet_capacity;
    uint32_t          subnet_count;

    /* ─── Domain table ─── */
    WQE_CF_DOMAIN    *domains;
    uint32_t          domain_capacity;
    uint32_t          domain_count;

    /* ─── ASN table ─── */
    WQE_CF_ASN       *asns;
    uint32_t          asn_capacity;
    uint32_t          asn_count;

    /* ─── Parent/child table ─── */
    WQE_CF_PARENT    *parents;
    uint32_t          parent_capacity;
    uint32_t          parent_count;

    /* ─── Stats ─── */
    volatile LONG64   flow_creates;
    volatile LONG64   flow_expires;
    volatile LONG64   packets;
    volatile LONG64   bytes;
    volatile LONG64   parent_registered;
    volatile LONG64   parent_hits;
    volatile LONG64   corr_registered;
    volatile LONG64   host_evictions;
    volatile LONG64   subnet_evictions;
    volatile LONG64   domain_evictions;

    volatile LONG     hosts_live;
    volatile LONG     hosts_peak;
    volatile LONG     subnets_live;
    volatile LONG     domains_live;
    volatile LONG     asns_live;
    volatile LONG     parents_live;
} CF_STATE;

static CF_STATE g_cf = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Host hash & lookup
 * ═══════════════════════════════════════════════════════════════════════ */

static __inline uint32_t cf_host_hash(uint32_t ip) {
    uint32_t h = ip * 0x9E3779B1u;
    h ^= h >> 16;
    h *= 0x85EBCA77u;
    h ^= h >> 13;
    return h;
}

static WQE_CF_HOST *cf_host_lookup_locked(uint32_t ip, uint32_t *out_idx) {
    uint32_t start = cf_host_hash(ip) & (g_cf.host_capacity - 1);
    uint32_t i;

    for (i = 0; i < 8; i++) {
        uint32_t idx = (start + i) & (g_cf.host_capacity - 1);
        WQE_CF_HOST *h = &g_cf.hosts[idx];
        if (!h->in_use) {
            if (out_idx) *out_idx = idx;
            return NULL;
        }
        if (h->src_ip == ip) {
            if (out_idx) *out_idx = idx;
            return h;
        }
    }
    if (out_idx) *out_idx = start;
    return NULL;
}

static WQE_CF_HOST *cf_host_get_or_create(uint32_t ip, WQE_TIME_MS now_ms) {
    uint32_t idx = 0;
    WQE_CF_HOST *h = cf_host_lookup_locked(ip, &idx);
    if (h) return h;

    /* Find empty slot within probe window */
    uint32_t start = cf_host_hash(ip) & (g_cf.host_capacity - 1);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.host_capacity - 1);
        if (!g_cf.hosts[k].in_use) {
            h = &g_cf.hosts[k];
            memset(h, 0, sizeof(*h));
            h->src_ip = ip;
            h->hash = cf_host_hash(ip);
            h->in_use = 1;
            h->first_seen_ms = now_ms;
            h->last_seen_ms = now_ms;
            h->cls_hint = WQE_CLASS_UNKNOWN;

            LONG live = InterlockedIncrement(&g_cf.hosts_live);
            LONG peak = InterlockedCompareExchange(&g_cf.hosts_peak, 0, 0);
            while (live > peak) {
                LONG prev = InterlockedCompareExchange(&g_cf.hosts_peak,
                                                        live, peak);
                if (prev == peak) break;
                peak = prev;
            }
            return h;
        }
    }

    /* Table full in probe window — evict oldest */
    {
        uint32_t oldest_idx = start;
        WQE_TIME_MS oldest = UINT64_MAX;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.host_capacity - 1);
            if (g_cf.hosts[k].last_seen_ms < oldest) {
                oldest = g_cf.hosts[k].last_seen_ms;
                oldest_idx = k;
            }
        }
        h = &g_cf.hosts[oldest_idx];
        memset(h, 0, sizeof(*h));
        h->src_ip = ip;
        h->hash = cf_host_hash(ip);
        h->in_use = 1;
        h->first_seen_ms = now_ms;
        h->last_seen_ms = now_ms;
        h->cls_hint = WQE_CLASS_UNKNOWN;
        InterlockedIncrement64(&g_cf.host_evictions);
        return h;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Subnet hash & lookup
 * ═══════════════════════════════════════════════════════════════════════ */

static __inline uint32_t cf_subnet_hash(uint32_t subnet) {
    uint32_t h = subnet * 0x85EBCA77u;
    h ^= h >> 15;
    return h;
}

static WQE_CF_SUBNET *cf_subnet_get_or_create(uint32_t ip, WQE_TIME_MS now_ms) {
    uint32_t subnet = wqe_subnet24(ip);
    uint32_t start = cf_subnet_hash(subnet) & (g_cf.subnet_capacity - 1);

    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
        WQE_CF_SUBNET *s = &g_cf.subnets[k];
        if (s->in_use && s->subnet == subnet) {
            return s;
        }
    }
    /* create */
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
        WQE_CF_SUBNET *s = &g_cf.subnets[k];
        if (!s->in_use) {
            memset(s, 0, sizeof(*s));
            s->subnet = subnet;
            s->hash = cf_subnet_hash(subnet);
            s->in_use = 1;
            s->last_seen_ms = now_ms;
            InterlockedIncrement(&g_cf.subnets_live);
            return s;
        }
    }
    /* evict oldest */
    {
        uint32_t oldest = start;
        WQE_TIME_MS tmin = UINT64_MAX;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
            if (g_cf.subnets[k].last_seen_ms < tmin) {
                tmin = g_cf.subnets[k].last_seen_ms;
                oldest = k;
            }
        }
        WQE_CF_SUBNET *s = &g_cf.subnets[oldest];
        memset(s, 0, sizeof(*s));
        s->subnet = subnet;
        s->hash = cf_subnet_hash(subnet);
        s->in_use = 1;
        s->last_seen_ms = now_ms;
        InterlockedIncrement64(&g_cf.subnet_evictions);
        return s;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Domain hash & lookup
 * ═══════════════════════════════════════════════════════════════════════ */

static __inline uint32_t cf_domain_hash(const char *domain) {
    return WqeHashString(domain, 0);
}

static WQE_CF_DOMAIN *cf_domain_get_or_create(const char *domain,
                                                WQE_TIME_MS now_ms)
{
    uint32_t hash;
    uint32_t start;

    if (!domain || !domain[0]) return NULL;

    hash = cf_domain_hash(domain);
    start = hash & (g_cf.domain_capacity - 1);

    /* find existing */
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.domain_capacity - 1);
        WQE_CF_DOMAIN *d = &g_cf.domains[k];
        if (d->in_use && d->hash == hash &&
            WqeStrCaseCmp(d->domain, domain) == 0) {
            return d;
        }
    }
    /* create */
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.domain_capacity - 1);
        WQE_CF_DOMAIN *d = &g_cf.domains[k];
        if (!d->in_use) {
            memset(d, 0, sizeof(*d));
            WqeStrCopy(d->domain, sizeof(d->domain), domain);
            d->hash = hash;
            d->in_use = 1;
            d->category = WqeDpiCategorizeDomain(domain);
            d->first_seen_ms = now_ms;
            d->last_seen_ms = now_ms;
            InterlockedIncrement(&g_cf.domains_live);
            return d;
        }
    }
    /* evict oldest */
    {
        uint32_t oldest = start;
        WQE_TIME_MS tmin = UINT64_MAX;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.domain_capacity - 1);
            if (g_cf.domains[k].last_seen_ms < tmin) {
                tmin = g_cf.domains[k].last_seen_ms;
                oldest = k;
            }
        }
        WQE_CF_DOMAIN *d = &g_cf.domains[oldest];
        memset(d, 0, sizeof(*d));
        WqeStrCopy(d->domain, sizeof(d->domain), domain);
        d->hash = hash;
        d->in_use = 1;
        d->category = WqeDpiCategorizeDomain(domain);
        d->first_seen_ms = now_ms;
        d->last_seen_ms = now_ms;
        InterlockedIncrement64(&g_cf.domain_evictions);
        return d;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — ASN lookup (stub — no geo DB)
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_CF_ASN *cf_asn_get_or_create(uint32_t asn, WQE_TIME_MS now_ms) {
    if (asn == 0) return NULL;
    uint32_t start = (asn * 0x9E3779B1u) & (g_cf.asn_capacity - 1);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.asn_capacity - 1);
        WQE_CF_ASN *a = &g_cf.asns[k];
        if (a->in_use && a->asn == asn) return a;
    }
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.asn_capacity - 1);
        WQE_CF_ASN *a = &g_cf.asns[k];
        if (!a->in_use) {
            memset(a, 0, sizeof(*a));
            a->asn = asn;
            a->in_use = 1;
            a->last_seen_ms = now_ms;
            InterlockedIncrement(&g_cf.asns_live);
            return a;
        }
    }
    return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Parent/child lookup
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_CF_PARENT *cf_parent_get_or_create(uint32_t child_hash,
                                                WQE_TIME_MS now_ms)
{
    uint32_t start = (child_hash * 0x85EBCA77u) & (g_cf.parent_capacity - 1);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.parent_capacity - 1);
        WQE_CF_PARENT *p = &g_cf.parents[k];
        if (p->child_flow_hash == child_hash &&
            p->dns_time_ms + WQE_CF_PARENT_RETENTION_MS > now_ms) {
            return p;
        }
    }
    /* create */
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.parent_capacity - 1);
        WQE_CF_PARENT *p = &g_cf.parents[k];
        if (p->child_flow_hash == 0 ||
            p->dns_time_ms + WQE_CF_PARENT_RETENTION_MS <= now_ms) {
            memset(p, 0, sizeof(*p));
            p->child_flow_hash = child_hash;
            p->dns_time_ms = now_ms;
            InterlockedIncrement(&g_cf.parents_live);
            return p;
        }
    }
    return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

static void cf_default_opts(WQE_CF_OPTS *o) {
    memset(o, 0, sizeof(*o));
    o->max_hosts   = WQE_CF_MAX_HOSTS;
    o->max_subnets = WQE_CF_MAX_SUBNETS;
    o->max_domains = WQE_CF_MAX_DOMAINS;
    o->max_asns    = WQE_CF_MAX_ASNS;

    o->host_idle_ms   = WQE_CF_HOST_IDLE_MS;
    o->subnet_idle_ms = WQE_CF_SUBNET_IDLE_MS;
    o->domain_idle_ms = WQE_CF_DOMAIN_IDLE_MS;

    o->heavy_host_bps = 1000000;   /* 1 Mbps */
    o->multi_stream_min = 3;

    o->enable_domain_share = 1;
    o->enable_asn = 1;
    o->enable_parent_child = 1;
    o->enable_timing_corr = 1;

    o->update_host_interval_ms = 1000;
}

WQE_STATUS WqeCrossflowInit(void) {
    if (InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        return WQE_OK;
    }

    memset(&g_cf, 0, sizeof(g_cf));
    InitializeCriticalSection(&g_cf.lock);
    cf_default_opts(&g_cf.opts);

    /* Round capacities to power of 2 */
    g_cf.host_capacity   = wqe_next_pow2(g_cf.opts.max_hosts);
    g_cf.subnet_capacity = wqe_next_pow2(g_cf.opts.max_subnets);
    g_cf.domain_capacity = wqe_next_pow2(g_cf.opts.max_domains);
    g_cf.asn_capacity    = wqe_next_pow2(g_cf.opts.max_asns);
    g_cf.parent_capacity = wqe_next_pow2(WQE_CF_MAX_PARENTS);

    g_cf.hosts   = (WQE_CF_HOST *)WqeAllocZero(
                     g_cf.host_capacity * sizeof(WQE_CF_HOST));
    g_cf.subnets = (WQE_CF_SUBNET *)WqeAllocZero(
                     g_cf.subnet_capacity * sizeof(WQE_CF_SUBNET));
    g_cf.domains = (WQE_CF_DOMAIN *)WqeAllocZero(
                     g_cf.domain_capacity * sizeof(WQE_CF_DOMAIN));
    g_cf.asns    = (WQE_CF_ASN *)WqeAllocZero(
                     g_cf.asn_capacity * sizeof(WQE_CF_ASN));
    g_cf.parents = (WQE_CF_PARENT *)WqeAllocZero(
                     g_cf.parent_capacity * sizeof(WQE_CF_PARENT));

    if (!g_cf.hosts || !g_cf.subnets || !g_cf.domains ||
        !g_cf.asns || !g_cf.parents) {
        if (g_cf.hosts)   WqeFree(g_cf.hosts);
        if (g_cf.subnets) WqeFree(g_cf.subnets);
        if (g_cf.domains) WqeFree(g_cf.domains);
        if (g_cf.asns)    WqeFree(g_cf.asns);
        if (g_cf.parents) WqeFree(g_cf.parents);
        DeleteCriticalSection(&g_cf.lock);
        return WQE_ERR_NOMEM;
    }

    g_cf.host_count = 0;
    g_cf.subnet_count = 0;
    g_cf.domain_count = 0;
    g_cf.asn_count = 0;
    g_cf.parent_count = 0;

    InterlockedExchange(&g_cf.initialized, 1);
    WqeLog(WQE_LOG_INFO,
            "Crossflow init: hosts=%u subnets=%u domains=%u asns=%u",
            g_cf.host_capacity, g_cf.subnet_capacity,
            g_cf.domain_capacity, g_cf.asn_capacity);
    return WQE_OK;
}

VOID WqeCrossflowShutdown(void) {
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;

    EnterCriticalSection(&g_cf.lock);
    if (g_cf.hosts)   { WqeFree(g_cf.hosts);   g_cf.hosts = NULL; }
    if (g_cf.subnets) { WqeFree(g_cf.subnets); g_cf.subnets = NULL; }
    if (g_cf.domains) { WqeFree(g_cf.domains); g_cf.domains = NULL; }
    if (g_cf.asns)    { WqeFree(g_cf.asns);    g_cf.asns = NULL; }
    if (g_cf.parents) { WqeFree(g_cf.parents); g_cf.parents = NULL; }
    LeaveCriticalSection(&g_cf.lock);

    DeleteCriticalSection(&g_cf.lock);
    InterlockedExchange(&g_cf.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Crossflow shutdown");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Config
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeCfSetOpts(const WQE_CF_OPTS *opts) {
    if (!opts) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        WqeCrossflowInit();
    }
    EnterCriticalSection(&g_cf.lock);
    g_cf.opts = *opts;
    LeaveCriticalSection(&g_cf.lock);
    return WQE_OK;
}

WQE_STATUS WqeCfGetOpts(WQE_CF_OPTS *out) {
    if (!out) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        WqeCrossflowInit();
    }
    EnterCriticalSection(&g_cf.lock);
    *out = g_cf.opts;
    LeaveCriticalSection(&g_cf.lock);
    return WQE_OK;
}

VOID WqeCfResetOpts(VOID) {
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        WqeCrossflowInit();
    }
    EnterCriticalSection(&g_cf.lock);
    cf_default_opts(&g_cf.opts);
    LeaveCriticalSection(&g_cf.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Host hint recomputation
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfRecomputeHostHint(WQE_CF_HOST *h) {
    if (!h) return;

    uint32_t bps = h->bps_in + h->bps_out;
    uint32_t flows = h->flow_count;

    h->flags = WQE_CF_F_KNOWN_HOST;

    if (bps >= g_cf.opts.heavy_host_bps) {
        h->flags |= WQE_CF_F_HEAVY_HOST;
    }
    if (flows >= g_cf.opts.multi_stream_min) {
        h->flags |= WQE_CF_F_MULTI_STREAM;
    }
    if ((h->flags & WQE_CF_F_HEAVY_HOST) &&
        (h->flags & WQE_CF_F_MULTI_STREAM) &&
        h->flow_count >= 4) {
        h->flags |= WQE_CF_F_UPDATE_LIKE;
    }
    if (flows <= 2 && bps < 500000 && h->churn < 10) {
        h->flags |= WQE_CF_F_GAME_LIKE;
    }
    if (flows >= 20 && h->newflow_count >= 4) {
        h->flags |= WQE_CF_F_P2P_LIKE;
    }

    /* Class hint */
    if (h->flags & WQE_CF_F_UPDATE_LIKE)      h->cls_hint = WQE_CLASS_UPDATE;
    else if (h->flags & WQE_CF_F_P2P_LIKE)    h->cls_hint = WQE_CLASS_BULK;
    else if (h->flags & WQE_CF_F_GAME_LIKE)   h->cls_hint = WQE_CLASS_GAME;
    else if (h->flags & WQE_CF_F_HEAVY_HOST)  h->cls_hint = WQE_CLASS_BULK;
    else                                       h->cls_hint = WQE_CLASS_UNKNOWN;
}

WQE_CLASS WqeCfClassifyHost(const WQE_CF_HOST *h) {
    if (!h) return WQE_CLASS_UNKNOWN;
    return h->cls_hint;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Flow lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfOnFlowCreate(const WQE_TUPLE *tuple,
                         const WQE_DPI_RESULT *dpi,
                         WQE_TIME_MS now_ms)
{
    WQE_CF_HOST   *h;
    WQE_CF_SUBNET *sn;
    WQE_CF_DOMAIN *d = NULL;

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;
    if (!tuple) return;

    InterlockedIncrement64(&g_cf.flow_creates);

    EnterCriticalSection(&g_cf.lock);

    /* ─── Host (src) ─── */
    h = cf_host_get_or_create(tuple->src_ip, now_ms);
    if (h) {
        h->flow_count++;
        h->flow_created++;
        if (h->flow_count > h->flow_count_peak) {
            h->flow_count_peak = h->flow_count;
        }
        h->newflow_count++;
        h->last_seen_ms = now_ms;
        h->last_flow_create_ms = now_ms;
    }

    /* ─── Subnet ─── */
    sn = cf_subnet_get_or_create(tuple->src_ip, now_ms);
    if (sn) {
        sn->flow_count++;
        sn->last_seen_ms = now_ms;
    }

    /* ─── Domain (from DPI) ─── */
    if (dpi) {
        const char *dom = NULL;
        if ((dpi->flags & WQE_DPI_F_SNI) && dpi->sni[0]) {
            dom = dpi->sni;
        } else if ((dpi->flags & WQE_DPI_F_HTTP_HOST) && dpi->http_host[0]) {
            dom = dpi->http_host;
        } else if ((dpi->flags & WQE_DPI_F_DNS_QNAME) && dpi->dns_qname[0]) {
            dom = dpi->dns_qname;
        }

        if (dom) {
            d = cf_domain_get_or_create(dom, now_ms);
            if (d) {
                d->flow_count++;
                d->last_seen_ms = now_ms;
            }
        }
    }

    (VOID)d;

    LeaveCriticalSection(&g_cf.lock);
}

VOID WqeCfOnFlowExpire(const WQE_TUPLE *tuple, WQE_TIME_MS now_ms) {
    WQE_CF_HOST   *h;
    WQE_CF_SUBNET *sn;

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;
    if (!tuple) return;

    InterlockedIncrement64(&g_cf.flow_expires);

    EnterCriticalSection(&g_cf.lock);

    h = cf_host_lookup_locked(tuple->src_ip, NULL);
    if (h) {
        if (h->flow_count > 0) h->flow_count--;
        h->flow_expired++;
        h->last_seen_ms = now_ms;
        h->last_flow_expire_ms = now_ms;
    }

    {
        uint32_t start = cf_subnet_hash(wqe_subnet24(tuple->src_ip))
                       & (g_cf.subnet_capacity - 1);
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
            sn = &g_cf.subnets[k];
            if (sn->in_use &&
                sn->subnet == wqe_subnet24(tuple->src_ip)) {
                if (sn->flow_count > 0) sn->flow_count--;
                break;
            }
        }
    }

    LeaveCriticalSection(&g_cf.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Per-packet observation
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfOnPacket(const WQE_TUPLE *tuple, uint32_t pkt_len,
                    int is_outbound, WQE_TIME_MS now_ms)
{
    WQE_CF_HOST *h;

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;
    if (!tuple) return;

    InterlockedIncrement64(&g_cf.packets);
    InterlockedExchangeAdd64(&g_cf.bytes, (LONG64)pkt_len);

    /* We only track source-side aggregate to avoid double counting */
    uint32_t ip = tuple->src_ip;
    uint32_t bps = (uint32_t)((uint64_t)pkt_len * 8);

    EnterCriticalSection(&g_cf.lock);

    h = cf_host_lookup_locked(ip, NULL);
    if (h) {
        if (is_outbound) {
            h->bytes_out += pkt_len;
            h->pps_out++;
        } else {
            h->bytes_in += pkt_len;
            h->pps_in++;
        }
        h->last_seen_ms = now_ms;

        /* Approximate bps accumulation */
        if (is_outbound) {
            h->bps_out += bps / 100;
        } else {
            h->bps_in += bps / 100;
        }
    }

    (VOID)bps;

    LeaveCriticalSection(&g_cf.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Parent/child registration
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfRegisterParentChild(uint32_t dns_flow_hash,
                                uint32_t child_hash,
                                uint32_t resolved_ip,
                                WQE_SNI_CATEGORY category,
                                WQE_TIME_MS now_ms)
{
    WQE_CF_PARENT *p;

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;

    EnterCriticalSection(&g_cf.lock);
    p = cf_parent_get_or_create(child_hash, now_ms);
    if (p) {
        p->dns_flow_hash = dns_flow_hash;
        p->resolved_ip = resolved_ip;
        p->category = category;
        p->dns_time_ms = now_ms;
        p->child_time_ms = now_ms;
        InterlockedIncrement64(&g_cf.parent_registered);
    }
    LeaveCriticalSection(&g_cf.lock);
}

WQE_SNI_CATEGORY WqeCfLookupParentCategory(uint32_t child_hash) {
    WQE_CF_PARENT *found = NULL;
    WQE_SNI_CATEGORY cat = WQE_SNI_UNKNOWN;
    WQE_TIME_MS now;
    uint32_t start;

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        return WQE_SNI_UNKNOWN;
    }

    now = wqe_now_ms();
    start = (child_hash * 0x85EBCA77u) & (g_cf.parent_capacity - 1);

    EnterCriticalSection(&g_cf.lock);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.parent_capacity - 1);
        WQE_CF_PARENT *p = &g_cf.parents[k];
        if (p->child_flow_hash == child_hash &&
            p->dns_time_ms + WQE_CF_PARENT_RETENTION_MS > now) {
            found = p;
            break;
        }
    }
    if (found) {
        cat = found->category;
        InterlockedIncrement64(&g_cf.parent_hits);
    }
    LeaveCriticalSection(&g_cf.lock);

    return cat;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Query API
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeCfFlowCountHost(uint32_t src_ip) {
    uint32_t n = 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    WQE_CF_HOST *h = cf_host_lookup_locked(src_ip, NULL);
    if (h) n = h->flow_count;
    LeaveCriticalSection(&g_cf.lock);
    return n;
}

uint32_t WqeCfFlowCountSubnet(uint32_t src_ip) {
    uint32_t n = 0;
    uint32_t subnet = wqe_subnet24(src_ip);

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    {
        uint32_t start = cf_subnet_hash(subnet) & (g_cf.subnet_capacity - 1);
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
            WQE_CF_SUBNET *s = &g_cf.subnets[k];
            if (s->in_use && s->subnet == subnet) {
                n = s->flow_count;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_cf.lock);
    return n;
}

uint32_t WqeCfParallelStreamsTo(uint32_t dst_ip) {
    /* Iterate all hosts and sum their flows to this dst.
       For simplicity, this is a heuristic based on host count
       (real implementation would need per-dst tracking). */
    (VOID)dst_ip;
    /* NOTE: without per-dst table, return 0. Real implementation
       should maintain a separate per-dst table. */
    return 0;
}

uint32_t WqeCfBandwidthHost(uint32_t src_ip) {
    uint32_t bps = 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    WQE_CF_HOST *h = cf_host_lookup_locked(src_ip, NULL);
    if (h) bps = h->bps_in + h->bps_out;
    LeaveCriticalSection(&g_cf.lock);
    return bps;
}

uint32_t WqeCfBandwidthDst(uint32_t dst_ip) {
    (VOID)dst_ip;
    return 0;   /* requires per-dst table; not maintained here */
}

uint32_t WqeCfNewFlowRate(uint32_t src_ip) {
    uint32_t rate = 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    WQE_CF_HOST *h = cf_host_lookup_locked(src_ip, NULL);
    if (h) rate = h->newflow_count;
    LeaveCriticalSection(&g_cf.lock);
    return rate;
}

double WqeCfDomainShare(const char *domain) {
    double share = 0.0;
    if (!domain || !InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        return 0.0;
    }

    EnterCriticalSection(&g_cf.lock);
    {
        uint32_t hash = cf_domain_hash(domain);
        uint32_t start = hash & (g_cf.domain_capacity - 1);
        uint64_t total_bytes = 0;
        uint64_t this_bytes = 0;

        /* total from all domains */
        for (uint32_t i = 0; i < g_cf.domain_capacity; i++) {
            if (g_cf.domains[i].in_use) {
                total_bytes += g_cf.domains[i].bytes_in +
                               g_cf.domains[i].bytes_out;
            }
        }

        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.domain_capacity - 1);
            WQE_CF_DOMAIN *d = &g_cf.domains[k];
            if (d->in_use && d->hash == hash &&
                WqeStrCaseCmp(d->domain, domain) == 0) {
                this_bytes = d->bytes_in + d->bytes_out;
                break;
            }
        }

        if (total_bytes > 0) {
            share = (double)this_bytes / (double)total_bytes;
        }
    }
    LeaveCriticalSection(&g_cf.lock);
    return share;
}

double WqeCfAsnShare(uint32_t ip) {
    /* Without ASN db, return 0 */
    (VOID)ip;
    return 0.0;
}

WQE_CLASS WqeCfHostClassHint(uint32_t src_ip) {
    WQE_CLASS c = WQE_CLASS_UNKNOWN;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        return WQE_CLASS_UNKNOWN;
    }
    EnterCriticalSection(&g_cf.lock);
    WQE_CF_HOST *h = cf_host_lookup_locked(src_ip, NULL);
    if (h) c = h->cls_hint;
    LeaveCriticalSection(&g_cf.lock);
    return c;
}

VOID WqeCfFillContext(uint32_t src_ip, uint32_t dst_ip,
                       const char *sni, WQE_FEAT_CTX *ctx)
{
    if (!ctx) return;

    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;

    EnterCriticalSection(&g_cf.lock);

    WQE_CF_HOST *h = cf_host_lookup_locked(src_ip, NULL);
    if (h) {
        ctx->flow_count_host = h->flow_count;
        ctx->bw_per_host = (uint64_t)h->bps_in + h->bps_out;
    }

    /* subnet flow count */
    {
        uint32_t subnet = wqe_subnet24(src_ip);
        uint32_t start = cf_subnet_hash(subnet) & (g_cf.subnet_capacity - 1);
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
            WQE_CF_SUBNET *s = &g_cf.subnets[k];
            if (s->in_use && s->subnet == subnet) {
                ctx->flow_count_subnet = s->flow_count;
                break;
            }
        }
    }

    /* domain share */
    if (sni && g_cf.opts.enable_domain_share) {
        /* inline share computation to avoid re-lock */
        uint32_t hash = cf_domain_hash(sni);
        uint32_t start = hash & (g_cf.domain_capacity - 1);
        uint64_t total = 0, this_b = 0;
        for (uint32_t i = 0; i < g_cf.domain_capacity; i++) {
            if (g_cf.domains[i].in_use) {
                total += g_cf.domains[i].bytes_in +
                         g_cf.domains[i].bytes_out;
            }
        }
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t k = (start + i) & (g_cf.domain_capacity - 1);
            WQE_CF_DOMAIN *d = &g_cf.domains[k];
            if (d->in_use && d->hash == hash &&
                WqeStrCaseCmp(d->domain, sni) == 0) {
                this_b = d->bytes_in + d->bytes_out;
                break;
            }
        }
        if (total > 0) {
            ctx->domain_share = (double)this_b / (double)total;
        }
    }

    /* parallel streams to dst */
    ctx->parallel_streams = WqeCfParallelStreamsTo(dst_ip);

    LeaveCriticalSection(&g_cf.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Tick / expire
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfTick(WQE_TIME_MS now_ms) {
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return;

    EnterCriticalSection(&g_cf.lock);

    /* ─── Rate window rollover for hosts ─── */
    for (uint32_t i = 0; i < g_cf.host_capacity; i++) {
        WQE_CF_HOST *h = &g_cf.hosts[i];
        if (!h->in_use) continue;

        /* Snapshot current pps/bps then reset counters */
        h->pps_in = 0;   /* fresh window */
        h->pps_out = 0;
        h->bps_in = 0;
        h->bps_out = 0;

        /* Recompute hints */
        WqeCfRecomputeHostHint(h);
    }

    /* ─── Domain stats: refresh rate fields from bytes/window ─── */
    /* (kept simple) */

    /* ─── Parent expiry ─── */
    for (uint32_t i = 0; i < g_cf.parent_capacity; i++) {
        WQE_CF_PARENT *p = &g_cf.parents[i];
        if (p->child_flow_hash == 0) continue;
        if (p->dns_time_ms + WQE_CF_PARENT_RETENTION_MS <= now_ms) {
            p->child_flow_hash = 0;
            InterlockedDecrement(&g_cf.parents_live);
        }
    }

    LeaveCriticalSection(&g_cf.lock);
}

uint32_t WqeCfExpire(WQE_TIME_MS now_ms) {
    uint32_t expired = 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);

    /* ─── Hosts ─── */
    for (uint32_t i = 0; i < g_cf.host_capacity; i++) {
        WQE_CF_HOST *h = &g_cf.hosts[i];
        if (!h->in_use) continue;
        if (now_ms > h->last_seen_ms &&
            now_ms - h->last_seen_ms >= g_cf.opts.host_idle_ms &&
            h->flow_count == 0) {
            memset(h, 0, sizeof(*h));
            InterlockedDecrement(&g_cf.hosts_live);
            expired++;
        }
    }

    /* ─── Subnets ─── */
    for (uint32_t i = 0; i < g_cf.subnet_capacity; i++) {
        WQE_CF_SUBNET *s = &g_cf.subnets[i];
        if (!s->in_use) continue;
        if (now_ms > s->last_seen_ms &&
            now_ms - s->last_seen_ms >= g_cf.opts.subnet_idle_ms &&
            s->flow_count == 0) {
            memset(s, 0, sizeof(*s));
            InterlockedDecrement(&g_cf.subnets_live);
            expired++;
        }
    }

    /* ─── Domains ─── */
    for (uint32_t i = 0; i < g_cf.domain_capacity; i++) {
        WQE_CF_DOMAIN *d = &g_cf.domains[i];
        if (!d->in_use) continue;
        if (now_ms > d->last_seen_ms &&
            now_ms - d->last_seen_ms >= g_cf.opts.domain_idle_ms &&
            d->flow_count == 0) {
            memset(d, 0, sizeof(*d));
            InterlockedDecrement(&g_cf.domains_live);
            expired++;
        }
    }

    LeaveCriticalSection(&g_cf.lock);
    return expired;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Snapshot / iterate
 * ═══════════════════════════════════════════════════════════════════════ */

static void host_to_snapshot(const WQE_CF_HOST *h,
                               WQE_CF_HOST_SNAPSHOT *s)
{
    memset(s, 0, sizeof(*s));
    s->src_ip = h->src_ip;
    s->flags = h->flags;
    s->flow_count = h->flow_count;
    s->flow_count_peak = h->flow_count_peak;
    s->bytes_in = h->bytes_in;
    s->bytes_out = h->bytes_out;
    s->pps_in = h->pps_in;
    s->pps_out = h->pps_out;
    s->bps_in = h->bps_in;
    s->bps_out = h->bps_out;
    s->newflow_rate = h->newflow_count;
    s->churn = h->churn;
    s->first_seen_ms = h->first_seen_ms;
    s->last_seen_ms = h->last_seen_ms;
    s->cls_hint = h->cls_hint;
}

uint32_t WqeCfHostSnapshot(WQE_CF_HOST_SNAPSHOT *out, uint32_t max) {
    uint32_t n = 0;
    if (!out || max == 0) return 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    for (uint32_t i = 0; i < g_cf.host_capacity && n < max; i++) {
        if (!g_cf.hosts[i].in_use) continue;
        host_to_snapshot(&g_cf.hosts[i], &out[n]);
        n++;
    }
    LeaveCriticalSection(&g_cf.lock);
    return n;
}

uint32_t WqeCfHostIterate(WQE_CF_HOST_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    for (uint32_t i = 0; i < g_cf.host_capacity; i++) {
        if (!g_cf.hosts[i].in_use) continue;
        n++;
        if (fn(&g_cf.hosts[i], user) != 0) break;
    }
    LeaveCriticalSection(&g_cf.lock);
    return n;
}

uint32_t WqeCfDomainIterate(WQE_CF_DOMAIN_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    for (uint32_t i = 0; i < g_cf.domain_capacity; i++) {
        if (!g_cf.domains[i].in_use) continue;
        n++;
        if (fn(&g_cf.domains[i], user) != 0) break;
    }
    LeaveCriticalSection(&g_cf.lock);
    return n;
}

uint32_t WqeCfTopHostsByBandwidth(WQE_CF_HOST_SNAPSHOT *out, uint32_t max) {
    uint32_t n = 0;
    if (!out || max == 0) return 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    for (uint32_t i = 0; i < g_cf.host_capacity && n < max; i++) {
        if (!g_cf.hosts[i].in_use) continue;
        host_to_snapshot(&g_cf.hosts[i], &out[n]);
        n++;
    }
    LeaveCriticalSection(&g_cf.lock);

    /* sort desc by total bps */
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t j = i + 1; j < n; j++) {
            uint64_t ai = (uint64_t)out[i].bps_in + out[i].bps_out;
            uint64_t aj = (uint64_t)out[j].bps_in + out[j].bps_out;
            if (aj > ai) {
                WQE_CF_HOST_SNAPSHOT t = out[i];
                out[i] = out[j];
                out[j] = t;
            }
        }
    }
    return n;
}

uint32_t WqeCfTopDomains(WQE_CF_DOMAIN *out, uint32_t max) {
    uint32_t n = 0;
    if (!out || max == 0) return 0;
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return 0;

    EnterCriticalSection(&g_cf.lock);
    for (uint32_t i = 0; i < g_cf.domain_capacity && n < max; i++) {
        if (!g_cf.domains[i].in_use) continue;
        out[n++] = g_cf.domains[i];
    }
    LeaveCriticalSection(&g_cf.lock);

    /* sort desc by total bytes */
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t j = i + 1; j < n; j++) {
            uint64_t ai = out[i].bytes_in + out[i].bytes_out;
            uint64_t aj = out[j].bytes_in + out[j].bytes_out;
            if (aj > ai) {
                WQE_CF_DOMAIN t = out[i];
                out[i] = out[j];
                out[j] = t;
            }
        }
    }
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Singleton accessors (debug)
 * ═══════════════════════════════════════════════════════════════════════ */

const WQE_CF_HOST *WqeCfGetHost(uint32_t src_ip) {
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return NULL;
    return cf_host_lookup_locked(src_ip, NULL);
}

const WQE_CF_DOMAIN *WqeCfGetDomain(const char *domain) {
    if (!domain || !InterlockedCompareExchange(&g_cf.initialized, 0, 0)) {
        return NULL;
    }
    uint32_t hash = cf_domain_hash(domain);
    uint32_t start = hash & (g_cf.domain_capacity - 1);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.domain_capacity - 1);
        WQE_CF_DOMAIN *d = &g_cf.domains[k];
        if (d->in_use && d->hash == hash &&
            WqeStrCaseCmp(d->domain, domain) == 0) {
            return d;
        }
    }
    return NULL;
}

const WQE_CF_SUBNET *WqeCfGetSubnet(uint32_t ip) {
    if (!InterlockedCompareExchange(&g_cf.initialized, 0, 0)) return NULL;
    uint32_t subnet = wqe_subnet24(ip);
    uint32_t start = cf_subnet_hash(subnet) & (g_cf.subnet_capacity - 1);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t k = (start + i) & (g_cf.subnet_capacity - 1);
        WQE_CF_SUBNET *s = &g_cf.subnets[k];
        if (s->in_use && s->subnet == subnet) return s;
    }
    return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfGetStats(WQE_CF_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->flow_creates = (uint64_t)WQE_ATOMIC_GET64(&g_cf.flow_creates);
    out->flow_expires = (uint64_t)WQE_ATOMIC_GET64(&g_cf.flow_expires);
    out->packets = (uint64_t)WQE_ATOMIC_GET64(&g_cf.packets);
    out->bytes = (uint64_t)WQE_ATOMIC_GET64(&g_cf.bytes);
    out->parent_child_registered = (uint64_t)WQE_ATOMIC_GET64(
                                     &g_cf.parent_registered);
    out->parent_child_hits = (uint64_t)WQE_ATOMIC_GET64(&g_cf.parent_hits);
    out->timing_corr_registered = (uint64_t)WQE_ATOMIC_GET64(
                                    &g_cf.corr_registered);
    out->host_evictions = (uint64_t)WQE_ATOMIC_GET64(&g_cf.host_evictions);
    out->subnet_evictions = (uint64_t)WQE_ATOMIC_GET64(&g_cf.subnet_evictions);
    out->domain_evictions = (uint64_t)WQE_ATOMIC_GET64(&g_cf.domain_evictions);

    out->hosts_live = (uint32_t)InterlockedCompareExchange(
                        &g_cf.hosts_live, 0, 0);
    out->hosts_peak = (uint32_t)InterlockedCompareExchange(
                        &g_cf.hosts_peak, 0, 0);
    out->subnets_live = (uint32_t)InterlockedCompareExchange(
                          &g_cf.subnets_live, 0, 0);
    out->domains_live = (uint32_t)InterlockedCompareExchange(
                          &g_cf.domains_live, 0, 0);
    out->asns_live = (uint32_t)InterlockedCompareExchange(
                       &g_cf.asns_live, 0, 0);
    out->parents_live = (uint32_t)InterlockedCompareExchange(
                          &g_cf.parents_live, 0, 0);
}

VOID WqeCfResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_cf.flow_creates, 0);
    WQE_ATOMIC_SET64(&g_cf.flow_expires, 0);
    WQE_ATOMIC_SET64(&g_cf.packets, 0);
    WQE_ATOMIC_SET64(&g_cf.bytes, 0);
    WQE_ATOMIC_SET64(&g_cf.parent_registered, 0);
    WQE_ATOMIC_SET64(&g_cf.parent_hits, 0);
    WQE_ATOMIC_SET64(&g_cf.corr_registered, 0);
    WQE_ATOMIC_SET64(&g_cf.host_evictions, 0);
    WQE_ATOMIC_SET64(&g_cf.subnet_evictions, 0);
    WQE_ATOMIC_SET64(&g_cf.domain_evictions, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeCfDumpHost(const WQE_CF_HOST *h, WQE_LOG_LEVEL level) {
    if (!h) return;
    char ip_str[24];
    WqeFormatIp(h->src_ip, ip_str, sizeof(ip_str));

    WqeLog(level, "Host %s: flows=%u peak=%u bps_in=%u bps_out=%u "
            "bytes_in=%llu bytes_out=%llu flags=0x%X cls=%s",
            ip_str, h->flow_count, h->flow_count_peak,
            h->bps_in, h->bps_out,
            (unsigned long long)h->bytes_in,
            (unsigned long long)h->bytes_out,
            h->flags, WqeClassName(h->cls_hint));
}

VOID WqeCfDumpTopHosts(WQE_LOG_LEVEL level, uint32_t top_n) {
    WQE_CF_HOST_SNAPSHOT top[64];
    uint32_t n;

    if (top_n > 64) top_n = 64;
    n = WqeCfTopHostsByBandwidth(top, top_n);

    WqeLog(level, "Top %u hosts by bandwidth:", n);
    for (uint32_t i = 0; i < n; i++) {
        char ip_str[24];
        WqeFormatIp(top[i].src_ip, ip_str, sizeof(ip_str));
        WqeLog(level, "  [%u] %s  bps=%u/%u  flows=%u  cls=%s",
                i, ip_str, top[i].bps_in, top[i].bps_out,
                top[i].flow_count, WqeClassName(top[i].cls_hint));
    }
}

VOID WqeCfDumpTopDomains(WQE_LOG_LEVEL level, uint32_t top_n) {
    WQE_CF_DOMAIN top[64];
    uint32_t n;

    if (top_n > 64) top_n = 64;
    n = WqeCfTopDomains(top, top_n);

    WqeLog(level, "Top %u domains by bytes:", n);
    for (uint32_t i = 0; i < n; i++) {
        WqeLog(level, "  [%u] %s  bytes=%llu  flows=%u  cat=%s",
                i, top[i].domain,
                (unsigned long long)(top[i].bytes_in + top[i].bytes_out),
                top[i].flow_count,
                WqeDpiCategoryName(top[i].category));
    }
}

WQE_STATUS WqeCfHostToJson(const WQE_CF_HOST_SNAPSHOT *h,
                             char *buf, uint32_t buf_sz)
{
    if (!h || !buf) return WQE_ERR_PARAM;

    char ip_str[24];
    WqeFormatIp(h->src_ip, ip_str, sizeof(ip_str));

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"ip\":\"%s\",\"flags\":%u,\"flows\":%u,\"flows_peak\":%u,"
        "\"bytes_in\":%llu,\"bytes_out\":%llu,"
        "\"bps_in\":%u,\"bps_out\":%u,"
        "\"pps_in\":%u,\"pps_out\":%u,"
        "\"newflow_rate\":%u,\"churn\":%u,"
        "\"cls_hint\":\"%s\"}",
        ip_str, h->flags, h->flow_count, h->flow_count_peak,
        (unsigned long long)h->bytes_in,
        (unsigned long long)h->bytes_out,
        h->bps_in, h->bps_out, h->pps_in, h->pps_out,
        h->newflow_rate, h->churn,
        WqeClassName(h->cls_hint));

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeCfStatsToJson(char *buf, uint32_t buf_sz) {
    if (!buf) return WQE_ERR_PARAM;

    WQE_CF_STATS s;
    WqeCfGetStats(&s);

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"flow_creates\":%llu,\"flow_expires\":%llu,"
        "\"packets\":%llu,\"bytes\":%llu,"
        "\"hosts_live\":%u,\"hosts_peak\":%u,"
        "\"subnets_live\":%u,\"domains_live\":%u,"
        "\"asns_live\":%u,\"parents_live\":%u,"
        "\"parent_registered\":%llu,\"parent_hits\":%llu,"
        "\"host_evictions\":%llu}",
        (unsigned long long)s.flow_creates,
        (unsigned long long)s.flow_expires,
        (unsigned long long)s.packets,
        (unsigned long long)s.bytes,
        s.hosts_live, s.hosts_peak,
        s.subnets_live, s.domains_live,
        s.asns_live, s.parents_live,
        (unsigned long long)s.parent_child_registered,
        (unsigned long long)s.parent_child_hits,
        (unsigned long long)s.host_evictions);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}