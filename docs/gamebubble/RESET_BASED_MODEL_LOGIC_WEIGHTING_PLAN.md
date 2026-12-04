# GameBubble: Reset-Based vs Legacy Model Logic Weighting Plan

**Status:** Design only — no source/config implementation has been made by this document.  
**Target branch:** `fix/gamebubble-full-config-wiring`  
**Scope:** Add real, independently selectable calculation-strength controls for the two existing GameBubble packet-model paths.

## 1. Goal

The existing `InboundUseResetBasedModelLogic` and `OutboundUseResetBasedModelLogic` selectors choose between two materially different packet-model implementations:

- `1`: Reset-based / post-`64641ad` path — `WdnpGameBubbleOnPacketPost64641ad`.
- `0`: Legacy / pre-`64641ad` path — `WdnpGameBubbleOnPacketPre64641ad`.

The requested feature is **not** another Boolean switch and must not be a cosmetic INI value. The selected algorithm must actually change how strongly it learns from observations and how much its calculated forecast influences the final prediction.

The user requested exactly two numeric controls:

```ini
UseResetBasedModelLogicLevelEnable = 500
UseResetBasedModelLogicLeveldisable = 500
```

These names are retained as requested. Both values are numeric levels, **not** Boolean enable/disable flags.

## 2. Meaning and selection

| Existing selector value | Algorithm selected | Weight key |
|---:|---|---|
| `1` | Reset-based / Post64641ad | `UseResetBasedModelLogicLevelEnable` |
| `0` | Legacy / Pre64641ad | `UseResetBasedModelLogicLeveldisable` |

The project already has independent IN/RX and OUT/TX algorithm selectors. The two new levels are shared by mode: whichever direction selects mode `1` uses the Enable level; whichever direction selects mode `0` uses the disable level. This preserves the requested two-key interface rather than silently adding four directional keys.

The mode selector remains authoritative. The new levels must never change which algorithm is selected.

## 3. Numeric contract

Both keys accept the inclusive range **0 through 1000**.

| Level | Required effective meaning |
|---:|---|
| `0` | Minimum algorithmic influence: do not apply learned/model forecast correction to the current observed interval; continuous learning gains are reduced to their minimum. |
| `500` | Exact current behavior for the selected algorithm. This is the compatibility point and must be preserved exactly. |
| `1000` | Maximum supported strength: faster permitted adaptation and a stronger forecast correction, still bounded by the existing prediction interval limits and safety invariants. |

Values below zero or above 1000 must not wrap, overflow, or produce undefined behavior. Normalize/clamp them to the supported range in the config-loading/validation path. A missing key in an older INI must default to **500** so existing configurations retain their current behavior.

**Important distinction:** the implementation can guarantee numeric bounds, deterministic scaling, and the 500 compatibility point. It cannot guarantee that a larger level always improves gameplay, hit registration, latency, or survival. Those outcomes depend on packet timing and the game's server-side behavior and require testing.

## 4. Design: make the level affect real calculations

The implementation should use one shared, audited helper layer, while keeping the two model paths and their distinct legacy/reset semantics intact.

### 4.1 Resolve the active level once per packet path

At the existing dispatch point in `WdnpGameBubbleOnPacket`, resolve the level from the same mode Boolean used to select the function:

- selected mode `1` → `UseResetBasedModelLogicLevelEnable`
- selected mode `0` → `UseResetBasedModelLogicLeveldisable`

Pass the resolved, normalized level into the selected implementation (or use an equivalent explicit per-call context). Do not infer the mode from packet direction, and do not let the level selector replace `InboundUseResetBasedModelLogic` / `OutboundUseResetBasedModelLogic`.

### 4.2 Scale continuous learning gains

For continuous EWMA-style learning coefficients, use a monotonic gain transform that has an exact identity at 500:

```text
gain       = level / 500.0
alpha_eff  = 1 - pow(1 - alpha_base, gain)
```

Properties:

- At level 0, `alpha_eff = 0`.
- At level 500, `alpha_eff = alpha_base`.
- At level 1000, `alpha_eff = 1 - (1 - alpha_base)^2`, which increases the response rate without blindly doubling coefficients past 1.
- Clamp/validate the base alpha before applying the transform; clamp the result to [0, 1].
- Preserve each model's existing initialization/first-sample seeding behavior. A zero learning gain must not leave an uninitialized predictor invalid or prevent its first valid observation from seeding state.

Audit and apply this transform only to genuine continuous learning gains used by the selected model path, where mathematically valid. Candidates in the current implementation include the direction-specific Holt interval/trend/variance gains, prediction-error EWMA, fast/long-timescale EWMA, and PLL frequency/phase gains. Do not automatically scale every field whose name contains `Alpha`; inspect its role and confirm it is a learning gain rather than telemetry, calibration reporting, or an unrelated subsystem.

### 4.3 Scale final forecast influence

After the selected algorithm has completed its normal model combination and optional forecast refinements (Bayesian/ensemble, best-of, adaptive selection, lag-pattern, AR2, and applicable fallbacks), apply the level to the resulting model forecast before publishing the next-arrival prediction. **Important source-audit limitation:** in the current Reset-based path, a qualifying burst deliberately replaces the model forecast with the observed `delta` before the deadline is created. Applying this formula to that already-overridden `p` would be a no-op at every level because `model_pred == observed_delta`. The implementation must therefore either (a) preserve that raw-burst policy and explicitly accept that forecast weighting has no immediate effect during those bursts, or (b) define a separate, validated short-term candidate forecast for non-500 levels without silently reviving Bayes/Long/PLL/Robust continuity. This decision is a blocker for claiming that the forecast-weight control affects both paths in all traffic states.

Use the current measured interval as the neutral anchor:

```text
strength       = level / 500.0
weighted_pred  = observed_delta
               + strength * (model_pred - observed_delta)
```

Then apply the existing `PredictionMinIntervalUs` / `PredictionMaxIntervalUs` bounds.

Required behavior:

- Level 0 returns the current observed interval as the neutral forecast.
- Level 500 returns the model forecast unchanged.
- Level 1000 applies twice the model's deviation from the observed interval, then clamps to the existing configured prediction bounds.
- **Special compatibility fast path:** when level is exactly 500, bypass the scaling arithmetic and retain the original `model_pred` value directly. This avoids even tiny floating-point changes and makes 500 an exact no-op relative to the pre-feature implementation.

The same post-combination rule must be applied to both TX and RX in both algorithm implementations. Do not scale only one direction or only one model branch.

### 4.4 Preserve path-specific behavior

The Legacy and Reset-based implementations intentionally differ. The Legacy path currently has hard-coded burst-continuity behavior (the direction-config helper assigns its continuity flags to TRUE for both directions; these are not INI controls), while the Reset-based path applies stricter burst resets and raw-interval forecast bypasses. This distinction is verified in the source audit in Section 11.

The new levels must change calculation strength **inside the selected path**, not merge the paths or overwrite their existing behavior. At 500, all existing path-specific decisions must remain untouched.

## 5. What must not be scaled

Do not use these numeric levels to change packet ownership, transport behavior, or safety boundaries. The following must remain governed by their existing settings and logic:

- Packet receive/send, forwarding, injection, ownership, or drop decisions.
- Packet counters, byte counters, flow identity, direction detection, and timestamps.
- Burst classification thresholds, minimum consecutive burst intervals, and idle-reset classification thresholds.
- Change-point detection branch conditions and reset semantics.
- Prediction min/max bounds, integer overflow guards, timestamp/deadline validity checks, and invalid-prediction fallbacks.
- Locking, synchronization, queue capacity, packet order, and exactly-once armed hit/miss accounting.
- Spin-poll iteration/time budgets, CPU budgets, timer resolution, thread priority, and scheduling safety limits.
- RTT measurement and unrelated aggregate/core telemetry smoothing.
- Any packet pacing, delay, buffering, shaping, or artificial packet hold behavior.

In particular, level 0 must **not** mean dropping packets, disabling the GameBubble subsystem, or suppressing packet registration. It means reducing the selected predictor's learned/model influence.

## 6. Code integration points found in the current branch

The following locations were inspected on `fix/gamebubble-full-config-wiring`:

| File | Existing responsibility | Planned change |
|---|---|---|
| `np-c/windivert_np_config.h` | Defines `WDNP_CFG_GAME_BUBBLE`; contains the independent IN/RX and OUT/TX mode selectors. | Add two `UINT32` level fields to the GameBubble config structure. |
| `np-c/windivert_np_config.c` | Owns GameBubble defaults, INI parsing, and config validation. | Default both levels to 500; parse the exact requested key names; clamp to 0..1000. |
| `np-c/windivert_np_gamebubble.c` | Implements `WdnpGameBubbleOnPacketPost64641ad`, `WdnpGameBubbleOnPacketPre64641ad`, and the mode dispatch in `WdnpGameBubbleOnPacket`. | Resolve the mode-specific level; apply audited learning-gain scaling and final forecast weighting to both TX and RX paths. |
| `np_config - balanced.ini` | Current balanced GameBubble profile. | Add both keys with value 500, without changing unrelated profile values. |

The implementation must re-fetch and inspect the current branch versions before editing. The table above identifies integration points, not permission to assume line numbers or overwrite newer work.

## 7. Compatibility requirements

1. An old INI with neither new key behaves exactly as before (implicit level 500).
2. An INI with both values set to 500 behaves exactly as before.
3. Changing the Reset-based level has no effect while the selected direction is using Legacy mode.
4. Changing the Legacy level has no effect while the selected direction is using Reset-based mode.
5. IN and OUT continue to choose their algorithms independently.
6. No source path is deleted, replaced by a simplified implementation, or silently made unreachable.
7. Existing burst-continuity and reset behavior retain their original meaning. Note that several Legacy continuity flags are currently hard-coded TRUE in `npgb_get_direction_cfg`; they are not currently configurable INI settings.

## 8. Verification plan before gameplay testing

### 8.1 Config tests

- Missing keys → both effective values are 500.
- Values 0, 1, 499, 500, 501, 999, 1000 parse correctly.
- Negative and oversized values are safely clamped; no unsigned wraparound.
- Exact key spelling is accepted from the INI:
  - `UseResetBasedModelLogicLevelEnable`
  - `UseResetBasedModelLogicLeveldisable`

### 8.2 Mathematical/helper tests

For representative valid base coefficients (including 0, small alpha, 0.5, and 1):

- Level 0 gives effective gain 0.
- Level 500 gives the exact base gain.
- Level 1000 gives a valid gain in [0, 1] and is not less responsive than the base gain.
- The helper never returns NaN, infinity, or a value outside its documented range.

For forecast weighting, test a representative interval/model pair (for example observed=10,000 us and model=12,000 us):

- Level 0 → 10,000 us before existing min/max bounds.
- Level 500 → exactly 12,000 us through the compatibility fast path.
- Level 1000 → 14,000 us before existing min/max bounds.

Also test model forecasts below the observed interval and verify the direction of the correction is preserved.

### 8.3 Four-path coverage

Exercise all combinations:

| Direction | Selector | Expected level |
|---|---:|---|
| OUT/TX | 0 | Legacy level |
| OUT/TX | 1 | Reset-based level |
| IN/RX | 0 | Legacy level |
| IN/RX | 1 | Reset-based level |

For each combination, verify that changing the unused mode's level does not change the result.

### 8.4 Exact 500 compatibility regression

Before editing, capture baseline outputs/state for representative deterministic packet-interval sequences. After implementation, run the same sequences with both levels at 500 and compare:

- Holt/fast/long/PLL predictions and error state.
- Ensemble output and next-arrival deadline.
- Burst and idle transitions.
- Flow scheduling/deadline publication.
- IN and OUT independently.

Any unexplained difference at 500 is a blocker. Prefer a deterministic unit/test harness or extracted pure helpers over relying only on live gameplay.

### 8.5 Build and runtime checks

- Build the affected WinDivert project/configuration.
- Check compiler warnings and linker errors.
- Verify config reload/default behavior.
- Verify no packet action, packet count, or ownership path changes.
- Only after these checks should live-game A/B tests begin, changing one level at a time and recording the exact INI and build used.

## 9. Acceptance criteria

Implementation is ready for user gameplay testing only when all of the following are true:

- Both requested numeric keys are parsed, defaulted, and clamped to 0..1000.
- Both algorithm paths use their own level in both directions.
- Level 0, 500, and 1000 have the defined mathematical behavior.
- Level 500 passes the exact compatibility regression.
- Existing mode selection, burst semantics, packet handling, and safety bounds remain intact.
- The affected project builds successfully.
- No claim is made that any level guarantees better hit registration or a gameplay advantage; those are empirical outcomes to test.

## 10. Explicit non-goals

This feature does not create a guaranteed reaction-time advantage over a lower-ping opponent, change server-side hit adjudication, guarantee that every shot registers, or make the client immune to incoming hits. It only exposes a controlled strength parameter for the existing local packet-interval prediction algorithms.


## 11. Source-level root-cause audit (completed; no code changes)

This section records the actual behavior found by comparing both implementations in the current branch. It supersedes any earlier wording in this document that described Legacy burst continuity as user-configurable.

### 11.1 Audited source snapshot

Branch: `fix/gamebubble-full-config-wiring`

| File | Blob SHA at audit |
|---|---|
| `np-c/windivert_np_gamebubble.c` | `12a6d47b1e46608e2683641927d39e510f6f97f5` |
| `np-c/windivert_np_config.c` | `0231d242632a1b66c3186baebe5adfb7769b0dce` |
| `np_config - balanced.ini` | `0fe1f377b185ccff15e97d65cf87c415e246d320` |

No source file, header, or INI was modified during this audit. Only this design document is being expanded.

### 11.2 Dispatch and current selected paths

The dispatch in `WdnpGameBubbleOnPacket` is direct and independent by direction (source lines 4255-4270):

- `dir == 0` (OUT/TX) reads `OutboundUseResetBasedModelLogic`.
- `dir != 0` (IN/RX) reads `InboundUseResetBasedModelLogic`.
- TRUE calls `WdnpGameBubbleOnPacketPost64641ad`.
- FALSE calls `WdnpGameBubbleOnPacketPre64641ad`.

The current `np_config - balanced.ini` explicitly sets both selectors to `0`; therefore the checked-in balanced profile currently runs Legacy/Pre64641ad for both directions. The loader also defaults both selectors to FALSE when absent (config source around lines 1882-1884).

### 11.3 Current burst and idle thresholds are unusually decisive

The checked-in balanced profile sets:

- `BurstIntervalThresholdUs = 100000` (100 ms).
- `InboundBurstIntervalThresholdUs = 100000`.
- `OutboundBurstIntervalThresholdUs = 100000`.
- `BurstMinConsecutiveIntervals = 1`.
- `InboundBurstMinConsecutiveIntervals = 1`.
- `OutboundBurstMinConsecutiveIntervals = 1`.
- `IdleResetMs = 100`, with both directional idle reset values also 100 ms.

The loader's fallback defaults are different: the global burst threshold defaults to 2,000 us and the global minimum consecutive intervals defaults to 2 (config source around lines 410-413 and 1748-1751). The explicit INI values override those defaults. The direction-specific loader then inherits the global values unless a directional override is present.

The counter logic in both paths increments the burst counter for each interval strictly below the threshold and clears it otherwise. With a minimum of one, the first observed interval below 100 ms qualifies as burst; consecutive sub-100-ms intervals keep the flow in burst state. This is a classification threshold, not a proof that a packet is a weapon shot or a particular game event.

### 11.4 Legacy / Pre64641ad: continuous burst learning

The Legacy implementation starts at source line 3317. Its direction policy is built by `npgb_get_direction_cfg` (source lines 139-207 and following). The important continuity flags are assigned directly to TRUE for both OUT and IN:

- `TimestampRollbackContinuity`
- `IdleContinuity`
- `IdleReseedBound`
- `BayesianBurstLearning`
- `RobustBurstLearning`
- `LongTimescaleBurstLearning`
- `PllBurstContinuity`
- `EnsembleBurstPrediction`
- the prior-forecast/change-point continuity flags
- `LongTimescaleRawCadence` and `LongTimescaleIdleReseedBound`

These values are not read from separate INI keys in this helper. They are implementation policy, not user-adjustable switches in the current branch.

When the Legacy path is in a burst:

1. Bayesian scoring continues because `BayesianBurstLearning` is TRUE. Bayes is reset on a change point, or when that flag is FALSE during a burst; the latter condition is not met with the current hard-coded policy.
2. Robust history continues to be used for clipping because `RobustBurstLearning` is TRUE. It is reset on a change point, not merely because the burst counter is active.
3. The long-timescale model continues to learn because `LongTimescaleBurstLearning` is TRUE. The configured raw-cadence policy feeds the observed interval into that model.
4. PLL continuity is retained because `PllBurstContinuity` is TRUE; PLL update is not skipped merely because the burst counter is active.
5. The final prediction does not take the raw-delta shortcut because `EnsembleBurstPrediction` is TRUE. It proceeds through the model-combination path (Bayesian when enabled for UDP, otherwise error-weighted Holt/Fast with eligible Long/PLL contributions), followed by applicable Best-of, adaptive selection, AR2 and bounds. RX also applies the lag-pattern blend when enabled.

This means Legacy can accumulate the evidence needed by `BayesianMinSamples`, `LongTimescaleMinSamples`, `PhasePllMinSamples`, and the robust window while sub-100-ms intervals continue. Whether a component actually contributes still depends on its enable flags, sample gates, valid state and error estimates.

### 11.5 Reset-based / Post64641ad: burst output bypasses the ensemble

The Reset-based implementation starts at source line 2335. Its burst behavior is materially different:

1. The short-term Holt and Fast predictors still receive updates from the observed/model interval.
2. Once the burst counter reaches its configured minimum, Bayes is reset instead of continuing to score the burst observations.
3. Robust history is reset instead of being updated/clipped through the burst.
4. The Long-timescale model is reset and its sample/error counts are cleared during the burst.
5. PLL state is cleared during the burst.
6. Most importantly, the final forecast branch sets `p = delta` for a qualifying burst in both TX and RX. This bypasses the calculated Holt/Fast/ensemble candidate for the published next-arrival interval.

With the current profile's 100-ms threshold and minimum count of one, any flow whose consecutive observed gaps remain below 100 ms will repeatedly take this branch. The auxiliary Bayes, Robust, Long and PLL components are repeatedly cleared and cannot reach their configured admission sample counts during that uninterrupted burst. Holt/Fast can still update internally, but their calculated output is not selected for the burst deadline.

This is the most concrete algorithmic difference found in the source. It explains why Reset-based can behave like a last-observed-interval predictor during sustained sub-100-ms traffic, while Legacy continues to use its learned ensemble. It does **not** prove that this is the direct cause of a game's server-side shot registration result.

### 11.6 Idle-gap and timestamp-rollback behavior also differ

Both paths use the directional idle limit (100 ms in the current balanced profile), but they do not recover in the same way.

**Reset-based / Post64641ad**

- When `delta > idle_limit_us`, the path clears the short-term predictor, prediction errors, burst state, calibration state, Bayes, PLL, Long, Robust and the armed/deadline state.
- It recomputes deadline/error caches and returns immediately. That gap does not produce a new forecast.
- On a timestamp rollback (`now_us < prev`), it moves the last-arrival timestamp to the new value and resets predictor state.

**Legacy / Pre64641ad**

- Its current hard-coded `IdleContinuity = TRUE` means an idle gap does not take the full-reset-and-return branch.
- It clears the burst counter, bounds the reseed interval to the configured prediction maximum when `IdleReseedBound` is TRUE, and continues through change-point/reseed and prediction processing.
- The short-term Holt/Fast state is rebased on the idle change point. The Long-timescale raw-cadence sample is also bounded to the prediction maximum by `LongTimescaleIdleReseedBound`.
- On timestamp rollback, `TimestampRollbackContinuity = TRUE` means it returns without applying the Reset-based full-model reset; the previous arrival anchor is retained.

The current profile has directional prediction maxima of 7,000,000 us. Therefore, the Legacy idle-reseed bound can seed a post-idle model with a 7-second upper-bound interval before subsequent observations adapt it. This is a deliberate bound in the current policy, but it can create a temporary recovery transient and must be included in deterministic tests. Reset-based instead discards the idle interval and waits for a subsequent post-idle interval before publishing a fresh prediction.

### 11.7 What these predictions actually control

Both implementations eventually call the same `npgb_update_flow_schedule_locked` after calculating their directional next-arrival prediction. The scheduling layer:

- requires a valid next-arrival deadline and a nonzero confidence score;
- checks the configured minimum confidence;
- publishes the eligible deadline only when the confidence gate passes;
- computes the effective scheduling window.

The shared `WdnpGameBubbleTick` then arms a flow when its eligible deadline enters that window and publishes the earliest directional deadlines. The spin-poll decision uses those deadlines and the effective lead.

Consequently, these two algorithms alter the local timing forecast and the conditions under which the local timer/spin scheduler is armed. They do not themselves decide whether a game shot is accepted by the server, rewrite the game payload, or drop/forward a shot packet. A report such as “only three spray shots registered” cannot be attributed to this predictor alone without tracing the separate packet capture/forward/injection/ownership path and correlating it with server-side outcomes.

### 11.8 Root-cause conclusion

The strongest source-grounded explanation for different behavior between the two selectors is:

- **Legacy/selector 0:** keeps Bayesian, Robust, Long and PLL learning active through bursts, and keeps the model ensemble in the forecast path.
- **Reset-based/selector 1:** during qualifying bursts, clears those auxiliary models and publishes the most recent observed interval as the next forecast, even though Holt/Fast continue updating internally.

The current balanced profile makes that difference especially likely to matter because the burst threshold is 100 ms and the minimum count is one. If the actual game-flow inter-arrival samples are mostly below 100 ms, Reset-based will spend much of that traffic in its raw-delta burst branch. This is a conditional conclusion: the actual packet-gap distribution still needs measurement.

Legacy is not automatically “better”: its continuity can preserve useful cadence evidence, but its bounded 7-second idle reseed and slower Long-timescale adaptation can also temporarily bias the model after an idle gap or regime change. Reset-based is not automatically “more accurate”: its raw-delta burst forecast is simple and reactive but discards the ensemble output during that state.

### 11.9 Required decisions before implementing the numeric levels

The original numeric contract remains useful, but the source audit exposes a gap that must be resolved before implementation:

- In Legacy, the final forecast is model-derived during burst, so the proposed forecast-strength blend can affect the active burst forecast.
- In Reset-based, the current burst forecast is already `delta`. Applying `observed_delta + strength * (p - observed_delta)` after that branch produces `delta` at level 0, 500 and 1000. The forecast-weight control would be inert during the state most likely to be active under the current profile.
- Scaling Holt/Fast learning gains alone does change internal state, but does not change the currently published burst forecast while the raw-delta branch remains authoritative.
- Bayes/Long/PLL/Robust cannot be treated as candidate models in Reset-based burst mode without changing their current reset policy. Re-enabling them silently would merge the two algorithms and violate the requirement to preserve their distinct behavior.

**Recommended next step:** keep the existing selectors and both complete implementations intact. Before writing code, decide explicitly whether Reset-based burst mode must remain a raw-last-interval forecast, or whether non-500 levels may blend in a validated short-term Holt/Fast candidate while leaving Bayes/Long/PLL/Robust resets intact. Document and test that policy separately from the generic numeric learning-gain transform. Do not claim that the two numeric keys fully control forecast strength in both paths until this burst branch is addressed.

### 11.10 Deterministic tests required by this audit

Add a source-level test plan (before live gameplay) that covers both directions and both selectors with the same synthetic interval streams:

1. **Sustained burst:** repeated 20-ms intervals with the current 100-ms threshold and minimum count 1. Assert the Legacy submodels continue accumulating samples and its ensemble candidate remains selected. Assert Reset-based clears Bayes/Robust/Long/PLL and publishes the observed 20-ms interval as the next prediction.
2. **Threshold boundary:** test 99,999 us, exactly 100,000 us, and 100,001 us. The comparison is strict: intervals below threshold increment burst count; equal/greater intervals clear it; idle handling is a separate strict greater-than comparison.
3. **Burst exit:** send a sub-100-ms sequence followed by an interval at/above the burst threshold. Verify each path's burst counter and component reset/recovery behavior.
4. **Idle gap:** test just above 100 ms, then normal intervals. Verify Reset-based clears and returns without publishing a prediction for the gap; verify Legacy uses the configured bounded reseed and records the recovery transient.
5. **Timestamp rollback:** verify Reset-based resets its directional predictor state; Legacy preserves its prior anchor and returns.
6. **Both directions:** repeat all tests for TX and RX, including RX-only lag-pattern behavior.
7. **Scheduler handoff:** for each generated prediction, verify confidence eligibility, published deadline, Tick arming, and spin decision separately. Do not infer a packet drop or server hit/miss from an armed hit/miss counter.
8. **Numeric level interaction:** repeat at levels 0, 500 and 1000. Confirm level 500 is bit-for-bit compatible. Specifically assert whether Reset-based burst output is intentionally invariant under the level until the separate burst-forecast policy is defined.

No build, runtime, packet capture, or live-game test was performed as part of this document-only audit.


## 12. First corrective patch: Reset-based burst forecast (implemented; runtime validation pending)

The first low-risk correction addresses the specific source-level defect identified in sections 11.5 and 11.9.

### 12.1 Change

In `WdnpGameBubbleOnPacketPost64641ad`, both TX and RX previously replaced the final prediction with the latest raw `delta` whenever the burst threshold was met. That made the Holt/Fast forecast irrelevant to the published deadline during sustained burst traffic, even though those short-term predictors continued to update.

The raw-delta override has now been removed in both directions. During Reset-based burst traffic:

- Holt and Fast continue to update as before.
- Bayes, Robust, Long-timescale and PLL retain their existing Reset-based burst clearing behavior.
- The existing forecast-selection code now runs and, while Bayes has no usable burst trials and the auxiliary models have been reset, its existing fallback selects the valid Holt forecast (or the configured minimum interval if Holt is invalid).
- Existing prediction min/max clamps, deadline construction, confidence gates, scheduler and packet handling remain unchanged.
- The Legacy/Pre64641ad implementation is untouched.

This is deliberately narrower than re-enabling Legacy-style continuity in Reset-based. It does not merge the two algorithms or restore Bayes/Long/PLL/Robust learning during bursts.

### 12.2 Expected effect and limitations

The Reset-based path should now publish a forecast derived from its short-term Holt state instead of blindly repeating the most recent observed interval. This allows its trend estimate to influence the next-arrival deadline during a burst.

It does not guarantee better shot registration or a gameplay advantage. Whether it improves timing depends on real packet-gap patterns and on how accurately Holt tracks them.

### 12.3 Validation still required

- Build the affected WinDivert project in the user's Windows toolchain.
- Run deterministic TX and RX interval-stream tests with repeated 20-ms gaps and the current 100-ms burst threshold / one-interval qualification.
- Confirm Bayes/Robust/Long/PLL reset state remains as before while Holt/Fast update and the published prediction follows the Holt fallback.
- Test burst exit, threshold boundaries (99,999 / 100,000 / 100,001 us), idle gaps and timestamp rollback.
- Compare Legacy selector 0 before/after to confirm it is unchanged.
- Run a short in-game A/B test with only the selector changed after the build passes.

No Windows build or live-game test was performed by the GitHub source edit itself.

## 12. First test fix: preserve auxiliary predictors during Reset-based bursts

Commit: `a70e0988e28c943a55b3df58d202f5ab51a28017`

This is a deliberately narrow first test patch to the `Post64641ad` implementation only. The `Pre64641ad` implementation and the INI profile are unchanged.

### Exact behavior changed

For both TX/OUT and RX/IN in `WdnpGameBubbleOnPacketPost64641ad`:

- Bayesian history is no longer reset merely because the burst counter reached its threshold. It continues scoring prior Holt/Fast/Long/PLL forecasts during burst intervals.
- Robust-statistics history is no longer cleared merely because the burst counter reached its threshold. Robust clipping continues to operate; a real change-point still resets the robust history.
- Long-timescale cadence no longer gets zeroed on every burst interval. It continues learning the observed cadence during bursts.
- PLL is no longer cleared merely because the burst counter reached its threshold. It continues updating from observed packet timing during bursts.
- Change-point reset behavior remains in place. Idle-reset behavior remains unchanged.

### Deliberate non-changes

- No changes to the Legacy/Pre64641ad function.
- No changes to burst classification thresholds or counters.
- No changes to Holt/Fast update equations, prediction selection, model admission thresholds, final prediction clamps, deadlines, scheduling, packet forwarding, packet ownership, or spin polling.
- No INI values or selectors were changed. The checked-in balanced profile still selects Legacy (selector 0) in both directions. To test this patch, explicitly select Reset-based (selector 1) for the direction(s) under test in a separate test copy of the INI.

### Required test procedure

1. Build the exact branch commit above; do not test with an older DLL.
2. Use a copy of the current INI and set only the direction selector being tested to `1`. Leave the other direction at its existing value so the test isolates one path.
3. Keep all other INI values identical between baseline and patched runs.
4. Test a repeatable continuous-fire/spray scenario and a single-shot scenario. Record separately:
   - whether shots are registered (game observation; not inferred from predictor counters),
   - GameBubble TX/RX packet and prediction counters available in the UI/log,
   - CPU use and any timer/spin diagnostics,
   - whether the issue appears only in one direction.
5. Repeat with the selector returned to `0` as the control. Do not compare runs with different INI profiles, game situations, or DLL builds.
6. If the patched build regresses single-shot behavior, causes unstable predictions, or materially increases CPU use, revert this isolated commit before further tuning.

### Validation status

- GitHub write and subsequent fetch of the modified source succeeded.
- Source inspection confirms the four burst-only reset conditions were removed from the Post64641ad TX/RX paths and change-point resets remain.
- A Windows/MSVC project build and live-game test have **not** been run in this environment. This commit is ready for build and controlled user testing, not yet declared runtime-validated.
