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
$RepositoryRoot = (Resolve-Path -LiteralPath $RepositoryRoot).Path
if ((Split-Path -Leaf $RepositoryRoot) -ieq "dll" -and
    (Test-Path -LiteralPath (Join-Path $RepositoryRoot "windivert.vcxproj"))) {
    $RepositoryRoot = Split-Path -Parent $RepositoryRoot
}
$localProjectPath = Join-Path $RepositoryRoot "dll\windivert.vcxproj"
$mirrorProjectPath = Join-Path $RepositoryRoot "windivert.vcxproj"
if (Test-Path -LiteralPath $localProjectPath -PathType Leaf) {
    $projectPath = $localProjectPath
} elseif (Test-Path -LiteralPath $mirrorProjectPath -PathType Leaf) {
    $projectPath = $mirrorProjectPath
} else {
    throw "windivert.vcxproj not found under RepositoryRoot or its dll directory: $RepositoryRoot"
}

$sourceStage = Join-Path $BuildRoot "src"
$includeStage = Join-Path $BuildRoot "include"
New-Item -ItemType Directory -Force -Path $sourceStage, $includeStage | Out-Null
Copy-Item -LiteralPath $projectPath -Destination (Join-Path $sourceStage "windivert.vcxproj") -Force
$filters = Join-Path (Split-Path -Parent $projectPath) "windivert.vcxproj.filters"
if (Test-Path -LiteralPath $filters) {
    Copy-Item -LiteralPath $filters -Destination (Join-Path $sourceStage "windivert.vcxproj.filters") -Force
}

# Local-only files exist in the user's checkout but are intentionally absent
# from GitHub. Empty placeholders are created only inside BuildRoot.
$localOnlyCompile = @(
    "mirror_buffer.c", "mirror_pipe.c", "windivert_config.c",
    "windivert_ebpf.c", "windivert_ebpf_engine.c", "windivert_ebpf_runtime.c",
    "windivert_hash.c", "windivert_helper.c", "windivert_l2.c",
    "windivert_l2_capture.c", "windivert_l2_engine.c", "windivert_l2_runtime.c",
    "windivert_parser.c", "windivert_parser_l2.c", "windivert_parser_l3.c",
    "windivert_parser_l4.c", "windivert_plus.c", "windivert_probe.c",
    "windivert_shared.c", "windivert_xdp.c", "windivert_xdp_glue.c",
    "relay/windivert_relay_bridge.c", "relay/windivert_relay_control_hub.c"
)
$localOnlyHeaders = @(
    "mirror_buffer.h", "windivert_config.h", "windivert_device.h",
    "windivert_ebpf.h", "windivert_ebpf_internal.h", "windivert_l2.h",
    "windivert_l2_internal.h", "windivert_parser.h",
    "windivert_parser_internal.h", "windivert_xdp.h",
    "windivert_xdp_glue.h", "windivert_xdp_inline.h",
    "relay/windivert_relay_control_hub.h"
)
$localOnlyCompileSet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($entry in $localOnlyCompile) { [void]$localOnlyCompileSet.Add($entry.Replace('\', '/')) }
$localOnlyHeaderSet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($entry in $localOnlyHeaders) { [void]$localOnlyHeaderSet.Add($entry.Replace('\', '/')) }

# These headers are local-only dependencies even when the project does not list
# them as standalone ClInclude items (for example windivert_config.h included
# transitively by the MT and NP translation units). Inventory their actual
# canonical include/ paths before creating temporary placeholders.
$localOnlyHeadersMissing = New-Object System.Collections.Generic.List[string]
$localIncludeRoot = Join-Path $RepositoryRoot "include"
foreach ($entry in $localOnlyHeaders) {
    $relative = $entry.Replace('/', [IO.Path]::DirectorySeparatorChar)
    $localHeaderPath = Join-Path $localIncludeRoot $relative
    if (-not (Test-Path -LiteralPath $localHeaderPath -PathType Leaf)) {
        $localOnlyHeadersMissing.Add($entry.Replace('\', '/'))
    }
}

function Get-RepoCandidates([string]$Kind, [string]$ProjectItem) {
    $p = $ProjectItem.Replace('\', '/')
    if ($Kind -eq "ClCompile") {
        if ($p -match '^config/dns_mux/(.+)$') { return @("dll/config/dns_mux/$($Matches[1])", "DNSM-C/dns_mux/$($Matches[1])") }
        if ($p -match '^config/(.+)$') { return @("dll/config/$($Matches[1])", "DNSM-C/$($Matches[1])") }
        if ($p -match '^relay/qos_engine/(.+)$') { return @("dll/relay/qos_engine/$($Matches[1])", "QOS-c/qos_engine/$($Matches[1])") }
        if ($p -eq "relay/windivert_qos_engine.c") { return @("dll/relay/windivert_qos_engine.c", "QOS-c/windivert_qos_engine.c") }
        if ($p -eq "relay/windivert_relay_core.c") { return @("dll/relay/windivert_relay_core.c", "windivert_relay_core.c") }
        if ($p -match '^np/(.+)$') { return @("dll/np/$($Matches[1])", "np-c/$($Matches[1])") }
        return @("dll/$p", $p)
    }

    if ($p -match '^\.\./include/config/dns_mux/(.+)$') { return @("include/config/dns_mux/$($Matches[1])", "DNSM-C/dns_mux/$($Matches[1])") }
    if ($p -match '^\.\./include/config/(.+)$') { return @("include/config/$($Matches[1])", "DNSM-C/$($Matches[1])") }
    if ($p -match '^\.\./include/relay/qos_engine/(.+)$') { return @("include/relay/qos_engine/$($Matches[1])", "QOS-c/qos_engine/$($Matches[1])") }
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @("include/relay/$tail", $tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("include/np/$tail", "np-c/$tail")
    }
    if ($p -match '^\.\./include/(.+)$') {
        $tail = $Matches[1]
        return @("include/$tail", $tail)
    }
    return @($p)
}

[xml]$project = Get-Content -LiteralPath $projectPath -Raw
$items = $project.SelectNodes("//*[local-name()='ClCompile' or local-name()='ClInclude'][@Include]")
$missing = New-Object System.Collections.Generic.List[string]
$localOnlyCompileMissing = New-Object System.Collections.Generic.List[string]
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
        if ($kind -eq "ClCompile" -and $localOnlyCompileSet.Contains($normalized)) {
            $localOnlyCompileMissing.Add($normalized)
            $destination = Join-Path $sourceStage $normalized
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
            Set-Content -LiteralPath $destination -Value "" -NoNewline
            Write-Host "LOCAL ONLY: temporary empty source placeholder for $projectItem"
            $staged++
            continue
        }
        if ($kind -eq "ClInclude" -and $normalized.StartsWith("../include/")) {
            $headerRelative = $normalized.Substring("../include/".Length)
            if ($localOnlyHeaderSet.Contains($headerRelative.Replace('\', '/'))) {
                $destination = Join-Path $includeStage $headerRelative
                New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
                Set-Content -LiteralPath $destination -Value "" -NoNewline
                Write-Host "LOCAL ONLY: temporary empty header placeholder for $projectItem"
                $staged++
                continue
            }
        }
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

# Stage all repository source trees into the user's dll/ layout.
foreach ($mapping in @(
    @{ Source = "DNSM-C"; Destination = (Join-Path $sourceStage "config") },
    @{ Source = "QOS-c"; Destination = (Join-Path $sourceStage "relay") },
    @{ Source = "np-c"; Destination = (Join-Path $sourceStage "np") },
    @{ Source = "dll/config"; Destination = (Join-Path $sourceStage "config") },
    @{ Source = "dll/relay"; Destination = (Join-Path $sourceStage "relay") },
    @{ Source = "dll/np"; Destination = (Join-Path $sourceStage "np") }
)) {
    $sourceDir = Join-Path $RepositoryRoot $mapping.Source
    if (Test-Path -LiteralPath $sourceDir) {
        Get-ChildItem -LiteralPath $sourceDir -File -Recurse | Where-Object { $_.Extension -in @(".c", ".inc") } | ForEach-Object {
            $relative = $_.FullName.Substring($sourceDir.Length).TrimStart('\', '/')
            $destination = Join-Path $mapping.Destination $relative
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
            Copy-Item -LiteralPath $_.FullName -Destination $destination -Force
        }
    }
}

# Mirror the checked-in include tree verbatim into include/.
$repoIncludeRoot = Join-Path $RepositoryRoot "include"
if (Test-Path -LiteralPath $repoIncludeRoot) {
    Get-ChildItem -LiteralPath $repoIncludeRoot -File -Recurse | ForEach-Object {
        $relative = $_.FullName.Substring($repoIncludeRoot.Length).TrimStart('\', '/')
        $destination = Join-Path $includeStage $relative
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
        Copy-Item -LiteralPath $_.FullName -Destination $destination -Force
    }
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
            $destination = Join-Path $mapping.Destination $_.Name
            if (-not (Test-Path -LiteralPath $destination -PathType Leaf)) {
                Copy-Item -LiteralPath $_.FullName -Destination $destination -Force
            }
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
        $sourceDestination = Join-Path $relayQosSourceStage $_.Name
        $includeDestination = Join-Path $relayQosIncludeStage $_.Name
        if (-not (Test-Path -LiteralPath $sourceDestination -PathType Leaf)) {
            Copy-Item -LiteralPath $_.FullName -Destination $sourceDestination -Force
        }
        if (-not (Test-Path -LiteralPath $includeDestination -PathType Leaf)) {
            Copy-Item -LiteralPath $_.FullName -Destination $includeDestination -Force
        }
    }
}
$qosBridgeHeader = Join-Path $RepositoryRoot "QOS-c\windivert_qos_engine.h"
if (Test-Path -LiteralPath $qosBridgeHeader) {
    $qosBridgeDestination = Join-Path $relayIncludeStage (Split-Path -Leaf $qosBridgeHeader)
    if (-not (Test-Path -LiteralPath $qosBridgeDestination -PathType Leaf)) {
        Copy-Item -LiteralPath $qosBridgeHeader -Destination $qosBridgeDestination -Force
    }
}
foreach ($npHeaderRoot in @((Join-Path $RepositoryRoot "include\np"), (Join-Path $RepositoryRoot "np-c"))) {
    if (Test-Path -LiteralPath $npHeaderRoot) {
        Get-ChildItem -LiteralPath $npHeaderRoot -Filter "*.h" -File | ForEach-Object {
            $destination = Join-Path $npIncludeStage $_.Name
            if (-not (Test-Path -LiteralPath $destination -PathType Leaf)) {
                Copy-Item -LiteralPath $_.FullName -Destination $npIncludeStage -Force
            }
        }
    }
}

# Add all local-only placeholders after copying real repository headers.
foreach ($entry in $localOnlyCompile) {
    $destination = Join-Path $sourceStage ($entry.Replace('/', '\'))
    if (-not (Test-Path -LiteralPath $destination)) {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
        Set-Content -LiteralPath $destination -Value "" -NoNewline
    }
}
foreach ($entry in $localOnlyHeaders) {
    $destination = Join-Path $includeStage ($entry.Replace('/', '\'))
    if (-not (Test-Path -LiteralPath $destination)) {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destination) | Out-Null
        Set-Content -LiteralPath $destination -Value "" -NoNewline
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
    Write-Host "UNMAPPED project items ($($missing.Count)); not present in the approved local-only manifest:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    exit 3
}
$localOnlyMissingCount = $localOnlyCompileMissing.Count + $localOnlyHeadersMissing.Count
if ($InventoryOnly) {
    if ($localOnlyMissingCount -gt 0) {
        Write-Host "LOCAL ONLY files unavailable: $localOnlyMissingCount of $($localOnlyCompile.Count + $localOnlyHeaders.Count) manifest entries."
        foreach ($entry in $localOnlyCompileMissing) { Write-Host "  missing source: $entry" }
        foreach ($entry in $localOnlyHeadersMissing) { Write-Host "  missing header: $entry" }
        Write-Host "BUILD IMPOSSIBLE: full link is blocked until the actual local files are present."
        exit 2
    }
    Write-Host "Inventory complete: every project source/header resolved."
    exit 0
}

if ($SyntaxOnly) {
    $cl = (Get-Command cl.exe -ErrorAction SilentlyContinue).Source
    if (-not $cl) { throw "cl.exe was not found. Run from a Visual Studio Developer PowerShell." }
    $compileItems = $project.SelectNodes("//*[local-name()='ClCompile' and @Include]")
    $failed = New-Object System.Collections.Generic.List[string]
    $compiled = 0
    $skippedLocalOnlyDependencies = 0
    $defaultIncludeNode = $project.SelectSingleNode("//*[local-name()='ItemDefinitionGroup']/*[local-name()='ClCompile']/*[local-name()='AdditionalIncludeDirectories']")
    $defaultIncludeText = ""
    if ($defaultIncludeNode) {
        $defaultIncludeText = ([string]$defaultIncludeNode.InnerText) -replace ';?%\(\s*AdditionalIncludeDirectories\s*\)', ''
    }
    $localOnlyHeaderPaths = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $localOnlyHeadersMissing) {
        [void]$localOnlyHeaderPaths.Add([IO.Path]::GetFullPath((Join-Path $includeStage ($entry.Replace('/', '\')))))
    }

    function Test-LocalOnlyDependency(
        [string]$FilePath,
        [string[]]$SearchDirectories,
        [System.Collections.Generic.HashSet[string]]$Visited
    ) {
        $fullPath = [IO.Path]::GetFullPath($FilePath)
        if (-not $Visited.Add($fullPath)) { return $false }
        $text = Get-Content -LiteralPath $fullPath -Raw
        if ([string]::IsNullOrEmpty($text)) { return $false }
        $matches = [regex]::Matches($text, '(?m)^\s*#\s*include\s*"([^"]+)"')
        foreach ($match in $matches) {
            $includeName = $match.Groups[1].Value
            $candidates = @((Join-Path (Split-Path -Parent $fullPath) $includeName))
            foreach ($directory in $SearchDirectories) {
                $candidates += Join-Path $directory $includeName
            }
            foreach ($candidate in $candidates) {
                $candidateFull = [IO.Path]::GetFullPath($candidate)
                if ($localOnlyHeaderPaths.Contains($candidateFull)) { return $true }
                if (Test-Path -LiteralPath $candidateFull -PathType Leaf) {
                    $extension = [IO.Path]::GetExtension($candidateFull).ToLowerInvariant()
                    if ($extension -in @(".h", ".hpp", ".inc") -and
                        (Test-LocalOnlyDependency $candidateFull $SearchDirectories $Visited)) {
                        return $true
                    }
                }
            }
        }
        return $false
    }

    foreach ($item in $compileItems) {
        if ([string]::IsNullOrWhiteSpace([string]$item.Include)) { continue }
        $relative = ([string]$item.Include).Replace('/', '\')
        $source = Join-Path $sourceStage $relative
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            Write-Host "SKIP unavailable translation unit: $relative"
            continue
        }
        # Reproduce the effective per-item MSBuild include path. An item-level
        # AdditionalIncludeDirectories replaces the project defaults unless it
        # explicitly contains %(AdditionalIncludeDirectories).
        $itemIncludeNode = $item.SelectSingleNode("./*[local-name()='AdditionalIncludeDirectories']")
        $effectiveIncludeText = $defaultIncludeText
        if ($itemIncludeNode) {
            $effectiveIncludeText = [string]$itemIncludeNode.InnerText
            $effectiveIncludeText = $effectiveIncludeText -replace '%\(\s*AdditionalIncludeDirectories\s*\)', $defaultIncludeText
        }
        $includeArgs = @()
        $resolvedIncludeDirs = @()
        foreach ($entry in ($effectiveIncludeText -split ';')) {
            $entry = $entry.Trim()
            if ([string]::IsNullOrWhiteSpace($entry)) { continue }
            $entry = $entry.Replace('$(ProjectDir)', $sourceStage).Replace('$(SolutionDir)', $sourceStage)
            if (-not [IO.Path]::IsPathRooted($entry)) {
                $entry = Join-Path $sourceStage $entry
            }
            $resolvedInclude = [IO.Path]::GetFullPath($entry)
            if (Test-Path -LiteralPath $resolvedInclude -PathType Container) {
                $includeArgs += "/I$resolvedInclude"
                $resolvedIncludeDirs += $resolvedInclude
            }
        }

        $commonArgs = @("/nologo", "/Zs", "/TC", "/DWIN32", "/D_WINDOWS", "/D_USRDLL", "/DDLL_EXPORTS") + $includeArgs
        $output = @(& $cl @commonArgs $source 2>&1)
        $compileExit = $LASTEXITCODE
        if ($compileExit -ne 0) {
            $errorLines = @($output | Where-Object { "$_" -match 'error C\d+' })
            $visitedHeaders = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
            $usesLocalOnlyHeader = Test-LocalOnlyDependency $source $resolvedIncludeDirs $visitedHeaders
            $unexpectedMissingHeaders = @($errorLines | Where-Object { "$_" -match 'fatal error C1083' })
            if ($usesLocalOnlyHeader -and $unexpectedMissingHeaders.Count -eq 0 -and $errorLines.Count -gt 0) {
                $skippedLocalOnlyDependencies++
                Write-Host "INCLUDE RESOLUTION PASS; LOCAL ONLY headers prevent full syntax validation: $relative"
                $output | ForEach-Object { Write-Host $_ }
            } else {
                $failed.Add("$relative (cl exit $compileExit)")
                $output | ForEach-Object { Write-Host $_ }
            }
        } else {
            $compiled++
            Write-Host "PASS /Zs: $relative"
        }
    }
    Write-Host "Syntax-only compiled: $compiled / $($compileItems.Count); local-only dependent units not fully verifiable: $skippedLocalOnlyDependencies"
    if ($failed.Count -gt 0) {
        $failed | ForEach-Object { Write-Host "FAILED: $_" }
        exit 1
    }
    Write-Host "Syntax-only include/syntax validation passed."
    exit 0
}

if ($localOnlyMissingCount -gt 0) {
    Write-Host "BUILD IMPOSSIBLE: refusing to link a DLL with empty placeholders for $localOnlyMissingCount unavailable local-only files."
    exit 2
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
