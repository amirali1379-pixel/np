/*
 * windivert_dns_mux_calibration.c
 *
 * DnsMux Calibration — Implementation.
 *
 * فقط یک بار در startup. بعد از اون هیچ کاری نمیکنه.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "config/windivert_control_center.h"
#include "config/dns_mux/windivert_dns_mux_core.h"
#include "config/dns_mux/windivert_dns_mux_control.h"
#include "config/dns_mux/windivert_dns_mux_parse.h"
#include "config/dns_mux/windivert_dns_mux_resolver.h"
#include "config/dns_mux/windivert_dns_mux_calibration.h"

#pragma comment(lib, "ws2_32.lib")

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static const DNSMUX_CONFIG *g_cfg = NULL;
static CRITICAL_SECTION    g_calib_lock;
static volatile LONG       g_calib_inited = 0;
static volatile LONG       g_calib_ready  = 0;
static volatile LONG       g_calib_best   = -1;   /* idx بهترین DNS */

static DNSMUX_CALIB_RESULT g_results[DNSMUX_MAX_SERVERS];

/* Stats */
static volatile LONG64 g_st_calib_runs    = 0;
static volatile LONG64 g_st_calib_probes  = 0;
static volatile LONG64 g_st_calib_failed  = 0;

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibInit(const DNSMUX_CONFIG *cfg)
{
    if (InterlockedCompareExchange(&g_calib_inited, 1, 0) != 0)
        return TRUE;

    if (!cfg) {
        InterlockedExchange(&g_calib_inited, 0);
        return FALSE;
    }

    InitializeCriticalSection(&g_calib_lock);
    ZeroMemory(g_results, sizeof(g_results));
    g_cfg = cfg;

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-CALIB init: enabled=%d samples=%u weight(L=%.2f J=%.2f)\n",
        cfg->CalibrationEnabled, cfg->CalibrationSamples,
        cfg->LatencyWeight, cfg->JitterWeight);

    /* ─── CAP 16 + CAP 23: فقط یک بار ─── */
    if (cfg->CalibrationEnabled) {
        if (cfg->CalibrationIntervalMs == 0) {
            /* ★ فقط یک بار */
            DnsMuxCalibRunOnce();
        } else {
            /* ─── دوره‌ای (ولی این حالت توصیه نمیشه) ─── */
            CAP_LOG(CAP_ONETIME_CALIBRATION,
                    "interval=%u set, but only-once mode is recommended\n",
                    cfg->CalibrationIntervalMs);
            DnsMuxCalibRunOnce();
        }
    } else {
        /* ─── fallback: ترتیب priority ─── */
        EnterCriticalSection(&g_calib_lock);
        InterlockedExchange(&g_calib_best, 0);
        LeaveCriticalSection(&g_calib_lock);
        InterlockedExchange(&g_calib_ready, 1);
        WdxControlLogAt(CC_LOG_INFO,
            "DNSMUX-CALIB disabled — using server[0]\n");
    }

    return TRUE;
}

VOID DnsMuxCalibShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_calib_inited, 0, 0))
        return;

    DnsMuxCalibReport();

    EnterCriticalSection(&g_calib_lock);
    g_cfg = NULL;
    ZeroMemory(g_results, sizeof(g_results));
    LeaveCriticalSection(&g_calib_lock);

    DeleteCriticalSection(&g_calib_lock);
    InterlockedExchange(&g_calib_ready, 0);
    InterlockedExchange(&g_calib_best, -1);

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CALIB shutdown\n");
}

/* ═══════════════════════════════════════════════════════════
 *  SCORE COMPUTATION
 * ═══════════════════════════════════════════════════════════ */
DWORD DnsMuxCalibComputeScore(DWORD avg_latency, DWORD jitter,
                               DOUBLE latency_weight, DOUBLE jitter_weight)
{
    /* score = latency*w_lat + jitter*w_jit
     * هرچی کمتر، بهتر
     */
    if (latency_weight < 0.0) latency_weight = 0.4;
    if (jitter_weight  < 0.0) jitter_weight  = 0.6;

    DOUBLE total = latency_weight + jitter_weight;
    if (total < 0.001) total = 1.0;

    DOUBLE score = ((DOUBLE)avg_latency * latency_weight +
                    (DOUBLE)jitter      * jitter_weight) / total;

    if (score < 0) score = 0;
    if (score > 1000000) score = 1000000;
    return (DWORD)score;
}

/* ═══════════════════════════════════════════════════════════
 *  PROBE — یک DNS رو چند بار تست کن
 * ═══════════════════════════════════════════════════════════ */
static BOOL calib_probe_one(const DNSMUX_SERVER *srv,
                             UINT32 samples,
                             DNSMUX_CALIB_RESULT *out)
{
    if (!srv || !out) return FALSE;

    UINT32 got = 0;
    DWORD  min_lat = 0xFFFFFFFF;
    DWORD  max_lat = 0;
    UINT64 sum_lat = 0;
    DWORD  fail = 0;

    for (UINT32 i = 0; i < samples; i++) {
        /* ─── ساخت query ─── */
        UINT8 query[DNSMUX_RESOLVER_MAX_QUERY];
        UINT16 qid = 0;
        UINT qlen = DnsMuxResolverBuildQuery(DNSMUX_CALIB_PROBE_DOMAIN,
                                              1 /* A */,
                                              query, sizeof(query), &qid);
        if (qlen == 0) break;

        /* ─── UDP query ─── */
        UINT8 resp[DNSMUX_RESOLVER_MAX_RESP];
        UINT resp_len = 0;

        DWORD t0 = GetTickCount();
        BOOL ok = DnsMuxResolverUDP(srv->IP, srv->Port,
                                     query, qlen,
                                     resp, &resp_len, sizeof(resp));
        DWORD lat = GetTickCount() - t0;

        InterlockedIncrement64(&g_st_calib_probes);

        if (!ok || resp_len < 12) {
            fail++;
            continue;
        }

        /* ─── چک valid بودن پاسخ ─── */
        if (!DnsMuxParseValidate(resp, resp_len)) {
            fail++;
            continue;
        }

        if (lat < min_lat) min_lat = lat;
        if (lat > max_lat) max_lat = lat;
        sum_lat += lat;
        got++;

        /* ─── فاصله بین probes ─── */
        if (i + 1 < samples) Sleep(50);
    }

    ZeroMemory(out, sizeof(*out));
    out->ServerIdx = 0;
    strcpy_s(out->Name, sizeof(out->Name), srv->Name);
    out->IP   = srv->IP;
    out->Port = srv->Port;
    out->SampleCount = got;
    out->FailCount   = fail;

    if (got == 0) {
        out->IsDead = TRUE;
        out->Score  = 0xFFFFFFFF;
        out->MinLatencyMs = 0xFFFFFFFF;
        out->MaxLatencyMs = 0xFFFFFFFF;
        out->AvgLatencyMs = 0xFFFFFFFF;
        out->JitterMs     = 0xFFFFFFFF;
        return FALSE;
    }

    out->MinLatencyMs = min_lat;
    out->MaxLatencyMs = max_lat;
    out->AvgLatencyMs = (DWORD)(sum_lat / got);
    out->JitterMs     = (max_lat > min_lat) ? (max_lat - min_lat) : 0;

    DOUBLE lw = g_cfg ? g_cfg->LatencyWeight : 0.4;
    DOUBLE jw = g_cfg ? g_cfg->JitterWeight  : 0.6;
    out->Score = DnsMuxCalibComputeScore(out->AvgLatencyMs,
                                          out->JitterMs, lw, jw);

    UINT32 lat_thresh = g_cfg ? g_cfg->MaxLatencyMs : 150;
    out->IsGood = (out->AvgLatencyMs <= lat_thresh);
    out->IsDead = FALSE;

    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  MAIN CALIBRATION — یک بار
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCalibRunOnce(VOID)
{
    if (!InterlockedCompareExchange(&g_calib_inited, 0, 0)) return;
    if (!g_cfg) return;

    /* ─── فقط یک بار ─── */
    if (InterlockedCompareExchange(&g_calib_ready, 1, 0) != 0) {
        CAP_LOG(CAP_ONETIME_CALIBRATION,
                "already calibrated — skip\n");
        return;
    }

    InterlockedIncrement64(&g_st_calib_runs);

    DWORD t_start = GetTickCount();

    CAP_LOG(CAP_ONETIME_CALIBRATION,
            "════════ STARTING one-time calibration ════════\n");
    CAP_LOG(CAP_ONETIME_CALIBRATION,
            "servers=%u samples=%u timeout=%ums\n",
            g_cfg->ServerCount,
            g_cfg->CalibrationSamples,
            g_cfg->TimeoutMs);

    UINT32 samples = g_cfg->CalibrationSamples;
    if (samples < DNSMUX_CALIB_MIN_SAMPLES)
        samples = DNSMUX_CALIB_MIN_SAMPLES;
    if (samples > DNSMUX_CALIB_MAX_SAMPLES)
        samples = DNSMUX_CALIB_MAX_SAMPLES;

    /* ─── Probe همه DNSها ─── */
    UINT32 good_count = 0;

    for (UINT32 i = 0; i < g_cfg->ServerCount; i++) {
        DNSMUX_CALIB_RESULT r;
        BOOL ok = calib_probe_one(&g_cfg->Servers[i], samples, &r);
        r.ServerIdx = i;

        EnterCriticalSection(&g_calib_lock);
        g_results[i] = r;
        LeaveCriticalSection(&g_calib_lock);

        if (ok && r.IsGood) {
            good_count++;
            CAP_LOG(CAP_LATENCY_MEASUREMENT,
                    "DNS[%02u] %-16s lat=%-4ums jit=%-3ums score=%-4u\n",
                    i, r.Name, r.AvgLatencyMs, r.JitterMs, r.Score);
        } else if (ok) {
            CAP_LOG(CAP_LATENCY_MEASUREMENT,
                    "DNS[%02u] %-16s lat=%-4ums (over threshold)\n",
                    i, r.Name, r.AvgLatencyMs);
        } else {
            InterlockedIncrement64(&g_st_calib_failed);
            CAP_LOG(CAP_DEAD_DNS_DETECTION,
                    "DNS[%02u] %-16s DEAD (fails=%u)\n",
                    i, r.Name, r.FailCount);
        }

        /* ─── فاصله بین سرورها ─── */
        Sleep(20);
    }

    /* ═══ انتخاب بهترین ═══ */
    UINT32 best = 0xFFFFFFFF;
    DWORD  best_score = 0xFFFFFFFF;

    for (UINT32 i = 0; i < g_cfg->ServerCount; i++) {
        EnterCriticalSection(&g_calib_lock);
        DNSMUX_CALIB_RESULT r = g_results[i];
        LeaveCriticalSection(&g_calib_lock);

        if (r.IsDead) continue;
        if (!r.IsGood && good_count > 0) continue;   /* اگه good داریم، over-threshold رو skip */
        if (r.Score < best_score) {
            best_score = r.Score;
            best = i;
        }
    }

    /* ─── fallback: اولین سرور ─── */
    if (best == 0xFFFFFFFF) {
        for (UINT32 i = 0; i < g_cfg->ServerCount; i++) {
            EnterCriticalSection(&g_calib_lock);
            DNSMUX_CALIB_RESULT r = g_results[i];
            LeaveCriticalSection(&g_calib_lock);
            if (!r.IsDead) { best = i; break; }
        }
    }

    if (best == 0xFFFFFFFF) {
        best = 0;   /* آخرین fallback */
        CAP_ERR(CAP_ONETIME_CALIBRATION,
                "no good DNS found — using server[0]\n");
    }

    InterlockedExchange(&g_calib_best, (LONG)best);

    DWORD elapsed = GetTickCount() - t_start;

    CAP_LOG(CAP_ONETIME_CALIBRATION,
            "════════ CALIBRATION DONE in %ums ════════\n", elapsed);
    CAP_LOG(CAP_ONETIME_CALIBRATION,
            "BEST DNS: [%u] %s score=%u lat=%ums jit=%ums\n",
            best,
            g_results[best].Name,
            g_results[best].Score,
            g_results[best].AvgLatencyMs,
            g_results[best].JitterMs);

    /* ─── CAP 43: report ─── */
    if (CAP_ON(CAP_CALIBRATION_REPORT)) {
        DnsMuxCalibReport();
    }

    /* ─── CAP 23: علامت پایان ─── */
    CAP_LOG(CAP_ZERO_RUNTIME_WORK,
            "calibration complete — no further runtime work\n");
}

/* ═══════════════════════════════════════════════════════════
 *  STATUS
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibIsReady(VOID)
{
    return InterlockedCompareExchange(&g_calib_ready, 0, 0) != 0;
}

UINT32 DnsMuxCalibBestDns(VOID)
{
    if (!DnsMuxCalibIsReady()) return 0;

    LONG b = InterlockedCompareExchange(&g_calib_best, 0, 0);
    if (b < 0) return 0;
    return (UINT32)b;
}

/* ═══════════════════════════════════════════════════════════
 *  PER-SERVER INFO
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibGetResult(UINT32 idx, DNSMUX_CALIB_RESULT *out)
{
    if (!out || !g_cfg || idx >= g_cfg->ServerCount) return FALSE;
    if (!DnsMuxCalibIsReady()) return FALSE;

    EnterCriticalSection(&g_calib_lock);
    *out = g_results[idx];
    LeaveCriticalSection(&g_calib_lock);
    return TRUE;
}

DWORD DnsMuxCalibGetLatency(UINT32 idx)
{
    DNSMUX_CALIB_RESULT r;
    if (!DnsMuxCalibGetResult(idx, &r)) return 0xFFFFFFFF;
    return r.AvgLatencyMs;
}

DWORD DnsMuxCalibGetJitter(UINT32 idx)
{
    DNSMUX_CALIB_RESULT r;
    if (!DnsMuxCalibGetResult(idx, &r)) return 0xFFFFFFFF;
    return r.JitterMs;
}

DWORD DnsMuxCalibGetScore(UINT32 idx)
{
    DNSMUX_CALIB_RESULT r;
    if (!DnsMuxCalibGetResult(idx, &r)) return 0xFFFFFFFF;
    return r.Score;
}

/* ═══════════════════════════════════════════════════════════
 *  DEAD / RECOVERY
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibIsDead(UINT32 idx)
{
    if (!g_cfg || idx >= g_cfg->ServerCount) return TRUE;
    if (!DnsMuxCalibIsReady()) return FALSE;

    EnterCriticalSection(&g_calib_lock);
    BOOL dead = g_results[idx].IsDead;
    LeaveCriticalSection(&g_calib_lock);
    return dead;
}

BOOL DnsMuxCalibIsRecovered(UINT32 idx)
{
    if (!CAP_ON(CAP_RECOVERY_DETECTION)) return FALSE;

    EnterCriticalSection(&g_calib_lock);
    BOOL was_dead = g_results[idx].IsDead;
    BOOL is_alive = !g_results[idx].IsDead &&
                    g_results[idx].SampleCount > 0;
    LeaveCriticalSection(&g_calib_lock);

    return was_dead && is_alive;
}

VOID DnsMuxCalibMarkDead(UINT32 idx)
{
    if (!g_cfg || idx >= g_cfg->ServerCount) return;

    EnterCriticalSection(&g_calib_lock);
    g_results[idx].IsDead = TRUE;
    g_results[idx].IsGood = FALSE;
    LeaveCriticalSection(&g_calib_lock);

    CAP_HIT(CAP_DEAD_DNS_DETECTION);
    CAP_LOG(CAP_DEAD_DNS_DETECTION, "DNS[%u] marked dead\n", idx);
}

VOID DnsMuxCalibMarkAlive(UINT32 idx)
{
    if (!g_cfg || idx >= g_cfg->ServerCount) return;

    EnterCriticalSection(&g_calib_lock);
    BOOL was_dead = g_results[idx].IsDead;
    g_results[idx].IsDead = FALSE;
    g_results[idx].IsGood = TRUE;
    LeaveCriticalSection(&g_calib_lock);

    if (was_dead) {
        CAP_HIT(CAP_RECOVERY_DETECTION);
        CAP_LOG(CAP_RECOVERY_DETECTION, "DNS[%u] recovered\n", idx);
    }
}

/* ═══════════════════════════════════════════════════════════
 *  REPORTING
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCalibReport(VOID)
{
    if (!g_cfg) return;

    WdxControlLogAt(CC_LOG_INFO,
        "════════ DNSMUX CALIBRATION REPORT ════════\n");

    LONG best = InterlockedCompareExchange(&g_calib_best, 0, 0);

    for (UINT32 i = 0; i < g_cfg->ServerCount; i++) {
        EnterCriticalSection(&g_calib_lock);
        DNSMUX_CALIB_RESULT r = g_results[i];
        LeaveCriticalSection(&g_calib_lock);

        const char *mark = (best == (LONG)i) ? "★ BEST" :
                           r.IsDead ? "  DEAD" :
                           r.IsGood ? "  GOOD" : "  SLOW";

        WdxControlLogAt(CC_LOG_INFO,
            "  [%02u] %-16s %-8s lat=%4u jit=%3u score=%4u samples=%u\n",
            i, r.Name, mark,
            r.AvgLatencyMs == 0xFFFFFFFF ? 0 : r.AvgLatencyMs,
            r.JitterMs     == 0xFFFFFFFF ? 0 : r.JitterMs,
            r.Score        == 0xFFFFFFFF ? 0 : r.Score,
            r.SampleCount);
    }

    WdxControlLogAt(CC_LOG_INFO,
        "════════ END CALIBRATION REPORT ════════\n");
}

VOID DnsMuxCalibDumpAll(VOID)
{
    if (!g_cfg) return;

    WdxControlLogAt(CC_LOG_INFO, "──── CALIB DUMP ────\n");
    WdxControlLogAt(CC_LOG_INFO,
        "  runs=%lld probes=%lld failed=%lld\n",
        (long long)g_st_calib_runs,
        (long long)g_st_calib_probes,
        (long long)g_st_calib_failed);
    WdxControlLogAt(CC_LOG_INFO, "──── END DUMP ────\n");
}