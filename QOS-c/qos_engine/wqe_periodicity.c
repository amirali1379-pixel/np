/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_periodicity.c
 *
 *  QoS Engine — Periodicity / tick-rate detection implementation.
 *
 *  STANDALONE: وابسته به wqe_periodicity.h, wqe_flow.h, wqe_util.h,
 *              wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqePeriodCreate/Destroy: از flow lifecycle
 *      - WqePeriodPush: از hot path بعد از WqeFeatUpdate
 *      - WqePeriodAnalyze: از classifier
 *      - WqePeriodFeature*: از wqe_features.c
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_periodicity.h"
#include "wqe_flow.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Known tick rates
 * ═══════════════════════════════════════════════════════════════════════ */

const WQE_TICK_RATE WQE_TICK_RATES[WQE_TICK_COUNT] = {
    {  20,  5000, "20Hz"  },
    {  30,  3333, "30Hz"  },
    {  40,  2500, "40Hz"  },
    {  45,  2222, "45Hz"  },
    {  50,  2000, "50Hz"  },
    {  60,  1667, "60Hz"  },
    {  64,  1563, "64Hz"  },
    {  72,  1389, "72Hz"  },
    { 100,  1000, "100Hz" },
    { 120,   833, "120Hz" },
    { 128,   781, "128Hz" },
    { 144,   694, "144Hz" },
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct PERIOD_GLOBAL_S {
    volatile LONG     initialized;

    /* Config (global, overridable) */
    uint32_t          window;
    uint32_t          min_lag;
    uint32_t          max_lag;
    uint32_t          min_samples;

    /* Custom tick table (or NULL for builtin) */
    WQE_TICK_RATE    *tick_rates;
    uint32_t          tick_count;

    /* Stats */
    volatile LONG64   pushes;
    volatile LONG64   analyzes;
    volatile LONG64   matches_known_tick;
    volatile LONG64   ready_not_ready;
    volatile LONG64   fft_ops;
    volatile LONG     states_live;
    volatile LONG     states_peak;
} PERIOD_GLOBAL;

static PERIOD_GLOBAL g_period = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Period state structure
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Memory layout per flow:
 *   - intervals ring (double[128])
 *   - timestamps ring (double[128]) — for FFT
 *   - FFT scratch (re/im, each double[128])
 *   - cached result
 *   - counters
 *
 * Total ≈ 4 KB per state.
 */

struct WQE_PERIOD_STATE_S {
    /* ─── Intervals ring (ms) ─── */
    double     intervals[WQE_PERIOD_WINDOW];
    uint32_t   interval_head;
    uint32_t   interval_count;

    /* ─── Absolute timestamps ring (ms) ─── */
    double     timestamps[WQE_PERIOD_WINDOW];
    uint32_t   ts_head;
    uint32_t   ts_count;

    /* ─── FFT scratch ─── */
    double     fft_re[WQE_PERIOD_FFT_SIZE];
    double     fft_im[WQE_PERIOD_FFT_SIZE];
    double     fft_mag[WQE_PERIOD_FFT_BINS];

    /* ─── Cached result ─── */
    WQE_PERIOD_RESULT  cached;
    WQE_TIME_MS        cached_at_ms;
    uint32_t           cached_version;
    uint32_t           version;

    /* ─── Last seen ─── */
    WQE_TIME_MS        last_push_ms;
    uint32_t           last_direction;

    /* ─── Cumulative ─── */
    uint64_t           total_pushes;
    uint64_t           fwd_pushes;
} ;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePeriodInit(void) {
    if (InterlockedCompareExchange(&g_period.initialized, 0, 0)) {
        return WQE_OK;
    }
    memset(&g_period, 0, sizeof(g_period));
    g_period.window = WQE_PERIOD_WINDOW;
    g_period.min_lag = WQE_PERIOD_MIN_LAG;
    g_period.max_lag = WQE_PERIOD_MAX_LAG;
    g_period.min_samples = WQE_PERIOD_MIN_SAMPLES;
    g_period.tick_rates = NULL;
    g_period.tick_count = WQE_TICK_COUNT;
    InterlockedExchange(&g_period.initialized, 1);
    WqeLog(WQE_LOG_INFO, "Periodicity init (window=%u)",
            g_period.window);
    return WQE_OK;
}

VOID WqePeriodShutdown(void) {
    if (!InterlockedCompareExchange(&g_period.initialized, 0, 0)) return;
    if (g_period.tick_rates) {
        WqeFree(g_period.tick_rates);
        g_period.tick_rates = NULL;
    }
    InterlockedExchange(&g_period.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Periodicity shutdown");
}

WQE_PERIOD_STATE *WqePeriodCreate(void) {
    WQE_PERIOD_STATE *st = (WQE_PERIOD_STATE *)WqeAllocZero(
                             sizeof(WQE_PERIOD_STATE));
    if (!st) return NULL;

    WqePeriodReset(st);

    LONG live = InterlockedIncrement(&g_period.states_live);
    LONG peak = InterlockedCompareExchange(&g_period.states_peak, 0, 0);
    while (live > peak) {
        LONG prev = InterlockedCompareExchange(&g_period.states_peak,
                                                live, peak);
        if (prev == peak) break;
        peak = prev;
    }
    return st;
}

VOID WqePeriodDestroy(WQE_PERIOD_STATE *st) {
    if (!st) return;
    WqeFree(st);
    InterlockedDecrement(&g_period.states_live);
}

VOID WqePeriodReset(WQE_PERIOD_STATE *st) {
    if (!st) return;
    memset(st->intervals, 0, sizeof(st->intervals));
    memset(st->timestamps, 0, sizeof(st->timestamps));
    memset(st->fft_re, 0, sizeof(st->fft_re));
    memset(st->fft_im, 0, sizeof(st->fft_im));
    memset(st->fft_mag, 0, sizeof(st->fft_mag));
    memset(&st->cached, 0, sizeof(st->cached));

    st->interval_head = 0;
    st->interval_count = 0;
    st->ts_head = 0;
    st->ts_count = 0;
    st->cached_at_ms = 0;
    st->cached_version = 0;
    st->version = 0;
    st->last_push_ms = 0;
    st->last_direction = 0;
    st->total_pushes = 0;
    st->fwd_pushes = 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Push
 * ═══════════════════════════════════════════════════════════════════════ */

static void ring_push(double *buf, uint32_t cap, uint32_t *head,
                       uint32_t *count, double v)
{
    buf[*head] = v;
    *head = (*head + 1) % cap;
    if (*count < cap) (*count)++;
}

VOID WqePeriodPushDir(WQE_PERIOD_STATE *st, WQE_TIME_MS t_ms,
                       int direction)
{
    if (!st) return;

    InterlockedIncrement64(&g_period.pushes);
    st->total_pushes++;

    /* By default we only use forward direction (client → server) for
       tick rate estimation, since server responses may be aggregated. */
    if (direction != 0) {
        st->last_direction = (uint32_t)direction;
        return;
    }

    st->fwd_pushes++;

    /* ─── Compute interval from previous ─── */
    if (st->last_push_ms != 0 && t_ms > st->last_push_ms) {
        double interval = (double)(t_ms - st->last_push_ms);
        /* clamp reasonable bounds */
        if (interval > 0.0 && interval < 10000.0) {
            ring_push(st->intervals, WQE_PERIOD_WINDOW,
                       &st->interval_head, &st->interval_count,
                       interval);
        }
    }

    /* ─── Timestamps ring (for FFT) ─── */
    ring_push(st->timestamps, WQE_PERIOD_WINDOW,
               &st->ts_head, &st->ts_count, (double)t_ms);

    st->last_push_ms = t_ms;
    st->last_direction = 0;
    st->version++;
}

VOID WqePeriodPush(WQE_PERIOD_STATE *st, WQE_TIME_MS t_ms) {
    WqePeriodPushDir(st, t_ms, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Standalone algorithmic helpers
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeAlgoAutocorr(const double *x, uint32_t n, uint32_t lag,
                        double mean)
{
    double num = 0.0, den = 0.0;
    uint32_t i;

    if (!x || n < 2 || lag == 0 || lag >= n) return 0.0;

    if (mean != mean) {   /* NaN → compute */
        mean = 0.0;
        for (i = 0; i < n; i++) mean += x[i];
        mean /= (double)n;
    }

    for (i = 0; i < n; i++) {
        double d = x[i] - mean;
        den += d * d;
    }
    if (den < 1e-12) return 0.0;

    for (i = 0; i + lag < n; i++) {
        num += (x[i] - mean) * (x[i + lag] - mean);
    }
    return num / den;
}

uint32_t WqeAlgoAutocorrPeak(const double *x, uint32_t n,
                               uint32_t min_lag, uint32_t max_lag,
                               double *out_strength)
{
    uint32_t best_lag = 0;
    double best = 0.0;
    uint32_t lag;
    double mean = 0.0;

    if (!x || n < 4) return 0;
    if (max_lag >= n) max_lag = n - 1;
    if (min_lag < 1) min_lag = 1;

    for (uint32_t i = 0; i < n; i++) mean += x[i];
    mean /= (double)n;

    for (lag = min_lag; lag <= max_lag; lag++) {
        double c = WqeAlgoAutocorr(x, n, lag, mean);
        if (c > best) {
            best = c;
            best_lag = lag;
        }
    }
    if (out_strength) *out_strength = best;
    return best_lag;
}

/* ─── FFT ─── */

static void fft_bit_reverse(double *re, double *im, uint32_t n) {
    uint32_t i, j = 0;
    for (i = 1; i < n; i++) {
        uint32_t bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
}

VOID WqeAlgoFftRadix2(double *re, double *im, uint32_t n)
{
    uint32_t len;

    if (!re || !im || n < 2) return;
    if (!wqe_is_pow2(n)) return;

    fft_bit_reverse(re, im, n);

    for (len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * 3.14159265358979323846 / (double)len;
        double wlen_re = cos(ang);
        double wlen_im = sin(ang);
        uint32_t i;

        for (i = 0; i < n; i += len) {
            double w_re = 1.0, w_im = 0.0;
            uint32_t j;

            for (j = 0; j < len / 2; j++) {
                uint32_t a = i + j;
                uint32_t b = i + j + len / 2;

                double t_re = w_re * re[b] - w_im * im[b];
                double t_im = w_re * im[b] + w_im * re[b];

                re[b] = re[a] - t_re;
                im[b] = im[a] - t_im;
                re[a] += t_re;
                im[a] += t_im;

                /* rotate w */
                double nw_re = w_re * wlen_re - w_im * wlen_im;
                double nw_im = w_re * wlen_im + w_im * wlen_re;
                w_re = nw_re;
                w_im = nw_im;
            }
        }
    }

    InterlockedIncrement64(&g_period.fft_ops);
}

VOID WqeAlgoFftMagnitude(const double *re, const double *im,
                           double *out_mag, uint32_t n)
{
    uint32_t i;
    if (!re || !im || !out_mag) return;
    for (i = 0; i < n / 2; i++) {
        out_mag[i] = sqrt(re[i] * re[i] + im[i] * im[i]);
    }
}

uint32_t WqeAlgoFindPeaks(const double *mag, uint32_t bins,
                            uint32_t min_bin, uint32_t max_bin,
                            double min_rel_mag,
                            uint32_t *out_bin_idx, double *out_mag,
                            uint32_t max_peaks)
{
    uint32_t n_peaks = 0;
    uint32_t i;
    double max_val = 0.0;

    if (!mag || bins < 4 || !out_bin_idx || !out_mag || max_peaks == 0)
        return 0;
    if (min_bin < 1) min_bin = 1;
    if (max_bin >= bins) max_bin = bins - 1;

    for (i = 0; i < bins; i++) {
        if (mag[i] > max_val) max_val = mag[i];
    }
    if (max_val < 1e-12) return 0;

    double threshold = max_val * min_rel_mag;

    for (i = min_bin; i <= max_bin && n_peaks < max_peaks; i++) {
        /* local maximum */
        if (mag[i] >= threshold &&
            mag[i] >= mag[i - 1] &&
            (i + 1 >= bins || mag[i] >= mag[i + 1])) {
            out_bin_idx[n_peaks] = i;
            out_mag[n_peaks] = mag[i];
            n_peaks++;
        }
    }
    return n_peaks;
}

double WqeAlgoSpectralEntropy(const double *mag, uint32_t bins)
{
    double total = 0.0;
    double h = 0.0;
    uint32_t i;

    if (!mag || bins < 2) return 0.0;

    /* skip DC */
    for (i = 1; i < bins; i++) total += mag[i];
    if (total < 1e-9) return 0.0;

    for (i = 1; i < bins; i++) {
        double p = mag[i] / total;
        if (p > 1e-12) h -= p * log2(p);
    }

    double max_h = log2((double)(bins - 1));
    if (max_h < 1e-9) return 0.0;
    double norm = h / max_h;
    if (norm < 0.0) norm = 0.0;
    if (norm > 1.0) norm = 1.0;
    return norm;
}

double WqeAlgoSpectralFlatness(const double *mag, uint32_t bins)
{
    double log_sum = 0.0;
    double arith_sum = 0.0;
    uint32_t count = 0;
    uint32_t i;

    if (!mag || bins < 2) return 0.0;

    for (i = 1; i < bins; i++) {
        double v = mag[i];
        if (v < 1e-12) v = 1e-12;
        log_sum += log(v);
        arith_sum += v;
        count++;
    }
    if (count == 0 || arith_sum < 1e-12) return 0.0;

    double geo_mean = exp(log_sum / (double)count);
    double ari_mean = arith_sum / (double)count;
    if (ari_mean < 1e-12) return 0.0;
    double flat = geo_mean / ari_mean;
    if (flat < 0.0) flat = 0.0;
    if (flat > 1.0) flat = 1.0;
    return flat;
}

/* ─── Dominant period ─── */

WQE_STATUS WqeAlgoDominantPeriod(const double *samples, uint32_t n,
                                   double *out_period,
                                   double *out_conf)
{
    double strength = 0.0;
    uint32_t lag;

    if (!samples || !out_period || n < WQE_PERIOD_MIN_SAMPLES)
        return WQE_ERR_NOT_READY;

    lag = WqeAlgoAutocorrPeak(samples, n,
                               WQE_PERIOD_MIN_LAG,
                               WQE_PERIOD_MAX_LAG,
                               &strength);

    if (lag == 0 || strength < 0.2) {
        *out_period = 0.0;
        if (out_conf) *out_conf = 0.0;
        return WQE_ERR_NOTFOUND;
    }

    double mean_interval = WqeMean(samples, n);
    *out_period = (double)lag * mean_interval;
    if (out_conf) *out_conf = strength;
    return WQE_OK;
}

/* ─── Tick matching ─── */

int WqeAlgoMatchTick(double interval_ms, uint32_t tolerance_pct,
                      uint16_t *out_hz, int *out_idx,
                      double *out_error_pct)
{
    const WQE_TICK_RATE *table;
    uint32_t count, i;
    double best_err = 1e9;
    int best = -1;

    if (!out_hz) return 0;

    if (g_period.tick_rates && g_period.tick_count > 0) {
        table = g_period.tick_rates;
        count = g_period.tick_count;
    } else {
        table = WQE_TICK_RATES;
        count = WQE_TICK_COUNT;
    }

    if (interval_ms <= 0.0) return 0;

    for (i = 0; i < count; i++) {
        double nominal = (double)table[i].interval_x100 / 100.0;
        if (nominal <= 0.0) continue;
        double err_pct = (interval_ms - nominal) / nominal * 100.0;
        double abs_err = err_pct < 0 ? -err_pct : err_pct;
        if (abs_err <= (double)tolerance_pct && abs_err < best_err) {
            best_err = abs_err;
            best = (int)i;
        }
    }

    if (best < 0) {
        *out_hz = 0;
        if (out_idx) *out_idx = -1;
        if (out_error_pct) *out_error_pct = 0.0;
        return 0;
    }

    *out_hz = table[best].hz;
    if (out_idx) *out_idx = best;
    if (out_error_pct) {
        double nominal = (double)table[best].interval_x100 / 100.0;
        *out_error_pct = (interval_ms - nominal) / nominal * 100.0;
    }
    InterlockedIncrement64(&g_period.matches_known_tick);
    return 1;
}

/* ─── Jitter ─── */

VOID WqeAlgoJitter(const double *samples, uint32_t n,
                    double *out_mean_ms,
                    double *out_stddev_ms,
                    double *out_cv)
{
    if (!samples || n == 0) {
        if (out_mean_ms) *out_mean_ms = 0.0;
        if (out_stddev_ms) *out_stddev_ms = 0.0;
        if (out_cv) *out_cv = 0.0;
        return;
    }

    double m = WqeMean(samples, n);
    double sd = WqeStddev(samples, n, m);
    double cv = (m > 1e-9) ? (sd / m) : 0.0;

    if (out_mean_ms) *out_mean_ms = m;
    if (out_stddev_ms) *out_stddev_ms = sd;
    if (out_cv) *out_cv = cv;
}

/* ─── Composite score ─── */

double WqeAlgoPeriodicityScore(double autocorr_peak,
                                 double spectral_entropy,
                                 double cv)
{
    /* Combine three signals:
       - autocorr_peak: closer to 1 = more periodic
       - spectral_entropy: closer to 0 = more concentrated
       - cv: closer to 0 = less jitter
    */
    double ac = autocorr_peak;
    if (ac < 0.0) ac = 0.0;
    if (ac > 1.0) ac = 1.0;

    double se = 1.0 - spectral_entropy;
    if (se < 0.0) se = 0.0;
    if (se > 1.0) se = 1.0;

    double cvs = 1.0 - cv;
    if (cvs < 0.0) cvs = 0.0;
    if (cvs > 1.0) cvs = 1.0;

    /* Weighted: autocorr dominant, entropy secondary, cv tertiary */
    return 0.55 * ac + 0.30 * se + 0.15 * cvs;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Analyze
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePeriodAnalyze(const WQE_PERIOD_STATE *st,
                              WQE_PERIOD_RESULT *out)
{
    WQE_PERIOD_STATE *st_nc = (WQE_PERIOD_STATE *)st;
    double intervals[WQE_PERIOD_WINDOW];
    uint32_t n;

    if (!st || !out) return WQE_ERR_PARAM;
    memset(out, 0, sizeof(*out));

    InterlockedIncrement64(&g_period.analyzes);

    if (st->interval_count < WQE_PERIOD_MIN_SAMPLES) {
        InterlockedIncrement64(&g_period.ready_not_ready);
        return WQE_ERR_NOT_READY;
    }

    /* Copy intervals to linear buffer */
    n = st->interval_count;
    if (n > WQE_PERIOD_WINDOW) n = WQE_PERIOD_WINDOW;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (st->interval_head + WQE_PERIOD_WINDOW - n + i)
                     % WQE_PERIOD_WINDOW;
        intervals[i] = st->intervals[idx];
    }

    out->samples = n;

    /* ─── Window span in ms ─── */
    {
        double sum = 0.0;
        for (uint32_t i = 0; i < n; i++) sum += intervals[i];
        out->window_ms = (uint32_t)sum;
    }

    /* ─── Jitter ─── */
    {
        double mean, sd, cv;
        WqeAlgoJitter(intervals, n, &mean, &sd, &cv);
        out->interval_mean_ms = mean;
        out->interval_stddev_ms = sd;
        out->interval_cv = cv;

        if (cv < 0.15) out->flags |= WQE_PERIOD_F_LOW_JITTER;
        if (cv > 0.5)  out->flags |= WQE_PERIOD_F_HIGH_JITTER;
    }

    /* ─── Autocorrelation ─── */
    {
        double strength = 0.0;
        uint32_t lag = WqeAlgoAutocorrPeak(intervals, n,
                                             WQE_PERIOD_MIN_LAG,
                                             WQE_PERIOD_MAX_LAG,
                                             &strength);
        out->periodicity = strength;
        out->dominant_lag = lag;
        if (lag > 0) {
            out->dominant_period_ms = (double)lag
                                    * out->interval_mean_ms;
        }
    }

    /* ─── FFT ─── */
    {
        /* Zero-pad to FFT size */
        for (uint32_t i = 0; i < WQE_PERIOD_FFT_SIZE; i++) {
            if (i < n) {
                /* subtract mean to remove DC */
                st_nc->fft_re[i] = intervals[i] - out->interval_mean_ms;
            } else {
                st_nc->fft_re[i] = 0.0;
            }
            st_nc->fft_im[i] = 0.0;
        }

        WqeAlgoFftRadix2(st_nc->fft_re, st_nc->fft_im,
                          WQE_PERIOD_FFT_SIZE);
        WqeAlgoFftMagnitude(st_nc->fft_re, st_nc->fft_im,
                             st_nc->fft_mag, WQE_PERIOD_FFT_SIZE);

        /* Average interval determines sample rate */
        double avg_interval_ms = out->interval_mean_ms;
        if (avg_interval_ms < 0.01) avg_interval_ms = 0.01;
        double sample_rate_hz = 1000.0 / avg_interval_ms;

        /* Find dominant frequency (ignore bin 0) */
        double max_mag = 0.0;
        uint32_t max_bin = 0;
        for (uint32_t i = 1; i < WQE_PERIOD_FFT_BINS; i++) {
            if (st_nc->fft_mag[i] > max_mag) {
                max_mag = st_nc->fft_mag[i];
                max_bin = i;
            }
        }

        /* Convert bin → Hz */
        /* bin k represents frequency k * (sample_rate / N) */
        double freq_hz = (double)max_bin * sample_rate_hz
                       / (double)WQE_PERIOD_FFT_SIZE;
        out->dominant_hz = freq_hz;

        /* Spectral entropy */
        out->spectral_entropy = WqeAlgoSpectralEntropy(st_nc->fft_mag,
                                                         WQE_PERIOD_FFT_BINS);
        out->spectral_flatness = WqeAlgoSpectralFlatness(st_nc->fft_mag,
                                                          WQE_PERIOD_FFT_BINS);

        /* Find top-K peaks */
        uint32_t peak_bins[WQE_PERIOD_MAX_PEAKS];
        double   peak_mags[WQE_PERIOD_MAX_PEAKS];
        uint32_t np = WqeAlgoFindPeaks(st_nc->fft_mag,
                                         WQE_PERIOD_FFT_BINS,
                                         1, WQE_PERIOD_FFT_BINS - 1,
                                         0.3,
                                         peak_bins, peak_mags,
                                         WQE_PERIOD_MAX_PEAKS);
        out->peak_count = np;
        for (uint32_t i = 0; i < np; i++) {
            out->peaks_hz[i] = (double)peak_bins[i] * sample_rate_hz
                             / (double)WQE_PERIOD_FFT_SIZE;
            out->peaks_mag[i] = peak_mags[i];
        }
        if (np >= 2) out->flags |= WQE_PERIOD_F_MULTIMODAL;
    }

    /* ─── Tick-rate matching ─── */
    {
        uint16_t hz = 0;
        int idx = -1;
        double err = 0.0;
        if (WqeAlgoMatchTick(out->interval_mean_ms,
                              WQE_TICK_TOLERANCE_PCT,
                              &hz, &idx, &err)) {
            out->matched_tick_idx = idx;
            out->matched_tick_hz = hz;
            out->matched_tick_error_pct = err;
            out->flags |= WQE_PERIOD_F_KNOWN_TICK;
        } else {
            out->matched_tick_idx = -1;
        }
    }

    /* ─── Confidence ─── */
    out->confidence = WqeAlgoPeriodicityScore(out->periodicity,
                                                out->spectral_entropy,
                                                out->interval_cv);

    /* ─── Periodicity flag ─── */
    if (out->periodicity >= 0.5 && out->confidence >= 0.4) {
        out->flags |= WQE_PERIOD_F_PERIODIC;
    }

    out->flags |= WQE_PERIOD_F_READY;

    /* Cache */
    st_nc->cached = *out;
    st_nc->cached_at_ms = wqe_now_ms();
    st_nc->cached_version = st->version;

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Quick queries
 * ═══════════════════════════════════════════════════════════════════════ */

int WqePeriodIsPeriodic(const WQE_PERIOD_STATE *st,
                          double min_periodicity,
                          double min_confidence)
{
    WQE_PERIOD_RESULT r;
    if (!st) return 0;
    if (WqePeriodAnalyze(st, &r) != WQE_OK) return 0;
    return (r.periodicity >= min_periodicity &&
            r.confidence >= min_confidence) ? 1 : 0;
}

double WqePeriodDominantHz(const WQE_PERIOD_STATE *st) {
    WQE_PERIOD_RESULT r;
    if (!st) return 0.0;
    if (WqePeriodAnalyze(st, &r) != WQE_OK) return 0.0;
    return r.dominant_hz;
}

double WqePeriodScore(WQE_PERIOD_STATE *st) {
    if (!st) return 0.0;

    /* Use cached result if fresh (version unchanged) */
    if (st->cached_version == st->version &&
        st->cached.flags & WQE_PERIOD_F_READY) {
        return st->cached.confidence;
    }

    WQE_PERIOD_RESULT r;
    if (WqePeriodAnalyze(st, &r) != WQE_OK) return 0.0;
    return r.confidence;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Configuration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePeriodConfigure(uint32_t window, uint32_t min_lag,
                                uint32_t max_lag, uint32_t min_samples)
{
    if (window == 0) window = WQE_PERIOD_WINDOW;
    if (!wqe_is_pow2(window)) window = wqe_next_pow2(window);
    if (window > WQE_PERIOD_WINDOW) window = WQE_PERIOD_WINDOW;
    if (min_lag < 1) min_lag = WQE_PERIOD_MIN_LAG;
    if (max_lag == 0 || max_lag >= window / 2)
        max_lag = window / 2;
    if (min_samples == 0 || min_samples > window)
        min_samples = WQE_PERIOD_MIN_SAMPLES;

    g_period.window = window;
    g_period.min_lag = min_lag;
    g_period.max_lag = max_lag;
    g_period.min_samples = min_samples;

    WqeLog(WQE_LOG_INFO,
            "Periodicity config: window=%u lag=[%u,%u] min_samples=%u",
            window, min_lag, max_lag, min_samples);
    return WQE_OK;
}

WQE_STATUS WqePeriodSetTickRates(const WQE_TICK_RATE *rates,
                                   uint32_t count)
{
    if (rates && count > WQE_TICK_COUNT) return WQE_ERR_PARAM;

    if (g_period.tick_rates) {
        WqeFree(g_period.tick_rates);
        g_period.tick_rates = NULL;
    }

    if (!rates || count == 0) {
        g_period.tick_count = WQE_TICK_COUNT;
        return WQE_OK;
    }

    g_period.tick_rates = (WQE_TICK_RATE *)WqeAlloc(
                            count * sizeof(WQE_TICK_RATE));
    if (!g_period.tick_rates) return WQE_ERR_NOMEM;

    memcpy(g_period.tick_rates, rates, count * sizeof(WQE_TICK_RATE));
    g_period.tick_count = count;
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqePeriodDumpResult(const WQE_PERIOD_RESULT *r,
                          WQE_LOG_LEVEL level,
                          const char *prefix)
{
    if (!r) return;
    const char *p = prefix ? prefix : "";
    WqeLog(level, "%sPeriod result:", p);
    WqeLog(level, "%s  samples=%u window=%ums", p, r->samples, r->window_ms);
    WqeLog(level, "%s  periodicity=%.3f  lag=%u  period=%.2fms",
            p, r->periodicity, r->dominant_lag, r->dominant_period_ms);
    WqeLog(level, "%s  dominant_hz=%.2f  entropy=%.3f flatness=%.3f",
            p, r->dominant_hz, r->spectral_entropy, r->spectral_flatness);
    WqeLog(level, "%s  interval_mean=%.2fms stddev=%.2fms cv=%.3f",
            p, r->interval_mean_ms, r->interval_stddev_ms, r->interval_cv);
    WqeLog(level, "%s  confidence=%.3f  flags=0x%X",
            p, r->confidence, r->flags);
    if (r->flags & WQE_PERIOD_F_KNOWN_TICK) {
        WqeLog(level, "%s  matched_tick=%uHz  err=%.2f%%",
                p, r->matched_tick_hz, r->matched_tick_error_pct);
    }
    if (r->peak_count > 0) {
        WqeLog(level, "%s  peaks=%u:", p, r->peak_count);
        for (uint32_t i = 0; i < r->peak_count; i++) {
            WqeLog(level, "%s    peak[%u] = %.2f Hz (mag %.3f)",
                    p, i, r->peaks_hz[i], r->peaks_mag[i]);
        }
    }
}

WQE_STATUS WqePeriodResultToJson(const WQE_PERIOD_RESULT *r,
                                   char *buf, uint32_t buf_sz)
{
    if (!r || !buf || buf_sz < 64) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{"
        "\"samples\":%u,"
        "\"window_ms\":%u,"
        "\"periodicity\":%.4f,"
        "\"lag\":%u,"
        "\"period_ms\":%.4f,"
        "\"dominant_hz\":%.4f,"
        "\"spectral_entropy\":%.4f,"
        "\"spectral_flatness\":%.4f,"
        "\"interval_mean_ms\":%.4f,"
        "\"interval_stddev_ms\":%.4f,"
        "\"interval_cv\":%.4f,"
        "\"confidence\":%.4f,"
        "\"matched_tick_hz\":%u,"
        "\"matched_tick_err_pct\":%.4f,"
        "\"flags\":%u"
        "}",
        r->samples, r->window_ms,
        r->periodicity, r->dominant_lag, r->dominant_period_ms,
        r->dominant_hz, r->spectral_entropy, r->spectral_flatness,
        r->interval_mean_ms, r->interval_stddev_ms, r->interval_cv,
        r->confidence,
        r->matched_tick_hz, r->matched_tick_error_pct,
        r->flags);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

VOID WqePeriodDumpIntervals(const WQE_PERIOD_STATE *st,
                             WQE_LOG_LEVEL level)
{
    if (!st) return;
    uint32_t n = st->interval_count;
    WqeLog(level, "Period intervals (%u samples, head=%u):",
            n, st->interval_head);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (st->interval_head + WQE_PERIOD_WINDOW - n + i)
                     % WQE_PERIOD_WINDOW;
        WqeLog(level, "  [%u] %.2f ms", i, st->intervals[idx]);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqePeriodGetStats(WQE_PERIOD_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pushes = (uint64_t)WQE_ATOMIC_GET64(&g_period.pushes);
    out->analyzes = (uint64_t)WQE_ATOMIC_GET64(&g_period.analyzes);
    out->matches_known_tick = (uint64_t)WQE_ATOMIC_GET64(
                                &g_period.matches_known_tick);
    out->ready_not_ready = (uint64_t)WQE_ATOMIC_GET64(
                             &g_period.ready_not_ready);
    out->fft_ops = (uint64_t)WQE_ATOMIC_GET64(&g_period.fft_ops);
    out->states_live = (uint32_t)InterlockedCompareExchange(
                         &g_period.states_live, 0, 0);
    out->states_peak = (uint32_t)InterlockedCompareExchange(
                         &g_period.states_peak, 0, 0);
}

VOID WqePeriodResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_period.pushes, 0);
    WQE_ATOMIC_SET64(&g_period.analyzes, 0);
    WQE_ATOMIC_SET64(&g_period.matches_known_tick, 0);
    WQE_ATOMIC_SET64(&g_period.ready_not_ready, 0);
    WQE_ATOMIC_SET64(&g_period.fft_ops, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Integration with WQE_FLOW
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqePeriodAttachToFlow(WQE_FLOW *flow) {
    if (!flow) return WQE_ERR_PARAM;
    if (flow->period_state) return WQE_OK;   /* already attached */

    WQE_PERIOD_STATE *st = WqePeriodCreate();
    if (!st) return WQE_ERR_NOMEM;
    flow->period_state = st;
    return WQE_OK;
}

VOID WqePeriodDetachFromFlow(WQE_FLOW *flow) {
    if (!flow) return;
    if (flow->period_state) {
        WqePeriodDestroy(flow->period_state);
        flow->period_state = NULL;
    }
}

VOID WqePeriodOnPacket(WQE_FLOW *flow, WQE_TIME_MS now_ms,
                        int is_outbound)
{
    if (!flow) return;

    /* Lazily attach on first packet */
    if (!flow->period_state) {
        if (WqePeriodAttachToFlow(flow) != WQE_OK) return;
    }

    /* Only forward packets (outbound client → server) for tick rate */
    int dir = is_outbound ? 0 : 1;
    WqePeriodPushDir(flow->period_state, now_ms, dir);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Feature helpers (called from wqe_features.c)
 * ═══════════════════════════════════════════════════════════════════════ */

double WqePeriodFeaturePeriodicity(const WQE_FLOW *flow) {
    if (!flow || !flow->period_state) return 0.0;

    WQE_PERIOD_STATE *st = (WQE_PERIOD_STATE *)flow->period_state;

    /* Use cache if fresh */
    if (st->cached_version == st->version &&
        (st->cached.flags & WQE_PERIOD_F_READY)) {
        return st->cached.periodicity;
    }

    WQE_PERIOD_RESULT r;
    if (WqePeriodAnalyze(st, &r) != WQE_OK) return 0.0;
    return r.periodicity;
}

double WqePeriodFeatureTickRate(const WQE_FLOW *flow) {
    if (!flow || !flow->period_state) return 0.0;

    WQE_PERIOD_STATE *st = (WQE_PERIOD_STATE *)flow->period_state;

    if (st->cached_version == st->version &&
        (st->cached.flags & WQE_PERIOD_F_READY)) {
        /* Prefer known tick rate if matched */
        if (st->cached.flags & WQE_PERIOD_F_KNOWN_TICK) {
            return (double)st->cached.matched_tick_hz;
        }
        return st->cached.dominant_hz;
    }

    WQE_PERIOD_RESULT r;
    if (WqePeriodAnalyze(st, &r) != WQE_OK) return 0.0;
    if (r.flags & WQE_PERIOD_F_KNOWN_TICK) {
        return (double)r.matched_tick_hz;
    }
    return r.dominant_hz;
}

double WqePeriodFeatureSpectralEntropy(const WQE_FLOW *flow) {
    if (!flow || !flow->period_state) return 0.0;

    WQE_PERIOD_STATE *st = (WQE_PERIOD_STATE *)flow->period_state;

    if (st->cached_version == st->version &&
        (st->cached.flags & WQE_PERIOD_F_READY)) {
        return st->cached.spectral_entropy;
    }

    WQE_PERIOD_RESULT r;
    if (WqePeriodAnalyze(st, &r) != WQE_OK) return 0.0;
    return r.spectral_entropy;
}