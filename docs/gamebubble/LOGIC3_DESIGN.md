# Logic 3 design and A4 evidence (replay-only)

**Status: A4 evidence complete for active production experts/constants.** All numbers below are deterministic synthetic replay, not real CS2/Albion captures. The sensitivity and ablation harness is replay-only; production defaults and the L1 path were not changed. CI: [run 49103531246](https://github.com/amirali1379-pixel/np/actions/runs/49103531246) (GCC + MSVC PASS).

## Prediction path

Logic 3 retains the pre-existing Holt/Fast incumbent as a separate fallback. The L3 candidate set currently represented by the replay is Holt, Fast, Long-timescale, AR(2), Cycle, and the incumbent. Per-regime and global prequential absolute-error estimates feed inverse-loss mixture weights; the per-expert share is capped at 70%. Sparse regime-local errors are shrunk toward cross-regime errors. The candidate blend is published only after the regime-local promotion gate accepts it; otherwise the incumbent remains published. The best-expert override can replace the blend before that gate. The incumbent latch demotes after at least 16 consecutive packets where shadow error is at least 3% worse than incumbent error and cumulative shadow loss is at least 3% worse. Recovery requires at least 16 consecutive packets at least 3% better, more shadow-better than shadow-worse packets, and cumulative shadow loss at most 97% of incumbent loss.

The replay now mirrors production `npgb_phase_pll_update()` with absolute arrival timestamps, frequency/phase correction, bounded correction, reset behavior, and error EWMA. The ablation experiment explicitly enables PLL, Long and AR(2) before measuring their individual removal; this is isolated replay instrumentation and does not change production defaults. Production passes `npgb_l3_cycle_predict()` through the parameter named `markov`; it is one Cycle candidate, not a second Markov expert. The replay labels it `Cycle` only. No independent Markov predictor exists in this production path, so there is no distinct Markov candidate to ablate.

## Logic 3 Cycle expert switch

The existing modular-cadence Cycle predictor now has an independent Logic-3-only configuration gate:

- `L3EnableCycleExpert = 0` — default OFF; Cycle state continues to be learned by Logic 3, but its prediction function is not called and its forecast is excluded from the L3 candidate set.
- `L3EnableCycleExpert = 1` — include the trained Cycle forecast as the existing L3 expert candidate.
- This is a global GameBubble setting for both TX/OUT and RX/IN. It does not turn on a separate Markov model.
- The gate is applied only inside `npgb_l3_predict()`; Logic 0/1/2 selection, prediction, state, and forwarding paths are not changed.
- The replay reads the same INI key and masks Cycle identically. Its direction banner prints `L3Cycle=ON/OFF`.

For real-game testing, change only this key in the active `[GameBubble]` section, restart/reload the application so the INI is read again, and compare OFF versus ON using the same game/session conditions. The checked-in profiles intentionally remain OFF until CS2/Albion traces establish a gain.

## Regimes and gating

The online classifier produces four regime IDs (0–3); regime 2 is the transition regime. The promotion gate requires valid finite loss and miss-rate evidence, minimum blend/incumbent/safety/paired samples (32 normally, 8 in regime 2), paired mean improvement greater than z times paired standard error, and no early/late risk increase beyond the regime tolerance. Promotion additionally requires blend loss at or below 0.90 of incumbent loss. If rejected, the incumbent remains selected. Residual autocorrelation correction is applied outside regime 2; production's outer caller clamp limits the actual forecast adjustment to 0.5% of base.

## A4 constant sensitivity

Command added to the replay harness and run in CI:

```powershell
gamebubble_logic3_replay_test.exe --config "C:\path\np_config.ini" --sensitivity-suite
```

Each parameter is swept independently at -25%, baseline, +25%; both OUT/TX and IN/RX run all five scenarios. Existing assertions were not edited or relaxed. L1 stayed frozen.

| Parameter | Values swept | Burst L3 MAE OUT/IN | Idle-to-burst L3 MAE OUT/IN | Verdict |
|---|---:|---:|---:|---|
| Promotion loss limit (same 10% improvement margin) | 0.675 / 0.90 / 1.125 | 342.59 / 289.28 / 286.29 (both dirs) | 3964.02 / 3964.02 / 4422.92 | **Fail**: -25% moves burst +18.4%; +25% moves idle +11.6%. Keep 0.90; do not loosen. |
| Paired evidence z | 0.75 / 1.0 / 1.25 | 289.28 all three | 3964.02 all three | Pass; no measured change in any scenario. |
| Expert weight cap | 0.525 / 0.70 / 0.875 | 289.28 all three | 3964.02 all three | Pass; no measured change in any scenario. |
| Minimum samples (normal / regime 2) | 24/6 / 32/8 / 40/10 | 286.55 / 289.28 / 291.11 | 3962.09 / 3964.02 / 3964.02 | Pass; largest burst delta <1%. |
| Cycle prior-gap multiplier | 3 / 4 / 5 | 289.28 all three | 3964.02 all three | Pass; no measured change in any scenario. |
| Residual effective cap (current path) | 0.375% / 0.5% / 0.625% | 289.28 all three | 3964.02 all three | Pass; no measured change. |
| Residual effective cap (work-order 1% candidate) | 0.75% / 1.0% / 1.25% | 289.41 / 289.93 / 289.93 | 3964.02 all three | Pass (<0.3% burst delta); still a candidate, not production behavior. |
| Post-gap first-eight report window | 6 / 8 / 10 | 289.28 all three | 3964.02 all three | Report-only diagnostic; it does not affect prediction and is not a production constant. |

**Source mismatch:** the work order names a 1% residual cap, but the production helper's internal cap is 10% and the production caller then clamps the effective correction at 0.5%. The suite measures both the current effective 0.5% and the proposed 1% candidate separately. No production cap was changed.

The paired-z, cap, sample-minimum, prior-gap and residual sweeps also reported all five scenario MAE/coverage/early values for both directions in the CI log. The 10% margin and 0.90 promotion loss limit are the same comparison in code, not two independent constants.

## A4 expert ablation

The ablation suite enables Long and AR(2) in the replay experiment, records an enabled reference, then disables one represented component at a time. The enabled reference L3 MAE (OUT/IN) is: burst 296.29/296.29, idle 3982.74/3982.74, random 1138.52/1126.24, stable 3.83/3.83, noisy 62.07/62.07.

- **Holt disabled:** burst 308.24/308.24, idle 4048.42/4048.42, random 1353.75/1362.45. Material regression; retain.
- **Fast disabled:** burst 583.45/583.45, idle 4059.10/4059.10, random 1358.98/1357.37. Large regression; retain.
- **Long disabled:** no measured change from the enabled reference across the five fixtures; default-off is supported for this synthetic set.
- **PLL disabled:** burst 296.26/296.26, idle 3982.74/3982.74, stable 3.83/3.83; random worsens from 1138.52/1126.24 to 1246.75/1246.75, with coverage falling from 67.55%/75.95% to 60.70%/71.75%. PLL materially helps the synthetic random-jitter fixture; retain as optional, but this is not evidence for real traffic.
- **AR(2) disabled:** burst 293.10/293.10, idle 3964.24/3964.24, random unchanged. Enabling AR(2) improves burst and idle slightly on this enabled-expert reference.
- **Cycle disabled:** stable-jitter falls from 3.83 to 73.82 and noisy from 62.49 to 1485.56; these fixtures are arithmetic/modular generators and are not evidence of real traffic. Follow D2: do not claim real-traffic value from these gains.
- **Residual correction disabled:** burst changes 296.26 to 296.32, idle and random unchanged; effect is negligible on these fixtures.
- **Best-expert override disabled:** burst 403.66, stable 25.64, noisy 475.73; it is a selector override, not a separate predictor expert, and its removal materially regresses these fixtures.

The full OUT/IN MAE, coverage, early and late rows are in the raw log for CI run 49103531246. All active production L3 experts are now represented and ablated independently. `markov` is only a legacy parameter name for Cycle output, not a distinct expert. A4's active-expert ablation and sensitivity evidence is complete; real-trace validation remains Phase B.

## A1: Fast fallback during the first eight packets after a switch

The parity-correct Burst baseline was 289.28 µs in both directions. The measured replay counterfactual showed that the existing Fast expert could replace incumbent fallback for the first eight packets after a regime switch without relaxing the promotion gate. This is now implemented behind direction-specific keys:

- `InboundL3UseFastFirst8Fallback` (default 0)
- `OutboundL3UseFastFirst8Fallback` (default 0)

When enabled, the override requires a previously observed regime switch, age 1–8, incumbent fallback still selected by the normal gate, and a valid Fast forecast within configured interval bounds. Gate state, shadow evidence, training, and L1/L2 remain unchanged. `PacketConfig/np_config.ini` enables both directions; root and CS2 low-latency profiles preserve the default-off behavior.

At deadline k=180, CI run [49104942868](https://github.com/amirali1379-pixel/np/actions/runs/49104942868) measured Burst L3 MAE 281.13 µs OUT and IN (target <=282.56). Burst OUT coverage/early were 78.20%/1.86% versus L1 76.25%/3.81%; IN were 78.40%/1.66% versus L1 76.93%/3.13%. All five scenarios in both directions met coverage >= L1, early <= L1, and late <= L1 + 0.2 pp. Idle-to-burst late was 0.98% versus L1 0.78%, exactly the allowed +0.20 pp. GCC and MSVC passed. These remain synthetic replay results, not real-game evidence.

## Current conclusion

The A1 Burst target is met on synthetic replay using the existing Fast expert; no new predictor was introduced and the 0.90 promotion limit and 70% cap remain unchanged. The 0.90 promotion limit is sensitive and should remain fixed; the other A4-measured constants meet the ±25% <3% MAE criterion on burst and idle. Long and residual show negligible contribution on the A4 replay; AR(2) gives small gains on those fixtures; PLL helps random-jitter; Holt/Fast and best-expert override are material. Cycle's synthetic gains cannot justify a real-traffic default. A5 decisions remain open, Phase B has not been approved, and no real CS2/Albion capture evidence exists.
