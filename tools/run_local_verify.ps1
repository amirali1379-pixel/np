[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path,
    [string]$T13Manifest
)

$ErrorActionPreference = "Stop"
$RepositoryRoot = (Resolve-Path -LiteralPath $RepositoryRoot).Path
$LogPath = Join-Path $RepositoryRoot "local-verify.log"
$BuildScript = Join-Path $RepositoryRoot "tools\build\build_win_divert.ps1"
$Failed = 0

Start-Transcript -Path $LogPath -Force | Out-Null

function Invoke-VerifyStep([string]$Name, [scriptblock]$Action) {
    $global:LASTEXITCODE = 0
    Write-Host "========== $Name =========="
    try {
        & $Action
        if ($LASTEXITCODE -ne 0) {
            throw "Native command returned exit code $LASTEXITCODE"
        }
        Write-Host "STEP_RESULT=PASS ($Name)"
    }
    catch {
        $script:Failed++
        Write-Host "STEP_RESULT=FAIL ($Name): $($_.Exception.Message)"
    }
}

function Initialize-VsDevEnvironment {
    if ((Get-Command cl.exe -ErrorAction SilentlyContinue) -and
        $env:VSCMD_ARG_TGT_ARCH -eq "x64") {
        Write-Host "Using the existing MSVC x64 developer environment."
        return
    }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
        throw "vswhere.exe not found; open an x64 Native Tools PowerShell or install Visual Studio C++ tools."
    }
    $installation = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($LASTEXITCODE -ne 0 -or -not $installation) {
        throw "Visual Studio x64 C++ toolchain installation was not found."
    }
    $devCmd = Join-Path $installation "Common7\Tools\VsDevCmd.bat"
    if (-not (Test-Path -LiteralPath $devCmd -PathType Leaf)) {
        throw "VsDevCmd.bat not found under $installation"
    }
    $commandLine = '"' + $devCmd + '" -no_logo -arch=x64 -host_arch=x64 && set'
    $environmentLines = & $env:ComSpec /d /s /c $commandLine
    if ($LASTEXITCODE -ne 0) { throw "VsDevCmd.bat failed: $LASTEXITCODE" }
    foreach ($line in $environmentLines) {
        $separator = $line.IndexOf('=')
        if ($separator -le 0) { continue }
        $name = $line.Substring(0, $separator)
        $value = $line.Substring($separator + 1)
        [Environment]::SetEnvironmentVariable($name, $value, 'Process')
    }
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue) -or
        $env:VSCMD_ARG_TGT_ARCH -ne "x64") {
        throw "MSVC x64 environment import completed but x64 cl.exe is unavailable."
    }
    Write-Host "Initialized Visual Studio x64 C++ environment from $installation"
}

function Invoke-MSVCStandaloneTest([string]$SourceRelativePath, [switch]$NoWarningsAsErrors) {
    $cl = Get-Command cl.exe -ErrorAction Stop
    $temp = Join-Path $env:TEMP "np-windows-tests-local-verify"
    New-Item -ItemType Directory -Force -Path $temp | Out-Null
    $source = Join-Path $RepositoryRoot $SourceRelativePath
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        throw "Required Windows test source not found: $SourceRelativePath"
    }
    $exeName = [IO.Path]::GetFileNameWithoutExtension($SourceRelativePath) + ".exe"
    $exe = Join-Path $temp $exeName
    $includeArgs = @(
        "/I$RepositoryRoot",
        "/I$(Join-Path $RepositoryRoot 'np-c')",
        "/I$(Join-Path $RepositoryRoot 'include')",
        "/I$(Join-Path $RepositoryRoot 'include\np')",
        "/I$(Join-Path $RepositoryRoot 'QOS-c')",
        "/I$(Join-Path $RepositoryRoot 'QOS-c\qos_engine')",
        "/I$(Join-Path $RepositoryRoot 'DNSM-C')",
        "/I$(Join-Path $RepositoryRoot 'DNSM-C\dns_mux')"
    )
    $compilerArgs = @('/nologo', '/W4', '/TC')
    if (-not $NoWarningsAsErrors) { $compilerArgs += '/WX' }
    & $cl.Source @compilerArgs @includeArgs $source "/Fe$exe"
    if ($LASTEXITCODE -ne 0) { throw "MSVC compile failed for $SourceRelativePath (exit=$LASTEXITCODE)" }
    & $exe
    if ($LASTEXITCODE -ne 0) { throw "Windows test failed for $SourceRelativePath (exit=$LASTEXITCODE)" }
}

function Invoke-ChildPowerShell([string]$ScriptPath, [string[]]$Arguments = @()) {
    if (-not (Test-Path -LiteralPath $ScriptPath -PathType Leaf)) {
        throw "Required script not found: $ScriptPath"
    }
    $argumentText = '-NoProfile -ExecutionPolicy Bypass -File "' + $ScriptPath + '"'
    if ($Arguments.Count -gt 0) { $argumentText += " " + ($Arguments -join " ") }
    $process = Start-Process -FilePath "powershell.exe" -ArgumentList $argumentText -WorkingDirectory $RepositoryRoot -Wait -PassThru -NoNewWindow
    if ($process.ExitCode -ne 0) {
        throw "$ScriptPath failed with exit code $($process.ExitCode)"
    }
}

try {
    Push-Location $RepositoryRoot

    Invoke-VerifyStep "Initialize Visual Studio x64 toolchain" {
        Initialize-VsDevEnvironment
    }

    Invoke-VerifyStep "Complete local project inventory gate" {
        Invoke-ChildPowerShell $BuildScript @("-InventoryOnly")
    }

    Invoke-VerifyStep "Full WinDivert DLL Release|x64 build" {
        Invoke-ChildPowerShell $BuildScript @("-Configuration", "Release", "-Platform", "x64")
    }

    $nativeTests = @(
        "tests\cake_shaper_arithmetic_test.c",
        "tests\dns_async_hook_latency_test.c",
        "tests\dns_cache_bridge_packet_test.c",
        "tests\dns_mux_domain_match_test.c",
        "tests\dns_mux_persist_time_test.c",
        "tests\dns_mux_persist_crc_test.c",
        "tests\gamebubble_qos_np_override_test.c",
        "tests\gamebubble_tcp_rtt_state_test.c",
        "tests\gamebubble_ipv6_flow_key_test.c",
        "tests\gamebubble_ipv6_parser_test.c",
        "tests\gamebubble_tech_test.c"
    )
    foreach ($source in $nativeTests) {
        Invoke-VerifyStep "MSVC $source" {
            if ($source -eq "tests\dns_cache_bridge_packet_test.c") {
                Invoke-MSVCStandaloneTest $source -NoWarningsAsErrors
            }
            else {
                Invoke-MSVCStandaloneTest $source
            }
        }
    }

    Invoke-VerifyStep "Production COBALT state test (MSVC)" {
        $cl = Get-Command cl.exe -ErrorAction Stop
        $temp = Join-Path $env:TEMP "np-cobalt-local-verify"
        $shim = Join-Path $temp "shim"
        $configShim = Join-Path $shim "config"
        New-Item -ItemType Directory -Force -Path $configShim | Out-Null
        @"
#define CC_LOG_INFO 1
#define CC_LOG_ERROR 2
#define CC_LOG_TRACE 3
#define WdxControlLogAt(...) ((void)0)
#define WdxControlLog(...) ((void)0)
"@ | Set-Content -Encoding ascii (Join-Path $configShim "windivert_control_center.h")
        $exe = Join-Path $temp "cake_cobalt_state_test.exe"
        & $cl.Source /nologo /W4 /TC "/I$shim" "/I$(Join-Path $RepositoryRoot 'np-c')" "/I$(Join-Path $RepositoryRoot 'include')" "/I$(Join-Path $RepositoryRoot 'include\np')" (Join-Path $RepositoryRoot "tests\cake_cobalt_state_test.c") (Join-Path $RepositoryRoot "np-c\windivert_np_cake_cobalt.c") "/Fe$exe"
        if ($LASTEXITCODE -ne 0) { throw "COBALT MSVC compile failed: $LASTEXITCODE" }
        & $exe
        if ($LASTEXITCODE -ne 0) { throw "COBALT state test failed: $LASTEXITCODE" }
    }

    Invoke-VerifyStep "GameBubble idle/reseed, production replay and Logic 2 isolation tests" {
        Invoke-ChildPowerShell (Join-Path $RepositoryRoot "tests\run_gamebubble_idle_reseed_tests.ps1")
    }

    Invoke-VerifyStep "Four-Logic production bit-identical Golden" {
        Invoke-ChildPowerShell (Join-Path $RepositoryRoot "tests\run_gamebubble_all_logic_golden.ps1")
    }

    Invoke-VerifyStep "Logic 2 production isolation Golden" {
        Invoke-ChildPowerShell (Join-Path $RepositoryRoot "tests\run_gamebubble_logic2_isolation_golden.ps1")
    }

    Invoke-VerifyStep "Pattern Memory and Trace Python tests" {
        $python = Get-Command python.exe -ErrorAction Stop
        & $python.Source -m unittest discover -s (Join-Path $RepositoryRoot "tools\tests") -p "test_*.py" -v
        if ($LASTEXITCODE -ne 0) { throw "Python Pattern Memory tests failed: $LASTEXITCODE" }
    }

    Invoke-VerifyStep "Native Pattern Memory trainer (MSVC and Python differential)" {
        $cl = Get-Command cl.exe -ErrorAction Stop
        $python = Get-Command python.exe -ErrorAction Stop
        $temp = Join-Path $env:TEMP "gbmt-native-local-verify"
        New-Item -ItemType Directory -Force -Path $temp | Out-Null
        $exe = Join-Path $temp "gbmt-native-test.exe"
        & $cl.Source /nologo /TC /W3 "/I$(Join-Path $RepositoryRoot 'include')" "/I$(Join-Path $RepositoryRoot 'include\np')" "/I$(Join-Path $RepositoryRoot 'include\config')" (Join-Path $RepositoryRoot "dll\np\windivert_np_gamebubble_trainer_core.c") (Join-Path $RepositoryRoot "dll\np\windivert_np_gamebubble_memory_trainer.c") (Join-Path $RepositoryRoot "tests\portable\native_trainer_test.c") "/Fe$exe" /link bcrypt.lib
        if ($LASTEXITCODE -ne 0) { throw "Native trainer MSVC compile failed: $LASTEXITCODE" }
        & $python.Source (Join-Path $RepositoryRoot "tests\portable\test_native_trainer.py") $exe
        if ($LASTEXITCODE -ne 0) { throw "Native trainer/Python differential test failed: $LASTEXITCODE" }
        & $cl.Source /nologo /TC /W3 "/I$(Join-Path $RepositoryRoot 'dll')" "/I$(Join-Path $RepositoryRoot 'tests\portable\control-center-stubs')" "/I$(Join-Path $RepositoryRoot 'include')" "/I$(Join-Path $RepositoryRoot 'include\np')" "/I$(Join-Path $RepositoryRoot 'include\config')" /c (Join-Path $RepositoryRoot "dll\np\windivert_np_gamebubble_memory.c") "/Fo$(Join-Path $temp 'gbm-memory.obj')"
        if ($LASTEXITCODE -ne 0) { throw "Native memory integration MSVC compile failed: $LASTEXITCODE" }
        & $python.Source (Join-Path $RepositoryRoot "tests\portable\check_native_wiring.py")
        if ($LASTEXITCODE -ne 0) { throw "Native memory wiring test failed: $LASTEXITCODE" }
    }

    $pythonTests = @(
        "check_ipv6_flow_key.py",
        "check_gamebubble_fingerprint_bidirectional.py",
        "check_gamebubble_cake_accounting.py",
        "check_np_dequeue_event.py",
        "check_cake_drop_ownership.py",
        "check_cake_shutdown_drain.py",
        "check_cake_shaper_overflow.py",
        "check_dns_mux_response_validation.py",
        "check_dns_async_nonblocking.py",
        "check_gamebubble_logic2_isolation.py",
        "check_gamebubble_capture_timestamp.py",
        "check_gbmem_trace_recovery.py",
        "check_local_include_layout.py",
        "check_cake_config_mapping.py"
    )
    foreach ($name in $pythonTests) {
        Invoke-VerifyStep "Python guard $name" {
            $python = Get-Command python.exe -ErrorAction Stop
            $testPath = Join-Path $RepositoryRoot ("tests\$name")
            & $python.Source $testPath
            if ($LASTEXITCODE -ne 0) { throw "$name failed: $LASTEXITCODE" }
        }
    }

    if (-not [string]::IsNullOrWhiteSpace($T13Manifest)) {
        Invoke-VerifyStep "T13 held-out-session Off/Shadow/Active acceptance" {
            $manifestCandidate = if ([System.IO.Path]::IsPathRooted($T13Manifest)) {
                $T13Manifest
            } else {
                Join-Path $RepositoryRoot $T13Manifest
            }
            $manifestPath = (Resolve-Path -LiteralPath $manifestCandidate).Path
            $python = Get-Command python.exe -ErrorAction Stop
            $reportDirectory = Join-Path $env:TEMP "GameBubble"
            New-Item -ItemType Directory -Force -Path $reportDirectory | Out-Null
            $reportPath = Join-Path $reportDirectory "t13-acceptance-report.json"
            & $python.Source (Join-Path $RepositoryRoot "tools\gamebubble_t13_acceptance.py") --manifest $manifestPath --json-out $reportPath
            if ($LASTEXITCODE -ne 0) { throw "T13 held-out acceptance failed: $LASTEXITCODE" }
            Write-Host "T13_REPORT=$reportPath"
        }
    }
    else {
        Write-Host "STEP_RESULT=SKIP (T13 acceptance; pass -T13Manifest after collecting held-out production replay CSVs)"
    }

    Invoke-VerifyStep "Local build resolver fixture" {
        $pwsh = Get-Command pwsh.exe -ErrorAction SilentlyContinue
        if (-not $pwsh) {
            Write-Host "LOCAL-VERIFY: pwsh.exe is unavailable; the GitHub Windows workflow owns this fixture."
        }
        else {
            & $pwsh.Source -NoProfile -File (Join-Path $RepositoryRoot "tests\check_local_build_resolver.ps1")
            if ($LASTEXITCODE -ne 0) { throw "Local build resolver fixture failed: $LASTEXITCODE" }
        }
    }

    $bash = Get-Command bash.exe -ErrorAction SilentlyContinue
    $gcc = Get-Command gcc.exe -ErrorAction SilentlyContinue
    if ($bash -and $gcc) {
        Invoke-VerifyStep "Complete portable suite (GCC/Linux via Bash)" {
            & $bash.Source (Join-Path $RepositoryRoot "tests\run_portable.sh")
            if ($LASTEXITCODE -ne 0) { throw "Portable suite failed: $LASTEXITCODE" }
        }
    }
    else {
        Write-Host "STEP_RESULT=SKIP (portable suite; bash.exe and gcc.exe are not both available; CI owns this check)"
    }
}
finally {
    Pop-Location
    Stop-Transcript | Out-Null
}

$result = if ($Failed -eq 0) { "PASS" } else { "FAIL" }
Add-Content -LiteralPath $LogPath -Value "RESULT=$result"
Write-Host "RESULT=$result"
if ($Failed -ne 0) { exit 1 }
exit 0
