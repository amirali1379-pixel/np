# GameBubble Logic 2 — Unrestricted 15-expert union

**Status:** Implemented in `gamebubble-hybrid-logic2`; GCC and MSVC CI pass
(run [49464707408](https://github.com/amirali1379-pixel/np/actions/runs/49464707408)).
All quality numbers below are synthetic replay only. No CS2 or Albion capture
has been validated, and no in-game advantage is claimed.

## Selector contract

| Value | Behavior |
|---:|---|
| 0 | Legacy / Pre64641ad |
| 1 | Reset-based / Post64641ad |
| 2 | Symmetric unrestricted Logic 2 mixture |
| 3 | Independent contextual Logic 3 model |

Logic 2 is independent of the shared `Enable*` keys. It uses
`npgb_l2_make_effective_config(...)` to create a stack-local effective config
which enables each supported technique unless its own
`L2TechniqueDisableMask` bit is set. Logic 0, 1 and 3 continue to use their
existing config and behavior.

## Fifteen candidates and online scoring

The mixture candidates are:

1. Raw Holt
2. Raw Fast EWMA
3. Long-timescale
4. Phase-locked loop
5. AR(2)
6. Cycle
7. Bayesian
8. RX lag-pattern
9. Independent Legacy Pre shadow
10. Post-path ensemble (composite fallback)
11. Best-of ensemble
12. Adaptive-selector output
13. MAD-clipped Holt
14. MAD-clipped Fast
15. Independent post-gap Holt warm candidate

Each direction owns 15 pending forecasts, global loss/sample state, and
independent loss/sample state for each of four regimes. Forecasts are scored
prequentially: an arrival scores the forecast issued for the preceding
interval, and the regime stored with that forecast receives the score. Regime
classification and hysteresis reuse the Logic 3 semantics. Global loss is the
warm-start prior when local regime evidence is sparse.

The blend uses the variable-count Logic 2 helper with
`max_expert_share=1.0`; it does not apply Logic 3's 70% expert cap. It is
published on every packet without an incumbent latch or promotion gate.
The Post-path composite is fallback-only: if one independent expert has enough
evidence, that expert is published alone; if no independent expert is usable,
the existing Post forecast is published. The best-expert override uses the
existing pairwise loss-separation margin but does not fall back to an incumbent
or require an incumbent-promotion sequence.

## Legacy shadow config contract (D4)

The shadow function is explicitly config-parametrized:

- The raw differential test passes the same raw config to real selector 0 and
  the independent shadow. This remains a valid 832-comparison proof.
- Production Logic 2 passes its effective config to the shadow. Therefore the
  in-mixture shadow is expected to match selector 0 when selector 0 is run with
  the all-techniques-on effective config—not when selector 0 uses the user's
  raw INI `Enable*` toggles.

Two additional tests enforce the distinction: shared-toggle invariance while
the Legacy expert votes, and per-packet bitwise equality between the wired
Logic 2 shadow and selector 0 configured all-on.

## Corrections and deadlines

Residual-autocorrelation correction is applied in all four regimes and is
controlled by disable-mask bit 14. Quantile offset is applied after the final
14-expert blend and changes the published interval and matching next-arrival
prediction. Sigma deadline shift (bit 15) changes only the eligible deadline;
it never changes the forecast or `NextArrivalUs`.

## Technique mask status

| Bit(s) | Technique | Status |
|---:|---|---|
| 0–10 | Long, PLL, Bayesian, Best-of, AR2, RX lag, Cycle, MAD candidates, adaptive selector, quantile offset, Legacy shadow | Wired and individually ablated |
| 11 | Signed forecast-bias correction | Wired; short fixtures below eight-sample activation floor |
| 12 | Idle warm-start + fast adapt | Wired; dedicated long-gap OUT/IN test |
| 13 | Post-gap Holt warm candidate (15th expert) | Wired; dedicated long-gap OUT/IN test |
| 14 | Residual-autocorrelation correction | Wired and individually ablated |
| 15 | Residual-sigma deadline shift | Wired and individually ablated |
| 16 | N1 absolute-arrival grid regression | NOT MEASURED / unwired |
| 17 | N2 packet-length cadence | NOT MEASURED / unwired |
| 18 | N3 multi-mode interval expert | NOT MEASURED / unwired |
| 19 | N4 reverse lag expert | NOT MEASURED / unwired |
| 20 | N5 empirical-quantile deadline | NOT MEASURED / unwired |

The validator accepts bits 0–20, but bits 11–13 and 16–20 do not currently
activate production techniques. They remain visible in the ablation output as
`NOT MEASURED`; they must not be represented as implemented. Owner approval is
required before removing these mask bits or treating the proposed techniques
as accepted implementation scope.

## Synthetic production-path evidence

Windows/MSVC production-linked replay (run 49464707408; seven scored intervals
per direction):

| Scenario | Direction | MAE (us) | Coverage | No deadline | Early | Late |
|---|---|---:|---:|---:|---:|---:|
| noisy | OUT | 4994.70 | 28.57% | 57.14% | 14.29% | 0.00% |
| noisy | IN | 5045.44 | 28.57% | 57.14% | 14.29% | 0.00% |
| idle-to-burst | OUT | 1350279.38 | 0.00% | 100.00% | 0.00% | 0.00% |
| idle-to-burst | IN | 1350279.38 | 0.00% | 100.00% | 0.00% | 0.00% |
| burst-entry-exit | OUT | 4165.66 | 0.00% | 85.71% | 0.00% | 14.29% |
| burst-entry-exit | IN | 4165.66 | 0.00% | 85.71% | 0.00% | 14.29% |
| stable-jitter | OUT | 140.85 | 42.86% | 57.14% | 0.00% | 0.00% |
| stable-jitter | IN | 142.38 | 42.86% | 57.14% | 0.00% | 0.00% |
| random-jitter | OUT | 6332.71 | 14.29% | 57.14% | 14.29% | 14.29% |
| random-jitter | IN | 6427.91 | 14.29% | 57.14% | 14.29% | 14.29% |

These measurements are not a quality target and do not establish real-game
benefit. The idle-to-burst and burst-entry-exit figures show that the short
production fixtures still have substantial no-deadline/late behavior.

## Cost and test evidence

Latest Windows CI runner measurement over 40,000 packets (15 experts):
- L1: 845.5 ns/packet
- Logic 2: 2997.5 ns/packet
- Increment: 2152.0 ns/packet (+254.53%)

This is a single CI-runner measurement, not a target-machine estimate. The
fixed-size expert arrays add no per-packet heap allocation.

The same CI run passed:
- 832 raw-config selector-0 / independent-shadow comparisons, bit-for-bit.
- Four effective-config selector-0 / wired-shadow trace comparisons, after
  every packet.
- Shared `Enable*` toggle invariance while the Legacy expert is active.
- One-bit ablation of bits 0–15, plus a dedicated long-gap activation and ablation fixture for bits 12 and 13. Bit 11's six short-fixture residual samples remain below its eight-sample activation floor.
- 46 GameBubble config-validation tests and Logic 3 frozen/regression checks.
- GCC strict math/replay tests and MSVC production translation-unit/test build.

## Limitations

- The production traces are synthetic and short; they contain only seven
  scored intervals per direction.
- Bit 14's residual-correlation minimum evidence is not reached by those
  traces, so its zero ablation delta is inconclusive.
- Bits 11–13 and 16–20 are not wired; owner review is required before removing
  them from the mask or adding the proposed techniques.
- The CI job syntax-compiles the production GameBubble translation unit with a
  logger-only shim; it is not a full `windivert.vcxproj` build.
- No real CS2/Albion capture or in-game A/B has been run.
