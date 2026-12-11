# GameBubble unit tests

Run the standalone GameBubble regression tests from a Visual Studio Developer
PowerShell by executing:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The runner compiles and executes:

- The existing idle/reseed and Logic 3 dispatch-policy tests.
- The Logic 3 online-expert math tests, covering prequential expert scoring,
  regime classification, regime-specific online loss, contextual weighting, normalized share cap, frequency-based asymmetric quantile calibration with warm-up,
  invalid-candidate fallback, configured prediction bounds, and clearing pending
forecasts when switching away from Logic 3.

The Logic 3 tests call the same platform-independent math helpers used by the
production GameBubble path. GitHub Actions runs these tests with strict GCC
warnings and runs the same regression runner under MSVC on Windows. A direct compile of
the production GameBubble translation unit is currently blocked by its existing
include of `config/windivert_control_center.h`, which is not present in this
repository. The complete WinDivert project and live packet path still require a
separate Windows build and replay validation.
