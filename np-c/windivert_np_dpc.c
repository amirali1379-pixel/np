/*
 * windivert_np_dpc.c
 *
 * از NtQuerySystemInformation برای خواندن DPC/ISR counters
 * استفاده می‌کنه. این API در ntdll.dll هست.
 *
 * ⚠️ روی بعضی سیستم‌ها نیاز به دسترسی خاص داره. اگه fail بشه،
 *    ماژول به‌صورت no-op کار می‌کنه (بدون crash).
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <winternl.h>
#include <stdio.h>

#include "windivert_np_dpc.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* NtQuerySystemInformation setup                                */
/* ============================================================ */

#define SystemProcessorPerformanceInformation 8

/* ★★ SDK جدید خودش _SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION رو داره
 * ولی فیلدهای DpcTime/InterruptTime رو به Reserved تغییر داده.
 * پس اسم struct رو عوض می‌کنیم تا با SDK conflict نکنه. */
typedef struct _NP_SYSTEM_PROCESSOR_PERF_INFO {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG         InterruptCount;
} NP_SYSTEM_PROCESSOR_PERF_INFO;

typedef NTSTATUS (NTAPI *PNT_QUERY_SYSTEM_INFORMATION)(
    ULONG SystemInformationClass,
    PVOID SystemInformation,
    ULONG SystemInformationLength,
    PULONG ReturnLength
);

static PNT_QUERY_SYSTEM_INFORMATION g_NtQSI = NULL;

static BOOL ntdpc_load_ntqsi(VOID)
{
    HMODULE ntdll;
    if (g_NtQSI) return TRUE;

    ntdll = GetModuleHandleA("ntdll.dll");
    if (!ntdll) return FALSE;

    g_NtQSI = (PNT_QUERY_SYSTEM_INFORMATION)
        GetProcAddress(ntdll, "NtQuerySystemInformation");
    return (g_NtQSI != NULL);
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpDpcInit(WDNP_DPC *dpc, WDNP_CONFIG *cfg)
{
    SYSTEM_INFO si;

    if (!dpc || !cfg) return FALSE;

    WdnpZero(dpc, sizeof(*dpc));
    dpc->Cfg = cfg;

    if (!ntdpc_load_ntqsi()) {
        WdxControlLogAt(CC_LOG_ERROR,
            "DPC: NtQuerySystemInformation not available\n");
        dpc->NtQueryAvailable = FALSE;
    } else {
        dpc->NtQueryAvailable = TRUE;
    }

    GetSystemInfo(&si);
    dpc->CpuCount = si.dwNumberOfProcessors;
    if (dpc->CpuCount > WDNP_DPC_MAX_CPUS)
        dpc->CpuCount = WDNP_DPC_MAX_CPUS;

    dpc->LastSampleMs = WdnpNowMs();
    InitializeCriticalSection(&dpc->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "DPC init: cpus=%u ntqsi=%s\n",
        (unsigned)dpc->CpuCount,
        dpc->NtQueryAvailable ? "yes" : "no");

    return TRUE;
}

VOID WdnpDpcDestroy(WDNP_DPC *dpc)
{
    if (!dpc) return;
    DeleteCriticalSection(&dpc->Lock);
}

/* ============================================================ */
/* Sample                                                        */
/* ============================================================ */

VOID WdnpDpcTick(WDNP_DPC *dpc, UINT64 now_ms)
{
    NP_SYSTEM_PROCESSOR_PERF_INFO info[WDNP_DPC_MAX_CPUS];
    ULONG ret_len = 0;
    NTSTATUS st;
    UINT64 total_dpc = 0, total_int = 0;
    UINT64 d_dpc, d_int, elapsed_100ns;
    UINT32 i;
    double dpc_pct, int_pct;

    if (!dpc || !dpc->NtQueryAvailable) return;
    if (!dpc->Cfg || !dpc->Cfg->DpcCfg.Enabled) return;

    /* فرکانس: هر 1s حداکثر */
    if ((now_ms - dpc->LastSampleMs) < WDNP_DPC_SAMPLE_MS) return;

    WdnpZero(info, sizeof(info));

    st = g_NtQSI(
        SystemProcessorPerformanceInformation,
        info,
        (ULONG)sizeof(info),
        &ret_len);

    if (st < 0) {
        dpc->NtQueryAvailable = FALSE;
        WdxControlLogAt(CC_LOG_ERROR,
            "DPC: NtQuerySystemInformation failed status=0x%x\n",
            (unsigned)st);
        return;
    }

    /* aggregate DPC/Int across CPUs */
    for (i = 0; i < dpc->CpuCount; i++) {
        dpc->Cpus[i].DpcTime100ns = (UINT64)info[i].DpcTime.QuadPart;
        dpc->Cpus[i].IntTime100ns = (UINT64)info[i].InterruptTime.QuadPart;

        total_dpc += dpc->Cpus[i].DpcTime100ns;
        total_int += dpc->Cpus[i].IntTime100ns;
    }

    if (dpc->LastDpc100ns == 0) {
        /* اولین sample */
        dpc->LastDpc100ns = total_dpc;
        dpc->LastInt100ns = total_int;
        dpc->LastSampleMs = now_ms;
        return;
    }

    d_dpc = total_dpc - dpc->LastDpc100ns;
    d_int = total_int - dpc->LastInt100ns;

    elapsed_100ns = (now_ms - dpc->LastSampleMs) * 10000ULL;
    if (elapsed_100ns == 0) return;

    /* درصد از کل زمان CPU */
    {
        UINT64 total_cpu_time = elapsed_100ns * dpc->CpuCount;
        dpc_pct = ((double)d_dpc / (double)total_cpu_time) * 100.0;
        int_pct = ((double)d_int / (double)total_cpu_time) * 100.0;
    }

    EnterCriticalSection(&dpc->Lock);

    dpc->CurrentDpcPct = dpc_pct;
    dpc->CurrentIntPct = int_pct;
    if (dpc_pct > dpc->PeakDpcPct) dpc->PeakDpcPct = dpc_pct;

    /* history */
    dpc->DpcRateHistory[dpc->HistIdx] = dpc_pct;
    dpc->HistIdx = (UINT8)((dpc->HistIdx + 1) % WDNP_DPC_HISTORY);
    if (dpc->HistCount < WDNP_DPC_HISTORY) dpc->HistCount++;

    /* thresholds */
    {
        BOOL was_high = dpc->High;
        dpc->Warn     = (dpc_pct >= WDNP_DPC_WARN_PCT);
        dpc->High     = (dpc_pct >= WDNP_DPC_HIGH_PCT);
        dpc->Critical = (dpc_pct >= WDNP_DPC_CRITICAL_PCT);

        if (!was_high && dpc->High) {
            InterlockedIncrement64(&dpc->TotalWarnings);
            WdxControlLogAt(CC_LOG_INFO,
                "DPC HIGH: %.2f%% (peak %.2f%%, int %.2f%%)\n",
                dpc_pct, dpc->PeakDpcPct, int_pct);
        }
    }

    LeaveCriticalSection(&dpc->Lock);

    dpc->LastDpc100ns = total_dpc;
    dpc->LastInt100ns = total_int;
    dpc->LastSampleMs = now_ms;
    InterlockedIncrement64(&dpc->TotalSamples);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

double WdnpDpcGetPercent(WDNP_DPC *dpc)
{
    double v;
    if (!dpc) return 0.0;
    EnterCriticalSection(&dpc->Lock);
    v = dpc->CurrentDpcPct;
    LeaveCriticalSection(&dpc->Lock);
    return v;
}

double WdnpDpcGetPeakPercent(WDNP_DPC *dpc)
{
    double v;
    if (!dpc) return 0.0;
    EnterCriticalSection(&dpc->Lock);
    v = dpc->PeakDpcPct;
    LeaveCriticalSection(&dpc->Lock);
    return v;
}

BOOL WdnpDpcIsHigh(WDNP_DPC *dpc)
{
    BOOL v;
    if (!dpc) return FALSE;
    EnterCriticalSection(&dpc->Lock);
    v = dpc->High;
    LeaveCriticalSection(&dpc->Lock);
    return v;
}

BOOL WdnpDpcIsCritical(WDNP_DPC *dpc)
{
    BOOL v;
    if (!dpc) return FALSE;
    EnterCriticalSection(&dpc->Lock);
    v = dpc->Critical;
    LeaveCriticalSection(&dpc->Lock);
    return v;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpDpcStatsJson(WDNP_DPC *dpc)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    double dpc_pct, int_pct, peak;
    BOOL high, crit;

    if (!dpc) return NULL;

    EnterCriticalSection(&dpc->Lock);
    dpc_pct = dpc->CurrentDpcPct;
    int_pct = dpc->CurrentIntPct;
    peak    = dpc->PeakDpcPct;
    high    = dpc->High;
    crit    = dpc->Critical;
    LeaveCriticalSection(&dpc->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"available\":%s,"
        "\"cpus\":%u,"
        "\"dpc_pct\":%.3f,"
        "\"int_pct\":%.3f,"
        "\"peak_pct\":%.3f,"
        "\"high\":%s,"
        "\"critical\":%s,"
        "\"samples\":%lld,"
        "\"warnings\":%lld"
        "}",
        dpc->NtQueryAvailable ? "true" : "false",
        (unsigned)dpc->CpuCount,
        dpc_pct, int_pct, peak,
        high ? "true" : "false",
        crit ? "true" : "false",
        (long long)InterlockedCompareExchange64(&dpc->TotalSamples, 0, 0),
        (long long)InterlockedCompareExchange64(&dpc->TotalWarnings, 0, 0));

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}