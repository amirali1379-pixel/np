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
$traces = @(Get-ChildItem -LiteralPath $TraceDirectory -Filter 'traffic-trace-*.bin' -File | Sort-Object Name)
if ($traces.Count -eq 0) { throw "No traffic-trace-*.bin files found in $TraceDirectory" }
$out = [IO.Path]::GetFullPath($OutputPath)
$arguments = @($builder, '-o', $out, '--gap-split-us', "$gap", '--min-bursts', "$bursts", '--min-sessions', "$sessions", '--max-cv-permille', "$cv") + @($traces | ForEach-Object { $_.FullName })
Write-Host "Training sessions: $($traces.Count)"
Write-Host "Thresholds: GapSplitUs=$gap MinBursts=$bursts MinSessions=$sessions MaxCvPermille=$cv"
& $python.Source @arguments
if ($LASTEXITCODE -ne 0) { throw "gbmem_rebuild.py failed with exit code $LASTEXITCODE" }
if (-not (Test-Path -LiteralPath $out -PathType Leaf)) { throw "Builder returned success but output database is missing: $out" }
Write-Host "Database: $out"
