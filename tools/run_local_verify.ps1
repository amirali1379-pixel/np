[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path,
    [string]$LogPath = ""
)

$ErrorActionPreference = "Stop"
$RepositoryRoot = (Resolve-Path -LiteralPath $RepositoryRoot).Path
if ([string]::IsNullOrWhiteSpace($LogPath)) {
    $LogPath = Join-Path $RepositoryRoot "local-verify.log"
}
$LogPath = [IO.Path]::GetFullPath($LogPath)
if (Test-Path -LiteralPath $LogPath) {
    Remove-Item -LiteralPath $LogPath -Force
}
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $LogPath) | Out-Null

function Write-VerifyLog([string]$Message) {
    $Message | Tee-Object -FilePath $LogPath -Append
}

function Invoke-VerifyCommand(
    [string]$Name,
    [string]$Executable,
    [string[]]$Arguments
) {
    Write-VerifyLog ""
    Write-VerifyLog "===== $Name ====="
    Write-VerifyLog ("> " + $Executable + " " + ($Arguments -join " "))
    & $Executable @Arguments 2>&1 | ForEach-Object {
        $_ | Tee-Object -FilePath $LogPath -Append
    }
    $exitCode = $LASTEXITCODE
    if ($null -eq $exitCode) { $exitCode = 0 }
    Write-VerifyLog "EXITCODE=$exitCode"
    if ($exitCode -ne 0) {
        throw "$Name failed with exit code $exitCode"
    }
}

$result = "FAIL"
try {
    Write-VerifyLog "GameBubble local verification"
    Write-VerifyLog "RepositoryRoot=$RepositoryRoot"
    Write-VerifyLog "Started=$(Get-Date -Format o)"
    $hostExe = (Get-Process -Id $PID).Path
    $buildScript = Join-Path $RepositoryRoot "tools\build\build_win_divert.ps1"

    Invoke-VerifyCommand "Full project inventory gate" $hostExe @(
        "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $buildScript,
        "-RepositoryRoot", $RepositoryRoot, "-InventoryOnly"
    )
    Invoke-VerifyCommand "WinDivert Release x64 full build" $hostExe @(
        "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $buildScript,
        "-RepositoryRoot", $RepositoryRoot, "-Configuration", "Release",
        "-Platform", "x64"
    )

    $python = (Get-Command python.exe -ErrorAction Stop).Source
    Invoke-VerifyCommand "Python Pattern Memory and trace tests" $python @(
        "-m", "unittest", "discover", "-s",
        (Join-Path $RepositoryRoot "tools\tests"), "-p", "test_*.py"
    )
    Invoke-VerifyCommand "Logic 0/1/2/3 production golden" $hostExe @(
        "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
        (Join-Path $RepositoryRoot "tests\run_gamebubble_all_logic_golden.ps1")
    )
    Invoke-VerifyCommand "Logic 2 production isolation golden" $hostExe @(
        "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
        (Join-Path $RepositoryRoot "tests\run_gamebubble_logic2_isolation_golden.ps1")
    )
    Invoke-VerifyCommand "GameBubble idle/reseed and Logic 3 tests" $hostExe @(
        "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
        (Join-Path $RepositoryRoot "tests\run_gamebubble_idle_reseed_tests.ps1")
    )

    $nativeExe = Join-Path $env:TEMP ("gbmt-native-" + [Guid]::NewGuid().ToString("N") + ".exe")
    $memoryObject = Join-Path $env:TEMP ("gbm-memory-" + [Guid]::NewGuid().ToString("N") + ".obj")
    $nativeCompileArgs = @(
        "/nologo", "/TC", "/W3",
        "/I", (Join-Path $RepositoryRoot "include"),
        "/I", (Join-Path $RepositoryRoot "include\np"),
        "/I", (Join-Path $RepositoryRoot "include\config"),
        (Join-Path $RepositoryRoot "dll\np\windivert_np_gamebubble_trainer_core.c"),
        (Join-Path $RepositoryRoot "dll\np\windivert_np_gamebubble_memory_trainer.c"),
        (Join-Path $RepositoryRoot "tests\portable\native_trainer_test.c"),
        "/Fe:$nativeExe", "/link", "bcrypt.lib"
    )
    Invoke-VerifyCommand "Compile native trainer and GBPM v6 harness (MSVC)" (Get-Command cl.exe -ErrorAction Stop).Source $nativeCompileArgs
    Invoke-VerifyCommand "Native trainer/Python differential and idempotence" $python @(
        (Join-Path $RepositoryRoot "tests\portable\test_native_trainer.py"), $nativeExe
    )

    $memoryCompileArgs = @(
        "/nologo", "/TC", "/W3",
        "/I", (Join-Path $RepositoryRoot "dll"),
        "/I", (Join-Path $RepositoryRoot "tests\portable\control-center-stubs"),
        "/I", (Join-Path $RepositoryRoot "include"),
        "/I", (Join-Path $RepositoryRoot "include\np"),
        "/I", (Join-Path $RepositoryRoot "include\config"),
        "/c", (Join-Path $RepositoryRoot "dll\np\windivert_np_gamebubble_memory.c"),
        "/Fo:$memoryObject"
    )
    Invoke-VerifyCommand "Compile native GameBubble memory integration (MSVC)" (Get-Command cl.exe -ErrorAction Stop).Source $memoryCompileArgs
    Invoke-VerifyCommand "Native memory wiring assertions" $python @(
        (Join-Path $RepositoryRoot "tests\portable\check_native_wiring.py")
    )
    Invoke-VerifyCommand "Logic 2 isolation static guard" $python @(
        (Join-Path $RepositoryRoot "tests\check_gamebubble_logic2_isolation.py")
    )
    Invoke-VerifyCommand "Capture timestamp propagation guard" $python @(
        (Join-Path $RepositoryRoot "tests\check_gamebubble_capture_timestamp.py")
    )

    $result = "PASS"
    Write-VerifyLog "Finished=$(Get-Date -Format o)"
}
catch {
    Write-VerifyLog ("ERROR=" + $_.Exception.Message)
    Write-VerifyLog ("DETAIL=" + ($_ | Out-String))
}
finally {
    Write-VerifyLog "RESULT=$result"
}
if ($result -ne "PASS") { exit 1 }
exit 0
