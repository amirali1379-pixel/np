/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_util.c
 *
 *  QoS Engine — Utility implementations.
 *
 *  STANDALONE: این فایل هیچ وابستگی به ماژول‌های دیگر برنامه ندارد.
 *  برای اتصال به برنامه اصلی، فقط تابع‌های زیر را می‌توان جایگزین کرد:
 *      - WqeLog / WqeLogV        → logger اصلی
 *      - WqeAlloc / WqeFree      → allocator اصلی
 *      - WqeRandNext             → PRNG اصلی
 *      - WqeTimerNowMs / Us      → timer اصلی
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_util.h"
#include "wqe_types.h"

#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <errno.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal global state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_UTIL_STATE_S {
    /* ─── Logging ─── */
    CRITICAL_SECTION   log_lock;
    HANDLE             log_file;         /* Win32 file handle */
    WQE_LOG_LEVEL      log_level;
    int                log_initialized;
    int                log_to_stderr;
    int                log_to_debug;
    char               log_path[512];

    /* ─── Rate-limited log ─── */
    CRITICAL_SECTION   rl_lock;
    struct {
        const char    *tag;
        uint32_t       count;
        WQE_TIME_MS    window_start_ms;
        uint32_t       dropped;
    } rl_slots[32];
    uint32_t           rl_slot_count;

    /* ─── Timer ─── */
    LARGE_INTEGER      qpc_freq;
    int                timer_initialized;
    int                timeperiod_active;

    /* ─── Random (per-thread via TLS) ─── */
    DWORD              rand_tls;
    int                rand_initialized;

    /* ─── Memory accounting ─── */
    volatile LONG64    mem_used;
    volatile LONG64    mem_peak;

    /* ─── Global init ─── */
    int                util_initialized;
} WQE_UTIL_STATE;

static WQE_UTIL_STATE g_util = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Logging
 * ═══════════════════════════════════════════════════════════════════════ */

static const char *log_level_name(WQE_LOG_LEVEL lvl) {
    switch (lvl) {
    case WQE_LOG_OFF:   return "OFF";
    case WQE_LOG_ERR:   return "ERR";
    case WQE_LOG_WARN:  return "WRN";
    case WQE_LOG_INFO:  return "INF";
    case WQE_LOG_DEBUG: return "DBG";
    case WQE_LOG_TRACE: return "TRC";
    default:            return "???";
    }
}

WQE_STATUS WqeLogInit(const char *path, WQE_LOG_LEVEL level) {
    if (g_util.log_initialized) return WQE_OK;

    InitializeCriticalSection(&g_util.log_lock);
    g_util.log_level = level;
    g_util.log_to_stderr = (path == NULL || path[0] == 0);
    g_util.log_to_debug = 0;
    g_util.log_file = INVALID_HANDLE_VALUE;
    g_util.log_path[0] = 0;

    if (path && path[0]) {
        size_t n = strlen(path);
        if (n >= sizeof(g_util.log_path)) n = sizeof(g_util.log_path) - 1;
        memcpy(g_util.log_path, path, n);
        g_util.log_path[n] = 0;

        g_util.log_file = CreateFileA(
            path,
            GENERIC_WRITE,
            FILE_SHARE_READ,
            NULL,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            NULL);

        if (g_util.log_file == INVALID_HANDLE_VALUE) {
            g_util.log_file = INVALID_HANDLE_VALUE;
            g_util.log_to_stderr = 1;
        } else {
            /* move to end */
            SetFilePointer(g_util.log_file, 0, NULL, FILE_END);
        }
    }

    g_util.log_initialized = 1;
    return WQE_OK;
}

VOID WqeLogShutdown(VOID) {
    if (!g_util.log_initialized) return;

    EnterCriticalSection(&g_util.log_lock);
    if (g_util.log_file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_util.log_file);
        CloseHandle(g_util.log_file);
        g_util.log_file = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_util.log_lock);

    DeleteCriticalSection(&g_util.log_lock);
    g_util.log_initialized = 0;
}

VOID WqeLogSetLevel(WQE_LOG_LEVEL level) {
    g_util.log_level = level;
}

WQE_LOG_LEVEL WqeLogGetLevel(VOID) {
    return g_util.log_level;
}

VOID WqeLogFlush(VOID) {
    if (!g_util.log_initialized) return;
    EnterCriticalSection(&g_util.log_lock);
    if (g_util.log_file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_util.log_file);
    }
    LeaveCriticalSection(&g_util.log_lock);
}

static void log_write_raw(const char *buf, size_t len) {
    if (g_util.log_file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(g_util.log_file, buf, (DWORD)len, &written, NULL);
    }
    if (g_util.log_to_stderr) {
        fwrite(buf, 1, len, stderr);
        fflush(stderr);
    }
    if (g_util.log_to_debug) {
        OutputDebugStringA(buf);
    }
}

VOID WqeLogV(WQE_LOG_LEVEL level, const char *fmt, va_list ap) {
    char    line[2048];
    char    body[1800];
    SYSTEMTIME st;
    int     body_len;
    int     line_len;

    if (!g_util.log_initialized) {
        /* lazy init to stderr */
        WqeLogInit(NULL, WQE_LOG_INFO);
    }
    if (level > g_util.log_level) return;
    if (level == WQE_LOG_OFF) return;

    GetLocalTime(&st);

    body_len = _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    if (body_len < 0) body_len = (int)strlen(body);

    line_len = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "[%04d-%02d-%02d %02d:%02d:%02d.%03d][%s][T%05lu] %s",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        log_level_name(level),
        (unsigned long)GetCurrentThreadId(),
        body);
    if (line_len < 0) line_len = (int)strlen(line);

    /* ensure newline */
    if (line_len > 0 && line_len < (int)sizeof(line) - 2) {
        if (line[line_len - 1] != '\n') {
            line[line_len++] = '\n';
            line[line_len] = 0;
        }
    }

    EnterCriticalSection(&g_util.log_lock);
    log_write_raw(line, (size_t)line_len);
    LeaveCriticalSection(&g_util.log_lock);
}

VOID WqeLog(WQE_LOG_LEVEL level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    WqeLogV(level, fmt, ap);
    va_end(ap);
}

VOID WqeLogRateLimited(const char *tag, WQE_LOG_LEVEL level,
                        uint32_t max_per_sec, const char *fmt, ...)
{
    uint32_t  i;
    int       slot = -1;
    WQE_TIME_MS now = wqe_now_ms();
    uint32_t  dropped = 0;
    va_list   ap;

    if (level > g_util.log_level) return;

    EnterCriticalSection(&g_util.rl_lock);

    for (i = 0; i < g_util.rl_slot_count; i++) {
        if (g_util.rl_slots[i].tag == tag) { slot = (int)i; break; }
    }
    if (slot < 0 && g_util.rl_slot_count < 32) {
        slot = (int)g_util.rl_slot_count++;
        g_util.rl_slots[slot].tag = tag;
        g_util.rl_slots[slot].count = 0;
        g_util.rl_slots[slot].window_start_ms = now;
        g_util.rl_slots[slot].dropped = 0;
    }
    if (slot < 0) {
        LeaveCriticalSection(&g_util.rl_lock);
        return;   /* too many tags, drop silently */
    }

    if (now - g_util.rl_slots[slot].window_start_ms >= 1000) {
        /* new window */
        dropped = g_util.rl_slots[slot].dropped;
        g_util.rl_slots[slot].count = 0;
        g_util.rl_slots[slot].dropped = 0;
        g_util.rl_slots[slot].window_start_ms = now;
    }

    if (g_util.rl_slots[slot].count >= max_per_sec) {
        g_util.rl_slots[slot].dropped++;
        LeaveCriticalSection(&g_util.rl_lock);
        return;
    }
    g_util.rl_slots[slot].count++;
    LeaveCriticalSection(&g_util.rl_lock);

    if (dropped > 0) {
        WqeLog(WQE_LOG_WARN,
               "[%s] suppressed %u messages in last window",
               tag, dropped);
    }

    va_start(ap, fmt);
    WqeLogV(level, fmt, ap);
    va_end(ap);
}

VOID WqeLogHexDumpAt(WQE_LOG_LEVEL level, const void *data, size_t len,
                     const char *prefix)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    char line[128];
    int  pos;
    int  written;
    char ascii[20];
    int  a_pos;

    if (level > g_util.log_level) return;
    if (!p || !len) return;

    for (i = 0; i < len; i += 16) {
        pos = 0;
        written = _snprintf_s(line + pos, sizeof(line) - pos, _TRUNCATE,
                              "%s%08zx  ",
                              prefix ? prefix : "",
                              i);
        if (written > 0) pos += written;
        if (pos > (int)sizeof(line) - 4) break;

        a_pos = 0;

        for (size_t j = 0; j < 16; j++) {
            if (i + j < len) {
                written = _snprintf_s(line + pos, sizeof(line) - pos,
                                      _TRUNCATE, "%02X ", p[i + j]);
                if (written > 0) pos += written;
                ascii[a_pos++] = (p[i + j] >= 0x20 && p[i + j] < 0x7F)
                                 ? (char)p[i + j] : '.';
            } else {
                written = _snprintf_s(line + pos, sizeof(line) - pos,
                                      _TRUNCATE, "   ");
                if (written > 0) pos += written;
                ascii[a_pos++] = ' ';
            }
            if (j == 7) {
                line[pos++] = ' ';
                line[pos] = 0;
            }
            if (pos > (int)sizeof(line) - 4) break;
        }
        ascii[a_pos] = 0;

        written = _snprintf_s(line + pos, sizeof(line) - pos, _TRUNCATE,
                              " |%s|", ascii);
        if (written > 0) pos += written;

        line[pos] = 0;
        WqeLog(level, "%s", line);
    }
}

VOID WqeLogHexDump(const void *data, size_t len, const char *prefix) {
    WqeLogHexDumpAt(WQE_LOG_TRACE, data, len, prefix);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Precision timer
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeTimerInit(VOID) {
    if (g_util.timer_initialized) return WQE_OK;

    QueryPerformanceFrequency(&g_util.qpc_freq);
    if (g_util.qpc_freq.QuadPart == 0) return WQE_ERR_GENERIC;

    /* raise timer resolution to 1 ms */
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        g_util.timeperiod_active = 1;
    }

    g_util.timer_initialized = 1;
    return WQE_OK;
}

VOID WqeTimerShutdown(VOID) {
    if (!g_util.timer_initialized) return;
    if (g_util.timeperiod_active) {
        timeEndPeriod(1);
        g_util.timeperiod_active = 0;
    }
    g_util.timer_initialized = 0;
}

WQE_TIME_US WqeTimerNowUs(VOID) {
    LARGE_INTEGER ctr;
    if (!g_util.timer_initialized) WqeTimerInit();
    QueryPerformanceCounter(&ctr);
    return (WQE_TIME_US)((ctr.QuadPart * 1000000ULL) / g_util.qpc_freq.QuadPart);
}

WQE_TIME_MS WqeTimerNowMs(VOID) {
    return WqeTimerNowUs() / 1000ULL;
}

uint64_t WqeTimerFrequency(VOID) {
    if (!g_util.timer_initialized) WqeTimerInit();
    return (uint64_t)g_util.qpc_freq.QuadPart;
}

VOID WqeTimerSleepUs(WQE_TIME_US us) {
    WQE_TIME_US target = WqeTimerNowUs() + us;

    /* coarse sleep for the bulk */
    if (us > 2000) {
        Sleep((DWORD)((us - 1500) / 1000));
    }
    /* busy-wait for the last ~1.5 ms */
    while (WqeTimerNowUs() < target) {
        YieldProcessor();
    }
}

VOID WqeTimerSleepMs(uint32_t ms) {
    WqeTimerSleepUs((WQE_TIME_US)ms * 1000ULL);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Random (per-thread xorshift128+)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct RAND_STATE_S {
    uint64_t s0;
    uint64_t s1;
} RAND_STATE;

static uint64_t rand_splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static RAND_STATE *rand_tls_get(VOID) {
    RAND_STATE *s = (RAND_STATE *)TlsGetValue(g_util.rand_tls);
    if (!s) {
        s = (RAND_STATE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                     sizeof(RAND_STATE));
        if (!s) return NULL;

        uint64_t seed = (uint64_t)GetCurrentThreadId()
                      ^ ((uint64_t)GetTickCount64() << 32)
                      ^ (uint64_t)WqeTimerNowUs();
        uint64_t x = seed;
        s->s0 = rand_splitmix64(&x);
        s->s1 = rand_splitmix64(&x);

        TlsSetValue(g_util.rand_tls, s);
    }
    return s;
}

WQE_STATUS WqeRandInit(VOID) {
    if (g_util.rand_initialized) return WQE_OK;
    g_util.rand_tls = TlsAlloc();
    if (g_util.rand_tls == TLS_OUT_OF_INDEXES) return WQE_ERR_GENERIC;
    g_util.rand_initialized = 1;
    return WQE_OK;
}

VOID WqeRandShutdown(VOID) {
    if (!g_util.rand_initialized) return;
    TlsFree(g_util.rand_tls);
    g_util.rand_initialized = 0;
}

VOID WqeRandSeedThread(uint64_t seed) {
    RAND_STATE *s = rand_tls_get();
    if (!s) return;
    uint64_t x = seed;
    s->s0 = rand_splitmix64(&x);
    s->s1 = rand_splitmix64(&x);
}

uint64_t WqeRandNext64(VOID) {
    RAND_STATE *s = rand_tls_get();
    if (!s) return 0x123456789ABCDEF0ULL;

    uint64_t x = s->s0;
    const uint64_t y = s->s1;
    s->s0 = y;
    x ^= x << 23;
    s->s1 = x ^ y ^ (x >> 17) ^ (y >> 26);
    return s->s1 + y;
}

uint32_t WqeRandNext(VOID) {
    return (uint32_t)(WqeRandNext64() >> 32);
}

uint32_t WqeRandRange(uint32_t max_incl) {
    if (max_incl == 0) return 0;
    if (max_incl == UINT32_MAX) return WqeRandNext();
    /* rejection sampling for uniform distribution */
    uint32_t range = max_incl + 1;
    if (range == 0) return WqeRandNext();
    uint32_t limit = UINT32_MAX - (UINT32_MAX % range);
    uint32_t r;
    do { r = WqeRandNext(); } while (r >= limit);
    return r % range;
}

uint32_t WqeRandBetween(uint32_t lo, uint32_t hi) {
    if (hi <= lo) return lo;
    return lo + WqeRandRange(hi - lo);
}

int32_t WqeRandSigned(int32_t range) {
    if (range <= 0) return 0;
    return (int32_t)WqeRandBetween(0, (uint32_t)range * 2) - range;
}

double WqeRandDouble(VOID) {
    /* 53-bit precision → [0, 1) */
    uint64_t v = WqeRandNext64() >> 11;
    return (double)v / 9007199254740992.0;
}

double WqeRandDoubleRange(double lo, double hi) {
    return lo + WqeRandDouble() * (hi - lo);
}

uint32_t WqeRandBytes(void *out, uint32_t len) {
    uint8_t *p = (uint8_t *)out;
    uint32_t i = 0;
    while (i + 8 <= len) {
        uint64_t v = WqeRandNext64();
        memcpy(p + i, &v, 8);
        i += 8;
    }
    if (i < len) {
        uint64_t v = WqeRandNext64();
        memcpy(p + i, &v, len - i);
    }
    return len;
}

int WqeRandChance(uint32_t permille) {
    if (permille == 0) return 0;
    if (permille >= 1000) return 1;
    return WqeRandRange(999) < permille;
}

int WqeRandChancePct(uint32_t percent) {
    if (percent == 0) return 0;
    if (percent >= 100) return 1;
    return WqeRandRange(99) < percent;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Probability distributions
 * ═══════════════════════════════════════════════════════════════════════ */

int32_t WqeDistGaussian(int32_t sigma) {
    if (sigma <= 0) return 0;
    /* Box–Muller */
    double u1, u2, z;
    do { u1 = WqeRandDouble(); } while (u1 < 1e-300);
    u2 = WqeRandDouble();
    z = sqrt(-2.0 * log(u1)) * cos(2.0 * 3.14159265358979323846 * u2);
    /* 3-sigma = sigma (from header docs) */
    double v = z * ((double)sigma / 3.0);
    if (v >  (double)sigma) v =  (double)sigma;
    if (v < -(double)sigma) v = -(double)sigma;
    return (int32_t)v;
}

int32_t WqeDistUniform(int32_t range) {
    if (range <= 0) return 0;
    return WqeRandSigned(range);
}

int32_t WqeDistExponential(int32_t mean) {
    if (mean <= 0) return 0;
    double u = WqeRandDouble();
    do { u = WqeRandDouble(); } while (u <= 0.0);
    double v = -log(u) * (double)mean;
    if (v > (double)mean * 8.0) v = (double)mean * 8.0;
    return (int32_t)v;
}

int32_t WqeDistPareto(int32_t scale, uint32_t shape_x10) {
    if (scale <= 0 || shape_x10 == 0) return scale;
    double alpha = (double)shape_x10 / 10.0;
    double u = WqeRandDouble();
    do { u = WqeRandDouble(); } while (u <= 0.0 || u >= 1.0);
    double v = (double)scale * pow(u, -1.0 / alpha);
    if (v > 1e9) v = 1e9;
    if (v < (double)scale) v = (double)scale;
    return (int32_t)v;
}

int32_t WqeDistLogNormal(int32_t median, int32_t sigma_x100) {
    if (median <= 0) return 0;
    double sigma = (double)sigma_x100 / 100.0;
    double mu = log((double)median);
    /* Box-Muller for normal */
    double u1, u2, z;
    do { u1 = WqeRandDouble(); } while (u1 < 1e-300);
    u2 = WqeRandDouble();
    z = sqrt(-2.0 * log(u1)) * cos(2.0 * 3.14159265358979323846 * u2);
    double v = exp(mu + sigma * z);
    if (v > 1e9) v = 1e9;
    return (int32_t)v;
}

int32_t WqeDistApply(WQE_JITTER_DIST dist, int32_t p1, int32_t p2) {
    switch (dist) {
    case WQE_JITTER_NONE:        return 0;
    case WQE_JITTER_UNIFORM:     return WqeDistUniform(p1);
    case WQE_JITTER_GAUSSIAN:    return WqeDistGaussian(p1);
    case WQE_JITTER_PARETO:      return WqeDistPareto(p1, (uint32_t)p2);
    case WQE_JITTER_EXPONENTIAL: return WqeDistExponential(p1);
    default:                     return 0;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Hash functions
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeHashFnv1a32(const void *data, size_t len, uint32_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = seed ? seed : 0x811C9DC5u;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x01000193u;
    }
    return h;
}

uint64_t WqeHashFnv1a64(const void *data, size_t len, uint64_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = seed ? seed : 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

uint32_t WqeHashMurmur3_32(const void *data, size_t len, uint32_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = seed;
    uint32_t k;

    while (len >= 4) {
        k  = (uint32_t)p[0];
        k |= (uint32_t)p[1] << 8;
        k |= (uint32_t)p[2] << 16;
        k |= (uint32_t)p[3] << 24;
        p += 4; len -= 4;
        k *= 0xCC9E2D51u;
        k  = (k << 15) | (k >> 17);
        k *= 0x1B873593u;
        h ^= k;
        h  = (h << 13) | (h >> 19);
        h  = h * 5 + 0xE6546B64u;
    }

    k = 0;
    switch (len) {
    case 3: k |= (uint32_t)p[2] << 16; /* fallthrough */
    case 2: k |= (uint32_t)p[1] << 8;  /* fallthrough */
    case 1: k |= (uint32_t)p[0];
        k *= 0xCC9E2D51u;
        k  = (k << 15) | (k >> 17);
        k *= 0x1B873593u;
        h ^= k;
        break;
    default: break;
    }

    h ^= (uint32_t)len;
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h;
}

static uint32_t crc32_table[256];
static int      crc32_table_ready = 0;

static void crc32_build_table(VOID) {
    if (crc32_table_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        crc32_table[i] = c;
    }
    crc32_table_ready = 1;
}

uint32_t WqeHashCrc32(const void *data, size_t len, uint32_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c;
    crc32_build_table();
    c = seed ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c = crc32_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

uint32_t WqeHashJenkins(const void *data, size_t len, uint32_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = seed;
    for (size_t i = 0; i < len; i++) {
        h += p[i];
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

uint32_t WqeHashTuple5(uint32_t src_ip, uint32_t dst_ip,
                        uint16_t src_port, uint16_t dst_port,
                        uint8_t proto)
{
    /* mix all components */
    uint32_t h = 0x9E3779B1u;
    h ^= src_ip;
    h *= 0x85EBCA77u;
    h ^= dst_ip;
    h *= 0xC2B2AE3Du;
    h ^= ((uint32_t)src_port << 16) | dst_port;
    h *= 0x27D4EB2Fu;
    h ^= proto;
    h ^= h >> 15;
    h *= 0x2545F491u;
    h ^= h >> 13;
    return h;
}

uint32_t WqeHashString(const char *s, uint32_t seed) {
    if (!s) return seed;
    return WqeHashFnv1a32(s, strlen(s), seed);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Checksum
 * ═══════════════════════════════════════════════════════════════════════ */

uint16_t WqeCsum16(const void *data, size_t len, uint32_t init) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = init;
    size_t i = 0;

    while (i + 1 < len) {
        sum += ((uint32_t)p[i] << 8) | p[i + 1];
        i += 2;
    }
    if (i < len) {
        sum += ((uint32_t)p[i] << 8);
    }
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum);
}

uint16_t WqeCsumRepl16(uint16_t old_cs, uint16_t old_v, uint16_t new_v) {
    uint32_t s = (~old_cs) & 0xFFFF;
    s += (~old_v) & 0xFFFF;
    s += new_v;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)(~s);
}

uint16_t WqeCsumRepl32(uint16_t old_cs, uint32_t old_v, uint32_t new_v) {
    uint32_t s = (~old_cs) & 0xFFFF;
    s += (~(old_v & 0xFFFF)) & 0xFFFF;
    s += (~((old_v >> 16) & 0xFFFF)) & 0xFFFF;
    s += new_v & 0xFFFF;
    s += (new_v >> 16) & 0xFFFF;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)(~s);
}

uint32_t WqeCsumPseudo(uint32_t src_ip, uint32_t dst_ip,
                        uint8_t proto, uint32_t l4_len)
{
    uint32_t sum = 0;
    sum += (src_ip >> 16) & 0xFFFF;
    sum += src_ip & 0xFFFF;
    sum += (dst_ip >> 16) & 0xFFFF;
    sum += dst_ip & 0xFFFF;
    sum += (uint32_t)proto;
    sum += (uint32_t)(l4_len & 0xFFFF);
    return sum;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Entropy
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeEntropy(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t counts[256] = { 0 };
    double h = 0.0;
    size_t i;

    if (!p || len == 0) return 0.0;

    for (i = 0; i < len; i++) counts[p[i]]++;

    for (i = 0; i < 256; i++) {
        if (counts[i] == 0) continue;
        double pr = (double)counts[i] / (double)len;
        h -= pr * log2(pr);
    }
    return h;   /* 0..8 */
}

double WqeEntropyHist(const double *buckets, uint32_t n) {
    double total = 0.0, h = 0.0;
    uint32_t i;
    if (!buckets || n == 0) return 0.0;
    for (i = 0; i < n; i++) total += buckets[i];
    if (total <= 0.0) return 0.0;
    for (i = 0; i < n; i++) {
        if (buckets[i] <= 0.0) continue;
        double pr = buckets[i] / total;
        h -= pr * log2(pr);
    }
    return h;
}

double WqeKLDivergence(const double *P, const double *Q, uint32_t n) {
    double d = 0.0;
    uint32_t i;
    if (!P || !Q || n == 0) return 0.0;
    for (i = 0; i < n; i++) {
        double p = P[i] > 1e-12 ? P[i] : 1e-12;
        double q = Q[i] > 1e-12 ? Q[i] : 1e-12;
        d += p * log2(p / q);
    }
    return d;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Basic statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeStatsAccReset(WQE_STATS_ACC *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->min = 1e300;
    s->max = -1e300;
}

VOID WqeStatsAccAdd(WQE_STATS_ACC *s, double v) {
    if (!s) return;
    if (!(v == v)) return;   /* skip NaN */
    s->n++;
    s->sum += v;
    s->sum_sq += v * v;
    if (v < s->min) s->min = v;
    if (v > s->max) s->max = v;
}

VOID WqeStatsAccFinalize(WQE_STATS_ACC *s) {
    if (!s || s->n == 0) return;
    s->mean = s->sum / (double)s->n;
    double var = (s->sum_sq / (double)s->n) - (s->mean * s->mean);
    if (var < 0.0) var = 0.0;
    s->variance = var;
    s->stddev = sqrt(var);
}

double WqeSum(const double *v, uint32_t n) {
    double s = 0.0;
    if (!v) return 0.0;
    for (uint32_t i = 0; i < n; i++) s += v[i];
    return s;
}

double WqeMean(const double *v, uint32_t n) {
    if (!v || n == 0) return 0.0;
    return WqeSum(v, n) / (double)n;
}

double WqeVariance(const double *v, uint32_t n, double mean) {
    double s = 0.0;
    if (!v || n < 2) return 0.0;
    for (uint32_t i = 0; i < n; i++) {
        double d = v[i] - mean;
        s += d * d;
    }
    return s / (double)n;
}

double WqeStddev(const double *v, uint32_t n, double mean) {
    return sqrt(WqeVariance(v, n, mean));
}

double WqeMin(const double *v, uint32_t n) {
    double m = 1e300;
    if (!v || n == 0) return 0.0;
    for (uint32_t i = 0; i < n; i++) if (v[i] < m) m = v[i];
    return m;
}

double WqeMax(const double *v, uint32_t n) {
    double m = -1e300;
    if (!v || n == 0) return 0.0;
    for (uint32_t i = 0; i < n; i++) if (v[i] > m) m = v[i];
    return m;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

double WqeMedian(double *v, uint32_t n) {
    if (!v || n == 0) return 0.0;
    qsort(v, n, sizeof(double), cmp_double);
    if (n & 1) return v[n / 2];
    return (v[n / 2 - 1] + v[n / 2]) * 0.5;
}

double WqePercentile(double *v, uint32_t n, double p) {
    if (!v || n == 0) return 0.0;
    if (p <= 0.0) return WqeMin(v, n);
    if (p >= 1.0) return WqeMax(v, n);
    qsort(v, n, sizeof(double), cmp_double);
    double idx = p * (double)(n - 1);
    uint32_t lo = (uint32_t)idx;
    uint32_t hi = lo + 1 < n ? lo + 1 : lo;
    double frac = idx - (double)lo;
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

double WqeSkewness(const double *v, uint32_t n, double mean, double stddev) {
    double s = 0.0;
    if (!v || n < 3 || stddev <= 1e-12) return 0.0;
    for (uint32_t i = 0; i < n; i++) {
        double d = (v[i] - mean) / stddev;
        s += d * d * d;
    }
    return s / (double)n;
}

double WqeKurtosis(const double *v, uint32_t n, double mean, double stddev) {
    double s = 0.0;
    if (!v || n < 4 || stddev <= 1e-12) return 0.0;
    for (uint32_t i = 0; i < n; i++) {
        double d = (v[i] - mean) / stddev;
        s += d * d * d * d;
    }
    return (s / (double)n) - 3.0;   /* excess kurtosis */
}

double WqeBimodality(const double *v, uint32_t n) {
    if (!v || n < 4) return 0.0;
    double mean = WqeMean(v, n);
    double sd = WqeStddev(v, n, mean);
    if (sd <= 1e-12) return 0.0;
    double sk = WqeSkewness(v, n, mean, sd);
    double ku = WqeKurtosis(v, n, mean, sd);
    double denom = ku + 3.0;
    if (denom < 1e-12) return 0.0;
    return (sk * sk + 1.0) / denom;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Time series
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeAutocorr(const double *v, uint32_t n, uint32_t lag) {
    double mean, num = 0.0, den = 0.0;
    uint32_t i;
    if (!v || n < 2 || lag == 0 || lag >= n) return 0.0;
    mean = WqeMean(v, n);
    for (i = 0; i < n; i++) {
        double d = v[i] - mean;
        den += d * d;
    }
    if (den < 1e-12) return 0.0;
    for (i = 0; i + lag < n; i++) {
        num += (v[i] - mean) * (v[i + lag] - mean);
    }
    return num / den;
}

uint32_t WqeAutocorrPeak(const double *v, uint32_t n,
                          uint32_t min_lag, uint32_t max_lag,
                          double *peak_strength)
{
    uint32_t best_lag = 0;
    double best = 0.0;
    if (!v || n < 4) return 0;
    if (max_lag >= n) max_lag = n - 1;
    if (min_lag < 1) min_lag = 1;

    for (uint32_t lag = min_lag; lag <= max_lag; lag++) {
        double c = WqeAutocorr(v, n, lag);
        if (c > best) {
            best = c;
            best_lag = lag;
        }
    }
    if (peak_strength) *peak_strength = best;
    return best_lag;
}

double WqeHurst(const double *v, uint32_t n) {
    /* R/S analysis on log returns */
    double *logret = NULL;
    double *rs = NULL;
    uint32_t *sizes = NULL;
    uint32_t n_sizes = 0;
    double h = 0.5;
    uint32_t i, s;

    if (!v || n < 16) return 0.5;

    logret = (double *)HeapAlloc(GetProcessHeap(), 0, n * sizeof(double));
    if (!logret) return 0.5;

    /* compute log returns (protect against nonpositive) */
    for (i = 0; i < n; i++) {
        double cur = v[i] <= 0.0 ? 1e-12 : v[i];
        double prev = (i == 0 || v[i-1] <= 0.0) ? 1e-12 : v[i-1];
        logret[i] = log(cur / prev);
    }

    /* try a few window sizes */
    sizes = (uint32_t *)HeapAlloc(GetProcessHeap(), 0,
                                   64 * sizeof(uint32_t));
    if (!sizes) { HeapFree(GetProcessHeap(), 0, logret); return 0.5; }

    for (s = 8; s <= n / 2 && n_sizes < 64; s *= 2) {
        sizes[n_sizes++] = s;
    }

    rs = (double *)HeapAlloc(GetProcessHeap(), 0,
                              n_sizes * sizeof(double));
    if (!rs) {
        HeapFree(GetProcessHeap(), 0, logret);
        HeapFree(GetProcessHeap(), 0, sizes);
        return 0.5;
    }

    /* for each window size compute mean R/S over all windows */
    for (i = 0; i < n_sizes; i++) {
        uint32_t sz = sizes[i];
        uint32_t nw = n / sz;
        double sum_rs = 0.0;
        uint32_t w;
        for (w = 0; w < nw; w++) {
            const double *seg = logret + w * sz;
            double m = WqeMean(seg, sz);
            double cum = 0.0, mn = 1e300, mx = -1e300, var = 0.0;
            uint32_t j;
            for (j = 0; j < sz; j++) {
                cum += (seg[j] - m);
                if (cum < mn) mn = cum;
                if (cum > mx) mx = cum;
                var += (seg[j] - m) * (seg[j] - m);
            }
            var /= (double)sz;
            double sd = sqrt(var);
            if (sd > 1e-12 && mx > mn) {
                sum_rs += (mx - mn) / sd;
            }
        }
        rs[i] = nw > 0 ? sum_rs / (double)nw : 0.0;
    }

    /* linear regression of log(RS) vs log(size) */
    {
        double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
        uint32_t cnt = 0;
        for (i = 0; i < n_sizes; i++) {
            if (rs[i] <= 0.0) continue;
            double x = log((double)sizes[i]);
            double y = log(rs[i]);
            sx += x; sy += y; sxx += x * x; sxy += x * y;
            cnt++;
        }
        if (cnt >= 2) {
            double denom = cnt * sxx - sx * sx;
            if (denom > 1e-12) {
                h = (cnt * sxy - sx * sy) / denom;
            }
        }
    }

    if (h < 0.0) h = 0.0;
    if (h > 1.0) h = 1.0;

    HeapFree(GetProcessHeap(), 0, logret);
    HeapFree(GetProcessHeap(), 0, sizes);
    HeapFree(GetProcessHeap(), 0, rs);
    return h;
}

double WqeCoefVar(const double *v, uint32_t n, double mean) {
    if (!v || n == 0 || mean == 0.0) return 0.0;
    double sd = WqeStddev(v, n, mean);
    return sd / fabs(mean);
}

double WqeRateStability(const double *v, uint32_t n) {
    if (!v || n < 2) return 0.0;
    double m = WqeMean(v, n);
    if (m <= 1e-12) return 0.0;
    double cv = WqeCoefVar(v, n, m);
    double s = 1.0 - cv;
    if (s < 0.0) s = 0.0;
    if (s > 1.0) s = 1.0;
    return s;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Histogram
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeHistogramInit(WQE_HISTOGRAM *h, uint32_t buckets,
                             uint32_t lo, uint32_t hi)
{
    uint32_t i;
    if (!h || buckets == 0 || buckets > WQE_MAX_HISTOGRAM_BUCKETS)
        return WQE_ERR_PARAM;
    if (hi <= lo) hi = lo + 1;

    memset(h, 0, sizeof(*h));
    h->bucket_count = buckets;
    h->min = lo;
    h->max = hi;

    /* linear edges */
    for (i = 0; i <= buckets; i++) {
        h->bucket_edges[i] = lo +
            (uint32_t)(((uint64_t)(hi - lo) * i) / buckets);
    }
    h->bucket_edges[0] = lo;
    h->bucket_edges[buckets] = hi;
    return WQE_OK;
}

VOID WqeHistogramReset(WQE_HISTOGRAM *h) {
    if (!h) return;
    memset(h->counts, 0, sizeof(h->counts));
    h->total = 0;
    h->sum = 0;
}

VOID WqeHistogramAdd(WQE_HISTOGRAM *h, uint32_t value) {
    uint32_t i;
    if (!h || h->bucket_count == 0) return;

    h->total++;
    h->sum += value;

    if (value <= h->bucket_edges[0]) {
        h->counts[0]++;
        return;
    }
    if (value >= h->bucket_edges[h->bucket_count]) {
        h->counts[h->bucket_count - 1]++;
        return;
    }
    for (i = 1; i < h->bucket_count; i++) {
        if (value < h->bucket_edges[i]) {
            h->counts[i - 1]++;
            return;
        }
    }
    h->counts[h->bucket_count - 1]++;
}

VOID WqeHistogramDecayInit(WQE_HISTOGRAM_DECAY *h,
                            uint32_t buckets,
                            uint32_t lo, uint32_t hi, double decay)
{
    if (!h) return;
    WqeHistogramInit(&h->h, buckets, lo, hi);
    h->decay = (decay > 0.0 && decay < 1.0) ? decay : 0.95;
    h->tick_count = 0;
}

VOID WqeHistogramDecayAdd(WQE_HISTOGRAM_DECAY *h, uint32_t value) {
    if (!h) return;
    WqeHistogramAdd(&h->h, value);
}

VOID WqeHistogramDecayTick(WQE_HISTOGRAM_DECAY *h) {
    uint32_t i;
    if (!h) return;
    for (i = 0; i < h->h.bucket_count; i++) {
        h->h.counts[i] = (uint64_t)((double)h->h.counts[i] * h->decay);
    }
    h->h.total = (uint64_t)((double)h->h.total * h->decay);
    h->h.sum = (uint64_t)((double)h->h.sum * h->decay);
    h->tick_count++;
}

double WqeHistogramDecayMean(const WQE_HISTOGRAM_DECAY *h) {
    if (!h || h->h.total == 0) return 0.0;
    return (double)h->h.sum / (double)h->h.total;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Sliding window
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeWindowInit(WQE_WINDOW *w, double *storage, uint32_t cap) {
    if (!w || !storage || cap == 0) return WQE_ERR_PARAM;
    memset(w, 0, sizeof(*w));
    w->buf = storage;
    w->cap = cap;
    return WQE_OK;
}

VOID WqeWindowReset(WQE_WINDOW *w) {
    if (!w) return;
    memset(w->buf, 0, w->cap * sizeof(double));
    w->head = 0;
    w->count = 0;
    w->sum = 0.0;
    w->sum_sq = 0.0;
    w->min_val = 1e300;
    w->max_val = -1e300;
}

VOID WqeWindowPush(WQE_WINDOW *w, double v) {
    if (!w || w->cap == 0) return;
    if (w->count < w->cap) {
        w->buf[w->head] = v;
        w->head = (w->head + 1) % w->cap;
        w->count++;
        w->sum += v;
        w->sum_sq += v * v;
        if (v < w->min_val) w->min_val = v;
        if (v > w->max_val) w->max_val = v;
    } else {
        double old = w->buf[w->head];
        w->buf[w->head] = v;
        w->head = (w->head + 1) % w->cap;
        w->sum += v - old;
        w->sum_sq += v * v - old * old;
        /* min/max may be stale; recompute periodically or accept approximate */
        if (v < w->min_val) w->min_val = v;
        if (v > w->max_val) w->max_val = v;
        if (old == w->min_val && v > old) {
            /* recompute min */
            double m = 1e300;
            for (uint32_t i = 0; i < w->cap; i++) {
                if (w->buf[i] < m) m = w->buf[i];
            }
            w->min_val = m;
        }
        if (old == w->max_val && v < old) {
            double m = -1e300;
            for (uint32_t i = 0; i < w->cap; i++) {
                if (w->buf[i] > m) m = w->buf[i];
            }
            w->max_val = m;
        }
    }
}

uint32_t WqeWindowCount(const WQE_WINDOW *w) {
    return w ? w->count : 0;
}

double WqeWindowMean(const WQE_WINDOW *w) {
    if (!w || w->count == 0) return 0.0;
    return w->sum / (double)w->count;
}

double WqeWindowVariance(const WQE_WINDOW *w) {
    if (!w || w->count == 0) return 0.0;
    double m = WqeWindowMean(w);
    double v = (w->sum_sq / (double)w->count) - m * m;
    return v < 0.0 ? 0.0 : v;
}

double WqeWindowStddev(const WQE_WINDOW *w) {
    return sqrt(WqeWindowVariance(w));
}

double WqeWindowMin(const WQE_WINDOW *w) {
    return (w && w->count > 0) ? w->min_val : 0.0;
}

double WqeWindowMax(const WQE_WINDOW *w) {
    return (w && w->count > 0) ? w->max_val : 0.0;
}

double WqeWindowAt(const WQE_WINDOW *w, uint32_t idx) {
    if (!w || idx >= w->count) return 0.0;
    uint32_t start = (w->count < w->cap) ? 0 : w->head;
    return w->buf[(start + idx) % w->cap];
}

uint32_t WqeWindowCopy(const WQE_WINDOW *w, double *out, uint32_t max) {
    uint32_t n, i;
    if (!w || !out || w->count == 0) return 0;
    n = w->count < max ? w->count : max;
    for (i = 0; i < n; i++) out[i] = WqeWindowAt(w, i);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — EWMA
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeEwmaInit(WQE_EWMA *e, double alpha) {
    if (!e) return;
    e->alpha = (alpha > 0.0 && alpha <= 1.0) ? alpha : 0.125;
    e->value = 0.0;
    e->initialized = 0;
}

VOID WqeEwmaReset(WQE_EWMA *e) {
    if (!e) return;
    e->value = 0.0;
    e->initialized = 0;
}

double WqeEwmaUpdate(WQE_EWMA *e, double sample) {
    if (!e) return 0.0;
    if (!e->initialized) {
        e->value = sample;
        e->initialized = 1;
    } else {
        e->value = e->alpha * sample + (1.0 - e->alpha) * e->value;
    }
    return e->value;
}

double WqeEwmaGet(const WQE_EWMA *e) {
    return e ? e->value : 0.0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Token bucket math (Q16)
 * ═══════════════════════════════════════════════════════════════════════ */

uint64_t WqeTokenRefill(uint64_t tokens_q16, uint64_t rate_q16,
                         uint32_t elapsed_ms, uint64_t cap_q16)
{
    uint64_t add = rate_q16 * (uint64_t)elapsed_ms;
    uint64_t t = tokens_q16 + add;
    if (t > cap_q16) t = cap_q16;
    return t;
}

int WqeTokenConsume(uint64_t *tokens_q16, uint64_t need_q16) {
    if (!tokens_q16) return 0;
    if (*tokens_q16 < need_q16) return 0;
    *tokens_q16 -= need_q16;
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — String helpers
 * ═══════════════════════════════════════════════════════════════════════ */

size_t WqeStrCopy(char *dst, size_t dst_sz, const char *src) {
    size_t n = 0;
    if (!dst || dst_sz == 0) return 0;
    if (!src) { dst[0] = 0; return 0; }
    while (n + 1 < dst_sz && src[n]) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = 0;
    return n;
}

size_t WqeStrCopyN(char *dst, size_t dst_sz, const char *src, size_t src_n) {
    size_t n = 0;
    if (!dst || dst_sz == 0) return 0;
    if (!src) { dst[0] = 0; return 0; }
    while (n + 1 < dst_sz && n < src_n && src[n]) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = 0;
    return n;
}

size_t WqeStrCat(char *dst, size_t dst_sz, const char *src) {
    size_t cur = 0;
    size_t add = 0;
    if (!dst || dst_sz == 0) return 0;
    while (cur + 1 < dst_sz && dst[cur]) cur++;
    if (!src) return cur;
    while (cur + 1 < dst_sz && src[add]) {
        dst[cur++] = src[add++];
    }
    dst[cur] = 0;
    return cur;
}

size_t WqeStrTrim(char *s) {
    size_t n, start = 0, end;
    if (!s) return 0;
    n = strlen(s);
    while (start < n && (s[start] == ' ' || s[start] == '\t' ||
                          s[start] == '\r' || s[start] == '\n')) start++;
    end = n;
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' ||
                            s[end - 1] == '\r' || s[end - 1] == '\n')) end--;
    if (start > 0) memmove(s, s + start, end - start);
    s[end - start] = 0;
    return end - start;
}

uint32_t WqeStrSplit(char *s, char sep, char *out[], uint32_t max_items) {
    uint32_t n = 0;
    char *p;
    if (!s || !out || max_items == 0) return 0;

    p = s;
    while (*p && n < max_items) {
        /* skip leading seps */
        while (*p == sep) { *p = 0; p++; }
        if (!*p) break;
        out[n++] = p;
        while (*p && *p != sep) p++;
    }
    return n;
}

int WqeStrCaseCmp(const char *a, const char *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int WqeStrCaseCmpN(const char *a, const char *b, size_t n) {
    if (n == 0) return 0;
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    for (size_t i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        if (ca == 0) break;
    }
    return 0;
}

const char *WqeStrCaseStr(const char *haystack, const char *needle) {
    size_t nlen;
    if (!haystack || !needle) return NULL;
    nlen = strlen(needle);
    if (nlen == 0) return haystack;
    while (*haystack) {
        if (WqeStrCaseCmpN(haystack, needle, nlen) == 0) return haystack;
        haystack++;
    }
    return NULL;
}

int WqeStrStartsWith(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    while (*prefix) {
        if (*s != *prefix) return 0;
        s++; prefix++;
    }
    return 1;
}

int WqeStrStartsWithI(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    while (*prefix) {
        char a = *s, b = *prefix;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
        s++; prefix++;
    }
    return 1;
}

int WqeStrEndsWith(const char *s, const char *suffix) {
    size_t ls, lf;
    if (!s || !suffix) return 0;
    ls = strlen(s);
    lf = strlen(suffix);
    if (lf > ls) return 0;
    return memcmp(s + ls - lf, suffix, lf) == 0;
}

int WqeWildcardMatch(const char *pattern, const char *str) {
    if (!pattern || !str) return 0;

    while (*pattern) {
        if (*pattern == '*') {
            while (*pattern == '*') pattern++;
            if (!*pattern) return 1;
            while (*str) {
                if (WqeWildcardMatch(pattern, str)) return 1;
                str++;
            }
            return 0;
        }
        if (*pattern == '?') {
            if (!*str) return 0;
            pattern++; str++;
            continue;
        }
        if (*pattern != *str) return 0;
        pattern++; str++;
    }
    return *str == 0;
}

int WqeWildcardMatchI(const char *pattern, const char *str) {
    if (!pattern || !str) return 0;
    while (*pattern) {
        if (*pattern == '*') {
            while (*pattern == '*') pattern++;
            if (!*pattern) return 1;
            while (*str) {
                if (WqeWildcardMatchI(pattern, str)) return 1;
                str++;
            }
            return 0;
        }
        if (*pattern == '?') {
            if (!*str) return 0;
            pattern++; str++;
            continue;
        }
        char a = *pattern, b = *str;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
        pattern++; str++;
    }
    return *str == 0;
}

int WqeMatchAnyPattern(const char *csv_patterns, const char *str) {
    char buf[1024];
    char *parts[32];
    uint32_t n, i;
    if (!csv_patterns || !str) return -1;
    WqeStrCopy(buf, sizeof(buf), csv_patterns);
    n = WqeStrSplit(buf, ',', parts, 32);
    for (i = 0; i < n; i++) {
        WqeStrTrim(parts[i]);
        if (WqeWildcardMatchI(parts[i], str)) return (int)i;
    }
    return -1;
}

int WqeParseBool(const char *s, int *out) {
    if (!s || !out) return -1;
    if (WqeStrCaseCmp(s, "1") == 0 ||
        WqeStrCaseCmp(s, "true") == 0 ||
        WqeStrCaseCmp(s, "yes") == 0 ||
        WqeStrCaseCmp(s, "on") == 0) {
        *out = 1; return 0;
    }
    if (WqeStrCaseCmp(s, "0") == 0 ||
        WqeStrCaseCmp(s, "false") == 0 ||
        WqeStrCaseCmp(s, "no") == 0 ||
        WqeStrCaseCmp(s, "off") == 0) {
        *out = 0; return 0;
    }
    return -1;
}

int WqeParseInt64(const char *s, int64_t *out) {
    char *end;
    long long v;
    if (!s || !out) return -1;
    errno = 0;
    v = _strtoi64(s, &end, 0);
    if (end == s || errno != 0) return -1;
    while (*end == ' ' || *end == '\t') end++;
    if (*end) return -1;
    *out = (int64_t)v;
    return 0;
}

int WqeParseUint64(const char *s, uint64_t *out) {
    char *end;
    unsigned long long v;
    if (!s || !out) return -1;
    errno = 0;
    v = _strtoui64(s, &end, 0);
    if (end == s || errno != 0) return -1;
    while (*end == ' ' || *end == '\t') end++;
    if (*end) return -1;
    *out = (uint64_t)v;
    return 0;
}

int WqeParseUint32(const char *s, uint32_t *out) {
    uint64_t v;
    if (WqeParseUint64(s, &v) != 0) return -1;
    if (v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

int WqeParsePercent(const char *s, uint32_t *out) {
    char buf[32];
    size_t n;
    if (!s || !out) return -1;
    WqeStrCopy(buf, sizeof(buf), s);
    n = strlen(buf);
    while (n > 0 && (buf[n-1] == '%' || buf[n-1] == ' ')) buf[--n] = 0;
    if (WqeParseUint32(buf, out) != 0) return -1;
    if (*out > 100) *out = 100;
    return 0;
}

int WqeParseDuration(const char *s, uint32_t *out_ms) {
    char buf[32];
    size_t n;
    double v;
    char unit[4] = {0};
    if (!s || !out_ms) return -1;
    WqeStrCopy(buf, sizeof(buf), s);
    n = strlen(buf);
    while (n > 0 && (buf[n-1] == ' ' || buf[n-1] == '\t')) buf[--n] = 0;
    if (n == 0) return -1;

    /* extract unit suffix */
    int unit_pos = -1;
    if (n >= 2) {
        if (WqeStrCaseCmpN(buf + n - 2, "ms", 2) == 0) {
            unit_pos = (int)(n - 2);
            WqeStrCopy(unit, sizeof(unit), "ms");
        } else if (WqeStrCaseCmpN(buf + n - 2, "us", 2) == 0) {
            unit_pos = (int)(n - 2);
            WqeStrCopy(unit, sizeof(unit), "us");
        }
    }
    if (unit_pos < 0 && n >= 1) {
        if (buf[n-1] == 's' || buf[n-1] == 'S') {
            unit_pos = (int)(n - 1);
            WqeStrCopy(unit, sizeof(unit), "s");
        } else if (buf[n-1] == 'm' || buf[n-1] == 'M') {
            unit_pos = (int)(n - 1);
            WqeStrCopy(unit, sizeof(unit), "m");
        } else if (buf[n-1] == 'h' || buf[n-1] == 'H') {
            unit_pos = (int)(n - 1);
            WqeStrCopy(unit, sizeof(unit), "h");
        }
    }
    if (unit_pos > 0) buf[unit_pos] = 0;

    if (WqeStrTrim(buf), sscanf_s(buf, "%lf", &v) != 1) return -1;

    double ms = v;
    if (WqeStrCaseCmp(unit, "us") == 0) ms = v / 1000.0;
    else if (WqeStrCaseCmp(unit, "s") == 0) ms = v * 1000.0;
    else if (WqeStrCaseCmp(unit, "m") == 0) ms = v * 60000.0;
    else if (WqeStrCaseCmp(unit, "h") == 0) ms = v * 3600000.0;
    else if (WqeStrCaseCmp(unit, "ms") == 0) ms = v;
    /* no unit → assume ms */

    if (ms < 0.0) return -1;
    if (ms > (double)UINT32_MAX) ms = (double)UINT32_MAX;
    *out_ms = (uint32_t)ms;
    return 0;
}

int WqeParseRate(const char *s, uint32_t *out_kbps) {
    char buf[32];
    size_t n;
    double v;
    double kbps;
    if (!s || !out_kbps) return -1;
    WqeStrCopy(buf, sizeof(buf), s);
    n = strlen(buf);
    while (n > 0 && buf[n-1] == ' ') buf[--n] = 0;

    /* find suffix */
    double mult = 1.0;
    if (n >= 4 && WqeStrCaseCmpN(buf + n - 4, "kbps", 4) == 0) {
        mult = 1.0;      buf[n-4] = 0;
    } else if (n >= 4 && WqeStrCaseCmpN(buf + n - 4, "mbps", 4) == 0) {
        mult = 1000.0;   buf[n-4] = 0;
    } else if (n >= 4 && WqeStrCaseCmpN(buf + n - 4, "gbps", 4) == 0) {
        mult = 1000000.0; buf[n-4] = 0;
    } else if (n >= 3 && WqeStrCaseCmpN(buf + n - 3, "bps", 3) == 0) {
        mult = 0.001;    buf[n-3] = 0;
    }

    WqeStrTrim(buf);
    if (sscanf_s(buf, "%lf", &v) != 1) return -1;
    kbps = v * mult;
    if (kbps < 0.0) return -1;
    if (kbps > (double)UINT32_MAX) kbps = (double)UINT32_MAX;
    *out_kbps = (uint32_t)kbps;
    return 0;
}

int WqeParseBytes(const char *s, uint32_t *out_bytes) {
    char buf[32];
    size_t n;
    double v;
    double mult = 1.0;
    if (!s || !out_bytes) return -1;
    WqeStrCopy(buf, sizeof(buf), s);
    n = strlen(buf);
    while (n > 0 && buf[n-1] == ' ') buf[--n] = 0;

    if (n >= 2 && WqeStrCaseCmpN(buf + n - 2, "kb", 2) == 0) {
        mult = 1024.0; buf[n-2] = 0;
    } else if (n >= 2 && WqeStrCaseCmpN(buf + n - 2, "mb", 2) == 0) {
        mult = 1024.0 * 1024.0; buf[n-2] = 0;
    } else if (n >= 2 && WqeStrCaseCmpN(buf + n - 2, "gb", 2) == 0) {
        mult = 1024.0 * 1024.0 * 1024.0; buf[n-2] = 0;
    } else if (n >= 1 && (buf[n-1] == 'b' || buf[n-1] == 'B')) {
        buf[n-1] = 0;
    }

    WqeStrTrim(buf);
    if (sscanf_s(buf, "%lf", &v) != 1) return -1;
    v *= mult;
    if (v < 0.0) return -1;
    if (v > (double)UINT32_MAX) v = (double)UINT32_MAX;
    *out_bytes = (uint32_t)v;
    return 0;
}

int WqeHexEncode(const void *data, size_t len, char *out,
                  size_t out_sz, int uppercase)
{
    static const char lo[] = "0123456789abcdef";
    static const char up[] = "0123456789ABCDEF";
    const char *tbl = uppercase ? up : lo;
    const uint8_t *p = (const uint8_t *)data;
    size_t i;

    if (!data || !out || out_sz < len * 2 + 1) return -1;
    for (i = 0; i < len; i++) {
        out[i*2]     = tbl[(p[i] >> 4) & 0xF];
        out[i*2 + 1] = tbl[p[i] & 0xF];
    }
    out[len*2] = 0;
    return (int)(len * 2);
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int WqeHexDecode(const char *hex, void *out, size_t out_sz) {
    size_t n, i;
    uint8_t *p = (uint8_t *)out;
    if (!hex || !out) return -1;
    n = strlen(hex);
    if (n % 2 != 0) return -1;
    if (n / 2 > out_sz) return -1;
    for (i = 0; i < n; i += 2) {
        int hi = hex_nibble(hex[i]);
        int lo = hex_nibble(hex[i+1]);
        if (hi < 0 || lo < 0) return -1;
        p[i/2] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(n / 2);
}

/* Base64 */
static const char b64_chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int WqeBase64Encode(const void *data, size_t len, char *out, size_t out_sz) {
    const uint8_t *p = (const uint8_t *)data;
    size_t need = ((len + 2) / 3) * 4 + 1;
    size_t i = 0, o = 0;
    if (!data || !out) return -1;
    if (out_sz < need) return -1;

    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)p[i] << 16) |
                     ((uint32_t)p[i+1] << 8) |
                     (uint32_t)p[i+2];
        out[o++] = b64_chars[(v >> 18) & 0x3F];
        out[o++] = b64_chars[(v >> 12) & 0x3F];
        out[o++] = b64_chars[(v >>  6) & 0x3F];
        out[o++] = b64_chars[v & 0x3F];
        i += 3;
    }
    if (i + 1 == len) {
        uint32_t v = (uint32_t)p[i] << 16;
        out[o++] = b64_chars[(v >> 18) & 0x3F];
        out[o++] = b64_chars[(v >> 12) & 0x3F];
        out[o++] = '=';
        out[o++] = '=';
    } else if (i + 2 == len) {
        uint32_t v = ((uint32_t)p[i] << 16) | ((uint32_t)p[i+1] << 8);
        out[o++] = b64_chars[(v >> 18) & 0x3F];
        out[o++] = b64_chars[(v >> 12) & 0x3F];
        out[o++] = b64_chars[(v >>  6) & 0x3F];
        out[o++] = '=';
    }
    out[o] = 0;
    return (int)o;
}

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int WqeBase64Decode(const char *in, void *out, size_t out_sz) {
    size_t n, i = 0, o = 0;
    uint8_t *p = (uint8_t *)out;
    if (!in || !out) return -1;
    n = strlen(in);
    while (i + 4 <= n) {
        int a = b64_val(in[i]);
        int b = b64_val(in[i+1]);
        int c = (in[i+2] == '=') ? 0 : b64_val(in[i+2]);
        int d = (in[i+3] == '=') ? 0 : b64_val(in[i+3]);
        if (a < 0 || b < 0 || c < 0 || d < 0) return -1;
        uint32_t v = ((uint32_t)a << 18) |
                     ((uint32_t)b << 12) |
                     ((uint32_t)c <<  6) |
                     (uint32_t)d;
        if (o >= out_sz) return -1;
        p[o++] = (uint8_t)((v >> 16) & 0xFF);
        if (in[i+2] != '=') {
            if (o >= out_sz) return -1;
            p[o++] = (uint8_t)((v >> 8) & 0xFF);
        }
        if (in[i+3] != '=') {
            if (o >= out_sz) return -1;
            p[o++] = (uint8_t)(v & 0xFF);
        }
        i += 4;
    }
    return (int)o;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — MD5 (for JA3 only)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct {
    uint32_t state[4];
    uint64_t count;
    uint8_t  buffer[64];
} MD5_CTX;

static const uint32_t md5_K[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,
    0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,
    0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,
    0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,
    0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,
    0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,
    0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,
    0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,
    0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391,
};

static const uint8_t md5_S[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21,
};

static uint32_t rotl32(uint32_t x, int c) {
    return (x << c) | (x >> (32 - c));
}

static void md5_transform(MD5_CTX *ctx, const uint8_t block[64]) {
    uint32_t a = ctx->state[0], b = ctx->state[1];
    uint32_t c = ctx->state[2], d = ctx->state[3];
    uint32_t M[16];
    uint32_t F, g, tmp;
    int i;

    for (i = 0; i < 16; i++) {
        M[i] = (uint32_t)block[i*4] |
               ((uint32_t)block[i*4+1] << 8) |
               ((uint32_t)block[i*4+2] << 16) |
               ((uint32_t)block[i*4+3] << 24);
    }

    for (i = 0; i < 64; i++) {
        if (i < 16)      { F = (b & c) | ((~b) & d);      g = (uint32_t)i; }
        else if (i < 32) { F = (d & b) | ((~d) & c);      g = (5u*i + 1u) & 15; }
        else if (i < 48) { F = b ^ c ^ d;                  g = (3u*i + 5u) & 15; }
        else             { F = c ^ (b | (~d));             g = (7u*i) & 15; }

        F = F + a + md5_K[i] + M[g];
        a = d;
        d = c;
        c = b;
        b = b + rotl32(F, md5_S[i]);
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
}

static void md5_init(MD5_CTX *ctx) {
    ctx->count = 0;
    ctx->state[0] = 0x67452301;
    ctx->state[1] = 0xefcdab89;
    ctx->state[2] = 0x98badcfe;
    ctx->state[3] = 0x10325476;
}

static void md5_update(MD5_CTX *ctx, const uint8_t *data, size_t len) {
    size_t idx = (size_t)(ctx->count & 63);
    size_t part;
    ctx->count += len;

    if (idx) {
        part = 64 - idx;
        if (len < part) {
            memcpy(ctx->buffer + idx, data, len);
            return;
        }
        memcpy(ctx->buffer + idx, data, part);
        md5_transform(ctx, ctx->buffer);
        data += part;
        len  -= part;
    }
    while (len >= 64) {
        md5_transform(ctx, data);
        data += 64;
        len  -= 64;
    }
    if (len) memcpy(ctx->buffer, data, len);
}

static void md5_final(MD5_CTX *ctx, uint8_t out[16]) {
    uint8_t pad[72];
    size_t idx = (size_t)(ctx->count & 63);
    uint64_t bitlen = ctx->count * 8;
    size_t padlen;
    uint32_t i;

    pad[0] = 0x80;
    memset(pad + 1, 0, sizeof(pad) - 1);

    /* pad to 56 mod 64 */
    padlen = (idx < 56) ? (56 - idx) : (120 - idx);
    md5_update(ctx, pad, padlen);

    uint8_t lenbuf[8];
    for (i = 0; i < 8; i++) lenbuf[i] = (uint8_t)((bitlen >> (8*i)) & 0xFF);
    md5_update(ctx, lenbuf, 8);

    for (i = 0; i < 4; i++) {
        out[i*4]     = (uint8_t)(ctx->state[i] & 0xFF);
        out[i*4 + 1] = (uint8_t)((ctx->state[i] >>  8) & 0xFF);
        out[i*4 + 2] = (uint8_t)((ctx->state[i] >> 16) & 0xFF);
        out[i*4 + 3] = (uint8_t)((ctx->state[i] >> 24) & 0xFF);
    }
}

WQE_STATUS WqeMd5(const void *data, size_t len, uint8_t out[16]) {
    MD5_CTX ctx;
    if (!data || !out) return WQE_ERR_PARAM;
    md5_init(&ctx);
    md5_update(&ctx, (const uint8_t *)data, len);
    md5_final(&ctx, out);
    return WQE_OK;
}

WQE_STATUS WqeMd5Hex(const void *data, size_t len, char out[33]) {
    uint8_t d[16];
    WQE_STATUS s = WqeMd5(data, len, d);
    if (s != WQE_OK) return s;
    WqeHexEncode(d, 16, out, 33, 0);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SHA-256 (FIPS 180-4)
 *
 *  Added so JA4 fingerprinting can be computed. Same self-contained,
 *  no-external-deps style as the MD5 block above.
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buffer[64];
    size_t   buflen;
} SHA256_CTX;

static const uint32_t sha256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define SHA256_ROTR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))
#define SHA256_CH(x,y,z)  (((x) & (y)) ^ (~(x) & (z)))
#define SHA256_MAJ(x,y,z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define SHA256_EP0(x)  (SHA256_ROTR(x,2)  ^ SHA256_ROTR(x,13) ^ SHA256_ROTR(x,22))
#define SHA256_EP1(x)  (SHA256_ROTR(x,6)  ^ SHA256_ROTR(x,11) ^ SHA256_ROTR(x,25))
#define SHA256_SIG0(x) (SHA256_ROTR(x,7)  ^ SHA256_ROTR(x,18) ^ ((x) >> 3))
#define SHA256_SIG1(x) (SHA256_ROTR(x,17) ^ SHA256_ROTR(x,19) ^ ((x) >> 10))

static void sha256_transform(SHA256_CTX *ctx, const uint8_t block[64]) {
    uint32_t a, b, c, d, e, f, g, h, t1, t2;
    uint32_t m[64];
    uint32_t i;

    for (i = 0; i < 16; i++) {
        m[i] = ((uint32_t)block[i*4]   << 24) |
               ((uint32_t)block[i*4+1] << 16) |
               ((uint32_t)block[i*4+2] <<  8) |
               ((uint32_t)block[i*4+3]);
    }
    for (; i < 64; i++) {
        m[i] = SHA256_SIG1(m[i-2]) + m[i-7] + SHA256_SIG0(m[i-15]) + m[i-16];
    }

    a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
    e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];

    for (i = 0; i < 64; i++) {
        t1 = h + SHA256_EP1(e) + SHA256_CH(e,f,g) + sha256_K[i] + m[i];
        t2 = SHA256_EP0(a) + SHA256_MAJ(a,b,c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(SHA256_CTX *ctx) {
    ctx->bitlen = 0;
    ctx->buflen = 0;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(SHA256_CTX *ctx, const uint8_t *data, size_t len) {
    size_t i;
    for (i = 0; i < len; i++) {
        ctx->buffer[ctx->buflen++] = data[i];
        if (ctx->buflen == 64) {
            sha256_transform(ctx, ctx->buffer);
            ctx->bitlen += 512;
            ctx->buflen = 0;
        }
    }
}

static void sha256_final(SHA256_CTX *ctx, uint8_t out[32]) {
    uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buflen * 8u;
    size_t i;
    uint8_t pad[64];
    uint8_t lenbuf[8];

    /* append 0x80 */
    ctx->buffer[ctx->buflen++] = 0x80;
    if (ctx->buflen > 56) {
        while (ctx->buflen < 64) ctx->buffer[ctx->buflen++] = 0;
        sha256_transform(ctx, ctx->buffer);
        ctx->buflen = 0;
    }
    while (ctx->buflen < 56) ctx->buffer[ctx->buflen++] = 0;

    for (i = 0; i < 8; i++)
        lenbuf[i] = (uint8_t)(total_bits >> (56 - i*8));
    for (i = 0; i < 8; i++) ctx->buffer[56 + i] = lenbuf[i];

    sha256_transform(ctx, ctx->buffer);

    for (i = 0; i < 4; i++) {
        out[i*4 + 0] = (uint8_t)(ctx->state[0] >> (24 - i*8));
        out[i*4 + 1] = (uint8_t)(ctx->state[1] >> (24 - i*8));
        out[i*4 + 2] = (uint8_t)(ctx->state[2] >> (24 - i*8));
        out[i*4 + 3] = (uint8_t)(ctx->state[3] >> (24 - i*8));
    }
    for (i = 0; i < 4; i++) {
        out[16 + i*4 + 0] = (uint8_t)(ctx->state[4] >> (24 - i*8));
        out[16 + i*4 + 1] = (uint8_t)(ctx->state[5] >> (24 - i*8));
        out[16 + i*4 + 2] = (uint8_t)(ctx->state[6] >> (24 - i*8));
        out[16 + i*4 + 3] = (uint8_t)(ctx->state[7] >> (24 - i*8));
    }

    /* avoid "pad set but not used" warnings on some toolchains */
    (VOID)pad;
}

WQE_STATUS WqeSha256(const void *data, size_t len, uint8_t out[32]) {
    SHA256_CTX ctx;
    if (!data || !out) return WQE_ERR_PARAM;
    sha256_init(&ctx);
    sha256_update(&ctx, (const uint8_t *)data, len);
    sha256_final(&ctx, out);
    return WQE_OK;
}

WQE_STATUS WqeSha256Hex(const void *data, size_t len, char out[65]) {
    uint8_t d[32];
    WQE_STATUS s = WqeSha256(data, len, d);
    if (s != WQE_OK) return s;
    WqeHexEncode(d, 32, out, 65, 0);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — IP helpers
 * ═══════════════════════════════════════════════════════════════════════ */

size_t WqeFormatIp(uint32_t ip, char *buf, size_t buf_sz) {
    if (!buf || buf_sz < 16) return 0;
    return (size_t)_snprintf_s(buf, buf_sz, _TRUNCATE,
        "%u.%u.%u.%u",
        (ip >> 24) & 0xFF, (ip >> 16) & 0xFF,
        (ip >> 8) & 0xFF, ip & 0xFF);
}

size_t WqeFormatIpPort(uint32_t ip, uint16_t port, char *buf, size_t buf_sz) {
    if (!buf || buf_sz < 24) return 0;
    return (size_t)_snprintf_s(buf, buf_sz, _TRUNCATE,
        "%u.%u.%u.%u:%u",
        (ip >> 24) & 0xFF, (ip >> 16) & 0xFF,
        (ip >> 8) & 0xFF, ip & 0xFF, port);
}

int WqeParseIpv4(const char *s, uint32_t *out_ip) {
    unsigned a, b, c, d;
    if (!s || !out_ip) return -1;
    if (sscanf_s(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return -1;
    if (a > 255 || b > 255 || c > 255 || d > 255) return -1;
    *out_ip = (a << 24) | (b << 16) | (c << 8) | d;
    return 0;
}

int WqeParseCidr(const char *s, uint32_t *out_ip, uint32_t *out_mask) {
    char buf[64];
    char *slash;
    uint32_t prefix = 32;
    if (!s || !out_ip || !out_mask) return -1;
    WqeStrCopy(buf, sizeof(buf), s);
    slash = strchr(buf, '/');
    if (slash) {
        *slash = 0;
        prefix = (uint32_t)atoi(slash + 1);
        if (prefix > 32) return -1;
    }
    if (WqeParseIpv4(buf, out_ip) != 0) return -1;
    *out_mask = prefix == 0 ? 0u :
                prefix == 32 ? 0xFFFFFFFFu :
                (0xFFFFFFFFu << (32 - prefix));
    return 0;
}

int WqeCidrMatch(uint32_t ip, uint32_t net, uint32_t mask) {
    return (ip & mask) == (net & mask);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — File I/O
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeReadFileAlloc(const char *path, void **out_data,
                             size_t *out_size)
{
    HANDLE h;
    LARGE_INTEGER sz;
    void *buf;
    DWORD rd;
    if (!path || !out_data || !out_size) return WQE_ERR_PARAM;

    *out_data = NULL;
    *out_size = 0;

    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return WQE_ERR_IO;

    if (!GetFileSizeEx(h, &sz)) {
        CloseHandle(h);
        return WQE_ERR_IO;
    }
    if (sz.QuadPart > (LONGLONG)SIZE_MAX) {
        CloseHandle(h);
        return WQE_ERR_OVERFLOW;
    }

    buf = WqeAlloc((size_t)sz.QuadPart + 1);
    if (!buf) { CloseHandle(h); return WQE_ERR_NOMEM; }

    if (!ReadFile(h, buf, (DWORD)sz.QuadPart, &rd, NULL) ||
        rd != (DWORD)sz.QuadPart) {
        WqeFree(buf);
        CloseHandle(h);
        return WQE_ERR_IO;
    }
    CloseHandle(h);
    ((uint8_t *)buf)[sz.QuadPart] = 0;   /* NUL-terminate for text convenience */

    *out_data = buf;
    *out_size = (size_t)sz.QuadPart;
    return WQE_OK;
}

WQE_STATUS WqeWriteFile(const char *path, const void *data, size_t len) {
    HANDLE h;
    DWORD wr = 0;
    if (!path || (!data && len > 0)) return WQE_ERR_PARAM;

    h = CreateFileA(path, GENERIC_WRITE, 0, NULL,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return WQE_ERR_IO;

    if (len > 0) {
        if (!WriteFile(h, data, (DWORD)len, &wr, NULL) || wr != (DWORD)len) {
            CloseHandle(h);
            return WQE_ERR_IO;
        }
    }
    CloseHandle(h);
    return WQE_OK;
}

WQE_STATUS WqeAppendFile(const char *path, const void *data, size_t len) {
    HANDLE h;
    DWORD wr = 0;
    if (!path || (!data && len > 0)) return WQE_ERR_PARAM;

    h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return WQE_ERR_IO;

    if (len > 0) {
        if (!WriteFile(h, data, (DWORD)len, &wr, NULL) || wr != (DWORD)len) {
            CloseHandle(h);
            return WQE_ERR_IO;
        }
    }
    CloseHandle(h);
    return WQE_OK;
}

int WqeFileExists(const char *path) {
    DWORD attr;
    if (!path) return 0;
    attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return 1;
}

int WqePathDirname(const char *path, char *out, size_t out_sz) {
    const char *p, *last = NULL;
    size_t n;
    if (!path || !out || out_sz == 0) return -1;
    for (p = path; *p; p++) {
        if (*p == '\\' || *p == '/') last = p;
    }
    if (!last) {
        out[0] = 0;
        return 0;
    }
    n = (size_t)(last - path);
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, path, n);
    out[n] = 0;
    return (int)n;
}

int WqePathBasename(const char *path, char *out, size_t out_sz) {
    const char *p, *last = path;
    size_t n;
    if (!path || !out || out_sz == 0) return -1;
    for (p = path; *p; p++) {
        if (*p == '\\' || *p == '/') last = p + 1;
    }
    n = strlen(last);
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, last, n);
    out[n] = 0;
    return (int)n;
}

int WqePathJoin(char *out, size_t out_sz, const char *a, const char *b) {
    size_t la;
    if (!out || !a || !b || out_sz == 0) return -1;
    la = WqeStrCopy(out, out_sz, a);
    if (la > 0 && out[la - 1] != '\\' && out[la - 1] != '/') {
        if (la + 1 < out_sz) {
            out[la++] = '\\';
            out[la] = 0;
        }
    }
    return (int)WqeStrCat(out, out_sz, b);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Memory
 * ═══════════════════════════════════════════════════════════════════════ */

void *WqeAlloc(size_t size) {
    void *p;
    if (size == 0) return NULL;
    p = HeapAlloc(GetProcessHeap(), 0, size);
    if (p) {
        InterlockedExchangeAdd64(&g_util.mem_used, (LONG64)size);
        LONG64 cur = InterlockedCompareExchange64(&g_util.mem_used, 0, 0);
        LONG64 peak = InterlockedCompareExchange64(&g_util.mem_peak, 0, 0);
        while (cur > peak) {
            LONG64 prev = InterlockedCompareExchange64(&g_util.mem_peak,
                                                        cur, peak);
            if (prev == peak) break;
            peak = prev;
        }
    }
    return p;
}

void *WqeAllocZero(size_t size) {
    void *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
    if (p) {
        InterlockedExchangeAdd64(&g_util.mem_used, (LONG64)size);
        LONG64 cur = InterlockedCompareExchange64(&g_util.mem_used, 0, 0);
        LONG64 peak = InterlockedCompareExchange64(&g_util.mem_peak, 0, 0);
        while (cur > peak) {
            LONG64 prev = InterlockedCompareExchange64(&g_util.mem_peak,
                                                        cur, peak);
            if (prev == peak) break;
            peak = prev;
        }
    }
    return p;
}

void *WqeRealloc(void *p, size_t size) {
    if (!p) return WqeAlloc(size);
    if (size == 0) { WqeFree(p); return NULL; }
    SIZE_T old = HeapSize(GetProcessHeap(), 0, p);
    void *np = HeapReAlloc(GetProcessHeap(), 0, p, size);
    if (np && old != (SIZE_T)-1) {
        InterlockedExchangeAdd64(&g_util.mem_used,
            (LONG64)size - (LONG64)old);
    }
    return np;
}

void WqeFree(void *p) {
    if (!p) return;
    SIZE_T sz = HeapSize(GetProcessHeap(), 0, p);
    if (sz != (SIZE_T)-1) {
        InterlockedExchangeAdd64(&g_util.mem_used, -(LONG64)sz);
    }
    HeapFree(GetProcessHeap(), 0, p);
}

size_t WqeMemUsed(VOID) {
    return (size_t)InterlockedCompareExchange64(&g_util.mem_used, 0, 0);
}

size_t WqeMemPeak(VOID) {
    return (size_t)InterlockedCompareExchange64(&g_util.mem_peak, 0, 0);
}

VOID WqeMemResetPeak(VOID) {
    LONG64 cur = InterlockedCompareExchange64(&g_util.mem_used, 0, 0);
    InterlockedExchange64(&g_util.mem_peak, cur);
}

char *WqeStrDup(const char *s) {
    size_t n;
    char *p;
    if (!s) return NULL;
    n = strlen(s) + 1;
    p = (char *)WqeAlloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

char *WqeStrDupN(const char *s, size_t n) {
    char *p;
    if (!s) return NULL;
    p = (char *)WqeAlloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Threading
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct THREAD_WRAP_S {
    WQE_THREAD_FN  fn;
    void          *arg;
    const char    *name;
} THREAD_WRAP;

static DWORD WINAPI thread_trampoline(LPVOID p) {
    THREAD_WRAP *w = (THREAD_WRAP *)p;
    DWORD rc;
    if (w->name) {
        /* set thread description (best effort, Win10+) */
        typedef HRESULT (WINAPI *SetDescFn)(HANDLE, PCWSTR);
        HMODULE k = GetModuleHandleA("kernel32.dll");
        if (k) {
            SetDescFn fn = (SetDescFn)GetProcAddress(k,
                                                     "SetThreadDescription");
            if (fn) {
                WCHAR wname[64];
                MultiByteToWideChar(CP_UTF8, 0, w->name, -1,
                                    wname, 64);
                fn(GetCurrentThread(), wname);
            }
        }
    }
    rc = w->fn(w->arg);
    return rc;
}

WQE_STATUS WqeThreadCreate(WQE_THREAD_FN fn, void *arg,
                             const char *name, HANDLE *out_handle)
{
    THREAD_WRAP *w;
    HANDLE h;
    if (!fn || !out_handle) return WQE_ERR_PARAM;
    w = (THREAD_WRAP *)WqeAllocZero(sizeof(*w));
    if (!w) return WQE_ERR_NOMEM;
    w->fn = fn;
    w->arg = arg;
    w->name = name;

    h = CreateThread(NULL, 0, thread_trampoline, w, 0, NULL);
    if (!h) { WqeFree(w); return WQE_ERR_GENERIC; }
    *out_handle = h;
    return WQE_OK;
}

WQE_STATUS WqeThreadJoin(HANDLE h, uint32_t timeout_ms) {
    DWORD r;
    if (!h) return WQE_ERR_PARAM;
    r = WaitForSingleObject(h, timeout_ms == 0 ? INFINITE : timeout_ms);
    if (r == WAIT_OBJECT_0) {
        CloseHandle(h);
        return WQE_OK;
    }
    if (r == WAIT_TIMEOUT) return WQE_ERR_TIMEOUT;
    return WQE_ERR_GENERIC;
}

VOID WqeThreadSetName(HANDLE thread, const char *name) {
    (VOID)thread; (VOID)name;
    /* Use thread_trampoline approach for new threads */
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — CPU / system
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeCpuCount(VOID) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
}

uint32_t WqeCurrentCpu(VOID) {
    return GetCurrentProcessorNumber();
}

uint64_t WqePhysicalMemoryBytes(VOID) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) return ms.ullTotalPhys;
    return 0;
}

uint32_t WqeProcessId(VOID) {
    return GetCurrentProcessId();
}

uint32_t WqeCurrentThreadId(VOID) {
    return GetCurrentThreadId();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Global init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeUtilInit(const char *log_path, WQE_LOG_LEVEL level) {
    if (g_util.util_initialized) return WQE_OK;
    memset(&g_util, 0, sizeof(g_util));
    g_util.log_file = INVALID_HANDLE_VALUE;

    /* logging */
    WqeLogInit(log_path, level);

    /* rate-limited log */
    InitializeCriticalSection(&g_util.rl_lock);

    /* timer */
    WqeTimerInit();

    /* random */
    WqeRandInit();

    g_util.util_initialized = 1;
    return WQE_OK;
}

VOID WqeUtilShutdown(VOID) {
    if (!g_util.util_initialized) return;

    WqeRandShutdown();
    WqeTimerShutdown();
    DeleteCriticalSection(&g_util.rl_lock);
    WqeLogShutdown();

    g_util.util_initialized = 0;
}