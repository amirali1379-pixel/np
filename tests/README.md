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

The Logic 3 tests call the same platform-independent math helpers used by the
production GameBubble path. GitHub Actions runs these tests with strict GCC
warnings and runs the same regression runner under MSVC on Windows. The Windows job also syntax-compiles the production GameBubble translation unit
using a CI-only no-op shim for `config/windivert_control_center.h`, which is
referenced by the source but absent from this repository. This validates the
translation unit's C syntax, not the missing logger integration. The complete
WinDivert project and live packet path still require a separate Windows build
and replay validation.

- The deterministic synthetic Logic 1 vs Logic 3 math replay across stable jitter,
  burst entry/exit, idle-to-burst and noisy traces. It still uses a test-local
  Holt/Fast simulation and an error-threshold eligibility proxy; it does not
  drive WdnpGameBubbleOnPacket or measure real spin-window coverage. Treat it
  only as a math-level regression test, not production-path evidence.


## Logic 3 production-helper replay and recorded CSV

The replay no longer contains a private Holt/Fast implementation. Production and
replay share the same platform-independent helpers for robust Holt updates,
Fast EWMA updates, prediction confidence, calibration EWMA, weighted Holt/Fast
forecasting, Logic 3 expert blending, and the incumbent hysteresis selector.
The Windows CI job also syntax-compiles the complete GameBubble translation
unit with the logger-only shim. Linking and invoking `WdnpGameBubbleOnPacket`
itself still requires the Windows runtime/dependency graph; this replay is the
explicit pure-prediction-step fallback, not a full packet-path harness.

Run from the repository root:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The replay executable runs synthetic stable-jitter, burst-entry/exit,
idle-to-burst (including a 500 ms idle gap), and noisy traces against both
`np_config.ini` and `np_config_cs2_low_latency.ini`. Each selector gets a fresh
state and identical timestamps. It reports final-forecast MAE, deadline
coverage, no-deadline, early-miss and late-miss percentages. The asserted
non-regressions are Logic 3 coverage >= Logic 1 coverage - 0.5 percentage
points and Logic 3 MAE <= 1.02 * Logic 1 MAE.

### Recorded trace CSV

Optional offline capture replay:

    .\tests\gamebubble_logic3_replay_test.exe --csv cs2_trace.csv --config np_config_cs2_low_latency.ini

CSV is UTF-8 text with a header and one packet arrival per row:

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
emits `arrival_us`, direction and selector. It is disabled in normal builds
and adds no INI key.
