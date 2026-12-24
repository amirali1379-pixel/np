$ErrorActionPreference = "Stop"
$repoRoot = Split-Path -Parent $PSScriptRoot
$buildRoot = Join-Path $env:TEMP "gamebubble-logic2-isolation-golden"
$baselineRoot = Join-Path $buildRoot "baseline-worktree"
$baseSha = "e8350bb6f40bbba6e86e8029b2f5d6fa3df0d20c"
$probeName = "gamebubble_logic2_isolation_golden_probe.c"
New-Item -ItemType Directory -Force -Path $buildRoot | Out-Null
Push-Location $repoRoot
try {
    & git fetch origin $baseSha --depth=1
    if ($LASTEXITCODE -ne 0) { throw "Could not fetch pinned Logic 2 isolation baseline $baseSha" }
    if (Test-Path -LiteralPath $baselineRoot) {
        & git worktree remove --force $baselineRoot
        if ($LASTEXITCODE -ne 0) { throw "Could not remove stale baseline worktree" }
    }
    & git worktree prune
    & git worktree add --detach $baselineRoot $baseSha
    if ($LASTEXITCODE -ne 0) { throw "Could not create baseline worktree" }
    Copy-Item -Force (Join-Path $PSScriptRoot $probeName) (Join-Path $baselineRoot "tests\$probeName")

    function Build-Golden([string]$Root, [string]$Tag) {
        $outDir = Join-Path $buildRoot $Tag
        $shimRoot = Join-Path $outDir "shim"
        $shimConfig = Join-Path $shimRoot "config"
        New-Item -ItemType Directory -Force -Path $shimConfig | Out-Null
        @"
#define CC_LOG_INFO 1
#define CC_LOG_ERROR 2
#define CC_LOG_TRACE 3
#define WdxControlLogAt(...) ((void)0)
"@ | Set-Content -Encoding ascii (Join-Path $shimConfig "windivert_control_center.h")
        $productionObj = Join-Path $outDir "windivert_np_gamebubble.obj"
        $probeObj = Join-Path $outDir "gamebubble_logic2_isolation_golden_probe.obj"
        $exe = Join-Path $outDir "gamebubble_logic2_isolation_golden_probe.exe"
        $output = Join-Path $outDir "golden.txt"
        & cl.exe /nologo /W4 /TC /c "/I$shimRoot" "/I$Root\np-c" "/I$Root\include" "/I$Root\include\np" "$Root\np-c\windivert_np_gamebubble.c" "/Fo$productionObj" | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "$Tag production GameBubble compilation failed: $LASTEXITCODE" }
        & cl.exe /nologo /W4 /WX /TC /c "/I$Root\np-c" "/I$Root\include" "/I$Root\include\np" "$Root\tests\$probeName" "/Fo$probeObj" | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "$Tag golden probe compilation failed: $LASTEXITCODE" }

        # Current GameBubble links its trace and pattern-memory subsystems as
        # separate production translation units. Include each helper only when
        # that revision contains it, so the pinned pre-memory baseline remains
        # buildable without stubbing or changing production symbols.
        $linkObjects = @($probeObj, $productionObj)
        foreach ($helper in @("windivert_np_gamebubble_memory.c", "windivert_np_gamebubble_trace.c")) {
            $helperSource = Join-Path $Root "np-c\$helper"
            if (Test-Path -LiteralPath $helperSource) {
                $helperObject = Join-Path $outDir ([IO.Path]::GetFileNameWithoutExtension($helper) + ".obj")
                & cl.exe /nologo /W4 /TC /DWIN32_LEAN_AND_MEAN /c "/I$shimRoot" "/I$Root\np-c" "/I$Root\include" "/I$Root\include\np" $helperSource "/Fo$helperObject" | Out-Host
                if ($LASTEXITCODE -ne 0) { throw "$Tag helper compilation failed ($helper): $LASTEXITCODE" }
                $linkObjects += $helperObject
            }
        }
        & link.exe $linkObjects "/OUT:$exe" winmm.lib | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "$Tag golden probe link failed: $LASTEXITCODE" }
        & $exe 1> $output
        $runtimeExit = $LASTEXITCODE
        if ($runtimeExit -ne 0) {
            if (Test-Path -LiteralPath $output) {
                Get-Content -LiteralPath $output | ForEach-Object { Write-Host "$Tag runtime output: $_" }
            }
            throw "$Tag golden probe runtime failed: $runtimeExit"
        }
        return $output
    }

    $baselineOutput = Build-Golden $baselineRoot "baseline"
    $headOutput = Build-Golden $repoRoot "head"
    $baselineLines = [System.IO.File]::ReadAllLines($baselineOutput)
    $headLines = [System.IO.File]::ReadAllLines($headOutput)
    $fieldNames = @("selector","direction","trace","packet","forecast_bits","next_arrival_us","eligible_deadline_us","confidence_pct","ab0_packets_seen","ab0_eligible","ab0_inside","ab0_fallback","ab0_mae_bits","ab0_mae_samples","ab1_packets_seen","ab1_eligible","ab1_inside","ab1_fallback","ab1_mae_bits","ab1_mae_samples")
    $common = [Math]::Min($baselineLines.Length, $headLines.Length)
    for ($line = 0; $line -lt $common; $line++) {
        if ($baselineLines[$line] -ceq $headLines[$line]) { continue }
        $before = $baselineLines[$line].Split(',')
        $after = $headLines[$line].Split(',')
        if ($before.Length -ge 4 -and $after.Length -ge 4) {
            $column = 0
            $maxField = [Math]::Min($before.Length, $after.Length)
            for ($column = 0; $column -lt $maxField; $column++) {
                if ($before[$column] -cne $after[$column]) { break }
            }
            $field = if ($column -lt $fieldNames.Length) { $fieldNames[$column] } else { "column_$column" }
            Write-Host "FAIL first production divergence selector=$($before[0]) direction=$($before[1]) trace=$($before[2]) packet=$($before[3]) field=$field baseline=$($before[$column]) head=$($after[$column])"
        } else {
            Write-Host "FAIL production golden output differs at line $($line + 1)"
            Write-Host "BASELINE: $($baselineLines[$line])"
            Write-Host "HEAD:     $($headLines[$line])"
        }
        throw "Logic 0/1/3 production-path golden mismatch"
    }
    if ($baselineLines.Length -ne $headLines.Length) {
        throw "Logic 0/1/3 production-path golden line-count mismatch baseline=$($baselineLines.Length) head=$($headLines.Length)"
    }
    Write-Host "PASS production-path golden: selectors 0/1/3, TX/RX, idle-gaps/rollback/bursts/change-points; bitwise forecasts, deadlines, confidence and A/B counters."
}
finally {
    if (Test-Path -LiteralPath $baselineRoot) {
        & git worktree remove --force $baselineRoot
        if ($LASTEXITCODE -ne 0) { Write-Warning "Could not remove temporary baseline worktree $baselineRoot" }
    }
    Pop-Location
}
