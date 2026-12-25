$ErrorActionPreference = "Stop"
$scriptPath = Join-Path $PSScriptRoot "..\tools\build\build_win_divert.ps1"
$repoRoot = Join-Path $env:TEMP ("np-local-build-resolver-" + [Guid]::NewGuid().ToString("N"))
$buildRoot = Join-Path $env:TEMP ("np-local-build-stage-" + [Guid]::NewGuid().ToString("N"))
$missingBuildRoot = "$buildRoot-missing"
try {
    $dllRoot = Join-Path $repoRoot "dll"
    $includeRoot = Join-Path $repoRoot "include"
    New-Item -ItemType Directory -Force -Path $dllRoot, $includeRoot | Out-Null

    @'
<Project>
  <ItemGroup>
    <ClCompile Include="mirror_buffer.c" />
    <ClInclude Include="..\include\mirror_buffer.h" />
  </ItemGroup>
</Project>
'@ | Set-Content -LiteralPath (Join-Path $dllRoot "windivert.vcxproj") -Encoding utf8
    '<Project><ItemGroup><ClCompile Include="missing-root-mirror.c" /></ItemGroup></Project>' |
        Set-Content -LiteralPath (Join-Path $repoRoot "windivert.vcxproj") -Encoding utf8

    @'
#include "mirror_buffer.h"
int local_mirror_source(void) { return 7; }
'@ | Set-Content -LiteralPath (Join-Path $dllRoot "mirror_buffer.c") -Encoding ascii
    @'
#pragma once
#define LOCAL_MIRROR_HEADER 7
'@ | Set-Content -LiteralPath (Join-Path $includeRoot "mirror_buffer.h") -Encoding ascii

    # The local-only manifest is recursive: seed every declared local header
    # so this positive fixture represents a complete local include tree.
    $otherLocalHeaders = @(
        "windivert_config.h", "windivert_device.h",
        "windivert_ebpf.h", "windivert_ebpf_internal.h",
        "windivert_l2.h", "windivert_l2_internal.h",
        "windivert_parser.h", "windivert_parser_internal.h",
        "windivert_xdp.h", "windivert_xdp_glue.h",
        "windivert_xdp_inline.h", "relay\windivert_relay_control_hub.h"
    )
    foreach ($relative in $otherLocalHeaders) {
        $headerPath = Join-Path $includeRoot $relative
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $headerPath) | Out-Null
        "#pragma once" | Set-Content -LiteralPath $headerPath -Encoding ascii
    }

    & pwsh -NoProfile -File $scriptPath -RepositoryRoot $repoRoot -BuildRoot $buildRoot -InventoryOnly
    $completeExit = $LASTEXITCODE
    if ($completeExit -ne 0) {
        throw "Inventory must pass when local-only source/header bodies are present; exit=$completeExit"
    }

    $stagedProject = Get-Content -LiteralPath (Join-Path $buildRoot "src\windivert.vcxproj") -Raw
    $stagedSource = Get-Content -LiteralPath (Join-Path $buildRoot "src\mirror_buffer.c") -Raw
    $stagedHeader = Get-Content -LiteralPath (Join-Path $buildRoot "include\mirror_buffer.h") -Raw
    if ($stagedProject -notmatch 'mirror_buffer.c' -or $stagedProject -match 'missing-root-mirror.c') {
        throw "The dll\windivert.vcxproj project was not selected over the root mirror project."
    }
    if ($stagedSource -notmatch 'local_mirror_source' -or $stagedHeader -notmatch 'LOCAL_MIRROR_HEADER') {
        throw "Real local dll/include file bodies were not staged."
    }

    Remove-Item -LiteralPath (Join-Path $dllRoot "mirror_buffer.c") -Force
    Remove-Item -LiteralPath (Join-Path $includeRoot "mirror_buffer.h") -Force
    & pwsh -NoProfile -File $scriptPath -RepositoryRoot $repoRoot -BuildRoot $missingBuildRoot -InventoryOnly
    $missingExit = $LASTEXITCODE
    if ($missingExit -ne 2) {
        throw "Inventory must return 2 when approved local-only source/header bodies are absent; exit=$missingExit"
    }
    Write-Host "PASS: local dll project/source/include discovery and missing-file gate."
    $global:LASTEXITCODE = 0
}
finally {
    Remove-Item -LiteralPath $buildRoot, $missingBuildRoot, $repoRoot -Recurse -Force -ErrorAction SilentlyContinue
}
