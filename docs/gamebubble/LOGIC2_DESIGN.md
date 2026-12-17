# GameBubble Logic 2 — Unrestricted 19-expert union

**Status:** Implemented on branch gamebubble-hybrid-logic2. Latest validated CI run: 49481236761 (GCC and MSVC pass). All replay results are synthetic; no CS2 or Albion capture or in-game A/B has been validated.

## Selector contract

| Value | Behavior |
|---:|---|
| 0 | Legacy / Pre64641ad |
| 1 | Reset-based / Post64641ad |
| 2 | Symmetric unrestricted Logic 2 mixture |
| 3 | Independent contextual Logic 3 model |

Logic 2 uses a stack-local effective config. Every supported GameBubble predictor capability is enabled unless its own L2TechniqueDisableMask bit is set. Shared Enable* keys continue to govern selectors 0, 1, and 3 unchanged. No legacy feature, helper, config key, selector behavior, or test coverage was removed.

## Nineteen independently scored experts

Each direction owns 19 pending forecasts and independent global/four-regime loss and sample state. An arrival scores the forecast issued for the preceding interval before updating that expert. The blend uses max_expert_share=1.0, has no Logic 3 incumbent/promotion latch, and publishes every packet. The Post-path composite is fallback-only.

1. Raw Holt
2. Raw Fast EWMA
3. Long-timescale
4. Phase-locked loop
5. AR(2)
6. Cycle
7. Bayesian
8. RX lag-pattern
9. Independent Legacy Pre shadow
10. Post-path ensemble fallback
11. Best-of ensemble
12. Adaptive-selector output
13. MAD-clipped Holt
14. MAD-clipped Fast
15. Independent post-gap Holt warm candidate
16. Absolute-arrival grid regression
17. Packet-length-conditioned cadence
18. Multi-mode interval transition expert
19. TX-from-RX reverse-lag expert (TX direction only)

The N1–N4 experts use separate L2 state and remain additional voters; none replaces PLL, Cycle, RX lag-pattern, or any Legacy candidate. N5 is a deadline-only correction, not a 20th forecast expert.

## Legacy shadow config contract (D4)

- The raw differential passes the same raw config to selector 0 and the independent shadow; it remains bit-identical over 832 comparisons.
- Production Logic 2 passes npgb_l2_make_effective_config(...) to the shadow. The in-mixture shadow therefore matches selector 0 when selector 0 is run with the all-techniques-on effective config, not with the user's raw INI Enable* toggles.
- Separate production-linked tests verify shared-toggle invariance while Legacy votes and per-packet bitwise effective-config shadow equivalence.

## Historical techniques and new N1–N5 paths

| Bit | Technique | Implementation |
|---:|---|---|
| 11 | Signed forecast-bias correction | Per-regime residual EWMA, prequential scoring, confidence shrinkage, 25% correction cap, min/max clamp; eight-sample activation floor |
| 12 | Idle warm-start + fast adapt | Stable cadence mean; after eight qualified samples it seeds after idle; first ConfidenceMinSamples post-gap intervals use alpha=1 for Holt/Fast |
| 13 | Post-gap Holt warm candidate | Independent 15th expert; activates after qualified stable return when gap mean exceeds 4x stable mean; first eight intervals use latest observation before its Holt forecast |
| 14 | Residual-autocorrelation correction | Regime-local residual covariance/variance correction |
| 15 | Residual-sigma deadline shift | Eligible-deadline only; forecast and NextArrivalUs unchanged |
| 16 | N1 absolute-arrival grid regression | Least-squares fit over up to 16 absolute timestamps; resets its window at idle gaps |
| 17 | N2 packet-length cadence | Four adaptive length clusters, per-bucket interval EWMA, and bucket-transition prediction; idle gaps do not create transitions |
| 18 | N3 multi-mode interval expert | Up to four interval modes and their transition table; uses configured change-point thresholds |
| 19 | N4 reverse lag expert | TX forecast from RX next-arrival prediction plus learned RX-to-TX lag; RX expert slot intentionally empty |
| 20 | N5 empirical-quantile deadline | Fixed 32-residual per-regime ring; lower 10th-percentile residual advances only the eligible deadline |

Every technique is independently gated by its own D7 bit. Disabling bits 12 and 13 also prevents their stable/gap state from being learned. Disabling N1 skips its timestamp window; disabling N2/N3/N4/N5 prevents their respective state updates or votes. No mask bit is removed or repurposed.

## Synthetic production-path evidence

Latest production-linked replay (CI run 49472001218; seven scored intervals per direction in these five short scenarios):

| Scenario | Direction | MAE (us) | Coverage | No deadline | Early | Late |
|---|---|---:|---:|---:|---:|---:|
| noisy | OUT | 4999.02 | 28.57% | 57.14% | 14.29% | 0.00% |
| noisy | IN | 5042.08 | 28.57% | 57.14% | 14.29% | 0.00% |
| idle-to-burst | OUT | 1161603.80 | 0.00% | 100.00% | 0.00% | 0.00% |
| idle-to-burst | IN | 1161603.80 | 0.00% | 100.00% | 0.00% | 0.00% |
| burst-entry-exit | OUT | 4166.89 | 0.00% | 85.71% | 0.00% | 14.29% |
| burst-entry-exit | IN | 4166.89 | 0.00% | 85.71% | 0.00% | 14.29% |
| stable-jitter | OUT | 144.35 | 42.86% | 57.14% | 0.00% | 0.00% |
| stable-jitter | IN | 145.05 | 42.86% | 57.14% | 0.00% | 0.00% |
| random-jitter | OUT | 6332.42 | 14.29% | 57.14% | 14.29% | 14.29% |
| random-jitter | IN | 6399.79 | 14.29% | 57.14% | 14.29% | 14.29% |

These short synthetic traces still show substantial no-deadline behavior in idle-to-burst and burst-entry-exit. No real-game advantage is claimed.

## Dedicated activation and ablation evidence

- Bit 11: short fixtures learn six residual samples per direction, below its eight-sample activation floor. The long-gap fixture activates it; disabling it changes MAE by -15293.84 us OUT / -14799.49 us IN, so it worsens this synthetic fixture. It remains implemented.
- Bits 12/13: dedicated long-gap test verifies OUT and IN warm-start/fast-adapt/post-gap expert evidence of 1/3/9 per direction. Disabling bit 12 changes MAE by +153731.89 us OUT / +141102.22 us IN; disabling bit 13 changes MAE by +25032.99 / +8731.32.
- Bit 16 N1: dedicated multi-mode fixture; disabling it changes MAE by +301.08 us OUT / +310.32 us IN, while OUT coverage falls 5.13 points in that fixture.
- Bit 17 N2: packet-length fixture with alternating 64-byte and 1200-byte packets and different cadences; disabling it changes MAE by +0.01 us in both directions.
- Bit 18 N3: dedicated three-mode fixture; disabling it changes MAE by -145.65 us OUT / -145.51 us IN. It is retained despite the negative synthetic result.
- Bit 19 N4: reply-driven fixture; disabling it changes TX MAE by +1.55 us; RX has no reverse-lag vote.
- Bit 20 N5: 66 eligible-deadline shifts ON, zero OFF; forecast and NextArrivalUs remain bit-identical. Disabling it changes coverage by +22.45 points OUT / +26.53 IN and late misses by -22.45 / -26.53; MAE is unchanged.
- Bit 14 residual-correlation's minimum evidence is not reached by the short five-scenario traces; its zero delta there is inconclusive. Bit 15 remains deadline-only.

Positive dMAE above means disabling the feature worsened that synthetic fixture; negative means disabling improved it. Neither result is a reason to remove a capability under the owner's additive-only instruction.

## Cost and regression evidence

Latest Windows CI runner measurement over 40,000 packets (19 experts):
- L1: 825.1 ns/packet
- Logic 2: 3692.3 ns/packet
- Increment: 2867.2 ns/packet (+347.52%)

This is a single CI-runner measurement, not a target-machine estimate. The implementation uses fixed-size per-flow state and no per-packet heap allocation.

Latest CI run 49472001218 passed:
- GCC strict math/replay tests.
- MSVC production GameBubble translation-unit compile and regression runner.
- 46 GameBubble config-validation tests.
- 832 raw-config selector-0 / Legacy-shadow comparisons.
- Effective-config Legacy-shadow equality and shared-toggle invariance tests.
- Logic 3 online-expert tests and frozen L1/L3 non-regression guard.
- Independent D7 ablations and dedicated long-gap, packet-length, multi-mode, reverse-lag, and empirical-deadline fixtures.

## Limitations

- No real CS2/Albion capture or in-game A/B has been run.
- Synthetic replay validates execution, state isolation, and measurable behavior only; it does not establish real-game benefit.
- The five short production scenarios still have seven scored intervals per direction; longer dedicated fixtures were added for N1–N5 and the historical idle/post-gap techniques.
- The 19-expert path has materially higher per-packet CPU cost than L1; the measured CI cost should be evaluated on the target machine.
- Logic 0/1/3 code paths and existing test thresholds remain unchanged.


## Follow-up capability independence — Best-of

The Logic 2 Best-of candidate is not conditional on Long and PLL both being enabled. Its L2-only selector accepts any trained, valid member of Holt/Fast/Long/PLL, so disabling either or both component experts does not silence Best-of while its own D7 bit 3 remains enabled. A single available member remains eligible; multiple available members retain the 70/30 best-versus-other-candidates combination. The original four-member helper and guards remain unchanged for selectors 0, 1, and 3.

Production-linked MSVC checks passed for Long-off, PLL-off, Long+PLL-off (Best-of remains active in TX and RX), and Best-of-off (candidate inactive in TX and RX). CI run: 49476549751. GCC workflow also passed.


## Follow-up capability inheritance — trained-flow idle detection and AR(2) reset

Logic 2 now has its own selector-2 branch for the Logic 3 trained-flow idle rule (`samples >= PredictionErrorMinSamples && observed interval >= IdleResetMs`). This catches an idle transition even when the previous deadline is no more than one idle-grace interval late. The same selector-2 idle event resets AR(2), rather than feeding the long gap into its autoregressive state. TX and RX are symmetric. Logic 3's original branches remain unchanged.

A production-linked regression creates a 1.9-second steady cadence with a 2-second idle threshold, then observes a 2.1-second interval while the old deadline is still inside the 2-second grace window. It requires idle warm-start and gap evidence in both directions and verifies AR(2) has been reset. CI run 49478171973 passed: GCC and MSVC production-linked regression. Raw output: `PASS Logic2 deadline-grace idle OUT warm/gap/AR2=1/1/0 IN=1/1/0`. The Best-of independence regression and 832 Legacy-shadow comparisons also passed.


## Audit disposition — remaining Logic 3 contextual branches (2026-12-15)

The post-fix review of the selector-3-only branches found two additional items already covered by selector 2's architecture, not omissions:
- **Fast-first-eight fallback:** the Logic 3 A1 override only substitutes Fast while the incumbent latch is active after a regime switch. Logic 2 has no incumbent latch by design; its Fast predictor is instead an always-present independent expert (slot 1) in every mixture. The underlying Fast capability is therefore available continuously, and the incumbent-only fallback trigger has no corresponding state in Logic 2.
- **Confidence against incumbent error:** Logic 2's `NextArrivalUs` is built from the final published union forecast. At the next packet, the shared error calculation `abs(now - NextArrivalUs)` is algebraically `abs(observed_interval - prior_union_forecast)`; it already measures the final Logic 2 forecast error. Logic 3 needs its explicit incumbent-error override because its scheduled deadline follows the incumbent while its shadow mixture is separate. No extra L2 confidence path is needed, and the shared min-confidence gate remains unchanged.

The 45 inline math helpers were cross-checked against production C and replay tests. L2 directly calls the variable-count blend and best-expert override; L3's fixed-seven helpers remain composed through `WdnpGameBubbleL3SelectPrediction`. Test-only helpers remain test-only; no additional forecast/deadline capability gap was found in this pass.


## Follow-up — sigma deadline shift default

The config loader's historical default is K=0, so merely leaving D7 bit 15 clear did not activate the approved Logic 2 sigma shift. The selector-2 effective config now defaults unset K/CV-reference values to 180/88, preserving explicit nonzero user values. D7 bit 15 still disables it independently; Logic 0/1/3 are unaffected. The production-linked test compares default K=180 with explicit K=360, checks bit-15 disable, and proves the forecast and NextArrivalUs remain unchanged. CI run 49479675952 passed: GCC and MSVC production-linked regression. Raw output: `PASS Logic2 sigma defaults K=180 CV=88; explicit K=360 preserved; shifted=11/18 custom=11/40 disabled=0`. Best-of independence, deadline-grace idle, and 832 Legacy-shadow comparisons also passed.

The first CI attempt (49479475497) caught an N5 test-isolation issue after sigma became default-on: the N5 test also counted sigma shifts. The test now disables bit 15 in both comparison arms while independently toggling bit 20; production behavior is unchanged. Rerun pending.


## Follow-up — preserve shared scheduling toggles (2026-12-15)

`EnablePredictionErrorRecovery` and `EnableStableTickFallback` are shared scheduling/recovery controls under work-order section 2.4, not independent L2 forecast experts. Logic 2's private effective config now preserves their caller-supplied values rather than forcing them ON. When enabled, they continue to consume the published Logic 2 ensemble forecast/deadline; when disabled, they remain disabled. D2 predictor toggles and all D7 mask-controlled experts remain unchanged.

A production-linked test verifies both ON and OFF preservation while confirming Bayesian remains force-enabled when its D7 bit is clear. CI run 49481236761 passed GCC and MSVC. Logic 0/1/3 paths were not modified.


## Direction reset lifecycle audit (2026-12-15)

A shared npgb_l2_reset_direction_state routine is used by both runtime direction-disable handlers. It resets the disabled direction's Legacy shadow, 19-expert union and per-regime evidence, N1–N5, residual/bias learning, MAD, Cycle, post-gap Holt, quantile state, and component candidate outputs. RX-owned source history also invalidates TX reverse-lag state; otherwise the opposite direction remains intact.

The production-linked test covers IN and OUT reset isolation. CI 49487006914 passed GCC and MSVC.
