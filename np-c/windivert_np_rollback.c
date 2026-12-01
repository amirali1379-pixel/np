/*
 * windivert_np_rollback.c
 *
 * ★ Safe Rollback Controller — implementation ★
 *
 * منطق:
 *   1. BeginChange: snapshot گرفته می‌شه، slot در PENDING
 *   2. هر tick: metricها با baseline مقایسه می‌شن
 *   3. تصمیم:
 *        - اگه metric بهتر شد → COMMIT (اختیاری — بستگی به type)
 *        - اگه metric بدتر شد → ROLLBACK (restore_fn صدا زده می‌شه)
 *        - اگه deadline گذشت و هیچ تغییری نبود → EXPIRED
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_rollback.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static WDNP_RB_SLOT *nprb_find(WDNP_ROLLBACK *rb, UINT32 slot_id)
{
    UINT32 i;
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        if (rb->Slots[i].InUse && rb->Slots[i].SlotId == slot_id)
            return &rb->Slots[i];
    }
    return NULL;
}

static const char *nprb_state_name(WDNP_RB_STATE s)
{
    switch (s) {
    case WDNP_RB_STATE_PENDING:     return "pending";
    case WDNP_RB_STATE_COMMITTED:   return "committed";
    case WDNP_RB_STATE_ROLLED_BACK: return "rolled_back";
    case WDNP_RB_STATE_EXPIRED:     return "expired";
    default:                        return "empty";
    }
}

static const char *nprb_type_name(WDNP_RB_TYPE t)
{
    switch (t) {
    case WDNP_RB_TYPE_TIME:     return "time";
    case WDNP_RB_TYPE_METRIC:   return "metric";
    case WDNP_RB_TYPE_COMBINED: return "combined";
    default:                    return "unknown";
    }
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpRollbackInit(WDNP_ROLLBACK *rb, WDNP_CONFIG *cfg)
{
    if (!rb || !cfg) return FALSE;

    WdnpZero(rb, sizeof(*rb));
    rb->Cfg = cfg;
    rb->Enabled = TRUE;
    rb->NextSlotId = 1;

    InitializeCriticalSection(&rb->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "RB init: max_slots=%u min_eval=%llums max_eval=%llums\n",
        (unsigned)WDNP_RB_MAX_SLOTS,
        (unsigned long long)WDNP_RB_MIN_EVAL_MS,
        (unsigned long long)WDNP_RB_MAX_EVAL_MS);

    return TRUE;
}

VOID WdnpRollbackDestroy(WDNP_ROLLBACK *rb)
{
    if (!rb) return;
    DeleteCriticalSection(&rb->Lock);
}

/* ============================================================ */
/* Begin change                                                  */
/* ============================================================ */

UINT32 WdnpRollbackBeginChange(WDNP_ROLLBACK *rb,
                                const char *reason,
                                WDNP_RB_TYPE type,
                                const WDNP_RB_SNAPSHOT *snapshot,
                                VOID (*restore_fn)(VOID *ctx, const WDNP_RB_SNAPSHOT *snap),
                                VOID *restore_ctx,
                                UINT64 eval_time_ms)
{
    WDNP_RB_SLOT *slot = NULL;
    UINT32 i;
    UINT32 slot_id = 0;
    UINT64 now_ms;

    if (!rb || !rb->Enabled || !snapshot) return 0;

    now_ms = WdnpNowMs();

    /* clamp eval time */
    if (eval_time_ms == 0) eval_time_ms = WDNP_RB_MIN_EVAL_MS * 4;
    if (eval_time_ms < WDNP_RB_MIN_EVAL_MS) eval_time_ms = WDNP_RB_MIN_EVAL_MS;
    if (eval_time_ms > WDNP_RB_MAX_EVAL_MS) eval_time_ms = WDNP_RB_MAX_EVAL_MS;

    EnterCriticalSection(&rb->Lock);

    /* پیدا کردن slot خالی */
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        if (!rb->Slots[i].InUse) {
            slot = &rb->Slots[i];
            break;
        }
    }

    if (!slot) {
        LeaveCriticalSection(&rb->Lock);
        WdxControlLogAt(CC_LOG_ERROR,
            "RB: no free slots for '%s'\n", reason ? reason : "?");
        return 0;
    }

    WdnpZero(slot, sizeof(*slot));
    slot->InUse      = TRUE;
    slot->SlotId     = rb->NextSlotId++;
    slot->Reason     = reason ? reason : "unknown";
    slot->Type       = type;
    slot->State      = WDNP_RB_STATE_PENDING;
    slot->Snapshot   = *snapshot;
    slot->RestoreFn  = restore_fn;
    slot->RestoreCtx = restore_ctx;
    slot->CreatedMs  = now_ms;
    slot->EvalDeadlineMs = now_ms + eval_time_ms;

    /* thresholds پیش‌فرض (بعداً با SetThresholds قابل تغییر) */
    slot->RttThresholdUs    = snapshot->BaselineRttUs * 1.5;
    slot->JitterThresholdUs = snapshot->BaselineJitterUs * 2.0;
    slot->LossThresholdPct  = snapshot->BaselineLossPct + 1.0;
    slot->ScoreThreshold    = snapshot->BaselineScore + 20.0;

    slot_id = slot->SlotId;
    rb->Count++;

    InterlockedIncrement64(&rb->TotalSnapshots);

    LeaveCriticalSection(&rb->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "RB begin: id=%u reason='%s' type=%s eval=%llums\n",
        (unsigned)slot_id,
        slot->Reason,
        nprb_type_name(type),
        (unsigned long long)eval_time_ms);

    return slot_id;
}

/* ============================================================ */
/* Set thresholds                                                */
/* ============================================================ */

VOID WdnpRollbackSetThresholds(WDNP_ROLLBACK *rb,
                                UINT32 slot_id,
                                double rtt_threshold_us,
                                double jitter_threshold_us,
                                double loss_threshold_pct,
                                double score_threshold)
{
    WDNP_RB_SLOT *slot;

    if (!rb) return;

    EnterCriticalSection(&rb->Lock);
    slot = nprb_find(rb, slot_id);
    if (slot) {
        if (rtt_threshold_us > 0)
            slot->RttThresholdUs = rtt_threshold_us;
        if (jitter_threshold_us > 0)
            slot->JitterThresholdUs = jitter_threshold_us;
        if (loss_threshold_pct > 0)
            slot->LossThresholdPct = loss_threshold_pct;
        if (score_threshold > 0)
            slot->ScoreThreshold = score_threshold;
    }
    LeaveCriticalSection(&rb->Lock);
}

/* ============================================================ */
/* Decide (commit / rollback)                                    */
/* ============================================================ */

VOID WdnpRollbackDecide(WDNP_ROLLBACK *rb,
                         UINT32 slot_id,
                         BOOL commit,
                         UINT64 now_ms)
{
    WDNP_RB_SLOT *slot;
    WDNP_RB_SNAPSHOT snap;
    VOID (*restore_fn)(VOID *, const WDNP_RB_SNAPSHOT *);
    VOID *restore_ctx;

    if (!rb) return;

    EnterCriticalSection(&rb->Lock);
    slot = nprb_find(rb, slot_id);
    if (!slot || slot->State != WDNP_RB_STATE_PENDING) {
        LeaveCriticalSection(&rb->Lock);
        return;
    }

    if (commit) {
        slot->State     = WDNP_RB_STATE_COMMITTED;
        slot->DecidedMs = now_ms;
        slot->WasBetter = TRUE;
        InterlockedIncrement64(&rb->TotalCommitted);

        WdxControlLogAt(CC_LOG_INFO,
            "RB COMMIT: id=%u reason='%s'\n",
            (unsigned)slot_id, slot->Reason);
    } else {
        slot->State     = WDNP_RB_STATE_ROLLED_BACK;
        slot->DecidedMs = now_ms;
        slot->WasWorse  = TRUE;
        InterlockedIncrement64(&rb->TotalRolledBack);

        snap = slot->Snapshot;
        restore_fn  = slot->RestoreFn;
        restore_ctx = slot->RestoreCtx;

        WdxControlLogAt(CC_LOG_INFO,
            "RB ROLLBACK: id=%u reason='%s'\n",
            (unsigned)slot_id, slot->Reason);

        LeaveCriticalSection(&rb->Lock);

        /* صدا زدن restore خارج از lock */
        if (restore_fn) {
            restore_fn(restore_ctx, &snap);
        }
        return;
    }

    LeaveCriticalSection(&rb->Lock);
}

/* ============================================================ */
/* Update metrics (called from tick)                             */
/* ============================================================ */

VOID WdnpRollbackUpdateMetrics(WDNP_ROLLBACK *rb,
                                double current_rtt_us,
                                double current_jitter_us,
                                double current_loss_pct,
                                double current_score,
                                UINT64 now_ms)
{
    UINT32 i;
    UINT32 to_rollback[WDNP_RB_MAX_SLOTS];
    UINT32 to_commit[WDNP_RB_MAX_SLOTS];
    UINT32 rb_count = 0, cm_count = 0;
    UINT32 j;

    if (!rb || !rb->Enabled) return;

    EnterCriticalSection(&rb->Lock);

    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        WDNP_RB_SLOT *slot = &rb->Slots[i];
        if (!slot->InUse || slot->State != WDNP_RB_STATE_PENDING) continue;

        /* ---- چک اینکه آیا deadline رسیده ---- */
        BOOL deadline_reached = (now_ms >= slot->EvalDeadlineMs);

        /* ---- چک metricها ---- */
        BOOL rtt_worse    = (current_rtt_us    > slot->RttThresholdUs);
        BOOL jitter_worse = (current_jitter_us > slot->JitterThresholdUs);
        BOOL loss_worse   = (current_loss_pct  > slot->LossThresholdPct);
        BOOL score_worse  = (current_score     > slot->ScoreThreshold);

        /* ---- چک metric بهتر ---- */
        BOOL rtt_better    = (current_rtt_us    < slot->Snapshot.BaselineRttUs    * 0.9);
        BOOL jitter_better = (current_jitter_us < slot->Snapshot.BaselineJitterUs * 0.9);
        BOOL loss_better   = (current_loss_pct  < slot->Snapshot.BaselineLossPct);
        BOOL score_better  = (current_score     < slot->Snapshot.BaselineScore - 10.0);

        /* ---- تصمیم ---- */
        if (slot->Type == WDNP_RB_TYPE_METRIC ||
            slot->Type == WDNP_RB_TYPE_COMBINED) {

            if (rtt_worse || jitter_worse || loss_worse || score_worse) {
                /* metric بدتر شد → rollback */
                to_rollback[rb_count++] = slot->SlotId;
                continue;
            }
        }

        if (deadline_reached) {
            if (slot->Type == WDNP_RB_TYPE_TIME) {
                /* فقط زمان — اگه metric بدتر نشده بود، commit */
                if (rtt_worse || jitter_worse || loss_worse || score_worse) {
                    to_rollback[rb_count++] = slot->SlotId;
                } else {
                    to_commit[cm_count++] = slot->SlotId;
                }
            } else if (slot->Type == WDNP_RB_TYPE_COMBINED) {
                /* ترکیبی: هم زمان و هم metric */
                if (rtt_worse || jitter_worse || loss_worse || score_worse) {
                    to_rollback[rb_count++] = slot->SlotId;
                } else if (rtt_better || jitter_better || loss_better || score_better) {
                    to_commit[cm_count++] = slot->SlotId;
                } else {
                    /* neutral — expire */
                    to_commit[cm_count++] = slot->SlotId;
                }
            } else {
                /* METRIC نوع: هیچ‌وقت خودکار commit نمی‌کنه */
                /* فقط بعد از deadline و اگه metric بدتر نشده بود */
                if (rtt_worse || jitter_worse || loss_worse || score_worse) {
                    to_rollback[rb_count++] = slot->SlotId;
                } else {
                    to_commit[cm_count++] = slot->SlotId;
                }
            }
        } else if (slot->Type == WDNP_RB_TYPE_METRIC) {
            /* اگه metric بهتر شد، commit فوری */
            if (rtt_better && jitter_better && loss_better) {
                to_commit[cm_count++] = slot->SlotId;
            }
        }
    }

    LeaveCriticalSection(&rb->Lock);

    /* اعمال تصمیم‌ها خارج از lock */
    for (j = 0; j < rb_count; j++) {
        WdnpRollbackDecide(rb, to_rollback[j], FALSE, now_ms);
    }
    for (j = 0; j < cm_count; j++) {
        WdnpRollbackDecide(rb, to_commit[j], TRUE, now_ms);
    }
}

/* ============================================================ */
/* Cancel                                                        */
/* ============================================================ */

VOID WdnpRollbackCancel(WDNP_ROLLBACK *rb, UINT32 slot_id)
{
    WDNP_RB_SLOT *slot;

    if (!rb) return;

    EnterCriticalSection(&rb->Lock);
    slot = nprb_find(rb, slot_id);
    if (slot && slot->State == WDNP_RB_STATE_PENDING) {
        slot->State = WDNP_RB_STATE_EXPIRED;
        slot->DecidedMs = WdnpNowMs();
        InterlockedIncrement64(&rb->TotalExpired);

        WdxControlLogAt(CC_LOG_INFO,
            "RB cancel: id=%u reason='%s'\n",
            (unsigned)slot_id, slot->Reason);
    }
    LeaveCriticalSection(&rb->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

WDNP_RB_STATE WdnpRollbackGetState(WDNP_ROLLBACK *rb, UINT32 slot_id)
{
    WDNP_RB_SLOT *slot;
    WDNP_RB_STATE s = WDNP_RB_STATE_EMPTY;

    if (!rb) return s;

    EnterCriticalSection(&rb->Lock);
    slot = nprb_find(rb, slot_id);
    if (slot) s = slot->State;
    LeaveCriticalSection(&rb->Lock);
    return s;
}

UINT32 WdnpRollbackGetActiveCount(WDNP_ROLLBACK *rb)
{
    UINT32 i, n = 0;

    if (!rb) return 0;

    EnterCriticalSection(&rb->Lock);
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        if (rb->Slots[i].InUse &&
            rb->Slots[i].State == WDNP_RB_STATE_PENDING) {
            n++;
        }
    }
    LeaveCriticalSection(&rb->Lock);
    return n;
}

UINT32 WdnpRollbackGetRolledBackCount(WDNP_ROLLBACK *rb)
{
    UINT32 i, n = 0;

    if (!rb) return 0;

    EnterCriticalSection(&rb->Lock);
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        if (rb->Slots[i].InUse &&
            rb->Slots[i].State == WDNP_RB_STATE_ROLLED_BACK) {
            n++;
        }
    }
    LeaveCriticalSection(&rb->Lock);
    return n;
}

/* ============================================================ */
/* Reset                                                         */
/* ============================================================ */

VOID WdnpRollbackResetAll(WDNP_ROLLBACK *rb)
{
    UINT32 i;

    if (!rb) return;

    EnterCriticalSection(&rb->Lock);
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        WDNP_RB_SLOT *slot = &rb->Slots[i];
        if (!slot->InUse) continue;
        if (slot->State == WDNP_RB_STATE_PENDING) {
            slot->State = WDNP_RB_STATE_EXPIRED;
            slot->DecidedMs = WdnpNowMs();
            InterlockedIncrement64(&rb->TotalExpired);
        }
    }
    LeaveCriticalSection(&rb->Lock);
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpRollbackStatsJson(WDNP_ROLLBACK *rb)
{
    char *buf;
    SIZE_T cap = 1536;
    int n;
    UINT32 pending = 0, committed = 0, rolled_back = 0, expired = 0;
    UINT32 i;

    if (!rb) return NULL;

    EnterCriticalSection(&rb->Lock);
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        WDNP_RB_SLOT *slot = &rb->Slots[i];
        if (!slot->InUse) continue;
        switch (slot->State) {
        case WDNP_RB_STATE_PENDING:     pending++; break;
        case WDNP_RB_STATE_COMMITTED:   committed++; break;
        case WDNP_RB_STATE_ROLLED_BACK: rolled_back++; break;
        case WDNP_RB_STATE_EXPIRED:     expired++; break;
        default: break;
        }
    }
    LeaveCriticalSection(&rb->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"pending\":%u,"
        "\"committed\":%u,"
        "\"rolled_back\":%u,"
        "\"expired\":%u,"
        "\"total_snapshots\":%lld,"
        "\"total_commits\":%lld,"
        "\"total_rollbacks\":%lld,"
        "\"total_expired\":%lld"
        "}",
        rb->Enabled ? "true" : "false",
        (unsigned)pending,
        (unsigned)committed,
        (unsigned)rolled_back,
        (unsigned)expired,
        (long long)InterlockedCompareExchange64(&rb->TotalSnapshots, 0, 0),
        (long long)InterlockedCompareExchange64(&rb->TotalCommitted, 0, 0),
        (long long)InterlockedCompareExchange64(&rb->TotalRolledBack, 0, 0),
        (long long)InterlockedCompareExchange64(&rb->TotalExpired, 0, 0));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpRollbackTick(WDNP_ROLLBACK *rb, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    static UINT64 last_cleanup_ms = 0;
    UINT32 i;
    UINT32 pending = 0;

    if (!rb) return;

    /* cleanup slotهای تصمیم‌گرفته‌شده قدیمی (بعد از 60s) */
    if (last_cleanup_ms == 0 ||
        (now_ms - last_cleanup_ms) > 60000ULL) {
        last_cleanup_ms = now_ms;

        EnterCriticalSection(&rb->Lock);
        for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
            WDNP_RB_SLOT *slot = &rb->Slots[i];
            if (!slot->InUse) continue;
            if (slot->State != WDNP_RB_STATE_PENDING &&
                (now_ms - slot->DecidedMs) > 60000ULL) {
                slot->InUse = FALSE;
                if (rb->Count > 0) rb->Count--;
            }
        }
        LeaveCriticalSection(&rb->Lock);
    }

    /* شمارش pending برای log */
    EnterCriticalSection(&rb->Lock);
    for (i = 0; i < WDNP_RB_MAX_SLOTS; i++) {
        if (rb->Slots[i].InUse &&
            rb->Slots[i].State == WDNP_RB_STATE_PENDING) {
            pending++;
        }
    }
    LeaveCriticalSection(&rb->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 20000ULL)
        return;
    last_log_ms = now_ms;

    if (pending > 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "RB tick: pending=%u snapshots=%lld commits=%lld rollbacks=%lld\n",
            (unsigned)pending,
            (long long)InterlockedCompareExchange64(&rb->TotalSnapshots, 0, 0),
            (long long)InterlockedCompareExchange64(&rb->TotalCommitted, 0, 0),
            (long long)InterlockedCompareExchange64(&rb->TotalRolledBack, 0, 0));
    }
}