# GameBubble unit tests

Run the standalone idle/reseed regression tests from a Visual Studio Developer
PowerShell by executing:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The tests cover two production rules:
- Once a flow has a forecast, an interval above IdleResetMs is not an idle reset
  unless the packet is later than that forecast by more than the same grace.
- During warm-up, without a prior forecast, observed intervals are retained as
  cadence evidence. Idle reseeding preserves the observed interval within
  configured bounds and clamps only values outside those bounds.
