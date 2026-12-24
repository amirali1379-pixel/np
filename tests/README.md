# GameBubble unit tests

Run the standalone GameBubble regression tests from a Visual Studio Developer
PowerShell by executing:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The runner compiles and executes:

- The existing idle/reseed and Logic 3 dispatch-policy tests.
- The Logic 3 online-expert math tests, covering prequential expert scoring,
  regime classification, regime-specific online loss, contextual weighting,
  normalized share cap, frequency-based asymmetric quantile calibration with
  warm-up, invalid-candidate fallback, configured prediction bounds, clearing
  pending forecasts, and the incumbent fallback's shadow-scoring recovery and
  3% / 16-sample hysteresis.

The Logic 3 unit tests call the same platform-independent math helpers used by
the production GameBubble path. The quantile-offset helper is unit-tested as a
math primitive but remains disabled in the production prediction path. GitHub Actions runs these tests with strict GCC
warnings and runs the same regression runner under MSVC on Windows. The Windows job also syntax-compiles the production GameBubble translation unit
using a CI-only no-op shim for `config/windivert_control_center.h`, which is
referenced by the source but absent from this repository. This validates the
translation unit's C syntax, not the missing logger integration. The complete
WinDivert project and live packet path still require a separate Windows build
and replay validation.

- The deterministic selector 1 vs selector 3 replay. It uses shared
  production pure helpers for Holt/Fast updates, Holt/Fast ensemble weights,
  confidence, calibration, disagreement protection, change-point detection,
  Logic 3 expert blending/latching and deadline arithmetic. It does not carry
  its own Holt/Fast implementation. It reports spin-window coverage and
  deadline miss categories, but does not invoke WdnpGameBubbleOnPacket.


## Logic 2 production-linked union tests

The same Windows regression runner also compiles the actual production
`np-c/windivert_np_gamebubble.c` translation unit with a test-only wrapper
around the config-parametrized Legacy shadow. It exercises selector 0 and
selector 2 through the real `WdnpGameBubbleOnPacket` entry point.

The Logic 2 checks cover:
- Raw-config selector-0 vs independent Legacy-shadow equivalence: both receive
  the same raw config; 832 TX/RX forecast and next-arrival comparisons.
- Production Logic 2 shadow vs selector 0 configured with the all-techniques-on
  effective config: bitwise forecast and next-arrival comparison after every
  packet across idle gaps, timestamp rollback, bursts and change points.
- Shared `Enable*` toggle invariance while the Legacy candidate participates
  in the published mixture.
- One-independent-expert publication, Post-path composite fallback behavior,
  and the best-expert override's pairwise loss separation.
- Per-bit ablation for wired bits 0–10, 14 and 15, with OUT/IN MAE, coverage,
  early and late deltas. Bits 11–13 and 16–20 are explicitly reported
  `NOT MEASURED`, not treated as implemented.
- A 40,000-packet L1 vs 14-expert Logic 2 per-packet cost measurement.

The Logic 2 production trace fixtures are short synthetic traces (seven scored
intervals per direction). They are useful for wiring and regression checks, not
for real-game accuracy claims. Bit 14's residual-autocorrelation correction
requires more evidence than these fixtures provide, so its zero short-trace
ablation delta is not proof of zero real-traffic value. The raw OUT/IN table,
full ablation output, config semantics and limitations are documented in
`logic2_unrestricted_union_work_order.md` and
`docs/gamebubble/LOGIC2_DESIGN.md`.

## Logic 3 production-helper replay and recorded CSV

The replay no longer contains a private Holt/Fast implementation. Production and
replay share the same platform-independent helpers for robust Holt updates,
Fast EWMA updates, prediction confidence, calibration EWMA, weighted Holt/Fast
forecasting, disagreement confidence protection, change-point detection,
Logic 3 expert blending, deadline arithmetic, and the incumbent-first
16-consecutive-sample hysteresis selector.
The Windows CI job also syntax-compiles the complete GameBubble translation
unit with the logger-only shim. Linking and invoking `WdnpGameBubbleOnPacket`
itself still requires the Windows runtime/dependency graph; this replay is the
explicit pure-prediction-step fallback, not a full packet-path harness.

Run from the repository root:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The replay executable runs synthetic stable-jitter, burst-entry/exit,
idle-to-burst (including a 500 ms idle gap), and noisy traces against both
`np_config.ini` and `np_config_cs2_low_latency.ini`. The checked-in `tests/gamebubble_trace_sample.csv` fixture exercises CSV
parsing, and `tests/gamebubble_trace_sample.log` exercises extraction of
`GB_TRACE` rows from mixed logger output under both GCC and MSVC CI. Each selector gets a fresh
state and identical timestamps. It reports final-forecast MAE, deadline
coverage, no-deadline, early-miss and late-miss percentages. The asserted
non-regressions are Logic 3 coverage >= Logic 1 coverage - 0.5 percentage
points and Logic 3 MAE <= 1.02 * Logic 1 MAE.

### Recorded trace CSV

Optional offline capture replay:

    $replayExe = Join-Path $env:TEMP "gamebubble-idle-reseed-tests\gamebubble_logic3_replay_test.exe"
    & $replayExe --csv cs2_trace.csv

Omitting `--config` runs the capture against both `np_config.ini` and
`np_config_cs2_low_latency.ini`. Pass `--config profile.ini` to run only one
profile.
    & $replayExe --csv cs2_trace.log --config np_config_cs2_low_latency.ini

CSV is UTF-8 text with a header and one packet arrival per row. The parser
also accepts a mixed logger file and extracts `GB_TRACE,arrival_us=...,direction=...`
records directly, ignoring unrelated logger lines. Example CSV:

    timestamp_us,direction
    1734000000123456,tx
    1734000000127890,rx
    1734000000139012,outbound
    1734000000142345,inbound

`timestamp_us` is an unsigned absolute timestamp in microseconds. Direction
accepts `tx`/`outbound` or `rx`/`inbound`. Timestamps are replayed in file
order independently for each direction; capture one flow per direction (or
pre-filter the CSV to one flow) because this format intentionally does not
invent a flow identifier.

To capture a live UDP arrival trace, build the client with
`WDNP_GB_TRACE_ARRIVALS` defined. The optional `GB_TRACE` trace-level log line
emits `arrival_us`, direction and selector. Replay the resulting mixed log
directly with the same `--csv` option. The flag is disabled in normal builds
and adds no INI key.


## GameBubble traffic-memory capture and offline build

Set `[GameBubble] TrafficTraceEnabled=1` to record metadata-only GBTR
sessions. Pattern Memory inbound/outbound modes remain independent and may stay
`0`; trace capture does not enable prediction or change Logic 0/1/2/3.

The recorder writes `traffic-trace-*.bin` beside the configured trace
directory. On orderly Relay shutdown, `WinDivertClose` releases the NP handle
and the trace writer flushes its footer. A forced process termination cannot
run shutdown handlers; `tools/gbmem_format.py` therefore recovers complete
records from a footerless trace, warns that the session was recovered, and
drops an incomplete trailing record. The offline builder records recovered
session names in a sibling `.recovered.json` metadata file.

The DLL writes best-effort startup/shutdown diagnostics to
`gbmem-status.txt` beside the loaded DLL. Failure to write this diagnostic
file does not affect NP, GameBubble, or packet processing.

Build a database explicitly from a trace folder; the builder never writes into
`PacketConfig` unless the caller explicitly supplies that output path:

    .\tools\gbmem_build.ps1 -TraceDirectory "C:\\NP Traces" -ConfigPath ".\\np_config.ini" -OutputPath "C:\\NP Data\\traffic-memory.gbpm"

The script requires Python 3 on PATH, reads the four PatternMemory training
thresholds from the selected config, and prints Session, Burst and eligible
node counts. It does not change the runtime Pattern Memory mode.

Recovery regression tests run with:

    python -m unittest tools.tests.test_gbmem_format tools.tests.test_gbmem_rebuild -v


The GitHub snapshot intentionally omits the user's local-only WinDivert source
and header bodies. Windows CI therefore runs the project inventory gate and
expects exit code 2 rather than linking a DLL against empty placeholders.
That result is an inventory limitation, not a successful production DLL build.
Windows CI runs the production trace-writer component under MSVC for both
orderly shutdown (footer present) and forced process termination (footer
absent, complete records recovered). The complete WinDivert DLL build and
Gateway end-to-end close-path test still require the user's complete Windows
checkout, because this GitHub snapshot does not contain the local-only bodies.
