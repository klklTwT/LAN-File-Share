$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$distDir = Join-Path (Split-Path -Parent $scriptDir) "dist"
if (-not (Test-Path $distDir)) { New-Item -ItemType Directory -Path $distDir | Out-Null }

$outExe = Join-Path $distDir "lan_share_c.exe"
Write-Host "Building C native executable -> $outExe" -ForegroundColor Cyan

Push-Location $scriptDir
try {
    & gcc -O2 -Wall -Wextra -municode `
        -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN `
        main.c config_and_util.c stats_and_tui.c http_server.c `
        -o "..\dist\lan_share_c.exe" `
        -lws2_32 -liphlpapi -lshell32 -static-libgcc
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally {
    Pop-Location
}

$info = Get-Item $outExe
Write-Host "Build succeeded! Size: $([math]::Round($info.Length / 1KB, 1)) KB" -ForegroundColor Green
