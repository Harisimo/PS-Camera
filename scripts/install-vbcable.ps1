<#
.SYNOPSIS
  Installs VB-CABLE Pack46 (mic delivery only). Exit codes:
  0 = installed+verified (marker written) or already present (pre-existing marker)
  1 = generic step failure   2 = vendor setup failed
  4 = VBCABLE_REBOOT_REQUIRED (setup exit 0 but endpoints not yet present)
  5 = partial endpoints (one of Input/Output missing)
  Marker, downloaded zip, hash manifest and extraction tree all live in
  C:\ProgramData\PSCamera\state (EXTERNAL STATE); the unzipped package is
  strictly read-only. Marker is written ONLY on verified success.
  Standalone self-elevates once; from install-all (-Elevated) never prompts again
  (a separate vendor signed-driver confirmation may still appear - approve only
  the BUREL VINCENT / Microsoft WHQL dialog for VB-CABLE).
#>
[CmdletBinding()]
param([switch]$Elevated, [switch]$Force)
$ErrorActionPreference = "Continue"
function Test-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $p = New-Object Security.Principal.WindowsPrincipal($id)
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
if (-not (Test-Admin) -and -not $Elevated) {
  Write-Host "Requesting elevation (UAC)..."
  $proc = Start-Process powershell -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Elevated" -Wait -PassThru
  Write-Host "Elevated process exit code: $($proc.ExitCode)"
  exit $proc.ExitCode
}
$root = Split-Path -Parent $PSScriptRoot
$stateDir = "C:\ProgramData\PSCamera\state"
New-Item -ItemType Directory -Force -Path $stateDir | Out-Null
$marker = Join-Path $stateDir "vbcable-installed-by-us.txt"
$cache = Join-Path $stateDir "vbcable-cache"
$extract = Join-Path $stateDir "vbcable-extract"
# One-time, read-only migration from the old package-path marker (never delete it).
$legacyMarker = Join-Path $root "build\vbcable-installed-by-us.txt"
if (-not (Test-Path $marker) -and (Test-Path $legacyMarker)) {
  Copy-Item -Force $legacyMarker $marker
  Write-Host "Migrated legacy VB-CABLE marker into state ($legacyMarker read-only, kept)."
}
function CableEndpoints {
  $devs = @()
  try { $devs = @(Get-PnpDevice -Class AudioEndpoint -PresentOnly -ErrorAction Stop) } catch { $devs = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like "*CABLE*" }) }
  return @($devs | Where-Object { $_.FriendlyName -like "*CABLE*" } | ForEach-Object { $_.FriendlyName })
}
$before = CableEndpoints
$before | ForEach-Object { Write-Host "before endpoint: $_" }
if ($before.Count -gt 0 -and -not $Force) {
  Write-Host "CABLE endpoint(s) already present - not reinstalling (recorded as pre-existing)."
  if (-not (Test-Path $marker)) { Set-Content -Path $marker -Value "preexisting - not installed by us" -Encoding ascii }
  Write-Host "VBCABLE_ALREADY_PRESENT"
  exit 0
}
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "fetch-vbcable.ps1") -OutDir $cache
if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: fetch-vbcable exit=$LASTEXITCODE"; exit 1 }
$zip = Join-Path $cache "VBCABLE_Driver_Pack46.zip"
New-Item -ItemType Directory -Force -Path $extract | Out-Null
& tar.exe -xf $zip -C $extract
if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: extract exit=$LASTEXITCODE"; exit 1 }
$setup = Join-Path $extract "VBCABLE_Setup_x64.exe"
if (-not (Test-Path $setup)) { Write-Host "FAIL: setup not found: $setup"; exit 1 }
Write-Host "Running $setup -i -h (approve only the BUREL VINCENT / Microsoft WHQL signed-driver dialog if shown)..."
$p = Start-Process -FilePath $setup -ArgumentList "-i -h" -Wait -PassThru
Write-Host "VBCABLE setup exit code: $($p.ExitCode)"
if ($p.ExitCode -ne 0) { Write-Host "FAIL: vendor setup failed exit=$($p.ExitCode)"; exit 2 }
Start-Sleep -Seconds 5
& pnputil.exe /scan-devices | Out-Null
Start-Sleep -Seconds 3
$after = CableEndpoints
$after | ForEach-Object { Write-Host "after endpoint:  $_" }
$hasInput = [bool]($after | Where-Object { $_ -like "*CABLE Input*" })
$hasOutput = [bool]($after | Where-Object { $_ -like "*CABLE Output*" })
if (-not $hasInput -and -not $hasOutput) {
  Write-Host "VBCABLE_REBOOT_REQUIRED setup succeeded (exit 0) but no CABLE endpoints yet - reboot, then re-run this script (it will record pre-existing)."
  exit 4
}
if (-not ($hasInput -and $hasOutput)) {
  Write-Host "VBCABLE_PARTIAL input=$hasInput output=$hasOutput - reboot may be required; marker NOT written."
  exit 5
}
$enum = & pnputil.exe /enum-drivers
$oem = $null
for ($i = 0; $i -lt $enum.Count; $i++) {
  if ($enum[$i] -match 'Original Name:\s+vbMmeCable64_win10\.inf') {
    for ($j = $i; $j -ge 0 -and $j -ge $i - 3; $j--) { if ($enum[$j] -match 'Published Name:\s+(\S+)') { $oem = $Matches[1] } }
  }
}
Set-Content -Path $marker -Value (@("installed-by-us", "oem=$oem", "date=$((Get-Date).ToString('s'))") -join [Environment]::NewLine) -Encoding ascii
Write-Host "VBCABLE_INSTALL_DONE verified input+output oem=$oem marker=$marker"
exit 0