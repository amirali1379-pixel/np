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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Mirror DNS-Mux headers into the local include/config tree.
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

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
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
    foreach ($item in $compileItems) {
        $relative = ([string]$item.Include).Replace('/', '\')
        $source = Join-Path $sourceStage $relative
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            $failed.Add("Missing staged source: $relative")
            continue
        }
        $args = @("/nologo", "/Zs", "/TC", "/I$includeStage", "/I$sourceStage", "/I$(Join-Path $includeStage 'config')", "/I$(Join-Path $includeStage 'np')", "/I$(Join-Path $includeStage 'relay')", "/I$(Join-Path $includeStage 'relay\qos_engine')", "/I$(Join-Path $sourceStage 'relay')", "/I$(Join-Path $sourceStage 'relay\qos_engine')", "/I$(Join-Path $sourceStage 'np')")
        $args += @("/DWIN32", "/D_WINDOWS", "/D_USRDLL", "/DDLL_EXPORTS")
        & $cl @args $source
        if ($LASTEXITCODE -ne 0) { $failed.Add("$relative (cl exit $LASTEXITCODE)") } else { $compiled++ }
    }
    Write-Host "Syntax-only checked project ClCompile items: $compiled / $($compileItems.Count)"
    if ($failed.Count -gt 0) {
        $failed | ForEach-Object { Write-Error $_ }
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
) { return @("DNSM-C/dns_mux/$($Matches[1])") }
        if ($p -match '^config/(.+)
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
) { return @("DNSM-C/$($Matches[1])") }
        if ($p -match '^relay/qos_engine/(.+)
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
) { return @("QOS-c/qos_engine/$($Matches[1])") }
        if ($p -eq "relay/windivert_qos_engine.c") { return @("QOS-c/windivert_qos_engine.c") }
        if ($p -eq "relay/windivert_relay_core.c") { return @("windivert_relay_core.c") }
        if ($p -match '^np/(.+)
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
) { return @("np-c/$($Matches[1])") }
        return @($p)
    }

    if ($p -match '^\.\./include/config/dns_mux/(.+)
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
) { return @("DNSM-C/dns_mux/$($Matches[1])") }
    if ($p -match '^\.\./include/config/(.+)
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
) { return @("DNSM-C/$($Matches[1])") }
    if ($p -match '^\.\./include/relay/qos_engine/(.+)
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
) { return @("QOS-c/qos_engine/$($Matches[1])") }
    if ($p -match '^\.\./include/relay/(.+)$') {
        $tail = $Matches[1]
        return @($tail, "QOS-c/$tail")
    }
    if ($p -match '^\.\./include/np/(.+)$') {
        $tail = $Matches[1]
        return @("np-c/$tail", "include/np/$tail")
    }
    if ($p -match '^\.\./include/config/(.+)$') { return @("config/$($Matches[1])") }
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
    $candidates = @(Get-RepoCandidates $kind $projectItem)
    $source = $null
    foreach ($candidate in $candidates) {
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

    if ($kind -eq "ClInclude" -and $projectItem.Replace('\','/').StartsWith("../include/")) {
        $relative = $projectItem.Replace('\','/').Substring("../include/".Length)
        $destinationRoot = $includeStage
    } else {
        $relative = $projectItem.Replace('\','/')
        $destinationRoot = $sourceStage
    }
    $destination = Join-Path $destinationRoot ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
    $parent = Split-Path -Parent $destination
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $staged++
}

# Preserve local include resolution for relocated relay/ and np/ sources,
# including additive headers that are not explicit project items.
$relayHeaderStage = Join-Path $sourceStage "relay\qos_engine"
$relayIncludeStage = Join-Path $includeStage "relay\qos_engine"
New-Item -ItemType Directory -Force -Path $relayHeaderStage, $relayIncludeStage, (Join-Path $includeStage "np"), (Join-Path $includeStage "relay") | Out-Null
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "QOS-c\qos_engine") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $relayHeaderStage -Force
    Copy-Item -LiteralPath $_.FullName -Destination $relayIncludeStage -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "np-c") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot "include\np") -Filter "*.h" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $includeStage "np") -Force
}
foreach ($rootHeader in (Get-ChildItem -LiteralPath $RepositoryRoot -File | Where-Object { $_.Extension -in @(".h", ".def", ".rc") })) {
    Copy-Item -LiteralPath $rootHeader.FullName -Destination $sourceStage -Force
}
foreach ($name in @("windivert_relay_core.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination (Join-Path $includeStage "relay") -Force
    }
}
foreach ($name in @("windivert_mt_lane.h")) {
    $candidate = Join-Path $RepositoryRoot $name
    if (Test-Path -LiteralPath $candidate) {
        Copy-Item -LiteralPath $candidate -Destination $includeStage -Force
    }
}

Write-Host "Staged project items: $staged / $($items.Count)"
Write-Host "Build layout: $BuildRoot"
Write-Host "Project: $(Join-Path $sourceStage 'windivert.vcxproj')"
if ($missing.Count -gt 0) {
    Write-Host "Missing project files ($($missing.Count)); no empty shims were created and no project entries were removed:"
    foreach ($entry in $missing) { Write-Host "  $entry" }
    # InventoryOnly is a CI validation gate: unresolved project items must fail the job.
    exit 2
}
if ($InventoryOnly) {
    Write-Host "Inventory complete: every project source/header resolved."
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
