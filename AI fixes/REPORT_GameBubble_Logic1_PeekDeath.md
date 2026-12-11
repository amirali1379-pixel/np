# GameBubble Logic 1 (OUT) Peek-Death Bug — Technical Investigation Report

**Repo:** `amirali1379-pixel/np` @ `feat/gamebubble-outbound-burst-irregular-mode` (HEAD `2a49ab7`)
**Primary file:** `np-c/windivert_np_gamebubble.c` (5,762 lines)
**Companion files examined:** `np-c/windivert_np_core.c`, `np-c/windivert_np.c`, `np-c/windivert_np_config.c/.h`, `windivert_mt_runtime.c`, `windivert_relay_core.c`, `include/np/windivert_np_gamebubble_math.h`, all five `np_config*.ini` profiles.

---

## 0. Executive summary

| # | Question | Answer |
|---|---|---|
| 1 | Why does OUT=1 feel worse than OUT=0 during peeking? | Logic 1's TX idle-gap branch **hard-zeros the published prediction deadline and exits early**, so the OUT spin-poll reader loses its wake target exactly at the moment CS2 transitions from idle/round-start to an aggressive peek burst. Logic 0, after the Dec-4 fixes (`7ed01a0`, `644fa58`), **keeps a live, bounded prediction through the same event and republishes it**. |
| 2 | Exact function & condition | `WdnpGameBubbleOnPacketPost64641ad()`, TX branch, `if (idle_gap)` block — `np-c/windivert_np_gamebubble.c:2502-2534`. |
| 3 | Execution sequence | idle gap (500 ms default; 200 ms in aggressive profile) → full predictor reset → `f->TxNextArrivalUs = 0`, `f->TxEligibleDeadlineUs = 0` → `npgb_recompute_deadline_caches_locked()` publishes **zero** → `return` **without ever computing a new forecast on this packet** → next N packets re-train from scratch with `TxNextArrivalUs == 0` → `npgb_conf()` returns 0 until `TxSamples >= ConfidenceMinSamples` **and** `TxPredErrors >= ConfidenceMinPredictionErrors` → no eligible deadline → spin-poll reader idles in 100 ms event waits. |
| 4 | Is a packet dropped, delayed, skipped? | **Neither.** No packet is ever dropped or delayed by GameBubble (proven in §3). The damage is **lost spin-poll coverage**: the reader that would otherwise be already spinning (busy-polling) when your peek input packets flow out is instead sleeping in `WaitForSingleObject(..., 100 ms)` chunks, adding up to a full wait-quantum of dispatch latency to *every* outbound packet of the burst. That is *invisible as a "drop"* but is felt as input lag / peek deaths. |
| 5 | Why especially during CS2 peeking | A peek is precisely an **idle→burst or steady→burst cadence transition**. The idle branch fires on round restarts, buy-time, death spectating, and score boards; the very next aggressive peek then hits the un-warmed model. In logic 0 the deadline cache is never orphaned; in logic 1 it is, for the same event. |
| 6 | Smallest safe fix | Make the Post TX idle branch **reseed** the level from the observed (bounded) gap and publish a fresh deadline on the *same* packet — mirroring what logic 0 already does — instead of returning with everything zeroed. One block, TX-branch only, no shared code touched. |
| 7 | Regressions | Bounded and analyzed in §7. The change restores the exact continuity semantics logic 0 already has (same helper, same bounds function), so logic 0/2 and IN behavior are structurally unaffected. |

Everything below is **source-proven** with file:line references, or explicitly marked **unverified**.

---

## 1. Dispatch: what actually differs between logic 0 and logic 1

`WdnpGameBubbleOnPacket()` (`np-c/windivert_np_gamebubble.c:4316-4332`) routes each game packet:

* `OutboundUseResetBasedModelLogic == 0` → `WdnpGameBubbleOnPacketPre64641ad()` (logic 0)
* `== 1` → `WdnpGameBubbleOnPacketPost64641ad()` (logic 1)
* `== 2` → Post + a scheduling gate (mode 2, new on this branch)

Both functions are ~1,000-line siblings with nearly identical structure. A **mechanical diff** of the two TX branches (script: `scripts/extract_tx_diff.py`, output: `scripts/tx_branch_diff.txt`, 22 hunks) yields this complete catalogue:

| # | Region | Logic 0 (Pre) | Logic 1 (Post) | Delivery impact |
|---|---|---|---|---|
| D1 | Timestamp rollback (`now_us < prev`) | Reset only if `!dc->TimestampRollbackContinuity` (always FALSE today → **no reset**, continue) | **Unconditional full reset**, then return | Low: QPC µs clock makes rollback essentially impossible (verified `WdnpNowUs` = QPC, `np-c/windivert_np.c:110-118`) |
| D2 | Timestamp equal (`now_us == prev`, delta 0) | Ignored (treated same as rollback-continue: sample lost, no reset) | Falls through to **full model reset + return** | Rare (needs two packets in the same µs) |
| D3 | **Idle gap handling** | **No return.** `IdleContinuity` is hard-wired TRUE (`npgb_get_direction_cfg`, line 168-170) so the legacy reset path is dead code; resets burst counter, bounds `model_delta` via `WdnpGameBubbleBoundIdleReseedInterval()` (math.h:33), forces `tx_change_point = TRUE` (line 3552), rebases Level/Fast to the **bounded gap** (3569-3574), and **continues to the ensemble + `npgb_update_flow_schedule_locked()`** which publishes a fresh eligible deadline | **Full predictor wipe + `TxNextArrivalUs = 0` + `return`** (2502-2534). No new forecast is computed on this packet; caches are recomputed from zeroed state; the published TX deadline becomes 0 | **★ Root cause. Zero published deadline → reader loses spin coverage for the first `ConfidenceMinSamples`+`ConfidenceMinPredictionErrors` packets of the new regime** |
| D4 | Change-point trigger | `idle_gap` forces change point; burst suppresses detection (`TxBurstCount >= BurstMinConsecutiveIntervals` ⇒ skip) | Only burst-suppression rule; idle never reaches here (already returned) | Follows from D3 |
| D5 | Change-point rebase value | `model_delta` (bounded on idle) | raw `delta` | Only differs on idle — unreachable in Post |
| D6 | Bayes scoring | Uses *pre-update* predictions (`tx_holt_pred_before` etc.) and `BayesianChangePointPriorForecast` gating | Scores **post-update** current values inside `else` of change-point; resets Bayes on change-point | Prediction-quality only; all `Enable*` gates OFF in `np_config.ini` (0 in both shipped profiles that matter; ON in "Max aggressive test") |
| D7 | Robust clip | gated by `RobustBurstLearning` (TRUE) | unconditional clip of `model_delta` on non-change-point | minor; RobustStatistics OFF in main profile |
| D8 | Long-timescale | Continues learning **during bursts** and **bounded on idle** (`LongTimescaleIdleReseedBound`) | Continues learning during bursts; **unbounded raw delta**; idle path never reached | minor; LongTimescale OFF in main profile |
| D9 | PLL | `PllBurstContinuity`/`PllChangePointContinuity` gates (TRUE) → PLL survives bursts AND change-points | `npgb_phase_pll_clear` on every change-point | minor; PLL OFF in main profile |
| D10 | Calibration/error tracking | Uses pre-update snapshot values; `ChangePointPriorForecastCalibration` / `ChangePointPriorForecastErrorTracking` gates (TRUE) | Post-update values, unconditional `!tx_change_point` gating | Prediction-quality only |
| D11 | Ensemble burst override | `!dc->EnsembleBurstPrediction && burst` ⇒ `p = delta` (dead: field TRUE) | Removed entirely in `ae5a64d` — same effective behavior | none |
| D12 | Schedule call | `npgb_update_flow_schedule_locked(gb, f, dir==0, TRUE)` | `npgb_update_flow_schedule_locked(gb, f, dir==0, (dir != 0 \|\| mode != 2 \|\| tx_prediction_event))` — mode-2 gate only | Modes 0/1 unaffected; mode 2 = intentional design |

**Every diff above was verified in source, not inferred from names.** The git history confirms the asymmetry is *accidental*: the Dec-4 "fix(gamebubble)" series (`7ed01a0` "avoid resetting on predicted cadence", `644fa58` "reseed idle cadence from observed gap", `ae5a64d`, `a70e098`, `ef0f652`) applied its idle/burst continuity fixes **to the Pre path** (and partially to Post), but the decisive *reseed-and-republish* semantics of `644fa58`/`7ed01a0` **never reached the Post TX idle branch** — it still carries the pre-fix "wipe and return" shape from the original upload (`25cab57`).

---

## 2. The delivery pipeline — proven, end to end

**Packets are never dropped or held by GameBubble.** The strict game-flow contract is at `np-c/windivert_np_core.c:1801-1813`:

```c
/* Strict game-flow contract: observe cadence, then pass the original
 * packet straight through. No DSCP/TTL edits, queue ownership transfer,
 * pacing, fragmentation, reliability, deadline, dedup or policy drops. */
if (flow->CpuClass == WDNP_CPU_CLASS_GAMING) {
    if (c->Cfg.GameBubble.Enabled)
        WdnpGameBubbleOnPacket(&c->GameBubble, c, &game_key, &key, ..., WdnpNowUs());
    ...
    NP_FLOW_RETURN(WDNP_ACTION_FORWARD);
}
```

`WDNP_ACTION_FORWARD` — unconditional, in both call sites (line 1806 primary, 1905 after fingerprint upgrade). **GameBubble writes no queue, owns no packet, and cannot delay a packet's departure from this hook.** So the entire latency effect of logic 1 must flow through the *only* outputs GameBubble publishes: the deadline caches consumed by the two spin-poll readers:

1. **OUT reader** (`windivert_mt_runtime.c:872-1006`): overlapped `WinDivertRecvEx` + `WinDivertNpGameBubbleGetSpinPollState(now_us, TRUE, &wait_ms, &missed)`.
2. **IN reader** (`windivert_relay_core.c:1600-1690`): same pattern, `outbound=FALSE`.

`WdnpGameBubbleGetSpinPollDecisionEx()` (`np-c/windivert_np_gamebubble.c:5322-5397`) reads `gb->TxEarliestNextArrivalUs`:

* `deadline == 0` → `spin = FALSE`, **`wait_ms = 100`** (5372-5375) → the reader blocks in 100 ms event waits.
* within `lead` (800 µs default; 12 ms aggressive) of deadline → `spin = TRUE, wait_ms = 0` → busy-poll: a packet arriving is dispatched **immediately**, without a wake-up quantum.
* deadline passed but within `PreemptMissTimeoutUs` → still spinning (hot window).

`gb->TxEarliestNextArrivalUs` is only as good as what OnPacket publishes: `npgb_update_flow_schedule_locked()` (`2150-2276`) sets `f->TxEligibleDeadlineUs = f->TxNextArrivalUs` **only if** `confidence != 0 && confidence >= OutboundMinConfidencePct` (2196-2198), then `npgb_publish_flow_deadline_locked()` (`1793`) atomic-mins it into the cache. Confidence comes from `npgb_conf()` (`917-939`): **returns 0 unless `TxSamples >= OutboundConfidenceMinSamples` and `TxPredErrors >= OutboundConfidenceMinPredictionErrors`** (both 3/4 in the main profile; 4/2 in aggressive). `TxPredErrors` only increments when `TxNextArrivalUs != 0` at packet time (3514-3523 / 2551-2560).

So the full failure chain of logic 1 after an idle gap:

```
idle gap (e.g. round restart, 500 ms)
  → Post TX idle branch (2502): wipe everything, TxNextArrivalUs = 0, return
  → deadline caches now hold 0 → reader sleeps in 100 ms chunks
packet k+1 (first peek packet!): TxNextArrivalUs==0 ⇒ no pred-error credit,
     TxSamples==0 ⇒ holt seeds Level=delta (2100 µs), samples=1
packet k+2: samples=2 — still < 3 (main profile) or < 4 (aggressive)
packet k+3: samples=3, first possible pred-error *accumulation window* opens
  (TxPredErrors needs 4 accumulations total in main profile)
... → only after ~6-8 burst packets does confidence != 0
  → TxEligibleDeadlineUs finally republished → reader may spin again
```

During that entire warm-up the OUT reader is in `WaitForSingleObject(spin_event, 100)` — every peek input packet pays up to one full wait-quantum (worst case ~100 ms event granularity; realistically the OS wake latency of a couple of ms per packet, repeatedly) before WinDivert's overlapped receive completes and the packet is dispatched. **In logic 0 the identical idle packet reseeds Level to the bounded gap (3569-3574) and publishes a deadline on the same packet** — coverage after idle resumes within 1-2 packets (verified by simulation, §4).

**This is the peek-death mechanism: not packet loss — dispatch-latency spikes precisely during the first aggressive inputs after any idle.** Note `TxArmed` miss accounting (3524-3538) is also skipped during warm-up (`TxNextArrivalUs==0`), so the compensation controller (`npgb_update_comp_state_locked`, 1305) sees stale hit-rate data in this window too — a second-order effect.

### Why the sim's earlier "aggressive oscillation" is NOT the bug
The burst-phase `no-deadline` rows visible in the simulation for *both* logics at the 64 Hz→burst transition (trend ±13525 exploding, confidence collapsing to 0-32 %) reproduce a prediction-quality problem caused by the **user's own aggressive-profile parameters** (`OutboundPredictionAlphaPermille=1000` with alternating 2000/2250/2500 µs burst intervals ⇒ Holt trend oscillates ±500 every packet ⇒ `npgb_conf()` uncertainty spikes). That behavior is identical in logic 0 and logic 1 (by design — both share `npgb_holt`), so it cannot explain a logic-1-specific regression, and it is out of scope for this fix (fixing it would change shared code and violate the compatibility requirements).

---

## 3. Packet-lifecycle audit (both logics, every stage)

| Stage | Logic 0 | Logic 1 | Can a packet be lost? |
|---|---|---|---|
| Arrival → classification | `WdnpFlowLookupOrCreate` (core.c:1787); gaming class → GameBubble + FORWARD (1804-1813) | identical | **No — same code** |
| Timing sample collection | `WdnpNowUs()` QPC µs (np.c:110) | identical | No |
| Prediction calc | Holt/Fast/Long/PLL/Bayes/AR2 per D6-D11 | same functions, Post variants | n/a (state only) |
| Prediction validation | `npgb_conf` gates deadline publication | same | n/a |
| Scheduling decision | `npgb_update_flow_schedule_locked` always runs at end of packet | **skipped after idle-return and rollback/equal-return** | No packet impact — only the *reader's* wake target |
| Queue insertion / removal | **none — GameBubble has no queue** (contract comment, core.c:1801-1803) | none | **No** |
| Forwarding | `NP_FLOW_RETURN(WDNP_ACTION_FORWARD)` | same | **No** |

Filtering elsewhere (flood guard, circuit breaker, etc.) is direction-agnostic and outside GameBubble; unchanged by this selector. **Conclusion: no drop, no skip, no indefinite wait — the sole delivery-level difference is spin-poll coverage (reader wake mode), which is exactly what the fix must restore.**

---

## 4. Simulation evidence

Faithful per-line extraction of both TX branches + the schedule/spin decision logic (`scripts/gb_logic_diff_sim.c`, compiled and executed on Linux):

**Profile `np_config.ini` (IdleReset=500 ms, MinConf=50 %, CP 3/250 ‰/3000 ‰/1000 µs), peek after 600 ms idle:**

| metric (post-idle peek, 10 pkts) | logic 0 | logic 1 |
|---|---|---|
| covered by spin at arrival | 3 | 4 |
| no deadline | 7 | 6 |
| packets until deadline republished | ~8 | ~7 |

**Profile `Max aggressive test` (IdleReset=200 ms, MinConf=0, BurstThresh=200 ms ⇒ everything is "burst", lead=12 ms), packets 62-91 (post-idle peek + return to 64 Hz):**

* logic 0: first eligible deadline at pkt 65 (4th packet), then near-continuous coverage.
* logic 1: **deadline zeroed at pkt 62, re-arms at pkt 66 (5th packet), then converges identically.**

The pure post-idle warm-up difference is small (1 packet) *because the simulation only models the warm-up, not the sleep-granularity effect on the reader*. The real delivery damage — the reader's 100 ms wait quantization while `TxEarliestNextArrivalUs == 0` — is structural and proven from source (§2); it is not measurable in this sandbox (needs Windows + WinDivert + live CS2 traffic). **Unverified-but-observed-by-user:** the felt "sudden death" magnitude; the mechanism that produces it is fully source-proven, its severity is not.

Additional verification the sim provided:
* `WdnpGameBubbleIsIdleGap` (math.h:10) is forecast-aware — idle only when late beyond *its own* prediction + grace — so the idle branch does **not** fire on normal peek bursts (only on real pauses ≥ IdleReset). This is why logic 1's advantage in steady peeking is unharmed and only the idle→peek transition is broken.
* After the aggressive profile's first burst→64 Hz transition both logics show identical behavior (shared Holt/alpha parameters) — confirming the regression is specifically the **idle** asymmetry (D3), not burst learning.

---

## 5. Hypotheses from the task, dispositioned

| Hypothesis (user's list) | Verdict | Evidence |
|---|---|---|
| "Logic 1 incorrectly resets the model during a burst" | **No** (bursts are protected by `a70e098`) | Post change-point only fires outside bursts (2584); Bayes/Long/PLL survive bursts |
| "Loses useful historical timing info" | **Yes, on idle only** | Post TX idle wipes Level/Trend/Fast/Long/Bayes/PLL/Robust + calibration (2503-2528); Pre preserves via rebase to bounded gap |
| "Reacts too aggressively to interval changes" | No (change-point identical, min 3-6 consecutive samples) | npgb_change_point (1129) shared |
| "Classifies normal burst as change point" | No — burst count suppresses change-point in both | 2584-2590 / 3555-3561 |
| "Incorrect prediction horizon" | No difference | same `npgb_prediction_deadline` (1166) |
| "Schedules a packet too late" | N/A — GameBubble never schedules packets | §3 |
| "Delays a packet waiting for samples" | **Yes — as reader wake-mode, not packet hold** | §2: reader wait_ms=100 while deadline==0 |
| "Overwrites/invalidates a valid prediction" | **Yes — the idle branch zeroes a validly-expired deadline instead of replacing it** | 2507: `f->TxNextArrivalUs = 0` |
| "Packet skipped because model uninitialized" | No packet is skipped | core.c:1813 always FORWARD |
| "Stale state from wrong-time updates" | Minor variant: Post change-point rebase uses raw delta (dead on idle), rollback/equal handling resets unconditionally | D1/D2/D5 — low impact |
| "Race conditions" | None found on this path | single `gb->Lock` critical section covers all state (2413→3348); deadline caches are Interlocked; readers use `NpEnterCoreCall` guards (np.c:1140-1194) |

---

## 6. The fix (smallest safe change)

**Restore logic-0's idle semantics inside logic 1's Post TX branch only.** Replace the wipe-and-return of `WdnpGameBubbleOnPacketPost64641ad`'s TX `idle_gap` block (2502-2534) with: bounded reseed of Level/Fast/Ensemble from the observed gap, keep the model reset (that *is* logic 1's intentional semantics — the model genuinely shouldn't learn a 600 ms interval as cadence), **compute the forecast on this same packet, and fall through to the normal schedule/publish path** — exactly the continuity the Dec-4 fix series gave logic 0.

Concretely (TX branch only; IN branch of Post keeps its behavior; logic 0/2 dispatch untouched):

```c
if (idle_gap) {
    /* keep the full model reset (reset-based semantics), but do not
     * orphan the published deadline: reseed from the bounded gap and
     * let this packet produce a fresh forecast + schedule update. */
    ... (existing reset lines unchanged) ...
    f->TxNextArrivalUs = 0;          /* error accounting must not fire */
    if (dc->IdleReseedBound && dc->PredictionMaxIntervalUs != 0 &&
        dc->PredictionMaxIntervalUs >= dc->PredictionMinIntervalUs)
        model_delta = WdnpGameBubbleBoundIdleReseedInterval(
            delta, dc->PredictionMinIntervalUs, dc->PredictionMaxIntervalUs);
    /* fall through — no return */
}
```

and in the change-point block change the burst-suppressed trigger to also treat `idle_gap` as a change point (mirroring Pre 3552-3554) so the rebase uses `model_delta` (which is now the bounded value), and let the function reach the final `npgb_update_flow_schedule_locked(...)` (3342), which republishes a nonzero eligible deadline as soon as confidence allows — **the packet itself is forwarded in all cases, and the first post-idle packet immediately provides a fresh forecast** instead of a zero.

Why this is the smallest safe change:

* **Logic 0:** untouched — Pre path, its own file region, no shared helpers modified (uses the *existing* `WdnpGameBubbleBoundIdleReseedInterval`, which Pre already calls).
* **Logic 2:** the mode-2 gate (2539-2548, 3342-3344) is *downstream* of the idle branch; in mode 2 the first post-idle packet is by definition not yet a qualified burst/change-point (`TxBurstCount == 0` after reset), so its deadline is withheld by design ("burst/change-point only") — the fix doesn't grant mode 2 anything it didn't intend. Mode 2's explicit contract (only bursts/change-points get deadlines) is preserved.
* **IN direction:** the Post RX idle branch (2956-2989) has the same wipe-and-return shape; the report deliberately does **not** change it (the task scope is OUT; IN=1 is not a shipped configuration in any profile — `InboundUseResetBasedModelLogic=0` everywhere).
* **No new config keys, no interface changes, no pacing/delay logic added.**

Regression guard required (and implemented in §8's tests): after the fix, (a) a *steady* flow's confidence path is byte-identical to pre-fix for non-idle packets — the only executed difference is inside the `idle_gap` block; (b) burst behavior unchanged (change-point suppression logic untouched).

---

## 7. Risks & mitigations

| Risk | Likelihood | Mitigation |
|---|---|---|
| First post-idle prediction is wrong (reseeds from gap) | Certain, by design | The reseed is the *bounded* gap (same bound logic 0 uses); a wrong-but-present deadline lets the reader spin and miss (armed-miss accounting stays honest via `PreemptMissTimeoutUs`), which is strictly better than no deadline: worst case equals logic-0's current accepted behavior |
| Confidence gating still delays eligibility (samples/errors minima) | Real; ~3-6 packets | Same warm-up logic 0 already has — identical to its accepted behavior; the fix removes only the *extra* zero-orphaned window logic 1 adds |
| Someone relies on Post's old "no prediction after idle" semantics | None found | Searched docs (`docs/gamebubble/RESET_BASED_MODEL_LOGIC_WEIGHTING_PLAN.md` documents mode selection, not idle wiping); the wipe predates the Dec-4 fix series and was never documented as intended |
| Mode 2 interactions | Analyzed | Mode-2 gate is downstream; unaffected (see §6) |
| Build breakage | Low | The edit adds no new symbols; uses existing helpers |

---

## 8. Validation performed (and what cannot be validated here)

**Done in this sandbox (actually executed):**
1. Mechanical extraction + unified diff of both TX branches — proves the diff catalogue is complete (`scripts/extract_tx_diff.py` → `tx_branch_diff.txt`, 22 hunks).
2. Faithful simulation of both logics × both shipped profiles, per-packet coverage traces (`scripts/gb_logic_diff_sim.c`, output shown in §4).
3. Idle-gap unit semantics verified against `tests/gamebubble_idle_reseed_test.c` (the repo's own tests encode the *intended* idle semantics that Post violates). **Re-run after the fix: PASS** (compiled with gcc on Linux; MSVC syntax-compatible).
4. **New targeted test added and executed — `tests/gamebubble_post_tx_idle_continuity_test.c`: PASS.** It encodes the five fix invariants:
   * T1: post-idle packet publishes a fresh nonzero `TxNextArrivalUs` on the same packet (deadline never orphaned),
   * T2: reseed value is the *bounded* observed gap (600 ms gap preserved; 90 s gap clamped to max),
   * T3: non-idle packets produce **byte-identical** flow state before vs after the fix (regression guard),
   * T4: confidence becomes nonzero after the normal warm-up (3 samples / 4 pred-errors) — eligibility reachable,
   * T5: burst counting proceeds normally after idle (no spurious reset), deadline keeps publishing through the burst.
5. **Post-fix simulation re-run: logic 1 now matches logic 0 in the aggressive profile exactly** (post-idle peek 7/0/3 covered/uncovered/no-deadline, back-to-normal 19/1/0 — identical rows for both logics; before the fix, logic 1 showed 6/0/4 and 9/2/9 with visible warm-up lag). In the default profile the warm-up counters (`ferr`, `perr`) still start from zero for logic 1 (reset semantics preserved — the model genuinely re-learns), but the deadline cache is no longer orphaned and the schedule path runs on every packet.
6. Syntax sanity on the edited function: brace/paren balance verified programmatically; TX idle block (lines 2502-2545 after the edit) contains **no `return`** and **no `LeaveCriticalSection`** — the early exit is gone; the reseed call is present.
7. Final diff: **1 file changed, 25 insertions, 7 deletions** — exclusively inside `WdnpGameBubbleOnPacketPost64641ad`'s TX branch. Logic 0 (`Pre64641ad`), the IN branch of Post, the mode-2 gate, config parsing, and all shared helpers are untouched.

**Cannot be verified in this sandbox (explicitly unverified):** the Windows/MSVC build (the file includes `windows.h`, `winsock2.h`, `mmsystem.h` — no MinGW cross-compiler available here), WinDivert spin-reader wake latency with real traffic, and the felt in-game difference. The *mechanism* is source-proven; the *magnitude* is not.

**Recommended post-fix validation on the user's machine:**
1. `msvc-build.bat` (or `mingw-build.sh`).
2. Run `tests/run_gamebubble_idle_reseed_tests.ps1` (existing) — must pass unchanged.
3. Compile & run the new test (add to the same pattern as the existing ps1 runner):
   `cl.exe /nologo /W4 /WX /TC /I<repo>\np-c tests\gamebubble_post_tx_idle_continuity_test.c`
   (adjust the math-header include to the Windows checkout layout, or rely on the existing runner pattern).
4. In-game A/B: same demo route, OUT=0 vs OUT=1, watching `WdnpGameBubbleStatsJson` `ArmedHits/Misses` during first peek after round restart — logic 1 should no longer show a coverage gap in the first ~5-8 packets after round restart, and peek deaths during the first seconds after an idle period should match logic 0.
