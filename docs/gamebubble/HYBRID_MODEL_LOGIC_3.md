# GameBubble Hybrid Model Logic 3

**Status:** Implemented on `feat/gamebubble-hybrid-logic3`; Windows build and live-game validation pending.

## Selector contract

The IN/RX and OUT/TX selectors are numeric and independent.

| Value | OUT/TX | IN/RX |
|---:|---|---|
| `0` | Legacy / Pre64641ad | Legacy / Pre64641ad |
| `1` | Reset-based / Post64641ad | Reset-based / Post64641ad |
| `2` | Existing burst/change-point scheduling gate | Alias of reset-based; preserves the previous nonzero-BOOL behavior |
| `3` | Hybrid | Hybrid |

Existing values 0, 1 and 2 remain supported. The inbound selector was widened from BOOL to UINT32 so that 3 can be represented; numeric 0/1 behavior is unchanged, and inbound value 2 still selects the reset-based path as any nonzero BOOL did previously.

## Logic 3 behavior

Logic 3 calls the Post64641ad implementation once per packet. It does not call both packet handlers and does not update the same model twice.

It combines three source-verified behaviors:

1. **Reset-based current-sample model selection.** The Post path publishes the current Holt and Fast forecasts to the model-selection state before invoking adaptive selection. The Legacy path invokes the same selector before refreshing those candidate fields, so it can compare stale candidates from the preceding packet.
2. **Legacy timestamp-rollback continuity.** If the direction policy allows rollback continuity, Logic 3 ignores a backward timestamp without moving the last-arrival anchor or resetting the predictor. Logic 1 and the existing OUT mode 2 retain their original rollback behavior.
3. **Confidence protection.** Logic 3 forces the existing adaptive model selector and ensemble-disagreement guard on. Model selection still requires the configured minimum sample count, error evidence, improvement threshold and hysteresis. The disagreement guard only reduces confidence; it does not alter the forecast. A low-confidence or disagreeing forecast therefore becomes less likely to publish an eligible scheduling deadline.

Idle-gap handling, bounded reseeding, change-point rebase, per-direction model state, prediction bounds, optional Bayes/Long/PLL/Robust/AR2/LagPattern/Best-of features, and the final scheduler are otherwise reused from the existing Post path. Optional model components remain controlled by their existing config flags.

## Why no sequential dual-run

Running Pre and Post for the same packet would update shared per-flow state twice, distort sample/error counts, and risk publishing a deadline from a mixed state. Logic 3 instead combines the useful Legacy rollback policy with the Post path's current-candidate ordering and model-selection machinery in one pass.

## Other NP modules reviewed

- **`windivert_np_nodelay.c`:** this is primarily a per-port advisory profile cache. Its `WdnpNoDelayApplyToPacket` helper edits IPv4 TTL, DF and DSCP; it is not a cadence predictor or a packet wakeup scheduler. No call to that packet-edit helper was found in the Core or runtime packet path inspected for this change, so it is not wired into Logic 3.
- **`windivert_np_cadence.c`:** has a histogram/dominant-interval estimator and measurement-only preemption telemetry. The Core's gaming-flow fast path returns after GameBubble observation, before the generic Cadence path. GameBubble already has Holt, Fast, Long, PLL, Bayesian, robust, AR2, lag-pattern and model-selection state. Duplicating Cadence state for the same game flow would add another predictor without demonstrated benefit, so it is not mixed into Logic 3.
- **Deadline, BBR, shaper, fairness, CAKE/per-flow queue, FEC and other generic packet-policy modules:** the Core's recognized gaming-flow path observes the packet in GameBubble and forwards it directly before those packet-policy stages. They are not globally disabled or modified.
- **Runtime spin polling:** the OUT MT reader and IN Relay reader consume the corresponding GameBubble deadlines. Existing spin episode limits, CPU budgets, priorities and feedback remain unchanged. The Relay CAKE waitable-timer pacing path applies to queued CAKE packets; recognized gaming flows return before entering that queue.

No unrelated NP module is globally disabled. This avoids breaking non-game traffic and avoids changing packet ownership, forwarding, pacing or packet contents as part of a predictor-mode change.

## Tests and remaining validation

The standalone GameBubble math test now covers Logic 3 policy gates: hybrid mode identification, timestamp rollback continuity, forced adaptive model selection and forced disagreement guard. The test include was corrected to reference the repository's actual `include/np/windivert_np_gamebubble_math.h` location.

Still required before treating this as runtime-verified:

- Run `tests/run_gamebubble_idle_reseed_tests.ps1` with MSVC.
- Build the WinDivert project in the target Windows toolchain.
- Verify config loading for IN/OUT values 0, 1, 2 and 3, including old INI files with numeric 0/1.
- Run deterministic TX and RX streams for stable cadence, burst entry/exit, idle gaps and timestamp rollback; inspect model selection, confidence and deadline publication.
- Compare Logic 0, 1 and 3 with identical INI settings and the same capture/replay stream.
- Only then perform controlled in-game A/B tests.

Logic 3 changes local timing prediction and deadline eligibility. It cannot guarantee server-side hit registration, remove network RTT, or guarantee a gameplay advantage.
