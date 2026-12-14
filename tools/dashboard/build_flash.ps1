# Build the current working copy (bench edits included) and optionally flash it over USB.
# Used by the Console's "Build & flash" button (tools/dashboard/flasher.py) and by hand:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\dashboard\build_flash.ps1 -Port COM9
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\dashboard\build_flash.ps1            (build only)
# The Console's serial monitor must not hold the port while flashing (the Console releases it itself).
param(
    [string]$Port = "",
    [switch]$Clean,
    [switch]$AudioBypass,
    [string]$Repo = ""   # the Aura firmware folder; the Console passes it (checkpoint.firmware_root)
)
$ErrorActionPreference = "Continue"
if (-not $Repo) {
    # By hand: this checkout if it holds the firmware, else the sibling aura_code folder.
    $Repo = Join-Path $PSScriptRoot "..\.."
    if (-not (Test-Path (Join-Path $Repo "main\CMakeLists.txt"))) { $Repo = Join-Path $PSScriptRoot "..\..\..\aura_code" }
}
$repo = Resolve-Path $Repo
Set-Location $repo
Write-Output "FLASH: step=env repo=$repo"
# idf.py refuses to run when started from Git Bash (MSYSTEM set); this script is plain PowerShell.
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
. C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1 *> $null
# DFPlayer bypass (FROST_IGNORE_AUDIO_ERROR=1) is OFF by default since 2026-12-07 (audio hardware connected).
# Pass -AudioBypass to build a bench image that ignores DFPlayer errors (no E03).
$env:FROST_IGNORE_AUDIO_ERROR = $(if ($AudioBypass) { "1" } else { "0" })
Write-Output "FLASH: audio_bypass=$($env:FROST_IGNORE_AUDIO_ERROR)"
$targets = @()
if ($Clean) { $targets += "fullclean" }
# CMake reads the switch only when it configures: reconfigure when it changed since the last build.
$mark = Join-Path $repo "build\frost_audio_bypass.txt"
$last = if (Test-Path $mark) { (Get-Content $mark -Raw).Trim() } else { "" }
if (-not $Port -and $last -ne $env:FROST_IGNORE_AUDIO_ERROR) { $targets += "reconfigure" }
$targets += "build"
if ($Port) { $targets = @("-p", $Port, "-b", "921600", "flash") }
Write-Output "FLASH: step=run idf.py $($targets -join ' ')"
# The CH343 driver can keep the port locked for a few seconds after the Console closes it: retry.
for ($try = 1; $try -le 4; $try++) {
    $busy = $false
    & idf.py @targets 2>&1 | ForEach-Object { if ("$_" -match "Could not open|port is busy|Access is denied") { $busy = $true }; "$_" }
    $rc = $LASTEXITCODE
    if ($rc -eq 0 -or -not $Port -or -not $busy) { break }
    Write-Output "FLASH: port busy, retry $try of 3 in 5 s"
    Start-Sleep 5
}
if ($rc -eq 0 -and -not $Port) { Set-Content -Path $mark -Value $env:FROST_IGNORE_AUDIO_ERROR -Encoding ascii }
Write-Output "FLASH: done rc=$rc"
exit $rc
