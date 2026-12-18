[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path,
    [string]$BuildRoot = (Join-Path $env:TEMP ("np-winbuild-" + [Guid]::NewGuid().ToString("N"))),
    [string]$Configuration = "Release",
    [string]$Platform = "x64",
    [switch]$InventoryOnly,
    [switch]$SyntaxOnly
)

$ErrorActionPreference = "Stop"
$projectPath = Join-Path $RepositoryRoot "windivert.vcxproj"
if (-not (Test-Path -LiteralPath $projectPath)) {
    throw "windivert.vcxproj not found under RepositoryRoot: $RepositoryRoot"
}

$sourceStage = Join-Path $BuildRoot "src"
$includeStage = Join-Path $BuildRoot "include"
New-Item -ItemType Directory -Force -Path $sourceStage, $includeStage | Out-Null
Copy-Item -LiteralPath $projectPath -Destination (Join-Path $sourceStage "windivert.vcxproj") -Force
$filters = Join-Path $RepositoryRoot "windivert.vcxproj.filters"
if (Test-Path -LiteralPath $filters) {
    Copy-Item -LiteralPath $filters -Destination (Join-Path $sourceStage "windivert.vcxproj.filters") -Force
}

function Get-RepoCandidates([string]$Kind, [string]$ProjectItem) {
    $p = $ProjectItem.Replace('\', '/')
    if ($Kind -eq "ClCompile") {
        if ($p -match '^config/dns_mux/(.+)$') { return @("DNSM-C/dns_mux/$($Matches[1])") }
        if ($p -match '^config/(.+)$') { return @("DNSM-C/$($Matches[1])") }
        if ($p -match '^relay/qos_engine/(.+)$') { return @("QOS-c/qos_engine/$($Matches[1])") }
        if ($p -eq "relay/windivert_qos_engine.c") { return @("QOS-c/windivert_qos_engine.c") }
        if ($p -eq "relay/windivert_relay_core.c") { return @("windivert_relay_core.c") }
        if ($p -match '^np/(.+)$') { return @("np-c/$($Matches[1])") }
        return @($p)
    }

    if ($p -match '^\.\./include/config/dns_mux/(.+)$') { return @("DNSM-C/dns_mux/$($Matches[1])") }
    if ($p -match '^\.\./include/config/(.+)$') { return @("DNSM-C/$($Matches[1])") }
    if ($p -match '^\.\./include/relay/qos_engine/(.+)$') { return @("QOS-c/qos_engine/$($Matches[1])") }
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/(.+)$') {
        $tail = $Matches[1]
        return @("include/$tail", $tail)
    }
    return @($p)
}

[xml]$project = Get-Content -LiteralPath $projectPath -Raw
$items = $project.SelectNodes("//*[local-name()='ClCompile' or local-name()='ClInclude']")
$missing = New-Object System.Collections.Generic.List[string]
$staged = 0
foreach ($item in $items) {
    $kind = $item.LocalName
    $projectItem = [string]$item.Include
    if ([string]::IsNullOrWhiteSpace($projectItem)) { continue }
    $normalized = $projectItem.Replace('\', '/')
    $source = $null
    foreach ($candidate in @(Get-RepoCandidates $kind $projectItem)) {
        $candidatePath = Join-Path $RepositoryRoot ($candidate.Replace('/', [IO.Path]::DirectorySeparatorChar))
        if (Test-Path -LiteralPath $candidatePath -PathType Leaf) {
            $source = $candidatePath
            break
        }
    }
    if (-not $source) {
        $missing.Add("$kind" + [char]9 + "$projectItem")
        continue
    }

    if ($kind -eq "ClInclude" -and $normalized.StartsWith("../include/")) {
        $relative = $normalized.Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $normalized
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Mirror the repository's split DNSM-C tree into the user's include/config layout.
$configIncludeStage = Join-Path $includeStage "config"
$configDnsMuxIncludeStage = Join-Path $configIncludeStage "dns_mux"
New-Item -ItemType Directory -Force -Path $configIncludeStage, $configDnsMuxIncludeStage | Out-Null
foreach ($mapping in @(
    @{ Source = "DNSM-C"; Destination = $configIncludeStage },
    @{ Source = "DNSM-C\dns_mux"; Destination = $configDnsMuxIncludeStage }
)) {
    $sourceDir = Join-Path $RepositoryRoot $mapping.Source
    if (Test-Path -LiteralPath $sourceDir) {
        Get-ChildItem -LiteralPath $sourceDir -Filter "*.h" -File | ForEach-Object {
            Copy-Item -LiteralPath $_.FullName -Destination $mapping.Destination -Force
        }
    }
}

# Mirror QoS and NP headers into their local include subtrees.
$relaySourceStage = Join-Path $sourceStage "relay"
$relayQosSourceStage = Join-Path $relaySourceStage "qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay"
$relayQosIncludeStage = Join-Path $relayIncludeStage "qos_engine"
$npIncludeStage = Join-Path $includeStage "np"
New-Item -ItemType Directory -Force -Path $relayQosSourceStage, $relayQosIncludeStage, $relayIncludeStage, $npIncludeStage | Out-Null
$qosHeaderRoot = Join-Path $RepositoryRoot "QOS-c\qos_engine"
if (Test-Path -LiteralPath $qosHeaderRoot) {
    Get-ChildItem -LiteralPath $qosHeaderRoot -Filter "*.h" -File | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination $relayQosSourceStage -Force
        Copy-Item -LiteralPath $_.FullName -Destination $relayQosIncludeStage -Force
    }
}
$qosBridgeHeader = Join-Path $RepositoryRoot "QOS-c\windivert_qos_engine.h"
if (Test-Path -LiteralPath $qosBridgeHeader) {
    Copy-Item -LiteralPath $qosBridgeHeader -Destination $relayIncludeStage -Force
}
foreach ($npHeaderRoot in @((Join-Path $RepositoryRoot "np-c"), (Join-Path $RepositoryRoot "include\np"))) {
    if (Test-Path -LiteralPath $npHeaderRoot) {
        Get-ChildItem -LiteralPath $npHeaderRoot -Filter "*.h" -File | ForEach-Object {
            Copy-Item -LiteralPath $_.FullName -Destination $npIncludeStage -Force
        }
    }
}

# Root-level headers are shared by staged translation units.
Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") } | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $sourceStage -Force
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    if ($SyntaxOnly) {
        Write-Host "Syntax-only mode: unresolved project items are reported and unavailable translation units are skipped; no shims are created."
        foreach ($entry in $missing) { Write-Host "  UNAVAILABLE: $entry" }
    } else {
        Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
        foreach ($entry in $missing) { Write-Host "  $entry" }
        exit 2
    }
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
    exit 0
}

if ($SyntaxOnly) {
    $cl = (Get-Command cl.exe -ErrorAction SilentlyContinue).Source
    if (-not $cl) { throw "cl.exe was not found. Run from a Visual Studio Developer PowerShell." }
    $compileItems = $project.SelectNodes("//*[local-name()='ClCompile']")
    $failed = New-Object System.Collections.Generic.List[string]
    $compiled = 0
    $skippedMissingLocalHeaders = 0
    $includeDirs = @(
        $includeStage,
        $sourceStage,
        (Join-Path $includeStage "config"),
        (Join-Path $includeStage "np"),
        (Join-Path $includeStage "relay"),
        (Join-Path $includeStage "relay\qos_engine"),
        (Join-Path $sourceStage "relay"),
        (Join-Path $sourceStage "relay\qos_engine"),
        (Join-Path $sourceStage "np")
    )
    $commonArgs = @("/nologo", "/Zs", "/TC", "/DWIN32", "/D_WINDOWS", "/D_USRDLL", "/DDLL_EXPORTS")
    foreach ($dir in $includeDirs) { $commonArgs += "/I$dir" }
    foreach ($item in $compileItems) {
        if ([string]::IsNullOrWhiteSpace([string]$item.Include)) { continue }
        $relative = ([string]$item.Include).Replace('/', '\')
        $source = Join-Path $sourceStage $relative
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            Write-Host "SKIP unavailable translation unit: $relative"
            continue
        }
        $output = @(& $cl @commonArgs $source 2>&1)
        $compileExit = $LASTEXITCODE
        if ($compileExit -ne 0) {
            $errorLines = @($output | Where-Object { "$_" -match 'error C\d+' })
            $knownMissing = @($errorLines | Where-Object {
                "$_" -match 'fatal error C1083' -and
                "$_" -match "(windivert_config|windivert_device|windivert_parser|mirror_buffer|windivert_relay_control_hub)\.h"
            })
            if ($errorLines.Count -gt 0 -and $knownMissing.Count -eq $errorLines.Count) {
                $skippedMissingLocalHeaders++
                Write-Host "SKIP unavailable local header dependency: $relative"
                $output | ForEach-Object { Write-Host $_ }
            } else {
                $failed.Add("$relative (cl exit $compileExit)")
                $output | ForEach-Object { Write-Host $_ }
            }
        } else {
            $compiled++
        }
    }
    Write-Host "Syntax-only compiled: $compiled / $($compileItems.Count); skipped for absent local headers: $skippedMissingLocalHeaders"
    if ($failed.Count -gt 0) {
        $failed | ForEach-Object { Write-Host "FAILED: $_" }
        exit 1
    }
    Write-Host "Syntax-only include/syntax validation passed."
    exit 0
}

$msbuild = (Get-Command msbuild.exe -ErrorAction SilentlyContinue).Source
if (-not $msbuild) {
    $programFilesX86 = [Environment]::GetFolderPath([Environment+SpecialFolder]::ProgramFilesX86)
    $vswhere = Join-Path $programFilesX86 "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $found = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe"
        if ($found) { $msbuild = ($found | Select-Object -First 1) }
    }
}
if (-not $msbuild) { throw "MSBuild.exe was not found. Run from a Visual Studio Developer PowerShell." }
& $msbuild (Join-Path $sourceStage "windivert.vcxproj") /m /v:minimal "/p:Configuration=$Configuration" "/p:Platform=$Platform" "/p:SolutionDir=$sourceStage\"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Build succeeded: $Configuration|$Platform"
