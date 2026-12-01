/*
 * windivert_np_circuit_breaker.h
 *
 * ★ Overload Circuit Breaker ★
 *
 * مشکل:
 *   زیر بار سنگین، بعضی featureهای NP خیلی گران می‌شن
 *   (RS FEC، Dedup، Fingerprint، Loss Classifier، ...).
 *   اگه همه‌شون فعال بمونن، CPU به گلوگاه تبدیل می‌شه و
 *   latency Gateway می‌ره بالا → بدتر از نبودنشون.
 *
 * راه‌حل:
 *   - مانیتور نرخ پکت‌های پردازش‌شده در ثانیه
 *   - اگه از آستانه گذشت، featureهای غیرحیاتی خاموش می‌شن
 *   - به ترتیب اولویت (کم‌اهمیت‌ترها اول)
 *   - وقتی بار کم شد، دوباره روشن می‌شن
 *
 * سه سطح overload:
 *   - NORMAL:   همه featureها روشن
 *   - ELEVATED: featureهای گران خاموش (Loss Classifier، Cadence)
 *   - CRITICAL: فقط core pipeline (flow, ack, dscp, mtu)
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_CIRCUIT_BREAKER_H
#define __WINDIVERT_NP_CIRCUIT_BREAKER_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Levels                                                        */
/* ============================================================ */

typedef enum {
    WDNP_CB_LEVEL_NORMAL   = 0,   /* همه روشن */
    WDNP_CB_LEVEL_ELEVATED = 1,   /* featureهای گران خاموش */
    WDNP_CB_LEVEL_HIGH     = 2,   /* فقط حیاتی */
    WDNP_CB_LEVEL_CRITICAL = 3,   /* فقط core */
} WDNP_CB_LEVEL;

/* ============================================================ */
/* Feature tier                                                  */
/* ============================================================ */

/*
 * Featureهای گران به ترتیب هزینه:
 *   Tier 1 (خیلی گران): RS FEC، Ablation
 *   Tier 2 (گران): Loss Classifier، Cadence، Fingerprint
 *   Tier 3 (متوسط): Path Anomaly، Feature Matrix، TCP Infer
 *   Tier 4 (ارزان): Path Trace، Queue Residence، Bufferbloat
 *   Tier 5 (حیاتی): Flow، Ack، Reliability، MTU، DSCP
 */

#define WDNP_CB_TIER_CRITICAL  5
#define WDNP_CB_TIER_CHEAP     4
#define WDNP_CB_TIER_MEDIUM    3
#define WDNP_CB_TIER_EXPENSIVE 2
#define WDNP_CB_TIER_VERY_EXPENSIVE 1

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_CIRCUIT_BREAKER {
    WDNP_CONFIG     *Cfg;
    BOOL             Enabled;

    /* ---- PPS monitoring ---- */
    volatile LONG64  PacketsTotal;
    UINT64           LastSampleMs;
    UINT64           LastSampleCount;
    UINT32           CurrentPps;

    /* ---- EMA of PPS ---- */
    double           PpsEma;
    double           PpsPeak;

    /* ---- thresholds ---- */
    UINT32           ElevatedThresholdPps;   /* > این → ELEVATED */
    UINT32           HighThresholdPps;       /* > این → HIGH */
    UINT32           CriticalThresholdPps;   /* > این → CRITICAL */

    /* ---- hysteresis ---- */
    UINT32           HysteresisMs;           /* حداقل مدت در سطح قبل از تغییر */
    UINT64           LastLevelChangeMs;

    /* ---- current state ---- */
    WDNP_CB_LEVEL    Level;
    WDNP_CB_LEVEL    PrevLevel;

    /* ---- feature flags (bitmask) ---- */
    UINT32           EnabledTiers;           /* بیت‌های Tier */

    /* ---- counters ---- */
    volatile LONG64  TotalTransitions;
    volatile LONG64  TotalElevatedTimeMs;
    volatile LONG64  TotalCriticalTimeMs;
    UINT64           LastElevatedStartMs;
    UINT64           LastCriticalStartMs;

    CRITICAL_SECTION Lock;
} WDNP_CIRCUIT_BREAKER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpCircuitBreakerInit(WDNP_CIRCUIT_BREAKER *cb, WDNP_CONFIG *cfg);
VOID   WdnpCircuitBreakerDestroy(WDNP_CIRCUIT_BREAKER *cb);

/*
 * روی هر پکت صدا بزن (فقط counter — سریع).
 */
VOID   WdnpCircuitBreakerOnPacket(WDNP_CIRCUIT_BREAKER *cb);

/*
 * در tick صدا بزن — تصمیم می‌گیره و level رو عوض می‌کنه.
 */
VOID   WdnpCircuitBreakerTick(WDNP_CIRCUIT_BREAKER *cb,
                               UINT64 now_ms,
                               UINT32 cpu_load_pct);

/*
 * آیا یک tier فعال است؟
 */
BOOL   WdnpCircuitBreakerTierEnabled(WDNP_CIRCUIT_BREAKER *cb, UINT8 tier);

/*
 * Query
 */
WDNP_CB_LEVEL WdnpCircuitBreakerGetLevel(WDNP_CIRCUIT_BREAKER *cb);
UINT32 WdnpCircuitBreakerGetPps(WDNP_CIRCUIT_BREAKER *cb);

const char *WdnpCircuitBreakerLevelName(WDNP_CB_LEVEL level);

char  *WdnpCircuitBreakerStatsJson(WDNP_CIRCUIT_BREAKER *cb);

#ifdef __cplusplus
}
#endif
#endif