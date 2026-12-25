[CmdletBinding()]
param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
)

$ErrorActionPreference = "Stop"
$RepositoryRoot = (Resolve-Path -LiteralPath $RepositoryRoot).Path
$LogPath = Join-Path $RepositoryRoot "local-verify.log"
$BuildScript = Join-Path $RepositoryRoot "tools\build\build_win_divert.ps1"
$Failed = 0

Start-Transcript -Path $LogPath -Force | Out-Null

function Invoke-VerifyStep([string]$Name, [scriptblock]$Action) {
    $global:LASTEXITCODE = 0
    Write-Host "\`n========== $Name =========="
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

    Invoke-VerifyStep "Full WinDivert DLL Release|x64 build" {
        Invoke-ChildPowerShell $BuildScript @("-Configuration", "Release", "-Platform", "x64")
    }

    Invoke-VerifyStep "N1/N2/N6/N3 expert state tests (MSVC)" {
        $cl = Get-Command cl.exe -ErrorAction Stop
        $temp = Join-Path $env:TEMP "gamebubble-tech-local-verify"
        New-Item -ItemType Directory -Force -Path $temp | Out-Null
        $exe = Join-Path $temp "gamebubble_tech_test.exe"
        & $cl.Source /nologo /W4 /WX /TC "/I$(Join-Path $RepositoryRoot 'include\np')" (Join-Path $RepositoryRoot "tests\gamebubble_tech_test.c") "/Fe$exe"
        if ($LASTEXITCODE -ne 0) { throw "MSVC compile failed: $LASTEXITCODE" }
        & $exe
        if ($LASTEXITCODE -ne 0) { throw "Expert-state test failed: $LASTEXITCODE" }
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

    Invoke-VerifyStep "Logic 2 isolation and capture timestamp static guards" {
        $python = Get-Command python.exe -ErrorAction Stop
        & $python.Source (Join-Path $RepositoryRoot "tests\check_gamebubble_logic2_isolation.py")
        if ($LASTEXITCODE -ne 0) { throw "Logic 2 isolation guard failed: $LASTEXITCODE" }
        & $python.Source (Join-Path $RepositoryRoot "tests\check_gamebubble_capture_timestamp.py")
        if ($LASTEXITCODE -ne 0) { throw "Capture timestamp guard failed: $LASTEXITCODE" }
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
