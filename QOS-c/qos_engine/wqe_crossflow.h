/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_crossflow.h
 *
 *  QoS Engine — Cross-flow analysis.
 *
 *  این فایل مسئول تحلیل روابط بین flowهاست. برای تشخیص آپدیت‌های حجیم
 *  (که چند اتصال موازی باز می‌کنن) و برای fairness بین hostها حیاتی است.
 *
 *  قابلیت‌ها:
 *      1. Flow count per source host (IP)
 *      2. Flow count per /24 subnet
 *      3. Parallel streams to same destination
 *      4. Bandwidth per host (aggregate)
 *      5. Domain share (نسبت ترافیک یک دامنه به کل)
 *      6. ASN share
 *      7. New-flow rate (چند flow جدید در ثانیه)
 *      8. Flow churn rate
 *      9. Parent/child relation (DNS → connection)
 *     10. Cross-flow timing correlation
 *     11. Host behavior profile
 *
 *  معماری:
 *      - یک جدول host-indexed (key = src IP)
 *      - هر host چند شمارنده داره (flows, bytes, pps, bps)
 *      - aging بر اساس idle timeout
 *      - observation window: ۶۰ ثانیه rolling
 *
 *  نکته مهم:
 *      این ماژول هیچ تصمیمی نمی‌گیره. فقط داده تولید می‌کنه که
 *      classifier ازش استفاده می‌کنه (WQE_F_FLOW_COUNT_HOST,
 *      WQE_F_PARALLEL_STREAMS, WQE_F_BW_PER_HOST, ...).
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_CROSSFLOW_H
#define WQE_CROSSFLOW_H

#include "wqe_types.h"
#include "wqe_parser.h"
#include "wqe_flow.h"
#include "wqe_dpi.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* Host table size (power of 2) */
#define WQE_CF_MAX_HOSTS            4096
#define WQE_CF_HOST_HASH_SEED       0xDEADBEEFu

/* Subnet table size */
#define WQE_CF_MAX_SUBNETS          1024

/* Domain table size */
#define WQE_CF_MAX_DOMAINS          2048
#define WQE_CF_MAX_DOMAIN_LEN       128

/* ASN table size */
#define WQE_CF_MAX_ASNS             512

/* Per-host snapshot limits */
#define WQE_CF_MAX_HOST_FLOWS       64

/* Aging */
#define WQE_CF_HOST_IDLE_MS         30000   /* 30 s */
#define WQE_CF_SUBNET_IDLE_MS       60000
#define WQE_CF_DOMAIN_IDLE_MS       120000

/* New-flow rate window */
#define WQE_CF_NEWFLOW_WINDOW_MS    1000

/* Timing correlation window */
#define WQE_CF_CORR_WINDOW_MS       200

/* Parent/child link window (DNS → TCP/UDP) */
#define WQE_CF_PARENT_WINDOW_MS     5000

/* Churn threshold */
#define WQE_CF_CHURN_MIN_FLOWS      4

/* Flags */
#define WQE_CF_F_KNOWN_HOST         (1u << 0)
#define WQE_CF_F_HEAVY_HOST         (1u << 1)  /* > 1 Mbps */
#define WQE_CF_F_MULTI_STREAM       (1u << 2)  /* > 3 parallel streams */
#define WQE_CF_F_UPDATE_LIKE        (1u << 3)  /* heavy + many flows + TCP */
#define WQE_CF_F_GAME_LIKE          (1u << 4)  /* few flows + low bps */
#define WQE_CF_F_P2P_LIKE           (1u << 5)  /* many flows + high churn */
#define WQE_CF_F_STALE              (1u << 6)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Per-host entry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_HOST_S {
    /* ─── Identity ─── */
    uint32_t      src_ip;              /* host IP */
    uint32_t      hash;
    uint32_t      flags;               /* WQE_CF_F_* */
    int           in_use;

    /* ─── Counters ─── */
    uint32_t      flow_count;          /* currently active flows */
    uint32_t      flow_count_peak;
    uint32_t      flow_created;        /* total created (lifetime) */
    uint32_t      flow_expired;        /* total expired */

    /* ─── Aggregate bandwidth ─── */
    uint64_t      bytes_in;            /* total */
    uint64_t      bytes_out;
    uint32_t      pps_in;              /* 1 s window */
    uint32_t      pps_out;
    uint32_t      bps_in;
    uint32_t      bps_out;
    uint32_t      bps_in_peak;
    uint32_t      bps_out_peak;

    /* ─── New-flow rate ─── */
    uint32_t      newflow_count;       /* in current 1 s window */
    uint32_t      newflow_rate_peak;
    WQE_TIME_MS   newflow_window_start_ms;

    /* ─── Churn (flows created+expired per second) ─── */
    uint32_t      churn;

    /* ─── Timing ─── */
    WQE_TIME_MS   first_seen_ms;
    WQE_TIME_MS   last_seen_ms;
    WQE_TIME_MS   last_flow_create_ms;
    WQE_TIME_MS   last_flow_expire_ms;

    /* ─── Domain hints (optional) ─── */
    uint16_t      top_domain_id;       /* index in domain table */
    uint16_t      _pad;

    /* ─── Class guess based on cross-flow ─── */
    WQE_CLASS     cls_hint;
    uint8_t       _pad2[3];
} WQE_CF_HOST;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Per-subnet entry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_SUBNET_S {
    uint32_t      subnet;              /* /24 network */
    uint32_t      hash;
    int           in_use;
    uint32_t      host_count;          /* distinct hosts seen */
    uint32_t      flow_count;
    uint64_t      bytes_in;
    uint64_t      bytes_out;
    uint32_t      bps_in;
    uint32_t      bps_out;
    WQE_TIME_MS   last_seen_ms;
} WQE_CF_SUBNET;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Per-domain entry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_DOMAIN_S {
    char          domain[WQE_CF_MAX_DOMAIN_LEN];
    uint32_t      hash;
    int           in_use;
    uint32_t      flow_count;
    uint64_t      bytes_in;
    uint64_t      bytes_out;
    uint32_t      bps_in;
    uint32_t      bps_out;
    WQE_SNI_CATEGORY category;
    WQE_TIME_MS   first_seen_ms;
    WQE_TIME_MS   last_seen_ms;
} WQE_CF_DOMAIN;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Per-ASN entry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_ASN_S {
    uint32_t      asn;
    int           in_use;
    uint32_t      flow_count;
    uint64_t      bytes_in;
    uint64_t      bytes_out;
    uint32_t      bps_in;
    uint32_t      bps_out;
    WQE_TIME_MS   last_seen_ms;
} WQE_CF_ASN;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Parent/child relation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * وقتی یک DNS query resolve میشه و بعدش اتصال به IP باز میشه،
 * این رابطه ثبت میشه. برای تشخیص category دامنه‌ای که SNI نداره
 * (مثلاً HTTP plaintext) حیاتی است.
 */

typedef struct WQE_CF_PARENT_S {
    uint32_t      dns_flow_hash;       /* flow hash of DNS query */
    uint32_t      child_flow_hash;     /* flow hash of new connection */
    uint32_t      resolved_ip;
    WQE_TIME_MS   dns_time_ms;
    WQE_TIME_MS   child_time_ms;
    WQE_SNI_CATEGORY category;
} WQE_CF_PARENT;

#define WQE_CF_MAX_PARENTS          1024
#define WQE_CF_PARENT_RETENTION_MS  5000

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Timing correlation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Timing correlation between flows of the same host.
 * اگر چند flow با فاصله‌ی کمتر از WQE_CF_CORR_WINDOW_MS ایجاد میشن،
 * به احتمال زیاد parallel update streams هستند.
 */

typedef struct WQE_CF_CORR_S {
    uint32_t      host_ip;
    uint32_t      flow_hash_a;
    uint32_t      flow_hash_b;
    WQE_TIME_MS   time_a_ms;
    WQE_TIME_MS   time_b_ms;
    uint32_t      delta_ms;
} WQE_CF_CORR;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Host snapshot (for iteration)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_HOST_SNAPSHOT_S {
    uint32_t      src_ip;
    uint32_t      flags;
    uint32_t      flow_count;
    uint32_t      flow_count_peak;
    uint64_t      bytes_in;
    uint64_t      bytes_out;
    uint32_t      pps_in;
    uint32_t      pps_out;
    uint32_t      bps_in;
    uint32_t      bps_out;
    uint32_t      newflow_rate;
    uint32_t      churn;
    WQE_TIME_MS   first_seen_ms;
    WQE_TIME_MS   last_seen_ms;
    WQE_CLASS     cls_hint;
    uint8_t       _pad[3];
} WQE_CF_HOST_SNAPSHOT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeCrossflowInit(void);
VOID        WqeCrossflowShutdown(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Observation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Observe a new flow creation.
 *   tuple        : flow 5-tuple
 *   dpi          : optional DPI result (if SNI already known)
 *   now_ms       : current time
 *
 * ثبت رابطه، شمارش، و به‌روزرسانی new-flow rate.
 */
VOID        WqeCfOnFlowCreate(const WQE_TUPLE *tuple,
                                const WQE_DPI_RESULT *dpi,
                                WQE_TIME_MS now_ms);

/*
 * Observe a flow expiry.
 */
VOID        WqeCfOnFlowExpire(const WQE_TUPLE *tuple,
                                WQE_TIME_MS now_ms);

/*
 * Observe a packet within a known flow.
 * Used for aggregate bps/pps updates.
 *   tuple     : flow tuple
 *   pkt_len   : wire length
 *   is_outbound: direction
 *   now_ms    : time
 */
VOID        WqeCfOnPacket(const WQE_TUPLE *tuple, uint32_t pkt_len,
                            int is_outbound, WQE_TIME_MS now_ms);

/*
 * Register a parent/child relation (DNS → connection).
 *   dns_flow_hash : hash of DNS flow
 *   child_hash    : hash of new flow
 *   resolved_ip   : IP that DNS resolved to
 *   category      : category of the domain
 *   now_ms        : time
 */
VOID        WqeCfRegisterParentChild(uint32_t dns_flow_hash,
                                       uint32_t child_hash,
                                       uint32_t resolved_ip,
                                       WQE_SNI_CATEGORY category,
                                       WQE_TIME_MS now_ms);

/*
 * Lookup parent (DNS) of a child flow.
 * Returns category or WQE_SNI_UNKNOWN.
 */
WQE_SNI_CATEGORY WqeCfLookupParentCategory(uint32_t child_hash);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Queries (used by classifier context building)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Flow count for source host.
 */
uint32_t    WqeCfFlowCountHost(uint32_t src_ip);

/*
 * Flow count for source /24 subnet.
 */
uint32_t    WqeCfFlowCountSubnet(uint32_t src_ip);

/*
 * Parallel streams to a destination IP.
 */
uint32_t    WqeCfParallelStreamsTo(uint32_t dst_ip);

/*
 * Aggregated bandwidth (bps) for a host.
 */
uint32_t    WqeCfBandwidthHost(uint32_t src_ip);

/*
 * Aggregated bandwidth (bps) for a destination.
 */
uint32_t    WqeCfBandwidthDst(uint32_t dst_ip);

/*
 * New-flow rate for a host (flows per second).
 */
uint32_t    WqeCfNewFlowRate(uint32_t src_ip);

/*
 * Domain share (0..1) — fraction of total traffic for this domain.
 */
double      WqeCfDomainShare(const char *domain);

/*
 * ASN share (0..1) for a resolved IP.
 */
double      WqeCfAsnShare(uint32_t ip);

/*
 * Host class hint (from cross-flow analysis).
 */
WQE_CLASS   WqeCfHostClassHint(uint32_t src_ip);

/*
 * Fill a WQE_FEAT_CTX cross-flow fields.
 *   src_ip : source IP of the current flow
 *   dst_ip : destination IP
 *   sni    : optional SNI of the current flow
 *   ctx    : target context (cross-flow fields filled)
 */
VOID        WqeCfFillContext(uint32_t src_ip, uint32_t dst_ip,
                               const char *sni,
                               WQE_FEAT_CTX *ctx);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Tick / aging
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Periodic tick (call ~1 Hz).
 *   - Ages out idle hosts / subnets / domains
 *   - Recomputes rate windows
 *   - Recomputes churn
 *   - Reclassifies host hints
 */
VOID        WqeCfTick(WQE_TIME_MS now_ms);

/*
 * Force expire all idle entries.
 */
uint32_t    WqeCfExpire(WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Snapshot / enumerate
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t    WqeCfHostSnapshot(WQE_CF_HOST_SNAPSHOT *out, uint32_t max);

/*
 * Iterate hosts. Return non-zero from callback to stop.
 */
typedef int (*WQE_CF_HOST_ITER_FN)(const WQE_CF_HOST *h, void *user);
uint32_t    WqeCfHostIterate(WQE_CF_HOST_ITER_FN fn, void *user);

/*
 * Iterate domains. Return non-zero from callback to stop.
 */
typedef int (*WQE_CF_DOMAIN_ITER_FN)(const WQE_CF_DOMAIN *d, void *user);
uint32_t    WqeCfDomainIterate(WQE_CF_DOMAIN_ITER_FN fn, void *user);

/*
 * Top-N hosts by bandwidth. Fills up to max entries.
 */
uint32_t    WqeCfTopHostsByBandwidth(WQE_CF_HOST_SNAPSHOT *out,
                                       uint32_t max);

/*
 * Top-N domains by bytes.
 */
uint32_t    WqeCfTopDomains(WQE_CF_DOMAIN *out, uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Configuration
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_OPTS_S {
    uint32_t  max_hosts;
    uint32_t  max_subnets;
    uint32_t  max_domains;
    uint32_t  max_asns;

    uint32_t  host_idle_ms;
    uint32_t  subnet_idle_ms;
    uint32_t  domain_idle_ms;

    uint32_t  heavy_host_bps;      /* default: 1 Mbps */
    uint32_t  multi_stream_min;    /* default: 3 */

    int       enable_domain_share;
    int       enable_asn;
    int       enable_parent_child;
    int       enable_timing_corr;

    uint32_t  update_host_interval_ms; /* reclassify interval */
} WQE_CF_OPTS;

WQE_STATUS  WqeCfSetOpts(const WQE_CF_OPTS *opts);
WQE_STATUS  WqeCfGetOpts(WQE_CF_OPTS *out);
VOID        WqeCfResetOpts(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_CF_STATS_S {
    uint64_t  flow_creates;
    uint64_t  flow_expires;
    uint64_t  packets;
    uint64_t  bytes;
    uint64_t  parent_child_registered;
    uint64_t  parent_child_hits;
    uint64_t  timing_corr_registered;
    uint64_t  host_evictions;
    uint64_t  subnet_evictions;
    uint64_t  domain_evictions;

    uint32_t  hosts_live;
    uint32_t  hosts_peak;
    uint32_t  subnets_live;
    uint32_t  domains_live;
    uint32_t  asns_live;
    uint32_t  parents_live;
} WQE_CF_STATS;

VOID        WqeCfGetStats(WQE_CF_STATS *out);
VOID        WqeCfResetStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeCfDumpHost(const WQE_CF_HOST *h, WQE_LOG_LEVEL level);
VOID        WqeCfDumpTopHosts(WQE_LOG_LEVEL level, uint32_t top_n);
VOID        WqeCfDumpTopDomains(WQE_LOG_LEVEL level, uint32_t top_n);

WQE_STATUS  WqeCfHostToJson(const WQE_CF_HOST_SNAPSHOT *h,
                              char *buf, uint32_t buf_sz);

WQE_STATUS  WqeCfStatsToJson(char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_cf_host_is_heavy(const WQE_CF_HOST *h) {
    return (h->flags & WQE_CF_F_HEAVY_HOST) != 0;
}

WQE_INLINE int wqe_cf_host_is_multi_stream(const WQE_CF_HOST *h) {
    return (h->flags & WQE_CF_F_MULTI_STREAM) != 0;
}

WQE_INLINE int wqe_cf_host_is_update_like(const WQE_CF_HOST *h) {
    return (h->flags & WQE_CF_F_UPDATE_LIKE) != 0;
}

WQE_INLINE int wqe_cf_host_is_game_like(const WQE_CF_HOST *h) {
    return (h->flags & WQE_CF_F_GAME_LIKE) != 0;
}

WQE_INLINE int wqe_cf_host_is_p2p_like(const WQE_CF_HOST *h) {
    return (h->flags & WQE_CF_F_P2P_LIKE) != 0;
}

WQE_INLINE uint32_t wqe_cf_host_total_bps(const WQE_CF_HOST *h) {
    return h->bps_in + h->bps_out;
}

WQE_INLINE uint64_t wqe_cf_host_total_bytes(const WQE_CF_HOST *h) {
    return h->bytes_in + h->bytes_out;
}

WQE_INLINE uint32_t wqe_cf_host_total_flows_seen(const WQE_CF_HOST *h) {
    return h->flow_created;
}

WQE_INLINE double wqe_cf_host_flow_churn_rate(const WQE_CF_HOST *h) {
    if (h->flow_count == 0) return 0.0;
    return (double)h->churn / (double)h->flow_count;
}

/*
 * Subnet /24 from an IP.
 */
WQE_INLINE uint32_t wqe_subnet24(uint32_t ip) {
    return ip & 0xFFFFFF00u;
}

WQE_INLINE uint32_t wqe_subnet16(uint32_t ip) {
    return ip & 0xFFFF0000u;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Global singleton accessors (for debug only)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Get read-only pointer to a host entry.
 * Returns NULL if not found.
 * Pointer valid until next WqeCfTick / WqeCfExpire.
 */
const WQE_CF_HOST *WqeCfGetHost(uint32_t src_ip);

/*
 * Get read-only pointer to a domain entry.
 */
const WQE_CF_DOMAIN *WqeCfGetDomain(const char *domain);

/*
 * Get read-only pointer to a subnet entry.
 */
const WQE_CF_SUBNET *WqeCfGetSubnet(uint32_t ip);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Host hint recomputation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Recompute WQE_CF_F_* flags and cls_hint for a host based on its
 * current counters. Called automatically on tick; exposed for tests.
 */
VOID        WqeCfRecomputeHostHint(WQE_CF_HOST *h);

/*
 * Classify a host as update_like / game_like / p2p_like / heavy.
 * Heuristics:
 *   update_like  : bps > heavy && flow_count >= multi_stream && TCP
 *   game_like    : flow_count small && bps < 500 kbps && low churn
 *   p2p_like     : flow_count large && new-flow rate high
 */
WQE_CLASS   WqeCfClassifyHost(const WQE_CF_HOST *h);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_crossflow.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_CROSSFLOW_H */