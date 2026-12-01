/*
 * windivert_np_crosslayer.h
 *
 * ★ Cross-Layer Correlation ★
 *
 * ربط دادن metricهای لایه‌های مختلف:
 *   - RTT (شبکه)
 *   - jitter (شبکه)
 *   - loss (شبکه)
 *   - queue depth (صف داخلی)
 *   - path trace latency (پردازش داخلی)
 *   - Congestion Fusion score (تصمیم)
 *   - CPU load (سیستم)
 *
 * هدف:
 *   - اگه loss و queue depth هم‌زمان بالا رفتن → مشکل داخلیه
 *   - اگه loss بالا و queue پایین → مشکل مسیره
 *   - اگه RTT و path trace هم‌زمان رفتن → Gateway گلوگاهه
 *
 * این ماژول alert تولید می‌کنه، تصمیم نمی‌گیره.
 */

#ifndef __WINDIVERT_NP_CROSSLAYER_H
#define __WINDIVERT_NP_CROSSLAYER_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_XL_HISTORY  64u

typedef enum {
    WDNP_XL_DIAG_NONE            = 0,
    WDNP_XL_DIAG_INTERNAL_BLOAT  = 1,   /* صف داخلی Gateway */
    WDNP_XL_DIAG_PATH_BLOAT      = 2,   /* مسیر شبکه */
    WDNP_XL_DIAG_CPU_BOUND       = 3,   /* Gateway CPU گلوگاهه */
    WDNP_XL_DIAG_LOSS_RANDOM     = 4,
    WDNP_XL_DIAG_LOSS_BURST      = 5,
    WDNP_XL_DIAG_UNKNOWN         = 6,
} WDNP_XL_DIAGNOSIS;

typedef struct {
    UINT32   RttUs;
    UINT32   JitterUs;
    UINT32   LossPct100;
    UINT32   QueueDepth;
    UINT32   PathLatencyUs;
    UINT32   FusionScore;
    UINT32   CpuLoadPct;      /* تقریبی */
    UINT64   AtMs;
} WDNP_XL_SAMPLE;

typedef struct WDNP_CROSSLAYER {
    WDNP_CONFIG     *Cfg;

    WDNP_XL_SAMPLE  History[WDNP_XL_HISTORY];
    UINT8           HistIdx;
    UINT8           HistCount;

    WDNP_XL_DIAGNOSIS LastDiagnosis;
    UINT64           LastDiagnosisMs;

    /* correlation coefficients */
    double          RttQueueCorr;
    double          RttPathCorr;
    double          LossQueueCorr;
    double          CpuRttCorr;

    volatile LONG64 TotalDiagnoses;
    volatile LONG64 TotalInternalBloat;
    volatile LONG64 TotalPathBloat;
    volatile LONG64 TotalCpuBound;

    CRITICAL_SECTION Lock;
} WDNP_CROSSLAYER;

BOOL WdnpCrossLayerInit(WDNP_CROSSLAYER *xl, WDNP_CONFIG *cfg);
VOID WdnpCrossLayerDestroy(WDNP_CROSSLAYER *xl);

VOID WdnpCrossLayerRecord(WDNP_CROSSLAYER *xl,
                           UINT32 rtt_us, UINT32 jitter_us,
                           UINT32 loss_pct100, UINT32 queue_depth,
                           UINT32 path_latency_us, UINT32 fusion_score,
                           UINT32 cpu_load_pct,
                           UINT64 now_ms);

WDNP_XL_DIAGNOSIS WdnpCrossLayerDiagnose(WDNP_CROSSLAYER *xl);
const char *WdnpCrossLayerDiagnosisName(WDNP_XL_DIAGNOSIS d);

char  *WdnpCrossLayerStatsJson(WDNP_CROSSLAYER *xl);
VOID   WdnpCrossLayerTick(WDNP_CROSSLAYER *xl, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif