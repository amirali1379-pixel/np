# GameBubble unit tests

Run the standalone idle/reseed regression tests from a Visual Studio Developer
PowerShell by executing:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The tests cover two production rules:
- A flow is not reset merely because its observed interval exceeds the fixed idle
  threshold when the packet arrived within the previous prediction plus grace.
- Idle reseeding preserves the observed interval inside configured bounds and
  clamps only values outside those bounds.
