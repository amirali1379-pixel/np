/*
 * windivert_np_fingerprint.c
 *
 * ★ Flow Fingerprint — implementation ★
 *
 * Feature extraction:
 *   1. avg_packet_size = میانگین 64 نمونه آخر
 *   2. avg_interval_us = میانگین 32 فاصله آخر
 *   3. std_dev_interval = انحراف معیار (برای تشخیص burst pattern)
 *   4. packet_rate_pps = packets در پنجره‌ی 1s
 *   5. direction_ratio = C2S_packets / S2C_packets
 *
 * Scoring rules (هر کدوم 0..100):
 *
 *   BULK:
 *     + avg_size > 1000  → +40
 *     + rate > 500 pps   → +30
 *     + direction_ratio > 10  → +30
 *
 *   STREAM:
 *     + avg_size > 800       → +30
 *     + rate 100..1000 pps   → +25
 *     + direction_ratio < 0.2 → +45
 *
 *   BROWSER:
 *     + avg_size 200..800    → +30
 *     + rate 5..100 pps      → +30
 *     + std_dev بالا          → +40
 *
 *   VOICE:
 *     + avg_size 60..200     → +40
 *     + rate 40..80 pps      → +40
 *     + std_dev کم (< 5000)  → +20
 *
 *   GAMING:
 *     + avg_size 40..300     → +35
 *     + rate 15..120 pps     → +35
 *     + direction_ratio 0.5..2 → +30
 *
 *   REALTIME:
 *     + avg_size 40..200     → +30
 *     + rate 60..200 pps     → +40
 *     + std_dev خیلی کم (<3000) → +30
 *
 * Confidence:
 *   - اگه max_score >= 70 → HIGH
 *   - اگه >= 50 → MEDIUM
 *   - اگه >= 30 → LOW
 *   - وگرنه NONE
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_fingerprint.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npfp_hash(const WDNP_FLOW_KEY *k, UINT32 mask)
{
    return WdnpKeyHash(k) & mask;
}

static WDNP_FP_FLOW *npfp_find(WDNP_FINGERPRINT *fp,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 mask = WDNP_FP_BUCKETS - 1;
    UINT32 h    = npfp_hash(k, mask);
    UINT32 i;
    WDNP_FP_FLOW *free_slot = NULL;
    WDNP_FP_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_FP_PROBE_LIMIT; i++) {
        WDNP_FP_FLOW *f = &fp->Flows[(h + i) & mask];

        if (f->InUse && WdnpKeyEqual(&f->Key, k))
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        if (!lru) return NULL;
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (fp->Count > 0) fp->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse         = TRUE;
    free_slot->Key           = *k;
    free_slot->MinPacketSize = 0xFFFF;
    free_slot->FlowStartMs   = WdnpNowMs();
    free_slot->LastSeenMs    = free_slot->FlowStartMs;
    free_slot->WindowStartMs = free_slot->FlowStartMs;
    fp->Count++;
    return free_slot;
}

static UINT16 npfp_avg_size(const WDNP_FP_FLOW *f)
{
    UINT8 i;
    UINT32 sum = 0;
    if (f->SizeCount == 0) return 0;
    for (i = 0; i < f->SizeCount; i++) sum += f->SizeRing[i];
    return (UINT16)(sum / f->SizeCount);
}

static void npfp_interval_stats(const WDNP_FP_FLOW *f,
                                 UINT32 *out_avg,
                                 UINT32 *out_stddev)
{
    UINT8 i;
    UINT64 sum = 0;
    UINT64 sum_sq = 0;
    UINT32 avg;
    double variance;

    *out_avg = 0;
    *out_stddev = 0;

    if (f->IntervalCount == 0) return;

    for (i = 0; i < f->IntervalCount; i++) {
        sum += f->IntervalRing[i];
        sum_sq += (UINT64)f->IntervalRing[i] * f->IntervalRing[i];
    }

    avg = (UINT32)(sum / f->IntervalCount);
    variance = ((double)sum_sq / f->IntervalCount) -
               ((double)avg * avg);
    if (variance < 0) variance = 0;

    *out_avg    = avg;
    *out_stddev = (UINT32)sqrt(variance);
}

static const char *npfp_type_name(WDNP_FP_TYPE t)
{
    switch (t) {
    case WDNP_FP_TYPE_BULK:     return "bulk";
    case WDNP_FP_TYPE_STREAM:   return "stream";
    case WDNP_FP_TYPE_BROWSER:  return "browser";
    case WDNP_FP_TYPE_VOICE:    return "voice";
    case WDNP_FP_TYPE_GAMING:   return "gaming";
    case WDNP_FP_TYPE_REALTIME: return "realtime";
    default:                    return "unknown";
    }
}

static UINT8 npfp_clamp_score(double s)
{
    if (s < 0.0) return 0;
    if (s > 100.0) return 100;
    return (UINT8)s;
}

/* ============================================================ */
/* Classification                                                */
/* ============================================================ */

static VOID npfp_classify(WDNP_FP_FLOW *f, UINT64 now_ms)
{
    UINT16 avg_size;
    UINT32 avg_int, stddev_int;
    UINT32 rate_pps;
    double dir_ratio;

    /* حداقل نمونه */
    if (f->SizeCount < WDNP_FP_MIN_SAMPLES ||
        f->IntervalCount < 4) {
        f->Type       = WDNP_FP_TYPE_UNKNOWN;
        f->Confidence = WDNP_FP_CONF_NONE;
        return;
    }

    avg_size   = npfp_avg_size(f);
    npfp_interval_stats(f, &avg_int, &stddev_int);

    /* rate در پنجره‌ی جاری */
    {
        UINT64 elapsed_ms = now_ms - f->WindowStartMs;
        if (elapsed_ms == 0) elapsed_ms = 1;
        rate_pps = (UINT32)(((UINT64)f->PacketsThisWindow * 1000ULL) / elapsed_ms);
    }

    /* direction ratio */
    if (f->PacketsS2C > 0) {
        dir_ratio = (double)f->PacketsC2S / (double)f->PacketsS2C;
    } else {
        dir_ratio = (double)f->PacketsC2S;
    }

    /* ذخیره برای نمایش */
    f->AvgPacketSize    = avg_size;
    f->AvgIntervalUs    = avg_int;
    f->StdDevIntervalUs = stddev_int;
    f->PacketRatePps    = rate_pps;
    f->DirectionRatio   = dir_ratio;

    /* ---- scores ---- */
    double s_bulk = 0, s_stream = 0, s_browser = 0;
    double s_voice = 0, s_gaming = 0, s_realtime = 0;

    /* BULK */
    if (avg_size > 1000) s_bulk += 40;
    else if (avg_size > 800) s_bulk += 25;
    if (rate_pps > 500) s_bulk += 30;
    else if (rate_pps > 200) s_bulk += 15;
    if (dir_ratio > 10.0) s_bulk += 30;
    else if (dir_ratio > 3.0) s_bulk += 15;

    /* STREAM */
    if (avg_size > 800) s_stream += 30;
    else if (avg_size > 500) s_stream += 15;
    if (rate_pps >= 100 && rate_pps <= 1000) s_stream += 25;
    if (dir_ratio < 0.2) s_stream += 45;
    else if (dir_ratio < 0.5) s_stream += 20;

    /* BROWSER */
    if (avg_size >= 200 && avg_size <= 800) s_browser += 30;
    if (rate_pps >= 5 && rate_pps <= 100) s_browser += 30;
    if (stddev_int > 50000) s_browser += 40;   /* bursty */
    else if (stddev_int > 20000) s_browser += 20;

    /* VOICE */
    if (avg_size >= 60 && avg_size <= 200) s_voice += 40;
    if (rate_pps >= 40 && rate_pps <= 80) s_voice += 40;
    if (stddev_int < 5000) s_voice += 20;

    /* GAMING */
    if (avg_size >= 40 && avg_size <= 300) s_gaming += 35;
    else if (avg_size >= 300 && avg_size <= 500) s_gaming += 15;
    if (rate_pps >= 15 && rate_pps <= 120) s_gaming += 35;
    else if (rate_pps >= 10 && rate_pps <= 200) s_gaming += 15;
    if (dir_ratio >= 0.5 && dir_ratio <= 2.0) s_gaming += 30;
    else if (dir_ratio >= 0.3 && dir_ratio <= 3.0) s_gaming += 15;

    /* REALTIME */
    if (avg_size >= 40 && avg_size <= 200) s_realtime += 30;
    if (rate_pps >= 60 && rate_pps <= 200) s_realtime += 40;
    if (stddev_int < 3000) s_realtime += 30;
    else if (stddev_int < 8000) s_realtime += 15;

    f->ScoreBulk     = npfp_clamp_score(s_bulk);
    f->ScoreStream   = npfp_clamp_score(s_stream);
    f->ScoreBrowser  = npfp_clamp_score(s_browser);
    f->ScoreVoice    = npfp_clamp_score(s_voice);
    f->ScoreGaming   = npfp_clamp_score(s_gaming);
    f->ScoreRealtime = npfp_clamp_score(s_realtime);

    /* ---- انتخاب بهترین ---- */
    {
        UINT8 scores[6] = {
            f->ScoreBulk, f->ScoreStream, f->ScoreBrowser,
            f->ScoreVoice, f->ScoreGaming, f->ScoreRealtime
        };
        WDNP_FP_TYPE types[6] = {
            WDNP_FP_TYPE_BULK, WDNP_FP_TYPE_STREAM, WDNP_FP_TYPE_BROWSER,
            WDNP_FP_TYPE_VOICE, WDNP_FP_TYPE_GAMING, WDNP_FP_TYPE_REALTIME
        };
        UINT8 i;
        UINT8 best_score = 0;
        WDNP_FP_TYPE best_type = WDNP_FP_TYPE_UNKNOWN;

        for (i = 0; i < 6; i++) {
            if (scores[i] > best_score) {
                best_score = scores[i];
                best_type  = types[i];
            }
        }

        f->Type = best_type;

        if (best_score >= 70)      f->Confidence = WDNP_FP_CONF_HIGH;
        else if (best_score >= 50) f->Confidence = WDNP_FP_CONF_MEDIUM;
        else if (best_score >= 30) f->Confidence = WDNP_FP_CONF_LOW;
        else                       f->Confidence = WDNP_FP_CONF_NONE;

        f->ClassifySamples = f->SizeCount;

        /* log اولین classification */
        if (f->LastClassifyMs == 0) {
            WdxControlLogAt(CC_LOG_INFO,
                "FP classify: proto=%u sp=%u dp=%u type=%s conf=%u "
                "size=%u rate=%u pps dir=%.2f\n",
                f->Key.Protocol, f->Key.SrcPort, f->Key.DstPort,
                npfp_type_name(f->Type),
                (unsigned)f->Confidence,
                (unsigned)avg_size,
                (unsigned)rate_pps,
                dir_ratio);
        }
    }

    f->LastClassifyMs = now_ms;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpFingerprintInit(WDNP_FINGERPRINT *fp, WDNP_CONFIG *cfg)
{
    if (!fp || !cfg) return FALSE;

    WdnpZero(fp, sizeof(*fp));
    fp->Cfg = cfg;

    if ((WDNP_FP_BUCKETS & (WDNP_FP_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&fp->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "FP init: buckets=%u min_samples=%u\n",
        (unsigned)WDNP_FP_BUCKETS,
        (unsigned)WDNP_FP_MIN_SAMPLES);

    return TRUE;
}

VOID WdnpFingerprintDestroy(WDNP_FINGERPRINT *fp)
{
    if (!fp) return;
    DeleteCriticalSection(&fp->Lock);
}

/* ============================================================ */
/* On Packet                                                     */
/* ============================================================ */

VOID WdnpFingerprintOnPacket(WDNP_FINGERPRINT *fp,
                              const WDNP_FLOW_KEY *key,
                              UINT32 packet_len,
                              UINT8  direction,
                              UINT64 now_ms)
{
    WDNP_FP_FLOW *f;
    UINT64 now_us;
    UINT32 interval_us = 0;

    if (!fp || !key) return;
    if (packet_len == 0 || packet_len > 65535) return;

    now_us = WdnpNowUs();

    EnterCriticalSection(&fp->Lock);

    f = npfp_find(fp, key, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&fp->Lock);
        return;
    }

    /* ---- push packet size ---- */
    f->SizeRing[f->SizeIdx] = (UINT16)packet_len;
    f->SizeIdx = (UINT8)((f->SizeIdx + 1) % WDNP_FP_SIZE_SAMPLES);
    if (f->SizeCount < WDNP_FP_SIZE_SAMPLES) f->SizeCount++;

    /* min/max */
    if (packet_len < f->MinPacketSize) f->MinPacketSize = (UINT16)packet_len;
    if (packet_len > f->MaxPacketSize) f->MaxPacketSize = (UINT16)packet_len;

    /* ---- interval ---- */
    if (f->LastPacketUs != 0) {
        interval_us = (UINT32)(now_us - f->LastPacketUs);
        if (interval_us > 1000000u) interval_us = 1000000u;
        f->IntervalRing[f->IntervalIdx] = interval_us;
        f->IntervalIdx = (UINT8)((f->IntervalIdx + 1) % WDNP_FP_INTERVAL_SAMPLES);
        if (f->IntervalCount < WDNP_FP_INTERVAL_SAMPLES) f->IntervalCount++;
    }
    f->LastPacketUs = now_us;

    /* ---- direction ---- */
    if (direction == 0) {
        f->PacketsC2S++;
        f->BytesC2S += packet_len;
    } else {
        f->PacketsS2C++;
        f->BytesS2C += packet_len;
    }

    /* ---- window rate ---- */
    if ((now_ms - f->WindowStartMs) >= 1000ULL) {
        f->WindowStartMs     = now_ms;
        f->PacketsThisWindow = 0;
        f->BytesThisWindow   = 0;
    }
    f->PacketsThisWindow++;
    f->BytesThisWindow += packet_len;

    f->LastSeenMs = now_ms;

    /* ---- classify هر 16 نمونه یا هر 2s ---- */
    if (f->SizeCount >= WDNP_FP_MIN_SAMPLES) {
        BOOL should_reclassify = FALSE;

        if (f->LastClassifyMs == 0) {
            should_reclassify = TRUE;
        } else if ((now_ms - f->LastClassifyMs) > 2000ULL) {
            should_reclassify = TRUE;
        } else if ((f->SizeCount % 16) == 0 &&
                    f->SizeCount > f->ClassifySamples + 8) {
            should_reclassify = TRUE;
        }

        if (should_reclassify) {
            WDNP_FP_TYPE old_type = f->Type;
            npfp_classify(f, now_ms);

            if (f->Type != old_type) {
                InterlockedIncrement64(&fp->TotalReclassified);
            } else if (old_type == WDNP_FP_TYPE_UNKNOWN) {
                InterlockedIncrement64(&fp->TotalClassified);
            }

            if (f->Type == WDNP_FP_TYPE_GAMING &&
                old_type != WDNP_FP_TYPE_GAMING) {
                InterlockedIncrement64(&fp->TotalGamingDetected);
            }
            if (f->Type == WDNP_FP_TYPE_REALTIME &&
                old_type != WDNP_FP_TYPE_REALTIME) {
                InterlockedIncrement64(&fp->TotalRealtimeDetected);
            }
        }
    }

    LeaveCriticalSection(&fp->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_FP_TYPE WdnpFingerprintGetType(WDNP_FINGERPRINT *fp,
                                     const WDNP_FLOW_KEY *key)
{
    WDNP_FP_FLOW *f;
    WDNP_FP_TYPE t = WDNP_FP_TYPE_UNKNOWN;

    if (!fp || !key) return t;

    EnterCriticalSection(&fp->Lock);
    f = npfp_find(fp, key, /*create=*/FALSE);
    if (f) t = f->Type;
    LeaveCriticalSection(&fp->Lock);
    return t;
}

WDNP_FP_CONFIDENCE WdnpFingerprintGetConfidence(WDNP_FINGERPRINT *fp,
                                                 const WDNP_FLOW_KEY *key)
{
    WDNP_FP_FLOW *f;
    WDNP_FP_CONFIDENCE c = WDNP_FP_CONF_NONE;

    if (!fp || !key) return c;

    EnterCriticalSection(&fp->Lock);
    f = npfp_find(fp, key, /*create=*/FALSE);
    if (f) c = f->Confidence;
    LeaveCriticalSection(&fp->Lock);
    return c;
}

BOOL WdnpFingerprintGetRateStats(WDNP_FINGERPRINT *fp,
                                  const WDNP_FLOW_KEY *key,
                                  UINT64 now_ms,
                                  UINT32 *out_rate_pps,
                                  UINT16 *out_avg_size,
                                  UINT32 *out_packets)
{
    WDNP_FP_FLOW *f;
    BOOL ok = FALSE;

    if (out_rate_pps) *out_rate_pps = 0;
    if (out_avg_size) *out_avg_size = 0;
    if (out_packets)  *out_packets  = 0;

    if (!fp || !key) return FALSE;

    EnterCriticalSection(&fp->Lock);
    f = npfp_find(fp, key, /*create=*/FALSE);
    if (f && f->InUse) {
        /* شرط پایداری: حداقل ۱ ثانیه از عمر flow + ۸ نمونه اندازه + ۴ interval.
         * rate از IntervalRing حساب می‌شود (نه از WindowStartMs که نویزی است). */
        if (f->FlowStartMs != 0 &&
            now_ms >= f->FlowStartMs + 1000ULL &&
            f->SizeCount >= WDNP_FP_MIN_SAMPLES &&
            f->IntervalCount >= 4) {

            UINT32 avg_int = 0, stddev_int = 0;
            npfp_interval_stats(f, &avg_int, &stddev_int);

            if (avg_int > 0 && avg_int < 1000000u) {
                if (out_rate_pps) *out_rate_pps = 1000000u / avg_int;
            }
            if (out_avg_size) *out_avg_size = npfp_avg_size(f);
            if (out_packets)  *out_packets  = (UINT32)f->SizeCount;
            ok = TRUE;
        }
    }
    LeaveCriticalSection(&fp->Lock);
    return ok;
}

BOOL WdnpFingerprintGetFull(WDNP_FINGERPRINT *fp,
                             const WDNP_FLOW_KEY *key,
                             WDNP_FP_TYPE *out_type,
                             WDNP_FP_CONFIDENCE *out_conf,
                             UINT8 out_scores[6])
{
    WDNP_FP_FLOW *f;
    BOOL ok = FALSE;

    if (!fp || !key) return FALSE;

    EnterCriticalSection(&fp->Lock);
    f = npfp_find(fp, key, /*create=*/FALSE);
    if (f) {
        if (out_type) *out_type = f->Type;
        if (out_conf) *out_conf = f->Confidence;
        if (out_scores) {
            out_scores[0] = f->ScoreBulk;
            out_scores[1] = f->ScoreStream;
            out_scores[2] = f->ScoreBrowser;
            out_scores[3] = f->ScoreVoice;
            out_scores[4] = f->ScoreGaming;
            out_scores[5] = f->ScoreRealtime;
        }
        ok = TRUE;
    }
    LeaveCriticalSection(&fp->Lock);
    return ok;
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpFingerprintRemoveFlow(WDNP_FINGERPRINT *fp,
                                const WDNP_FLOW_KEY *key)
{
    WDNP_FP_FLOW *f;

    if (!fp || !key) return;

    EnterCriticalSection(&fp->Lock);
    f = npfp_find(fp, key, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (fp->Count > 0) fp->Count--;
    }
    LeaveCriticalSection(&fp->Lock);
}

UINT32 WdnpFingerprintCleanupStale(WDNP_FINGERPRINT *fp,
                                    UINT64 now_ms,
                                    UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!fp) return 0;

    EnterCriticalSection(&fp->Lock);
    for (i = 0; i < WDNP_FP_BUCKETS; i++) {
        WDNP_FP_FLOW *f = &fp->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (fp->Count > 0) fp->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&fp->Lock);
    return removed;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpFingerprintStatsJson(WDNP_FINGERPRINT *fp)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    UINT32 i;
    UINT32 gaming = 0, realtime = 0, bulk = 0, unknown = 0;

    if (!fp) return NULL;

    EnterCriticalSection(&fp->Lock);
    flows = fp->Count;
    for (i = 0; i < WDNP_FP_BUCKETS; i++) {
        WDNP_FP_FLOW *f = &fp->Flows[i];
        if (!f->InUse) continue;
        switch (f->Type) {
        case WDNP_FP_TYPE_GAMING:   gaming++; break;
        case WDNP_FP_TYPE_REALTIME: realtime++; break;
        case WDNP_FP_TYPE_BULK:
        case WDNP_FP_TYPE_STREAM:   bulk++; break;
        case WDNP_FP_TYPE_UNKNOWN:  unknown++; break;
        default: break;
        }
    }
    LeaveCriticalSection(&fp->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"flows_tracked\":%u,"
        "\"gaming_flows\":%u,"
        "\"realtime_flows\":%u,"
        "\"bulk_flows\":%u,"
        "\"unknown_flows\":%u,"
        "\"total_classified\":%lld,"
        "\"total_reclassified\":%lld,"
        "\"total_gaming_detected\":%lld,"
        "\"total_realtime_detected\":%lld"
        "}",
        (unsigned)flows,
        (unsigned)gaming,
        (unsigned)realtime,
        (unsigned)bulk,
        (unsigned)unknown,
        (long long)InterlockedCompareExchange64(&fp->TotalClassified, 0, 0),
        (long long)InterlockedCompareExchange64(&fp->TotalReclassified, 0, 0),
        (long long)InterlockedCompareExchange64(&fp->TotalGamingDetected, 0, 0),
        (long long)InterlockedCompareExchange64(&fp->TotalRealtimeDetected, 0, 0));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpFingerprintTick(WDNP_FINGERPRINT *fp, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 gaming = 0, realtime = 0;

    if (!fp) return;

    /* reclassify flowهایی که مدتی classify نشدن */
    EnterCriticalSection(&fp->Lock);
    for (i = 0; i < WDNP_FP_BUCKETS; i++) {
        WDNP_FP_FLOW *f = &fp->Flows[i];
        if (!f->InUse) continue;

        if (f->SizeCount >= WDNP_FP_MIN_SAMPLES &&
            (now_ms - f->LastClassifyMs) > 3000ULL) {
            npfp_classify(f, now_ms);
        }

        if (f->Type == WDNP_FP_TYPE_GAMING)   gaming++;
        if (f->Type == WDNP_FP_TYPE_REALTIME) realtime++;
    }
    LeaveCriticalSection(&fp->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 20000ULL)
        return;
    last_log_ms = now_ms;

    if (gaming > 0 || realtime > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "FP tick: gaming=%u realtime=%u total_gaming=%lld total_realtime=%lld\n",
            (unsigned)gaming,
            (unsigned)realtime,
            (long long)InterlockedCompareExchange64(&fp->TotalGamingDetected, 0, 0),
            (long long)InterlockedCompareExchange64(&fp->TotalRealtimeDetected, 0, 0));
    }
}