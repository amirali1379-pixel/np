/*
 * windivert_np_pathtrace_internal.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_pathtrace_internal.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

static const char *g_step_names[WDNP_PTI_STEP_COUNT] = {
    "frag", "flood", "flow", "fingerprint", "cadence",
    "deadline", "fairness", "shaper", "queue", "mtu",
    "dscp", "reliability", "ecn", "rsfec", "total"
};

BOOL WdnpPtiInit(WDNP_PTI *pti, WDNP_CONFIG *cfg)
{
    UINT32 i;

    if (!pti || !cfg) return FALSE;

    WdnpZero(pti, sizeof(*pti));
    pti->Cfg = cfg;

    for (i = 0; i < WDNP_PTI_STEP_COUNT; i++) {
        pti->Steps[i].Name = g_step_names[i];
        pti->Steps[i].MinUs = 0xFFFFFFFFu;
    }

    /* نمونه‌برداری هر 16 پکت (کاهش overhead) */
    pti->SampleEvery = 16;

    InitializeCriticalSection(&pti->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "PTI init: steps=%u sample_every=%u\n",
        (unsigned)WDNP_PTI_STEP_COUNT,
        (unsigned)pti->SampleEvery);

    return TRUE;
}

VOID WdnpPtiDestroy(WDNP_PTI *pti)
{
    if (!pti) return;
    DeleteCriticalSection(&pti->Lock);
}

/* ============================================================ */
/* Per-packet markers                                            */
/* ============================================================ */

BOOL WdnpPtiBeginPacket(WDNP_PTI *pti)
{
    LONG c;

    if (!pti || !pti->Cfg || !pti->Cfg->PtiCfg.Enabled) return FALSE;

    c = InterlockedIncrement(&pti->SampleCounter);
    if (c < (LONG)pti->SampleEvery) return FALSE;

    InterlockedExchange(&pti->SampleCounter, 0);

    pti->PacketStartUs = WdnpNowUs();
    pti->StepStartUs   = pti->PacketStartUs;
    pti->CurrentStep   = WDNP_PTI_STEP_FRAG;

    InterlockedIncrement64(&pti->TotalPackets);
    return TRUE;
}

VOID WdnpPtiBeginStep(WDNP_PTI *pti, WDNP_PTI_STEP step)
{
    if (!pti) return;
    pti->StepStartUs = WdnpNowUs();
    pti->CurrentStep = step;
}

VOID WdnpPtiEndStep(WDNP_PTI *pti)
{
    UINT64 now_us;
    UINT32 delta_us;
    WDNP_PTI_STATS *s;
    UINT32 hist_bin;

    if (!pti) return;
    if (pti->CurrentStep >= WDNP_PTI_STEP_COUNT) return;

    now_us = WdnpNowUs();
    if (now_us < pti->StepStartUs) return;

    delta_us = (UINT32)(now_us - pti->StepStartUs);
    if (delta_us > 100000u) delta_us = 100000u;

    s = &pti->Steps[pti->CurrentStep];

    EnterCriticalSection(&pti->Lock);

    /* ring */
    s->Ring[s->RingIdx] = delta_us;
    s->RingIdx = (UINT16)((s->RingIdx + 1) % WDNP_PTI_RING_SAMPLES);
    if (s->RingCount < WDNP_PTI_RING_SAMPLES) s->RingCount++;

    /* histogram */
    hist_bin = delta_us;
    if (hist_bin >= WDNP_PTI_HIST_BINS) hist_bin = WDNP_PTI_HIST_BINS - 1;
    s->Hist[hist_bin]++;
    s->HistTotal++;

    /* stats */
    s->SumUs += delta_us;
    s->Samples++;
    if (delta_us < s->MinUs) s->MinUs = delta_us;
    if (delta_us > s->MaxUs) s->MaxUs = delta_us;

    LeaveCriticalSection(&pti->Lock);

    InterlockedIncrement64(&pti->TotalSteps);
}

VOID WdnpPtiEndPacket(WDNP_PTI *pti)
{
    UINT64 now_us;
    UINT32 total_us;
    WDNP_PTI_STATS *s;
    UINT32 hist_bin;

    if (!pti) return;

    now_us = WdnpNowUs();
    if (now_us < pti->PacketStartUs) return;
    total_us = (UINT32)(now_us - pti->PacketStartUs);
    if (total_us > 100000u) total_us = 100000u;

    s = &pti->Steps[WDNP_PTI_STEP_TOTAL];

    EnterCriticalSection(&pti->Lock);

    s->Ring[s->RingIdx] = total_us;
    s->RingIdx = (UINT16)((s->RingIdx + 1) % WDNP_PTI_RING_SAMPLES);
    if (s->RingCount < WDNP_PTI_RING_SAMPLES) s->RingCount++;

    hist_bin = total_us;
    if (hist_bin >= WDNP_PTI_HIST_BINS) hist_bin = WDNP_PTI_HIST_BINS - 1;
    s->Hist[hist_bin]++;
    s->HistTotal++;

    s->SumUs += total_us;
    s->Samples++;
    if (total_us < s->MinUs) s->MinUs = total_us;
    if (total_us > s->MaxUs) s->MaxUs = total_us;

    LeaveCriticalSection(&pti->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

static UINT32 pti_percentile(const UINT32 *hist, UINT64 total, double pct)
{
    UINT64 target;
    UINT64 accum = 0;
    UINT32 i;

    if (total == 0) return 0;
    target = (UINT64)((double)total * pct);
    if (target == 0) target = 1;

    for (i = 0; i < WDNP_PTI_HIST_BINS; i++) {
        accum += hist[i];
        if (accum >= target) return i + 1;
    }
    return WDNP_PTI_HIST_BINS;
}

VOID WdnpPtiGetResults(WDNP_PTI *pti,
                        WDNP_PTI_RESULT *out,
                        UINT32 max_out)
{
    UINT32 i, n = 0;

    if (!pti || !out || max_out == 0) return;

    EnterCriticalSection(&pti->Lock);

    for (i = 0; i < WDNP_PTI_STEP_COUNT && n < max_out; i++) {
        WDNP_PTI_STATS *s = &pti->Steps[i];
        if (s->Samples == 0) continue;

        out[n].Name    = s->Name;
        out[n].Samples = s->Samples;
        out[n].AvgUs   = (UINT32)(s->SumUs / s->Samples);
        out[n].MaxUs   = s->MaxUs;
        out[n].P95Us   = pti_percentile(s->Hist, s->HistTotal, 0.95);
        n++;
    }

    LeaveCriticalSection(&pti->Lock);
    (VOID)n;
}

const char *WdnpPtiGetBottleneck(WDNP_PTI *pti)
{
    UINT32 i;
    UINT32 max_avg = 0;
    const char *name = "none";

    if (!pti) return "none";

    EnterCriticalSection(&pti->Lock);
    for (i = 0; i < WDNP_PTI_STEP_TOTAL; i++) {
        WDNP_PTI_STATS *s = &pti->Steps[i];
        if (s->Samples == 0) continue;
        {
            UINT32 avg = (UINT32)(s->SumUs / s->Samples);
            if (avg > max_avg) {
                max_avg = avg;
                name    = s->Name;
            }
        }
    }
    LeaveCriticalSection(&pti->Lock);
    return name;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpPtiStatsJson(WDNP_PTI *pti)
{
    char *buf;
    SIZE_T cap = 2048;
    int n;
    UINT32 written = 0;
    UINT32 i;

    if (!pti) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&pti->Lock);

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"packets\":%lld,"
        "\"steps\":%lld,"
        "\"bottleneck\":\"%s\","
        "\"data\":[",
        (long long)InterlockedCompareExchange64(&pti->TotalPackets, 0, 0),
        (long long)InterlockedCompareExchange64(&pti->TotalSteps, 0, 0),
        WdnpPtiGetBottleneck(pti));

    if (n < 0) { LeaveCriticalSection(&pti->Lock);
                 HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    written = (UINT32)n;

    for (i = 0; i < WDNP_PTI_STEP_COUNT; i++) {
        WDNP_PTI_STATS *s = &pti->Steps[i];
        int m;
        if (s->Samples == 0) continue;

        m = _snprintf_s(buf + written, cap - written, _TRUNCATE,
            "%s{\"name\":\"%s\",\"samples\":%u,\"avg_us\":%u,\"max_us\":%u,\"p95_us\":%u}",
            (written > 0 && buf[written - 1] != '[') ? "," : "",
            s->Name,
            (unsigned)s->Samples,
            (unsigned)(s->SumUs / s->Samples),
            (unsigned)s->MaxUs,
            (unsigned)pti_percentile(s->Hist, s->HistTotal, 0.95));
        if (m < 0) break;
        written += (UINT32)m;
    }

    {
        int m = _snprintf_s(buf + written, cap - written, _TRUNCATE, "]}");
        if (m > 0) written += (UINT32)m;
    }

    LeaveCriticalSection(&pti->Lock);
    return buf;
}

VOID WdnpPtiTick(WDNP_PTI *pti, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;

    if (!pti) return;
    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL) return;
    last_log_ms = now_ms;

    {
        const char *bn = WdnpPtiGetBottleneck(pti);
        UINT32 i;
        UINT32 total_avg = 0;
        UINT32 total_p95 = 0;

        EnterCriticalSection(&pti->Lock);
        {
            WDNP_PTI_STATS *ts = &pti->Steps[WDNP_PTI_STEP_TOTAL];
            if (ts->Samples > 0) {
                total_avg = (UINT32)(ts->SumUs / ts->Samples);
                total_p95 = pti_percentile(ts->Hist, ts->HistTotal, 0.95);
            }
        }
        LeaveCriticalSection(&pti->Lock);

        (VOID)i;
        WdxControlLogAt(CC_LOG_INFO,
            "PTI tick: bottleneck=%s total_avg=%u us total_p95=%u us\n",
            bn, (unsigned)total_avg, (unsigned)total_p95);
    }
}