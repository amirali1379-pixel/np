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
