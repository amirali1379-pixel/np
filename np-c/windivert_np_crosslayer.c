/*
 * windivert_np_crosslayer.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <math.h>

#include "windivert_np_crosslayer.h"
#include "config/windivert_control_center.h"

/* Pearson correlation */
static double npxl_corr(const WDNP_XL_SAMPLE *hist, UINT8 n,
                         int field_a, int field_b)
{
    UINT8 i;
    double sx=0, sy=0, sxy=0, sx2=0, sy2=0;
    double mx, my, num, dx, dy;
    UINT32 a, b;

    if (n < 8) return 0.0;

    for (i = 0; i < n; i++) {
        switch (field_a) {
        case 0: a = hist[i].RttUs; break;
        case 1: a = hist[i].LossPct100; break;
        case 2: a = hist[i].QueueDepth; break;
        case 3: a = hist[i].CpuLoadPct; break;
        default: a = 0;
        }
        switch (field_b) {
        case 0: b = hist[i].RttUs; break;
        case 1: b = hist[i].LossPct100; break;
        case 2: b = hist[i].QueueDepth; break;
        case 3: b = hist[i].CpuLoadPct; break;
        case 4: b = hist[i].PathLatencyUs; break;
        default: b = 0;
        }
        sx += a; sy += b; sxy += (double)a * b;
        sx2 += (double)a * a; sy2 += (double)b * b;
    }
    mx = sx / n; my = sy / n;
    num = sxy - n * mx * my;
    dx = sx2 - n * mx * mx;
    dy = sy2 - n * my * my;
    if (dx <= 0 || dy <= 0) return 0.0;
    {
        double c = num / sqrt(dx * dy);
        if (c > 1.0) c = 1.0;
        if (c < -1.0) c = -1.0;
        return c;
    }
}

BOOL WdnpCrossLayerInit(WDNP_CROSSLAYER *xl, WDNP_CONFIG *cfg)
{
    if (!xl || !cfg) return FALSE;
    WdnpZero(xl, sizeof(*xl));
    xl->Cfg = cfg;
    xl->LastDiagnosis = WDNP_XL_DIAG_NONE;
    if (!cfg->CrossLayerCfg.Enabled) {
        InitializeCriticalSection(&xl->Lock);
        return TRUE;
    }
    InitializeCriticalSection(&xl->Lock);
    WdxControlLogAt(CC_LOG_INFO,
        "XL init: history=%u\n", (unsigned)WDNP_XL_HISTORY);
    return TRUE;
}

VOID WdnpCrossLayerDestroy(WDNP_CROSSLAYER *xl)
{
    if (!xl) return;
    DeleteCriticalSection(&xl->Lock);
}

VOID WdnpCrossLayerRecord(WDNP_CROSSLAYER *xl,
                           UINT32 rtt_us, UINT32 jitter_us,
                           UINT32 loss_pct100, UINT32 queue_depth,
                           UINT32 path_latency_us, UINT32 fusion_score,
                           UINT32 cpu_load_pct,
                           UINT64 now_ms)
{
    WDNP_XL_SAMPLE *s;
    if (!xl) return;

    EnterCriticalSection(&xl->Lock);

    s = &xl->History[xl->HistIdx];
    s->RttUs          = rtt_us;
    s->JitterUs       = jitter_us;
    s->LossPct100     = loss_pct100;
    s->QueueDepth     = queue_depth;
    s->PathLatencyUs  = path_latency_us;
    s->FusionScore    = fusion_score;
    s->CpuLoadPct     = cpu_load_pct;
    s->AtMs           = now_ms;

    xl->HistIdx = (UINT8)((xl->HistIdx + 1) % WDNP_XL_HISTORY);
    if (xl->HistCount < WDNP_XL_HISTORY) xl->HistCount++;

    /* correlations */
    if (xl->HistCount >= 16) {
        xl->RttQueueCorr  = npxl_corr(xl->History, xl->HistCount, 0, 2);
        xl->RttPathCorr   = npxl_corr(xl->History, xl->HistCount, 0, 4);
        xl->LossQueueCorr = npxl_corr(xl->History, xl->HistCount, 1, 2);
        xl->CpuRttCorr    = npxl_corr(xl->History, xl->HistCount, 3, 0);
    }

    LeaveCriticalSection(&xl->Lock);
}

WDNP_XL_DIAGNOSIS WdnpCrossLayerDiagnose(WDNP_CROSSLAYER *xl)
{
    WDNP_XL_DIAGNOSIS diag = WDNP_XL_DIAG_NONE;
    UINT32 rtt_avg = 0, loss_avg = 0, queue_avg = 0, path_avg = 0;
    UINT8 i;

    if (!xl || xl->HistCount < 8) return WDNP_XL_DIAG_NONE;

    EnterCriticalSection(&xl->Lock);

    for (i = 0; i < xl->HistCount; i++) {
        rtt_avg   += xl->History[i].RttUs;
        loss_avg  += xl->History[i].LossPct100;
        queue_avg += xl->History[i].QueueDepth;
        path_avg  += xl->History[i].PathLatencyUs;
    }
    rtt_avg   /= xl->HistCount;
    loss_avg  /= xl->HistCount;
    queue_avg /= xl->HistCount;
    path_avg  /= xl->HistCount;

    /* تشخیص */
    if (xl->RttQueueCorr > xl->Cfg->CrossLayerCfg.RttQueueThreshold &&
        queue_avg > xl->Cfg->CrossLayerCfg.QueueDepthHigh) {
        diag = WDNP_XL_DIAG_INTERNAL_BLOAT;
    } else if (xl->RttPathCorr > xl->Cfg->CrossLayerCfg.RttPathThreshold &&
               path_avg > xl->Cfg->CrossLayerCfg.PathLatencyHighUs) {
        diag = WDNP_XL_DIAG_CPU_BOUND;
    } else if (xl->LossQueueCorr < xl->Cfg->CrossLayerCfg.LossQueueThreshold &&
               loss_avg > xl->Cfg->CrossLayerCfg.LossHighPct100) {
        diag = WDNP_XL_DIAG_PATH_BLOAT;
    } else if (xl->CpuRttCorr > xl->Cfg->CrossLayerCfg.CpuRttThreshold) {
        diag = WDNP_XL_DIAG_CPU_BOUND;
    } else if (loss_avg > xl->Cfg->CrossLayerCfg.LossHighPct100 * 2) {
        diag = WDNP_XL_DIAG_LOSS_BURST;
    } else if (loss_avg > xl->Cfg->CrossLayerCfg.LossHighPct100 / 2) {
        diag = WDNP_XL_DIAG_LOSS_RANDOM;
    }

    if (diag != xl->LastDiagnosis) {
        xl->LastDiagnosis = diag;
        xl->LastDiagnosisMs = WdnpNowMs();
        InterlockedIncrement64(&xl->TotalDiagnoses);
        if (diag == WDNP_XL_DIAG_INTERNAL_BLOAT)
            InterlockedIncrement64(&xl->TotalInternalBloat);
        if (diag == WDNP_XL_DIAG_PATH_BLOAT)
            InterlockedIncrement64(&xl->TotalPathBloat);
        if (diag == WDNP_XL_DIAG_CPU_BOUND)
            InterlockedIncrement64(&xl->TotalCpuBound);
    }

    LeaveCriticalSection(&xl->Lock);
    return diag;
}

const char *WdnpCrossLayerDiagnosisName(WDNP_XL_DIAGNOSIS d)
{
    switch (d) {
    case WDNP_XL_DIAG_INTERNAL_BLOAT: return "internal_bloat";
    case WDNP_XL_DIAG_PATH_BLOAT:     return "path_bloat";
    case WDNP_XL_DIAG_CPU_BOUND:      return "cpu_bound";
    case WDNP_XL_DIAG_LOSS_RANDOM:    return "loss_random";
    case WDNP_XL_DIAG_LOSS_BURST:     return "loss_burst";
    case WDNP_XL_DIAG_UNKNOWN:        return "unknown";
    default:                          return "none";
    }
}

char *WdnpCrossLayerStatsJson(WDNP_CROSSLAYER *xl)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    if (!xl) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&xl->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"diagnosis\":\"%s\","
        "\"rtt_queue_corr\":%.3f,"
        "\"rtt_path_corr\":%.3f,"
        "\"loss_queue_corr\":%.3f,"
        "\"cpu_rtt_corr\":%.3f,"
        "\"samples\":%u,"
        "\"total_diagnoses\":%lld,"
        "\"internal_bloat\":%lld,"
        "\"path_bloat\":%lld,"
        "\"cpu_bound\":%lld"
        "}",
        WdnpCrossLayerDiagnosisName(xl->LastDiagnosis),
        xl->RttQueueCorr, xl->RttPathCorr,
        xl->LossQueueCorr, xl->CpuRttCorr,
        (unsigned)xl->HistCount,
        (long long)InterlockedCompareExchange64(&xl->TotalDiagnoses, 0, 0),
        (long long)InterlockedCompareExchange64(&xl->TotalInternalBloat, 0, 0),
        (long long)InterlockedCompareExchange64(&xl->TotalPathBloat, 0, 0),
        (long long)InterlockedCompareExchange64(&xl->TotalCpuBound, 0, 0));
    LeaveCriticalSection(&xl->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}

VOID WdnpCrossLayerTick(WDNP_CROSSLAYER *xl, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    WDNP_XL_DIAGNOSIS d;

    if (!xl) return;

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL)
        return;
    last_log_ms = now_ms;

    d = WdnpCrossLayerDiagnose(xl);
    if (d != WDNP_XL_DIAG_NONE) {
        WdxControlLogAt(CC_LOG_INFO,
            "XL diagnosis: %s (rtt↔queue=%.2f loss↔queue=%.2f cpu↔rtt=%.2f)\n",
            WdnpCrossLayerDiagnosisName(d),
            xl->RttQueueCorr, xl->LossQueueCorr, xl->CpuRttCorr);
    }
}