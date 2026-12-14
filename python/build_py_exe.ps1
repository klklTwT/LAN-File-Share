$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir = Split-Path -Parent $scriptDir
$distDir = Join-Path $rootDir "dist"
if (-not (Test-Path $distDir)) { New-Item -ItemType Directory -Path $distDir | Out-Null }

# Check PyInstaller availability
$hasPyI = $false
try {
    & python -m PyInstaller --version 2>&1 | Out-Null
    if ($LASTEXITCODE -eq 0) { $hasPyI = $true }
} catch {}

if (-not $hasPyI) {
    Write-Host "PyInstaller not found, installing pyinstaller..." -ForegroundColor Yellow
    & python -m pip install --quiet pyinstaller
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$workDir = Join-Path $env:TEMP "lanshare_pyi_build"
if (Test-Path $workDir) { Remove-Item -Recurse -Force $workDir }

Write-Host "Packaging Python standalone executable -> $distDir\lan_share_py.exe" -ForegroundColor Cyan
& python -m PyInstaller `
    --onefile `
    --console `
    --clean `
    --name lan_share_py `
    --distpath $distDir `
    --workpath (Join-Path $workDir "build") `
    --specpath $workDir `
    (Join-Path $scriptDir "lan_share.py")

if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Remove-Item -Recurse -Force $workDir -ErrorAction SilentlyContinue

$info = Get-Item (Join-Path $distDir "lan_share_py.exe")
Write-Host "Build succeeded! Size: $([math]::Round($info.Length / 1MB, 2)) MB" -ForegroundColor Green
