# WORK ORDER: Logic 3 to 10/10

Repo: `amirali1379-pixel/np`, branch `feat/gamebubble-hybrid-logic3`, start commit `7b3618e`.
Files in scope: `np-c/windivert_np_gamebubble.c`, `include/np/windivert_np_gamebubble_math.h`,
`tests/gamebubble_logic3_replay_test.c` (measurement harness), `PacketConfig/np_config.ini`.

"10/10" means **proven**, not claimed. A number only counts if the raw command output is pasted.

---

## Execution status (updated 2026-12-13)

| Item | Status | Evidence / blocker |
|---|---|---|
| A0 — replay measurement repair | **DONE** | Commit `9660709b4309ffdf8509ab77467d0170b0ddd06a`; GCC and MSVC checks PASS. Idle-gap split now uses the report-only threshold `interval_us >= idle_reset_ms * 1000`; production idle detection is unchanged. |
| A1 — burst-entry-exit attribution and improvement | **BLOCKED BY CONSTRAINT** | Gap is 5.32 µs (L3 287.88 vs target 282.56). Switch-window fallback is the largest disjoint source. Hazard prior and trained change-point warm-start did not improve it; the 0.90 gate and 70% cap are regression-protected; cap effect is negligible. The remaining work-order option is a new transition-table predictor, which conflicts with the user's no-new-predictor constraint. No such predictor was added. |
| A2 — idle-to-burst target or floor proof | **DONE** | Merged PR #12, production commit `087919f9cfb221f81799f19c76f6fb8e37a80690`; replay-parity correction `fa03d73477f2660d6d2b7f867a316b2e139c035b`. OUT and IN: L3 MAE 3964.02 (target <=4057.30); L1 5796.14 unchanged. Idle/non-idle L3 MAE 484376.25 (n=8) / 173.79 (n=1014); post-idle first-eight MAE 1172.89 (n=64). All five-scenario OUT/IN non-regression guards PASS; GCC/MSVC PASS. Synthetic replay only. |
| A3 — random-jitter quantile deadline | **DONE (synthetic replay)** | PR #22: opt-in UDP/Logic-3 scheduler deadline offset; adaptive and five-k OUT/IN curves meet A3 replay limits with MAE unchanged. Production GCC/MSVC CI #1178 PASS at e29e3d2; boolean-key validator follow-up is in stacked PR #25. No real-capture evidence. |
| A4 — expert ablation, constant sensitivity, design document | **DONE (synthetic only; D2 open)** | PR #24 ablation matrix + PR #25 ±25% sensitivity matrix; design document created. Active experts measured; Long/AR2/PLL inactive in profile; no separate Markov expert. Residual correction is default-OFF. Cycle default remains a separate D2 user decision. |
| A5 — hygiene decisions | **BLOCKED / PARTIAL** | Current math selector has a 70% expert-share cap. D1–D5 decisions are not recorded; validator change for `UseResetBasedModelLogic` is deferred as specified. |
| B1–B4 — Phase B | **NOT STARTED — approval required** | The work order explicitly requires Phase A to pass and separate user approval before Phase B. |

**Current scorecard:** not 10/10. Phase A is incomplete; no hold-out or real CS2/Albion capture evidence exists in this execution record. Do not describe the overall work order as DONE.

## 0. How to run the measurement (reference)

- Windows: `.\tests\run_gamebubble_idle_reseed_tests.ps1`
- Linux (what the reviewer used):
  `gcc -O2 -std=gnu11 -w -Inp-c -Iinclude tests/gamebubble_logic3_replay_test.c -o replay -lm`
  then `./replay --config PacketConfig/np_config.ini`
- The replay compares only two selectors: `1` (Logic 1, reference) and `3` (Logic 3).
  Logic 0 (legacy) is **not** mirrored in the replay and Logic 2 has no code path. Both are out of scope for the scoring below.

## 1. Baseline at `7b3618e` (replay, OUT/TX; IN/RX is within 1 point of the same)

| Scenario | L1 MAE | L3 MAE | Change | L1 cov | L3 cov | L1 early | L3 early | L3 own-blend packets | Shadow MAE |
|---|---|---|---|---|---|---|---|---|---|
| burst-entry-exit | 403.66 | 287.88 | -28.7% | 76.25 | 78.01 | 3.81 | 2.05 | 954/1023 | 276.94 |
| idle-to-burst | 5796.14 | 4177.24 | -27.9% | 78.10 | 78.10 | 0.00 | 0.00 | 53/1023 | 5803.78 |
| random-jitter | 1246.75 | 1246.75 | 0.0% | 60.70 | 60.70 | 38.03 | 38.03 | 0 | 1228.76 |
| stable-jitter | 73.82 | 3.73 | -94.9% | 98.73 | 98.73 | 0.00 | 0.00 | 991 | 3.36 |
| noisy | 1485.56 | 73.48 | -95.1% | 65.00 | 97.46 | 33.72 | 1.27 | 980 | 65.53 |

Rules for reading this table:

- `stable-jitter` is the generator `15625 + (i*37 % 301) - 150` and `noisy` is `15625 + (i*7919 % 5001) - 2500`.
  Both are arithmetic sequences mod N. The ~95% gain is the cycle expert recovering the generator formula.
  **It is not evidence of real-traffic quality.** Keep it from regressing, never count it toward 10/10.
- `random-jitter` MAE is at the mathematical floor for iid uniform noise (width/4 = 1250; L1 is 1246.75).
  MAE cannot be improved there. Only `early` and `cov` can move.
- The L1 columns must stay bit-identical in every run (the existing `assert_frozen_l1_and_l3_safety` enforces it).

---

## 2. Definition of 10/10 (scorecard)

All six rows must pass. Thresholds are proposals fixed **before** the work starts; do not change them after seeing results.

| # | Criterion | Pass condition |
|---|---|---|
| 1 | Accuracy | burst-entry-exit L3 MAE <= 282.56 (-30%). idle-to-burst L3 MAE <= 4057.30 (-30%) **or** a documented floor proof (A2). random-jitter MAE within +0.1% of L1. stable/noisy not worse than baseline. |
| 2 | Deadline quality | In every scenario: L3 early <= L1 early, L3 late <= L1 late + 0.2 pp, L3 cov >= L1 cov. random-jitter early reduced by >= 30% relative (OUT <= 26.62, IN <= 18.89) with cov >= L1 and no_deadline <= L1 + 2 pp, or a documented floor proof (A3). |
| 3 | Safety | Never worse than L1 beyond tolerance on any scenario, any hold-out trace (B1), any real trace (B2). Runtime demotion to L1 works and is observable. No NaN/Inf can reach a deadline (B3). |
| 4 | Simplicity | Every expert and every magic constant is justified by ablation and sensitivity data (A4). Dead parts removed. |
| 5 | Evidence | Gains hold on locked hold-out traces without retuning (B1) and on real CS2 and Albion captures (B2). |
| 6 | Production readiness | Fail-closed config, no silent clamp, bounded per-packet cost, counters visible in Control Center (B3, B4). |

Score meaning: rows 1, 2, 4 and the A-items are reachable with the replay alone (Phase A). Rows 3 (partly), 5 and 6 need Phase B.
Without Phase B the maximum honest score is 8/10.

---

## 3. Global rules (both phases)

1. One change, then run the replay, then paste the raw OUT and IN table, then keep or revert **once**. No commit without pasted numbers in the commit message.
2. L1 / incumbent code path stays bit-identical. If any L1 number moves, revert.
3. No threshold loosening in `assert_frozen_l1_and_l3_safety`, the quality assertions, or any test. No edits to existing tests, except where Phase B explicitly allows one.
4. Every new behaviour sits behind a config key, default OFF until it shows a gain, validated by the fail-closed validator (`np-c/windivert_np_config_validation.h`).
5. No scenario-generator constants in production code (15625, 128, 500001, 37, 7919, 301, 5001 ...). Techniques must be justified for real game traffic.
6. Do not tune on the hold-out traces (B1) or on the real-capture validation sessions (B2). Tuning set = the five existing scenarios plus real-capture session 1.
7. If a technique cannot reach its target, stop and report the measured floor. Do not force a number.
8. No duplicate commits, no revert chains. If something is reverted, say why in one line with the number that justified it.

---

## 4. Phase A: code quality (replay only, no new tests)

### A0. Fix the measurement first (reporting only, no behaviour change) — **DONE** (commit `9660709b4309ffdf8509ab77467d0170b0ddd06a`)

- The idle-gap / non-idle MAE split prints `n=0`. Classify an interval as an idle gap in the **replay report** when `interval_us >= idle_reset_ms * 1000`.
  Do not change `WdnpGameBubbleIsIdleGap` in production.
- Print the split for L1 and L3 for all five scenarios. Paste it.
- Print, per scenario, how many packets are decided by each of: incumbent fallback, own-blend, gate-blocked, first 8 packets after a regime switch.

Exit criterion: the split sums back to total MAE (idle-gap share + non-idle share == total, within 0.01).

### A1. burst-entry-exit: close 287.88 to <= 282.56

Facts (synthetic replay, OUT and IN; replay parity was corrected in commit `fa03d73477f2660d6d2b7f867a316b2e139c035b` to use the exact production immediate-switch condition `deviation > 2.5 * threshold`): shadow MAE is 277.05 but applied L3 is 289.28 (gap 12.23); target is 282.56 (remaining 6.72). Gate regime 0 passes 875/965 checks; regime 2 passes 50/58. `override_correct/wrong = 469/441`. On the exact integer deadline used by MAE, published absolute-error sums are: fallback/gate-blocked 98 packets, 46,484 µs (MAE 474.33); own-blend 924 packets, 249,164 µs (MAE 269.66); first-eight-after-switch 194 packets, 46,521 µs (MAE 239.80). Paired published-minus-shadow sums: fallback/gate-blocked +12,192.90 µs (n=98), own-blend +313.06 µs (n=924); first-eight is an overlapping subset +8,556.38 µs (n=194). Positive means published L3 is worse than shadow. Disjoint cross-tab (positive delta): fallback in first-eight +8,495.18 µs (n=32); fallback outside first-eight +3,697.72 µs (n=66); own-blend in first-eight +61.20 µs (n=162); own-blend outside first-eight +251.86 µs (n=762). The switch-window fallback remains the largest disjoint category and the first A1 target. The current helper source caps an expert at 70%. A temporary 95% cap trial failed `tests/gamebubble_logic3_online_expert_test.c:206` (`test_zero_mae_expert_participates_in_blend`), so 70% remains the validated cap. Direct 70%-vs-100% attribution before replay parity alignment was only +9.29 µs across 32 eligible predictions (5 changed blends); do not treat that historical number as the current attribution. A1 experiment log: (1) duration-conditioned hazard prior using the existing duration-transition table: a strict-majority variant made zero anticipations; a relative-hazard variant made 733 anticipations but left the pre-parity L3 MAE at 287.88 and did not change paired attribution, even after applying the predicted regime to best-expert selection; temporary PR #8 closed unmerged. (2) raising promotion `loss_limit` from 0.90 to 1.00 failed `tests/gamebubble_logic3_online_expert_test.c:152`, which explicitly guards against promotion at a 90.1/100 loss ratio; temporary PR #9 closed unmerged. No production changes from either trial were retained. (3) raising the expert cap from 70% to 95% failed the zero-MAE expert blend regression at `tests/gamebubble_logic3_online_expert_test.c:206`; temporary PR #10 closed unmerged, and the 70% cap remains. (4) measurement-only direct cap attribution before parity alignment compared 70% and 100% on 32 eligible predictions, 5 changed blends, +9.29 µs; this is historical and not comparable to the current replay. GCC and MSVC passed for the instrumentation commit `118920aa097decae07f266c90b39f5567468870b`. (5) A replay-only recent-error weighting trial replaced cumulative per-expert loss with regime-conditioned EWMA loss using existing alpha (0.15/0.25/0.35), leaving production call sites unchanged. It regressed burst-entry-exit L3 MAE from 289.28 to 372.48 in both OUT and IN; idle-to-burst moved 3964.02 -> 3977.52 and stable-jitter 3.83 -> 3.93. L1 stayed bit-identical and the five-scenario safety guard passed, but the A1 target failed; temporary PR #15 closed unmerged. No production change retained. (6) Replay regime-switch parity: replay's immediate transition condition differed from production. Correcting it to `deviation > 2.5 * threshold` changed the current burst-entry-exit L3 MAE to 289.28 (OUT/IN), with L1 frozen and all five-scenario guards passing; PR #16 merged as measurement-only commit `fa03d73477f2660d6d2b7f867a316b2e139c035b`. (7) Extending the existing immediate stable switch to include candidate regime 1 (burst) as well as regime 2 produced no replay change: burst-entry-exit remained 289.28 OUT/IN and idle-to-burst 3964.02; all safety guards passed, so temporary PR #18 was closed unmerged. (8) The predeclared -25% paired-evidence z sensitivity (1.00 -> 0.75) failed the existing online-expert regression at `tests/gamebubble_logic3_online_expert_test.c:164` (1.9/2.0 paired mean/stderr case promoted); PR #19 closed unmerged before replay. No production changes retained from these trials. (9) Lowering the existing immediate-switch deviation multiplier from 2.5 to 2.0, identically in production and replay, produced no change: burst-entry-exit L3 MAE remained 289.28 OUT/IN and idle-to-burst 3964.02; all safety guards and GCC/MSVC passed. Temporary PR #21 closed unmerged.

1. The current parity-correct gap is 12.23 µs (289.28 - 277.05), not the pre-parity 10.87/10.94 figures. Its disjoint attribution is now recorded above: fallback in first-eight +8495.18 µs (n=32), fallback outside first-eight +3697.72 µs (n=66), own-blend first-eight +61.20 µs (n=162), own-blend outside first-eight +251.86 µs (n=762).
2. Remove the largest category of the three. Try in this order, one at a time:
   a. Regime-switch anticipation: a run-length / hazard prior so the prediction near the expected switch uses the *next* regime expert instead of the old one.
   b. Online ensemble weights by recent per-expert absolute error with a floor so no expert is starved.
   c. A transition table (previous-interval bucket -> next-interval bucket) with exponential decay.
3. Constraint: retain the 70% per-expert cap. A 95% trial fails the zero-MAE expert regression; see A5. The transition-table option in item 2(c) is blocked by the no-new-predictor constraint; do not implement it without explicit authorization.

Exit criterion: MAE <= 282.56 in both OUT and IN, early <= L1, cov >= L1.

### A2. idle-to-burst: reach <= 4057.30 or prove the floor — **DONE**

Merged implementation: `087919f9cfb221f81799f19c76f6fb8e37a80690` (PR #12).

Root cause: the production idle predicate required the packet to be later than a prior predicted deadline by an additional idle grace. In this replay, the long pause could exceed `IdleResetMs` while that predicate still returned false. Once Logic 3 has at least `PredictionErrorMinSamples`, a measured interval >= `IdleResetMs` is now treated as an idle transition. This is scoped to Logic 3 and applied symmetrically to OUT/TX and IN/RX. At that transition, Holt/Fast are seeded from the previous burst's learned level, and the seed is retained as one prior observation across the first post-gap sample. No new predictor, generator-specific constants, packet drops, or relaxed assertions were added.

**Final raw replay evidence (CI, synthetic; OUT/TX and IN/RX produce the same idle-to-burst values):**

| Metric | L1 | L3 |
|---|---:|---:|
| Total MAE | 5796.14 | **3964.02** |
| Idle-gap MAE (n=8) | 484376.25 | 484376.25 |
| Non-idle MAE (n=1014) | 2020.36 | **173.79** |
| Weighted idle contribution | 3791.59 | 3791.59 |
| Weighted non-idle contribution | 2004.55 | **172.43** |
| Post-idle first-eight MAE (n=64) | 30152.02 | **1172.89** |
| Coverage | 78.10% | **80.45%** |
| Early / late | 0.00% / 0.78% | 0.00% / 0.78% |

Weighted sum check: L1 `3791.59 + 2004.55 = 5796.14`; L3 `3791.59 + 172.43 = 3964.02`. Logic 3 recorded 8 production idle-gap detections and 15 change-point resets. The L3 total meets the pre-set <=4057.30 target in both directions. The replay's immediate regime-switch condition was aligned to production in measurement-only commit `fa03d73477f2660d6d2b7f867a316b2e139c035b`.

The initial previous-level seed trials did not move MAE while production idle detection still reported zero gaps. The final change above fixed that missing classification; with it active, the target was reached. The CI frozen-L1/non-regression guard passed all 5 scenarios x OUT/IN. GCC and MSVC jobs passed; config validation (40 tests), Logic 3 online-expert tests, and production loader integration passed. No test threshold was changed.

**Scope note:** this is synthetic replay evidence, not proof of real CS2/Albion improvement. A2's numeric exit criterion is met; hold-out and real captures remain Phase B work.

### A3. random-jitter: lower early without touching MAE — **DONE (synthetic replay only)**

Production implementation is in PR #22 (branch work/logic3-a3-production). GameBubble.EnableQuantileDeadline is default OFF and validated as a 0/1 key. When enabled, only UDP flows whose direction uses Logic 3 receive a scheduler-cache deadline offset; the published prediction, TxNextArrivalUs/RxNextArrivalUs, and stored eligible-deadline fields remain the unadjusted forecast. OUT and IN maintain separate error moments. The adaptive rule is k = CV / (1 + CV) and the scheduler offset is k * sigma_hat, where sigma_hat comes from the EWMA second moment of recent absolute prediction errors.

Production review found and fixed two non-obvious wiring defects before accepting this item:
1. The first implementation reset the squared-error EWMA and its sample count immediately before every update, so the production helper could never collect its minimum sample count. Those per-packet resets were removed; resets remain at actual model-reset/change-point boundaries.
2. The adjusted deadline was applied during full cache rebuilds but the ordinary O(1) publish path still atomically published the raw deadline. The publish path now computes/publishes the adjusted value, tracks each direction's effective cached deadline, and keeps that state synchronized through periodic tick, expiration, and clear paths.

**Five fixed-k random-jitter trade-off (GCC CI run #1178; synthetic replay, not real traffic):**

| k (permille) | OUT coverage | OUT early | IN coverage | IN early |
|---:|---:|---:|---:|---:|
| 0 | 60.70% | 38.03% | 71.75% | 26.98% |
| 250 | 72.73% | 26.00% | 78.30% | 20.43% |
| 500 | 79.37% | 19.35% | 89.64% | 9.09% |
| 750 | 90.13% | 8.60% | 96.97% | 1.76% |
| 1000 | 97.07% | 1.66% | 98.53% | 0.20% |

For all five fixed-k values, random-jitter MAE stayed **1246.75 µs** in both directions (delta 0.00), late stayed 0.00%, and no-deadline stayed 1.27%. The adaptive rule produced:

| Direction | L1 early | Adaptive L3 early | L1 coverage | Adaptive L3 coverage | Late | No-deadline | MAE |
|---|---:|---:|---:|---:|---:|---:|---:|
| OUT | 38.03% | **20.33%** | 60.70% | **78.40%** | 0.00% | 1.27% | 1246.75 (unchanged) |
| IN | 26.98% | **9.97%** | 71.75% | **88.76%** | 0.00% | 1.27% | 1246.75 (unchanged) |

Adaptive replay also remained within the frozen L1 safety limits on all five scenarios, both directions. Raw adaptive results:
- OUT: noisy MAE/cov/early/late/no-deadline = 72.11 / 97.46% / 1.27% / 0.00% / 1.27%; idle-to-burst = 3964.02 / 80.45% / 0.00% / 0.78% / 18.77%; burst-entry-exit = 289.28 / 77.91% / 2.15% / 0.00% / 19.94%; stable-jitter = 3.83 / 98.73% / 0.00% / 0.00% / 1.27%; random-jitter = 1246.75 / 78.40% / 20.33% / 0.00% / 1.27%.
- IN: noisy = 72.11 / 97.85% / 0.88% / 0.00% / 1.27%; idle-to-burst = 3964.02 / 80.45% / 0.00% / 0.78% / 18.77%; burst-entry-exit = 289.28 / 78.40% / 1.66% / 0.00% / 19.94%; stable-jitter = 3.83 / 98.73% / 0.00% / 0.00% / 1.27%; random-jitter = 1246.75 / 88.76% / 9.97% / 0.00% / 1.27%.

**Early/late cost model:** production/replay code has no separate weighted early:late cost-ratio parameter. The safety score counts one early miss and one late miss as one event each. SpinPollLeadUs defines the early tolerance boundary (forecast minus lead); PreemptMissTimeoutUs defines the late tolerance boundary (forecast plus timeout). Those are asymmetric time windows, not a numeric penalty ratio. No unsupported cost ratio is claimed.

The A3 replay exit criteria pass in OUT and IN: early is below 70% of L1, coverage is at least L1, late is no worse than L1 + 0.2 pp, no-deadline is within L1 + 2 pp, and MAE is unchanged. Existing frozen-L1/L3 assertions were not loosened. No new test cases were added in Phase A; the existing config-validation suite remains at 40 tests. GCC and MSVC production/replay CI both PASS (run #1178). This is synthetic replay evidence only; real CS2/Albion captures remain Phase B work.

### A4. Simplicity: ablation and sensitivity — **DONE (synthetic only; D2 remains open)**

**Expert ablation method:** measurement-only replay; one Logic-3 candidate removed at a time. Delta is (ablated L3 minus baseline L3); positive MAE means removal worsened MAE. Values below are percentage-point deltas for coverage and early. All five scenarios were run in both directions. GCC and MSVC CI run #1180 PASS. No production source, thresholds, or test assertions changed in PR #24.

**OUT ablation deltas (ΔMAE µs / Δcoverage pp / Δearly pp):**

| Disabled candidate | Noisy | Idle-to-burst | Burst-entry-exit | Stable-jitter | Random-jitter |
|---|---:|---:|---:|---:|---:|
| Holt | -7.33 / +0.19 / -0.19 | +44.66 / +1.37 / 0.00 | +20.86 / +0.20 / +0.88 | +0.21 / 0.00 / 0.00 | +109.30 / +2.35 / -2.35 |
| Fast | -15.77 / +0.49 / -0.49 | +73.28 / +1.37 / 0.00 | +561.98 / -6.55 / +7.62 | +0.21 / 0.00 / 0.00 | +107.00 / +2.55 / -2.55 |
| Cycle | +1413.44 / -32.46 / +32.45 | -0.38 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 | +69.99 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 |
| Residual correction | 0.00 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 | -0.05 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 |

**IN ablation deltas (ΔMAE µs / Δcoverage pp / Δearly pp):**

| Disabled candidate | Noisy | Idle-to-burst | Burst-entry-exit | Stable-jitter | Random-jitter |
|---|---:|---:|---:|---:|---:|
| Holt | -7.33 / 0.00 / 0.00 | +44.66 / +1.37 / 0.00 | +20.86 / +0.29 / +0.78 | +0.21 / 0.00 / 0.00 | +106.11 / 0.00 / 0.00 |
| Fast | -15.77 / +0.30 / -0.30 | +73.28 / +1.37 / 0.00 | +561.98 / -6.26 / +7.33 | +0.21 / 0.00 / 0.00 | +107.00 / 0.00 / 0.00 |
| Cycle | +1413.44 / -31.77 / +31.76 | -0.38 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 | +69.99 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 |
| Residual correction | 0.00 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 | -0.05 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 | 0.00 / 0.00 / 0.00 |

**Inactive/unavailable candidates:** Long-timescale and AR2 are configured OFF in PacketConfig/np_config.ini, so their ablations are no-ops (0 delta) and do not establish their value when enabled. Phase PLL is also configured OFF and is not modeled by the replay harness. There is no separate Markov predictor in production; the sixth candidate passed to the L3 selector is the cycle predictor. Do not report the cycle predictor as Markov.

**Findings:** Holt and Fast contribute to burst/idle/random-jitter results, although removing either improves noisy MAE. Fast is especially important in burst-entry-exit: removing it adds 561.98 µs MAE and 7.62 pp early OUT (561.98 µs and 7.33 pp IN). Cycle is dominant in the noisy and stable synthetic generators: removing it adds 1413.44 µs noisy MAE and 69.99 µs stable-jitter MAE, but changes burst, idle and random-jitter by less than 0.5%. Residual correction is negligible in these fixtures (best observed removal delta is -0.05 µs in burst-entry-exit). These are synthetic-only findings.

**Decision D2 remains open:** the work order's recommended default is cycle OFF until real captures demonstrate value. The synthetic ablation proves value only on noisy/stable fixtures, not CS2/Albion traffic. No default change was made without the user's decision.

**±25% constant sensitivity results (GCC CI #1186; synthetic replay, both directions, all five scenarios):**

| Constant | -25% result vs baseline | +25% result vs baseline | Decision |
|---|---|---|---|
| Expert-share cap 70% | Noisy MAE +1.37 µs; other displayed metrics unchanged. | No displayed metric change. | Keep 70%; low sensitivity. |
| Promotion loss limit 0.90 (same as 10% margin) | Noisy MAE +22.46 µs, burst MAE +53.31 µs, stable +1.02 µs; early +0.59 pp OUT / +0.48 pp IN noisy and +1.46 / +1.27 pp burst. | Idle-to-burst MAE +458.90 µs; noisy improves 3.37 µs, burst improves 2.99 µs, but random coverage/early worsens 0.48 pp OUT. | Keep 0.90; both directions of change have material trade-offs. |
| Paired-evidence z=1.0 | No displayed aggregate metric change. | No displayed aggregate metric change. | Keep 1.0; 0.75 also failed the existing online-expert guard trial. |
| Promotion minima 32 / 8 | At 24 / 6: idle MAE -1.93 µs, burst -2.73 µs, stable -0.19 µs; coverage/early unchanged. | At 40 / 10: burst MAE +1.83 µs, stable +0.29 µs; coverage/early unchanged. | Keep 32 / 8; effects are small and no safety benefit supports lowering. |
| Cycle prior-gap multiplier 4.0 | No displayed metric change at 3.0. | No displayed metric change at 5.0. | Keep 4.0; current fixtures do not show sensitivity. |
| Production residual publish cap 0.5% | No displayed metric change at 0.375%. | No displayed metric change at 0.625%. | Keep 0.5%; correction itself is now default-OFF. |

The requested “post-gap age <= 8” is not a production behavior constant; first-eight is report-only. The 10% minimum improvement margin is the same 0.90 loss-limit constant, not a second parameter. Additional constants are documented with structural rationale in docs/gamebubble/LOGIC3_DESIGN.md (hysteresis, minimum evidence, winner separation, statistical significance, and disabled optional PLL/residual paths).

**Residual-correction disposition:** A4 ablation showed removal changes burst-entry-exit MAE by only -0.05 µs and has no displayed effect on idle/random-jitter. Added EnableL3ResidualCorrection default OFF; production loader defaults to 0 and the shared validator now rejects any GameBubble Enable* value outside 0..1. The ablation replay explicitly forces correction ON to preserve the before/after comparison. No new test cases were added; config validation remains 40 existing tests.

A4 is DONE for the current checked-in profile and synthetic replay scope. This does not resolve D2 (cycle expert default), does not establish real CS2/Albion benefit, and does not authorize Phase B. GCC/MSVC passed: A4 ablation CI #1180, constant sensitivity CI #1186, residual-default/validator CI #1194.

### A5. Hygiene decisions (need the user's answers, see section 7)

- Per-expert weight cap: revert 95% back to 70% and report the replay numbers. If a scenario depends on 95%, name it and justify it for real traffic.
- `UseResetBasedModelLogic` is silently clamped to 3 (`np-c/windivert_np_config.c` lines ~2735-2738). Proposed: reject values other than {0, 1, 3} in the shared validator, with key, value, file and allowed range in the error. (This needs one validator test, so it waits for Phase B approval.)

---

## 5. Phase B: evidence and production readiness (start only after Phase A passes and the user approves)

Tests are allowed in Phase B. The user decides when it starts.

### B1. Hold-out scenario family (anti-overfit)

Add a parametric generator to the replay harness. Parameters (all drawn from fixed seed lists committed before any tuning):

- regime lengths in {16, 24, 32, 48, 64} packets; levels in {0.55x, 1.0x, 1.25x} of a base interval; jitter in {1%, 3%, 8%};
- idle: period in {96, 128, 160 packets} plus an irregular variant uniform in 80..200; idle length 0.3 s..2 s; post-idle level ratio in {0.4, 0.6, 1.0, 1.5} of the pre-idle level;
- iid noise: uniform, gaussian, lognormal with CV in {0.02, 0.10, 0.30};
- tick-quantized traffic (server tick 15625 us and 7812.5 us) with timer quantization +-1 ms, drop probability 0..5%, duplicate/reorder probability 0..1%.

Seeds 1-100: development. Seeds 101-200: **locked test, run once per release candidate, never used for tuning.**

Pass condition on the locked set (>= 200 traces):
- median MAE ratio L3/L1 <= 0.85,
- worst-case MAE ratio <= 1.01,
- early and late not worse than L1 + 0.2 pp on >= 95% of traces and <= L1 + 1.0 pp on all of them.

### B2. Real captures (CS2 and Albion Online)

- Record separate IN and OUT timestamps (`timestamp_us,direction` with `tx`/`rx` or `outbound`/`inbound`, the format the replay already loads via `--csv`, or the project's `GB_TRACE` log).
- At least 3 sessions per game, each >= 20,000 packets per direction, wired connection, including warm-up, idle/pause and heavy-action periods. CS2: a competitive match with freeze time. Albion: a town and a large fight.
- Tuning allowed on session 1 only. Sessions 2 and 3 (different days if possible) are validation only.

Pass condition on every real trace:
- L3 MAE <= L1 MAE x 1.005, L3 early/late <= L1 + 0.2 pp, cov >= L1 - 0.2 pp (safety);
- and on at least 2 of 3 traces per game: MAE improvement >= 10% **or** early reduced >= 30% relative at equal cov (value).

If the value condition fails, the "-30%" claim is withdrawn from the documentation and the score stays below 10.

### B3. Robustness and cost

- Fuzz the predictor input: interval 0, interval = UINT64_MAX, timestamp rollback, 1000 packets inside 1 ms, 10 minutes of idle then resume, duplicated/reordered arrivals. Assert that no NaN/Inf/negative value reaches a deadline and that L3 falls back to L1 instead of crashing.
- Per-packet cost: measure ns/packet for L1 versus L3 (update + predict, 1,000,000 packets, high-resolution timer). Proposed budget: L3 <= 3x L1, median <= 2 us, p99 <= 10 us on the dev machine. No heap allocation and no unbounded loop on the hot path. (Budget is a proposal; see D4.)
- Runtime demotion: if L3 paired loss is worse than the incumbent beyond the margin for N packets, latch to L1; recovery needs hysteresis. Expose counters in the Control Center: own-blend share, latch up/down, override correct/wrong, per-regime gate block reasons.

### B4. CI

- MSVC and GCC jobs run the replay, the safety assertions, the hold-out family (development seeds only in CI; locked seeds manually) and the validator tests.
- CI fails if any L1 column changes, if any scenario regresses beyond tolerance, or if a new config key is not covered by the fail-closed validator.

---

## 6. Reporting format (every step)

1. Commit hash and one-line description.
2. Raw command and raw output (OUT and IN replay table, plus the idle split from A0).
3. Verdict: kept or reverted, with the single number that decided it.
4. Running scorecard: the six rows from section 2, marked pass / not yet / unreachable (with proof).

Final report: before/after table (baseline above versus final), kept and reverted techniques with measured reasons, ablation and sensitivity tables, hold-out and real-trace results, `git diff --stat`.

Do not claim an improvement that is not in the pasted numbers. Do not report "all done" while any scorecard row is "not yet".

---

## 7. Decisions needed from the user (answer before the related step)

| ID | Question | Recommended default |
|---|---|---|
| D1 | Logic 2 has no code path. Remove it from the allowed range or define it? | Reject 2 in the validator (allowed: 0, 1, 3). |
| D2 | Keep the cycle expert on by default? It explains the ~95% gain on the two modular generators and may do nothing on real traffic. | Default ON only if a real trace (B2) shows a gain; until then default OFF. |
| D3 | Per-expert weight cap 95% or 70%? | 70% unless a real-traffic argument is documented. |
| D4 | Performance budget (median 2 us, p99 10 us, <= 3x L1). | Accept unless the spin path needs tighter. |
| D5 | Is a capture of CS2 and Albion available, or must a capture tool be written first? | Use the existing `GB_TRACE` logging if it records arrival timestamps. |

---

## 8. What this work order deliberately does not do

- It does not rate Logic 0 or Logic 2 (no replay mirror exists).
- It does not use `stable-jitter` or `noisy` as evidence.
- It does not allow more tests in Phase A and does not allow editing or loosening existing ones.
- It does not promise that -30% is reachable on idle-to-burst. If the floor proof shows it is not, that outcome is acceptable and ends A2.
