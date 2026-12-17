/*
 * windivert_dns_mux_calibration.h
 *
 * DnsMux Calibration — One-time DNS calibration with jitter/latency scoring.
 *
 * فقط یک بار در startup اجرا میشه (CAP 16).
 * بعد از اون هیچ کاری نمیکنه (CAP 23 — Zero Runtime Work).
 */

#ifndef __WINDIVERT_DNS_MUX_CALIBRATION_H
#define __WINDIVERT_DNS_MUX_CALIBRATION_H

#include <windows.h>
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  LIMITS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_CALIB_MAX_SAMPLES   10
#define DNSMUX_CALIB_MIN_SAMPLES   3
#define DNSMUX_CALIB_PROBE_DOMAIN  "www.google.com"
#define DNSMUX_CALIB_DEAD_THRESHOLD 5    /* 5 بار fail = dead */

/* ═══════════════════════════════════════════════════════════
 *  CALIBRATION RESULT (per server)
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_CALIB_RESULT {
    UINT32  ServerIdx;
    char    Name[32];
    UINT32  IP;
    UINT16  Port;
    DWORD   MinLatencyMs;
    DWORD   MaxLatencyMs;
    DWORD   AvgLatencyMs;
    DWORD   JitterMs;      /* max - min */
    DWORD   Score;         /* weighted */
    UINT32  SampleCount;
    UINT32  FailCount;
    BOOL    IsDead;
    BOOL    IsGood;
} DNSMUX_CALIB_RESULT;

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxCalibShutdown(VOID);

/* ═══════════════════════════════════════════════════════════
 *  MAIN CALIBRATION
 * ═══════════════════════════════════════════════════════════ */

/* ─── اجرای کالیبراسیون یک بار ─── */
VOID DnsMuxCalibRunOnce(VOID);

/* ─── بررسی آماده بودن ─── */
BOOL DnsMuxCalibIsReady(VOID);

/* ─── بهترین DNS (بعد از کالیبراسیون) ─── */
UINT32 DnsMuxCalibBestDns(VOID);

/* ═══════════════════════════════════════════════════════════
 *  PER-SERVER INFO
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibGetResult(UINT32 idx, DNSMUX_CALIB_RESULT *out);
DWORD DnsMuxCalibGetLatency(UINT32 idx);
DWORD DnsMuxCalibGetJitter(UINT32 idx);
DWORD DnsMuxCalibGetScore(UINT32 idx);

/* ═══════════════════════════════════════════════════════════
 *  DEAD / RECOVERY
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCalibIsDead(UINT32 idx);
BOOL DnsMuxCalibIsRecovered(UINT32 idx);
VOID DnsMuxCalibMarkDead(UINT32 idx);
VOID DnsMuxCalibMarkAlive(UINT32 idx);

/* ═══════════════════════════════════════════════════════════
 *  REPORTING
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCalibReport(VOID);        /* لاگ کامل در control_center */
VOID DnsMuxCalibDumpAll(VOID);

/* ═══════════════════════════════════════════════════════════
 *  SCORING HELPERS (exposed for testing)
 * ═══════════════════════════════════════════════════════════ */
DWORD DnsMuxCalibComputeScore(DWORD avg_latency, DWORD jitter,
                               DOUBLE latency_weight, DOUBLE jitter_weight);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_CALIBRATION_H */