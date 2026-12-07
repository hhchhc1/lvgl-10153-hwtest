# revert_fix.ps1 — restore the stock LVGL 9.3.0 source (undo apply_fix.ps1).
$ErrorActionPreference = 'Stop'
$root   = Split-Path -Parent $MyInvocation.MyCommand.Path
$target = Join-Path $root 'managed_components\lvgl__lvgl\src\core\lv_obj_style.c'
$src    = Join-Path $root 'patch\lv_obj_style.c.orig'

if (-not (Test-Path $target)) {
    Write-Error "Target not found: $target"
    exit 1
}
Copy-Item $src $target -Force
(Get-Item $target).LastWriteTime = Get-Date
Write-Host "Reverted to stock LVGL 9.3.0 source: $target" -ForegroundColor Yellow
Write-Host "Next: idf.py build flash monitor"
