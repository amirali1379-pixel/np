$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $env:TEMP "gamebubble-idle-reseed-tests"
$exe = Join-Path $buildDir "gamebubble_idle_reseed_test.exe"
$obj = Join-Path $buildDir "gamebubble_idle_reseed_test.obj"

New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
Push-Location $repoRoot
try {
    & cl.exe /nologo /W4 /WX /TC "/I$repoRoot\np-c" "$PSScriptRoot\gamebubble_idle_reseed_test.c" "/Fo$obj" "/Fe:$exe"
    if ($LASTEXITCODE -ne 0) {
        throw "MSVC compilation failed with exit code $LASTEXITCODE"
    }

    & $exe
    if ($LASTEXITCODE -ne 0) {
        throw "GameBubble idle-reseed tests failed with exit code $LASTEXITCODE"
    }
}
finally {
    Pop-Location
}
