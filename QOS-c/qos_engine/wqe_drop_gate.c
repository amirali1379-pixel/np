/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_drop_gate.c — Centralized early-drop decisions
 *
 *  Implements two drop policies that must run BEFORE any queue
 *  (timer-wheel, scheduler, direct-send):
 *
 *    1. drop_during_gaming: drop background traffic while game
 *       traffic is active (last seen game packet within
 *       game_active_window_ms).
 *
 *    2. drop_burst_aware: drop background traffic when game
 *       levels/fast-lane are non-empty, with a slip budget
 *       (burst_cap) so short game bursts don't starve
 *       background entirely.
 *
 *  Thread-safety: counters are volatile LONG and use Interlocked*.
 *  Safe for worker_threads > 1.
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_drop_gate.h"
#include "wqe_util.h"

void WqeDropGateCheck(const WQE_ACTION *action,
                       const WQE_DROP_GATE_CTX *ctx,
                       uint32_t pkt_len,
                       WQE_TIME_MS now_ms,
                       WQE_DROP_GATE_RESULT *out)
{
    (void)pkt_len;   /* not used yet; kept for future per-size policy */

    if (!out) return;

    /* Default: pass */
    out->reason    = WQE_DROP_NONE;
    out->value     = 0;
    out->threshold = 0;

    if (!action || !ctx) return;

    /* ═══════════════════════════════════════════════════════════════
     *  1. drop_during_gaming
     *
     *  اگر در پنجره‌ی game_active_window_ms گذشته حداقل یک پکت
     *  بازی دیده شده، پکت بک‌گراند را drop کن.
     *
     *  Reason = POLICY_DROP (نه DROP_ALL؛ DROP_ALL معنای «کل موتور
     *  با WqeSetDropAll(1) خاموش شده» دارد و اینجا درست نیست).
     * ═══════════════════════════════════════════════════════════════ */
    if (action->drop_during_gaming && ctx->last_game_packet_ms) {
        LONG64 last = InterlockedCompareExchange64(
                          ctx->last_game_packet_ms, 0, 0);

        if (last > 0 &&
            (LONG64)now_ms - last < (LONG64)ctx->game_active_window_ms) {
            out->reason    = WQE_DROP_POLICY_DROP;
            out->value     = (uint32_t)((LONG64)now_ms - last);
            out->threshold = ctx->game_active_window_ms;
            return;
        }
    }

    /* ═══════════════════════════════════════════════════════════════
     *  2. drop_burst_aware
     *
     *  اگر بازی مشغول است (fast-lane یا سطح 0/1 غیرخالی)، تا سقف
     *  burst_cap پکت اجازه‌ی عبور بده، بعد drop کن.
     *
     *  burst_cap = 0  →  بدون بودجه، بلافاصله drop
     *  burst_cap = N  →  N پکت اول در هر پنجره‌ی بازی slip می‌شن
     *
     *  شمارنده atomic است. در transition idle→active توسط
     *  WqeDropGateResetBurst صفر می‌شود.
     * ═══════════════════════════════════════════════════════════════ */
    if (action->drop_burst_aware && ctx->sched &&
        ctx->burst_aware_slipped) {

        /* ── تشخیص game-busy ── */
        int game_busy = 0;

        if (WqeSchedFastLanePps(ctx->sched) > 0 ||
            WqeSchedLenPerLevel(ctx->sched, 0) > 0 ||
            WqeSchedLenPerLevel(ctx->sched, 1) > 0) {
            game_busy = 1;
        }

        if (!game_busy) {
            /* بازی idle → بودجه‌ی slip را دوباره پر کن */
            InterlockedExchange(ctx->burst_aware_slipped, 0);
            return;
        }

        /* بازی مشغول است */
        if (action->burst_cap == 0) {
            /* بدون بودجه → drop فوری */
            out->reason    = WQE_DROP_POLICY_DROP;
            out->value     = 0;
            out->threshold = 0;
            return;
        }

        LONG cur = InterlockedCompareExchange(
                       ctx->burst_aware_slipped, 0, 0);

        if (cur >= (LONG)action->burst_cap) {
            /* بودجه تمام شد → drop */
            out->reason    = WQE_DROP_POLICY_DROP;
            out->value     = (uint32_t)cur;
            out->threshold = action->burst_cap;
            return;
        }

        /* بودجه هنوز دارد → یک slip مصرف کن و pass */
        InterlockedIncrement(ctx->burst_aware_slipped);
    }
}

void WqeDropGateResetBurst(WQE_DROP_GATE_CTX *ctx) {
    if (ctx && ctx->burst_aware_slipped) {
        InterlockedExchange(ctx->burst_aware_slipped, 0);
    }
}