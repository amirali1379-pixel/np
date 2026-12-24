[CmdletBinding()]
param(
    [Parameter(Mandatory=$true)][string]$TraceDirectory,
    [Parameter(Mandatory=$true)][string]$ConfigPath,
    [Parameter(Mandatory=$true)][string]$OutputPath
)
$ErrorActionPreference = 'Stop'
$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $python) { throw "Python 3 was not found. Install Python 3 and add python.exe to PATH." }
$root = Split-Path -Parent $PSScriptRoot
$builder = Join-Path $PSScriptRoot 'gbmem_rebuild.py'
if (-not (Test-Path -LiteralPath $builder -PathType Leaf)) { throw "GBPM builder not found: $builder" }
if (-not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) { throw "Config file not found: $ConfigPath" }
if (-not (Test-Path -LiteralPath $TraceDirectory -PathType Container)) { throw "Trace directory not found: $TraceDirectory" }

function Read-ConfigInt([string]$Section, [string]$Key, [int]$Default) {
    $sectionPattern = '^\s*\[' + [regex]::Escape($Section) + '\]\s*$'
    $inside = $false
    foreach ($line in Get-Content -LiteralPath $ConfigPath) {
        if ($line -match '^\s*\[([^\]]+)\]') { $inside = ($Matches[1] -eq $Section); continue }
        if ($inside -and $line -match '^\s*' + [regex]::Escape($Key) + '\s*=\s*(-?\d+)\s*(?:[;#].*)?$') {
            return [int]$Matches[1]
        }
    }
    return $Default
}
$gap = Read-ConfigInt 'GameBubble' 'PatternMemoryGapSplitUs' 200000
$bursts = Read-ConfigInt 'GameBubble' 'PatternMemoryMinBursts' 5
$sessions = Read-ConfigInt 'GameBubble' 'PatternMemoryMinSessions' 2
$cv = Read-ConfigInt 'GameBubble' 'PatternMemoryMaxCvPermille' 500
$candidates = @(Get-ChildItem -LiteralPath $TraceDirectory -Filter 'traffic-trace-*.bin' -File | Sort-Object Name)
if ($candidates.Count -eq 0) { throw "No traffic-trace-*.bin files found in $TraceDirectory" }
$validator = "import sys; sys.path.insert(0, sys.argv[2]); from pathlib import Path; from collections import deque; from gbmem_format import iter_trace; deque(iter_trace(Path(sys.argv[1])), maxlen=0)"
$traces = @()
foreach ($candidate in $candidates) {
    # A missing footer means the capture is still open or was interrupted; never train it.
    $validationOutput = & $python.Source -W error::RuntimeWarning -c $validator $candidate.FullName $PSScriptRoot 2>&1
    $validationExit = $LASTEXITCODE
    if ($validationExit -eq 0) {
        $traces += $candidate
    } else {
        Write-Warning "Skipping invalid trace $($candidate.FullName): $($validationOutput -join ' ')"
    }
}
if ($traces.Count -eq 0) { throw "No complete, valid traffic traces were found in $TraceDirectory. Stop Gateway normally so each trace receives its footer." }
if ($traces.Count -lt $sessions) {
    throw "Not enough independent complete sessions: found $($traces.Count), but PatternMemoryMinSessions=$sessions. Keep the existing GBPM unchanged and capture more sessions."
}
$out = [IO.Path]::GetFullPath($OutputPath)
$arguments = @($builder, '-o', $out, '--gap-split-us', "$gap", '--min-bursts', "$bursts", '--min-sessions', "$sessions", '--max-cv-permille', "$cv", '--require-eligible') + @($traces | ForEach-Object { $_.FullName })
Write-Host "Valid training sessions: $($traces.Count) / $($candidates.Count)"
Write-Host "Thresholds: GapSplitUs=$gap MinBursts=$bursts MinSessions=$sessions MaxCvPermille=$cv"
$summaryLines = & $python.Source @arguments
$exitCode = $LASTEXITCODE
if ($exitCode -ne 0) { throw "gbmem_rebuild.py failed with exit code $exitCode" }
if (-not (Test-Path -LiteralPath $out -PathType Leaf)) { throw "Builder returned success but output database is missing: $out" }
try { $summary = ($summaryLines -join "`n") | ConvertFrom-Json } catch { throw "Builder output was not valid JSON: $($_.Exception.Message)" }
Write-Host "Database: $out"
Write-Host "Sessions: $($summary.training_sessions)"
Write-Host "Bursts: $($summary.bursts)"
Write-Host "Eligible nodes: $($summary.eligible_nodes)"
