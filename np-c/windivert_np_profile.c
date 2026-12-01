/*
 * windivert_np_profile.c
 *
 * ★ Configuration Profile Selector — implementation ★
 *
 * منطق انتخاب:
 *   1. از metricهای فعلی، profile هدف رو حساب می‌کنیم
 *   2. اگه profile هدف با candidate فعلی یکیه → candidateStability++
 *      وگرنه candidate = هدف، candidateStability = 1
 *   3. اگه candidateStability >= HYSTERESIS_TICKS
 *      و از آخرین تغییر profile >= MIN_DWELL_MS گذشته
 *      → profile = candidate
 *   4. forced profile → همه چیز نادیده گرفته می‌شه
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_profile.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Profile definitions                                           */
/* ============================================================ */

static const WDNP_PR_DEFINITION g_profiles[] = {
    /* ---- STABLE ---- */
    {
        WDNP_PR_PROFILE_STABLE, "stable",
        {
            2,   TRUE,          /* FEC 2%, enabled */
            90,  TRUE,          /* Pacing 90% BtlBw */
            5,   64,            /* Queue target 5ms, depth 64 */
            46,                 /* DSCP EF */
            FALSE,              /* Not aggressive rtx */
            FALSE,              /* Not aggressive AQM */
            95,                 /* Shaper margin 95% */
            40, 20,             /* Deadlines */
            8, 1,               /* Weights */
            50                  /* BBR aggressiveness */
        }
    },
    /* ---- RANDOM_LOSS ---- */
    {
        WDNP_PR_PROFILE_RANDOM_LOSS, "random_loss",
        {
            8,   TRUE,          /* FEC 8% */
            95,  TRUE,
            8,   96,
            46,
            TRUE,               /* Aggressive rtx */
            FALSE,
            92,
            45, 25,
            8, 1,
            60
        }
    },
    /* ---- BURST_LOSS ---- */
    {
        WDNP_PR_PROFILE_BURST_LOSS, "burst_loss",
        {
            15,  TRUE,          /* FEC 15% */
            80,  TRUE,          /* Pacing پایین‌تر */
            12,  48,            /* Queue پایین‌تر */
            46,
            TRUE,
            TRUE,               /* Aggressive AQM */
            88,                 /* Shaper margin پایین‌تر */
            50, 25,
            8, 1,
            40                  /* BBR محافظه‌کار */
        }
    },
    /* ---- CONGESTED ---- */
    {
        WDNP_PR_PROFILE_CONGESTED, "congested",
        {
            12,  TRUE,
            70,  TRUE,          /* Pacing خیلی پایین */
            15,  32,            /* Queue بسیار پایین */
            46,
            TRUE,
            TRUE,
            85,                 /* Shaper margin پایین */
            60, 30,
            8, 1,
            30                  /* BBR محافظه‌کار */
        }
    },
    /* ---- PATH_ISSUE ---- */
    {
        WDNP_PR_PROFILE_PATH_ISSUE, "path_issue",
        {
            20,  TRUE,          /* FEC بالا */
            60,  TRUE,          /* Pacing بسیار پایین */
            20,  24,            /* Queue پایین */
            46,
            TRUE,
            TRUE,
            80,
            80, 40,             /* Deadlines تنگ‌تر */
            10, 1,              /* gaming weight بالاتر */
            20
        }
    },
    /* ---- GAMING_FOCUS ---- */
    {
        WDNP_PR_PROFILE_GAMING_FOCUS, "gaming_focus",
        {
            5,   TRUE,
            85,  TRUE,
            6,   48,
            46,
            TRUE,
            FALSE,
            90,
            30, 15,             /* Deadlines تنگ — gaming حساس */
            12, 1,              /* gaming weight بسیار بالا */
            55
        }
    },
    /* ---- SAFE ---- */
    {
        WDNP_PR_PROFILE_SAFE, "safe",
        {
            3,   TRUE,
            85,  TRUE,
            10,  64,
            0,                  /* DSCP پیش‌فرض */
            FALSE,
            FALSE,
            95,
            50, 25,
            8, 2,
            50
        }
    },
};

#define WDNP_PR_DEF_COUNT (sizeof(g_profiles) / sizeof(g_profiles[0]))

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

const char *WdnpProfileName(WDNP_PR_PROFILE p)
{
    switch (p) {
    case WDNP_PR_PROFILE_STABLE:       return "stable";
    case WDNP_PR_PROFILE_RANDOM_LOSS:  return "random_loss";
    case WDNP_PR_PROFILE_BURST_LOSS:   return "burst_loss";
    case WDNP_PR_PROFILE_CONGESTED:    return "congested";
    case WDNP_PR_PROFILE_PATH_ISSUE:   return "path_issue";
    case WDNP_PR_PROFILE_GAMING_FOCUS: return "gaming_focus";
    case WDNP_PR_PROFILE_SAFE:         return "safe";
    default:                           return "unknown";
    }
}

static const WDNP_PR_DEFINITION *nppr_find_def(WDNP_PR_PROFILE p)
{
    UINT32 i;
    for (i = 0; i < WDNP_PR_DEF_COUNT; i++) {
        if (g_profiles[i].Id == p) return &g_profiles[i];
    }
    return NULL;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpProfileInit(WDNP_PROFILE_SELECTOR *ps, WDNP_CONFIG *cfg)
{
    if (!ps || !cfg) return FALSE;

    WdnpZero(ps, sizeof(*ps));
    ps->Cfg = cfg;
    ps->Enabled = TRUE;

    /* شروع با STABLE */
    {
        const WDNP_PR_DEFINITION *def = nppr_find_def(WDNP_PR_PROFILE_STABLE);
        if (def) {
            ps->Current       = def->Id;
            ps->CurrentParams = def->Params;
        }
    }
    ps->Candidate = ps->Current;
    ps->CandidateStability = WDNP_PR_HYSTERESIS_TICKS;   /* از اول stable */

    ps->LastChangeMs = WdnpNowMs();
    ps->LastEvalMs   = ps->LastChangeMs;

    InitializeCriticalSection(&ps->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "PR init: initial profile=%s hysteresis=%u min_dwell=%llums\n",
        WdnpProfileName(ps->Current),
        (unsigned)WDNP_PR_HYSTERESIS_TICKS,
        (unsigned long long)WDNP_PR_MIN_DWELL_MS);

    return TRUE;
}

VOID WdnpProfileDestroy(WDNP_PROFILE_SELECTOR *ps)
{
    if (!ps) return;
    DeleteCriticalSection(&ps->Lock);
}

/* ============================================================ */
/* Profile selection logic                                       */
/* ============================================================ */

static WDNP_PR_PROFILE nppr_target_profile(UINT32 cf_verdict,
                                             UINT32 cf_score,
                                             UINT32 bb_state,
                                             UINT32 loss_type,
                                             UINT32 loss_confidence,
                                             UINT32 anomaly_sev,
                                             BOOL   gaming_active)
{
    /* اولویت‌بندی از بحرانی به نرمال */

    /* 1. Path anomaly شدید → PATH_ISSUE */
    if (anomaly_sev >= 3) {
        return WDNP_PR_PROFILE_PATH_ISSUE;
    }

    /* 2. Congestion critical → CONGESTED */
    if (cf_verdict >= 4 || cf_score > 85.0) {
        return WDNP_PR_PROFILE_CONGESTED;
    }

    /* 3. Bufferbloat confirmed + congestion moderate → CONGESTED */
    if (bb_state == 2 && cf_verdict >= 3) {
        return WDNP_PR_PROFILE_CONGESTED;
    }

    /* 4. Burst loss با confidence بالا → BURST_LOSS */
    if (loss_type == 2 && loss_confidence >= 60) {
        return WDNP_PR_PROFILE_BURST_LOSS;
    }

    /* 5. Path anomaly متوسط → PATH_ISSUE */
    if (anomaly_sev >= 2) {
        return WDNP_PR_PROFILE_PATH_ISSUE;
    }

    /* 6. Random loss با confidence → RANDOM_LOSS */
    if (loss_type == 1 && loss_confidence >= 60) {
        return WDNP_PR_PROFILE_RANDOM_LOSS;
    }

    /* 7. Congestion mild + gaming فعال → GAMING_FOCUS */
    if (gaming_active && cf_verdict >= 2 && cf_score >= 50.0) {
        return WDNP_PR_PROFILE_GAMING_FOCUS;
    }

    /* 8. همه چیز نرمال → STABLE */
    if (cf_verdict <= 1 && bb_state <= 1 &&
        loss_type == 0 && anomaly_sev <= 1) {
        return WDNP_PR_PROFILE_STABLE;
    }

    /* 9. fallback → SAFE اگه هیچ‌کدوم مطابقت نداشت ولی شرایط بد بود */
    if (cf_score > 60.0) {
        return WDNP_PR_PROFILE_SAFE;
    }

    /* در غیر این صورت STABLE */
    return WDNP_PR_PROFILE_STABLE;
}

/* ============================================================ */
/* Evaluate                                                      */
/* ============================================================ */

VOID WdnpProfileEvaluate(WDNP_PROFILE_SELECTOR *ps,
                          UINT32 cf_verdict,
                          UINT32 cf_score,
                          UINT32 bb_state,
                          UINT32 loss_type,
                          UINT32 loss_confidence,
                          UINT32 anomaly_sev,
                          BOOL   gaming_active,
                          UINT64 now_ms)
{
    WDNP_PR_PROFILE target;

    if (!ps || !ps->Enabled) return;

    /* فرکانس ارزیابی: هر 2s حداکثر */
    if ((now_ms - ps->LastEvalMs) < 2000ULL) return;
    ps->LastEvalMs = now_ms;

    target = nppr_target_profile(cf_verdict, cf_score, bb_state,
                                  loss_type, loss_confidence,
                                  anomaly_sev, gaming_active);

    EnterCriticalSection(&ps->Lock);

    /* ---- candidate tracking ---- */
    if (target == ps->Candidate) {
        if (ps->CandidateStability < 255) ps->CandidateStability++;
    } else {
        ps->Candidate = target;
        ps->CandidateStability = 1;
    }

    /* ---- تغییر profile؟ ---- */
    if (ps->Candidate != ps->Current &&
        ps->CandidateStability >= WDNP_PR_HYSTERESIS_TICKS &&
        (now_ms - ps->LastChangeMs) >= WDNP_PR_MIN_DWELL_MS) {

        const WDNP_PR_DEFINITION *def = nppr_find_def(ps->Candidate);
        if (def) {
            WDNP_PR_PROFILE old_profile = ps->Current;

            ps->Current        = def->Id;
            ps->CurrentParams  = def->Params;
            ps->LastChangeMs   = now_ms;

            /* push history */
            ps->History[ps->HistIdx] = old_profile;
            ps->HistIdx = (UINT8)((ps->HistIdx + 1) % WDNP_PR_MAX_HISTORY);
            if (ps->HistCount < WDNP_PR_MAX_HISTORY) ps->HistCount++;

            InterlockedIncrement64(&ps->TotalChanges);

            WdxControlLogAt(CC_LOG_INFO,
                "PR change: %s → %s (cf_verdict=%u cf_score=%.1f "
                "bb=%u loss=%u conf=%u anomaly=%u gaming=%d)\n",
                WdnpProfileName(old_profile),
                WdnpProfileName(ps->Current),
                (unsigned)cf_verdict,
                (double)cf_score,
                (unsigned)bb_state,
                (unsigned)loss_type,
                (unsigned)loss_confidence,
                (unsigned)anomaly_sev,
                gaming_active ? 1 : 0);
        }
    }

    InterlockedIncrement64(&ps->TotalEvals);

    LeaveCriticalSection(&ps->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_PR_PROFILE WdnpProfileGetCurrent(WDNP_PROFILE_SELECTOR *ps)
{
    WDNP_PR_PROFILE v;
    if (!ps) return WDNP_PR_PROFILE_UNKNOWN;
    EnterCriticalSection(&ps->Lock);
    v = ps->Current;
    LeaveCriticalSection(&ps->Lock);
    return v;
}

const char *WdnpProfileGetCurrentName(WDNP_PROFILE_SELECTOR *ps)
{
    return WdnpProfileName(WdnpProfileGetCurrent(ps));
}

BOOL WdnpProfileGetParams(WDNP_PROFILE_SELECTOR *ps,
                           WDNP_PR_PARAMS *out)
{
    if (!ps || !out) return FALSE;
    EnterCriticalSection(&ps->Lock);
    *out = ps->CurrentParams;
    LeaveCriticalSection(&ps->Lock);
    return TRUE;
}

UINT8 WdnpProfileGetFecRatio(WDNP_PROFILE_SELECTOR *ps)
{
    UINT8 v = 0;
    if (!ps) return 0;
    EnterCriticalSection(&ps->Lock);
    v = ps->CurrentParams.FecRatio;
    LeaveCriticalSection(&ps->Lock);
    return v;
}

UINT16 WdnpProfileGetQueueTargetMs(WDNP_PROFILE_SELECTOR *ps)
{
    UINT16 v = 5;
    if (!ps) return 5;
    EnterCriticalSection(&ps->Lock);
    v = ps->CurrentParams.QueueTargetMs;
    LeaveCriticalSection(&ps->Lock);
    return v;
}

UINT32 WdnpProfileGetPacingRatePct(WDNP_PROFILE_SELECTOR *ps)
{
    UINT32 v = 90;
    if (!ps) return 90;
    EnterCriticalSection(&ps->Lock);
    v = ps->CurrentParams.PacingRatePct;
    LeaveCriticalSection(&ps->Lock);
    return v;
}

UINT8 WdnpProfileGetDscp(WDNP_PROFILE_SELECTOR *ps)
{
    UINT8 v = 46;
    if (!ps) return 46;
    EnterCriticalSection(&ps->Lock);
    v = ps->CurrentParams.DscpValue;
    LeaveCriticalSection(&ps->Lock);
    return v;
}

/* ============================================================ */
/* Force / Reset                                                 */
/* ============================================================ */

VOID WdnpProfileForce(WDNP_PROFILE_SELECTOR *ps,
                       WDNP_PR_PROFILE profile,
                       UINT64 now_ms)
{
    const WDNP_PR_DEFINITION *def;

    if (!ps) return;

    def = nppr_find_def(profile);
    if (!def) return;

    EnterCriticalSection(&ps->Lock);

    if (ps->Current != profile) {
        WDNP_PR_PROFILE old = ps->Current;
        ps->Current        = profile;
        ps->CurrentParams  = def->Params;
        ps->Candidate      = profile;
        ps->CandidateStability = WDNP_PR_HYSTERESIS_TICKS;
        ps->LastChangeMs   = now_ms;

        InterlockedIncrement64(&ps->TotalChanges);

        WdxControlLogAt(CC_LOG_INFO,
            "PR FORCED: %s → %s\n",
            WdnpProfileName(old),
            WdnpProfileName(profile));
    }

    LeaveCriticalSection(&ps->Lock);
}

VOID WdnpProfileClearForce(WDNP_PROFILE_SELECTOR *ps)
{
    /* در این نسخه، force با تنظیم Current یکسان است.
     * برای clear، فقط last eval time رو ریست می‌کنیم تا evaluation
     * بعدی دوباره شروع بشه. */
    if (!ps) return;
    EnterCriticalSection(&ps->Lock);
    ps->LastEvalMs = 0;
    LeaveCriticalSection(&ps->Lock);
}

VOID WdnpProfileReset(WDNP_PROFILE_SELECTOR *ps, UINT64 now_ms)
{
    if (!ps) return;
    WdnpProfileForce(ps, WDNP_PR_PROFILE_STABLE, now_ms);
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpProfileStatsJson(WDNP_PROFILE_SELECTOR *ps)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    WDNP_PR_PROFILE cur;
    UINT32 fec_ratio, queue_target, pacing_pct, dscp;
    UINT8 stability;

    if (!ps) return NULL;

    EnterCriticalSection(&ps->Lock);
    cur          = ps->Current;
    fec_ratio    = ps->CurrentParams.FecRatio;
    queue_target = ps->CurrentParams.QueueTargetMs;
    pacing_pct   = ps->CurrentParams.PacingRatePct;
    dscp         = ps->CurrentParams.DscpValue;
    stability    = ps->CandidateStability;
    LeaveCriticalSection(&ps->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"profile\":\"%s\","
        "\"candidate_stability\":%u,"
        "\"fec_ratio\":%u,"
        "\"queue_target_ms\":%u,"
        "\"pacing_pct\":%u,"
        "\"dscp\":%u,"
        "\"total_changes\":%lld,"
        "\"total_evals\":%lld"
        "}",
        ps->Enabled ? "true" : "false",
        WdnpProfileName(cur),
        (unsigned)stability,
        (unsigned)fec_ratio,
        (unsigned)queue_target,
        (unsigned)pacing_pct,
        (unsigned)dscp,
        (long long)InterlockedCompareExchange64(&ps->TotalChanges, 0, 0),
        (long long)InterlockedCompareExchange64(&ps->TotalEvals, 0, 0));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpProfileTick(WDNP_PROFILE_SELECTOR *ps, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;

    if (!ps) return;

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL)
        return;
    last_log_ms = now_ms;

    EnterCriticalSection(&ps->Lock);
    {
        WDNP_PR_PROFILE cur = ps->Current;
        UINT8 stab = ps->CandidateStability;
        UINT32 fec = ps->CurrentParams.FecRatio;
        UINT16 qt  = ps->CurrentParams.QueueTargetMs;

        if (cur != WDNP_PR_PROFILE_STABLE) {
            WdxControlLogAt(CC_LOG_INFO,
                "PR tick: profile=%s stability=%u fec=%u%% queue=%ums "
                "changes=%lld\n",
                WdnpProfileName(cur),
                (unsigned)stab,
                (unsigned)fec,
                (unsigned)qt,
                (long long)InterlockedCompareExchange64(&ps->TotalChanges, 0, 0));
        } else {
            WdxControlLogAt(CC_LOG_TRACE,
                "PR tick: profile=stable changes=%lld\n",
                (long long)InterlockedCompareExchange64(&ps->TotalChanges, 0, 0));
        }
    }
    LeaveCriticalSection(&ps->Lock);
}