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
Write-Host "PASS: T0 production GBTR replay; two unseen sessions; selectors 0/1/2/3 plus mixed IN0/OUT3; both directions must forecast."
Write-Host "BASELINE=$baselineRoot"
