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

After the selected algorithm has completed its normal model combination and optional forecast refinements (Bayesian/ensemble, best-of, adaptive selection, lag-pattern, AR2, and applicable fallbacks), apply the level to the resulting model forecast before publishing the next-arrival prediction.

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

The Legacy and Reset-based implementations intentionally differ. In particular, the Legacy path has configurable burst-continuity behavior (Bayesian, robust, long-timescale, PLL and ensemble burst controls), while the Reset-based path has stricter reset/burst handling in several of those areas.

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
7. Existing burst-continuity and reset controls retain their original meaning.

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
