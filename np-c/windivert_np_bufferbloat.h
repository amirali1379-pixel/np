/*
 * windivert_np_bufferbloat.h
 *
 * ★ Bufferbloat Detector ★
 *
 * تشخیص اینکه افزایش RTT ناشی از پر شدن صف (bufferbloat) است
 * یا ناشی از مسیر/ازدحام واقعی.
 *
 * روش:
 *   - نگه‌داری baseline RTT (کمینه‌ی مشاهده‌شده در پنجره‌ی طولانی)
 *   - محاسبه‌ی RTT excess = current - baseline
 *   - همبستگی RTT excess با load (نرخ ارسال)
 *   - اگر excess بالا + load بالا → bufferbloat
 *   - اگر excess بالا + load پایین → مسیر مشکل داره
 *
 * تفاوت با pure queue depth:
 *   queue depth فقط می‌گه صف ما پر شده
 *   bufferbloat detector می‌گه کل مسیر در حال انباشته شدن هست
 *
 * ورودی‌ها:
 *   - RTT از WDNP_RTT_TRACKER
 *   - Load از core (packets/bytes در ثانیه)
 *
 * خروجی:
 *   - WDNP_BB_STATE: CLEAN / SUSPECT / CONFIRMED / PATH_ISSUE
 *   - شدت (0..100)
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_BUFFERBLOAT_H
#define __WINDIVERT_NP_BUFFERBLOAT_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_BB_BASELINE_SAMPLES   64u    /* پنجره‌ی baseline RTT */
#define WDNP_BB_HISTORY_SLOTS      32u    /* تاریخچه برای correlation */

/* ============================================================ */
/* State                                                         */
/* ============================================================ */

typedef enum {
    WDNP_BB_CLEAN      = 0,   /* شبکه سالم */
    WDNP_BB_SUSPECT    = 1,   /* RTT excess کم — مشکوک */
    WDNP_BB_CONFIRMED  = 2,   /* bufferbloat تأیید شده */
    WDNP_BB_PATH_ISSUE = 3,   /* RTT بالا ولی ناشی از صف نیست */
} WDNP_BB_STATE;

/* ============================================================ */
/* Detector                                                      */
/* ============================================================ */

typedef struct WDNP_BUFFERBLOAT {
    WDNP_CONFIG     *Cfg;

    /* ---- Baseline RTT ---- */
    UINT32          BaselineRing[WDNP_BB_BASELINE_SAMPLES];
    UINT8           BaselineIdx;
    UINT8           BaselineCount;
    UINT32          BaselineMinUs;          /* کمینه‌ی مطلق مشاهده‌شده */
    UINT64          BaselineLastUpdateMs;

    /* ---- Sample history برای correlation ---- */
    struct {
        UINT32  RttUs;              /* RTT sample */
        UINT32  LoadPps;            /* packets per second در زمان نمونه */
        UINT32  LoadBps;            /* bytes per second */
        UINT64  AtMs;
    } History[WDNP_BB_HISTORY_SLOTS];
    UINT8           HistoryIdx;
    UINT8           HistoryCount;

    /* ---- Current state ---- */
    WDNP_BB_STATE   State;
    UINT8           Severity;        /* 0..100 */
    UINT32          RttExcessUs;     /* current - baseline */
    UINT32          RttCurrentUs;
    UINT32          LoadPps;
    UINT32          LoadBps;

    /* ---- Correlation coefficient (-1..1) ---- */
    double          Correlation;

    /* ---- Counters ---- */
    volatile LONG64 TotalSamples;
    volatile LONG64 TotalBbEvents;   /* transitions به CONFIRMED */
    volatile LONG64 TotalPathIssues;
    volatile LONG64 TotalCleanTransitions;

    /* ---- Last transition ---- */
    WDNP_BB_STATE   PreviousState;
    UINT64          LastTransitionMs;

    CRITICAL_SECTION Lock;
} WDNP_BUFFERBLOAT;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpBufferbloatInit(WDNP_BUFFERBLOAT *bb, WDNP_CONFIG *cfg);
VOID   WdnpBufferbloatDestroy(WDNP_BUFFERBLOAT *bb);

/*
 * هر بار که RTT sample جدید میاد صدا بزن.
 *   rtt_us  : مقدار RTT (میکروثانیه)
 *   load_pps: نرخ ارسال فعلی (packets/sec)
 *   load_bps: نرخ ارسال فعلی (bytes/sec)
 *   now_ms  : زمان فعلی (میلی‌ثانیه)
 */
VOID   WdnpBufferbloatOnSample(WDNP_BUFFERBLOAT *bb,
                                UINT32 rtt_us,
                                UINT32 load_pps,
                                UINT32 load_bps,
                                UINT64 now_ms);

/* Query */
WDNP_BB_STATE WdnpBufferbloatGetState(WDNP_BUFFERBLOAT *bb);
UINT8         WdnpBufferbloatGetSeverity(WDNP_BUFFERBLOAT *bb);
UINT32        WdnpBufferbloatGetBaselineUs(WDNP_BUFFERBLOAT *bb);
UINT32        WdnpBufferbloatGetExcessUs(WDNP_BUFFERBLOAT *bb);
double        WdnpBufferbloatGetCorrelation(WDNP_BUFFERBLOAT *bb);

/* Reset baseline — مثلاً بعد از تغییر مسیر یا تونل */
VOID   WdnpBufferbloatResetBaseline(WDNP_BUFFERBLOAT *bb);

/* JSON */
char  *WdnpBufferbloatStatsJson(WDNP_BUFFERBLOAT *bb);

/* Periodic tick (internal correlation recompute + log) */
VOID   WdnpBufferbloatTick(WDNP_BUFFERBLOAT *bb, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_BUFFERBLOAT_H */