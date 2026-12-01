/*
 * windivert_np_pathtrace_internal.h
 *
 * ★ Internal Pipeline Path Tracing ★
 *
 * تفاوت با PathTrace (خارجی):
 *   - PathTrace: RX→TX کل pipeline (خارج از Gateway)
 *   - Internal: هر مرحله‌ی داخل WdnpCoreProcessL3 جدا
 *
 * مراحل:
 *   FRAG        — fragment parse
 *   FLOOD       — flood guard check
 *   FLOW        — flow lookup
 *   FINGERPRINT — fingerprint analysis
 *   CADENCE     — cadence analysis
 *   DEADLINE    — deadline check
 *   FAIRNESS    — fairness check
 *   SHAPER      — shaper token
 *   QUEUE       — queue residence
 *   MTU         — MTU/DF/TTL
 *   DSCP        — DSCP marking
 *   RELIABILITY — reliability record
 *   ECN         — ECN mark
 *   RSFEC       — RS FEC
 *   TOTAL       — کل
 *
 * خروجی:
 *   - histogram هر مرحله (با 1µs دقت)
 *   - میانگین، max، p95
 *   - بهترین مرحله‌ای که باید optimize بشه
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_PATHTRACE_INTERNAL_H
#define __WINDIVERT_NP_PATHTRACE_INTERNAL_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Steps                                                         */
/* ============================================================ */

typedef enum {
    WDNP_PTI_STEP_FRAG        = 0,
    WDNP_PTI_STEP_FLOOD       = 1,
    WDNP_PTI_STEP_FLOW        = 2,
    WDNP_PTI_STEP_FINGERPRINT = 3,
    WDNP_PTI_STEP_CADENCE     = 4,
    WDNP_PTI_STEP_DEADLINE    = 5,
    WDNP_PTI_STEP_FAIRNESS    = 6,
    WDNP_PTI_STEP_SHAPER      = 7,
    WDNP_PTI_STEP_QUEUE       = 8,
    WDNP_PTI_STEP_MTU         = 9,
    WDNP_PTI_STEP_DSCP        = 10,
    WDNP_PTI_STEP_RELIABILITY = 11,
    WDNP_PTI_STEP_ECN         = 12,
    WDNP_PTI_STEP_RSFEC       = 13,
    WDNP_PTI_STEP_TOTAL       = 14,
    WDNP_PTI_STEP_COUNT       = 15,
} WDNP_PTI_STEP;

/* ============================================================ */
/* Per-step stats                                                */
/* ============================================================ */

#define WDNP_PTI_HIST_BINS   64u   /* 1µs buckets → 0..63µs */
#define WDNP_PTI_RING_SAMPLES 512u

typedef struct {
    const char     *Name;
    UINT32          Ring[WDNP_PTI_RING_SAMPLES];
    UINT16          RingIdx;
    UINT16          RingCount;
    UINT32          Hist[WDNP_PTI_HIST_BINS];
    UINT32          HistTotal;
    UINT64          SumUs;
    UINT32          MinUs;
    UINT32          MaxUs;
    UINT32          Samples;
} WDNP_PTI_STATS;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_PTI {
    WDNP_CONFIG     *Cfg;

    WDNP_PTI_STATS   Steps[WDNP_PTI_STEP_COUNT];

    /* ---- per-packet current markers ---- */
    UINT64           PacketStartUs;
    UINT64           StepStartUs;
    WDNP_PTI_STEP    CurrentStep;

    /* ---- global ---- */
    volatile LONG64  TotalPackets;
    volatile LONG64  TotalSteps;

    /* ---- throttle ---- */
    UINT32           SampleEvery;    /* هر N پکت نمونه‌برداری */
    volatile LONG    SampleCounter;

    CRITICAL_SECTION Lock;
} WDNP_PTI;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpPtiInit(WDNP_PTI *pti, WDNP_CONFIG *cfg);
VOID   WdnpPtiDestroy(WDNP_PTI *pti);

/*
 * ابتدای پردازش پکت.
 * Returns: TRUE اگه این پکت باید trace بشه.
 */
BOOL   WdnpPtiBeginPacket(WDNP_PTI *pti);

/*
 * ابتدای یک مرحله.
 */
VOID   WdnpPtiBeginStep(WDNP_PTI *pti, WDNP_PTI_STEP step);

/*
 * انتهای مرحله فعلی.
 */
VOID   WdnpPtiEndStep(WDNP_PTI *pti);

/*
 * انتهای پکت — total رو ثبت کن.
 */
VOID   WdnpPtiEndPacket(WDNP_PTI *pti);

/*
 * Query
 */
typedef struct {
    const char *Name;
    UINT32      Samples;
    UINT32      AvgUs;
    UINT32      MaxUs;
    UINT32      P95Us;
} WDNP_PTI_RESULT;

VOID   WdnpPtiGetResults(WDNP_PTI *pti,
                          WDNP_PTI_RESULT *out,
                          UINT32 max_out);

/* مرحله‌ای که بیشترین زمان رو می‌گیره */
const char *WdnpPtiGetBottleneck(WDNP_PTI *pti);

char  *WdnpPtiStatsJson(WDNP_PTI *pti);
VOID   WdnpPtiTick(WDNP_PTI *pti, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif