# GameBubble Logic 3 — design and current evidence

## Scope and invariants

Logic 3 is an opt-in predictor-selection layer around the existing incumbent forecast. It is not a packet scheduler policy that drops, skips, paces, or delays packets. The selector publishes either the incumbent or a blend/selected expert forecast. IN and OUT state are independent. The L1 reference path is kept unchanged in the replay. The quantile-deadline feature is separately default-OFF and changes only the scheduler deadline cache for UDP Logic-3 flows; it does not rewrite the stored forecast or eligible-deadline values.

All replay evidence in this document is synthetic. It is not evidence of improvement in CS2 or Albion Online.

## Regimes

The production classifier returns four regime IDs:

| ID | Name | Classification |
|---:|---|---|
| 0 | Stable cadence | Not burst, deviation within transition threshold, and coefficient of variation not above the noisy threshold. |
| 1 | Burst | Actual interval below BurstIntervalThresholdUs or burst_count is nonzero. |
| 2 | Transition | Not burst and absolute deviation from the level exceeds the transition threshold. |
| 3 | Noisy | Not burst/transition and coefficient of variation exceeds the noisy threshold. |

The transition threshold is the maximum of the relative-to-level threshold, sigma multiplier threshold, and absolute threshold. Stable-to-transition can switch immediately when deviation exceeds 2.5 times that threshold; ordinary regime changes use a two-observation streak. Regime-specific expert losses are scored against the regime captured when the forecast was issued.

## Experts and candidate composition

The production selector builds seven candidate slots:

| Slot | Candidate | What it predicts | Availability |
|---:|---|---|---|
| 0 | Holt | Level plus trend forecast. | Active in the checked-in profile. |
| 1 | Fast | Fast level-only forecast. | Active in the checked-in profile. |
| 2 | Long | Long-timescale forecast. | Optional; only supplied in regime 3 when enabled. OFF in the checked-in profile. |
| 3 | Phase PLL | Absolute-time phase/frequency-locked interval forecast. | Optional; OFF in the checked-in profile. |
| 4 | AR2 | Second-order autoregressive forecast from recent intervals. | Optional; OFF in the checked-in profile. |
| 5 | Cycle | Local/global cycle forecast, including gap-aware global prediction. | Supplied as the sixth predictor argument. |
| 6 | Incumbent | Existing composite forecast; warm-up anchor, not an independent expert vote once at least two independent experts are trained. | Always available as fallback/anchor. |

There is no separate Markov predictor in the current production candidate list. The parameter named markov in the L3 function is populated by the cycle predictor. Do not count it as a Markov expert.

The cycle predictor first tries the global gap-aware estimate, then local regime cycle, then pooled global cycle. It observes regular intervals, breaks local cycles at idle gaps, and resets cycle state for intervals above the configured prediction maximum.

## Blend, expert override, and incumbent gate

1. Candidate forecasts are validated against the configured min/max interval and queued for prequential scoring. A candidate is not weighted until it has at least three observations.
2. Candidate 6 (incumbent) is included as a warm-up anchor only until at least two independent experts have trained. This prevents double-counting the composite forecast as an independent vote.
3. The blend uses squared inverse-loss reliability with a sparse-context scale of min_interval * 0.05 + 1. A single expert's share is capped at 70%; excess weight is redistributed proportionally among the other valid experts.
4. The optional best-expert override ranks independent experts using global and regime-local loss. When regime-local evidence exists, local loss is blended with global loss using n / (n + 8). With two or more trained experts, the winner must be separated from the runner-up by at least 5 µs (for very small losses) or 25%. A single trained expert is allowed only if it beats the incumbent by at least 25%.
5. The incumbent latch has a 16-sample minimum and 16-packet better/worse streaks. It uses 3% relative improvement/worsening thresholds and requires more shadow-better than shadow-worse packets to leave fallback.
6. When best-expert override is enabled, the regime-local promotion gate is authoritative: minimum evidence is 32 samples (8 in transition regime 2); early/late rates may not exceed incumbent by 0.2 percentage points (0.5 pp in regime 2); paired mean improvement must exceed one paired standard error; blend loss must be at most 90% of incumbent loss. If any condition fails, the incumbent remains published. No regime is categorically excluded.

The production profile enables best-expert override. The current checked-in profile leaves Long, Phase PLL, AR2, and residual correction disabled by default.

## Residual correction

After the blend is selected, Logic 3 may apply an online AR(1) residual-autocorrelation correction, but not in transition regime 2. It requires at least 32 residual samples, variance above 1, and an estimated correlation whose magnitude is at least 0.30 and above the 2.5/sqrt(n) sampling-noise threshold. Confidence is shrunk by n/(n+24). The math helper internally bounds correction to 10% of the base; the production caller applies a stricter final cap of 0.5% of the base. The correction is now behind EnableL3ResidualCorrection, default OFF, because ablation changed burst-entry-exit MAE by only -0.05 µs and had no displayed effect on idle/random-jitter. The work order's earlier 1% description was stale; the actual final cap is 0.5%.

## Quantile scheduler deadline (A3)

GameBubble.EnableQuantileDeadline is default OFF and validated as a 0/1 key. When enabled, it applies only to UDP directions using Logic 3. OUT and IN maintain separate EWMA first and second moments of absolute prediction error. The adaptive rule is k = CV / (1 + CV) and the scheduler-only deadline is shifted earlier by k * sigma_hat. The stored forecast and eligible-deadline fields remain unshifted. Production fixes ensure the error moments persist between packets and that adjusted deadlines are published consistently through the O(1) path, cache rebuild, periodic tick, expiry, and clear paths.

Synthetic random-jitter replay:
- OUT early: L1 38.03%, adaptive L3 20.33%; coverage 60.70% -> 78.40%.
- IN early: L1 26.98%, adaptive L3 9.97%; coverage 71.75% -> 88.76%.
- MAE remains 1246.75 µs in both directions; late 0.00%; no-deadline 1.27%.
- Adaptive replay remains within the frozen L1 limits on all five synthetic scenarios in both directions.

The current early/late score has no separate weighted cost-ratio parameter: it counts each miss as one event. The checked-in profile uses a 1,000 µs early lead and 15,000 µs late timeout (15:1 tolerance-window ratio), not a 15:1 penalty ratio.

## A4 ablation findings (synthetic only)

Disabling Fast adds 561.98 µs burst-entry-exit MAE and 7.62 pp early OUT (7.33 pp IN); it also worsens idle-to-burst by 73.28 µs and random-jitter by 107 µs. Disabling Holt adds 44.66 µs idle-to-burst and about 20.86 µs burst-entry-exit, but improves noisy MAE by 7.33 µs. Disabling Cycle adds 1413.44 µs noisy MAE and 69.99 µs stable-jitter MAE, while its effect on burst, idle, and random-jitter is below 0.5%. Residual-correction ablation changes only burst-entry-exit MAE by -0.05 µs in these fixtures; the production feature is therefore now default-OFF behind EnableL3ResidualCorrection. Long, AR2, and Phase PLL are disabled in the checked-in profile, so their ablations do not establish value when enabled.

The cycle default decision remains open: the work order recommends OFF until real CS2/Albion captures demonstrate value. No cycle default change was made; D2 still needs the user's decision.

## Sensitivity status and known constants

The requested A4 sensitivity matrix is complete for the listed tunable constants. The current source contains additional constants beyond the original work-order list: 16-sample latch minima, 3% streak margins, 16-sample expert-override evidence, 25% winner separation / single-expert improvement, 5 µs small-loss separation, 2.5-sigma residual significance, 0.30 minimum residual correlation, 10% internal residual bound, 0.2/0.5 pp safety tolerances, and 50/200 permille PLL frequency/phase alphas. The current production final residual cap is 0.5%, not 1%. The shared config validator now rejects any GameBubble key containing Enable unless its value is 0 or 1.

The work-order phrase “post-gap age <= 8” is not a production behavior constant in the current source. “First eight packets” is a report-only attribution window; it does not gate the predictor.

The following ±25% sensitivity matrix was run in GCC CI #1186, with production defaults unchanged: 90% promotion loss limit, paired-evidence z=1.0, 70% expert-share cap, 32/8 promotion sample minima, 4.0 cycle prior-gap multiplier, and 0.5% production residual cap. Results and keep/reject decisions are recorded in the A4 section of logic3_to_10_work_order.md. The paired-z, sample-minima, cycle-gap and residual-cap sweeps changed no displayed aggregate metrics; the share-cap sweep changed only noisy MAE by +1.37 µs at -25%, and had no displayed change at +25%. The promotion loss limit was sensitive: 0.675 worsened noisy MAE by 22.46 µs and burst MAE by 53.31 µs; 1.125 caused a +458.90 µs idle-to-burst MAE regression. Keep the 0.90 baseline.

Other constants are documented as structural guards rather than predictor tuning knobs: the 16-sample latch/streak and 3% deadband provide hysteresis; the 16-sample expert-override minimum, 25% winner separation, and 5 µs floor prevent selection on weak or near-tied evidence; the 0.2/0.5 pp miss tolerances are fail-closed safety limits. The residual significance thresholds are dormant while EnableL3ResidualCorrection is OFF. Phase-PLL alphas and correction limits are dormant because Phase PLL is OFF in the checked-in profile. The 10% internal residual bound is superseded by the stricter 0.5% production cap. The requested post-gap age <=8 is not a production constant; first-eight is report-only.

## Evidence boundary

A3 and A4 results are from deterministic synthetic replay fixtures only. Real CS2/Albion captures, locked hold-out families, performance profiling, runtime demotion observability, and Phase B validation are not complete. Do not claim real-traffic improvement or overall 10/10 completion.
