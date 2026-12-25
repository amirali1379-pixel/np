param(
    [Parameter(Mandatory=$true)][string]$ReplayExecutable,
    [Parameter(Mandatory=$true)][string]$ConfigPath
)
$ErrorActionPreference = "Stop"
$repoRoot = Split-Path -Parent $PSScriptRoot
$workRoot = Join-Path $env:TEMP "gamebubble-replay-t0"
$baselineRoot = if ($env:RUNNER_TEMP) { Join-Path $env:RUNNER_TEMP "gamebubble-replay-baseline" } else { Join-Path $env:TEMP "gamebubble-replay-baseline" }
$traceRoot = Join-Path $workRoot "synthetic-sessions"
$summaryTool = Join-Path $repoRoot "tools\gamebubble_replay_summary.py"
$fixtureTool = Join-Path $PSScriptRoot "portable\make_gbtr_fixtures.py"
if (-not (Test-Path -LiteralPath $ReplayExecutable -PathType Leaf)) { throw "Replay executable missing: $ReplayExecutable" }
if (-not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) { throw "Replay config missing: $ConfigPath" }
if (Test-Path -LiteralPath $workRoot) { Remove-Item -LiteralPath $workRoot -Recurse -Force }
if (Test-Path -LiteralPath $baselineRoot) { Remove-Item -LiteralPath $baselineRoot -Recurse -Force }
New-Item -ItemType Directory -Force -Path $traceRoot, $baselineRoot | Out-Null
& python $fixtureTool --output-dir $traceRoot
if ($LASTEXITCODE -ne 0) { throw "Synthetic GBTR fixture creation failed: $LASTEXITCODE" }
$traceA = Join-Path $traceRoot "session-01.gbtr"
$traceB = Join-Path $traceRoot "session-02.gbtr"
foreach ($path in @($traceA, $traceB)) { if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "GBTR session missing: $path" } }
$rawBackup = Join-Path $baselineRoot "raw-sessions"
New-Item -ItemType Directory -Force -Path $rawBackup | Out-Null
Copy-Item -LiteralPath $traceA, $traceB -Destination $rawBackup
$cases = @(
    @{ Name = "logic0"; In = 0; Out = 0 },
    @{ Name = "logic1"; In = 1; Out = 1 },
    @{ Name = "logic2"; In = 2; Out = 2 },
    @{ Name = "logic3"; In = 3; Out = 3 },
    @{ Name = "mixed-in0-out3"; In = 0; Out = 3 }
)
foreach ($case in $cases) {
    $csv1 = Join-Path $workRoot "$($case.Name)-run1.csv"
    $csv2 = Join-Path $workRoot "$($case.Name)-run2.csv"
    $timing1 = Join-Path $workRoot "$($case.Name)-run1-timing.csv"
    $timing2 = Join-Path $workRoot "$($case.Name)-run2-timing.csv"
    $argsCommon = @("--config", $ConfigPath, "--trace", $traceA, "--trace", $traceB, "--logic-in", [string]$case.In, "--logic-out", [string]$case.Out)
    & $ReplayExecutable @argsCommon "--output" $csv1 "--timings" $timing1
    if ($LASTEXITCODE -ne 0) { throw "$($case.Name) first replay failed: $LASTEXITCODE" }
    & $ReplayExecutable @argsCommon "--output" $csv2 "--timings" $timing2
    if ($LASTEXITCODE -ne 0) { throw "$($case.Name) second replay failed: $LASTEXITCODE" }
    $hash1 = (Get-FileHash -LiteralPath $csv1 -Algorithm SHA256).Hash
    $hash2 = (Get-FileHash -LiteralPath $csv2 -Algorithm SHA256).Hash
    if ($hash1 -ne $hash2) { throw "$($case.Name) CSV is not byte-identical: $hash1 != $hash2" }
    $baselineCsv = Join-Path $baselineRoot "$($case.Name).csv"
    $baselineTiming = Join-Path $baselineRoot "$($case.Name)-timing.csv"
    $baselineJson = Join-Path $baselineRoot "$($case.Name)-summary.json"
    Copy-Item -LiteralPath $csv1 -Destination $baselineCsv
    Copy-Item -LiteralPath $timing1 -Destination $baselineTiming
    & python $summaryTool --csv $baselineCsv --timings $baselineTiming --json-out $baselineJson --require-deadlines
    if ($LASTEXITCODE -ne 0) { throw "$($case.Name) forecast/deadline summary failed: $LASTEXITCODE" }
    Write-Host "PASS: $($case.Name) byte-identical=$hash1"
}
$t2Summaries = @{}
foreach ($case in @(
    @{ Name = "logic1"; In = 1; Out = 1 },
    @{ Name = "logic3"; In = 3; Out = 3 }
)) {
    $name = "t2-$($case.Name)-spin"
    $csv = Join-Path $workRoot "$name.csv"
    $timing = Join-Path $workRoot "$name-timing.csv"
    $summary = Join-Path $baselineRoot "$name-summary.json"
    $spinArgs = @(
        "--config", $ConfigPath,
        "--trace", $traceA, "--trace", $traceB,
        "--logic-in", [string]$case.In,
        "--logic-out", [string]$case.Out,
        "--spin-mode", "2"
    )
    & $ReplayExecutable @spinArgs "--output" $csv "--timings" $timing
    if ($LASTEXITCODE -ne 0) { throw "$name production Spin Poll replay failed: $LASTEXITCODE" }
    & python $summaryTool --csv $csv --timings $timing --json-out $summary --require-deadlines --require-spin-metrics
    if ($LASTEXITCODE -ne 0) { throw "$name Spin Poll summary failed: $LASTEXITCODE" }
    $data = Get-Content -LiteralPath $summary -Raw | ConvertFrom-Json
    if ($data.spin_mode_values -notcontains 2) { throw "$name did not run with SpinMode=FULL" }
    if ($data.forecast_intervals_out -le 0 -or
        $data.forecast_intervals_in -le 0 -or
        $data.spin_poll_active_us_forecast_out -le 0 -or
        $data.spin_poll_active_us_forecast_in -le 0) {
        throw "$name did not produce nonzero IN/OUT forecast and Spin Poll measurements"
    }
    $t2Summaries[$case.Name] = $data
}
$l1 = $t2Summaries["logic1"]
$l3 = $t2Summaries["logic3"]

# Isolate the post-prediction Sigma deadline adjustment while keeping the
# complete Logic 3 predictor, trace sessions, Spin mode and all other config
# identical. The replay flag is test-only and changes only the Sigma K key.
$sigmaConfigLine = Get-Content -LiteralPath $ConfigPath |
    Where-Object { $_ -match '^\s*L3DeadlineSigmaKPermille\s*=' } |
    Select-Object -Last 1
if (-not $sigmaConfigLine) { throw "Config has no L3DeadlineSigmaKPermille key; cannot isolate Sigma" }
$configuredSigma = [uint32](($sigmaConfigLine -split '=', 2)[1].Trim())
if ($configuredSigma -eq 0) { throw "Config Sigma K is zero; Sigma-on/off ablation would be identical" }

$sigmaOnCsv = Join-Path $workRoot "t2-logic3-spin.csv"
$sigmaOffCsv = Join-Path $workRoot "t2-logic3-no-sigma-spin.csv"
$sigmaOffTiming = Join-Path $workRoot "t2-logic3-no-sigma-timing.csv"
$sigmaOffSummary = Join-Path $baselineRoot "t2-logic3-no-sigma-summary.json"
$sigmaOffArgs = @(
    "--config", $ConfigPath,
    "--trace", $traceA, "--trace", $traceB,
    "--logic-in", "3",
    "--logic-out", "3",
    "--spin-mode", "2",
    "--disable-l3-sigma"
)
& $ReplayExecutable @sigmaOffArgs "--output" $sigmaOffCsv "--timings" $sigmaOffTiming
if ($LASTEXITCODE -ne 0) { throw "Logic3 Sigma-off replay failed: $LASTEXITCODE" }
& python $summaryTool --csv $sigmaOffCsv --timings $sigmaOffTiming --json-out $sigmaOffSummary --require-deadlines --require-spin-metrics
if ($LASTEXITCODE -ne 0) { throw "Logic3 Sigma-off summary failed: $LASTEXITCODE" }
$l3NoSigma = Get-Content -LiteralPath $sigmaOffSummary -Raw | ConvertFrom-Json
if ($l3NoSigma.spin_mode_values -notcontains 2) { throw "Logic3 Sigma-off replay did not run SpinMode=FULL" }

$sigmaOnRows = @(Import-Csv -LiteralPath $sigmaOnCsv)
$sigmaOffRows = @(Import-Csv -LiteralPath $sigmaOffCsv)
if ($sigmaOnRows.Count -ne $sigmaOffRows.Count) { throw "Sigma ablation row count changed" }
$deadlineDifferences = 0
for ($rowIndex = 0; $rowIndex -lt $sigmaOnRows.Count; $rowIndex++) {
    $on = $sigmaOnRows[$rowIndex]
    $off = $sigmaOffRows[$rowIndex]
    foreach ($field in @("session", "flow", "dir", "timestamp_us", "next_arrival_us")) {
        if ($on.$field -ne $off.$field) {
            throw "Sigma ablation changed predictor/event field '$field' at row $rowIndex"
        }
    }
    if ($on.eligible_deadline_us -ne $off.eligible_deadline_us) {
        $deadlineDifferences++
    }
}
if ($deadlineDifferences -eq 0) {
    throw "Sigma K=$configuredSigma produced no EligibleDeadline differences; ablation did not exercise the adjustment"
}
foreach ($direction in @("out", "in")) {
    $coverageKey = "prearrival_coverage_pct_$direction"
    $activeKey = "spin_poll_active_us_forecast_$direction"
    $p95Key = "spin_poll_p95_interval_us_$direction"
    $format = "T2_SIGMA_ABLATION dir={0} sigma_on_coverage={1:N2} sigma_off_coverage={2:N2} sigma_on_active_us={3} sigma_off_active_us={4} sigma_on_p95_us={5} sigma_off_p95_us={6} deadline_rows_changed={7}"
    $formatArgs = @(
        $direction.ToUpperInvariant(),
        $l3.PSObject.Properties[$coverageKey].Value,
        $l3NoSigma.PSObject.Properties[$coverageKey].Value,
        $l3.PSObject.Properties[$activeKey].Value,
        $l3NoSigma.PSObject.Properties[$activeKey].Value,
        $l3.PSObject.Properties[$p95Key].Value,
        $l3NoSigma.PSObject.Properties[$p95Key].Value,
        $deadlineDifferences
    )
    Write-Host ([string]::Format(
        [Globalization.CultureInfo]::InvariantCulture,
        $format,
        [object[]]$formatArgs
    ))
}
Write-Host "PASS: Sigma ablation kept NextArrivalUs and trace identity unchanged; only eligible deadline publication changed."

foreach ($direction in @("out", "in")) {
    $coverageKey = "prearrival_coverage_pct_$direction"
    $activeKey = "spin_poll_active_us_forecast_$direction"
    $p95Key = "spin_poll_p95_interval_us_$direction"
    $forecastKey = "forecast_intervals_$direction"
    $format = "T2_SPIN_BEFORE_AFTER dir={0} L1_coverage_pct={1:N2} L3_coverage_pct={2:N2} L1_active_us={3} L3_active_us={4} L1_p95_interval_us={5} L3_p95_interval_us={6} L1_forecast_intervals={7} L3_forecast_intervals={8}"
    $formatArgs = @(
        $direction.ToUpperInvariant(),
        $l1.PSObject.Properties[$coverageKey].Value,
        $l3.PSObject.Properties[$coverageKey].Value,
        $l1.PSObject.Properties[$activeKey].Value,
        $l3.PSObject.Properties[$activeKey].Value,
        $l1.PSObject.Properties[$p95Key].Value,
        $l3.PSObject.Properties[$p95Key].Value,
        $l1.PSObject.Properties[$forecastKey].Value,
        $l3.PSObject.Properties[$forecastKey].Value
    )
    $formatted = [string]::Format(
        [Globalization.CultureInfo]::InvariantCulture,
        $format,
        [object[]]$formatArgs
    )
    Write-Host $formatted
}
Write-Host "PASS: T0 production GBTR replay; two unseen sessions; selectors 0/1/2/3 plus mixed IN0/OUT3; both directions must forecast."
Write-Host "BASELINE=$baselineRoot"
