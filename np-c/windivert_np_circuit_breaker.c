/*
 * windivert_np_circuit_breaker.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_circuit_breaker.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npcb_tier_mask(WDNP_CB_LEVEL level)
{
    switch (level) {
    case WDNP_CB_LEVEL_NORMAL:
        return (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
    case WDNP_CB_LEVEL_ELEVATED:
        return (1u << 3) | (1u << 4) | (1u << 5);
    case WDNP_CB_LEVEL_HIGH:
        return (1u << 4) | (1u << 5);
    case WDNP_CB_LEVEL_CRITICAL:
        return (1u << 5);
    default:
        return (1u << 5);
    }
}

const char *WdnpCircuitBreakerLevelName(WDNP_CB_LEVEL level)
{
    switch (level) {
    case WDNP_CB_LEVEL_NORMAL:   return "normal";
    case WDNP_CB_LEVEL_ELEVATED: return "elevated";
    case WDNP_CB_LEVEL_HIGH:     return "high";
    case WDNP_CB_LEVEL_CRITICAL: return "critical";
    default:                     return "unknown";
    }
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpCircuitBreakerInit(WDNP_CIRCUIT_BREAKER *cb, WDNP_CONFIG *cfg)
{
    if (!cb || !cfg) return FALSE;

    WdnpZero(cb, sizeof(*cb));

    cb->Cfg = cfg;                          /* ← اول cfg را ست کن */

    cb->Enabled = cfg->CircuitBreakerCfg.Enabled;  /* ★ FIX: حالا Enabled درست ست می‌شود */

    /* پیش‌فرض: thresholds بر اساس CPU و پهنای باند */
    cb->ElevatedThresholdPps = 150000;   /* 150k pps */
    cb->HighThresholdPps     = 300000;   /* 300k pps */
    cb->CriticalThresholdPps = 600000;   /* 600k pps */

    cb->HysteresisMs = 3000;             /* 3 ثانیه */

    cb->Level        = WDNP_CB_LEVEL_NORMAL;
    cb->PrevLevel    = WDNP_CB_LEVEL_NORMAL;
    cb->EnabledTiers = npcb_tier_mask(WDNP_CB_LEVEL_NORMAL);

    cb->LastSampleMs    = WdnpNowMs();
    cb->LastSampleCount = 0;
    cb->LastLevelChangeMs = cb->LastSampleMs;

    InitializeCriticalSection(&cb->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "CB init: enabled=%d elevated=%u high=%u critical=%u pps hysteresis=%ums\n",
        (int)cb->Enabled,
        (unsigned)cb->ElevatedThresholdPps,
        (unsigned)cb->HighThresholdPps,
        (unsigned)cb->CriticalThresholdPps,
        (unsigned)cb->HysteresisMs);

    return TRUE;
}

VOID WdnpCircuitBreakerDestroy(WDNP_CIRCUIT_BREAKER *cb)
{
    if (!cb) return;
    DeleteCriticalSection(&cb->Lock);
}

/* ============================================================ */
/* On Packet                                                     */
/* ============================================================ */

VOID WdnpCircuitBreakerOnPacket(WDNP_CIRCUIT_BREAKER *cb)
{
    if (!cb || !cb->Enabled) return;       /* ★ FIX: اگر غیرفعاله، exit زودهنگام */
    InterlockedIncrement64(&cb->PacketsTotal);
}

/* ============================================================ */
/* Tick — decide level                                           */
/* ============================================================ */

VOID WdnpCircuitBreakerTick(WDNP_CIRCUIT_BREAKER *cb,
                             UINT64 now_ms,
                             UINT32 cpu_load_pct)
{
    UINT64 count;
    UINT64 elapsed_ms;
    UINT32 pps;
    WDNP_CB_LEVEL new_level;
    UINT32 new_mask;

    if (!cb || !cb->Enabled) return;       /* ★ FIX: اگر غیرفعاله، tick هم اجرا نشود */

    /* ★★ محاسبه‌ی PPS هر 1s */
    elapsed_ms = now_ms - cb->LastSampleMs;
    if (elapsed_ms < 1000ULL) return;

    count = (UINT64)InterlockedCompareExchange64(&cb->PacketsTotal, 0, 0);
    {
        UINT64 delta = count - cb->LastSampleCount;
        pps = (UINT32)((delta * 1000ULL) / elapsed_ms);
    }

    cb->LastSampleCount = count;
    cb->LastSampleMs    = now_ms;
    cb->CurrentPps      = pps;

    /* EWMA */
    if (cb->PpsEma == 0.0) {
        cb->PpsEma = (double)pps;
    } else {
        cb->PpsEma = 0.8 * cb->PpsEma + 0.2 * (double)pps;
    }
    if (cb->PpsEma > cb->PpsPeak) cb->PpsPeak = cb->PpsEma;

    /* ★★ تعیین level از PPS و CPU */
    new_level = WDNP_CB_LEVEL_NORMAL;

    if (pps >= cb->CriticalThresholdPps || cpu_load_pct >= 90) {
        new_level = WDNP_CB_LEVEL_CRITICAL;
    } else if (pps >= cb->HighThresholdPps || cpu_load_pct >= 75) {
        new_level = WDNP_CB_LEVEL_HIGH;
    } else if (pps >= cb->ElevatedThresholdPps || cpu_load_pct >= 60) {
        new_level = WDNP_CB_LEVEL_ELEVATED;
    }

    /* ★★ hysteresis */
    if (new_level != cb->Level) {
        UINT64 time_in_level = now_ms - cb->LastLevelChangeMs;

        if (new_level > cb->Level) {
            /* افزایش فشار — فوری */
            cb->PrevLevel = cb->Level;
            cb->Level = new_level;
            cb->LastLevelChangeMs = now_ms;
        } else {
            /* کاهش فشار — صبر کن */
            if (time_in_level >= cb->HysteresisMs) {
                cb->PrevLevel = cb->Level;
                cb->Level = new_level;
                cb->LastLevelChangeMs = now_ms;
            }
        }

        if (cb->Level != cb->PrevLevel) {
            new_mask = npcb_tier_mask(cb->Level);

            EnterCriticalSection(&cb->Lock);
            cb->EnabledTiers = new_mask;
            LeaveCriticalSection(&cb->Lock);

            InterlockedIncrement64(&cb->TotalTransitions);

            if (cb->PrevLevel == WDNP_CB_LEVEL_NORMAL &&
                cb->Level >= WDNP_CB_LEVEL_ELEVATED) {
                cb->LastElevatedStartMs = now_ms;
            }
            if (cb->PrevLevel <= WDNP_CB_LEVEL_ELEVATED &&
                cb->Level == WDNP_CB_LEVEL_CRITICAL) {
                cb->LastCriticalStartMs = now_ms;
            }

            WdxControlLogAt(CC_LOG_INFO,
                "CB level change: %s → %s (pps=%u cpu=%u%%)\n",
                WdnpCircuitBreakerLevelName(cb->PrevLevel),
                WdnpCircuitBreakerLevelName(cb->Level),
                (unsigned)pps,
                (unsigned)cpu_load_pct);
        }
    }
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

BOOL WdnpCircuitBreakerTierEnabled(WDNP_CIRCUIT_BREAKER *cb, UINT8 tier)
{
    UINT32 mask;
    BOOL enabled;

    if (!cb) return TRUE;
    if (tier < 1 || tier > 5) return TRUE;

    EnterCriticalSection(&cb->Lock);
    mask = cb->EnabledTiers;
    LeaveCriticalSection(&cb->Lock);

    enabled = (mask & (1u << tier)) != 0;
    return enabled;
}

WDNP_CB_LEVEL WdnpCircuitBreakerGetLevel(WDNP_CIRCUIT_BREAKER *cb)
{
    WDNP_CB_LEVEL v;
    if (!cb) return WDNP_CB_LEVEL_NORMAL;
    EnterCriticalSection(&cb->Lock);
    v = cb->Level;
    LeaveCriticalSection(&cb->Lock);
    return v;
}

UINT32 WdnpCircuitBreakerGetPps(WDNP_CIRCUIT_BREAKER *cb)
{
    if (!cb) return 0;
    return cb->CurrentPps;
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpCircuitBreakerStatsJson(WDNP_CIRCUIT_BREAKER *cb)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;

    if (!cb) return NULL;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&cb->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"                       /* ★ FIX: enabled هم در JSON باشد */
        "\"level\":\"%s\","
        "\"pps\":%u,"
        "\"pps_ema\":%.0f,"
        "\"pps_peak\":%.0f,"
        "\"elevated_pps\":%u,"
        "\"high_pps\":%u,"
        "\"critical_pps\":%u,"
        "\"tier_mask\":%u,"
        "\"total_transitions\":%lld"
        "}",
        cb->Enabled ? "true" : "false",         /* ★ */
        WdnpCircuitBreakerLevelName(cb->Level),
        (unsigned)cb->CurrentPps,
        cb->PpsEma,
        cb->PpsPeak,
        (unsigned)cb->ElevatedThresholdPps,
        (unsigned)cb->HighThresholdPps,
        (unsigned)cb->CriticalThresholdPps,
        (unsigned)cb->EnabledTiers,
        (long long)InterlockedCompareExchange64(&cb->TotalTransitions, 0, 0));
    LeaveCriticalSection(&cb->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}