<#
.SYNOPSIS
  Removes VB-CABLE only if we installed it (marker in EXTERNAL STATE
  C:\ProgramData\PSCamera\state\vbcable-installed-by-us.txt; legacy package /
  ProgramData-root marker is read as a one-time fallback but NEVER deleted).
  Exit codes:
  0 = endpoints verified gone (state marker deleted) or cable was pre-existing/untouched
  1 = step failure   3 = endpoints STILL PRESENT after uninstall attempts
      (marker KEPT; likely reboot required or endpoint in use - close audio
      apps, reboot per vendor, then re-run this script)
  Standalone self-elevates once; from uninstall-all (-Elevated) never prompts again.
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
$marker = Join-Path $stateDir "vbcable-installed-by-us.txt"
$extract = Join-Path $stateDir "vbcable-extract"
function CableEndpoints {
  $devs = @()
  try { $devs = @(Get-PnpDevice -Class AudioEndpoint -PresentOnly -ErrorAction Stop) } catch { $devs = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like "*CABLE*" }) }
  return @($devs | Where-Object { $_.FriendlyName -like "*CABLE*" } | ForEach-Object { $_.FriendlyName })
}
$fail = 0
$before = CableEndpoints
$before | ForEach-Object { Write-Host "before endpoint: $_" }
$byUs = $false; $oem = $null
$markerToDelete = ""
if (Test-Path $marker) {
  $markerToDelete = $marker
  $content = Get-Content $marker -Raw
  $byUs = $content -match 'installed-by-us'
  if ($content -match 'oem=(\S+)') { $oem = $Matches[1] }
} else {
  # Legacy read-only fallbacks (old installs wrote into the package tree).
  foreach ($lm in @((Join-Path $root "build\vbcable-installed-by-us.txt"), "C:\ProgramData\PSCamera\build\vbcable-installed-by-us.txt")) {
    if (Test-Path $lm) {
      $content = Get-Content $lm -Raw
      $byUs = $content -match 'installed-by-us'
      if ($content -match 'oem=(\S+)') { $oem = $Matches[1] }
      Write-Host "Read legacy marker read-only: $lm (file kept)"
      break
    }
  }
}
if (-not $byUs -and -not $Force) {
  Write-Host "VB-CABLE was NOT installed by us (no by-us marker) - leaving it untouched."
  exit 0
}
$setup = Join-Path $extract "VBCABLE_Setup_x64.exe"
if (Test-Path $setup) {
  Write-Host "Running $setup -u -h ..."
  $p = Start-Process -FilePath $setup -ArgumentList "-u -h" -Wait -PassThru
  Write-Host "VBCABLE uninstall exit code: $($p.ExitCode)"
  if ($p.ExitCode -ne 0 -and $p.ExitCode -ne $null) { Write-Host "WARN: vendor uninstaller exit=$($p.ExitCode) (continuing to pnputil fallback + verification)" }
  Start-Sleep -Seconds 5
} else { Write-Host "Extracted setup not found (external state) - pnputil fallback only." }
& pnputil.exe /scan-devices | Out-Null
Start-Sleep -Seconds 3
if (-not $oem) {
  $enum = & pnputil.exe /enum-drivers
  for ($i = 0; $i -lt $enum.Count; $i++) {
    if ($enum[$i] -match 'Original Name:\s+vbMmeCable64_win10\.inf') {
      for ($j = $i; $j -ge 0 -and $j -ge $i - 3; $j--) { if ($enum[$j] -match 'Published Name:\s+(\S+)') { $oem = $Matches[1] } }
    }
  }
}
if ($oem) {
  & pnputil.exe /delete-driver $oem /uninstall /force
  Write-Host "pnputil delete-driver $oem exit: $LASTEXITCODE"
  if ($LASTEXITCODE -ne 0) { $fail = 1 }
  Start-Sleep -Seconds 3
  & pnputil.exe /scan-devices | Out-Null
}
$after = CableEndpoints
$after | ForEach-Object { Write-Host "after endpoint:  $_" }
if ($after.Count -gt 0) {
  Write-Host "VBCABLE_UNINSTALL_INCOMPLETE endpoints still present: $($after -join ', '). State marker KEPT. Contingency: close audio apps using the cable, reboot (vendor-required), then re-run uninstall-vbcable.ps1."
  exit 3
}
if ($fail -eq 0) {
  if ($markerToDelete -and (Test-Path $markerToDelete)) { Remove-Item -Force $markerToDelete -ErrorAction Continue; Write-Host "Removed state marker (endpoints verified gone): $markerToDelete" }
} else {
  Write-Host "State marker KEPT (uninstall not fully verified, fail=$fail) - fix the failure above and re-run."
}
Write-Host "VBCABLE_UNINSTALL_DONE fail=$fail"
exit $fail