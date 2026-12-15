# GameBubble Logic 3 — Contextual Online Expert Model

**Status:** The shared pure prediction helpers used by production are now also used by the offline replay: robust Holt update, Fast EWMA update, prediction confidence, calibration EWMA and confidence gate, weighted Holt/Fast blend, Logic 3 expert blend and the incumbent-first 16-consecutive-sample / 3% latch. The harness runs identical synthetic traces through selector 1 and selector 3 with fresh state and reads the resulting forecast/deadline/confidence values from that pure prediction step. This is the explicit fallback allowed when linking the full Win32 `WdnpGameBubbleOnPacket` dependency graph would require large stubs: the harness does **not** invoke `WdnpGameBubbleOnPacket` and does not validate the full per-flow publication/scheduler path.

The harness reports deadline coverage, no-deadline, early-miss, late-miss and final-forecast MAE using direction-specific values read from `np_config.ini` and `np_config_cs2_low_latency.ini`. It accepts recorded CSV traces; no user-recorded trace has yet been supplied or replayed, so the current evidence is synthetic-only. A compile-time `WDNP_GB_TRACE_ARRIVALS` option emits real UDP arrival timestamps; the replay parser can consume those `GB_TRACE` lines directly from a mixed logger file. Runtime selector 1/3 A/B counters are exposed in GameBubble stats JSON.

**Still unverified:** recorded CS2 capture replay; equivalence of the pure helper harness to every production scheduler gate and per-flow publication detail; full `windivert.vcxproj` build/link; real logger integration; and in-game selector 1 vs 3 A/B. CI syntax-compiles the production GameBubble translation unit with the logger-only shim, but this is not a full project build. No in-game result is claimed.

## Replay harness: checked-in profile diagnosis (2026-12-12)

The replay now requires an explicit INI path. A missing file, missing [GameBubble]
section, or missing/invalid key is a fatal error that prints the resolved absolute
path and key. Each direction prints the resolved path and each loaded value with
its source marker ([FILE]); no silent fallback profile is accepted. The PowerShell
runner passes absolute paths rooted at the repository, and CI asserts:
- np_config.ini: OutboundPredictionAlphaPermille=1500 and OutboundSpinLeadUs=800.
- np_config_cs2_low_latency.ini: OutboundPredictionAlphaPermille=800 and OutboundSpinLeadUs=800.

### Why stable 64 Hz coverage differs

The corrected harness confirms the earlier Windows output was caused by the
relative-path fallback. With the actual checked-in profiles, stable-jitter results
are:

| Profile | Alpha / beta / variance alpha | Min interval | L1/L3 coverage | No deadline |
|---|---:|---:|---:|---:|
| np_config.ini | 1.500 / 1.500 / 1.500 | 1500 us | 4.79% / 4.79% | 95.21% |
| np_config_cs2_low_latency.ini | 0.800 / 0.250 / 0.200 | 500 us | 98.73% / 98.73% | 1.27% |

The no-deadline reasons for stable-jitter (1023 evaluated packet arrivals) were
identical for L1 and L3:

| Reason | np_config.ini | cs2_low_latency |
|---|---:|---:|
| ConfidenceMinSamples not met | 59 | 3 |
| PredictionErrorMinSamples not met | 0 | 0 |
| ConfidenceMinPredictionErrors not met | 3 | 3 |
| Confidence below MinConfidencePct | 628 | 7 |
| Disagreement-guard penalty moved confidence below threshold | 228 | 0 |
| Forecast interval outside min/max | 0 | 0 |
| Idle/change-point reset | 56 | 0 |
| Other | 0 | 0 |

Thus the 95.21% no-deadline rate is not caused by the INI being unreadable or
by Logic 3. It is caused by the confidence/deadline gates: most no-deadline
arrivals are classified as low confidence (628), with another 228 attributable
to the disagreement guard; the remaining 118 are warm-up/reset cases (59 ConfidenceMinSamples, 3 confidence-error warm-up, and 56 idle/change-point resets).

### Permille values above 1000

The shared production Holt helper does not clamp these coefficients to 1.0.
It accepts alpha up to 1.5; beta is limited to alpha; variance alpha is accepted
up to 1.5. Therefore the np profile's 1500 values are used at 1.5 (the helper's
upper bound), not reduced to 1.0. Values above 1500 are clamped to 1.5. This is
production-shared math, not a replay-only interpretation.

### Honest L1 versus L3 comparison

The table reports OUT/TX and IN/RX separately. “L3 blend packets” counts packets
where the selector actually published its own blend (not merely packets where
the incumbent latch was active). Each trace has 1023 scored arrivals.

| Profile / direction | Trace | L1 → L3 MAE (us) | L1 → L3 coverage | L1 → L3 early miss | L1 → L3 late miss | L3 blend packets |
|---|---|---:|---:|---:|---:|---:|
| np / OUT | stable-jitter | 106.93 → 106.93 | 4.79 → 4.79% | 0 → 0% | 0 → 0% | 0 |
| np / OUT | burst-entry-exit | 489.75 → 489.75 | 6.84 → 6.84% | 0.29 → 0.29% | 0 → 0% | 0 |
| np / OUT | idle-to-burst | 7165.18 → 7165.18 | 7.53 → 7.53% | 0.88 → 0.88% | 0.49 → 0.49% | 0 |
| np / OUT | noisy | 5917.18 → 5917.18 | 0 → 0% | 0 → 0% | 0 → 0% | 0 |
| np / IN | stable-jitter | 106.93 → 106.93 | 4.79 → 4.79% | 0 → 0% | 0 → 0% | 0 |
| np / IN | burst-entry-exit | 489.75 → 489.75 | 6.84 → 6.84% | 0.29 → 0.29% | 0 → 0% | 0 |
| np / IN | idle-to-burst | 7165.18 → 7165.18 | 7.53 → 7.53% | 0.88 → 0.88% | 0.49 → 0.49% | 0 |
| np / IN | noisy | 5917.18 → 5917.18 | 0 → 0% | 0 → 0% | 0 → 0% | 0 |
| cs2 / OUT | stable-jitter | 73.82 → 73.82 | 98.73 → 98.73% | 0 → 0% | 0 → 0% | 0 |
| cs2 / OUT | burst-entry-exit | 403.66 → 400.28 | 76.25 → 75.95% | 3.81 → 4.11% | 0 → 0% | 940 |
| cs2 / OUT | idle-to-burst | 5796.14 → 5796.14 | 78.10 → 78.10% | 0 → 0% | 0.78 → 0.78% | 0 |
| cs2 / OUT | noisy | 1485.56 → 1485.56 | 65.00 → 65.00% | 33.72 → 33.72% | 0 → 0% | 0 |
| cs2 / IN | stable-jitter | 73.82 → 73.82 | 98.73 → 98.73% | 0 → 0% | 0 → 0% | 0 |
| cs2 / IN | burst-entry-exit | 403.66 → 400.28 | 76.93 → 76.74% | 3.13 → 3.32% | 0 → 0% | 940 |
| cs2 / IN | idle-to-burst | 5796.14 → 5796.14 | 78.10 → 78.10% | 0 → 0% | 0.78 → 0.78% | 0 |
| cs2 / IN | noisy | 1485.56 → 1485.56 | 65.88 → 65.88% | 32.84 → 32.84% | 0 → 0% | 0 |

**Conclusion:** under np_config.ini, Logic 3 never publishes its own blend on these
traces and is numerically identical to Logic 1. Under cs2_low_latency, it publishes
its blend only in burst-entry-exit (940/1023 packets); MAE improves by about 0.84%,
but coverage falls slightly (0.19–0.30 percentage points) and early misses rise
by 0.19–0.30 points. In the other three traces it remains on the incumbent, so
there is no L1/L3 output difference. This is synthetic replay evidence only.

**Separate config experiment suggestion — not applied:** if investigating the
low np_config.ini coverage, test the three smoothing coefficients independently
against the current 1500/1500/1500 values, starting with the cs2 values
800/250/200. Keep this as an isolated offline profile experiment; no INI defaults
or production behavior were changed in this task.

## Selector contract

The IN/RX and OUT/TX selectors remain independent.

| Value | Behavior |
|---:|---|
| 0 | Legacy / Pre64641ad |
| 1 | Reset-based / Post64641ad |
| 2 | Symmetric unrestricted 14-expert union (Logic 2); techniques are controlled by `L2TechniqueDisableMask`, not shared `Enable*` toggles |
| 3 | Reset-based packet-observation path plus the independent contextual online expert model described below |

Values 0, 1 and 3 retain their existing behavior. Logic 2 is a separate symmetric selector: it builds an all-techniques-on effective config unless an individual `L2TechniqueDisableMask` bit disables a technique, and it publishes the unrestricted 14-expert union. Its in-mixture Legacy shadow uses that effective config. Logic 3 remains selected only by value 3 and retains the Post-path timestamp-rollback continuity policy described below. Logic 2 and Logic 3 maintain separate per-flow, per-direction expert state.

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

Each expert has independent per-direction global absolute-loss EWMA and sample count, plus a separate absolute-loss EWMA and sample count for each of the four regimes. Early/late miss frequencies are tracked only for the final blended forecast for diagnostics. The quantile-offset updater remains disabled in production, so these rates do not shift the published forecast. The error state is updated only when the next real arrival supplies the outcome for the previous forecast. The regime captured when each forecast is issued owns that forecast's score; the next packet's newly detected regime is not allowed to relabel the old prediction. The active regime's own loss takes precedence once it has enough evidence; otherwise the global loss provides a warm-start prior. Loss is an EWMA; its adaptation rate increases during burst/transition regimes and decreases during stable cadence.

The mixture weights are derived only from observed regime-specific loss (falling back to global loss during warm-up); there are no hand-authored expert preference multipliers. A true 70% final normalized share cap limits any one expert, and excess weight is redistributed across the other available experts. Invalid or unavailable experts are excluded. When fewer than two experts have usable forecasts, Logic 3 falls back to the incumbent forecast rather than inventing a blend. Logic 3 tracks separate shadow-blend and incumbent absolute-loss EWMAs on every scored packet, including while the incumbent is published. Logic 3 starts by publishing the incumbent while shadow-scoring the blend. It switches to the blend only after both loss EWMAs have at least 16 scored outcomes, the shadow blend has been at least 3% more accurate on 16 consecutive per-packet absolute-error comparisons, and its accumulated loss EWMA is at least 3% lower than the incumbent's. It switches back only after 16 consecutive per-packet comparisons show the shadow blend at least 3% worse and its accumulated loss EWMA is at least 3% higher. This stricter hysteresis prevents packet-by-packet switching and keeps the blend scored during fallback so it can recover.

### 2. Context-aware regime detection

The classifier distinguishes stable cadence, burst, transition and noisy intervals using the existing direction-specific burst threshold and the configured change-point relative, sigma and absolute thresholds against the Holt level/variance. Normalized Holt residual variation distinguishes noisy cadence from a single transition. A two-observation hysteresis prevents rapid switching between regimes; regime-specific loss histories let an expert earn different weights in different traffic states. The regime used for scoring is stored with the pending forecast, so burst entry/exit cannot contaminate the previous context's history. The context changes expert weighting and learning speed; it does not change packet forwarding.

### 3. Contextual mixture of experts

Logic 3 combines all available forecasts rather than choosing one model by a static priority. Each expert earns weight only through its measured loss in the active regime; there are no assumed roles such as 'Fast is best for bursts' or 'Long is best for stable cadence'. When a regime has fewer than three scored observations for an expert, its global loss is used as a warm-start prior. This lets the data—not a hard-coded model preference—determine which expert leads in each context.

The online mixture uses the existing model outputs as read-only candidates. It does not run the Pre and Post handlers twice, does not mutate the Legacy adaptive-model selector state, and does not add another packet-processing queue or model allocation.

### 4. Quantile offset intentionally disabled

The miss-direction counters remain available for diagnostics and online scoring,
but the Robbins–Monro quantile-offset updater is not called by the production
Logic 3 prediction path. The published interval is the unshifted expert blend
(or incumbent forecast while the latch is active). The offset remains disabled
by design; no quantile correction is applied to `TxNextArrivalUs`,
`RxNextArrivalUs`, or the eligible deadlines.
## Isolation and compatibility

- Logic 3's online expert state is stored separately for TX and RX inside each flow.
- Legacy and Post predictor outputs remain the source of the candidate forecasts; Logic 3 only reads them.
- Logic 3 does not call the existing adaptive selector, so it does not contaminate the selector's hysteresis/challenger state when the user later switches back to Logic 1.
- On an idle gap, Logic 3 discards its pending forecast before scoring; idle intervals update neither expert loss nor quantile state. This is applied independently to TX and RX.
- Existing timestamp-rollback continuity, configured confidence/disagreement protection, idle/change-point handling and deadline publication remain in the existing Post scheduler path. Logic 3 does not force the disagreement guard on when its existing configuration is disabled.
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

Completed in this branch:
- GCC strict tests and the MSVC regression runner pass in CI.
- The Windows CI job syntax-compiles `np-c/windivert_np_gamebubble.c` using a CI-only no-op shim for the source's missing `config/windivert_control_center.h` logger dependency. This validates C syntax but not real logger integration.
- Synthetic TX and RX replay covers stable 64 Hz jitter, burst entry/exit, a 500 ms idle-to-burst gap and noisy intervals under both checked-in INI profiles. It enforces Logic 3 coverage >= Logic 1 coverage - 0.5 percentage points and Logic 3 MAE <= 1.02 * Logic 1 MAE.
- CSV input and direct `GB_TRACE` mixed-log replay are implemented and covered by GCC/MSVC fixtures; no user-recorded CS2 capture has yet been supplied or replayed.

Still unverified:
- The replay uses shared production pure prediction helpers (Holt, Fast, weights, confidence, calibration, disagreement guard, change-point, L3 blend/latch and deadline arithmetic), but it does not call `WdnpGameBubbleOnPacket`. Full per-flow scheduler and spin-poll publication remain untested by this harness.
- Build/link the complete `windivert.vcxproj` target in the target Windows toolchain and verify the real logger integration.
- Verify IN/OUT selector values 0, 1, 2 and 3 load correctly from old and new INI files.
- Replay a user-recorded CS2 CSV trace and compare selectors on identical captures.
- Perform controlled in-game A/B testing. No in-game result is claimed.

The implementation is not yet runtime-verified. It does not guarantee server-side hit registration, remove RTT, or guarantee a gameplay advantage.
