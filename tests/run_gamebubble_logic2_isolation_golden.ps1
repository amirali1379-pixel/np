$ErrorActionPreference = "Stop"
$repoRoot = Split-Path -Parent $PSScriptRoot
$buildRoot = Join-Path $env:TEMP "gamebubble-logic2-isolation-golden"
$baselineRoot = Join-Path $buildRoot "baseline-worktree"
$baseSha = "c6ca4a996e11a9018f466ce24a2cb43a9c32d3d6"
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
        $npInclude = Join-Path $Root "np-c"
        $includeRoot = Join-Path $Root "include"
        $includeNp = Join-Path (Join-Path $Root "include") "np"
        Write-Host "Golden build root ($Tag): $Root"
        Write-Host "Golden include roots ($Tag): $npInclude ; $includeRoot ; $includeNp"
        & git -C $Root rev-parse HEAD | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "$Tag root is not a valid worktree" }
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
        $productionSource = Join-Path $Root "dll\np\windivert_np_gamebubble.c"
        if (-not (Test-Path -LiteralPath $productionSource -PathType Leaf)) {
            $productionSource = Join-Path $Root "np-c\windivert_np_gamebubble.c"
        }
        $instrumentedSource = Join-Path (Split-Path -Parent $productionSource) "windivert_np_gamebubble_golden_diag.c"
        if (Test-Path -LiteralPath $instrumentedSource) {
            throw "Refusing to overwrite stale diagnostic source $instrumentedSource"
        }
        $instrumentedText = [System.IO.File]::ReadAllText($productionSource)
        $nl = [Environment]::NewLine
        $diagDeclaration = $nl + "extern VOID WdnpGbGoldenDiag(UINT32 stage, UINT32 model_logic, UINT32 dir, UINT32 protocol, UINT32 flags, UINT64 now_us, UINT64 cfg_ptr, UINT32 config_size, UINT32 config_gamebubble_offset, UINT32 gamebubble_enabled_offset, UINT32 gamebubble_selector_offset, UINT32 gamebubble_cfg_size, UINT32 gamebubble_struct_size, UINT32 gamebubble_cfg_ptr_offset);" + $nl
        $includeAnchor = '#include "config/windivert_control_center.h"'
        if (-not $instrumentedText.Contains($includeAnchor)) {
            throw "$Tag production source diagnostic include anchor missing"
        }
        $instrumentedText = $instrumentedText.Replace($includeAnchor, $includeAnchor + $diagDeclaration)

        $flagsExpr = '((gb != NULL) ? 1u : 0u) | ((gb && gb->Cfg) ? 2u : 0u) | ((gb && gb->Cfg && gb->Cfg->GameBubble.Enabled) ? 4u : 0u) | ((key != NULL) ? 8u : 0u) | ((rtt_key != NULL) ? 16u : 0u)'
        $layoutExpr = '(UINT64)(ULONG_PTR)(gb ? gb->Cfg : NULL), (UINT32)sizeof(WDNP_CONFIG), (UINT32)FIELD_OFFSET(WDNP_CONFIG, GameBubble), (UINT32)FIELD_OFFSET(WDNP_CFG_GAME_BUBBLE, Enabled), (UINT32)FIELD_OFFSET(WDNP_CFG_GAME_BUBBLE, OutboundUseResetBasedModelLogic), (UINT32)sizeof(WDNP_CFG_GAME_BUBBLE), (UINT32)sizeof(WDNP_GAMEBUBBLE), (UINT32)FIELD_OFFSET(WDNP_GAMEBUBBLE, Cfg)'
        $selectorPattern = '(?s)(model_logic\s*=\s*\(dir\s*==\s*0\)\s*\?\s*gc->OutboundUseResetBasedModelLogic\s*:\s*gc->InboundUseResetBasedModelLogic;\s*)'
        $outerStart = $instrumentedText.IndexOf("VOID WdnpGameBubbleOnPacket(")
        if ($outerStart -lt 0) { throw "$Tag public GameBubble packet entry not found" }
        $outerPrefix = $instrumentedText.Substring(0, $outerStart)
        $outerBody = $instrumentedText.Substring($outerStart)
        if ([regex]::Matches($outerBody, $selectorPattern).Count -lt 1) {
            throw "$Tag public packet selector diagnostic anchor missing"
        }
        $outerBody = [regex]::Replace($outerBody, $selectorPattern,
            ('$1' + "    WdnpGbGoldenDiag(1u, model_logic, dir, (key ? key->Protocol : 0u), $flagsExpr, now_us, $layoutExpr);" + $nl), 1)
        $instrumentedText = $outerPrefix + $outerBody

        $preStart = $instrumentedText.IndexOf("static VOID WdnpGameBubbleOnPacketPre64641ad")
        if ($preStart -lt 0) { throw "$Tag production Pre64641ad function not found" }
        $guard = '    if (!gb || !key || !rtt_key || !gb->Cfg || !gb->Cfg->GameBubble.Enabled || now_us == 0) return;'
        $guardAt = $instrumentedText.IndexOf($guard, $preStart)
        if ($guardAt -lt 0) { throw "$Tag production Pre64641ad guard not found" }
        $stage2 = "    WdnpGbGoldenDiag(2u, 0u, dir, (key ? key->Protocol : 0u), $flagsExpr, now_us, $layoutExpr);" + $nl
        $instrumentedText = $instrumentedText.Insert($guardAt, $stage2)
        $preStart = $instrumentedText.IndexOf("static VOID WdnpGameBubbleOnPacketPre64641ad")
        $guardAt = $instrumentedText.IndexOf($guard, $preStart)
        $afterGuard = $guardAt + $guard.Length
        $instrumentedText = $instrumentedText.Insert($afterGuard,
            $nl + "    WdnpGbGoldenDiag(3u, 0u, dir, (key ? key->Protocol : 0u), $flagsExpr, now_us, $layoutExpr);")

        $directionPattern = 'if \(\(dir == 0 && !gc->EnableOutbound\) \|\|\s*\(dir != 0 && !gc->EnableInbound\)\)\s*return;'
        $preText = $instrumentedText.Substring($preStart)
        $directionMatch = [regex]::Match($preText, $directionPattern)
        if (-not $directionMatch.Success) { throw "$Tag production direction guard not found" }
        $directionEnd = $preStart + $directionMatch.Index + $directionMatch.Length
        $instrumentedText = $instrumentedText.Insert($directionEnd,
            $nl + "    WdnpGbGoldenDiag(4u, 0u, dir, (key ? key->Protocol : 0u), $flagsExpr, now_us, $layoutExpr);")

        $preStart = $instrumentedText.IndexOf("static VOID WdnpGameBubbleOnPacketPre64641ad")
        $lockAt = $instrumentedText.IndexOf("    EnterCriticalSection(&gb->Lock);", $preStart)
        if ($lockAt -lt 0) { throw "$Tag production lock entry not found" }
        $instrumentedText = $instrumentedText.Insert($lockAt,
            "    WdnpGbGoldenDiag(5u, 0u, dir, (key ? key->Protocol : 0u), $flagsExpr, now_us, $layoutExpr);" + $nl)

        $preStart = $instrumentedText.IndexOf("static VOID WdnpGameBubbleOnPacketPre64641ad")
        $findAt = $instrumentedText.IndexOf("    f = npgb_find(gb, key, TRUE);", $preStart)
        if ($findAt -lt 0) { throw "$Tag production flow-create call not found" }
        $instrumentedText = $instrumentedText.Insert($findAt,
            "    WdnpGbGoldenDiag(6u, 0u, dir, (key ? key->Protocol : 0u), $flagsExpr, now_us, $layoutExpr);" + $nl)

        [System.IO.File]::WriteAllText($instrumentedSource, $instrumentedText, [System.Text.Encoding]::UTF8)
        $productionCompileExit = 0
        try {
            & cl.exe /nologo /showIncludes /W4 /TC /c "/I$shimRoot" "/I$npInclude" "/I$includeRoot" "/I$includeNp" "$instrumentedSource" "/Fo$productionObj" | Out-Host
            $productionCompileExit = $LASTEXITCODE
        }
        finally {
            Remove-Item -LiteralPath $instrumentedSource -Force -ErrorAction SilentlyContinue
        }
        if ($productionCompileExit -ne 0) { throw "$Tag production GameBubble compilation failed: $productionCompileExit" }
        $probeCompileExit = 0
        Write-Host "Golden probe compiler CWD ($Tag): $((Get-Location).Path)"
        Push-Location $Root
        try {
            & cl.exe /nologo /showIncludes /W4 /WX /TC /c "/I$npInclude" "/I$includeRoot" "/I$includeNp" "$Root\tests\$probeName" "/Fo$probeObj" | Out-Host
            $probeCompileExit = $LASTEXITCODE
        }
        finally {
            Pop-Location
        }
        if ($probeCompileExit -ne 0) { throw "$Tag golden probe compilation failed: $probeCompileExit" }

        # Current GameBubble links its trace and pattern-memory subsystems as
        # separate production translation units. Include each helper only when
        # that revision contains it, so the pinned pre-memory baseline remains
        # buildable without stubbing or changing production symbols.
        $linkObjects = @($probeObj, $productionObj)
        foreach ($helper in @("windivert_np_gamebubble_memory.c", "windivert_np_gamebubble_trace.c")) {
            $helperSource = Join-Path (Split-Path -Parent $productionSource) $helper
            if (Test-Path -LiteralPath $helperSource) {
                $helperObject = Join-Path $outDir ([IO.Path]::GetFileNameWithoutExtension($helper) + ".obj")
                & cl.exe /nologo /W4 /TC /DWIN32_LEAN_AND_MEAN /c "/I$shimRoot" "/I$npInclude" "/I$includeRoot" "/I$includeNp" $helperSource "/Fo$helperObject" | Out-Host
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
        # T1 intentionally changes post-idle diagnostics/reseed confidence.
        # Defer the post-transition portion of this pinned pre-T1 golden to T7,
        # which creates the new four-Logic baseline after T1-T6. Keep checking
        # every pre-gap packet and every other trace against this old baseline.
        if ($before.Length -gt 7 -and $after.Length -gt 7 -and
            $before[2] -ceq "idle-gaps" -and [int]$before[3] -ge 5) {
            # Only the first post-gap sample must not inflate confidence. Later
            # packets are fresh observations and may legitimately relearn it.
            if ([int]$before[3] -eq 5 -and [int]$after[7] -gt [int]$before[7]) {
                throw "First post-idle confidence increased: baseline=$($before[7]) head=$($after[7])"
            }
            continue
        }
        if (($before -join ',') -ceq ($after -join ',')) { continue }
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
    Write-Host "PASS pre-T1 production golden for all non-idle traces and pre-gap packets; post-idle sequence is deferred to T7 (first idle sample cannot inflate confidence)."
}
finally {
    if (Test-Path -LiteralPath $baselineRoot) {
        & git worktree remove --force $baselineRoot
        if ($LASTEXITCODE -ne 0) { Write-Warning "Could not remove temporary baseline worktree $baselineRoot" }
    }
    Pop-Location
}
