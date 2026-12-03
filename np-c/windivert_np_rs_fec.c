/*
 * windivert_np_rs_fec.c
 *
 * ★ Reed-Solomon FEC — implementation ★
 *
 * GF(256) با primitive polynomial: x^8 + x^4 + x^3 + x^2 + 1 (0x11D)
 *
 * Encoder: Systematic RS با Cauchy matrix
 *   matrix[i][j] = 1 / (i ^ (j + k))    برای i in [0,m), j in [0,k)
 *   parity[i] = sum_j matrix[i][j] * data[j]
 *
 * Decoder: با N داده و M parity، هر k بلوک از k+m رو می‌گیریم،
 * matrix معکوس رو حساب می‌کنیم، data رو بازیابی.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "windivert_np_rs_fec.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* GF(256) tables                                                */
/* ============================================================ */

static UINT8  g_gf_exp[512];
static UINT8  g_gf_log[256];
static BOOL   g_gf_ready = FALSE;

VOID WdnpRsFecInit(VOID)
{
    UINT32 i;
    UINT16 x;

    if (g_gf_ready) return;

    x = 1;
    for (i = 0; i < 255; i++) {
        g_gf_exp[i] = (UINT8)x;
        g_gf_log[x] = (UINT8)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (i = 255; i < 512; i++) {
        g_gf_exp[i] = g_gf_exp[i - 255];
    }
    g_gf_log[0] = 0;

    g_gf_ready = TRUE;
}

static UINT8 nprs_gf_mul(UINT8 a, UINT8 b)
{
    if (a == 0 || b == 0) return 0;
    return g_gf_exp[g_gf_log[a] + g_gf_log[b]];
}

static UINT8 nprs_gf_div(UINT8 a, UINT8 b)
{
    if (b == 0) return 0;
    if (a == 0) return 0;
    return g_gf_exp[(g_gf_log[a] + 255 - g_gf_log[b]) % 255];
}

static UINT8 nprs_gf_pow(UINT8 a, UINT32 n)
{
    if (n == 0) return 1;
    if (a == 0) return 0;
    return g_gf_exp[(g_gf_log[a] * n) % 255];
}

static UINT8 nprs_gf_inv(UINT8 a)
{
    if (a == 0) return 0;
    return g_gf_exp[(255 - g_gf_log[a]) % 255];
}

/* ============================================================ */
/* Matrix operations                                             */
/* ============================================================ */

/* ضرب ماتریس a (rows_a x cols_a) در بردار x (cols_a) → y (rows_a) */
static VOID nprs_mat_mul(UINT8 *y, const UINT8 *a, UINT32 rows,
                          UINT32 cols, const UINT8 *x)
{
    UINT32 i, j;
    for (i = 0; i < rows; i++) {
        UINT8 sum = 0;
        for (j = 0; j < cols; j++) {
            sum ^= nprs_gf_mul(a[i * cols + j], x[j]);
        }
        y[i] = sum;
    }
}

/* معکوس ماتریس n x n (Gauss-Jordan) */
static BOOL nprs_mat_inv(UINT8 *in_out, UINT32 n)
{
    UINT8 aug[48 * 96];   /* n<=48, 2n<=96 */
    UINT32 i, j, k;

    if (n > 48) return FALSE;

    /* ساخت augmented matrix [A | I] */
    for (i = 0; i < n; i++) {
        for (j = 0; j < n; j++) {
            aug[i * (2 * n) + j] = in_out[i * n + j];
        }
        for (j = 0; j < n; j++) {
            aug[i * (2 * n) + n + j] = (i == j) ? 1 : 0;
        }
    }

    /* Gauss-Jordan */
    for (i = 0; i < n; i++) {
        /* پیدا کردن pivot غیرصفر */
        UINT32 pivot = i;
        for (k = i; k < n; k++) {
            if (aug[k * (2 * n) + i] != 0) { pivot = k; break; }
        }
        if (aug[pivot * (2 * n) + i] == 0) return FALSE;

        /* swap rows */
        if (pivot != i) {
            for (j = 0; j < 2 * n; j++) {
                UINT8 t = aug[i * (2 * n) + j];
                aug[i * (2 * n) + j] = aug[pivot * (2 * n) + j];
                aug[pivot * (2 * n) + j] = t;
            }
        }

        /* scale pivot row */
        {
            UINT8 pivot_inv = nprs_gf_inv(aug[i * (2 * n) + i]);
            for (j = 0; j < 2 * n; j++) {
                aug[i * (2 * n) + j] = nprs_gf_mul(aug[i * (2 * n) + j], pivot_inv);
            }
        }

        /* eliminate other rows */
        for (k = 0; k < n; k++) {
            if (k == i) continue;
            UINT8 factor = aug[k * (2 * n) + i];
            if (factor == 0) continue;
            for (j = 0; j < 2 * n; j++) {
                aug[k * (2 * n) + j] ^=
                    nprs_gf_mul(factor, aug[i * (2 * n) + j]);
            }
        }
    }

    /* extract inverse */
    for (i = 0; i < n; i++) {
        for (j = 0; j < n; j++) {
            in_out[i * n + j] = aug[i * (2 * n) + n + j];
        }
    }
    return TRUE;
}

/* ============================================================ */
/* Cauchy matrix                                                 */
/* ============================================================ */

/*
 * Cauchy matrix:
 *   M[i][j] = 1 / (x_i ^ y_j)
 *   x_i = parity index (i + k), y_j = data index (j)
 *
 * برای systematic RS، ماتریس کامل [I | C] است:
 *   - k×k بخش اول = I (data copy)
 *   - m×k بخش دوم = Cauchy
 */
static VOID nprs_cauchy_matrix(UINT8 *out, UINT32 m, UINT32 k)
{
    UINT32 i, j;
    for (i = 0; i < m; i++) {
        for (j = 0; j < k; j++) {
            /* i در [0,m), j در [0,k) */
            UINT8 denom = (UINT8)((i + k) ^ j);
            out[i * k + j] = nprs_gf_inv(denom);
        }
    }
}

/* ============================================================ */
/* Encoder                                                       */
/* ============================================================ */

BOOL WdnpRsFecEncode(const UINT8 *const *data_blocks,
                      UINT32 k,
                      UINT32 m,
                      UINT16 block_size,
                      UINT8 **parity_out)
{
    UINT8  matrix[WDNP_RS_MAX_PARITY_BLOCKS * WDNP_RS_MAX_DATA_BLOCKS];
    UINT32 i, j, b;

    if (!g_gf_ready) WdnpRsFecInit();
    if (!data_blocks || !parity_out) return FALSE;
    if (k < 1 || k > WDNP_RS_MAX_DATA_BLOCKS) return FALSE;
    if (m < 1 || m > WDNP_RS_MAX_PARITY_BLOCKS) return FALSE;
    if (block_size == 0 || block_size > WDNP_RS_MAX_BLOCK_SIZE) return FALSE;

    /* ساخت Cauchy matrix */
    nprs_cauchy_matrix(matrix, m, k);

    /* برای هر parity block */
    for (i = 0; i < m; i++) {
        UINT8 *p = parity_out[i];
        if (!p) return FALSE;

        /* صفر کردن */
        for (b = 0; b < block_size; b++) p[b] = 0;

        /* XOR ترکیب */
        for (j = 0; j < k; j++) {
            UINT8 coef = matrix[i * k + j];
            const UINT8 *d = data_blocks[j];
            if (!d || coef == 0) continue;

            for (b = 0; b < block_size; b++) {
                p[b] ^= nprs_gf_mul(coef, d[b]);
            }
        }
    }

    return TRUE;
}

/* ============================================================ */
/* Decoder                                                       */
/* ============================================================ */

BOOL WdnpRsFecDecode(UINT8 *const *blocks_in,
                      const BOOL *present_flags,
                      UINT32 k,
                      UINT32 m,
                      UINT16 block_size,
                      UINT8 **blocks_out)
{
    UINT8  matrix[WDNP_RS_MAX_TOTAL * WDNP_RS_MAX_TOTAL];
    UINT8  inv[WDNP_RS_MAX_TOTAL * WDNP_RS_MAX_TOTAL];
    UINT32 missing_indices[WDNP_RS_MAX_PARITY_BLOCKS];
    UINT32 n_missing = 0;
    UINT32 i, j, b;

    if (!g_gf_ready) WdnpRsFecInit();
    if (!blocks_in || !present_flags || !blocks_out) return FALSE;
    if (k < 1 || k > WDNP_RS_MAX_DATA_BLOCKS) return FALSE;
    if (m < 1 || m > WDNP_RS_MAX_PARITY_BLOCKS) return FALSE;

    /* پیدا کردن گم‌شده‌ها */
    for (i = 0; i < k + m; i++) {
        if (!present_flags[i]) {
            if (n_missing >= m) return FALSE;   /* بیش از حد گم‌شده */
            missing_indices[n_missing++] = i;
        }
    }

    if (n_missing == 0) {
        /* همه موجود — فقط copy */
        for (i = 0; i < k + m; i++) {
            blocks_out[i] = blocks_in[i];
        }
        return TRUE;
    }

    /* ساخت ماتریس کامل [I | C] که k+m در k است
     * ولی ما فقط k سطر از اون رو لازم داریم:
     *   - k-m سطر از I (data)
     *   - m سطر از C (parity)
     *
     * rows = k, cols = k
     */
    {
        /* کدوم سطرها رو استفاده کنیم؟ */
        UINT32 row_idx = 0;

        /* اول data های موجود */
        for (i = 0; i < k && row_idx < k; i++) {
            if (present_flags[i]) {
                /* سطر i از I */
                for (j = 0; j < k; j++) {
                    matrix[row_idx * k + j] = (i == j) ? 1 : 0;
                }
                row_idx++;
            }
        }

        /* بعد parity های موجود */
        {
            UINT8 cauchy[WDNP_RS_MAX_PARITY_BLOCKS * WDNP_RS_MAX_DATA_BLOCKS];
            nprs_cauchy_matrix(cauchy, m, k);

            for (i = 0; i < m && row_idx < k; i++) {
                if (present_flags[k + i]) {
                    for (j = 0; j < k; j++) {
                        matrix[row_idx * k + j] = cauchy[i * k + j];
                    }
                    row_idx++;
                }
            }
        }
    }

    /* معکوس ماتریس */
    memcpy(inv, matrix, k * k);
    if (!nprs_mat_inv(inv, k)) {
        WdxControlLogAt(CC_LOG_ERROR,
            "RS FEC: matrix not invertible (k=%u m=%u missing=%u)\n",
            (unsigned)k, (unsigned)m, (unsigned)n_missing);
        return FALSE;
    }

    /* بازیابی data blocks گم‌شده
     * data_out = inv * selected_blocks
     */
    for (i = 0; i < k; i++) {
        if (present_flags[i]) continue;

        /* بلوک i گم‌شده — بازیابی */
        UINT8 *out = blocks_out[i];
        if (!out) return FALSE;

        for (b = 0; b < block_size; b++) out[b] = 0;

        /* جمع با ضرایب ماتریس معکوس */
        {
            UINT32 row = 0;
            /* data های موجود */
            for (j = 0; j < k; j++) {
                if (!present_flags[j]) continue;
                UINT8 coef = inv[i * k + row];
                const UINT8 *d = blocks_in[j];
                UINT32 bb;
                if (!d || coef == 0) { row++; continue; }
                for (bb = 0; bb < block_size; bb++) {
                    out[bb] ^= nprs_gf_mul(coef, d[bb]);
                }
                row++;
            }
            /* parity های موجود */
            for (j = 0; j < m && row < k; j++) {
                if (!present_flags[k + j]) continue;
                UINT8 coef = inv[i * k + row];
                const UINT8 *d = blocks_in[k + j];
                UINT32 bb;
                if (!d || coef == 0) { row++; continue; }
                for (bb = 0; bb < block_size; bb++) {
                    out[bb] ^= nprs_gf_mul(coef, d[bb]);
                }
                row++;
            }
        }
    }

    /* بقیه بلوک‌ها رو copy کن */
    for (i = 0; i < k + m; i++) {
        if (!present_flags[i]) continue;
        if (blocks_out[i] == NULL) {
            blocks_out[i] = blocks_in[i];
        }
    }

    return TRUE;
}

/* ============================================================ */
/* Helper                                                        */
/* ============================================================ */

UINT32 WdnpRsFecParityForLoss(double loss_pct, UINT32 k)
{
    /* حداقل m که با p% loss، احتمال موفقیت بالا باشه:
     * p^m < 0.01 → m >= log(0.01) / log(p)
     */
    double p;
    if (loss_pct < 0.01) return 1;
    if (loss_pct > 50.0) loss_pct = 50.0;
    p = loss_pct / 100.0;

    {
        UINT32 m = 1;
        double prob = p;
        while (prob > 0.01 && m < WDNP_RS_MAX_PARITY_BLOCKS) {
            prob *= p;
            m++;
        }
        (VOID)k;
        return m;
    }
}

/* ============================================================ */
/* Manager — Init/Destroy                                        */
/* ============================================================ */

BOOL WdnpRsFecMgrInit(WDNP_RS_FEC *rs, WDNP_CONFIG *cfg)
{
    if (!rs || !cfg) return FALSE;
    WdnpZero(rs, sizeof(*rs));
    rs->Cfg = cfg;
    WdnpRsFecInit();
    rs->Initialized = TRUE;
    InitializeCriticalSection(&rs->Lock);
    WdxControlLogAt(CC_LOG_INFO,
        "RS FEC init: enabled=%d k=%u m=%u max_block=%u\n",
        cfg->RsFecCfg.Enabled ? 1 : 0,
        (unsigned)cfg->RsFecCfg.DefaultK,
        (unsigned)cfg->RsFecCfg.DefaultM,
        (unsigned)WDNP_RS_MAX_BLOCK_SIZE);
    return TRUE;
}

VOID WdnpRsFecMgrDestroy(WDNP_RS_FEC *rs)
{
    UINT32 i, j;
    if (!rs) return;

    EnterCriticalSection(&rs->Lock);
    for (i = 0; i < 256; i++) {
        WDNP_RS_FLOW *f = &rs->Flows[i];
        if (!f->InUse) continue;
        for (j = 0; j < f->DataCount; j++) {
            if (f->DataBlocks[j]) HeapFree(GetProcessHeap(), 0, f->DataBlocks[j]);
        }
        for (j = 0; j < WDNP_RS_MAX_TOTAL; j++) {
            if (f->RxBlocks[j]) HeapFree(GetProcessHeap(), 0, f->RxBlocks[j]);
        }
    }
    LeaveCriticalSection(&rs->Lock);
    DeleteCriticalSection(&rs->Lock);
}

/* ============================================================ */
/* Manager — per flow                                            */
/* ============================================================ */

static WDNP_RS_FLOW *nprs_find(WDNP_RS_FEC *rs,
                                const WDNP_FLOW_KEY *k,
                                BOOL create)
{
    UINT32 i;
    WDNP_RS_FLOW *free_slot = NULL;

    for (i = 0; i < 256; i++) {
        WDNP_RS_FLOW *f = &rs->Flows[i];
        if (f->InUse && WdnpKeyEqual(&f->Key, k)) return f;
        if (!f->InUse && !free_slot) free_slot = f;
    }

    if (create && free_slot) {
        UINT32 kk = rs->Cfg->RsFecCfg.DefaultK;
        UINT32 mm = rs->Cfg->RsFecCfg.DefaultM;

        if (kk < 1)  kk = 1;
        if (kk > WDNP_RS_MAX_DATA_BLOCKS) kk = WDNP_RS_MAX_DATA_BLOCKS;
        if (mm < 1)  mm = 1;
        if (mm > WDNP_RS_MAX_PARITY_BLOCKS) mm = WDNP_RS_MAX_PARITY_BLOCKS;

        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse = TRUE;
        free_slot->Key   = *k;
        free_slot->K     = kk;
        free_slot->M     = mm;
        free_slot->LastSeenMs = WdnpNowMs();
        rs->Count++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Manager — OnSend                                              */
/* ============================================================ */

BOOL WdnpRsFecMgrOnSend(WDNP_RS_FEC *rs,
                         const WDNP_FLOW_KEY *key,
                         const UINT8 *data, UINT len,
                         UINT8 **out_parity, UINT *out_parity_len)
{
    WDNP_RS_FLOW *f;
    UINT8 *copy;

    if (out_parity) *out_parity = NULL;
    if (out_parity_len) *out_parity_len = 0;

    if (!rs || !rs->Cfg || !key || !data || len == 0) return FALSE;
    if (!rs->Cfg->RsFecCfg.Enabled) return FALSE;
    if (len > WDNP_RS_MAX_BLOCK_SIZE) return FALSE;

    EnterCriticalSection(&rs->Lock);

    f = nprs_find(rs, key, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&rs->Lock); return FALSE; }

    copy = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, len);
    if (!copy) { LeaveCriticalSection(&rs->Lock); return FALSE; }
    WdnpCopy(copy, data, len);

    /* push به بافر */
    if (f->DataCount >= f->K) {
        /* بافر پر — قدیمی رو دور بنداز */
        if (f->DataBlocks[0]) HeapFree(GetProcessHeap(), 0, f->DataBlocks[0]);
        {
            UINT32 i;
            for (i = 1; i < f->DataCount; i++) {
                f->DataBlocks[i-1] = f->DataBlocks[i];
                f->DataLens[i-1]   = f->DataLens[i];
            }
        }
        f->DataCount--;
    }

    f->DataBlocks[f->DataCount] = copy;
    f->DataLens[f->DataCount]   = (UINT16)len;
    f->DataCount++;
    f->BlockSize = (UINT16)len;

    /* اگه به K رسیدیم، parity بساز */
    if (f->DataCount == f->K) {
        const UINT8 *blocks[WDNP_RS_MAX_DATA_BLOCKS];
        UINT8 *parity[WDNP_RS_MAX_PARITY_BLOCKS];
        UINT32 i;
        UINT16 bs = f->BlockSize;
        BOOL ok = TRUE;

        /* اندازه‌ی یکسان برای همه — pad با صفر */
        for (i = 0; i < f->K; i++) {
            if (f->DataLens[i] != bs) {
                ok = FALSE;
                break;
            }
            blocks[i] = f->DataBlocks[i];
        }

        if (ok) {
            for (i = 0; i < f->M; i++) {
                parity[i] = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, bs);
            }

            if (WdnpRsFecEncode(blocks, f->K, f->M, bs, parity)) {
                /* فقط parity اول رو برگردون */
                if (out_parity) *out_parity = parity[0];
                else HeapFree(GetProcessHeap(), 0, parity[0]);

                for (i = 1; i < f->M; i++) {
                    if (parity[i]) HeapFree(GetProcessHeap(), 0, parity[i]);
                }
                if (out_parity_len) *out_parity_len = bs;

                f->TotalEncodes++;
                InterlockedIncrement64(&rs->TotalEncodes);

                /* reset buffer */
                for (i = 0; i < f->K; i++) {
                    if (f->DataBlocks[i]) HeapFree(GetProcessHeap(), 0, f->DataBlocks[i]);
                    f->DataBlocks[i] = NULL;
                }
                f->DataCount = 0;

                f->LastSeenMs = WdnpNowMs();
                LeaveCriticalSection(&rs->Lock);
                return TRUE;
            } else {
                for (i = 0; i < f->M; i++) {
                    if (parity[i]) HeapFree(GetProcessHeap(), 0, parity[i]);
                }
            }
        }
    }

    f->LastSeenMs = WdnpNowMs();
    LeaveCriticalSection(&rs->Lock);
    return FALSE;
}

/* ============================================================ */
/* Manager — OnRecv                                              */
/* ============================================================ */

VOID WdnpRsFecMgrOnRecv(WDNP_RS_FEC *rs,
                         const WDNP_FLOW_KEY *key,
                         const UINT8 *data, UINT len,
                         BOOL is_parity,
                         UINT32 group_seq,
                         UINT32 index,
                         UINT8 **out_recovered,
                         UINT *out_recovered_len)
{
    WDNP_RS_FLOW *f;

    if (out_recovered) *out_recovered = NULL;
    if (out_recovered_len) *out_recovered_len = 0;

    if (!rs || !rs->Cfg || !key || !data || len == 0) return;
    if (!rs->Cfg->RsFecCfg.Enabled) return;
    if (len > WDNP_RS_MAX_BLOCK_SIZE) return;

    EnterCriticalSection(&rs->Lock);

    f = nprs_find(rs, key, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&rs->Lock); return; }

    /* چک کنیم همین group است */
    if (f->RxGeneration != group_seq) {
        UINT32 i;
        for (i = 0; i < WDNP_RS_MAX_TOTAL; i++) {
            if (f->RxBlocks[i]) HeapFree(GetProcessHeap(), 0, f->RxBlocks[i]);
            f->RxBlocks[i] = NULL;
            f->RxPresent[i] = FALSE;
        }
        f->RxGeneration = group_seq;
        f->RxCount = 0;
    }

    {
        UINT32 total = f->K + f->M;
        UINT32 idx = is_parity ? (f->K + index) : index;

        if (idx >= total) { LeaveCriticalSection(&rs->Lock); return; }

        if (f->RxPresent[idx]) { LeaveCriticalSection(&rs->Lock); return; }

        f->RxBlocks[idx] = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, len);
        if (!f->RxBlocks[idx]) { LeaveCriticalSection(&rs->Lock); return; }
        WdnpCopy(f->RxBlocks[idx], data, len);
        f->RxPresent[idx] = TRUE;
        f->RxCount++;
    }

    /* اگه حداقل K بلوک داریم، تلاش برای decode */
    if (f->RxCount >= f->K) {
        UINT8 *out[WDNP_RS_MAX_TOTAL];
        UINT32 i;
        BOOL any_missing = FALSE;
        BOOL any_recovered = FALSE;

        for (i = 0; i < f->K + f->M; i++) {
            out[i] = NULL;
            if (!f->RxPresent[i] && i < f->K) any_missing = TRUE;
        }

        if (any_missing) {
            if (WdnpRsFecDecode((UINT8 *const *)f->RxBlocks,
                                 (const BOOL *)f->RxPresent,
                                 f->K, f->M, f->BlockSize, out)) {
                for (i = 0; i < f->K; i++) {
                    if (!f->RxPresent[i] && out[i]) {
                        if (out_recovered && !*out_recovered) {
                            *out_recovered = out[i];
                            if (out_recovered_len) *out_recovered_len = f->BlockSize;
                        } else {
                            HeapFree(GetProcessHeap(), 0, out[i]);
                        }
                        any_recovered = TRUE;
                    }
                }

                if (any_recovered) {
                    f->TotalRecovered++;
                    f->BytesRecovered += f->BlockSize;
                    InterlockedIncrement64(&rs->TotalRecovered);
                } else {
                    f->TotalFailed++;
                    InterlockedIncrement64(&rs->TotalFailed);
                }
            } else {
                f->TotalFailed++;
                InterlockedIncrement64(&rs->TotalFailed);
            }
        }

        /* cleanup این group */
        for (i = 0; i < WDNP_RS_MAX_TOTAL; i++) {
            if (f->RxBlocks[i]) HeapFree(GetProcessHeap(), 0, f->RxBlocks[i]);
            f->RxBlocks[i] = NULL;
            f->RxPresent[i] = FALSE;
        }
        f->RxCount = 0;
        f->RxGeneration = group_seq + 1;
    }

    f->LastSeenMs = WdnpNowMs();
    LeaveCriticalSection(&rs->Lock);
}

VOID WdnpRsFecMgrRemoveFlow(WDNP_RS_FEC *rs, const WDNP_FLOW_KEY *key)
{
    WDNP_RS_FLOW *f;
    UINT32 i;

    if (!rs || !key) return;
    EnterCriticalSection(&rs->Lock);
    f = nprs_find(rs, key, /*create=*/FALSE);
    if (f) {
        for (i = 0; i < f->DataCount; i++) {
            if (f->DataBlocks[i]) HeapFree(GetProcessHeap(), 0, f->DataBlocks[i]);
        }
        for (i = 0; i < WDNP_RS_MAX_TOTAL; i++) {
            if (f->RxBlocks[i]) HeapFree(GetProcessHeap(), 0, f->RxBlocks[i]);
        }
        f->InUse = FALSE;
        if (rs->Count > 0) rs->Count--;
    }
    LeaveCriticalSection(&rs->Lock);
}

UINT32 WdnpRsFecMgrCleanupStale(WDNP_RS_FEC *rs, UINT64 now_ms, UINT64 idle_ms)
{
    UINT32 i, removed = 0;
    if (!rs) return 0;

    EnterCriticalSection(&rs->Lock);
    for (i = 0; i < 256; i++) {
        WDNP_RS_FLOW *f = &rs->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 && (now_ms - f->LastSeenMs) > idle_ms) {
            UINT32 j;
            for (j = 0; j < f->DataCount; j++) {
                if (f->DataBlocks[j]) HeapFree(GetProcessHeap(), 0, f->DataBlocks[j]);
                f->DataBlocks[j] = NULL;
            }
            for (j = 0; j < WDNP_RS_MAX_TOTAL; j++) {
                if (f->RxBlocks[j]) HeapFree(GetProcessHeap(), 0, f->RxBlocks[j]);
                f->RxBlocks[j] = NULL;
            }
            f->InUse = FALSE;
            if (rs->Count > 0) rs->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&rs->Lock);
    return removed;
}

/* ============================================================ */
/* JSON + Tick                                                   */
/* ============================================================ */

char *WdnpRsFecStatsJson(WDNP_RS_FEC *rs)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    if (!rs) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&rs->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"initialized\":%s,"
        "\"k\":%u,"
        "\"m\":%u,"
        "\"flows_tracked\":%u,"
        "\"total_encodes\":%lld,"
        "\"total_decodes\":%lld,"
        "\"total_recovered\":%lld,"
        "\"total_failed\":%lld"
        "}",
        rs->Cfg->RsFecCfg.Enabled ? "true" : "false",
        rs->Initialized ? "true" : "false",
        (unsigned)rs->Cfg->RsFecCfg.DefaultK,
        (unsigned)rs->Cfg->RsFecCfg.DefaultM,
        (unsigned)rs->Count,
        (long long)InterlockedCompareExchange64(&rs->TotalEncodes, 0, 0),
        (long long)InterlockedCompareExchange64(&rs->TotalDecodes, 0, 0),
        (long long)InterlockedCompareExchange64(&rs->TotalRecovered, 0, 0),
        (long long)InterlockedCompareExchange64(&rs->TotalFailed, 0, 0));
    LeaveCriticalSection(&rs->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}

VOID WdnpRsFecTick(WDNP_RS_FEC *rs, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    if (!rs) return;
    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL) return;
    last_log_ms = now_ms;

    if (rs->Count > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "RS FEC tick: flows=%u encodes=%lld recovered=%lld failed=%lld\n",
            (unsigned)rs->Count,
            (long long)InterlockedCompareExchange64(&rs->TotalEncodes, 0, 0),
            (long long)InterlockedCompareExchange64(&rs->TotalRecovered, 0, 0),
            (long long)InterlockedCompareExchange64(&rs->TotalFailed, 0, 0));
    }
}