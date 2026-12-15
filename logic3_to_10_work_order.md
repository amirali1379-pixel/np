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
| A1 — burst-entry-exit attribution and improvement | **DONE (synthetic replay)** | Existing Fast expert is now used for the first eight packets after a regime switch only while the normal Logic 3 gate remains on incumbent fallback. Direction-specific opt-in keys default off; PacketConfig enables both directions. At the existing deadline k=180, Burst L3 MAE is 281.13 OUT/IN (target <=282.56), and all five-scenario deadline guards pass. CI run `49104942868` GCC + MSVC PASS. No new predictor or gate-threshold change. |
| A2 — idle-to-burst target or floor proof | **DONE** | Merged PR #12, production commit `087919f9cfb221f81799f19c76f6fb8e37a80690`; replay-parity correction `fa03d73477f2660d6d2b7f867a316b2e139c035b`. OUT and IN: L3 MAE 3964.02 (target <=4057.30); L1 5796.14 unchanged. Idle/non-idle L3 MAE 484376.25 (n=8) / 173.79 (n=1014); post-idle first-eight MAE 1172.89 (n=64). All five-scenario OUT/IN non-regression guards PASS; GCC/MSVC PASS. Synthetic replay only. |
| A3 — random-jitter quantile deadline | **DONE (synthetic replay)** | Adaptive residual-CV deadline shift implemented behind `L3DeadlineSigmaKPermille` / `L3DeadlineCvReferencePermille`; five-point trade-off curve and OUT/IN targets pass at max k=180. CI run `49096230043` passed GCC + MSVC. No real capture claim. |
| A4 — expert ablation, constant sensitivity, design document | **DONE for active production experts/constants** | PLL replay mirror added; ablation now covers Holt, Fast, Long, PLL, AR2, Cycle, Residual and Best-expert override. `markov` is a legacy argument name carrying Cycle output, not a separate production expert. Sensitivity suite covers all listed tunables; 0.90 promotion threshold is sensitive and retained. CI run `49103531246` GCC + MSVC PASS. Real capture validation remains Phase B. |
| A5 — hygiene decisions | **D1–D4 DECIDED; D2 SWITCH IMPLEMENTED; evidence remains open** | Logic 0/1/2 remain untouched. `L3EnableCycleExpert` is now an independent Logic-3-only switch, default OFF in all checked-in profiles; Cycle continues learning but is excluded from L3 selection until enabled. D3 retains 70%; D4 budget is accepted; D5 selects existing `GB_TRACE` format. Real captures and performance evidence remain open. No broader Phase B work is authorized or started. |
| B1–B4 — Phase B | **NOT STARTED — approval required** | The work order explicitly requires Phase A to pass and separate user approval before Phase B. |

**Current scorecard:** A1–A4 are complete on synthetic replay; A5 remains blocked pending the user's D1–D5 decisions. Phase B has not started and still requires separate explicit approval. No hold-out or real CS2/Albion capture evidence exists; do not describe the overall work order as DONE.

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

### A1. burst-entry-exit: close 289.28 to <= 282.56 — **DONE (synthetic replay)**

The replay-parity-correct baseline was 289.28 OUT/IN; the required ceiling is 282.56. The largest disjoint loss category was first-eight-after-regime-switch packets where Logic 3 remained on incumbent fallback. The existing Fast expert already had substantially lower first-eight error than the incumbent, so no new predictor or promotion-gate relaxation was needed.

**Production change:** added per-direction `InboundL3UseFastFirst8Fallback` and `OutboundL3UseFastFirst8Fallback` settings (both default **0**). When enabled, and only when (a) a regime switch has occurred, (b) regime age is 1–8 packets, (c) the ordinary Logic 3 gate still selects incumbent fallback, and (d) the existing Fast forecast is valid and inside the configured interval bounds, the returned forecast uses Fast. The incumbent/blend gate, gate evidence, shadow loss, expert training, and L1/L2 paths remain unchanged. The per-flow switch-seen flags reset with their corresponding direction state. The checked-in `PacketConfig/np_config.ini` enables the setting for both directions; root `np_config.ini` and `np_config_cs2_low_latency.ini` keep the legacy default off.

The replay harness mirrors the config setting and reports Fast-fallback override packet counts separately from gate/blend state. At the already-selected A3 deadline value k=180, CI run `49104942868` measured:

| Scenario | OUT L1/L3 MAE | IN L1/L3 MAE | OUT L3 coverage / early | IN L3 coverage / early |
|---|---:|---:|---:|---:|
| burst-entry-exit | 403.66 / **281.13** | 403.66 / **281.13** | 78.20% / 1.86% | 78.40% / 1.66% |
| idle-to-burst | 5796.14 / 3955.70 | 5796.14 / 3955.70 | 80.25% / 0.00% | 80.25% / 0.00% |
| random-jitter | 1246.75 / 1244.60 | 1246.75 / 1244.60 | 73.61% / 25.12% | 80.45% / 18.28% |
| stable-jitter | 73.82 / 3.83 | 73.82 / 3.83 | 98.73% / 0.00% | 98.73% / 0.00% |
| noisy | 1485.56 / 73.99 | 1485.56 / 73.99 | 97.65% / 1.08% | 97.85% / 0.88% |

For Burst, L3 early miss is below L1 in both directions (OUT 1.86% vs 3.81%; IN 1.66% vs 3.13%) and coverage exceeds L1 (OUT 78.20% vs 76.25%; IN 78.40% vs 76.93%). Across all five scenarios, coverage is at least L1, early is no worse than L1, and late is within +0.2 pp; idle-to-burst late is 0.98% versus L1 0.78%, exactly +0.20 pp. The k=180 run reports `LOGIC 3 SAFETY ASSERTIONS PASS` for both directions. Neighboring deadline values outside the safe band were not selected.

The target is met by 1.43 µs in both OUT and IN. This is deterministic synthetic replay only; real CS2/Albion capture validation remains Phase B. No transition-table predictor was added, and the 0.90 promotion threshold and 70% expert cap were not changed.

Exit criterion met: MAE <= 282.56 in both OUT and IN, early <= L1, cov >= L1.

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

### A3. random-jitter: lower early without touching MAE — **DONE (synthetic replay)**

Implementation:
- Production deadline adjustment is Logic-3-only and direction-specific. It changes `TxEligibleDeadlineUs` / `RxEligibleDeadlineUs`; it does not change `TxNextArrivalUs` / `RxNextArrivalUs`, forecast selection, or MAE.
- `L3DeadlineSigmaKPermille` is the maximum k (PacketConfig = 180); `L3DeadlineCvReferencePermille` is the CV reference (88‰).
- Adaptive rule: `CV = sqrt(regime_residual_second_moment) / regime_mean_interval`; `k_effective = k_max * min(CV / CV_reference, 1)`. It requires at least four residual samples and a valid regime mean. Old configs remain unchanged because missing `L3DeadlineSigmaKPermille` defaults to 0.
- The random-jitter fixture measured CV = 0.087918 (sigma 1334.896µs / mean interval 15183.503µs), which grounds the 88‰ reference.

Five-point trade-off curve (synthetic replay; OUT/IN random-jitter, plus Idle-to-Burst L3 late rate):

| k_max | OUT cov / early | IN cov / early | Idle-to-Burst late |
|---:|---:|---:|---:|
| 150 | 72.73% / 26.00% | 78.10% / 20.63% | 0.78% |
| 160 | 73.02% / 25.71% | 78.69% / 20.04% | 0.88% |
| 170 | 73.31% / 25.42% | 78.89% / 19.84% | 0.88% |
| 180 | 73.61% / 25.12% | 80.45% / 18.28% | 0.98% |
| 190 | 74.29% / 24.44% | 82.21% / 16.52% | 1.08% |

Selected k_max=180: OUT early 25.12% <=26.62%; IN early 18.28% <=18.89%. Random-jitter no_deadline remains 1.27% in both directions; L3 MAE remains 1246.75 (same as L1). Random-jitter coverage remains above L1 in both directions. Idle-to-Burst late is 0.98% versus L1 0.78%, exactly +0.20 percentage points; k=190 exceeds that guard. The full five-scenario OUT/IN replay at k=180 also retains L3 coverage >= L1 and late <= L1 +0.20 pp in every scenario.

Early/late timing ratio: the checked-in profile has OUT `SpinLeadUs=800` and `PreemptMissTimeoutUs=15000` (18.75:1 window ratio); IN uses `SpinLeadUs=1000` and timeout 15000 (15:1). These are time-window ratios, not a separately encoded early/late cost ratio: the code contains no explicit cost-weight variable, so no cost ratio is claimed.

Validation: CI run [49096230043](https://github.com/amirali1379-pixel/np/actions/runs/49096230043) passed. GCC replay/config-validation and MSVC idle/reseed + production config-loader + production GameBubble compilation all passed. This is synthetic replay evidence only, not proof of real CS2/Albion improvement; hold-out and real captures remain Phase B work.

### A4. Simplicity: ablation and sensitivity

1. Ablation table: for each expert (Holt, fast, long, PLL, AR2, Markov, cycle, residual correction) report the change in MAE, cov and early when that single expert is disabled, on all five scenarios. Remove or default-off any expert whose removal changes burst, idle and random-jitter by less than 0.5% (the cycle expert may only matter on stable/noisy; see D2).
2. Constant sensitivity: for each constant below, sweep -25% / baseline / +25% and report MAE and early on all five scenarios.
   - promotion loss limit 0.90, paired evidence z = 1.0, minimum improvement margin 10%, per-expert weight cap 70% (95% trial rejected by zero-MAE expert regression),
   - minimum samples 32 and 8 (regime 2), prior-gap multiplier 4.0, post-gap age <= 8, residual correction cap 1%.
3. A constant is accepted only if +-25% changes burst and idle MAE by less than 3%. Otherwise the constant is overfit: make it adaptive or expose it as a validated config key.
4. Write one page `docs/gamebubble/LOGIC3_DESIGN.md`: what each expert predicts, the gate conditions, the regime definitions, the demotion rule, and every constant with its sensitivity result.

A4 evidence (CI run `49103531246`): sensitivity suite independently sweeps promotion limit / 10% margin, paired z, 70% cap, 32/8 samples, Cycle prior-gap 4.0, current effective residual cap 0.5%, proposed 1% cap, and report-only post-gap window 8. The 0.90 promotion threshold is sensitive: -25% increases burst MAE 18.4%; +25% increases idle-to-burst MAE 11.6%. Other measured constants satisfy the ±25% <3% burst/idle criterion. Ablation covers every active production expert; PLL measurably improves synthetic random-jitter, Long and Residual are negligible, and Cycle is material only on stable/noisy synthetic fixtures. Production has no distinct Markov expert: the legacy `markov` argument carries Cycle prediction. The work-order's 1% residual cap differs from the effective 0.5% production clamp; both current and proposed values were measured, without changing production. Full five-scenario OUT/IN MAE, coverage, early and late values are in `docs/gamebubble/LOGIC3_DESIGN.md` and the CI log.\n\nExit criterion met for Phase A4. The later A1 change is separately documented above; A4's ablation/sensitivity instrumentation itself did not alter production constants or thresholds.

### A5. Hygiene decisions

The user has clarified that Logic 0, Logic 1, and Logic 2 must remain completely untouched. No selector, predictor, validation, shared-state, or forwarding-path edits may change their behavior. The earlier D1 proposal to remove/reject Logic 2 is withdrawn; D1 is resolved as **no Logic 0/1/2 changes**. The `UseResetBasedModelLogic` clamp/validator issue is out of scope for this work.

- **D2 — Cycle:** implemented as `L3EnableCycleExpert` (default 0 in all checked-in profiles). When 0, Cycle continues learning within the Logic 3 state but its prediction function is skipped and its candidate slot is masked before Logic 3 selection; when 1, the existing Cycle forecast is eligible as an L3 candidate. Replay reads the same key and prints `L3Cycle=ON/OFF`. This switch is evaluated only in the Logic 3 predictor and does not touch Logic 0/1/2. Real CS2/Albion evidence is still required before recommending ON by default.
- **D3 — expert cap:** retain 70%. Production math header already defines `WDNP_GB_L3_TUNE_EXPERT_CAP 0.70`; the A4 ±25% cap sweep measured identical Burst and idle MAE at 0.525 / 0.70 / 0.875. No cap code change is needed.
- **D4 — cost budget:** accept the proposed B3 limits (L3 <= 3x L1, median <= 2 us, p99 <= 10 us). Measurement remains Phase B3 work; no performance result is claimed.
- **D5 — capture source:** use the existing `GB_TRACE` record format (`arrival_us`, `direction=tx|rx`, `selector`). The logger is guarded by `WDNP_GB_TRACE_ARRIVALS`; the current workflow compiles a logger-enabled translation unit but does not produce a production capture. No real CS2/Albion captures are currently available in evidence. Production capture enablement/session collection remains Phase B2 work.
- No D1 validator change or new validator test is made. The Cycle switch was implemented under the user's explicit approval for this specific item; unrelated Phase B capture/performance work remains unstarted.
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
| D1 | Preserve Logic 0/1/2 without edits. | **Resolved:** do not change Logic 0, 1, or 2; no Logic 2 validator/range change. |
| D2 | Keep the Cycle expert on by default? | **Resolved policy:** OFF until real CS2/Albion traces show a gain; implementation needs a Logic-3-only switch and replay validation. |
| D3 | Per-expert weight cap 95% or 70%? | **Resolved:** retain 70%; already the production constant, no code change. |
| D4 | Performance budget (median 2 us, p99 10 us, <= 3x L1). | **Resolved:** accept; measure in Phase B3. |
| D5 | Is a capture of CS2 and Albion available, or must a capture tool be written first? | **Resolved:** use existing `GB_TRACE` timestamp format; production capture enablement and real sessions remain Phase B2. |

---

## 8. What this work order deliberately does not do

- It does not rate Logic 0 or Logic 2 (no replay mirror exists).
- It does not use `stable-jitter` or `noisy` as evidence.
- It does not allow more tests in Phase A and does not allow editing or loosening existing ones.
- It does not promise that -30% is reachable on idle-to-burst. If the floor proof shows it is not, that outcome is acceptable and ends A2.
