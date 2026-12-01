/*
 * windivert_np_rs_fec.h
 *
 * ★ Reed-Solomon FEC ★
 *
 * XOR FEC فعلی فقط می‌تونه یک پکت گم‌شده رو بازیابی کنه.
 * RS FEC می‌تونه K پکت از N+K پکت رو بازیابی کنه.
 *
 * کاربرد در NP:
 *   - برای تونل‌های اختصاصی (endpoint سازگار)
 *   - برای Reliability layer که XOR دارد، جایگزین می‌شه
 *
 * روی Gateway (بدون تونل):
 *   - XOR تنها کاری است که می‌شه کرد
 *   - RS فقط اگه Reliability فعال باشه و دو طرف سازگار باشن
 *
 * الگوریتم: Systematic RS با Cauchy matrix (Backblaze approach)
 *   - data blocks: D0, D1, ..., D(k-1)
 *   - parity blocks: P0, P1, ..., P(m-1)
 *   - هر P = combination of D's
 *   - بازیابی: با هر k بلوک از k+m، همه بازیابی می‌شن
 *
 * GF(256) arithmetic — میدون گالوا.
 *
 * Packet ownership: caller owns buffers.
 */

#ifndef __WINDIVERT_NP_RS_FEC_H
#define __WINDIVERT_NP_RS_FEC_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_RS_MAX_DATA_BLOCKS   16u   /* k */
#define WDNP_RS_MAX_PARITY_BLOCKS 8u    /* m */
#define WDNP_RS_MAX_BLOCK_SIZE    1400u /* بایت — اندازه‌ی هر بلوک */
#define WDNP_RS_MAX_TOTAL         (WDNP_RS_MAX_DATA_BLOCKS + WDNP_RS_MAX_PARITY_BLOCKS)

/* ============================================================ */
/* API — GF(256) init                                            */
/* ============================================================ */

/*
 * راه‌اندازی جداول GF(256). یک‌بار در init صدا بزن.
 */
VOID WdnpRsFecInit(VOID);

/* ============================================================ */
/* Encoder                                                       */
/* ============================================================ */

/*
 * ساخت parity blocks از data blocks.
 *
 *   data_blocks       : آرایه‌ی k بلوک داده (هر کدوم به block_size بایت)
 *   k                 : تعداد بلوک‌های داده (1..16)
 *   m                 : تعداد بلوک‌های parity (1..8)
 *   block_size        : اندازه‌ی هر بلوک (1..1400)
 *   parity_out        : آرایه‌ی m بلوک خروجی (caller باید pre-allocate کنه)
 *
 * Returns: TRUE اگه موفق
 */
BOOL WdnpRsFecEncode(const UINT8 *const *data_blocks,
                      UINT32 k,
                      UINT32 m,
                      UINT16 block_size,
                      UINT8 **parity_out);

/* ============================================================ */
/* Decoder                                                       */
/* ============================================================ */

/*
 * بازیابی بلوک‌های گم‌شده.
 *
 *   blocks_in         : آرایه‌ی k+m بلوک — NULL یعنی گم‌شده
 *   present_flags     : آرایه‌ی k+m — TRUE=موجود، FALSE=گم‌شده
 *   k, m              : مثل encode
 *   block_size        : اندازه‌ی هر بلوک
 *   blocks_out        : آرایه‌ی k+m — خروجی (caller owns pointers)
 *                       بلوک‌های موجود copy می‌شن، گم‌شده‌ها بازیابی
 *
 * Returns: TRUE اگه توانست بازیابی کند
 *          FALSE اگه تعداد گم‌شده‌ها > m
 */
BOOL WdnpRsFecDecode(UINT8 *const *blocks_in,
                      const BOOL *present_flags,
                      UINT32 k,
                      UINT32 m,
                      UINT16 block_size,
                      UINT8 **blocks_out);

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

/* محاسبه‌ی حداقل parity لازم برای recovery با p% loss */
UINT32 WdnpRsFecParityForLoss(double loss_pct, UINT32 k);

/* ============================================================ */
/* State — per flow                                             */
/* ============================================================ */

typedef struct {
    WDNP_FLOW_KEY   Key;
    BOOL            InUse;

    /* ---- encoder state (data blocks pending) ---- */
    UINT8          *DataBlocks[WDNP_RS_MAX_DATA_BLOCKS];
    UINT16          DataLens[WDNP_RS_MAX_DATA_BLOCKS];
    UINT32          DataCount;             /* چقدر پر شده */
    UINT16          BlockSize;             /* اندازه‌ی بلوک فعلی */

    /* ---- decoder state (received blocks pending) ---- */
    UINT8          *RxBlocks[WDNP_RS_MAX_TOTAL];
    BOOL            RxPresent[WDNP_RS_MAX_TOTAL];
    UINT32          RxCount;
    UINT32          RxGeneration;          /* شماره‌ی گروه */

    /* ---- config per flow ---- */
    UINT32          K;                     /* data blocks */
    UINT32          M;                     /* parity blocks */

    /* ---- آمار ---- */
    UINT64          TotalEncodes;
    UINT64          TotalDecodes;
    UINT64          TotalRecovered;
    UINT64          TotalFailed;
    UINT64          BytesRecovered;

    UINT64          LastSeenMs;
} WDNP_RS_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_RS_FEC {
    WDNP_CONFIG     *Cfg;

    WDNP_RS_FLOW     Flows[256];           /* فقط 256 flow gaming */
    UINT32           Count;

    volatile LONG64  TotalEncodes;
    volatile LONG64  TotalDecodes;
    volatile LONG64  TotalRecovered;
    volatile LONG64  TotalFailed;

    BOOL             Initialized;

    CRITICAL_SECTION Lock;
} WDNP_RS_FEC;

BOOL   WdnpRsFecMgrInit(WDNP_RS_FEC *rs, WDNP_CONFIG *cfg);
VOID   WdnpRsFecMgrDestroy(WDNP_RS_FEC *rs);

/*
 * روی هر پکت داده صدا بزن.
 *   key          : flow
 *   data, len    : payload
 *   out_parity   : اگه parity آماده شد، اینجا می‌ذاره (caller owns)
 *   out_parity_len : طول parity
 *
 * Returns: TRUE اگه parity ساخته شد
 */
BOOL   WdnpRsFecMgrOnSend(WDNP_RS_FEC *rs,
                           const WDNP_FLOW_KEY *key,
                           const UINT8 *data, UINT len,
                           UINT8 **out_parity, UINT *out_parity_len);

/*
 * روی دریافت پکت صدا بزن.
 *   key          : flow
 *   data, len    : payload
 *   is_parity    : TRUE اگه parity هست
 *   group_seq    : شماره‌ی گروه
 *   index        : شماره‌ی بلوک (0..k-1 برای data، k..k+m-1 برای parity)
 *   out_recovered : اگه بازیابی شد، caller می‌گیره
 */
VOID   WdnpRsFecMgrOnRecv(WDNP_RS_FEC *rs,
                           const WDNP_FLOW_KEY *key,
                           const UINT8 *data, UINT len,
                           BOOL is_parity,
                           UINT32 group_seq,
                           UINT32 index,
                           UINT8 **out_recovered,
                           UINT *out_recovered_len);

VOID   WdnpRsFecMgrRemoveFlow(WDNP_RS_FEC *rs, const WDNP_FLOW_KEY *key);
UINT32 WdnpRsFecMgrCleanupStale(WDNP_RS_FEC *rs, UINT64 now_ms, UINT64 idle_ms);

char  *WdnpRsFecStatsJson(WDNP_RS_FEC *rs);
VOID   WdnpRsFecTick(WDNP_RS_FEC *rs, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif