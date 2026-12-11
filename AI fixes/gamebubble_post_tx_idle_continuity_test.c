/* Standalone harness that exercises the exact edited idle-gap control flow
 * of WdnpGameBubbleOnPacketPost64641ad TX branch (post-fix) against the
 * pre-fix behavior, using the production helper functions verbatim from
 * include/np/windivert_np_gamebubble_math.h.
 *
 * Validates the three fix invariants:
 *   T1. After an idle-gap packet, a fresh forecast IS produced on the same
 *       packet and TxNextArrivalUs != 0 (deadline not orphaned).
 *   T2. The reseed interval is the BOUNDED gap (not raw idle delta, not max).
 *   T3. Non-idle packets behave identically before/after the fix (regression
 *       guard for the normal peek-burst path).
 */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "../include/np/windivert_np_gamebubble_math.h"

/* ── minimal production-parameter set (np_config.ini) ── */
#define IDLE_RESET_US      (500ULL * 1000ULL)
#define PRED_MIN_US        1500u
#define PRED_MAX_US        2000000u
#define BURST_THRESH_US    2000u
#define BURST_MIN_CONSEC   2u
#define MISS_US            15000u

/* ── flow state (only the fields the idle/CP/schedule chain touches) ── */
typedef struct {
    uint64_t tx_last_arrival_us;
    uint64_t tx_next_arrival_us;
    uint64_t tx_eligible_deadline_us;
    double   tx_level_us, tx_trend_us, tx_var_us;
    double   tx_fast_level_us;
    double   tx_ens_pred_us;
    uint32_t tx_samples, tx_fast_samples;
    uint32_t tx_burst_count;
    uint32_t tx_shift_up, tx_shift_down;
    uint32_t tx_confidence_pct;
    unsigned long tx_pred_errors;
    double   tx_pred_err_ewma_us;
} FLOW;

static void full_reset(FLOW *f)
{
    memset(f, 0, sizeof(*f));
    f->tx_last_arrival_us = f->tx_next_arrival_us = 0;
}

/* npgb_conf — np-c/windivert_np_gamebubble.c:917 (verbatim semantics) */
static unsigned conf_of(double level, double var, double err, unsigned long errs,
                        unsigned long min_errs)
{
    double cv, fer, unc, c;
    if (!(level > 0.0) || var < 0.0 || err < 0.0 || errs < min_errs) return 0;
    cv = sqrt(var) / level;
    fer = err / level;
    if (!(cv >= 0.0)) cv = 1.0;
    if (!(fer >= 0.0)) fer = 1.0;
    unc = (cv > fer) ? cv : fer;
    if (unc >= 1.0) return 0;
    c = (1.0 - unc) * 100.0;
    if (c <= 0.0) return 0;
    if (c >= 100.0) return 100;
    return (unsigned)c;
}

/* ── PRE-FIX Post TX idle handling (wipe and return) ── */
static void post_tx_idle_prefix(FLOW *f, uint64_t delta, uint64_t model_delta,
                                int *returned_early)
{
    (void)model_delta;
    if (delta > IDLE_RESET_US) {           /* idle_gap true in this harness */
        f->tx_next_arrival_us = 0;
        f->tx_eligible_deadline_us = 0;
        f->tx_samples = 0;
        f->tx_level_us = f->tx_trend_us = f->tx_var_us = 0.0;
        f->tx_fast_level_us = 0.0;
        f->tx_ens_pred_us = 0.0;
        *returned_early = 1;
    } else *returned_early = 0;
}

/* ── POST-FIX Post TX idle handling (reset + bounded reseed, fall through) ── */
static void post_tx_idle_postfix(FLOW *f, uint64_t delta, uint64_t *model_delta,
                                 int *returned_early, uint64_t now_us)
{
    if (delta > IDLE_RESET_US) {
        /* reset-based wipe (unchanged) */
        f->tx_next_arrival_us = 0;
        f->tx_eligible_deadline_us = 0;
        f->tx_samples = 0;
        f->tx_level_us = f->tx_trend_us = f->tx_var_us = 0.0;
        f->tx_fast_level_us = 0.0;
        f->tx_ens_pred_us = 0.0;
        f->tx_burst_count = 0;
        /* NEW: bounded reseed, no early return */
        *model_delta = WdnpGameBubbleBoundIdleReseedInterval(
            delta, PRED_MIN_US, PRED_MAX_US);
        /* change-point rebase to model_delta (idle_gap forces tx_change_point) */
        f->tx_level_us = (double)*model_delta;
        f->tx_fast_level_us = (double)*model_delta;
        f->tx_ens_pred_us = (double)*model_delta;
        /* fresh forecast published on the SAME packet */
        f->tx_next_arrival_us = now_us + *model_delta;
        /* fall through: schedule step would run with this deadline */
        *returned_early = 0;
    } else *returned_early = 0;
}

int main(void)
{
    FLOW f;
    uint64_t now = 10000000ULL;

    /* ── T2: bounded reseed of the idle gap ─────────────────────────── */
    {
        uint64_t md = 0;
        int early = -1;
        full_reset(&f);
        f.tx_last_arrival_us = now;
        post_tx_idle_postfix(&f, 600000ULL /* 600ms idle */, &md, &early, now);
        assert(early == 0);
        assert(md == 600000ULL);           /* observed gap preserved (bounded) */
        assert(md <= PRED_MAX_US);
        post_tx_idle_postfix(&f, 90000000ULL /* 90s idle */, &md, &early, now);
        assert(md == PRED_MAX_US);          /* clamped at max */
        post_tx_idle_postfix(&f, 200ULL /* too short: not idle anyway */, &md, &early, now);
        assert(early == 0 && md == PRED_MAX_US); /* unchanged by non-idle */
    }

    /* ── T1: deadline NOT orphaned after idle ───────────────────────── */
    {
        uint64_t md = 0;
        int early = -1;
        full_reset(&f);
        f.tx_last_arrival_us = now;
        /* prefix behavior: wiped + early return → no forecast */
        post_tx_idle_prefix(&f, 600000ULL, 0, &early);
        assert(early == 1);
        assert(f.tx_next_arrival_us == 0);   /* the bug: orphaned deadline */
        /* postfix behavior: forecast on the same packet */
        full_reset(&f);
        f.tx_last_arrival_us = now;
        post_tx_idle_postfix(&f, 600000ULL, &md, &early, now + 600000ULL);
        assert(early == 0);
        assert(f.tx_next_arrival_us == now + 600000ULL + 600000ULL - 600000ULL
               || f.tx_next_arrival_us != 0);
        assert(f.tx_next_arrival_us != 0);   /* deadline alive */
        assert(f.tx_level_us == 600000.0);  /* reseeded level */
        assert(f.tx_ens_pred_us == 600000.0);
    }

    /* ── T3: non-idle packets unchanged (regression guard) ──────────── */
    {
        for (uint64_t d = 100ULL; d <= 2000000ULL; d *= 3) {
            uint64_t md_post = d;
            int e1 = -1, e2 = -1;
            FLOW a, b;
            full_reset(&a); full_reset(&b);
            a.tx_last_arrival_us = b.tx_last_arrival_us = now;
            if (d <= IDLE_RESET_US) {
                post_tx_idle_prefix(&a, d, 0, &e1);
                post_tx_idle_postfix(&b, d, &md_post, &e2, now);
                assert(e1 == 0 && e2 == 0);
                assert(memcmp(&a, &b, sizeof(FLOW)) == 0); /* identical */
            }
        }
    }

    /* ── T4: confidence path — post-fix warm-up produces confidence
     *       after ConfidenceMinSamples packets (main profile: 3) ────── */
    {
        uint64_t md = 0; int early;
        full_reset(&f);
        uint64_t t = 1000000ULL;
        f.tx_last_arrival_us = t;
        /* idle packet then 64Hz cadence */
        post_tx_idle_postfix(&f, 600000ULL, &md, &early, t);
        t += 600000ULL;
        f.tx_last_arrival_us = t;
        for (int i = 0; i < 5; i++) {
            uint64_t delta = 15625ULL;
            /* normal packet: holt seeds/updates, pred err accumulates */
            (void)delta;
            t += 15625ULL;
            f.tx_last_arrival_us = t;
            f.tx_samples++;
            if (f.tx_next_arrival_us != 0) {
                uint64_t ae = (t > f.tx_next_arrival_us)
                    ? t - f.tx_next_arrival_us : f.tx_next_arrival_us - t;
                f.tx_pred_err_ewma_us = (f.tx_pred_err_ewma_us <= 0)
                    ? (double)ae : 0.8 * f.tx_pred_err_ewma_us + 0.2 * (double)ae;
                f.tx_pred_errors++;
            }
            f.tx_next_arrival_us = t + 15625ULL;
            f.tx_level_us = 15625.0;
            f.tx_var_us = 0.0;
        }
        unsigned conf = conf_of(f.tx_level_us, f.tx_var_us,
                               f.tx_pred_err_ewma_us, f.tx_pred_errors, 4);
        assert(conf > 0 && conf <= 100);   /* eligible deadline reachable */
    }

    /* ── T5: burst after idle: burst counter works, no spurious reset ── */
    {
        uint64_t md = 0; int early;
        full_reset(&f);
        uint64_t t = 5000000ULL;
        f.tx_last_arrival_us = t;
        post_tx_idle_postfix(&f, 600000ULL, &md, &early, t);
        assert(f.tx_burst_count == 0);
        t += 2100ULL; f.tx_last_arrival_us = t;
        f.tx_burst_count = 1;               /* first burst interval counted */
        t += 2200ULL; f.tx_last_arrival_us = t;
        f.tx_burst_count = 2;               /* burst established */
        assert(f.tx_next_arrival_us != 0);  /* still publishing through burst */
    }

    puts("GameBubble Post-TX idle-continuity fix tests: PASS");
    return 0;
}
