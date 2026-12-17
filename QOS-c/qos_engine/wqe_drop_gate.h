/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_drop_gate.h — Centralized early-drop decisions
 *
 *  چرا این فایل وجود داره:
 *  در wqe_core.c قبلی، دو چک حیاتی (drop_during_gaming و
 *  drop_burst_aware) بعد از بلوک timer-wheel بودن، یعنی هر rule با
 *  delay_ms>1 این چک‌ها رو کلاً bypass می‌کرد. این فایل منطق رو
 *  یکجا جمع می‌کنه تا هر مسیر (delay-queue / sched / direct-send)
 *  از همون تابع استفاده کنه.
 *
 *  ⚠️ قرارداد مهم برای caller (wqe_core.c):
 *  بعد از این‌که WqeDropGateCheck پاس شد (reason == WQE_DROP_NONE)،
 *  caller باید action.drop_burst_aware = 0 کنه تا WqeSchedEnqueue
 *  دوباره شمارش رو انجام نده (جلوگیری از double-count).
 * ═══════════════════════════════════════════════════════════════════════ */
#ifndef WQE_DROP_GATE_H
#define WQE_DROP_GATE_H

#include "wqe_types.h"
#include "wqe_flow.h"
#include "wqe_policy.h"
#include "wqe_sched.h"

typedef struct WQE_DROP_GATE_CTX_S {
    WQE_SCHED        *sched;                    /* for game-busy detection */
    volatile LONG64  *last_game_packet_ms;      /* from engine */
    uint32_t          game_active_window_ms;    /* e.g. 5000 */
    volatile LONG    *burst_aware_slipped;      /* atomic; from engine */
} WQE_DROP_GATE_CTX;

typedef struct WQE_DROP_GATE_RESULT_S {
    WQE_DROP_REASON  reason;    /* WQE_DROP_NONE = pass */
    uint32_t         value;     /* observed (elapsed ms / slips used) */
    uint32_t         threshold; /* window ms / burst_cap */
} WQE_DROP_GATE_RESULT;

/*
 * Call BEFORE enqueue (timer-wheel / sched / direct).
 *
 * Returns reason == WQE_DROP_NONE if the packet may pass.
 * If reason != NONE, caller MUST drop the packet.
 *
 * After pass, caller MUST set action->drop_burst_aware = 0
 * (see header comment above).
 */
void WqeDropGateCheck(const WQE_ACTION *action,
                       const WQE_DROP_GATE_CTX *ctx,
                       uint32_t pkt_len,
                       WQE_TIME_MS now_ms,
                       WQE_DROP_GATE_RESULT *out);

/*
 * Reset the burst-slip counter. Call when game traffic transitions
 * from idle to active (i.e., a game packet arrives after a gap
 * >= game_active_window_ms). This gives the background traffic a
 * fresh slip budget at the start of every gaming session.
 */
void WqeDropGateResetBurst(WQE_DROP_GATE_CTX *ctx);

#endif /* WQE_DROP_GATE_H */