/*
 * windivert_np_dpc.h
 *
 * ★ DPC Latency Monitor ★
 *
 * چرا:
 *   - تأخیر Gateway فقط CPU نیست
 *   - DPC (Deferred Procedure Call) در driver network
 *     می‌تونه تأخیر قابل‌توجهی اضافه کنه
 *   - Latency Monitor ویندوز این رو نشون می‌ده، ولی NP
 *     باید خودش اندازه بگیره
 *
 * روش:
 *   - Windows API: NtQuerySystemInformation(SystemProcessorPerformanceInformation)
 *   - هر sample: DPC count و DPC time
 *   - delta بین دو sample → DPC rate و DPC time per second
 *   - اگه DPC time > آستانه → هشدار
 *
 * کاربرد:
 *   - Cross-Layer Correlation ورودی می‌گیره
 *   - Circuit Breaker در صورت DPC بالا، feature کم می‌کنه
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_DPC_H
#define __WINDIVERT_NP_DPC_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_DPC_MAX_CPUS       64u
#define WDNP_DPC_HISTORY        32u
#define WDNP_DPC_SAMPLE_MS      1000ULL

/* آستانه‌ها (% از زمان) */
#define WDNP_DPC_WARN_PCT       2.0
#define WDNP_DPC_HIGH_PCT       5.0
#define WDNP_DPC_CRITICAL_PCT   10.0

/* ============================================================ */
/* Per-CPU sample                                                */
/* ============================================================ */

typedef struct {
    UINT32   CpuIndex;
    UINT64   DpcTime100ns;       /* cumulative */
    UINT64   IntTime100ns;       /* cumulative interrupt time */
    UINT64   IdleTime100ns;
    UINT64   LastSampleMs;
} WDNP_DPC_CPU;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_DPC {
    WDNP_CONFIG     *Cfg;

    UINT32           CpuCount;
    WDNP_DPC_CPU     Cpus[WDNP_DPC_MAX_CPUS];

    /* ---- aggregate (rolling window) ---- */
    double           DpcRateHistory[WDNP_DPC_HISTORY];
    UINT8            HistIdx;
    UINT8            HistCount;

    double           CurrentDpcPct;      /* % از زمان */
    double           CurrentIntPct;
    double           PeakDpcPct;

    /* ---- state ---- */
    BOOL             Warn;
    BOOL             High;
    BOOL             Critical;

    /* ---- counters ---- */
    volatile LONG64  TotalSamples;
    volatile LONG64  TotalWarnings;

    /* ---- آخرین sample ---- */
    UINT64           LastSampleMs;
    UINT64           LastDpc100ns;
    UINT64           LastInt100ns;

    /* ---- API availability ---- */
    BOOL             NtQueryAvailable;

    CRITICAL_SECTION Lock;
} WDNP_DPC;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpDpcInit(WDNP_DPC *dpc, WDNP_CONFIG *cfg);
VOID   WdnpDpcDestroy(WDNP_DPC *dpc);

/*
 * یک sample بگیر. هر 1s صدا بزن.
 */
VOID   WdnpDpcTick(WDNP_DPC *dpc, UINT64 now_ms);

/*
 * Query
 */
double WdnpDpcGetPercent(WDNP_DPC *dpc);
double WdnpDpcGetPeakPercent(WDNP_DPC *dpc);
BOOL   WdnpDpcIsHigh(WDNP_DPC *dpc);
BOOL   WdnpDpcIsCritical(WDNP_DPC *dpc);

char  *WdnpDpcStatsJson(WDNP_DPC *dpc);

#ifdef __cplusplus
}
#endif
#endif