/*
 * windivert_np_cpusteer.h
 *
 * ★ Per-Flow CPU Steering ★
 *
 * چرا:
 *   - روی Gateway چند هسته‌ای، اگه همه threadها روی هر CPU
 *     بیفتن، cache locality می‌ره و latency می‌ره بالا
 *   - gaming flowها باید روی CPU 0/1 باشن (که خالی‌ترن)
 *   - bulk flowها روی CPU 2..N
 *
 * چطور:
 *   - چون WinDivert خودش packet رو از kernel به user می‌آره
 *     روی هر threadی که WinDivertRecv صدا زده، ما نمی‌تونیم
 *     مستقیماً CPU رو set کنیم
 *   - ولی می‌تونیم hint رو در flow table ذخیره کنیم
 *   - و در tick، threadهایی که pool دارن، affinity شون رو
 *     با اکثریت gaming/bulk تنظیم کنن
 *
 * محدودیت:
 *   - این فقط hint است، نه enforcement
 *   - چون نمیشه در windivert.c دخالت کرد
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_CPUSTEER_H
#define __WINDIVERT_NP_CPUSTEER_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* CPU class                                                     */
/* ============================================================ */

typedef enum {
    WDNP_CPU_CLASS_ANY       = 0,
    WDNP_CPU_CLASS_GAMING    = 1,   /* CPU 0-1 */
    WDNP_CPU_CLASS_BULK      = 2,   /* CPU 2..N/2 */
    WDNP_CPU_CLASS_BACKGROUND= 3,   /* CPU N/2..N */
} WDNP_CPU_CLASS;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_CPUSTEER {
    WDNP_CONFIG     *Cfg;

    UINT32           TotalCpus;
    UINT64           GamingMask;     /* affinity mask */
    UINT64           BulkMask;
    UINT64           BackgroundMask;
    UINT32           GamingThresholdPct;   /* ★★ اضافه شد */
    UINT32           BulkThresholdPct;     /* ★★ اضافه شد */

    /* ---- counters ---- */
    volatile LONG64  GamingAssigned;
    volatile LONG64  BulkAssigned;
    volatile LONG64  BackgroundAssigned;
    volatile LONG64  UnknownAssigned;

    BOOL             Enabled;

    CRITICAL_SECTION Lock;
} WDNP_CPUSTEER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpCpuSteerInit(WDNP_CPUSTEER *cs, WDNP_CONFIG *cfg);
VOID   WdnpCpuSteerDestroy(WDNP_CPUSTEER *cs);

/*
 * بر اساس fingerprint type، class رو تعیین کن.
 */
WDNP_CPU_CLASS WdnpCpuSteerClassForFingerprint(UINT32 fp_type);

/*
 * بر اساس ACK tier، class رو تعیین کن.
 */
WDNP_CPU_CLASS WdnpCpuSteerClassForTier(UINT32 tier);

/*
 * affinity mask رو از class بگیر.
 */
UINT64 WdnpCpuSteerMaskForClass(WDNP_CPUSTEER *cs, WDNP_CPU_CLASS cls);

/*
 * ثبت assignment (فقط counter).
 */
VOID   WdnpCpuSteerRecord(WDNP_CPUSTEER *cs, WDNP_CPU_CLASS cls);

/*
 * اعمال affinity روی thread فعلی بر اساس class.
 * Returns TRUE اگه موفق.
 */
BOOL   WdnpCpuSteerApplyToCurrentThread(WDNP_CPUSTEER *cs,
                                          WDNP_CPU_CLASS cls);

/*
 * در tick: نرخ gaming/bulk رو می‌سنجه و best mask رو می‌ده.
 */
UINT64 WdnpCpuSteerComputeBestMask(WDNP_CPUSTEER *cs);

char  *WdnpCpuSteerStatsJson(WDNP_CPUSTEER *cs);
VOID   WdnpCpuSteerTick(WDNP_CPUSTEER *cs, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif