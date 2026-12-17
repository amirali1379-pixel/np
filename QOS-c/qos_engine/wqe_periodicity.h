/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_periodicity.h
 *
 *  QoS Engine — Periodicity / tick-rate detection.
 *
 *  این فایل مسئول تشخیص الگوهای تکرارشونده در ترافیک است. برای بازی‌های
 *  real-time، سرور و کلاینت با فرکانس ثابت (tick rate) بسته می‌فرستند:
 *
 *      30 Hz   → interval ≈ 33.3 ms  (بازی‌های قدیمی / MMO)
 *      60 Hz   → interval ≈ 16.7 ms  (FPS مدرن: Dota2, CS2, Valorant)
 *      64 Hz   → interval ≈ 15.6 ms  (بعضی سرورهای Valve)
 *      128 Hz  → interval ≈  7.8 ms  (CS2 / Valorant high tick)
 *      144 Hz  → interval ≈  6.9 ms  (شبکه‌های high-refresh)
 *      256 Hz  → interval ≈  3.9 ms  (بازی‌های خاص / voice)
 *
 *  الگوریتم‌ها:
 *      1. Autocorrelation — تشخیص پیک تکرار
 *      2. FFT (radix-2، روی ۱۲۸ نمونه) — dominant frequency
 *      3. Spectral entropy — چقدر طیف متمرکز است
 *      4. Peak detection — چند پیک در طیف
 *      5. Jitter measurement — پراکندگی inter-arrival
 *      6. Dominant period estimation
 *
 *  کاربرد در QoS:
 *      - تمایز بازی از streaming / browsing
 *      - تمایز voice از bulk download
 *      - تشخیص tick rate برای fast-lane scheduling
 *
 *  Performance:
 *      - Push: O(1) — فقط ring buffer
 *      - Analyze: O(n log n) با FFT — on demand
 *      - Typical window: 128 samples ≈ 2-4 ثانیه در 60 Hz
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_PERIODICITY_H
#define WQE_PERIODICITY_H

#include "wqe_types.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* Ring buffer capacity — power of 2 for FFT */
#define WQE_PERIOD_WINDOW         128
#define WQE_PERIOD_WINDOW_LOG2    7        /* log2(128) */

/* FFT size */
#define WQE_PERIOD_FFT_SIZE       128
#define WQE_PERIOD_FFT_BINS       (WQE_PERIOD_FFT_SIZE / 2)

/* Max peaks to report */
#define WQE_PERIOD_MAX_PEAKS      8

/* Autocorrelation lag range to search */
#define WQE_PERIOD_MIN_LAG        2
#define WQE_PERIOD_MAX_LAG        64

/* Minimum samples before analyze returns meaningful result */
#define WQE_PERIOD_MIN_SAMPLES    16

/* Tick-rate detection tolerance */
#define WQE_TICK_TOLERANCE_PCT    15       /* ±15% to match known rate */

/* Known tick rates to match against */
#define WQE_TICK_COUNT            12
#define WQE_TICK_MAX_HZ           512

/* Periodicity confidence thresholds */
#define WQE_PERIOD_CONF_HIGH      0.70
#define WQE_PERIOD_CONF_MED       0.40
#define WQE_PERIOD_CONF_LOW       0.20

/* Spectral entropy normalization */
#define WQE_SPECTRAL_ENTROPY_MAX  1.0

/* Feature flags */
#define WQE_PERIOD_F_READY        (1u << 0)
#define WQE_PERIOD_F_PERIODIC     (1u << 1)
#define WQE_PERIOD_F_KNOWN_TICK   (1u << 2)
#define WQE_PERIOD_F_MULTIMODAL   (1u << 3)
#define WQE_PERIOD_F_LOW_JITTER   (1u << 4)
#define WQE_PERIOD_F_HIGH_JITTER  (1u << 5)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Known tick rates table
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_TICK_RATE_S {
    uint16_t  hz;              /* nominal tick rate */
    uint16_t  interval_x100;   /* interval in ms × 100 (1670 = 16.70 ms) */
    const char *label;         /* "30Hz", "60Hz", "128Hz", ... */
} WQE_TICK_RATE;

/*
 * Builtin tick rate table. Sorted ascending by hz.
 */
extern const WQE_TICK_RATE WQE_TICK_RATES[WQE_TICK_COUNT];

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Periodicity result
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PERIOD_RESULT_S {
    /* ─── Flags ─── */
    uint32_t  flags;                /* WQE_PERIOD_F_* */

    /* ─── Sample count ─── */
    uint32_t  samples;              /* how many samples were used */
    uint32_t  window_ms;            /* time span of samples */

    /* ─── Autocorrelation ─── */
    double    periodicity;          /* 0..1  peak autocorr value */
    uint32_t  dominant_lag;         /* lag in samples at the peak */
    double    dominant_period_ms;   /* computed from dominant_lag */

    /* ─── FFT / spectral ─── */
    double    dominant_hz;          /* dominant frequency */
    double    spectral_entropy;     /* 0..1 */
    double    spectral_flatness;    /* 0..1 (geometric / arithmetic mean) */

    /* ─── Peaks ─── */
    uint32_t  peak_count;
    double    peaks_hz[WQE_PERIOD_MAX_PEAKS];
    double    peaks_mag[WQE_PERIOD_MAX_PEAKS];

    /* ─── Tick-rate matching ─── */
    int       matched_tick_idx;     /* -1 = none */
    uint16_t  matched_tick_hz;
    double    matched_tick_error_pct;

    /* ─── Jitter ─── */
    double    interval_mean_ms;
    double    interval_stddev_ms;
    double    interval_cv;          /* coefficient of variation */

    /* ─── Confidence ─── */
    double    confidence;           /* 0..1 */
} WQE_PERIOD_RESULT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Opaque state
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Per-flow periodicity state. Holds:
 *   - ring buffer of inter-arrival times (ms)
 *   - ring buffer of absolute timestamps (for FFT)
 *   - EWMA of mean interval
 *   - FFT scratch buffers (pre-allocated)
 *   - cached last result
 *
 * Size ≈ 4 KB per flow (dominated by FFT scratch).
 * If memory becomes a concern, consider a shared FFT workspace pool.
 */
typedef struct WQE_PERIOD_STATE_S WQE_PERIOD_STATE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Public API — lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS        WqePeriodInit(void);
VOID              WqePeriodShutdown(void);

WQE_PERIOD_STATE *WqePeriodCreate(void);
VOID              WqePeriodDestroy(WQE_PERIOD_STATE *st);
VOID              WqePeriodReset(WQE_PERIOD_STATE *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Public API — feed + analyze
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Push a new packet timestamp.
 *   t_ms : absolute monotonic timestamp (from wqe_now_ms)
 *
 * O(1). Records inter-arrival time from previous push.
 *
 * Skip calls when direction is not the "forward" direction of interest.
 * Typically caller pushes only forward packets (client → server) to
 * avoid mixing request/response timing.
 */
VOID        WqePeriodPush(WQE_PERIOD_STATE *st, WQE_TIME_MS t_ms);

/*
 * Push with explicit direction (0=forward, 1=reverse).
 * Only forward samples are used by default.
 */
VOID        WqePeriodPushDir(WQE_PERIOD_STATE *st, WQE_TIME_MS t_ms,
                              int direction);

/*
 * Analyze current window and fill `out`.
 * O(n log n) — call on demand (e.g., once per second per flow).
 *
 * Returns WQE_OK on success.
 * Returns WQE_ERR_NOT_READY if fewer than WQE_PERIOD_MIN_SAMPLES.
 */
WQE_STATUS  WqePeriodAnalyze(const WQE_PERIOD_STATE *st,
                              WQE_PERIOD_RESULT *out);

/*
 * Fast check: is the flow periodic enough to be a game?
 * Returns 1 if periodicity >= threshold and confidence >= threshold.
 */
int         WqePeriodIsPeriodic(const WQE_PERIOD_STATE *st,
                                 double min_periodicity,
                                 double min_confidence);

/*
 * Return dominant tick rate in Hz, or 0 if none detected.
 */
double      WqePeriodDominantHz(const WQE_PERIOD_STATE *st);

/*
 * Return periodicity score 0..1 without full analysis
 * (uses cached result if fresh, else re-analyzes).
 */
double      WqePeriodScore(WQE_PERIOD_STATE *st);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Public API — configuration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Configure analysis parameters.
 *   window       : ring capacity (must be power of 2; 0 = default)
 *   min_lag      : minimum autocorrelation lag
 *   max_lag      : maximum autocorrelation lag
 *   min_samples  : before analyze returns valid
 *
 * Global (applies to all new states).
 */
WQE_STATUS  WqePeriodConfigure(uint32_t window, uint32_t min_lag,
                                uint32_t max_lag, uint32_t min_samples);

/*
 * Set the known tick rates table (replaces builtin).
 * Pass NULL to reset to builtin.
 * `count` must be <= WQE_TICK_COUNT.
 */
WQE_STATUS  WqePeriodSetTickRates(const WQE_TICK_RATE *rates,
                                   uint32_t count);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Public API — debug
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Dump result as human-readable text.
 */
VOID        WqePeriodDumpResult(const WQE_PERIOD_RESULT *r,
                                 WQE_LOG_LEVEL level,
                                 const char *prefix);

/*
 * Dump result as JSON (single line).
 */
WQE_STATUS  WqePeriodResultToJson(const WQE_PERIOD_RESULT *r,
                                   char *buf, uint32_t buf_sz);

/*
 * Dump raw ring buffer contents (intervals) — for debugging.
 */
VOID        WqePeriodDumpIntervals(const WQE_PERIOD_STATE *st,
                                    WQE_LOG_LEVEL level);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Public API — statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PERIOD_STATS_S {
    uint64_t  pushes;
    uint64_t  analyzes;
    uint64_t  matches_known_tick;
    uint64_t  ready_not_ready;
    uint64_t  fft_ops;
    uint32_t  states_live;
    uint32_t  states_peak;
} WQE_PERIOD_STATS;

VOID        WqePeriodGetStats(WQE_PERIOD_STATS *out);
VOID        WqePeriodResetStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Standalone algorithmic helpers
 *         (exposed for tests and cross-module use)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Autocorrelation at a given lag. Returns value in [-1, 1].
 *   x    : sample array
 *   n    : number of samples
 *   lag  : lag in samples
 *   mean : precomputed mean (pass NAN to compute internally)
 */
double   WqeAlgoAutocorr(const double *x, uint32_t n, uint32_t lag,
                          double mean);

/*
 * Find strongest autocorrelation peak in [min_lag, max_lag].
 * Returns lag (or 0 if none). *out_strength receives peak value.
 */
uint32_t WqeAlgoAutocorrPeak(const double *x, uint32_t n,
                              uint32_t min_lag, uint32_t max_lag,
                              double *out_strength);

/*
 * In-place radix-2 FFT.
 *   re, im : arrays of length n (must be power of 2)
 *   n      : size
 *
 * After call, re/im contain the DFT output. Magnitude = sqrt(re²+im²).
 */
VOID     WqeAlgoFftRadix2(double *re, double *im, uint32_t n);

/*
 * Compute magnitudes from FFT output.
 *   magnitude[i] = sqrt(re[i]² + im[i]²)
 * Only first n/2 bins are meaningful (Nyquist).
 */
VOID     WqeAlgoFftMagnitude(const double *re, const double *im,
                               double *out_mag, uint32_t n);

/*
 * Find top-K peaks in magnitude array (ignoring DC and very low bins).
 * Returns number of peaks found.
 */
uint32_t WqeAlgoFindPeaks(const double *mag, uint32_t bins,
                           uint32_t min_bin, uint32_t max_bin,
                           double min_rel_mag,
                           uint32_t *out_bin_idx, double *out_mag,
                           uint32_t max_peaks);

/*
 * Spectral entropy (Shannon) of a magnitude spectrum.
 * Returns 0..1 (0 = pure tone, 1 = white noise).
 */
double   WqeAlgoSpectralEntropy(const double *mag, uint32_t bins);

/*
 * Spectral flatness (Wiener entropy).
 * Geometric mean / arithmetic mean of power spectrum.
 * 0 = tonal, 1 = white noise.
 */
double   WqeAlgoSpectralFlatness(const double *mag, uint32_t bins);

/*
 * Compute the "dominant period" via autocorrelation.
 *   samples     : inter-arrival times in ms
 *   n           : count
 *   out_period  : dominant period in ms
 *   out_conf    : confidence 0..1
 */
WQE_STATUS WqeAlgoDominantPeriod(const double *samples, uint32_t n,
                                   double *out_period,
                                   double *out_conf);

/*
 * Match a measured interval against the known tick rates table.
 *   interval_ms  : observed interval
 *   tolerance_pct: e.g. 15 means ±15%
 *   out_hz       : matched rate (0 if no match)
 *   out_idx      : index in table (-1 if no match)
 *   out_error_pct: signed error
 *
 * Returns 1 on match, 0 on no match.
 */
int      WqeAlgoMatchTick(double interval_ms, uint32_t tolerance_pct,
                           uint16_t *out_hz, int *out_idx,
                           double *out_error_pct);

/*
 * Detect jitter from inter-arrival series.
 *   out_mean_ms   : mean interval
 *   out_stddev_ms : stddev
 *   out_cv        : coefficient of variation
 */
VOID     WqeAlgoJitter(const double *samples, uint32_t n,
                        double *out_mean_ms,
                        double *out_stddev_ms,
                        double *out_cv);

/*
 * Compute composite periodicity score.
 * Combines autocorr peak, spectral entropy, and CV.
 * Returns 0..1.
 */
double   WqeAlgoPeriodicityScore(double autocorr_peak,
                                   double spectral_entropy,
                                   double cv);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_period_is_ready(const WQE_PERIOD_RESULT *r) {
    return (r->flags & WQE_PERIOD_F_READY) != 0;
}

WQE_INLINE int wqe_period_is_known_tick(const WQE_PERIOD_RESULT *r) {
    return (r->flags & WQE_PERIOD_F_KNOWN_TICK) != 0;
}

WQE_INLINE int wqe_period_is_multimodal(const WQE_PERIOD_RESULT *r) {
    return (r->flags & WQE_PERIOD_F_MULTIMODAL) != 0;
}

WQE_INLINE int wqe_period_is_low_jitter(const WQE_PERIOD_RESULT *r) {
    return (r->flags & WQE_PERIOD_F_LOW_JITTER) != 0;
}

WQE_INLINE double wqe_period_confidence(const WQE_PERIOD_RESULT *r) {
    return r->confidence;
}

WQE_INLINE double wqe_period_hz(const WQE_PERIOD_RESULT *r) {
    return r->dominant_hz;
}

WQE_INLINE double wqe_period_ms(const WQE_PERIOD_RESULT *r) {
    return r->dominant_period_ms;
}

/*
 * Quick test for "game-like periodicity".
 * Uses both autocorr strength and matched-tick detection.
 */
WQE_INLINE int wqe_period_looks_like_game(const WQE_PERIOD_RESULT *r) {
    if (!(r->flags & WQE_PERIOD_F_READY)) return 0;
    if (r->confidence < WQE_PERIOD_CONF_MED) return 0;
    if (r->periodicity < 0.5) return 0;
    /* Game tick rates are in [20, 300] Hz typically */
    if (r->dominant_hz < 20.0 || r->dominant_hz > 300.0) return 0;
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Integration hooks with WQE_FLOW
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Attach a period state to a flow (called when flow is created).
 * WQE_FLOW.period_state points here.
 */
WQE_STATUS  WqePeriodAttachToFlow(WQE_FLOW *flow);

/*
 * Detach and destroy period state (called when flow expires).
 */
VOID        WqePeriodDetachFromFlow(WQE_FLOW *flow);

/*
 * Update period state from a packet — helper that handles direction
 * and only pushes forward packets.
 */
VOID        WqePeriodOnPacket(WQE_FLOW *flow, WQE_TIME_MS now_ms,
                               int is_outbound);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Built-in helper for classification features
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Combined convenience: returns feature-ready double values.
 * These are the implementations used by wqe_features.c when extracting
 * WQE_F_PERIODICITY / WQE_F_TICK_RATE / WQE_F_SPECTRAL_ENTROPY.
 */
double   WqePeriodFeaturePeriodicity(const WQE_FLOW *flow);
double   WqePeriodFeatureTickRate(const WQE_FLOW *flow);
double   WqePeriodFeatureSpectralEntropy(const WQE_FLOW *flow);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_periodicity.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_PERIODICITY_H */