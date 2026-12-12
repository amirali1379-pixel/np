# GameBubble Logic 3 — Contextual Online Expert Model

**Status:** The shared pure prediction helpers used by production are now also used by the offline replay: robust Holt update, Fast EWMA update, prediction confidence, calibration EWMA and confidence gate, weighted Holt/Fast blend, Logic 3 expert blend and the 16-sample / 3% incumbent latch. The harness runs identical synthetic traces through selector 1 and selector 3 with fresh state and reads the resulting forecast/deadline/confidence values from that pure prediction step. This is the explicit fallback allowed when linking the full Win32 `WdnpGameBubbleOnPacket` dependency graph would require large stubs: the harness does **not** invoke `WdnpGameBubbleOnPacket` and does not validate the full per-flow publication/scheduler path.

The harness reports deadline coverage, no-deadline, early-miss, late-miss and final-forecast MAE using direction-specific values read from `np_config.ini` and `np_config_cs2_low_latency.ini`. It accepts recorded CSV traces; no user-recorded trace has yet been supplied or replayed, so the current evidence is synthetic-only. A compile-time `WDNP_GB_TRACE_ARRIVALS` option emits real UDP arrival timestamps for later capture. Runtime selector 1/3 A/B counters are exposed in GameBubble stats JSON.

**Still unverified:** recorded CS2 capture replay; equivalence of the pure helper harness to every production scheduler gate and per-flow publication detail; full `windivert.vcxproj` build/link; real logger integration; and in-game selector 1 vs 3 A/B. CI syntax-compiles the production GameBubble translation unit with the logger-only shim, but this is not a full project build. No in-game result is claimed.

## Selector contract

The IN/RX and OUT/TX selectors remain independent.

| Value | Behavior |
|---:|---|
| 0 | Legacy / Pre64641ad |
| 1 | Reset-based / Post64641ad |
| 2 | Existing OUT burst/change-point scheduling gate; IN retains the prior nonzero/reset-based alias behavior |
| 3 | Reset-based packet-observation path plus the independent contextual online expert model described below |

Values 0, 1 and 2 retain their previous dispatch behavior. Logic 3 is selected only by value 3; it retains the Post-path's timestamp-rollback continuity policy from the earlier Hybrid implementation. The new expert state is per-flow and direction-specific.

## What Logic 3 does

Logic 3 is not just a forced Holt/Fast selector. On each packet arrival it evaluates forecasts emitted for the preceding interval, updates each expert's own loss state, and then builds a new forecast from the currently available experts. The actual interval being observed is never used to score a forecast generated from that same interval.

The expert vector is fixed-size and contains:

1. Holt level/trend.
2. Fast EWMA.
3. Long-timescale EWMA, when enabled.
4. Phase-locked predictor, when enabled.
5. AR(2), when enabled.
6. TX/RX lag-pattern predictor on the RX direction, when enabled.
7. The incumbent Post-path ensemble as a safety/reference expert.

### 1. Prequential online learning

Each expert has independent per-direction global absolute-loss EWMA and sample count, plus a separate absolute-loss EWMA and sample count for each of the four regimes. Early/late miss frequencies are tracked only for the final blended forecast, where they drive quantile calibration; this avoids storing unused per-expert directional state. The error state is updated only when the next real arrival supplies the outcome for the previous forecast. The regime captured when each forecast is issued owns that forecast's score; the next packet's newly detected regime is not allowed to relabel the old prediction. The active regime's own loss takes precedence once it has enough evidence; otherwise the global loss provides a warm-start prior. Loss is an EWMA; its adaptation rate increases during burst/transition regimes and decreases during stable cadence.

The mixture weights are derived only from observed regime-specific loss (falling back to global loss during warm-up); there are no hand-authored expert preference multipliers. A true 70% final normalized share cap limits any one expert, and excess weight is redistributed across the other available experts. Invalid or unavailable experts are excluded. When fewer than two experts have usable forecasts, Logic 3 falls back to the incumbent forecast rather than inventing a blend. Logic 3 tracks separate shadow-blend and incumbent absolute-loss EWMAs on every scored packet, including while the incumbent is published. Logic 3 starts by publishing the incumbent while shadow-scoring the blend. It switches to the blend only after at least 16 scored outcomes for both candidates and a blend loss at least 3% lower than the incumbent. It switches back to the incumbent only after the shadow blend is at least 3% worse. This hysteresis prevents packet-by-packet switching and, critically, keeps the blend scored during fallback so it can recover.

### 2. Context-aware regime detection

The classifier distinguishes stable cadence, burst, transition and noisy intervals using the existing direction-specific burst threshold and the configured change-point relative, sigma and absolute thresholds against the Holt level/variance. Normalized Holt residual variation distinguishes noisy cadence from a single transition. A two-observation hysteresis prevents rapid switching between regimes; regime-specific loss histories let an expert earn different weights in different traffic states. The regime used for scoring is stored with the pending forecast, so burst entry/exit cannot contaminate the previous context's history. The context changes expert weighting and learning speed; it does not change packet forwarding.

### 3. Contextual mixture of experts

Logic 3 combines all available forecasts rather than choosing one model by a static priority. Each expert earns weight only through its measured loss in the active regime; there are no assumed roles such as 'Fast is best for bursts' or 'Long is best for stable cadence'. When a regime has fewer than three scored observations for an expert, its global loss is used as a warm-start prior. This lets the data—not a hard-coded model preference—determine which expert leads in each context.

The online mixture uses the existing model outputs as read-only candidates. It does not run the Pre and Post handlers twice, does not mutate the Legacy adaptive-model selector state, and does not add another packet-processing queue or model allocation.

### 4. Asymmetric deadline calibration

Logic 3 tracks residual direction separately:
- early: actual arrival was later than predicted (deadline was early).
- late: actual arrival was earlier than predicted (deadline was late).

A Robbins–Monro online quantile estimator tracks residuals of the final Logic 3 forecast itself (not the incumbent expert). It tracks early/late miss frequency (not raw error magnitude), gradually warms up over the first four observations, and adapts its target quantile within 0.35–0.65 from the observed directional miss balance: late forecasts move the target below the median and shift the prediction earlier; early forecasts move it above the median and shift it later. The learned offset uses the pre-offset blended forecast as its residual baseline, has an 8-percentage-point miss-imbalance deadband, and is bounded to 3% of the blended interval and then clamped to the configured prediction bounds. This affects only GameBubble's predicted arrival/deadline, not packet timing, forwarding, pacing or contents.

## Isolation and compatibility

- Logic 3's online expert state is stored separately for TX and RX inside each flow.
- Legacy and Post predictor outputs remain the source of the candidate forecasts; Logic 3 only reads them.
- Logic 3 does not call the existing adaptive selector, so it does not contaminate the selector's hysteresis/challenger state when the user later switches back to Logic 1.
- On an idle gap, Logic 3 discards its pending forecast before scoring; idle intervals update neither expert loss nor quantile state. This is applied independently to TX and RX.
- Existing timestamp-rollback continuity, configured configured confidence/disagreement protection, idle/change-point handling and deadline publication remain in the existing Post scheduler path. Logic 3 does not force the disagreement guard on when its existing configuration is disabled.
- No TCP support, packet drop/skip, packet mutation, pacing, shaping, FEC, new queue, CPU-budget feature or global NP-module disable was added.
- No new INI keys are required. Set the appropriate IN or OUT selector to 3.

## Tests and validation

tests/gamebubble_logic3_online_expert_test.c covers the platform-independent production math for:
- expert weighting changing with online loss;
- stable versus burst context changing expert preference through measured regime loss;
- selector changes discarding pending forecasts so a stale Logic 3 prediction is never scored after switching away and back;
- asymmetric late/early deadline calibration from miss frequency;
- regime classification;
- prequential global and regime-specific loss EWMA updates, scored against the forecast-time regime;
- invalid-candidate fallback and prediction bounds;
- selector-switch pending-forecast invalidation.

Run both the existing idle/reseed tests and the new Logic 3 tests from a Visual Studio Developer PowerShell:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

Still required before claiming full validation:
- Run the PowerShell test runner with MSVC (covered by the added CI workflow).
- The Windows CI syntax-compiles `np-c/windivert_np_gamebubble.c` using a CI-only no-op shim for the source's missing `config/windivert_control_center.h` logger dependency. This validates C syntax but not the real logger integration.
- Build the complete `windivert.vcxproj` target in the target Windows toolchain.
- Verify IN/OUT selector values 0, 1, 2 and 3 load correctly from old and new INI files.
- Run deterministic TX and RX replay traces for stable cadence, burst entry/exit, transition, noisy intervals, idle reseed and timestamp rollback.
- `tests/gamebubble_logic3_replay_test.c` uses the shared production pure prediction helpers rather than carrying its own Holt/Fast implementation. It runs selector 1 and selector 3 with independent fresh state over stable jitter, burst entry/exit, idle-to-burst and noisy traces, plus optional recorded CSV input. It reports final-forecast MAE and spin-window coverage/no-deadline/early/late outcomes using the configured directional lead and miss timeout. The test explicitly does not call `WdnpGameBubbleOnPacket`; see the status caveat above.
- Compare Logic 0, 1 and 3 on identical captures, measuring absolute prediction error, late-deadline error, early-deadline error, confidence, and deadline eligibility.
- Perform controlled in-game A/B testing only after those checks.

The implementation is not yet runtime-verified. It does not guarantee server-side hit registration, remove RTT, or guarantee a gameplay advantage.
