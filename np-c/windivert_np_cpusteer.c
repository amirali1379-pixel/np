/*
 * windivert_np_cpusteer.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_cpusteer.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpCpuSteerInit(WDNP_CPUSTEER *cs, WDNP_CONFIG *cfg)
{
    SYSTEM_INFO si;
    UINT32 half;

    if (!cs || !cfg) return FALSE;
    WdnpZero(cs, sizeof(*cs));
    cs->Cfg = cfg;

    cs->Enabled = cfg->CpuSteerCfg.Enabled;       /* ★ FIX 1 */

    GetSystemInfo(&si);
    cs->TotalCpus = si.dwNumberOfProcessors;
    if (cs->TotalCpus == 0) cs->TotalCpus = 1;
    if (cs->TotalCpus > 64) cs->TotalCpus = 64;

    /* ★ FIX 3: از config بخون اگه مقدار داره، وگرنه پیش‌فرض */
    if (cfg->CpuSteerCfg.GamingMask != 0) {
        cs->GamingMask = cfg->CpuSteerCfg.GamingMask;
    } else {
        cs->GamingMask = 0x3ULL;   /* bit 0, 1 */
        if (cs->TotalCpus < 2) cs->GamingMask = 0x1ULL;
    }

    /* ★ FIX 3: threshold از config */
    cs->GamingThresholdPct = cfg->CpuSteerCfg.GamingThresholdPct > 0
                             ? cfg->CpuSteerCfg.GamingThresholdPct
                             : 60;
    cs->BulkThresholdPct   = cfg->CpuSteerCfg.BulkThresholdPct > 0
                             ? cfg->CpuSteerCfg.BulkThresholdPct
                             : 60;

    /* bulk: CPU 2..N/2 */
    half = cs->TotalCpus / 2;
    if (half < 2) half = 2;
    {
        UINT32 i;
        cs->BulkMask = 0;
        for (i = 2; i < half && i < 64; i++)
            cs->BulkMask |= (1ULL << i);
        if (cs->BulkMask == 0) cs->BulkMask = cs->GamingMask;
    }

    /* ★ FIX 3: override از config اگه موجود باشه */
    if (cfg->CpuSteerCfg.BulkMask != 0)
        cs->BulkMask = cfg->CpuSteerCfg.BulkMask;

    /* background: rest */
    {
        UINT32 i;
        cs->BackgroundMask = 0;
        for (i = half; i < cs->TotalCpus && i < 64; i++)
            cs->BackgroundMask |= (1ULL << i);
        if (cs->BackgroundMask == 0) cs->BackgroundMask = cs->BulkMask;
    }

    if (cfg->CpuSteerCfg.BackgroundMask != 0)
        cs->BackgroundMask = cfg->CpuSteerCfg.BackgroundMask;

    InitializeCriticalSection(&cs->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "CPUSTEER init: enabled=%d cpus=%u gaming=0x%llx bulk=0x%llx bg=0x%llx thresh_g=%u thresh_b=%u\n",
        (int)cs->Enabled,
        (unsigned)cs->TotalCpus,
        (unsigned long long)cs->GamingMask,
        (unsigned long long)cs->BulkMask,
        (unsigned long long)cs->BackgroundMask,
        (unsigned)cs->GamingThresholdPct,
        (unsigned)cs->BulkThresholdPct);

    return TRUE;
}

VOID WdnpCpuSteerDestroy(WDNP_CPUSTEER *cs)
{
    if (!cs) return;
    DeleteCriticalSection(&cs->Lock);
}

/* ============================================================ */
/* Class determination                                           */
/* ============================================================ */

WDNP_CPU_CLASS WdnpCpuSteerClassForFingerprint(UINT32 fp_type)
{
    switch (fp_type) {
    case 6:   /* REALTIME */
    case 5:   /* GAMING */
        return WDNP_CPU_CLASS_GAMING;
    case 4:   /* VOICE */
        return WDNP_CPU_CLASS_GAMING;
    case 1:   /* BULK */
    case 2:   /* STREAM */
        return WDNP_CPU_CLASS_BULK;
    case 3:   /* BROWSER */
    case 0:   /* UNKNOWN */
    default:
        return WDNP_CPU_CLASS_BACKGROUND;
    }
}

WDNP_CPU_CLASS WdnpCpuSteerClassForTier(UINT32 tier)
{
    switch (tier) {
    case 3:   /* REALTIME */
    case 2:   /* GAMING */
        return WDNP_CPU_CLASS_GAMING;
    case 1:   /* BULK */
        return WDNP_CPU_CLASS_BULK;
    default:
        return WDNP_CPU_CLASS_BACKGROUND;
    }
}

/* ============================================================ */
/* Mask / Record                                                 */
/* ============================================================ */

UINT64 WdnpCpuSteerMaskForClass(WDNP_CPUSTEER *cs, WDNP_CPU_CLASS cls)
{
    if (!cs) return 0x1;
    switch (cls) {
    case WDNP_CPU_CLASS_GAMING:     return cs->GamingMask;
    case WDNP_CPU_CLASS_BULK:       return cs->BulkMask;
    case WDNP_CPU_CLASS_BACKGROUND: return cs->BackgroundMask;
    default:                        return cs->GamingMask | cs->BulkMask;
    }
}

VOID WdnpCpuSteerRecord(WDNP_CPUSTEER *cs, WDNP_CPU_CLASS cls)
{
    if (!cs) return;
    switch (cls) {
    case WDNP_CPU_CLASS_GAMING:     InterlockedIncrement64(&cs->GamingAssigned); break;
    case WDNP_CPU_CLASS_BULK:       InterlockedIncrement64(&cs->BulkAssigned); break;
    case WDNP_CPU_CLASS_BACKGROUND: InterlockedIncrement64(&cs->BackgroundAssigned); break;
    default:                        InterlockedIncrement64(&cs->UnknownAssigned); break;
    }
}

/* ============================================================ */
/* Apply to current thread                                       */
/* ============================================================ */

BOOL WdnpCpuSteerApplyToCurrentThread(WDNP_CPUSTEER *cs,
                                       WDNP_CPU_CLASS cls)
{
    UINT64 mask;
    GROUP_AFFINITY ga;

    if (!cs || !cs->Enabled) return FALSE;

    mask = WdnpCpuSteerMaskForClass(cs, cls);
    if (mask == 0) return FALSE;

    WdnpZero(&ga, sizeof(ga));
    ga.Mask  = (KAFFINITY)mask;
    ga.Group = 0;

    if (!SetThreadGroupAffinity(GetCurrentThread(), &ga, NULL)) {
        return FALSE;
    }

    WdnpCpuSteerRecord(cs, cls);
    return TRUE;
}

/* ============================================================ */
/* Compute best mask                                             */
/* ============================================================ */

UINT64 WdnpCpuSteerComputeBestMask(WDNP_CPUSTEER *cs)
{
    UINT64 g, b, bg;
    UINT64 total;

    if (!cs) return 0x1;

    g  = (UINT64)InterlockedCompareExchange64(&cs->GamingAssigned, 0, 0);
    b  = (UINT64)InterlockedCompareExchange64(&cs->BulkAssigned, 0, 0);
    bg = (UINT64)InterlockedCompareExchange64(&cs->BackgroundAssigned, 0, 0);
    total = g + b + bg;

    if (total == 0) return cs->GamingMask;

    /* ★ FIX 4: threshold از struct بخون، عدد هاردکد نباشه */
    if (g * 100 / total > cs->GamingThresholdPct) return cs->GamingMask;
    if (b * 100 / total > cs->BulkThresholdPct)   return cs->BulkMask;

    return cs->GamingMask | cs->BulkMask | cs->BackgroundMask;
}

/* ============================================================ */
/* JSON + Tick                                                   */
/* ============================================================ */

char *WdnpCpuSteerStatsJson(WDNP_CPUSTEER *cs)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;

    if (!cs) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&cs->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"cpus\":%u,"
        "\"gaming_mask\":%llu,"
        "\"bulk_mask\":%llu,"
        "\"bg_mask\":%llu,"
        "\"gaming_threshold_pct\":%u,"
        "\"bulk_threshold_pct\":%u,"
        "\"gaming_assigned\":%lld,"
        "\"bulk_assigned\":%lld,"
        "\"bg_assigned\":%lld,"
        "\"unknown_assigned\":%lld"
        "}",
        cs->Enabled ? "true" : "false",
        (unsigned)cs->TotalCpus,
        (unsigned long long)cs->GamingMask,
        (unsigned long long)cs->BulkMask,
        (unsigned long long)cs->BackgroundMask,
        (unsigned)cs->GamingThresholdPct,
        (unsigned)cs->BulkThresholdPct,
        (long long)InterlockedCompareExchange64(&cs->GamingAssigned, 0, 0),
        (long long)InterlockedCompareExchange64(&cs->BulkAssigned, 0, 0),
        (long long)InterlockedCompareExchange64(&cs->BackgroundAssigned, 0, 0),
        (long long)InterlockedCompareExchange64(&cs->UnknownAssigned, 0, 0));
    LeaveCriticalSection(&cs->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}

VOID WdnpCpuSteerTick(WDNP_CPUSTEER *cs, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;

    if (!cs || !cs->Enabled) return;               /* ★ FIX 2 */

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL) return;
    last_log_ms = now_ms;

    {
        UINT64 best = WdnpCpuSteerComputeBestMask(cs);
        WdxControlLogAt(CC_LOG_INFO,
            "CPUSTEER tick: best_mask=0x%llx (g=%lld b=%lld bg=%lld)\n",
            (unsigned long long)best,
            (long long)InterlockedCompareExchange64(&cs->GamingAssigned, 0, 0),
            (long long)InterlockedCompareExchange64(&cs->BulkAssigned, 0, 0),
            (long long)InterlockedCompareExchange64(&cs->BackgroundAssigned, 0, 0));
    }
}