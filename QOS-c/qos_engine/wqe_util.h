/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_util.h
 *
 *  QoS Engine — Utility helpers.
 *
 *  شامل: logging، random، entropy، statistics، string، wildcard،
 *  checksum، hash، time helpers تخصصی، hex/Base64، file I/O کمکی.
 *
 *  این فایل هیچ dependency خارج از wqe_types.h ندارد.
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_UTIL_H
#define WQE_UTIL_H

#include "wqe_types.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Logging
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Logging subsystem.
 *
 *   - Thread-safe (uses CRITICAL_SECTION internally).
 *   - Writes to file if path set, else to OutputDebugString.
 *   - Rate-limited for high-frequency callers (see WqeLogRateLimited).
 *   - Compile-time disable via WQE_LOG_COMPILE_DISABLE.
 */

typedef struct WQE_LOG_CTX WQE_LOG_CTX;   /* opaque */

WQE_STATUS  WqeLogInit(const char *path, WQE_LOG_LEVEL level);
VOID        WqeLogShutdown(VOID);
VOID        WqeLogSetLevel(WQE_LOG_LEVEL level);
WQE_LOG_LEVEL WqeLogGetLevel(VOID);
VOID        WqeLogFlush(VOID);

/* Core logging entry — printf-style. */
VOID        WqeLogV(WQE_LOG_LEVEL level, const char *fmt, va_list ap);
VOID        WqeLog(WQE_LOG_LEVEL level, const char *fmt, ...);

/*
 * Rate-limited logging — prints at most `max_per_sec` messages per second
 * for the given tag. Subsequent messages within the same second are
 * dropped and counted; a summary line is printed at window end.
 *
 * `tag` should be a stable string literal (pointer used as key).
 */
VOID        WqeLogRateLimited(const char *tag, WQE_LOG_LEVEL level,
                              uint32_t max_per_sec,
                              const char *fmt, ...);

/* Hex dump helpers (TRACE-level only). */
VOID        WqeLogHexDump(const void *data, size_t len,
                          const char *prefix);
VOID        WqeLogHexDumpAt(WQE_LOG_LEVEL level, const void *data,
                            size_t len, const char *prefix);

/* Convenience macros — compile out at build time when disabled. */
#ifdef WQE_LOG_COMPILE_DISABLE
#   define WQE_ERR(...)      ((void)0)
#   define WQE_WARN(...)     ((void)0)
#   define WQE_INFO(...)     ((void)0)
#   define WQE_DBG(...)      ((void)0)
#   define WQE_TRACE(...)    ((void)0)
#   define WQE_ERR_RL(tag,max,...)   ((void)0)
#   define WQE_WARN_RL(tag,max,...)  ((void)0)
#   define WQE_INFO_RL(tag,max,...)  ((void)0)
#   define WQE_DBG_RL(tag,max,...)   ((void)0)
#else
#   define WQE_ERR(...)      WqeLog(WQE_LOG_ERR,   __VA_ARGS__)
#   define WQE_WARN(...)     WqeLog(WQE_LOG_WARN,  __VA_ARGS__)
#   define WQE_INFO(...)     WqeLog(WQE_LOG_INFO,  __VA_ARGS__)
#   define WQE_DBG(...)      WqeLog(WQE_LOG_DEBUG, __VA_ARGS__)
#   define WQE_TRACE(...)    WqeLog(WQE_LOG_TRACE, __VA_ARGS__)
#   define WQE_ERR_RL(tag,max,...)  WqeLogRateLimited((tag), WQE_LOG_ERR,  (max), __VA_ARGS__)
#   define WQE_WARN_RL(tag,max,...) WqeLogRateLimited((tag), WQE_LOG_WARN, (max), __VA_ARGS__)
#   define WQE_INFO_RL(tag,max,...) WqeLogRateLimited((tag), WQE_LOG_INFO, (max), __VA_ARGS__)
#   define WQE_DBG_RL(tag,max,...)  WqeLogRateLimited((tag), WQE_LOG_DEBUG,(max), __VA_ARGS__)
#endif

/* Assertion logging — always evaluated even in release. */
#define WQE_ASSERT_LOG(cond, ...)                                     \
    do {                                                              \
        if (!(cond)) {                                                \
            WqeLog(WQE_LOG_ERR, "ASSERT FAILED: " #cond);             \
            WqeLog(WQE_LOG_ERR, __VA_ARGS__);                         \
        }                                                             \
    } while (0)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Precision timer
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Windows Sleep(1) is ~15.6 ms without timeBeginPeriod(1).
 * These helpers manage the process-wide timer resolution and provide
 * a monotonic microsecond clock for pacing/scheduling.
 */

WQE_STATUS  WqeTimerInit(VOID);       /* calls timeBeginPeriod(1) */
VOID        WqeTimerShutdown(VOID);   /* calls timeEndPeriod(1) */

WQE_TIME_US WqeTimerNowUs(VOID);      /* monotonic, us */
WQE_TIME_MS WqeTimerNowMs(VOID);      /* monotonic, ms */

/* High-resolution sleep — busy-waits the last ~1.5 ms for accuracy. */
VOID        WqeTimerSleepUs(WQE_TIME_US us);
VOID        WqeTimerSleepMs(uint32_t ms);

/* Frequency (from QueryPerformanceFrequency). */
uint64_t    WqeTimerFrequency(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Random (thread-safe per-thread xorshift)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Each thread has its own PRNG state seeded from:
 *      GetCurrentThreadId() ^ GetTickCount64() ^ QueryPerformanceCounter
 *
 * NOT cryptographically secure — this is for jitter, drop probability,
 * reorder probability, IP-ID randomization, etc.
 */

WQE_STATUS  WqeRandInit(VOID);
VOID        WqeRandShutdown(VOID);

uint32_t    WqeRandNext(VOID);                    /* uint32 */
uint64_t    WqeRandNext64(VOID);                  /* uint64 */
uint32_t    WqeRandRange(uint32_t max_inclusive); /* [0, max] */
uint32_t    WqeRandBetween(uint32_t lo, uint32_t hi); /* [lo, hi] */
int32_t     WqeRandSigned(int32_t range);         /* [-range, +range] */
double      WqeRandDouble(VOID);                  /* [0.0, 1.0) */
double      WqeRandDoubleRange(double lo, double hi);
uint32_t    WqeRandBytes(void *out, uint32_t len);
int         WqeRandChance(uint32_t permille);     /* 1=0.1%, 1000=100% */
int         WqeRandChancePct(uint32_t percent);   /* 1..100 */

/* ─── Seeding per-thread (optional, auto on first call) ─── */
VOID        WqeRandSeedThread(uint64_t seed);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Probability distributions
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * All distributions return int32. Units are the caller's choice
 * (typically ms for jitter, or arbitrary for shaping).
 *
 *   Gaussian       : Box-Muller, 3-sigma = sigma.
 *   Pareto         : heavy-tail; scale = minimum, shape_x10 = α × 10.
 *   Exponential    : mean-centered.
 *   Uniform        : symmetric around 0 in [-range, +range].
 *   LogNormal      : median=exp(mu), sigma.
 */

int32_t     WqeDistGaussian(int32_t sigma);
int32_t     WqeDistPareto(int32_t scale, uint32_t shape_x10);
int32_t     WqeDistExponential(int32_t mean);
int32_t     WqeDistUniform(int32_t range);
int32_t     WqeDistLogNormal(int32_t median, int32_t sigma_x100);

/* Dispatch by enum. */
int32_t     WqeDistApply(WQE_JITTER_DIST dist, int32_t param1,
                          int32_t param2);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Hash functions
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Non-cryptographic hashes for flow tables, pattern caches, etc.
 *   - FNV-1a 32/64
 *   - Murmur3 32 (short keys)
 *   - CRC32 (for JA3-like fingerprints)
 *   - Jenkins one-at-a-time
 */

uint32_t    WqeHashFnv1a32(const void *data, size_t len, uint32_t seed);
uint64_t    WqeHashFnv1a64(const void *data, size_t len, uint64_t seed);
uint32_t    WqeHashMurmur3_32(const void *data, size_t len, uint32_t seed);
uint32_t    WqeHashCrc32(const void *data, size_t len, uint32_t seed);
uint32_t    WqeHashJenkins(const void *data, size_t len, uint32_t seed);

/* 5-tuple hash (flow tables). Result is pre-mixed. */
uint32_t    WqeHashTuple5(uint32_t src_ip, uint32_t dst_ip,
                           uint16_t src_port, uint16_t dst_port,
                           uint8_t proto);

/* String helper — hashes up to NUL, or len whichever smaller. */
uint32_t    WqeHashString(const char *s, uint32_t seed);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Checksum
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Internet checksum (RFC 1071).
 *
 * WqeCsum16        — full computation over a buffer.
 * WqeCsumRepl16    — incremental update replacing a 16-bit word.
 * WqeCsumRepl32    — incremental update replacing a 32-bit word.
 * WqeCsumPseudo    — pseudo-header checksum (src/dst/proto/len) for
 *                    TCP/UDP checksum computation.
 */

uint16_t    WqeCsum16(const void *data, size_t len, uint32_t init);
uint16_t    WqeCsumRepl16(uint16_t old_cs, uint16_t old_v, uint16_t new_v);
uint16_t    WqeCsumRepl32(uint16_t old_cs, uint32_t old_v, uint32_t new_v);
uint32_t    WqeCsumPseudo(uint32_t src_ip, uint32_t dst_ip,
                           uint8_t proto, uint32_t l4_len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Entropy and information theory
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Shannon entropy of byte distribution.
 * Returns 0.0 (all same byte) .. 8.0 (perfectly random).
 */
double      WqeEntropy(const void *data, size_t len);

/*
 * Entropy of a floating-point histogram. Input must be already bucketed.
 * Returns entropy in bits; caller can normalize by log2(n).
 */
double      WqeEntropyHist(const double *buckets, uint32_t n);

/*
 * KL divergence D(P||Q). Both arrays same length. Values clamped > 0.
 */
double      WqeKLDivergence(const double *P, const double *Q, uint32_t n);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Basic statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct {
    uint64_t  n;
    double    sum;
    double    sum_sq;
    double    min;
    double    max;
    double    mean;
    double    variance;      /* population */
    double    stddev;
} WQE_STATS_ACC;

VOID        WqeStatsAccReset(WQE_STATS_ACC *s);
VOID        WqeStatsAccAdd(WQE_STATS_ACC *s, double v);
VOID        WqeStatsAccFinalize(WQE_STATS_ACC *s);

double      WqeMean(const double *v, uint32_t n);
double      WqeVariance(const double *v, uint32_t n, double mean);
double      WqeStddev(const double *v, uint32_t n, double mean);
double      WqeMedian(double *v, uint32_t n);           /* sorts in-place */
double      WqePercentile(double *v, uint32_t n, double p);
double      WqeMin(const double *v, uint32_t n);
double      WqeMax(const double *v, uint32_t n);
double      WqeSum(const double *v, uint32_t n);

/* Skewness, kurtosis (excess). Requires n >= 4. */
double      WqeSkewness(const double *v, uint32_t n, double mean,
                        double stddev);
double      WqeKurtosis(const double *v, uint32_t n, double mean,
                        double stddev);

/*
 * Bimodality coefficient.
 *   BC = (skew^2 + 1) / (kurtosis + 3)
 *   BC > 5/9 (≈ 0.555) suggests bimodality.
 * Game traffic often has BC > 0.6 because of small control + larger data.
 */
double      WqeBimodality(const double *v, uint32_t n);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Time series
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Autocorrelation at lag L.
 * Input is time-ordered; result in [-1, 1].
 */
double      WqeAutocorr(const double *v, uint32_t n, uint32_t lag);

/*
 * Find dominant peak in [min_lag, max_lag]. Returns lag (0 = none).
 * peak_strength receives the peak value (>= 0).
 */
uint32_t    WqeAutocorrPeak(const double *v, uint32_t n,
                             uint32_t min_lag, uint32_t max_lag,
                             double *peak_strength);

/*
 * Hurst exponent via R/S analysis.
 *   H ≈ 0.5 : random walk (memoryless)
 *   H > 0.5 : persistent (long-range dependence)
 *   H < 0.5 : anti-persistent
 * Bulk download typically H > 0.7; game traffic H ≈ 0.4..0.55.
 */
double      WqeHurst(const double *v, uint32_t n);

/*
 * Coefficient of variation (stddev/mean). Returns 0 if mean == 0.
 */
double      WqeCoefVar(const double *v, uint32_t n, double mean);

/*
 * Rate stability: 1.0 - normalized CV, clamped to [0, 1].
 * Used to detect steady-flow (streaming) vs bursty (browsing).
 */
double      WqeRateStability(const double *v, uint32_t n);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Histogram
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_HISTOGRAM_S {
    uint32_t  bucket_count;
    uint32_t  bucket_edges[WQE_MAX_HISTOGRAM_BUCKETS + 1];
    uint64_t  counts[WQE_MAX_HISTOGRAM_BUCKETS];
    uint64_t  total;
    uint64_t  sum;
    uint32_t  min;
    uint32_t  max;
} WQE_HISTOGRAM;

WQE_STATUS  WqeHistogramInit(WQE_HISTOGRAM *h, uint32_t buckets,
                              uint32_t lo, uint32_t hi);
VOID        WqeHistogramReset(WQE_HISTOGRAM *h);
VOID        WqeHistogramAdd(WQE_HISTOGRAM *h, uint32_t value);

/* Exponentially-decaying histogram (for "recent" behavior). */
typedef struct WQE_HISTOGRAM_DECAY_S {
    WQE_HISTOGRAM h;
    double        decay;       /* per tick, e.g. 0.95 */
    uint64_t      tick_count;
} WQE_HISTOGRAM_DECAY;

VOID        WqeHistogramDecayInit(WQE_HISTOGRAM_DECAY *h,
                                    uint32_t buckets,
                                    uint32_t lo, uint32_t hi,
                                    double decay);
VOID        WqeHistogramDecayAdd(WQE_HISTOGRAM_DECAY *h, uint32_t value);
VOID        WqeHistogramDecayTick(WQE_HISTOGRAM_DECAY *h);
double      WqeHistogramDecayMean(const WQE_HISTOGRAM_DECAY *h);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Sliding window ring buffer
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Fixed-capacity ring of double. O(1) push, O(1) mean/variance
 * via running sums (numerically stable enough for our windows ≤ 256).
 */

typedef struct WQE_WINDOW_S {
    double    *buf;
    uint32_t   cap;
    uint32_t   head;
    uint32_t   count;
    double     sum;
    double     sum_sq;
    double     min_val;
    double     max_val;
} WQE_WINDOW;

WQE_STATUS  WqeWindowInit(WQE_WINDOW *w, double *storage, uint32_t cap);
VOID        WqeWindowReset(WQE_WINDOW *w);
VOID        WqeWindowPush(WQE_WINDOW *w, double v);
uint32_t    WqeWindowCount(const WQE_WINDOW *w);
double      WqeWindowMean(const WQE_WINDOW *w);
double      WqeWindowVariance(const WQE_WINDOW *w);
double      WqeWindowStddev(const WQE_WINDOW *w);
double      WqeWindowMin(const WQE_WINDOW *w);
double      WqeWindowMax(const WQE_WINDOW *w);
double      WqeWindowAt(const WQE_WINDOW *w, uint32_t idx);

/* Copy contents in chronological order into out[]. */
uint32_t    WqeWindowCopy(const WQE_WINDOW *w, double *out, uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — EWMA (exponentially weighted moving average)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct {
    double   alpha;         /* 0..1, higher = faster adaptation */
    double   value;
    int      initialized;
} WQE_EWMA;

VOID        WqeEwmaInit(WQE_EWMA *e, double alpha);
VOID        WqeEwmaReset(WQE_EWMA *e);
double      WqeEwmaUpdate(WQE_EWMA *e, double sample);
double      WqeEwmaGet(const WQE_EWMA *e);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Token bucket helpers (low-level math only)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Refill rate: bytes per millisecond (fractional, stored as Q16).
 * Tokens stored as uint64 with Q16 fractional part.
 *
 * Higher-level shaper (wqe_shaper.h) uses these.
 */

uint64_t    WqeTokenRefill(uint64_t tokens_q16, uint64_t rate_q16,
                            uint32_t elapsed_ms, uint64_t cap_q16);
int         WqeTokenConsume(uint64_t *tokens_q16, uint64_t need_q16);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — String helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/* Safe copy/append (always NUL-terminate). Return bytes written. */
size_t      WqeStrCopy(char *dst, size_t dst_sz, const char *src);
size_t      WqeStrCat(char *dst, size_t dst_sz, const char *src);
size_t      WqeStrCopyN(char *dst, size_t dst_sz, const char *src,
                         size_t n);

/* Trim leading/trailing whitespace, in-place. Returns new length. */
size_t      WqeStrTrim(char *s);

/* Split by separator, returning up to max_items pointers into `s`.
   Modifies `s` in place (writes NULs). Returns actual count. */
uint32_t    WqeStrSplit(char *s, char sep, char *out[], uint32_t max_items);

/* Case-insensitive compare and search. */
int         WqeStrCaseCmp(const char *a, const char *b);
int         WqeStrCaseCmpN(const char *a, const char *b, size_t n);
const char *WqeStrCaseStr(const char *haystack, const char *needle);
int         WqeStrStartsWith(const char *s, const char *prefix);
int         WqeStrEndsWith(const char *s, const char *suffix);
int         WqeStrStartsWithI(const char *s, const char *prefix);

/* Wildcard match: * and ? only. Returns 1 on match, 0 otherwise. */
int         WqeWildcardMatch(const char *pattern, const char *str);
int         WqeWildcardMatchI(const char *pattern, const char *str);

/*
 * Match one of N comma-separated patterns against str.
 * Returns the index matched, or -1.
 */
int         WqeMatchAnyPattern(const char *csv_patterns, const char *str);

/* Parse boolean: 1/0, true/false, yes/no, on/off. Returns 0/1 or -1. */
int         WqeParseBool(const char *s, int *out);

/* Parse integer with base prefix (0x, 0b, 0o, else 10). */
int         WqeParseInt64(const char *s, int64_t *out);
int         WqeParseUint64(const char *s, uint64_t *out);
int         WqeParseUint32(const char *s, uint32_t *out);

/* Parse percentage "50%" or "50" → 50. Returns 0..100, or -1. */
int         WqeParsePercent(const char *s, uint32_t *out);

/* Parse "10ms", "5s", "1m", "500us" → ms. */
int         WqeParseDuration(const char *s, uint32_t *out_ms);

/* Parse "5Mbps", "500kbps", "1Gbps" → kbps. */
int         WqeParseRate(const char *s, uint32_t *out_kbps);

/* Parse bytes "1500", "2KB", "1MB" → bytes. */
int         WqeParseBytes(const char *s, uint32_t *out_bytes);

/* Hex-encode / decode. */
int         WqeHexEncode(const void *data, size_t len, char *out,
                          size_t out_sz, int uppercase);
int         WqeHexDecode(const char *hex, void *out, size_t out_sz);

/* Base64 encode / decode. */
int         WqeBase64Encode(const void *data, size_t len, char *out,
                             size_t out_sz);
int         WqeBase64Decode(const char *in, void *out, size_t out_sz);

/* MD5 — used for JA3 hash. NOT for security. */
WQE_STATUS  WqeMd5(const void *data, size_t len, uint8_t out[16]);
WQE_STATUS  WqeMd5Hex(const void *data, size_t len, char out[33]);

/* SHA-256 — FIPS 180-4.
 * Added so JA4 (which requires SHA-256 over the ALPN/SNI/extension list)
 * can be computed. NOT a security boundary; used only as a stable
 * fingerprint the same way JA3 uses MD5. */
WQE_STATUS  WqeSha256(const void *data, size_t len, uint8_t out[32]);
WQE_STATUS  WqeSha256Hex(const void *data, size_t len, char out[65]);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — IP address helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/* Format "1.2.3.4:5678" into buf. Returns bytes written. */
size_t      WqeFormatIpPort(uint32_t ip, uint16_t port, char *buf,
                             size_t buf_sz);
size_t      WqeFormatIp(uint32_t ip, char *buf, size_t buf_sz);

/* Parse "1.2.3.4" or "1.2.3.4/24". */
int         WqeParseIpv4(const char *s, uint32_t *out_ip);
int         WqeParseCidr(const char *s, uint32_t *out_ip,
                          uint32_t *out_mask);

/* CIDR match. */
int         WqeCidrMatch(uint32_t ip, uint32_t net, uint32_t mask);

/* Common masks. */
WQE_INLINE uint32_t wqe_mask_from_prefix(uint32_t prefix) {
    if (prefix == 0) return 0;
    if (prefix >= 32) return 0xFFFFFFFFu;
    return (uint32_t)(0xFFFFFFFFu << (32 - prefix));
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — File I/O helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/* Read entire file into HeapAlloc'd buffer. Caller frees with WqeFree. */
WQE_STATUS  WqeReadFileAlloc(const char *path, void **out_data,
                              size_t *out_size);

/* Write buffer to file (overwrites). */
WQE_STATUS  WqeWriteFile(const char *path, const void *data, size_t len);

/* Append buffer to file. */
WQE_STATUS  WqeAppendFile(const char *path, const void *data, size_t len);

/* Check existence and non-empty. */
int         WqeFileExists(const char *path);

/* Path helpers. */
int         WqePathDirname(const char *path, char *out, size_t out_sz);
int         WqePathBasename(const char *path, char *out, size_t out_sz);
int         WqePathJoin(char *out, size_t out_sz,
                         const char *a, const char *b);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Memory helpers (HeapAlloc wrappers with accounting)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * All allocations in WQE go through these. They:
 *   - use GetProcessHeap() (no CRT lock contention),
 *   - track bytes (for observability),
 *   - zero memory on request.
 *
 * Do NOT mix WqeAlloc/WqeFree with malloc/free.
 */

void       *WqeAlloc(size_t size);
void       *WqeAllocZero(size_t size);
void       *WqeRealloc(void *p, size_t size);
void        WqeFree(void *p);

size_t      WqeMemUsed(VOID);
size_t      WqeMemPeak(VOID);
VOID        WqeMemResetPeak(VOID);

/* Duplicate a string (HeapAlloc'd, caller frees). */
char       *WqeStrDup(const char *s);
char       *WqeStrDupN(const char *s, size_t n);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Threading helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Thin wrappers around Windows primitives, with fallback safety.
 * Higher-level code should not call raw Interlocked directly.
 */

typedef CRITICAL_SECTION   WQE_LOCK;
typedef CONDITION_VARIABLE WQE_COND;

WQE_INLINE VOID wqe_lock_init(WQE_LOCK *l)   { InitializeCriticalSection(l); }
WQE_INLINE VOID wqe_lock_destroy(WQE_LOCK *l){ DeleteCriticalSection(l); }
WQE_INLINE VOID wqe_lock_acquire(WQE_LOCK *l){ EnterCriticalSection(l); }
WQE_INLINE VOID wqe_lock_release(WQE_LOCK *l){ LeaveCriticalSection(l); }

typedef struct WQE_SRW_LOCK_S {
    SRWLOCK lock;
} WQE_SRW_LOCK;

WQE_INLINE VOID wqe_srw_init(WQE_SRW_LOCK *l)   { InitializeSRWLock(&l->lock); }
WQE_INLINE VOID wqe_srw_shared(WQE_SRW_LOCK *l) { AcquireSRWLockShared(&l->lock); }
WQE_INLINE VOID wqe_srw_excl(WQE_SRW_LOCK *l)   { AcquireSRWLockExclusive(&l->lock); }
WQE_INLINE VOID wqe_srw_unshared(WQE_SRW_LOCK *l){ ReleaseSRWLockShared(&l->lock); }
WQE_INLINE VOID wqe_srw_unexcl(WQE_SRW_LOCK *l) { ReleaseSRWLockExclusive(&l->lock); }

/* Thread creation wrapper. */
typedef DWORD (WINAPI *WQE_THREAD_FN)(LPVOID);

WQE_STATUS  WqeThreadCreate(WQE_THREAD_FN fn, void *arg,
                             const char *name, HANDLE *out_handle);
WQE_STATUS  WqeThreadJoin(HANDLE h, uint32_t timeout_ms);
VOID        WqeThreadSetName(HANDLE thread, const char *name);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — CPU / system helpers
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t    WqeCpuCount(VOID);
uint32_t    WqeCurrentCpu(VOID);
uint64_t    WqePhysicalMemoryBytes(VOID);
uint32_t    WqeProcessId(VOID);
uint32_t    WqeCurrentThreadId(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Globals init (single entry point)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Call once at process start, before any other WQE function.
 * Call WqeUtilShutdown once at exit.
 *
 * WqeInit() (in wqe_core.h) calls these automatically, but callers
 * may call them directly for unit tests.
 */

WQE_STATUS  WqeUtilInit(const char *log_path, WQE_LOG_LEVEL level);
VOID        WqeUtilShutdown(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_util.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_UTIL_H */