/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_features.h
 *
 *  QoS Engine — Feature extraction (109 signals).
 *
 *  این فایل قلب طبقه‌بندی است. مسئول:
 *
 *      1. نگهداری per-flow feature state (ring buffers, accumulators)
 *      2. Update با هر بسته (O(1) amortized)
 *      3. Extract بردار ۱۰۹-تایی feature از flow + packet + DPI + context
 *      4. نرمال‌سازی featureها به بازه‌های استاندارد
 *      5. Feature name lookup برای config و debug
 *      6. Category grouping (single / flow / multi / dpi / ctx / ml)
 *
 *  دسته‌بندی ۱۰۹ feature (طبق WQE_FEATURE_IDX در wqe_types.h):
 *
 *      Single-packet (0..31)   — 32 features (از یک بسته)
 *      Flow aggregate (32..69) — 38 features (از flow تا این لحظه)
 *      Multi-flow (70..81)     — 12 features (نیاز به cross-flow context)
 *      DPI (82..91)            — 10 features (از wqe_dpi)
 *      Context (92..99)        — 8 features (line / time / history)
 *      ML (100..108)           — 9 features (از مدل‌های ML)
 *
 *  Feature extraction state per flow includes:
 *      - ring buffer of inter-arrival times
 *      - ring buffer of packet sizes
 *      - EWMA of pps / bps
 *      - burst accumulator
 *      - periodicity handles
 *      - idle period counter
 *      - last N sequence numbers for OOO detection
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_FEATURES_H
#define WQE_FEATURES_H

#include "wqe_types.h"
#include "wqe_parser.h"
#include "wqe_flow.h"
#include "wqe_dpi.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* Feature state ring sizes */
#define WQE_FEAT_INTERVAL_RING   64     /* inter-arrival samples */
#define WQE_FEAT_SIZE_RING       64     /* packet-size samples */
#define WQE_FEAT_SEQ_RING        32     /* sequence numbers for OOO */
#define WQE_FEAT_BURST_WINDOW    32     /* packets per burst window */
#define WQE_FEAT_IDLE_MIN_MS     200    /* min idle gap to count */
#define WQE_FEAT_RATE_EWMA_ALPHA 0.15
#define WQE_FEAT_PEAK_DECAY      0.95   /* per second */

/* Normalization ranges (used to map raw → 0..1) */
#define WQE_NORM_PPS_MAX         2000.0
#define WQE_NORM_BPS_MAX         100000000.0   /* 100 Mbps */
#define WQE_NORM_RTT_MAX         500.0
#define WQE_NORM_JITTER_MAX      100.0
#define WQE_NORM_INTERVAL_MAX    500.0
#define WQE_NORM_DURATION_MAX    3600.0        /* 1 hour in seconds */
#define WQE_NORM_SIZE_MAX        1500.0
#define WQE_NORM_FLOWCOUNT_MAX   256.0

/* Feature flags (per-feature metadata) */
#define WQE_FF_HAS_NAN           (1u << 0)   /* may return NaN */
#define WQE_FF_NEEDS_FLOW        (1u << 1)   /* requires flow aggregate */
#define WQE_FF_NEEDS_CROSSFLOW   (1u << 2)   /* requires cross-flow ctx */
#define WQE_FF_NEEDS_DPI         (1u << 3)   /* requires DPI probe */
#define WQE_FF_NEEDS_ML          (1u << 4)   /* requires ML model */
#define WQE_FF_EXPENSIVE         (1u << 5)   /* O(n) or heavy */
#define WQE_FF_BINARY            (1u << 6)   /* 0 or 1 */
#define WQE_FF_RATIO             (1u << 7)   /* 0..1 ratio */
#define WQE_FF_CATEGORICAL       (1u << 8)   /* discrete category */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Feature vector
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Fixed-size numeric vector. Values are doubles (raw, not normalized).
 * The feature mask says which indices are valid.
 *
 * Typical access pattern:
 *   WQE_FEATURE_VEC v;
 *   WqeFeatExtract(state, flow, parsed, dpi, ctx, &v);
 *   double pps = WqeFeatGet(&v, WQE_F_PPS);
 */

typedef struct WQE_FEATURE_VEC_S {
    double   v[WQE_FEATURE_VEC_SIZE];
    uint32_t valid_mask[WQE_FEATURE_MASK_WORDS];   /* bit per feature */
    uint32_t computed_at_ms;                       /* for staleness */
    uint32_t version;                              /* increment on reshape */
} WQE_FEATURE_VEC;

/* Feature vector version — bump if layout changes */
#define WQE_FEATURE_VEC_VERSION  1

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Feature extraction context
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Context passed to WqeFeatExtract. Fields that aren't available
 * (e.g., line info when not multi-WAN) should be set to safe defaults.
 */

typedef struct WQE_FEAT_CTX_S {
    /* ─── Line / multi-WAN ─── */
    uint32_t     line_id;             /* current ingress/egress line */
    int          line_congested;      /* 0/1 */
    uint32_t     line_rtt_ms;         /* smoothed line RTT */
    uint32_t     line_util_pct;       /* 0..100 */

    /* ─── System-wide ─── */
    uint64_t     total_bps;           /* aggregate through system */
    uint64_t     headroom_bps;        /* available bandwidth */

    /* ─── Time ─── */
    uint32_t     time_of_day;         /* 0..86399 seconds */
    uint32_t     day_of_week;         /* 0..6 */

    /* ─── Cross-flow (from wqe_crossflow.c) ─── */
    uint32_t     flow_count_host;     /* flows for same src IP */
    uint32_t     flow_count_subnet;
    uint32_t     parallel_streams;    /* to same dst */
    uint64_t     bw_per_host;         /* bps for same src IP */
    double       domain_share;        /* 0..1 */
    double       asn_share;           /* 0..1 */

    /* ─── Historical ─── */
    WQE_CLASS    history_class;       /* last classified class */
    uint16_t     history_confidence;  /* 0..1000 */

    /* ─── DPI hints ─── */
    const char  *sni;                 /* shortcut if already known */
    const char  *dns_qname;
		
} WQE_FEAT_CTX;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Feature extraction state (per-flow, opaque)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Opaque state created for each flow. Contains ring buffers and
 * accumulators. Owned by wqe_features.c; pointer stored in WQE_FLOW.
 *
 * Lifecycle:
 *   - Created by WqeFeatStateCreate when flow is created
 *   - Destroyed by WqeFeatStateDestroy when flow expires
 *   - Reset by WqeFeatStateReset if flow is reclassified
 */

typedef struct WQE_FEAT_STATE_S WQE_FEAT_STATE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Public API — lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeFeaturesInit(void);
VOID        WqeFeaturesShutdown(void);

/* Create/destroy per-flow state. */
WQE_FEAT_STATE *WqeFeatStateCreate(void);
VOID            WqeFeatStateDestroy(WQE_FEAT_STATE *st);
VOID            WqeFeatStateReset(WQE_FEAT_STATE *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Public API — update + extract
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Update feature state on every packet. O(1) amortized.
 *
 *   st          : per-flow feature state (non-NULL)
 *   flow        : owning flow (for cross-reference)
 *   p           : parsed packet
 *   dpi         : optional DPI result (NULL if not probed yet)
 *   pkt_len     : wire length
 *   is_outbound : direction flag
 *   now_ms      : monotonic timestamp
 *
 * This is where ring buffers get pushed, accumulators updated, and
 * cheap features (size, interval, entropy) are computed.
 */
VOID        WqeFeatUpdate(WQE_FEAT_STATE *st, WQE_FLOW *flow,
                           const WQE_PARSED *p,
                           const WQE_DPI_RESULT *dpi,
                           uint32_t pkt_len, int is_outbound,
                           WQE_TIME_MS now_ms);

/*
 * Extract the full feature vector.
 *
 * Called by the classifier on demand (not every packet). Expensive
 * features (FFT, Hurst, ML) are computed here.
 *
 *   st     : per-flow state
 *   flow   : flow for aggregate features
 *   p      : current packet (may be NULL for pure-flow extraction)
 *   dpi    : DPI result (may be NULL)
 *   ctx    : context (line, time, cross-flow) — may be NULL
 *   out    : filled feature vector
 *
 * Returns WQE_OK, or WQE_ERR_NOT_READY if min_samples not met.
 */
WQE_STATUS  WqeFeatExtract(WQE_FEAT_STATE *st, WQE_FLOW *flow,
                            const WQE_PARSED *p,
                            const WQE_DPI_RESULT *dpi,
                            const WQE_FEAT_CTX *ctx,
                            WQE_FEATURE_VEC *out);

/*
 * Extract only a single feature (fast path for rule matching).
 * Returns NaN if feature not computable.
 */
double      WqeFeatSingle(WQE_FEAT_STATE *st, WQE_FLOW *flow,
                           uint32_t feat_idx,
                           const WQE_PARSED *p,
                           const WQE_DPI_RESULT *dpi,
                           const WQE_FEAT_CTX *ctx);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Public API — vector accessors
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE double WqeFeatGet(const WQE_FEATURE_VEC *v, uint32_t idx) {
    if (idx >= WQE_FEATURE_VEC_SIZE) return 0.0;
    if (!(v->valid_mask[idx >> 5] & (1u << (idx & 31)))) return 0.0;
    return v->v[idx];
}

WQE_INLINE int WqeFeatValid(const WQE_FEATURE_VEC *v, uint32_t idx) {
    if (idx >= WQE_FEATURE_VEC_SIZE) return 0;
    return (v->valid_mask[idx >> 5] >> (idx & 31)) & 1;
}

WQE_INLINE void WqeFeatSet(WQE_FEATURE_VEC *v, uint32_t idx, double val) {
    if (idx >= WQE_FEATURE_VEC_SIZE) return;
    v->v[idx] = val;
    v->valid_mask[idx >> 5] |= (1u << (idx & 31));
}

WQE_INLINE void WqeFeatClear(WQE_FEATURE_VEC *v, uint32_t idx) {
    if (idx >= WQE_FEATURE_VEC_SIZE) return;
    v->v[idx] = 0.0;
    v->valid_mask[idx >> 5] &= ~(1u << (idx & 31));
}

WQE_INLINE void WqeFeatReset(WQE_FEATURE_VEC *v) {
    memset(v, 0, sizeof(*v));
    v->version = WQE_FEATURE_VEC_VERSION;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Public API — normalization
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Normalize feature to [0, 1] using feature-specific range.
 * Returns NaN for features that cannot be normalized (categorical).
 *
 * Uses feature table metadata (lo, hi, log_scale).
 */
double      WqeFeatNormalize(uint32_t feat_idx, double raw);

/*
 * Denormalize [0, 1] back to raw using same range.
 */
double      WqeFeatDenormalize(uint32_t feat_idx, double norm);

/*
 * Normalize entire vector in place.
 */
VOID        WqeFeatNormalizeVec(WQE_FEATURE_VEC *v);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Public API — metadata
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Feature metadata. Used by config loader, debug, and scoring.
 */
typedef struct WQE_FEAT_META_S {
    uint32_t      idx;
    const char   *name;             /* "pps", "rtt", "bimodality" */
    const char   *description;      /* short English description */
    const char   *unit;             /* "pps", "ms", "bytes", "ratio" */
    uint32_t      flags;            /* WQE_FF_* */
    double        lo;               /* for normalization */
    double        hi;
    int           log_scale;        /* log10-based normalization */
    WQE_CLASS     default_weight;   /* which classes it strongly hints */
} WQE_FEAT_META;

/*
 * Get metadata for a feature index.
 * Returns NULL if idx out of range.
 */
const WQE_FEAT_META *WqeFeatMeta(uint32_t feat_idx);

/*
 * Get feature name string. Never returns NULL.
 */
const char  *WqeFeatName(uint32_t feat_idx);

/*
 * Lookup feature index by name. Returns -1 if not found.
 */
int          WqeFeatByName(const char *name);

/*
 * Feature category.
 */
typedef enum {
    WQE_FCAT_SINGLE   = 0,
    WQE_FCAT_FLOW     = 1,
    WQE_FCAT_CROSSFLOW= 2,
    WQE_FCAT_DPI      = 3,
    WQE_FCAT_CTX      = 4,
    WQE_FCAT_ML       = 5,
    WQE_FCAT_UNKNOWN  = -1,
} WQE_FEAT_CATEGORY;

WQE_FEAT_CATEGORY WqeFeatCategory(uint32_t feat_idx);

/*
 * Iterate over all features in a category.
 * Pass prev_idx = -1 to start. Returns -1 when done.
 */
int          WqeFeatNextInCategory(WQE_FEAT_CATEGORY cat, int prev_idx);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Public API — statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_FEAT_STATS_S {
    uint64_t  updates;              /* total WqeFeatUpdate calls */
    uint64_t  extracts;             /* total WqeFeatExtract calls */
    uint64_t  single_calls;         /* total WqeFeatSingle calls */
    uint64_t  state_creates;
    uint64_t  state_destroys;
    uint64_t  expensive_extracts;   /* extracts that ran FFT/Hurst */
    uint64_t  nan_returns;          /* features returning NaN */
    uint64_t  not_ready;            /* extract returned NOT_READY */
    uint32_t  states_live;          /* current live states */
    uint32_t  states_peak;
} WQE_FEAT_STATS;

VOID        WqeFeaturesGetStats(WQE_FEAT_STATS *out);
VOID        WqeFeaturesResetStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Public API — debugging
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Print feature vector as human-readable table.
 */
VOID        WqeFeatDump(const WQE_FEATURE_VEC *v, WQE_LOG_LEVEL level,
                         const char *prefix);

/*
 * Serialize feature vector as JSON (single line).
 */
WQE_STATUS  WqeFeatToJson(const WQE_FEATURE_VEC *v, char *buf,
                           uint32_t buf_sz);

/*
 * Serialize feature vector as compact CSV row.
 */
WQE_STATUS  WqeFeatToCsv(const WQE_FEATURE_VEC *v, char *buf,
                          uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Public API — direct per-feature extractors
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Direct accessors — bypass WqeFeatSingle for hot features.
 * Caller must pass correct state.
 */

/* Single-packet */
double   WqeFeatSize(const WQE_PARSED *p, uint32_t pkt_len);
double   WqeFeatProto(const WQE_PARSED *p);
double   WqeFeatSrcPort(const WQE_PARSED *p);
double   WqeFeatDstPort(const WQE_PARSED *p);
double   WqeFeatTtl(const WQE_PARSED *p);
double   WqeFeatTos(const WQE_PARSED *p);
double   WqeFeatEcn(const WQE_PARSED *p);
double   WqeFeatTcpFlags(const WQE_PARSED *p);
double   WqeFeatTcpWin(const WQE_PARSED *p);
double   WqeFeatTcpHlen(const WQE_PARSED *p);
double   WqeFeatUdpLen(const WQE_PARSED *p);
double   WqeFeatEntropy(const WQE_PARSED *p, const uint8_t *pkt);

/* Flow-aggregate (needs flow + state) */
double   WqeFeatPps(const WQE_FLOW *f);
double   WqeFeatBps(const WQE_FLOW *f);
double   WqeFeatRtt(const WQE_FLOW *f);
double   WqeFeatRttVar(const WQE_FLOW *f);
double   WqeFeatRetrans(const WQE_FLOW *f);
double   WqeFeatOoo(const WQE_FLOW *f);
double   WqeFeatSymmetry(const WQE_FLOW *f);
double   WqeFeatUlDlRatio(const WQE_FLOW *f);
double   WqeFeatFlowDuration(const WQE_FLOW *f, WQE_TIME_MS now);
double   WqeFeatBytesIo(const WQE_FLOW *f);
double   WqeFeatPktCount(const WQE_FLOW *f);

/* Ring-buffer based (needs state) */
double   WqeFeatIntervalMean(const WQE_FEAT_STATE *st);
double   WqeFeatIntervalVar(const WQE_FEAT_STATE *st);
double   WqeFeatPktSizeMean(const WQE_FEAT_STATE *st);
double   WqeFeatPktSizeStd(const WQE_FEAT_STATE *st);
double   WqeFeatPktSizeEntropy(const WQE_FEAT_STATE *st);
double   WqeFeatBurstLen(const WQE_FEAT_STATE *st);
double   WqeFeatBurstGap(const WQE_FEAT_STATE *st);
double   WqeFeatIdlePeriods(const WQE_FEAT_STATE *st);
double   WqeFeatRateStability(const WQE_FLOW *f);
double   WqeFeatBimodality(const WQE_FEAT_STATE *st);
double   WqeFeatPeakAvg(const WQE_FLOW *f);

/* Periodicity (needs period state — see wqe_periodicity.h) */
double   WqeFeatPeriodicity(const WQE_FLOW *f);
double   WqeFeatTickRate(const WQE_FLOW *f);

/* DPI-based */
double   WqeFeatSniCategory(const WQE_DPI_RESULT *dpi);
double   WqeFeatTlsVersion(const WQE_DPI_RESULT *dpi);
double   WqeFeatQuicVersion(const WQE_DPI_RESULT *dpi);
double   WqeFeatHttpMethod(const WQE_DPI_RESULT *dpi);
double   WqeFeatDnsQtype(const WQE_DPI_RESULT *dpi);

/* Context-based */
double   WqeFeatLineId(const WQE_FEAT_CTX *ctx);
double   WqeFeatLineCongested(const WQE_FEAT_CTX *ctx);
double   WqeFeatLineRtt(const WQE_FEAT_CTX *ctx);
double   WqeFeatTotalBw(const WQE_FEAT_CTX *ctx);
double   WqeFeatHeadroom(const WQE_FEAT_CTX *ctx);
double   WqeFeatTimeOfDay(const WQE_FEAT_CTX *ctx);
double   WqeFeatDayOfWeek(const WQE_FEAT_CTX *ctx);
double   WqeFeatFlowCountHost(const WQE_FEAT_CTX *ctx);
double   WqeFeatParallelStreams(const WQE_FEAT_CTX *ctx);
double   WqeFeatHistoryClass(const WQE_FEAT_CTX *ctx);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Internal helpers exposed for tests
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Compute Shannon entropy of a byte buffer.
 * Public alias of WqeEntropy from wqe_util.h with additional caching.
 */
double   WqeFeatComputeEntropy(const uint8_t *data, uint32_t len);

/*
 * Compute Hurst exponent from ring buffer (R/S analysis).
 * Returns NaN if not enough samples.
 */
double   WqeFeatComputeHurst(const double *samples, uint32_t n);

/*
 * Compute fractal dimension estimate (Higuchi).
 */
double   WqeFeatComputeFractal(const double *samples, uint32_t n);

/*
 * Compute spectral entropy via simple DFT on samples.
 */
double   WqeFeatComputeSpectralEntropy(const double *samples,
                                        uint32_t n);

/*
 * Compute OOO (out-of-order) count from sequence numbers.
 */
uint32_t WqeFeatComputeOoo(const uint32_t *seqs, uint32_t n);

/*
 * Compute retransmission count from sequence numbers.
 */
uint32_t WqeFeatComputeRetrans(const uint32_t *seqs, uint32_t n);

/*
 * Compute peak/avg ratio from a sample window.
 */
double   WqeFeatComputePeakAvg(const double *samples, uint32_t n);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Inline convenience accessors
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE double wqe_feat_or_zero(const WQE_FEATURE_VEC *v,
                                     uint32_t idx) {
    return WqeFeatGet(v, idx);
}

WQE_INLINE double wqe_feat_or(const WQE_FEATURE_VEC *v, uint32_t idx,
                                double fallback) {
    if (!WqeFeatValid(v, idx)) return fallback;
    return v->v[idx];
}

WQE_INLINE int wqe_feat_bool(const WQE_FEATURE_VEC *v, uint32_t idx) {
    return WqeFeatGet(v, idx) != 0.0 ? 1 : 0;
}

WQE_INLINE double wqe_feat_norm(const WQE_FEATURE_VEC *v, uint32_t idx) {
    if (!WqeFeatValid(v, idx)) return 0.0;
    return WqeFeatNormalize(idx, v->v[idx]);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Feature set presets
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Common feature-mask presets. Used as starting point for scoring profiles.
 * The classifier may override per-profile.
 */

/* Fast path — only cheap features, no cross-flow, no ML */
VOID        WqeFeatMaskFast(WQE_DETECT_MASK *m);

/* Balanced — all single + flow, no ML */
VOID        WqeFeatMaskBalanced(WQE_DETECT_MASK *m);

/* Full — everything including ML */
VOID        WqeFeatMaskFull(WQE_DETECT_MASK *m);

/* Game-optimized — features most useful for game detection */
VOID        WqeFeatMaskGame(WQE_DETECT_MASK *m);

/* Streaming — bulk detection */
VOID        WqeFeatMaskStream(WQE_DETECT_MASK *m);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_features.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_FEATURES_H */