# WORK ORDER: Logic 2 — "Unrestricted Union" rewrite (IN and OUT)

Repo: `amirali1379-pixel/np`, branch `feat/gamebubble-hybrid-logic3`, start commit `e8350bb`.
Files in scope: `np-c/windivert_np_gamebubble.c`, `np-c/windivert_np_gamebubble.h`,
`include/np/windivert_np_gamebubble_math.h`, `np-c/windivert_np_config.c/.h`,
`tests/gamebubble_logic3_replay_test.c`, `tests/gamebubble_config_validation_test.c`,
`docs/gamebubble/`.

Read first: `logic3_to_10_work_order.md` (its Global Rules apply here unless this file overrides them).

---

## 1. Goal (owner's intent, do not reinterpret)

Logic 2 must be **completely replaced**, for **both IN (RX) and OUT (TX)**.

New Logic 2 = the **union of every GameBubble prediction technique**: the legacy
(Logic 0 / `Pre64641ad`) techniques, the reset-based (Logic 1 / `Post64641ad`)
techniques, and the Logic 3 contextual techniques — **with none of the restrictions**
that Logic 3 added to reduce noise (promotion gate, incumbent latch, share cap, etc.).

Rationale: Logic 3 was built to be clean and noise-safe. Logic 2's purpose is the
opposite: raw predictive power, every technique allowed to speak, no gate that
silences a technique because it might be noisy.

"No restrictions" means **no noise-reduction / quality gating added by Logic 2**.
It does **not** mean removing correctness guards (see section 5, "Kept guards").

---

## 2. Verified current state (from the code at `e8350bb`)

### 2.1 What Logic 2 is today
- Dispatch: `WdnpGameBubbleOnPacket()` sends every non-zero selector to
  `WdnpGameBubbleOnPacketPost64641ad()`; selector 0 goes to `Pre64641ad`.
- Selector 2 has **no predictor of its own**. It is the Logic 1 body plus one OUT-only gate:
  - `Post64641ad` (the `OutboundUseResetBasedModelLogic == 2u` block, ~lines 3072–3084) computes
    `tx_prediction_event` (qualified burst or change-point).
  - `npgb_update_flow_schedule_locked(..., prediction_allowed, ...)` is called (~lines 4012–4015) with
    `dir != 0 || OutboundUseResetBasedModelLogic != 2u || tx_prediction_event`,
    so OUT only publishes a deadline on such events.
  - IN selector 2 is just an alias of Logic 1.
- A/B counters exist only for selectors 1 and 3 (`TxAB[2]/RxAB[2]`, index `model_logic == 3 ? 1 : 0`).
- Config loader clamps selector > 3 to 3 (`windivert_np_config.c` ~2751–2754); comments in
  `windivert_np_config.h` ~938–939 describe 2 as alias / burst-only.
- The replay harness compares only selectors 1 and 3. "Logic 2 has no code path" there.
- `model_logic == 3u` appears 26 times in `windivert_np_gamebubble.c`; every one must be
  reviewed (section 6, Step 0).

### 2.2 Technique inventory (what exists in the code)
Shared predictor base (L0 and L1 both run it):
- Holt level+trend (`npgb_holt`, alpha/beta/variance-alpha up to 1.5)
- Fast EWMA with alpha floor (`WdnpGameBubbleFastStep`)
- Error-weighted Holt/Fast blend with calibration hit-rates (`WdnpGameBubbleHoltFastWeights`, `WeightedBlend`, `HoltFastFallback`)
- Long-timescale EWMA (`EnableLongTimescalePrediction`, share capped by `MaxModelSharePermille`)
- Phase-locked loop (`npgb_phase_pll_update`, `EnablePhaseLockedPrediction`)
- Bayesian ensemble (`npgb_bayes_*`, `EnableBayesianEnsemble`)
- Best-of-ensemble (`npgb_best_of_recent`, `EnableBestOfEnsemble`)
- Robust MAD clipping of Holt/Fast inputs (`npgb_robust_*`, `EnableRobustStatistics`)
- AR(2) (`npgb_ar2_*`, `EnableAr2Prediction`)
- Lag-pattern correlation (`npgb_lag_pattern_*`, `EnableLagPatternCorrelation`, RX)
- Adaptive model selection (`npgb_adaptive_model_select`, `EnableAdaptiveModelSelection`)
- Change-point detection, burst tracking, stable-tick fallback/anchor, prediction-error recovery,
  Wilson/calibration confidence, ensemble disagreement guard (config-governed for all selectors)

Logic 0 only (legacy) — INCLUDED in Logic 2 as a shadow expert (see D4):
- Hard model reset on idle gap and on timestamp rollback (unless the continuity flags are set)
- Simple rebase at change point

Logic 1 additions over Logic 0:
- Rollback continuity policy (`WdnpGameBubbleHybridPreservesTimestampRollback`)
- Idle continuity / bounded idle reseed

Logic 3 only (everything keyed on `model_logic == 3u`):
- Prequential per-expert loss EWMA, global and per regime (4 regimes, 2-observation hysteresis)
- 7-slot expert mixture: Holt, Fast, Long, PLL, AR2, Cycle, incumbent (`npgb_l3_predict`, `WdnpGameBubbleL3Blend*`)
- Restrictions to REMOVE in Logic 2: 70% expert share cap (`WDNP_GB_L3_TUNE_EXPERT_CAP`), shadow-vs-incumbent
  promotion gate (`WdnpGameBubbleL3UpdateIncumbentLatch`, 16 samples / 3%, `PROMOTION_LIMIT 0.90`, paired-z),
  "fewer than 2 experts → incumbent" fallback, residual-correction 0.5% clamp and regime-2 exclusion
  (`WdnpGameBubbleL3ResidualCorrection`), regime min-sample warm-up that forces the incumbent
- Techniques to KEEP in Logic 2: regime-owned scoring, best-expert override (`L3EnableBestExpertOverride`),
  Cycle expert (`L3EnableCycleExpert`), Fast-first-8 after regime switch, idle detection at
  `interval >= IdleResetMs` with warm-start seed from the previous level (`TxL3WarmStartPending`),
  AR2 reset at idle, scoring the forecast even when the arrival is an idle gap, raw (non-clipped) Holt/Fast inputs,
  residual-sigma deadline shift (`L3DeadlineSigmaKPermille` / `L3DeadlineCvReferencePermille`),
  L3 long-timescale expert (`L3EnableLongTimescaleExpert`), confidence measured against the incumbent error

Implemented or declared, but NOT used by Logic 0, 1 or 3 in production (verified by grep at `e8350bb`):
- **Quantile offset** (`WdnpGameBubbleL3UpdateQuantileOffset` / `WdnpGameBubbleL3ApplyQuantileOffset`, state
  `TxL3QuantileOffsetUs` / `RxL3QuantileOffsetUs`, miss-direction counters). The math and per-flow state exist and
  are unit-tested, but the production path never applies it (disabled by design in Logic 3). Logic 2 includes it.
- **`L3EnableRobustStatistics`**: the key is parsed and validated but is **never read** by production code, so the
  documented "L3 reuses the MAD clipper" behavior does not exist. Logic 2 implements robust-clipped Holt/Fast as
  separate candidates (see D2); do not wire this key for Logic 3.
- Counters/diagnostics only (no prediction effect): shadow/incumbent early-late tallies.

Scheduling / lead / timer / spin code (`npgb_update_flow_schedule_locked` windows, RTT-adaptive lead,
spin feedback, tail-error lead, tick) is **shared by all selectors and is out of scope**.

### 2.3 Historical techniques removed or disabled in git history — INCLUDE in Logic 2
Found by walking `git log -- np-c/windivert_np_gamebubble.c` (158 commits). They were removed or disabled from Logic 3 because
the synthetic replay showed no gain. Logic 2 has no such gate, so they come back as optional candidates/adjustments
(each behind its own mask bit, each reported in the Step 4 ablation). Recover the code from the listed commit; do not rewrite from memory.
- **Signed forecast-bias correction** per regime (EWMA of residual, alpha 0.15, applied after scoring so it stays prequential;
  helper `WdnpGameBubbleL3BiasCorrection`) — removed in `2ad2766`.
- **Idle warm-start from last qualified steady cadence** (regime-0 mean, keys `L3EnableIdleWarmStart`, `L3IdleWarmStartMinSamples`)
  and **idle fast-adapt** (alpha forced to 1.0 for `ConfidenceMinSamples` packets after an idle gap, `L3EnableIdleFastAdapt`) — reverted in `8c20ca6`.
- **Post-long-gap Holt warm candidate** (after a long gap returns to stable cadence, the Holt candidate takes the first observed interval
  for the first 8 packets) — removed in `232fa24`.
- **AR(2) force-enabled into the mixture** (the old `force_enable` path) — disabled in `7643cb6`. In Logic 2, AR2 is always an expert.
- **Quantile offset** (already listed above) — disabled in `7efb0b3`.
- **Residual-autocorrelation correction** — history shows it was disabled once (`b56b9c9`) and is active only outside regime 2 today; Logic 2 applies it everywhere.

### 2.4 Scheduling-side legacy features (stay shared, but must consume Logic 2's forecast)
Tail-error lead (`EnableOutboundTailErrorLead`), confidence lead, prediction-error recovery, stable-tick fallback/anchor, spin feedback,
adaptive window and RTT-adaptive lead are not predictors. They keep their existing config keys and apply to every selector. Step 0 must
prove they read Logic 2's **published** forecast (`TxEnsemblePredIntervalUs`/`RxEnsemblePredIntervalUs` and `*NextArrivalUs`), not the legacy shadow's.

---

## 3. Required design

### D1. One symmetric code path
- Delete the Logic-2 OUT-only special case: the `OutboundUseResetBasedModelLogic == 2u` block,
  `tx_prediction_event`, and the `prediction_allowed` expression that mentions selector 2.
  Logic 2 publishes a deadline for IN and OUT on the same rule as every other selector
  (valid forecast + the shared config-governed confidence gate). No Logic-2-specific suppression.
- IN and OUT use the same code; only direction-specific config values differ.

### D2. Every technique runs, regardless of its per-feature Enable* toggle
- When the selector for that direction is 2, treat these as enabled for UDP flows:
  Long, PLL, Bayesian, Best-of-ensemble, AR2, Lag-pattern (RX), Cycle, robust-statistics shadow,
  adaptive model selection output as a candidate, and the quantile offset (applied as a final adjustment after the mixture,
  bounded by the configured min/max interval; it must change the published forecast and deadline only for selector 2). Their per-feature `Enable*` keys keep governing
  selectors 0/1/3 exactly as today.
- Add ONE new key `L2TechniqueDisableMask` (UINT32 bitmask, default 0 = everything on) so the owner can
  switch individual techniques off for ablation. Bit list must be documented and validated by the
  fail-closed validator (`windivert_np_config_validation.h`). No other new keys.
- Robust MAD clipping must not corrupt the raw experts: feed Holt/Fast/Long/AR2 with raw intervals,
  and offer the MAD-clipped Holt/Fast as **separate additional candidates**, not replacements.

### D3. Combination = Logic 3's prequential contextual mixture, minus its restrictions
- Production call chain: `npgb_l3_predict` calls `WdnpGameBubbleL3SelectPrediction`, which in turn
  calls `WdnpGameBubbleL3Blend`, `WdnpGameBubbleL3BlendWithCap`, and
  `WdnpGameBubbleL3BestExpertOverride`. These are current production behaviors reached indirectly;
  lack of a direct call site in the .c file does not make them unused.
- Logic 2 must **not** call `WdnpGameBubbleL3SelectPrediction` because it contains the incumbent latch
  and promotion gate. Call `WdnpGameBubbleL3BlendWithCap` and
  `WdnpGameBubbleL3BestExpertOverride` directly. Pass `max_expert_share = 1.0` to the former
  for the no-cap case, and test that value explicitly.
- The expert count is currently fixed at `WDNP_GB_L3_EXPERT_COUNT = 7`. Generalize the helper count
  without changing Logic 3: Logic 3 must keep exactly its current 7 experts and bit-identical output.
  Use a separate L2 expert-state array and a separate L2 count constant. Prove L3 preservation with
  the frozen replay columns and include the explicit `max_expert_share = 1.0` no-cap test.
- Expert set grows beyond 7 slots: add candidates for Bayesian output, Lag-pattern (RX), the Pre-path
  (legacy) ensemble forecast, the Post-path ensemble forecast, best-of-ensemble output, adaptive-selector
  output, and MAD-clipped Holt/Fast.
- Weights come only from measured per-regime loss (global loss as warm-start prior) as in Logic 3.
- Publish the blend **every packet**. No incumbent latch, no promotion gate, no 70% cap, no
  "fewer than 2 experts → incumbent": with one usable independent expert, publish that expert; with none,
  publish the existing Post-path ensemble forecast. The Post-path composite is fallback-only and must not
  compete against a trained independent expert or win the best-expert override.
- Quantile offset: apply the existing helpers to the final Logic 2 forecast. It is the one technique that is implemented but
  unused today, so Step 4 must report it separately (it was disabled in Logic 3 on purpose).
- Residual-autocorrelation correction: applied in every regime including regime 2, without the 0.5% clamp,
  still bounded by the configured min/max interval.

### D4. Legacy (Logic 0) per-packet processing is INCLUDED, not excluded (owner decision)
Owner requirement: Logic 2 contains everything, including the legacy code. Therefore:
- Logic 2 runs the **legacy `Pre64641ad` per-packet model as a shadow predictor with its own separate per-flow,
  per-direction state** (new state block, e.g. `WDNP_GB_L2_LEGACY_STATE`). It must keep legacy semantics exactly:
  hard model reset on idle gap and on timestamp rollback (when the continuity flags are off), simple rebase at
  change point, legacy Bayesian/Long/PLL/robust handling.
  Its forecast enters the Logic 2 mixture as an additional expert (it also keeps its own loss history per regime).
  The shadow function is config-parametrized: the raw-config differential proof passes the same raw config to real Logic 0 and the shadow, while production Logic 2 passes `npgb_l2_make_effective_config(...)`. Thus the in-mixture shadow equals Logic 0 under the all-techniques-on effective config, not under the user's raw INI `Enable*` toggles.
- Logic 2 also runs the Post-path (Logic 1) model with continuity (idle continuity, rollback continuity, bounded idle reseed)
  and the Logic 3 idle detection with warm-start seed. These are separate experts too. The conflicting reset-vs-continuity
  behaviors therefore no longer need an exclusive choice: both run, and measured loss decides their weight.
- Do NOT refactor or modify `Pre64641ad` itself (Logic 0 must stay bit-identical). Implement the shadow legacy model as a
  new function over the separate state block, and prove equivalence: extend the replay with a selector-0 mirror and show that
  the shadow legacy forecast equals what Logic 0 publishes on the same trace (bit-identical forecasts).
- Per-packet cost must stay bounded: fixed-size state, no allocation, no extra locks beyond the existing `gb->Lock`.

**Clarification found in the code (report this to the owner in Step 0):** GameBubble never mutates or delays a packet.
`windivert_np_core.c` states the contract at the call site: "observe cadence, then pass the original packet straight through"
(no DSCP/TTL edit, queue transfer, pacing, drop). All selectors only observe arrival times and publish deadlines used by the
spin-poll code. So "legacy code that works on the packet" means the legacy per-packet observation/update path
(`Pre64641ad`). If the owner means some other legacy behavior (for example code in the older repos `fixggb` / `fix1`), GPT must
stop and ask which file and function.

### D6. Additive techniques implemented for Logic 2 (real-game effectiveness still unmeasured)
These do not exist in the repo today. Each is one extra expert (or deadline adjustment) with fixed-size state, its own mask bit,
and no scenario-generator constants. Step 0 must check each against existing code for overlap and report it before coding.
- **N1 Absolute-arrival grid regression.** Estimate period and phase from the last N arrival *timestamps* (robust fit, e.g. Theil–Sen or
  least squares) and predict the next absolute arrival. Interval predictors compare two jittery arrivals, so they carry the jitter twice;
  a grid fit carries it once and does not accumulate drift. Check overlap with the PLL expert first.
- **N2 Packet-length-conditioned cadence.** `pkt_len` reaches `WdnpGameBubbleOnPacket` but no predictor uses it. Keep a small fixed set of
  length buckets, an interval EWMA per bucket, and a bucket-transition table to predict the next bucket, then its interval.
  Rationale: servers often mix large periodic snapshots with small deltas.
- **N3 Multi-mode interval expert.** Track up to a small fixed number of interval modes online and the transitions between them; predict the
  next mode's value. More general than the Cycle expert (check overlap; Cycle currently matches synthetic generators).
- **N4 Reverse lag expert.** The existing lag-pattern expert predicts RX from TX. Add the mirror: predict TX from recent RX arrivals plus
  the learned RX→TX lag (reply-driven traffic).
- **N5 Empirical-quantile deadline.** A fixed-size per-regime residual ring buffer gives a distribution-free early-deadline offset, as an
  alternative to the sigma shift. It changes only the eligible deadline, never `*NextArrivalUs` or the forecast.
Honesty rule: N1–N5 are implemented and their execution/isolation is covered by synthetic fixtures. Their real CS2/Albion effectiveness remains unmeasured until real captures and in-game A/B testing.

### D7. `L2TechniqueDisableMask` bit table (fixed, so the validator can check it)
0 Long, 1 PLL, 2 Bayesian, 3 Best-of-ensemble, 4 AR2, 5 Lag-pattern (RX), 6 Cycle, 7 MAD-clipped Holt/Fast candidates,
8 Adaptive-selector candidate, 9 Quantile offset, 10 Legacy shadow model, 11 Bias correction, 12 Idle warm-start + fast-adapt,
13 Post-gap Holt warm candidate, 14 Residual correction, 15 Sigma deadline shift, 16 N1, 17 N2, 18 N3, 19 N4, 20 N5.
Bits above 20 are rejected by the fail-closed validator.

### D5. State and plumbing
- Introduce small predicates (e.g. `npgb_logic_uses_l3_infra(model_logic)` for 2||3 and
  `model_logic == 2u` for the removed gates) instead of widening each `== 3u` blindly.
  Every `== 3u` site gets an explicit decision in the Step 0 table.
- AB counters: extend to `[3]` (slot 0 = L1, 1 = L3, 2 = L2), update the `OnPacket` indexing and the stats
  JSON additively (existing keys and order unchanged; new keys appended).
- Config: selector value 2 valid for both directions; keep the clamp at 3 and rewrite the comments in
  `windivert_np_config.h` (2 = unrestricted union, no longer "alias" / "burst-only").
- No change to `PacketConfig/*.ini` selector values. Do not enable Logic 2 anywhere by default.

---

## 4. Scope limits

- Logic 0, 1 and 3 output must stay **bit-identical** (replay frozen-L1 assertion, plus the L3 columns
  captured at Step 0).
- No TCP support, packet drop/skip/mutation, pacing, shaping, FEC, new queue, CPU-budget feature.
- No change to scheduling/lead/timer/spin code.
- No scenario-generator constants in production code (15625, 128, 500001, 37, 7919, 301, 5001, ...).
- No edits that loosen any existing test or assertion.

## 5. Kept guards and Logic-2-only deadline policy (owner decision, 2026-12-15)

The following correctness constraints remain mandatory for every selector: NaN/Inf rejection
(`npgb_double_valid`), overflow-safe arithmetic, configured
`PredictionMinIntervalUs` / `PredictionMaxIntervalUs` bounds, per-flow/direction state isolation,
bounded per-packet cost (fixed-size arrays, no allocation), and direction enablement
(`EnableInbound` / `EnableOutbound`).

**Selector 2 deadline publication is different by owner decision:** unless mask bit 21
(`WDNP_GB_L2_DISABLE_GATE_BYPASS`) is set, Logic 2 publishes its eligible deadline whenever
its forecast is valid, inside the configured min/max bounds, and that direction is enabled.
The shared confidence min-samples, calibration confidence cap, ensemble disagreement guard,
recovery confidence cap, and minimum-confidence threshold must not suppress selector 2.

Do not add selector-2 branches to shared scheduler/helper functions. Implement the bypass in
Logic 2's dedicated scheduler path. When bit 21 is set, that dedicated path restores the shared
deadline gates for controlled A/B comparison. Spin lead, windows, and timers remain shared.
Selectors 0, 1, and 3 must retain their original implementation and behavior byte-for-byte.

## Step I — absolute production-path isolation (MUST precede deadline-gate bypass)

This is the new first implementation step. The owner supplied the following review evidence:
`git diff e8350bb HEAD -- np-c/windivert_np_gamebubble.c` reportedly contains 77 modified or
deleted lines in shared production code, including `Post64641ad`, the shared
`npgb_update_flow_schedule_locked` signature, the `Pre64641ad` call line, AB indexing, and
stats JSON format strings. The current replay mirror does not call `OnPacket`; selector 0-only
production differential is insufficient to establish selector 1/3 equivalence. Treat this as
an acceptance blocker until the production-path golden tests below pass.

### I.1 Dedicated Logic 2 production entry and scheduler
- Add `WdnpGameBubbleOnPacketLogic2`, a selector-2-only entry point containing its own copy
  of the required Post-path behavior. It may call shared pure/math primitives only where their
  semantics and state are unchanged; it must not require modifying existing shared entry points.
- Add `npgb_update_flow_schedule_l2_locked`, a Logic-2-only scheduler. Put the deadline-gate
  bypass here, not in `npgb_update_flow_schedule_locked` or any other shared scheduler.
- Add dispatch as a pure addition before the existing dispatch:
  `if (model_logic == 2u) { WdnpGameBubbleOnPacketLogic2(...); return; }`
  Preserve the old dispatch statements and call sites exactly.
- Give Logic 2 separate TX/RX AB counters and a separate Logic-2 stats JSON format string.
  Do not alter existing AB counter indexing or existing stats JSON strings/format.
- The L2 scheduler must preserve shared spin lead, windows, timers, min/max bounds, direction
  enablement, and packet semantics. The gate bypass itself is completed in Step III below;
  Step I creates the isolated scheduler boundary without changing shared scheduler behavior.

### I.2 Restore pre-existing shared code
Restore `Post64641ad`, `Pre64641ad`, `npgb_update_flow_schedule_locked`, all pre-existing
L3 math helpers, existing config lines, and existing stats format strings to byte-identical
content from `e8350bb`. The only permitted exception is explicitly documented additive
selector-2 comment text in `windivert_np_config.h`. Do not change shared signatures,
conditions, call lines, indices, formats, or behavior to accommodate selector 2.

### I.3 Additive-only diff acceptance
Run and paste raw output for:
`git diff --stat e8350bb HEAD` and `git diff --numstat e8350bb HEAD`, plus a path-scoped
diff review. Across all pre-existing files, the diff must contain additions only: no removed
or modified pre-existing lines. The only allowed exception is the selector-2 comment-only
addition in `windivert_np_config.h`, explicitly identified in the report. Any deletion or
replacement is a STOP/blocker; do not proceed to the gate bypass.

### I.4 CI shared-function byte-identity guard
Add a CI guard script that extracts each protected shared function from `e8350bb` and HEAD
and fails on any byte difference. At minimum protect:
- `WdnpGameBubbleOnPacketPost64641ad`
- `WdnpGameBubbleOnPacketPre64641ad`
- `npgb_update_flow_schedule_locked`
- all pre-existing L3 math helpers
- existing stats JSON format strings and existing AB counter/indexing code.
The script must use the pinned base commit `e8350bb`, report each protected symbol and PASS/FAIL,
and run in CI. Do not compare only the replay mirror.

### I.5 Golden production-path differential tests
Build the actual production translation unit at `e8350bb` and at the isolated HEAD using the
same link harness and equivalent compiler/build settings. Feed identical timestamp traces for
selectors 0, 1, and 3, both TX and RX, including idle gaps, timestamp rollback, bursts, and
change points. After every packet compare bit-for-bit:
- forecast;
- `TxEligibleDeadlineUs` / `RxEligibleDeadlineUs`;
- confidence;
- existing AB counters.
On any mismatch, stop and report the first selector, direction, trace, packet index, field,
baseline bits/value, and HEAD bits/value. A passing replay-mirror comparison is not a substitute.
The test must also demonstrate that selector 2 reaches only its dedicated entry/scheduler path.

### I.6 Commit and STOP
One commit for Step I only. Paste raw command output, including diff statistics, CI guard output,
and golden-test output. STOP after the commit and report. Do not begin Step II or later work
until this acceptance report is available.

## 6. Steps (stop at every STOP and report; do not continue without the owner's review)

**Step 0 — Inventory, no edits.**
The inventory in section 2.2 was built from the Pre/Post bodies, the L3 helpers and a grep for helpers/keys that production never
uses. Re-verify it independently (list every `WdnpGameBubble*` math helper and every `GameBubble.*` key, and mark each as
used-by-0 / used-by-1 / used-by-3 / unused) and add anything that was missed.
Capture the baseline: build + `./replay --config PacketConfig/np_config.ini` raw OUT and IN tables
(selectors 1 and 3) and the CS2 profile. Deliver: (a) table of all 26 `model_logic == 3u` sites with
line number, what it does, and the Logic 2 decision (share / drop / L2-specific); (b) the technique
inventory in section 2.2 corrected against the real code; (c) the list of every `Enable*` key each
technique depends on. **STOP.**

**Step 1 — Plumbing only (behavior = Logic 1).**
Remove the OUT-only gate (D1), make selector 2 symmetric, add AB slot 2, config comments, validation tests.
Logic 2 output must equal Logic 1 output bit-for-bit in the replay. Paste both tables. **STOP.**

**Step 1 — Plumbing only (behavior = Logic 1). [DONE — 2026-12-15]**
- Removed the OUT-only selector-2 gate and the `prediction_allowed` plumbing; IN/OUT now share the same confidence-gated scheduling rule.
- Added selector-2 A/B slot and appended selector-2 TX/RX telemetry without reordering existing JSON keys.
- Updated both selector comments and added validation coverage for selector 2 in both directions.
- Replay proves selector 2 matches selector 1 packet-for-packet for the five synthetic scenarios in both directions. The FNV digest includes the returned forecast, next-arrival timestamp, and eligible deadline.
- GCC workflow job: PASS. MSVC workflow job: PASS. Config validation: 41 tests PASS. Frozen L1 and L3 non-regression guard: PASS.
- First MSVC attempt caught one remaining legacy Pre-path call with the removed parameter; corrected before the passing rerun.

Raw replay output (GCC, workflow run 49451390204):
```text
PLUMBING-EQUAL OUT   noisy              L1_MAE=1485.56 L2_MAE=1485.56 L1_cov=65.00% L2_cov=65.00% L1_early=33.72% L2_early=33.72% L1_late=0.00% L2_late=0.00% forecast_hash=59ef56272e007c4f/59ef56272e007c4f
PLUMBING-EQUAL OUT   idle-to-burst      L1_MAE=5796.14 L2_MAE=5796.14 L1_cov=78.10% L2_cov=78.10% L1_early=0.00% L2_early=0.00% L1_late=0.78% L2_late=0.78% forecast_hash=b55ccc16dd5c2c3f/b55ccc16dd5c2c3f
PLUMBING-EQUAL OUT   burst-entry-exit   L1_MAE=403.66 L2_MAE=403.66 L1_cov=76.25% L2_cov=76.25% L1_early=3.81% L2_early=3.81% L1_late=0.00% L2_late=0.00% forecast_hash=a995468a36594c31/a995468a36594c31
PLUMBING-EQUAL OUT   stable-jitter      L1_MAE=73.82 L2_MAE=73.82 L1_cov=98.73% L2_cov=98.73% L1_early=0.00% L2_early=0.00% L1_late=0.00% L2_late=0.00% forecast_hash=6ed3529f8e26cde5/6ed3529f8e26cde5
PLUMBING-EQUAL OUT   random-jitter      L1_MAE=1246.75 L2_MAE=1246.75 L1_cov=60.70% L2_cov=60.70% L1_early=38.03% L2_early=38.03% L1_late=0.00% L2_late=0.00% forecast_hash=afc72ed2514f00b5/afc72ed2514f00b5
PLUMBING-EQUAL IN    noisy              L1_MAE=1485.56 L2_MAE=1485.56 L1_cov=65.88% L2_cov=65.88% L1_early=32.84% L2_early=32.84% L1_late=0.00% L2_late=0.00% forecast_hash=59ef56272e007c4f/59ef56272e007c4f
PLUMBING-EQUAL IN    idle-to-burst      L1_MAE=5796.14 L2_MAE=5796.14 L1_cov=78.10% L2_cov=78.10% L1_early=0.00% L2_early=0.00% L1_late=0.78% L2_late=0.78% forecast_hash=b55ccc16dd5c2c3f/b55ccc16dd5c2c3f
PLUMBING-EQUAL IN    burst-entry-exit   L1_MAE=403.66 L2_MAE=403.66 L1_cov=76.93% L2_cov=76.93% L1_early=3.13% L2_early=3.13% L1_late=0.00% L2_late=0.00% forecast_hash=a995468a36594c31/a995468a36594c31
PLUMBING-EQUAL IN    stable-jitter      L1_MAE=73.82 L2_MAE=73.82 L1_cov=98.73% L2_cov=98.73% L1_early=0.00% L2_early=0.00% L1_late=0.00% L2_late=0.00% forecast_hash=6ed3529f8e26cde5/6ed3529f8e26cde5
PLUMBING-EQUAL IN    random-jitter      L1_MAE=1246.75 L2_MAE=1246.75 L1_cov=71.75% L2_cov=71.75% L1_early=26.98% L2_early=26.98% L1_late=0.00% L2_late=0.00% forecast_hash=afc72ed2514f00b5/afc72ed2514f00b5
GameBubble config validation tests: PASS (41 tests)
FROZEN L1 + L3 NONREGRESSION GUARD PASS: 5 scenarios x OUT/IN
```

**Step 2a — Legacy shadow model (D4). [DONE — 2026-12-15]**

Implementation:
- Added `WDNP_GB_L2_LEGACY_STATE L2LegacyShadow` as a per-flow state block. It persists **131 scalar predictor fields plus two 18-entry robust-history arrays**. Recovery bookkeeping is excluded because it affects scheduling confidence, not the forecast.
- The state includes TX/RX arrival and burst history; Holt/Fast state and forecast errors; calibration rates; Long, Bayesian, PLL, AR(2), and Robust state; adaptive-model selection state; and the TX-to-RX lag-pattern state.
- The local per-packet scratch flow is zeroed, loaded only from those predictor fields, passed through the legacy predictor math, and projected back to those fields. Scratch-only scheduling/counter fields are discarded. There is no pointer swap, heap allocation, or new lock object.
- Selector 2 invokes the shadow after its Post path, under the existing `gb->Lock`. Selector 0 still calls `WdnpGameBubbleOnPacketPre64641ad` directly.
- The production `Pre64641ad` function is unchanged: its exact 53,160-character source slice matches the pre-shadow version at commit `83d3f9d`.

Field classification (including writes performed by helpers called from `Pre64641ad`):

| Classification | Fields | Shadow treatment |
|---|---|---|
| Predictor state | `TxLastArrivalUs`, `TxNextArrivalUs`, `TxBurstCount`, `TxLastIntervalUs`, `TxIntervalObservedAtUs`; RX equivalents for arrival/next/burst | Persist |
| Predictor state | TX/RX Holt level, trend, variance, sample count, Holt prediction; Fast level, sample count, Fast prediction; ensemble prediction | Persist |
| Predictor state | TX/RX prediction-error EWMA used by lag-pattern/AR2 blending; Holt/Fast prediction-error EWMAs and sample counts; change-point up/down counters | Persist |
| Predictor state | TX/RX Holt/Fast/ensemble calibration hit rates and sample counts | Persist |
| Predictor state | TX/RX Long level, prediction, error EWMA, and sample counts; Bayesian Holt/Fast/Long/PLL hit/trial counts | Persist |
| Predictor state | TX/RX PLL period, predicted interval, error EWMA, next-arrival timestamp, and sample counts | Persist |
| Predictor state | TX/RX AR(2) previous intervals, regression moments, prediction/error, and sample counts | Persist |
| Predictor state | TX/RX robust history arrays, count, and next index | Persist |
| Predictor state | TX/RX selected/challenger model and challenger streak; lag-pattern pair/error counts, means, moments, predicted interval, and error EWMA | Persist |
| Per-flow side effects | `LastSeenMs`; `Tx/RxEligibleDeadlineUs`; `Tx/RxArmed`; `Tx/RxConfidencePct`; `Tx/RxEffectiveWindowUs` | Exclude |
| Per-flow side effects | `Tx/RxPredErrors`, `Tx/RxPredErrSumUs`; `Tx/RxArmedHits`, `Tx/RxArmedMisses`; `Tx/RxPredErrContributionUs` and active flags | Exclude |
| Per-flow side effects | `Tx/RxRecoveryActive`, `Tx/RxRecoverySamples`; `LagEwmaUs`, `LagSamples` | Exclude; recovery/lag EWMA do not feed the legacy forecast |
| GameBubble/global side effects | RTT probe/baseline fields; total packet counters; armed hit/miss counters; pre-arm/post-arm jitter; deadline caches; adaptive-window and compensation state | Exclude |
| Core telemetry side effects | TX/RX game packet/byte counters and aggregate interval/jitter EWMA, sum, sample, and max fields | Exclude |
| Side-effect operations | tail-error recording, deadline-cache recomputation, RX lead-error updates, error-contribution/compensation updates, flow scheduling, aggregate telemetry update | Not called by the shadow |

The predictor-state list above is the complete persistent field projection in `NPGB_L2_LEGACY_STATE_FIELDS`; the robust arrays are stored separately. The excluded fields remain owned by the real selector path and are not mirrored.

Production-linked differential proof (raw-config equivalence remains separate from effective-config production wiring):
- Windows/MSVC links the actual production `windivert_np_gamebubble.c` translation unit with test stubs. For the raw-config proof it drives selector 0 through `WdnpGameBubbleOnPacket` and calls the config-parametrized shadow through a test-only wrapper with the exact same raw config. A separate production-wiring test drives selector 2 and compares its stored shadow against selector 0 configured with the all-techniques-on effective config.
- Both proofs compare `Tx/RxEnsemblePredIntervalUs` bit patterns and `Tx/RxNextArrivalUs` after every packet. The failure path reports the first divergent trace, direction, packet index, timestamp, forecast bits, and next-arrival values.
- Traces: idle gaps, timestamp rollback, bursts, and change points.
- Technique modes: all enabled, then each of the 12 predictor/config techniques disabled individually.
- The raw-config selector-0 vs shadow proof remains separate from the production Logic 2 effective-config proof. New tests verify shared-toggle invariance while the legacy candidate votes in the mixture, verify the wired effective-config shadow bit-for-bit against selector 0 configured all-on, enforce one-independent-expert publication with Post as fallback-only, and report measured 19-expert per-packet cost.
- CI run: `49457731193`; GCC job and MSVC job both succeeded. The MSVC job also passed production GameBubble TU compilation and the optional UDP trace-logging compile.

Raw Windows/MSVC differential output:
```text
PASS raw-config differential mode=all-on trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=all-on trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=all-on trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=all-on trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=bayesian trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=bayesian trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=bayesian trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=bayesian trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=phase-pll trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=phase-pll trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=phase-pll trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=phase-pll trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=long-timescale trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=long-timescale trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=long-timescale trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=long-timescale trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=robust-mad trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=robust-mad trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=robust-mad trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=robust-mad trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=best-of trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=best-of trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=best-of trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=best-of trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=adaptive-model-selection trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=adaptive-model-selection trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=adaptive-model-selection trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=adaptive-model-selection trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=lag-pattern trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=lag-pattern trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=lag-pattern trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=lag-pattern trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=ar2 trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=ar2 trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=ar2 trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=ar2 trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=stable-tick trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=stable-tick trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=stable-tick trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=stable-tick trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=prediction-calibration trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=prediction-calibration trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=prediction-calibration trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=prediction-calibration trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=change-point trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=change-point trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=change-point trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=change-point trace=change-points packets=16 TX/RX bitwise
PASS production-differential mode=prediction-error-recovery trace=idle-gaps packets=16 TX/RX bitwise
PASS production-differential mode=prediction-error-recovery trace=timestamp-rollback packets=16 TX/RX bitwise
PASS production-differential mode=prediction-error-recovery trace=bursts packets=16 TX/RX bitwise
PASS production-differential mode=prediction-error-recovery trace=change-points packets=16 TX/RX bitwise
PASS: production Logic 0 vs independent Logic 2 legacy shadow; comparisons=832
```

**STOP — Step 2a is complete. Step 2/D2 was started only after explicit owner approval.**

**Step 2 — Techniques on (D2). [DONE — 2026-12-15]**

Implementation:
- Added `GameBubble.L2TechniqueDisableMask` (UINT32), default `0`; D7 bits 0..20 are fixed and documented in `np-c/windivert_np_config.h`. The fail-closed validator in `include/np/windivert_np_config_validation.h` accepts only 0..2097151 and rejects malformed, negative, or bit-21+ values. No other config key was added.
- Selector 2 receives a stack-local effective config. It forces Long, PLL, Bayesian, Best-of, AR2, RX Lag-pattern, MAD candidates, and Adaptive-selector candidate on unless their own D7 bit is set. The shared `Enable*` values still govern selectors 0/1/3 unchanged.
- The Legacy shadow function accepts an explicit config. Its independent raw-config differential test passes the same raw config to selector 0 and the shadow. Production Logic 2 passes `npgb_l2_make_effective_config(...)` to the shadow, so its in-mixture forecast matches selector 0 only when selector 0 is run with the all-techniques-on effective config; it is not expected to match selector 0 under the user's raw INI `Enable*` toggles. Bit 10 alone gates the shadow.
- Added dedicated per-direction Logic 2 state for Cycle, MAD-clipped Holt/Fast, quantile offset, and residual-sigma calibration. Bayesian, Best-of and Adaptive-selector component outputs are retained as separate Logic 2 candidates. Cycle and MAD candidates are learned on every trace by default.
- The Post-path Holt/Fast/Long/AR2 raw experts no longer consume MAD-clipped samples. The MAD-clipped Holt/Fast candidates use their own ring buffers and model state. Long and AR2 receive the raw observed interval.
- Quantile offset is applied only to selector 2's published Post-path ensemble forecast and matching `NextArrivalUs`; it is bounded by the configured min/max. When D3 adds the unrestricted union blend, move this final adjustment after that blend.
- Bit 15 applies the existing `L3DeadlineSigmaKPermille` / `L3DeadlineCvReferencePermille` residual-sigma adjustment to the eligible deadline only. It never changes the forecast or `NextArrivalUs`. The existing scheduler/lead/timer/spin implementation was not modified; the L2-only post-schedule adjustment recomputes deadline caches only when the deadline actually shifts.
- Direction-disable cleanup resets only the disabled direction's new Logic 2 state and the matching Legacy-shadow direction. Cross-direction lag history is cleared when either side is disabled.

Production checks (Windows/MSVC CI):
- Shared-toggle independence: for each of five traces, all forced shared `Enable*` toggles OFF vs ON produced identical Logic 2 production flow state (excluding the independent Legacy shadow, which intentionally follows the original config).
- Cycle and MAD-clipped Holt/Fast candidates were confirmed active in all five traces.
- Sigma-mask check: bit 15 ON shifted 11 eligible deadlines; bit 15 OFF shifted 0. Forecasts and `NextArrivalUs` remained bit-identical between the two runs.
- The production selector-0 vs independent Legacy-shadow differential remains bit-for-bit: 832 comparisons (416 TX, 416 RX), four timestamp traces, all techniques on and each of the 12 test techniques disabled individually; no divergence.
- Config validation: 46 tests passed.
- L0/L1/L3 frozen checks were not edited or loosened; Logic 3 safety assertions passed in the same CI run.
- CI run: `49460926776`; GCC and MSVC jobs both succeeded.

Selector-2 production trace table (7 scored intervals per direction per scenario; MAE in microseconds; synthetic traces, not real-game evidence):

| Scenario | Dir | MAE | Coverage | No deadline | Early | Late | Sigma-shifted |
|---|---:|---:|---:|---:|---:|---:|---:|
| noisy | OUT | 4986.22 | 14.29% | 57.14% | 28.57% | 0.00% | 3 |
| noisy | IN | 4986.22 | 14.29% | 57.14% | 28.57% | 0.00% | 3 |
| idle-to-burst | OUT | 1350740.25 | 0.00% | 100.00% | 0.00% | 0.00% | 0 |
| idle-to-burst | IN | 1350740.25 | 0.00% | 100.00% | 0.00% | 0.00% | 0 |
| burst-entry-exit | OUT | 2921.29 | 0.00% | 85.71% | 0.00% | 14.29% | 0 |
| burst-entry-exit | IN | 2921.29 | 0.00% | 85.71% | 0.00% | 14.29% | 0 |
| stable-jitter | OUT | 136.83 | 42.86% | 57.14% | 0.00% | 0.00% | 3 |
| stable-jitter | IN | 140.07 | 42.86% | 57.14% | 0.00% | 0.00% | 3 |
| random-jitter | OUT | 6301.38 | 14.29% | 57.14% | 14.29% | 14.29% | 3 |
| random-jitter | IN | 6301.38 | 14.29% | 57.14% | 14.29% | 14.29% | 3 |

Raw Windows/MSVC proof output:
```text
PASS Logic2 D7 force-enable ignores shared Enable* toggles scenario=noisy packets=16
PASS Logic2 D7 force-enable ignores shared Enable* toggles scenario=idle-to-burst packets=16
PASS Logic2 D7 force-enable ignores shared Enable* toggles scenario=burst-entry-exit packets=16
PASS Logic2 D7 force-enable ignores shared Enable* toggles scenario=stable-jitter packets=16
PASS Logic2 D7 force-enable ignores shared Enable* toggles scenario=random-jitter packets=16
PASS Logic2 bit15 shifts eligible deadline only; shifted=11 disabled=0
PASS Logic2 Cycle and MAD-clipped Holt/Fast candidates active scenario=noisy
PASS Logic2 Cycle and MAD-clipped Holt/Fast candidates active scenario=idle-to-burst
PASS Logic2 Cycle and MAD-clipped Holt/Fast candidates active scenario=burst-entry-exit
PASS Logic2 Cycle and MAD-clipped Holt/Fast candidates active scenario=stable-jitter
PASS Logic2 Cycle and MAD-clipped Holt/Fast candidates active scenario=random-jitter
L2-PRODUCTION OUT noisy packets=7 MAE=4986.22 coverage=14.29% no_deadline=57.14% early=28.57% late=0.00% sigma_shifted=3
L2-PRODUCTION IN noisy packets=7 MAE=4986.22 coverage=14.29% no_deadline=57.14% early=28.57% late=0.00% sigma_shifted=3
L2-PRODUCTION OUT idle-to-burst packets=7 MAE=1350740.25 coverage=0.00% no_deadline=100.00% early=0.00% late=0.00% sigma_shifted=0
L2-PRODUCTION IN idle-to-burst packets=7 MAE=1350740.25 coverage=0.00% no_deadline=100.00% early=0.00% late=0.00% sigma_shifted=0
L2-PRODUCTION OUT burst-entry-exit packets=7 MAE=2921.29 coverage=0.00% no_deadline=85.71% early=0.00% late=14.29% sigma_shifted=0
L2-PRODUCTION IN burst-entry-exit packets=7 MAE=2921.29 coverage=0.00% no_deadline=85.71% early=0.00% late=14.29% sigma_shifted=0
L2-PRODUCTION OUT stable-jitter packets=7 MAE=136.83 coverage=42.86% no_deadline=57.14% early=0.00% late=0.00% sigma_shifted=3
L2-PRODUCTION IN stable-jitter packets=7 MAE=140.07 coverage=42.86% no_deadline=57.14% early=0.00% late=0.00% sigma_shifted=3
L2-PRODUCTION OUT random-jitter packets=7 MAE=6301.38 coverage=14.29% no_deadline=57.14% early=14.29% late=14.29% sigma_shifted=3
L2-PRODUCTION IN random-jitter packets=7 MAE=6301.38 coverage=14.29% no_deadline=57.14% early=14.29% late=14.29% sigma_shifted=3
PASS: production Logic 0 vs independent Logic 2 legacy shadow; comparisons=832
GameBubble config validation tests: PASS (46 tests)
```

These are baseline synthetic production-path measurements, not a claimed improvement. The unrestricted union mixture and real-game validation have not been implemented.

**STOP — Step 2/D2 is complete. Do not begin Step 3/D3 until the owner reviews and authorizes the next gate.**

**Step 3 — Unrestricted mixture (D3, D4). [DONE — 2026-12-15]**

Implementation:
- Added 19 Logic 2 candidates: raw Holt, raw Fast, Long, PLL, AR(2), Cycle, Bayesian, RX lag-pattern, independent Legacy Pre shadow, Post-path ensemble, Best-of, adaptive-selector output, MAD Holt, MAD Fast, independent post-gap Holt, absolute-arrival grid regression, packet-length-conditioned cadence, multi-mode interval transitions, and TX-from-RX reverse lag.
- Added independent global and four-regime prequential loss/sample state for every expert, with regime classification/hysteresis using the existing Logic 3 semantics. The 19-slot state is separate from Logic 3's seven-slot state.
- Logic 2 calls the variable-count blend helper with `max_expert_share=1.0`; Logic 3 remains on its original seven-expert helpers and frozen replay checks.
- Post-path ensemble is fallback-only: one trained independent expert is published alone; with no trained independent expert the Post forecast is used. The best-expert override uses the L3 pairwise separation margin without an incumbent or promotion gate.
- Residual-autocorrelation correction is available in all four regimes and now honors disable-mask bit 14. Quantile offset remains after the final mixture; sigma shift remains deadline-only.
- D4 config contract: the independent raw-config differential passes identical raw config to selector 0 and the shadow; the production Logic 2 wiring passes `npgb_l2_make_effective_config(...)`. Thus the in-mixture shadow is equivalent to selector 0 under all-techniques-on effective config, not under the user's raw INI toggles.
- Added the two requested production-linked tests: shared-toggle invariance while the Legacy expert votes, and per-packet bitwise selector-0/effective-shadow equivalence. The original raw-config proof remains intact at 832 comparisons.
- Added one-at-a-time ablation measurement for D7 bits 0–20, dedicated activation fixtures for N1–N5, and a 19-expert cost measurement. No tuning or quality thresholds were added.

Raw production replay output (Windows/MSVC CI run 49464707408; 7 scored intervals per direction; synthetic traces only):
```text
L2-PRODUCTION OUT noisy packets=7 MAE=4994.70 coverage=28.57% no_deadline=57.14% early=14.29% late=0.00% sigma_shifted=3
L2-PRODUCTION IN noisy packets=7 MAE=5045.44 coverage=28.57% no_deadline=57.14% early=14.29% late=0.00% sigma_shifted=3
L2-PRODUCTION OUT idle-to-burst packets=7 MAE=1350279.38 coverage=0.00% no_deadline=100.00% early=0.00% late=0.00% sigma_shifted=0
L2-PRODUCTION IN idle-to-burst packets=7 MAE=1350279.38 coverage=0.00% no_deadline=100.00% early=0.00% late=0.00% sigma_shifted=0
L2-PRODUCTION OUT burst-entry-exit packets=7 MAE=4165.66 coverage=0.00% no_deadline=85.71% early=0.00% late=14.29% sigma_shifted=0
L2-PRODUCTION IN burst-entry-exit packets=7 MAE=4165.66 coverage=0.00% no_deadline=85.71% early=0.00% late=14.29% sigma_shifted=0
L2-PRODUCTION OUT stable-jitter packets=7 MAE=140.85 coverage=42.86% no_deadline=57.14% early=0.00% late=0.00% sigma_shifted=3
L2-PRODUCTION IN stable-jitter packets=7 MAE=142.38 coverage=42.86% no_deadline=57.14% early=0.00% late=0.00% sigma_shifted=3
L2-PRODUCTION OUT random-jitter packets=7 MAE=6332.71 coverage=14.29% no_deadline=57.14% early=14.29% late=14.29% sigma_shifted=3
L2-PRODUCTION IN random-jitter packets=7 MAE=6427.91 coverage=14.29% no_deadline=57.14% early=14.29% late=14.29% sigma_shifted=3
```

Raw D3/D4 proof and cost output:
```text
PASS Logic2 published output is Enable*-invariant with legacy expert voting scenario=noisy packets=16
PASS Logic2 published output is Enable*-invariant with legacy expert voting scenario=stable-jitter packets=16
PASS Logic2 wired legacy shadow equals selector 0 under all-techniques-on effective config scenario=idle-gaps packets=16
PASS Logic2 wired legacy shadow equals selector 0 under all-techniques-on effective config scenario=timestamp-rollback packets=16
PASS Logic2 wired legacy shadow equals selector 0 under all-techniques-on effective config scenario=bursts packets=16
PASS Logic2 wired legacy shadow equals selector 0 under all-techniques-on effective config scenario=change-points packets=16
L2-19-EXPERT-COST packets=40000 L1_ns_per_packet=825.1 L2_ns_per_packet=3692.3 delta_ns=2867.2 overhead_pct=347.52
PASS: raw-config Logic 0 vs independent legacy shadow; comparisons=832
GameBubble config validation tests: PASS (46 tests)
GameBubble Logic 3 online-expert tests: PASS
```

Latest 19-expert cost on this CI runner (run 49472001218): L1 825.1 ns/packet; L2 3692.3 ns/packet; +2867.2 ns/packet (+347.52%). This is a runner measurement, not a target-machine estimate.

**Step 4 — Ablation report. [DONE — 2026-12-15]**

- Measured each wired bit individually: 0–20. N5 is deadline-only, so its ablation is reported through deadline/coverage metrics rather than forecast MAE. Reports are deltas versus mask 0 for OUT and IN: MAE, coverage, early, and late.
- All D7 bits 0–20 are wired and independently gated. Bits 0–10 retain their existing techniques; 11–14 are historical corrections/experts; 15 is residual-sigma deadline shift; 16–19 are the four additional experts; 20 is the empirical-quantile deadline adjustment.
- Bit 11 is wired and learns six signed residual samples per direction on the short fixtures, below its eight-sample activation floor. The dedicated long-gap trace activates it; disabling it improves that synthetic MAE, so the technique is retained but its usefulness is not established. Bits 12 and 13 are wired and verified on a dedicated long-gap trace with sufficient stable cadence history. Bit 14 is wired, but the bundled traces contain only seven scored intervals per direction; the residual-correlation helper's minimum evidence is not reached, so its zero delta on these short fixtures is not evidence of no real effect.
- Bit 15 changes eligible-deadline coverage/early behavior only; it does not change MAE or the published forecast. No constants were tuned and no technique was removed based on this report.
- Bits 0–20 remain valid in the validator/mask table and are all implemented behind their own bits. No bit or feature was removed or repurposed.

Historical one-bit ablation output for original bits 0–10 (Windows/MSVC CI run 49464707408; the latest run also revalidated them):
```text
L2-ABLATION scenario=noisy bit=0 OUT dMAE=+96.42 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+102.82 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=1 OUT dMAE=+169.65 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+168.07 dCoverage=-14.29 dEarly=+14.29 dLate=+0.00
L2-ABLATION scenario=noisy bit=2 OUT dMAE=+51.01 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+56.31 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=3 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=4 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=5 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-50.74 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=6 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=7 OUT dMAE=-105.79 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-91.14 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=8 OUT dMAE=-106.79 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-96.75 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=9 OUT dMAE=-0.27 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-0.27 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=10 OUT dMAE=-44.91 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-35.48 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=14 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=noisy bit=15 OUT dMAE=+0.00 dCoverage=-14.29 dEarly=+14.29 dLate=+0.00 IN dMAE=+0.00 dCoverage=-14.29 dEarly=+14.29 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=0 OUT dMAE=-15774.18 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-15774.18 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=1 OUT dMAE=-19009.56 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-19009.56 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=2 OUT dMAE=-16068.28 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-16068.28 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=3 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=4 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=5 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=6 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=7 OUT dMAE=+3939.53 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+3939.53 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=8 OUT dMAE=-46.59 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-46.59 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=9 OUT dMAE=+67.48 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+67.48 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=10 OUT dMAE=-13738.81 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-13738.81 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=14 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=idle-to-burst bit=15 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=0 OUT dMAE=+1114.76 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+1114.76 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=1 OUT dMAE=-526.58 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-526.58 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=2 OUT dMAE=-123.41 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-123.41 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=3 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=4 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=5 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=6 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=7 OUT dMAE=+86.12 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+86.12 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=8 OUT dMAE=+342.28 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+342.28 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=9 OUT dMAE=+0.06 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.06 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=10 OUT dMAE=+126.70 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+126.70 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=14 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=burst-entry-exit bit=15 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=0 OUT dMAE=+1.74 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+1.84 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=1 OUT dMAE=+4.68 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+4.87 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=2 OUT dMAE=-6.65 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-6.50 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=3 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=4 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=5 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-1.52 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=6 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=7 OUT dMAE=-2.93 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-2.54 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=8 OUT dMAE=-1.59 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-1.08 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=9 OUT dMAE=-0.23 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-0.23 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=10 OUT dMAE=-0.34 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-0.05 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=14 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=stable-jitter bit=15 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=0 OUT dMAE=+121.13 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+125.88 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=1 OUT dMAE=+175.32 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+184.45 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=2 OUT dMAE=+34.38 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+46.29 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=3 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=4 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=5 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-95.20 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=6 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=7 OUT dMAE=-85.11 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-160.22 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=8 OUT dMAE=-31.37 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-44.53 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=9 OUT dMAE=-0.17 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=-0.17 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=10 OUT dMAE=+55.22 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+73.62 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=14 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00
L2-ABLATION scenario=random-jitter bit=15 OUT dMAE=+0.00 dCoverage=+0.00 dEarly=+0.00 dLate=+0.00 IN dMAE=+0.00 dCoverage=-14.29 dEarly=+14.29 dLate=+0.00
L2-ABLATION bit=11 signed-forecast-bias WIRED; six samples on short traces, long-gap fixture activates it
L2-ABLATION bit=12 idle-warm-start-fast-adapt WIRED; dedicated long-gap OUT/IN fixture
L2-ABLATION bit=13 post-gap-holt-warm-candidate WIRED; dedicated long-gap OUT/IN fixture
L2-ABLATION bit=16 N1-absolute-arrival-grid WIRED; 16-timestamp regression, resets at idle gaps
L2-ABLATION bit=17 N2-packet-length-cadence WIRED; four adaptive length clusters and transition table
L2-ABLATION bit=18 N3-multi-mode-interval WIRED; dedicated three-mode fixture
L2-ABLATION bit=19 N4-reverse-lag WIRED; reply-driven TX-from-RX fixture
L2-ABLATION bit=20 N5-empirical-quantile-deadline WIRED; deadline-only residual q10
```

**Step 5 — Tests and docs. [DONE — 2026-12-15]**
- Updated the selector-2 contract in `docs/gamebubble/HYBRID_MODEL_LOGIC_3.md`.
- Expanded `tests/README.md` with the production-linked Logic 2 test coverage and its limitations.
- Added `docs/gamebubble/LOGIC2_DESIGN.md` with the 19-expert design, D4 config contract, mask status, synthetic measurements, ablation status, cost and unverified items.
- GCC strict tests and MSVC production-linked regression runner passed in CI run `49464707408`.
- No Logic 0/1/3 code path or existing test threshold was changed.

## 7. Reporting rules

- Paste raw command output for every number. No number without output.
- One commit per step; the commit message contains the pasted OUT and IN summary rows.
- There is **no accuracy target** for Logic 2 (it is intentionally unrestricted); the replay is used to
  report, not to gate. Do not add Logic 2 pass/fail thresholds and do not tune constants to make Logic 2 look better.
- If something in this order contradicts the code, stop and report the contradiction instead of guessing.

## 9. Additional owner constraint — confirmed 2026-12-15

**No-removal / additive-only rule (owner clarification):**
- Nothing is to be removed from GameBubble: no existing technique, mask bit, config key,
  helper, state, selector behavior, or test coverage.
- If Logic 2 needs more freedom or behavior than a shared helper/path provides, implement
  a Logic-2-specific helper, state block, or code path. Do not weaken or repurpose the
  existing Logic 0/1/3 implementation to make Logic 2 fit.
- D7 bits 0–20 remain valid and are implemented behind their existing individual mask bits. No bit or feature may be deleted from the validator or mask table.
- All changes are additive and scoped to selector 2, except additive tests/docs/telemetry.
  Existing behavior and tests remain intact. No thresholds/assertions may be relaxed.
- If a requested technique cannot be implemented without changing a legacy selector's
  behavior, isolate it behind a Logic 2-specific implementation instead.

## 8. Owner decisions — confirmed 2026-12-15

1. **Cycle ON by default** in Logic 2 (disable-mask bit 6 is the separate ablation switch).
   Report its synthetic replay effect separately in Step 4; synthetic gains are not real-traffic evidence.
2. **Residual-sigma deadline shift ON** in Logic 2 (disable-mask bit 15), using existing
   `L3DeadlineSigmaKPermille` / `L3DeadlineCvReferencePermille` keys.
3. **SUPERSEDED: shared min-confidence gate for Logic 2.** The later owner decision in
   this work order requires selector 2 to bypass all shared deadline confidence gates by default.
   The original gates remain intact for selectors 0, 1, and 3 and are available to Logic 2 only
   through its dedicated A/B override mask bit 21.
4. **Absolute selector isolation.** Logic 0, 1, and 3 must not be affected by Logic 2 in any way.
   If a Logic-2 freedom requires changing shared code, do not add selector-2 conditions to shared
   functions; give Logic 2 a dedicated implementation. The Logic-2 dispatcher addition must be
   a pure early branch before the pre-existing dispatch.
5. **Logic 2 deadline gate bypass.** Add
   `WDNP_GB_L2_DISABLE_GATE_BYPASS` at mask bit 21. Default mask value 0 means bypass is active;
   setting bit 21 restores the shared deadline gates for A/B. Validator maximum mask is
   `0x003FFFFF`. Do not delete or repurpose bits 0–20.
6. **No deadline-gate parameter tuning.** Keep spin lead, windows, timers, configured min/max
   bounds, and all unrelated configuration unchanged. Do not tune parameters to improve replay
   results.

## 10. Additional owner clarification — complete capability union

Confirmed 2026-12-15:

- Logic 2 must consume the complete GameBubble prediction-capability set, including all Legacy/Pre64641ad techniques and all reset-based/Post64641ad techniques, without exception.
- No capability may be omitted because it appears old, overlaps another predictor, looks unhelpful on a synthetic trace, or has not yet demonstrated a replay gain. Overlap is handled by independent state and prequential scoring/combination, not by deleting or silently skipping a capability.
- The inventory must cover every predictor/helper/state path that can affect a forecast or deadline. Each item must be marked as: shared unchanged, invoked by the independent Legacy shadow, implemented as an L2-specific path, or not applicable with a concrete code-level reason. "Not useful" and "probably redundant" are not valid exclusion reasons.
- When a shared helper is not safe to enable for selector 2, add an L2-specific equivalent and keep the original helper and its selector-0/1/3 call sites intact.
- Every L2-specific technique must be independently switchable by its existing D7 mask bit where one exists, and independently testable for OUT and IN. Do not add a replacement key or remove/repurpose any existing key.
- Preserve all shared correctness guards, packet pass-through semantics, and direction isolation. Do not mutate, delay, pace, queue, drop, or reshape packets.
- Synthetic replay is for verifying execution, isolation, and reporting measured behavior; it is not grounds to remove a technique or claim real-game benefit.
- This clarification supersedes any earlier "STOP for owner review" gate for the already-approved Logic 2 capability union and additive implementation. Continue implementation and validation without waiting for another approval.

**Step 4 update — complete D7 capability union wired (CI run 49472001218).**

- Bits 11–15: signed-bias correction; idle cadence warm-start and fast adaptation; independent post-gap Holt expert; residual-autocorrelation correction; residual-sigma deadline shift.
- Bits 16–19 add four independent experts: 16-timestamp absolute-arrival least-squares grid, four adaptive packet-length clusters with per-bucket cadence/transition counts, four interval modes with transition prediction, and TX-from-RX reverse-lag prediction.
- Bit 20 is not an expert: a 32-sample per-regime residual ring computes the lower 10th-percentile early-deadline offset. It changes only eligible deadlines, never the forecast or NextArrivalUs.
- Bit 11 uses per-regime signed residual EWMA, confidence shrinkage, 25% correction cap, and configured min/max clamp. Short traces learn six samples per direction (below the eight-sample activation floor); the longer idle-gap fixture activates the correction.
- Bit 12 uses an L2-only stable-cadence mean. After eight qualified stable samples, idle-gap reseed uses that mean; the first ConfidenceMinSamples post-gap intervals use alpha=1 for Holt/Fast adaptation.
- Bit 13 is the 15th expert, with its own Holt state. It activates after a qualified stable return when the gap mean exceeds four times the stable mean. Its first eight stable intervals use the latest observed interval before transitioning to its own Holt forecast.
- Dedicated long-gap test verifies OUT/IN warm-start, fast-adapt, post-gap expert evidence of 1/3/9 per direction. With bits 12 and 13 disabled, the corresponding state and counters remain zero.
- N1 resets its timestamp window at idle gaps and is independently gated. N2 skips transition learning across idle gaps. N3, N4, and N5 each have dedicated fixtures and independent mask-disable checks.
- Synthetic ablation deltas (disabled bit minus all-on baseline; positive MAE means the technique helped that fixture): bit 11 long-gap OUT -15293.84 us / IN -14799.49 us; bit 12 OUT +153731.89 / IN +141102.22; bit 13 OUT +25032.99 / IN +8731.32; bit 16 multi-mode OUT +301.08 / IN +310.32; bit 17 packet-length OUT +0.01 / IN +0.01; bit 18 multi-mode OUT -145.65 / IN -145.51; bit 19 reverse-lag OUT +1.55 / IN +0.00. Negative or near-zero results are retained; the owner explicitly prohibited exclusions based on replay gains.
- Bit 20 deadline-only test: 66 eligible-deadline shifts with the feature ON, zero with it OFF; forecast and NextArrivalUs stayed bit-identical. Ablation changed coverage by +22.45 points OUT / +26.53 IN and late misses by -22.45 / -26.53; MAE unchanged.
- Latest 19-expert cost: L1 825.1 ns/packet, L2 3692.3 ns/packet, delta 2867.2 ns/packet, overhead 347.52% on this CI runner. This is a measured runner cost, not a target-machine estimate.
- GCC and MSVC CI passed; config validation 46 tests; 832 Legacy-shadow comparisons; Logic 3 online-expert and frozen L1/L3 checks passed. No existing test threshold was changed. All results remain synthetic, not real-game evidence.


## Follow-up — preserve Best-of availability when component experts are disabled (2026-12-15)

Capability-union audit found that the Post-path Best-of candidate in selector 2 was still guarded by both `do_long` and `do_pll`. That made the Best-of capability disappear when either Long or PLL was individually disabled, even though Holt/Fast remained available and D7 bit 3 was still enabled.

- Added an L2-only variable-availability Best-of helper. It scores all trained, valid members of Holt/Fast/Long/PLL; unavailable or disabled members are skipped. One available member remains publishable; multiple members retain the existing 70/30 best-vs-others combination.
- Selector 2 now invokes this helper regardless of Long/PLL mask state, while selectors 0/1/3 retain the original four-member helper and its original guard.
- Added a production-linked TX/RX regression for Long-off, PLL-off, both-off, and Best-of-off. The first three must keep the Best-of candidate active; bit 3 must still disable it.
- No shared helper, selector behavior, mask bit, config key, or test threshold is removed or weakened.
- Follow-up CI run 49476549751: GCC PASS; MSVC production-linked regression PASS. Raw output: `PASS Logic2 Best-of independent case=long-off TX=active RX=active`, `... pll-off ...`, `... long-and-pll-off ...`, `... best-of-off TX=off RX=off`; Legacy-shadow proof remained `comparisons=832`. The new Best-of independence regression passed for both directions.

- First follow-up CI run 49476370088: GCC passed; MSVC caught a test-only reference to the production file's private `npgb_double_valid` helper. Replaced that reference with explicit positive/configured-range checks in the test. The production fix itself compiled in that job; rerun required for final validation.


## Follow-up — Logic 2 trained-flow idle detection and AR(2) idle reset (2026-12-15)

A selector audit found two Logic 3 contextual behaviors that were not yet mirrored by selector 2:
- The additional trained-flow idle rule (`samples >= PredictionErrorMinSamples && observed interval >= IdleResetMs`) was selector-3-only. It catches an idle transition even when the old predicted deadline has not yet exceeded its grace window.
- AR(2) was explicitly reset on an idle gap only for selector 3; selector 2 instead fed the gap interval into AR(2).

Added L2-only idle classification in both TX and RX and included selector 2 in the idle AR(2) reset branch. The original selector-3 conditions and helper behavior are unchanged. Added a production-linked TX/RX regression that deliberately keeps the observed interval within the old deadline grace window, then checks idle warm-start/gap evidence and AR(2) reset. CI run 49478171973 passed: GCC PASS; MSVC production-linked regression PASS. Raw output: `PASS Logic2 deadline-grace idle OUT warm/gap/AR2=1/1/0 IN=1/1/0`; Best-of independence still passed; Legacy shadow remained `comparisons=832`.


## Audit disposition — remaining Logic 3 contextual branches (2026-12-15)

The post-fix review of the selector-3-only branches found two additional items already covered by selector 2's architecture, not omissions:
- **Fast-first-eight fallback:** the Logic 3 A1 override only substitutes Fast while the incumbent latch is active after a regime switch. Logic 2 has no incumbent latch by design; its Fast predictor is instead an always-present independent expert (slot 1) in every mixture. The underlying Fast capability is therefore available continuously, and the incumbent-only fallback trigger has no corresponding state in Logic 2.
- **Confidence against incumbent error:** Logic 2's `NextArrivalUs` is built from the final published union forecast. At the next packet, the shared error calculation `abs(now - NextArrivalUs)` is algebraically `abs(observed_interval - prior_union_forecast)`; it already measures the final Logic 2 forecast error. Logic 3 needs its explicit incumbent-error override because its scheduled deadline follows the incumbent while its shadow mixture is separate. No extra L2 confidence path is needed, and the shared min-confidence gate remains unchanged.

The 45 inline math helpers were cross-checked against production C and replay tests. L2 directly calls the variable-count blend and best-expert override; L3's fixed-seven helpers remain composed through `WdnpGameBubbleL3SelectPrediction`. Test-only helpers remain test-only; no additional forecast/deadline capability gap was found in this pass.


## Follow-up — make the approved Logic 2 sigma shift genuinely ON by default (2026-12-15)

The config defaults set `L3DeadlineSigmaKPermille=0`, which silently disabled the selector-2 sigma deadline adjustment even though D7 bit 15 was clear and the owner approved it ON by default. The Logic 2 private effective config now supplies K=180 and CV reference=88 only when those values are zero; explicit nonzero user values are preserved. Bit 15 remains the independent OFF switch. Selector 0/1/3 config and behavior are unchanged.

The production-linked sigma regression tests the zero-K default, explicit K=360 preservation, bit-15 disable, and that forecasts/NextArrivalUs are unchanged. CI run 49479675952 passed: GCC PASS; MSVC production-linked regression PASS. Raw output: `PASS Logic2 sigma defaults K=180 CV=88; explicit K=360 preserved; shifted=11/18 custom=11/40 disabled=0`. Best-of, deadline-grace idle, and 832 Legacy-shadow comparisons also passed.

- First CI run 49479475497: GCC passed; MSVC reached the production-linked runner and exposed a test-isolation issue: the N5 deadline test counted the newly default-enabled sigma shift as an N5 shift. Updated that test to disable bit 15 in both arms while toggling bit 20, so it isolates the empirical-quantile deadline adjustment. Rerun required.

- CI follow-up: run 49479475497 passed GCC but exposed the N5 isolation issue; the test was corrected to disable bit 15 in both N5 comparison arms. Rerun 49479675952 passed GCC and MSVC.

## Follow-up — preserve shared scheduling toggles in Logic 2 (2026-12-15)

The effective-config audit found that Logic 2 was forcing `EnablePredictionErrorRecovery` and `EnableStableTickFallback` to TRUE. Section 2.4 classifies both as shared scheduling/recovery features, not predictor experts: they must retain the caller's existing configuration and consume Logic 2's published forecast when enabled. Removed those two overrides from the Logic 2 private effective config. Predictor toggles listed by D2 remain force-enabled unless their own D7 mask bit disables them; selectors 0/1/3 are unchanged.

Added a production-linked test hook and regression covering both OFF and ON caller settings for recovery/stable-tick while verifying an unmasked predictor (Bayesian) is still force-enabled. The shared-toggle force-enable comparison now covers predictor toggles only. CI run 49481236761 passed both GCC and MSVC jobs, including the production-linked regression script.


## Follow-up — reset the complete Logic 2 direction state on runtime disable (2026-12-15)

A lifecycle audit found that the inbound/outbound runtime-disable handlers reset the independent Legacy shadow and several L2 subsystems, but did not call the existing comprehensive `npgb_l2_union_reset`. Consequently, union expert evidence and N1–N5 learning state could survive a direction being disabled and later re-enabled.

- Added the comprehensive direction-local union reset to both runtime-disable handlers.
- The reset clears that direction's expert forecasts/losses, regime state, bias, idle/post-gap state, N1 grid, N2 length clusters, N3 modes, N4 reverse-lag ownership, and N5 empirical residual state.
- The opposite direction remains intact. RX reset also invalidates TX reverse-lag state because that predictor depends on RX timestamps; TX reset does not erase RX-owned state.
- Added a production-linked regression covering OUT and IN reset isolation and representative state from the legacy expert union and N1–N5.
- This is a reset-lifecycle correction only; no predictor, config key, mask bit, selector behavior, or existing test threshold was removed or changed.


## Follow-up — complete direction-local Logic 2 reset (2026-12-15)

The runtime disable handlers now call one shared npgb_l2_reset_direction_state routine instead of maintaining separate partial reset lists. It clears, for the disabled direction:

- the independent Logic 0 Legacy-shadow predictor state;
- all 19-expert global and per-regime loss/sample histories, forecasts, regime state, and residual-autocorrelation state;
- N1–N4 state, idle/warm-start and post-gap Holt state, Cycle, MAD-clipped Holt/Fast, and residual/bias pending state;
- Bayesian/Best-of/Adaptive candidate outputs and N5 quantile offset/rates/pending forecasts.

The opposite direction is preserved. RX reset also clears TX's reverse-lag learner because its observations depend on RX timestamps. The production-linked reset regression now exercises both directions and verifies Legacy, union, MAD, Cycle, quantile, and cross-direction isolation.

Validation: CI run 49487006914 passed both GCC portable math tests and the MSVC GameBubble regression job. The MSVC run includes the production translation-unit compile and Logic 2 direction-reset regression.


## Follow-up — active-path capability audit (2026-12-15)

Re-traced the actual dispatcher and the complete Post64641ad execution path for selector 2. The earlier Union implementation is reachable in production: both TX and RX Post-path prediction blocks call npgb_l2_union_predict, and both directions execute their own expert scoring, regime/historical updates, MAD shadow, Cycle, N1/N2/N3/N4, residual/bias, and quantile learning before publishing the union forecast.

- Selector 2 receives the stack-local effective config before entering Post64641ad. Long, PLL, Bayesian, Best-of, AR2, RX lag-pattern, MAD candidates, Adaptive output, calibration, change-point detection, and Wilson calibration are force-enabled unless their dedicated D7 mask bit applies.
- The Legacy Pre shadow runs after the active Post update under the existing flow lock, unless D7 bit 10 is set. Its independent forecast is retained as slot 8 for the next union prediction.
- The 19 union slots map to raw Holt/Fast/Long/PLL/AR2, Cycle, Bayesian, RX lag, Legacy Pre, Post composite fallback, Best-of, Adaptive, MAD Holt/Fast, post-gap Holt, and N1–N4. The Post composite is fallback-only.
- The final union forecast is published to EnsemblePredIntervalUs and NextArrivalUs. Shared calibration, recovery, tail-error lead, and confidence scheduling consume that published forecast. N5 and sigma shift only eligible deadlines; the separate bit-9 quantile offset is applied after the union to the forecast/deadline pair.
- Shared recovery and stable-tick fallback remain governed by the caller's config; they were not force-enabled as predictor experts. No changes were made to Logic 0, 1, or 3 packet-prediction paths in this audit.

This pass found no additional missing Union call site or D7 expert path. The direction-reset correction is validated by MSVC and GCC CI run 49487006914. Synthetic replay evidence remains distinct from real-game A/B validation.


## New owner decision — absolute Logic 0/1/3 isolation and staged continuation (2026-12-15)

This decision supersedes any conflicting earlier instruction in this file, including the
previous statement that Logic 2 retains the shared min-confidence/deadline gates.

- **Absolute isolation:** Logic 0, 1, and 3 must remain unaffected by Logic 2 in any way.
  Shared functions are not to receive selector-2 conditionals. Any required Logic-2 behavior
  must live in dedicated Logic-2 entry points/helpers/scheduler and dedicated telemetry.
- **Mandatory order:** Step I isolation first; only after its acceptance and STOP report may
  implementation continue to the wiring audit, dedicated-scheduler gate bypass, replay reason
  breakdown, and evidence-minimum ablation.
- **Next steps after Step I:** (II) complete wiring audit table for bits 11–13 and N1–N5,
  verify each independent mask/test and publish measured ablation values; (III) implement the
  bit-21 gate bypass only in `npgb_update_flow_schedule_l2_locked`, update the validator to
  `0x003FFFFF`, and test default bypass-on plus bit-21 bypass-off; (IV) run production-linked
  Logic-2 replay with bypass before/after and report per-scenario no-deadline-reason breakdown,
  separating confidence-gate suppression from genuine invalid/warm-up/bounds/direction causes;
  (V) compare `WdnpGameBubbleL3BlendWithCapN` evidence minimum 3 versus 1 as an ablation only.
  Do not change the production threshold from 3 without a separate explicit owner approval.
- **N5 versus sigma:** explicitly trace both transforms from their source values through the
  dedicated L2 scheduler and determine whether they modify the same deadline serially, in what
  order, and whether both shifts accumulate (double-shift). Add a production-linked test that
  isolates N5 with sigma disabled, sigma with N5 disabled, and both enabled. Report exact
  forecast/deadline values and shift deltas; do not infer from comments alone.
- **Evidence/reporting:** each newly wired or verified technique must have its own unit test
  and appear in the ablation report with measured numeric results. No `NOT MEASURED` entries
  may remain in the final report. No parameter tuning is allowed to improve results.
- **Commit discipline:** one commit per step, raw pasted output, and STOP after every step.
  Never proceed to the next step in the same execution cycle without presenting the prior
  step's commit, tests, and evidence.


## Step I completion record — DONE (2026-12-15)

- [x] Selector 2 enters the dedicated WdnpGameBubbleOnPacketLogic2 entry and returns before the legacy shared dispatcher.
- [x] Logic 2 has a dedicated npgb_update_flow_schedule_l2_locked and dedicated Post path in np-c/windivert_np_gamebubble_logic2.inc; no selector-2 branch was added to the shared scheduler.
- [x] The shared WdnpGameBubbleOnPacketPost64641ad, WdnpGameBubbleOnPacketPre64641ad, and npgb_update_flow_schedule_locked are byte-identical to baseline e8350bb.
- [x] All 25 pre-existing Logic 3 inline math helpers are byte-identical to baseline.
- [x] Selector 0/1/3 legacy WdnpGameBubbleOnPacket body is byte-identical after removing the additive selector-2 early-return block.
- [x] Existing selector 1/3 A/B storage remains TxAB[2] / RxAB[2]; Logic 2 uses separate TxL2AB / RxL2AB storage and a separate JSON suffix. The original shared stats format string is byte-identical.
- [x] The original configuration, validation, replay-test, and Logic 3 documentation lines are preserved; the additive-only diff guard reports zero deleted lines.
- [x] Production-linked golden differential compares baseline e8350bb against HEAD after every packet for selectors 0/1/3, TX/RX, and four traces (idle gaps, timestamp rollback, bursts, change points). Forecast bits, next-arrival, eligible deadline, confidence, and every existing A/B counter field match bit-for-bit.
- [x] Existing Logic 2 production regressions pass: dedicated selector-2 dispatch, separate JSON telemetry, and 832 raw-config Logic 0 versus independent legacy-shadow comparisons.

### Raw acceptance evidence

CI run 49520360287 — both MSVC regressions and GCC portable tests passed.

git diff --stat:
~~~text
20 files changed, 7267 insertions(+)
~~~

git diff --numstat (insertions, deletions):
~~~text
11    0    .github/workflows/gamebubble-l3-tests.yml
165   0    docs/gamebubble/LOGIC2_DESIGN.md
7     0    include/np/windivert_np_config_validation.h
154   0    include/np/windivert_np_gamebubble_math.h
906   0    logic2_unrestricted_union_work_order.md
2     0    np-c/windivert_np_config.c
24    0    np-c/windivert_np_config.h
920   0    np-c/windivert_np_gamebubble.c
239   0    np-c/windivert_np_gamebubble.h
2670  0    np-c/windivert_np_gamebubble_logic2.inc
5     0    np_config I Using  This Confige.ini
31    0    tests/README.md
123   0    tests/check_gamebubble_logic2_isolation.py
15    0    tests/gamebubble_config_validation_test.c
340   0    tests/gamebubble_logic2_isolation_golden_probe.c
53    0    tests/gamebubble_logic3_online_expert_test.c
33    0    tests/gamebubble_logic3_replay_test.c
1447  0    tests/gamebubble_production_link_probe.c
39    0    tests/run_gamebubble_idle_reseed_tests.ps1
83    0    tests/run_gamebubble_logic2_isolation_golden.ps1
~~~

Protected-path diff review is additions-only: GameBubble production C +920, GameBubble header +239, config C +2, config header +24, Logic 3 math header +154, config validation +7, Logic 3 replay test +33. The isolation guard reports:
- PASS protected shared functions: Post, Pre, scheduler; L3 math helpers=25
- PASS selector 1/3 legacy dispatch and AB indexing preserved; original stats format string unchanged
- PASS Logic 2 has dedicated Post/scheduler, counters and JSON telemetry

Production-path golden result:
PASS production-path golden: selectors 0/1/3, TX/RX, idle-gaps/rollback/bursts/change-points; bitwise forecasts, deadlines, confidence and A/B counters.

STOP after Step I. Step II has not started. No bit-21 bypass, wiring-audit changes, N5/sigma changes, or evidence-minimum changes are included in this step.


## Step II — wiring audit and independent mask verification (2026-12-15)

**Status: implementation and audit complete; CI validation runs on the Step-II commit.** This step does not change production behavior.

| Capability | Mask bit | Production path / state | TX/RX test and disable proof | Recorded synthetic ablation (disabled minus all-on) |
|---|---:|---|---|---|
| Signed forecast-bias correction | 11 | Per-regime residual EWMA; applies after scoring; 8-sample activation floor | Long-gap fixture measures both directions; disabled-mask now additionally asserts both bias-sample arrays remain zero | Long-gap MAE: OUT -15293.84 us; IN -14799.49 us |
| Idle warm-start + fast-adapt | 12 | L2-only stable cadence mean; post-gap alpha=1 adaptation | Dedicated long-gap TX/RX test verifies warm-start and fast-adapt evidence; disabled state/counters stay zero | Long-gap MAE: OUT +153731.89 us; IN +141102.22 us |
| Post-gap Holt warm candidate | 13 | Independent expert slot 14 | Same long-gap test verifies expert samples and disabled-state zero for TX/RX | Long-gap MAE: OUT +25032.99 us; IN +8731.32 us |
| N1 absolute-arrival grid | 16 | 16-timestamp least-squares grid, idle-reset | Five-scenario ablation checks TX/RX training and zero grid state/expert samples when disabled | Multi-mode fixture MAE: OUT +301.08 us; IN +310.32 us |
| N2 packet-length cadence | 17 | Four packet-length clusters with per-bucket cadence/transition counts | Alternating-length fixture verifies multiple buckets and TX/RX expert samples; disabled state/expert samples must stay zero | Packet-length fixture MAE: OUT +0.01 us; IN +0.01 us |
| N3 multi-mode interval | 18 | Four online interval modes and transition predictor | Dedicated four-mode fixture verifies at least three modes and TX/RX expert samples; disabled state and expert samples must stay zero | Multi-mode fixture MAE: OUT -145.65 us; IN -145.51 us |
| N4 reverse lag | 19 | RX observations predict TX; no RX prediction slot | Reply-driven fixture verifies TX expert learns and RX expert stays inactive; disabled learner and expert samples must stay zero | Reverse-lag fixture MAE: OUT +1.55 us; IN +0.00 us |
| N5 empirical-quantile deadline | 20 | 32-sample per-regime residual ring; adjusts eligible deadline only | Dedicated TX/RX test checks 66 shifts ON, zero OFF, and bit-identical forecast/NextArrivalUs; disabled residual state/offsets must stay zero | Coverage: OUT +22.45 pp; IN +26.53 pp; late: OUT -22.45 pp; IN -26.53 pp; MAE unchanged |

Interpretation: positive MAE delta means disabling the capability worsened MAE; negative means disabling improved this synthetic fixture. Near-zero/negative results are retained; they are not grounds for removing an owner-required capability. N5 is deadline-only, so MAE is expected to remain unchanged. All values are synthetic fixture results, not CS2/Albion evidence.

The audit also preserves the staged requirement: N5-vs-sigma serial composition and exact deadline deltas are Step III work, not inferred here. No bit-21 bypass, shared scheduler change, threshold tuning, or Logic 0/1/3 change is part of Step II.


## Step III — dedicated Logic 2 confidence-gate bypass (2026-12-15)

**Status: DONE — production-linked tests and CI passed (2026-12-15).**

- Added `WDNP_GB_L2_DISABLE_GATE_BYPASS` as bit 21. With the default mask (bit 21 clear), Logic 2 schedules an eligible deadline when the direction is enabled and `NextArrivalUs` is nonzero, without requiring nonzero/minimum confidence. Setting bit 21 restores the prior confidence gate. The bypass is confined to `npgb_update_flow_schedule_l2_locked`; shared scheduler code and selectors 0/1/3 are untouched.
- Confidence is still calculated and published, and confidence-dependent window sizing remains unchanged. Direction enablement, predictive-timer enablement, and nonzero next-arrival validity remain mandatory.
- Validator now accepts bits 0..21 (`0x003FFFFF`) and rejects bit 22. Added explicit bit-21 accept and bit-22 reject tests.
- Added production-linked TX/RX test with confidence deliberately held at zero: default bit-21-clear config publishes deadlines equal to `NextArrivalUs`; setting bit 21 restores zero deadlines.
- Added a four-arm production-linked N5/Sigma comparison: neither, N5-only, Sigma-only, and both. It prints exact TX/RX forecast deadline values and each shift delta, and checks the measured behavior without assuming both directions have a positive N5 offset. The current trace learns a positive N5 offset in TX (N5 and Sigma accumulate serially) but no positive active-regime N5 offset in RX (Sigma alone shifts RX). It prints both active-regime offsets and exact deadline deltas; forecasts and `NextArrivalUs` must remain unchanged.

No shared scheduler, Logic 0/1/3 behavior, predictor thresholds, or evidence minimum was changed. Synthetic trace evidence is not real-game validation.


### Step III test correction

The first MSVC production-linked run showed that this fixture learns a positive N5 deadline offset for TX but not RX. Raw values: TX base/N5/Sigma/both `2000245/1999472/1998909/1998136` (N5 `773 us`, Sigma `1336 us`, combined `2109 us`, exact sum); RX `1998856/1998856/1995085/1995085` (N5 `0 us`, Sigma `3771 us`, combined `3771 us`). The test was corrected to assert this observed directional behavior and print the active-regime offsets instead of incorrectly requiring an RX N5 shift. The feature itself passed its TX/RX confidence-bypass check. No synthetic result is generalized beyond this trace.


### Step III acceptance evidence

CI run `49524786619` — both jobs PASS: `GameBubble regressions (MSVC)` and `Portable Logic 3 math tests (GCC)`. The MSVC production-linked probe reports:

```text
PASS Logic2 bit21 default bypass ON / bit21 set restores confidence gate; TX=1133327 RX=1133327 gated=0/0
L2-N5-SIGMA TX base=2000245 N5=1999472 sigma=1998909 both=1998136 shifts N5=773 sigma=1336 both=2109 sum=2109
L2-N5-SIGMA RX base=1998856 N5=1998856 sigma=1995085 both=1995085 shifts N5=0 sigma=3771 both=3771 sum=3771
L2-N5-SIGMA active-regime offsets TX regime=3 offset=773.718 RX regime=3 offset=0.000
PASS Logic2 N5 then Sigma: TX shifts accumulate; RX has no positive N5 offset and Sigma alone shifts; forecast/NextArrivalUs unchanged
```

The initial Step-III test incorrectly required a positive N5 shift on RX. The production trace demonstrated RX's active-regime N5 offset is exactly zero; the test now asserts the measured directional behavior rather than inventing an RX shift. The combined TX adjustment is exactly the sum of N5 and Sigma on this trace; RX is Sigma-only. No Logic 0/1/3 shared path changes.


## Step IV — production-linked deadline no-publication reason replay (2026-12-15)

**Status: DONE — production-linked MSVC and GCC CI passed.** No production code was changed in this step; the replay adds test-only reason classification around the actual Logic 2 production packet path.

- Compared bit-21-clear (confidence bypass ON) with bit-21-set (confidence gate restored) across seven production-linked synthetic traces: idle gaps, timestamp rollback, bursts, change points, noisy, stable-jitter, and random-jitter.
- Counted each direction's decision opportunities and classified the pre-packet deadline state into eligible, confidence-gate suppression, warm-up/no prediction, missing next arrival after warm-up, invalid forecast, out-of-bounds forecast, direction disabled, predictive timer disabled, or other.
- Added a confidence-stress arm (ConfidenceMinSamples=UINT32_MAX, minimum confidence 100%) to prove that bit 21 removes only the confidence suppression while leaving warm-up and other guards intact.
- Added explicit direction-disabled and timer-disabled control replays. They remain independent suppression causes even when confidence bypass is ON.
- Every per-direction count must reconcile exactly to the number of trace events. Both default and confidence-stress arms assert that the bypass arm has no confidence-gate suppression and still produces eligible deadlines, while the gated arm has confidence-gate suppression.

### Step IV measured default-profile results (per direction; TX and RX were identical on these symmetric traces)

| Scenario | Opportunities | Bypass eligible | Bypass warm-up | Gated eligible | Gated confidence-gated | Gated warm-up |
|---|---:|---:|---:|---:|---:|---:|
| Idle gaps | 8 | 6 | 2 | 0 | 6 | 2 |
| Timestamp rollback | 8 | 5 | 3 | 0 | 5 | 3 |
| Bursts | 8 | 6 | 2 | 1 | 5 | 2 |
| Change points | 8 | 6 | 2 | 3 | 3 | 2 |
| Noisy | 8 | 6 | 2 | 3 | 3 | 2 |
| Stable jitter | 8 | 6 | 2 | 3 | 3 | 2 |
| Random jitter | 8 | 6 | 2 | 3 | 3 | 2 |
| **Total** | **56** | **41** | **15** | **13** | **28** | **15** |

The 28 confidence-gated opportunities per direction are exactly the opportunities recovered by clearing bit 21. The 15 warm-up opportunities remain unavailable in both arms. Across these seven short traces, there were zero missing-next-after-warm-up, invalid-forecast, out-of-bounds, or unexplained/other events. These zero counts are fixture observations, not a claim that such conditions cannot occur in production.

### Guard controls

- With outbound disabled: TX recorded 8/8 direction_disabled; RX remained 6 eligible + 2 warm-up.
- With predictive timer disabled: TX and RX each recorded 8/8 timer_disabled, independently of prediction state.
- In the confidence-stress replay, bypass ON produced 41 eligible + 15 warm-up per direction; bit 21 set produced 41 confidence-gated + 15 warm-up. This deliberately severe profile verifies the gate-bypass mechanism, not normal-game confidence behavior.

### CI evidence

Initial Step-IV validation run 49526026531 passed both jobs. After strengthening the assertions so both default and confidence-stress replays must demonstrate confidence-gate suppression in the gated arm, final validation run 49526399590 also passed both jobs: GameBubble regressions (MSVC) PASS and Portable Logic 3 math tests (GCC) PASS. The MSVC production-linked output includes all per-scenario reason rows and:

```text
PASS Logic2 deadline-reason replay: bypass removes only confidence suppression; warm-up, invalid/bounds, direction and timer reasons remain distinct
```

All traces here are synthetic fixtures. No parameter tuning, production predictor changes, shared scheduler changes, or Logic 0/1/3 changes were made.


Final Step IV acceptance commit: 9a3681b3c0dc2b6417883594d621fb8637e20d75. Final CI run: 49526399590 (both MSVC and GCC PASS).

## Step V — evidence-minimum 3 vs 1 ablation — DONE / VALIDATED (2026-12-15)

- Production remains unchanged: `WdnpGameBubbleL3BlendWithCapN` continues to use evidence minimum `3u`.
- The test-only parameterized helper is exercised at evidence minimum 3 and 1. The test now correctly expects pending forecasts to be recorded for every valid in-range candidate before the evidence threshold is checked. This is required so low-sample experts can accumulate evidence.
- Corrected test assertion in `tests/gamebubble_logic3_online_expert_test.c`: both `next_three` and `next_one` are `{1000.0, 2000.0}`; production helper/header untouched.
- MSVC output:
  ```text
  L2-EVIDENCE-ABLATION samples=1,1 min3=1800.000000 min1=1022.276366 production=1800.000000
  L2-EVIDENCE-ABLATION samples=2,2 min3=1800.000000 min1=1022.276366
  GameBubble Logic 3 online-expert tests: PASS
  ```
- Full CI run `49530172782`: GameBubble regressions (MSVC) PASS; Portable Logic 3 math tests (GCC) PASS.
- MSVC isolation guard output:
  ```text
  PASS protected shared functions: Post, Pre, scheduler; L3 math helpers=25
  PASS selector 1/3 legacy dispatch and AB indexing preserved; original stats format string unchanged
  PASS Logic 2 has dedicated Post/scheduler, counters and JSON telemetry
  ```
- Selector-0 differential and production-path golden output:
  ```text
  PASS: raw-config Logic 0 vs independent legacy shadow; comparisons=832
  PASS production-path golden: selectors 0/1/3, TX/RX, idle-gaps/rollback/bursts/change-points; bitwise forecasts, deadlines, confidence and A/B counters.
  ```
- The production threshold remains 3. This is a synthetic helper ablation, not real-game validation.

Final Step V code commit: e20c2531163257616e7c15716f39a164b8be376f. CI run: 49530172782 (MSVC and GCC PASS).
