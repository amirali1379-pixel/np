$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $env:TEMP "gamebubble-idle-reseed-tests"
$exe = Join-Path $buildDir "gamebubble_idle_reseed_test.exe"
$obj = Join-Path $buildDir "gamebubble_idle_reseed_test.obj"

New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

function Resolve-GameBubbleProfile([string]$Name) {
    # Current branch stores the runnable profiles at repository root.
    # Also accept the historical PacketConfig layout so older working copies
    # can run the same test without copying or renaming INI files.
    $candidates = @(
        (Join-Path (Join-Path $repoRoot "PacketConfig") $Name),
        (Join-Path $repoRoot $Name),
        (Join-Path (Join-Path $PSScriptRoot "fixtures") $Name)
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }
    return $null
}

Push-Location $repoRoot
try {
    & cl.exe /nologo /W4 /WX /TC "/I$repoRoot\np-c" "$PSScriptRoot\gamebubble_idle_reseed_test.c" "/Fo$obj" "/Fe$exe"
    if ($LASTEXITCODE -ne 0) {
        throw "MSVC compilation failed with exit code $LASTEXITCODE"
    }

    & $exe
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble idle-reseed tests failed with exit code $LASTEXITCODE"
    }

    # Link the real production GameBubble translation unit into a Windows
    # executable. This is a feasibility gate for the selector-0 vs shadow
    # differential harness; it deliberately does not claim forecast parity.
    $productionShimRoot = Join-Path $buildDir "production-link-shim"
    $productionShimConfig = Join-Path $productionShimRoot "config"
    New-Item -ItemType Directory -Force -Path $productionShimConfig | Out-Null
    @"
#define CC_LOG_INFO 1
#define CC_LOG_ERROR 2
#define CC_LOG_TRACE 3
#define WdxControlLogAt(...) ((void)0)
"@ | Set-Content -Encoding ascii (Join-Path $productionShimConfig "windivert_control_center.h")
    $productionObj = Join-Path $buildDir "windivert_np_gamebubble_link.obj"
    $probeObj = Join-Path $buildDir "gamebubble_production_link_probe.obj"
    $productionLinkExe = Join-Path $buildDir "gamebubble_production_link_probe.exe"
    $productionLinkSource = Join-Path $PSScriptRoot "gamebubble_production_link_probe.c"
    & cl.exe /nologo /W4 /TC /DWDNP_GB_TEST_HOOKS /c "/I$productionShimRoot" "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "$repoRoot\dll\np\windivert_np_gamebubble.c" "/Fo$productionObj"
    if ($LASTEXITCODE -ne 0) {
        throw "Production GameBubble translation-unit compilation failed with exit code $LASTEXITCODE"
    }
    & cl.exe /nologo /W4 /WX /TC /c "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "$productionLinkSource" "/Fo$probeObj"
    if ($LASTEXITCODE -ne 0) {
        throw "Production GameBubble link-probe source compilation failed with exit code $LASTEXITCODE"
    }
    $productionLinkObjects = @($probeObj, $productionObj)
    $productionHelperObjects = @()
    foreach ($helper in @("windivert_np_gamebubble_memory.c", "windivert_np_gamebubble_trace.c", "windivert_np_gamebubble_memory_trainer.c", "windivert_np_gamebubble_trainer_core.c")) {
        $helperSource = Join-Path $repoRoot "dll\np\$helper"
        if (Test-Path -LiteralPath $helperSource) {
            $helperObject = Join-Path $buildDir ([IO.Path]::GetFileNameWithoutExtension($helper) + "_link.obj")
            & cl.exe /nologo /W4 /TC /DWIN32_LEAN_AND_MEAN /c "/I$productionShimRoot" "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "/I$repoRoot\include\config" $helperSource "/Fo$helperObject"
            if ($LASTEXITCODE -ne 0) {
                throw "Production GameBubble helper compilation failed ($helper) with exit code $LASTEXITCODE"
            }
            $productionLinkObjects += $helperObject
            $productionHelperObjects += $helperObject
        }
    }
    & link.exe $productionLinkObjects /OUT:"$productionLinkExe" winmm.lib bcrypt.lib
    if ($LASTEXITCODE -ne 0) {
        throw "Production GameBubble translation-unit link probe failed with exit code $LASTEXITCODE"
    }
    & $productionLinkExe
    if ($LASTEXITCODE -ne 0) {
        throw "Production GameBubble translation-unit link probe failed at runtime with exit code $LASTEXITCODE"
    }
    Write-Host "PASS: production GameBubble translation unit links into a Windows test executable (link feasibility only)"

    $configValidationSource = Join-Path $PSScriptRoot "gamebubble_config_validation_test.c"
    $configValidationExe = Join-Path $buildDir "gamebubble_config_validation_test.exe"
    $configValidationObj = Join-Path $buildDir "gamebubble_config_validation_test.obj"
    & cl.exe /nologo /W4 /WX /TC "$configValidationSource" "/Fo$configValidationObj" "/Fe$configValidationExe"
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble config validation test compilation failed with exit code $LASTEXITCODE"
    }
    & $configValidationExe
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble config validation tests failed with exit code $LASTEXITCODE"
    }

    # Exercise the real production entry point, not only the portable validator.
    # windivert_np_config.c expects the parent WinDivert config header; provide
    # the same minimal compile-only shim used by the CI production-TU check.
    $loaderSource = Join-Path $PSScriptRoot "gamebubble_production_loader_test.c"
    $loaderExe = Join-Path $buildDir "gamebubble_production_loader_test.exe"
    $windivertConfigStub = Join-Path $repoRoot "windivert_config.h"
    if (Test-Path -LiteralPath $windivertConfigStub) {
        throw "Refusing to overwrite existing $windivertConfigStub"
    }
    @"
#pragma once
typedef struct _WINDIVERT_CONFIG {
    struct {
        const void *GamingUdpPortRanges;
        unsigned int GamingUdpPortRangeCount;
        const void *GamingTcpPortRanges;
        unsigned int GamingTcpPortRangeCount;
    } Mt;
} WINDIVERT_CONFIG;
BOOL WinDivertConfigLoad(WINDIVERT_CONFIG *config);
BOOL WinDivertPortInRanges(unsigned short port, const void *ranges, unsigned int count);
"@ | Set-Content -Encoding ascii $windivertConfigStub
    try {
        & cl.exe /nologo /TC /Gy "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "$repoRoot\dll\np\windivert_np_config.c" "$loaderSource" "/Fe$loaderExe" /link advapi32.lib /OPT:REF
        if ($LASTEXITCODE -ne 0) {
            throw "Production config loader integration test compilation failed with exit code $LASTEXITCODE"
        }
    }
    finally {
        Remove-Item -LiteralPath $windivertConfigStub -Force -ErrorAction SilentlyContinue
    }
    & $loaderExe
    if ($LASTEXITCODE -ne 0) {
        throw "Production config loader integration tests failed with exit code $LASTEXITCODE"
    }

    $l3Source = Join-Path $PSScriptRoot "gamebubble_logic3_online_expert_test.c"
    $l3Exe = Join-Path $buildDir "gamebubble_logic3_online_expert_test.exe"
    $l3Obj = Join-Path $buildDir "gamebubble_logic3_online_expert_test.obj"
    & cl.exe /nologo /W4 /WX /TC "/I$repoRoot\np-c" "$l3Source" "/Fo$l3Obj" "/Fe$l3Exe"
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 test compilation failed with exit code $LASTEXITCODE"
    }

    & $l3Exe
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 online-expert tests failed with exit code $LASTEXITCODE"
    }

    $replaySource = Join-Path $PSScriptRoot "gamebubble_logic3_replay_test.c"
    $replayExe = Join-Path $buildDir "gamebubble_logic3_replay_test.exe"
    $replayObj = Join-Path $buildDir "gamebubble_logic3_replay_test.obj"
    & cl.exe /nologo /W4 /WX /TC "/I$repoRoot\np-c" "$replaySource" "/Fo$replayObj" "/Fe$replayExe"
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 replay test compilation failed with exit code $LASTEXITCODE"
    }
    $defaultConfig = Resolve-GameBubbleProfile "np_config.ini"
    $defaultConfigIsFixture = $false
    if (-not $defaultConfig) {
        $defaultConfig = Join-Path $PSScriptRoot "fixtures\gamebubble_logic3_profile_sample.ini"
        $defaultConfigIsFixture = $true
        Write-Warning "np_config.ini not found; using bundled Logic 3 sample fixture."
    }
    # The replay harness uses the same production validation routine. Make a
    # disposable copy with all six directional tuning values out of range.
    $badConfig = Join-Path $buildDir "np_config_bad_permille.ini"
    $badText = [System.IO.File]::ReadAllText($defaultConfig)
    $badKeys = @(
        "InboundPredictionAlphaPermille",
        "OutboundPredictionAlphaPermille",
        "InboundTrendBetaPermille",
        "OutboundTrendBetaPermille",
        "InboundVarianceEwmaAlphaPermille",
        "OutboundVarianceEwmaAlphaPermille"
    )
    foreach ($key in $badKeys) {
        $pattern = "(?m)^(\s*$([regex]::Escape($key))\s*=\s*)\d+(\s*(?:[;#].*)?)$"
        $matches = [regex]::Matches($badText, $pattern)
        if ($matches.Count -ne 1) {
            throw "Expected exactly one $key in $defaultConfig; found $($matches.Count)"
        }
        $badText = [regex]::Replace($badText, $pattern, '${1}1500$2')
    }
    [System.IO.File]::WriteAllText($badConfig, $badText)
    $badOutput = & $replayExe --config $badConfig 2>&1
    $badExit = $LASTEXITCODE
    $badOutput | ForEach-Object { Write-Host $_ }
    if ($badExit -eq 0) {
        throw "Replay unexpectedly accepted six 1500-permille values"
    }
    if (($badOutput -join "`n") -notmatch "CONFIG VALIDATION FAILED:.*outside allowed range 1\.\.1000") {
        throw "Replay failed, but not with the expected GameBubble validation diagnostic"
    }
    Write-Host "PASS: replay rejects temporary six-key 1500-permille profile (exit=$badExit)"

    $cs2Config = Resolve-GameBubbleProfile "np_config_cs2_low_latency.ini"
    $cs2ConfigIsFixture = $false
    if (-not $cs2Config) {
        $cs2Config = Join-Path $PSScriptRoot "fixtures\gamebubble_logic3_cs2_profile_sample.ini"
        $cs2ConfigIsFixture = $true
        Write-Warning "np_config_cs2_low_latency.ini not found; using bundled CS2 sample fixture."
    }

    # Validate the actual selected profile, whether it is the repository root
    # config, a historical PacketConfig copy, or an explicit bundled fixture.
    & $replayExe --config $defaultConfig --assert-outbound-range 1 1000 800
    if ($LASTEXITCODE -ne 0) {
        throw "np_config.ini outbound alpha range assertion failed with exit code $LASTEXITCODE"
    }
    & $replayExe --config $defaultConfig --assert-inbound-range 1 1000 1000
    if ($LASTEXITCODE -ne 0) {
        throw "np_config.ini inbound alpha range assertion failed with exit code $LASTEXITCODE"
    }
    # The frozen synthetic quality baseline was measured with Cycle available.
    # Keep the checked-in profile OFF by default, but validate the historical
    # all-experts quality guard against a disposable Cycle-enabled copy.
    $cycleQualityConfig = Join-Path $buildDir "np_config_cycle_quality.ini"
    $cycleQualityText = [System.IO.File]::ReadAllText($defaultConfig)
    $cycleKeyPattern = "(?m)^(\s*L3EnableCycleExpert\s*=\s*)[01](\s*(?:[;#].*)?)$"
    if ([regex]::Matches($cycleQualityText, $cycleKeyPattern).Count -ne 1) {
        throw "Expected exactly one L3EnableCycleExpert key in $defaultConfig"
    }
    $cycleQualityText = [regex]::Replace($cycleQualityText, $cycleKeyPattern, '${1}1$2')
    [System.IO.File]::WriteAllText($cycleQualityConfig, $cycleQualityText)
    & $replayExe --config $cycleQualityConfig --assert-quality
    if ($LASTEXITCODE -ne 0) {
        throw "Cycle-enabled synthetic Logic 3 quality assertions failed with exit code $LASTEXITCODE"
    }
    & $replayExe --config $cycleQualityConfig
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 Cycle-enabled np_config.ini replay failed with exit code $LASTEXITCODE"
    }
    $cs2CycleConfig = Join-Path $buildDir "np_config_cs2_cycle_enabled.ini"
    $cs2CycleText = [System.IO.File]::ReadAllText($cs2Config)
    if ([regex]::Matches($cs2CycleText, $cycleKeyPattern).Count -ne 1) {
        throw "Expected exactly one L3EnableCycleExpert key in $cs2Config"
    }
    $cs2CycleText = [regex]::Replace($cs2CycleText, $cycleKeyPattern, '${1}1$2')
    [System.IO.File]::WriteAllText($cs2CycleConfig, $cs2CycleText)
    & $replayExe --config $cs2CycleConfig
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 Cycle-enabled CS2 profile replay failed with exit code $LASTEXITCODE"
    }

    $csvFixture = Join-Path $PSScriptRoot "gamebubble_trace_sample.csv"
    Write-Warning "gamebubble_trace_sample.csv is a bundled synthetic periodic trace; it is not a real IN/OUT capture."
    & $replayExe --csv $csvFixture --config $cycleQualityConfig --synthetic-input
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 CSV replay tests failed with exit code $LASTEXITCODE"
    }

    $traceLogFixture = Join-Path $PSScriptRoot "gamebubble_trace_sample.log"
    Write-Warning "gamebubble_trace_sample.log is a bundled synthetic GB_TRACE fixture; it is not a real IN/OUT capture."
    & $replayExe --csv $traceLogFixture --config $cycleQualityConfig --synthetic-input
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble Logic 3 GB_TRACE replay tests failed with exit code $LASTEXITCODE"
    }

    & (Join-Path $PSScriptRoot "run_gamebubble_logic2_isolation_golden.ps1")
    if ($LASTEXITCODE -ne 0) {
        throw "Logic 2 production-path golden differential failed with exit code $LASTEXITCODE"
    }

    # T0: replay GBTR metadata through the actual Capture/OnPacket/Tick path.
    $replayProbeObj = Join-Path $buildDir "gamebubble_replay_probe.obj"
    $replayHarnessObj = Join-Path $buildDir "gamebubble_replay_all.obj"
    $replayIoObj = Join-Path $buildDir "gbtr_replay_io.obj"
    $gameFlowObj = Join-Path $buildDir "windivert_np_flow_game_port.obj"
    $replayExe = Join-Path $buildDir "gamebubble_replay_all.exe"
    $replayHarnessSource = Join-Path $PSScriptRoot "gamebubble_replay_all.c"
    $replayIoSource = Join-Path $PSScriptRoot "portable\gbtr_replay_io.c"

    & cl.exe /nologo /W4 /TC /DWDNP_GB_REPLAY_ALL /c "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "$productionLinkSource" "/Fo$replayProbeObj"
    if ($LASTEXITCODE -ne 0) { throw "Replay probe compile failed: $LASTEXITCODE" }
    & cl.exe /nologo /W4 /TC /c "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "/I$PSScriptRoot\portable" "$replayHarnessSource" "/Fo$replayHarnessObj"
    if ($LASTEXITCODE -ne 0) { throw "Production GBTR replay harness compile failed: $LASTEXITCODE" }
    & cl.exe /nologo /W4 /TC /c "/I$repoRoot\include\np" "/I$PSScriptRoot\portable" "$replayIoSource" "/Fo$replayIoObj"
    if ($LASTEXITCODE -ne 0) { throw "Portable GBTR reader compile failed: $LASTEXITCODE" }
    & cl.exe /nologo /W4 /Gy /TC /c "/I$repoRoot\np-c" "/I$repoRoot\include" "/I$repoRoot\include\np" "$repoRoot\np-c\windivert_np_flow.c" "/Fo$gameFlowObj"
    if ($LASTEXITCODE -ne 0) { throw "Production Gaming-port predicate compile failed: $LASTEXITCODE" }

    $replayObjects = @($replayProbeObj, $replayHarnessObj, $replayIoObj, $gameFlowObj, $productionObj) + $productionHelperObjects
    & link.exe $replayObjects /OPT:REF /OUT:"$replayExe" winmm.lib bcrypt.lib
    if ($LASTEXITCODE -ne 0) { throw "Production GBTR replay link failed: $LASTEXITCODE" }
    & $replayExe --self-test-tick-anchor-shift
    if ($LASTEXITCODE -ne 0) { throw "Tick anchor selector/shift matrix failed: $LASTEXITCODE" }

    & $replayExe --self-test-eviction-deadline-cache
    if ($LASTEXITCODE -ne 0) { throw "Deadline-cache eviction regression failed: $LASTEXITCODE" }

    & (Join-Path $PSScriptRoot "run_gamebubble_replay_all.ps1") -ReplayExecutable $replayExe -ConfigPath $defaultConfig
    if ($LASTEXITCODE -ne 0) { throw "T0 production replay acceptance failed: $LASTEXITCODE" }

    # User captures: --csv trace.csv --config <absolute-profile.ini>.

}
finally {
    Pop-Location
}
