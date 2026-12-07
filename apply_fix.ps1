# apply_fix.ps1 — overwrite the managed LVGL 9.3.0 source with the fixed version.
# Run this once, then: idf.py build flash monitor
$ErrorActionPreference = 'Stop'
$root   = Split-Path -Parent $MyInvocation.MyCommand.Path
$target = Join-Path $root 'managed_components\lvgl__lvgl\src\core\lv_obj_style.c'
$src    = Join-Path $root 'patch\lv_obj_style.c.fixed'

if (-not (Test-Path $target)) {
    Write-Error "Target not found: $target`nRun 'idf.py build' once first to fetch dependencies (managed_components)."
    exit 1
}
Copy-Item $src $target -Force
# Bump the timestamp so the build system (Ninja) detects the change and
# recompiles this translation unit instead of treating it as up-to-date.
(Get-Item $target).LastWriteTime = Get-Date
Write-Host "Applied fix (issue #10153 style cache refresh) to: $target" -ForegroundColor Green
Write-Host "Next: idf.py build flash monitor"
