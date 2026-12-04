# GameBubble unit tests

Run the standalone idle-reseed regression tests from a Visual Studio Developer
PowerShell by executing:

    .\tests\run_gamebubble_idle_reseed_tests.ps1

The test includes the same platform-independent helper used by the production
GameBubble predictor. It checks that an observed idle gap is preserved inside
the configured prediction bounds and clamped only when it falls outside them.
