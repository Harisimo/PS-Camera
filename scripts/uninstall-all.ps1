<#
.SYNOPSIS
  SINGLE-APPROVAL full-wipe uninstall for the whole installed stack. One UAC
  approval. Removes EVERYTHING this installer created:
   - graceful tray/engine exit + FrameServer/FrameServerMonitor restart
     (via register-mediasource.ps1 -Unregister; never kills processes)
   - WinUSB INF packages (058B&MI_00) + self-signed certs, state records
   - media-source CLSIDs + DLL + mediasource dir
   - original VB-CABLE capture-name restore (backup kept until this step)
   - VB-CABLE only if the state marker says WE installed it (pre-existing preserved)
   - C:\ProgramData\PSCamera\state (driver work/record, VB-CABLE marker/cache/extract)
   - ProgramData\PSCamera app + mediasource trees AND the parent itself when
     empty (retried; detached cleanup removes app then parent in payload mode)
   - HKLM Uninstall\PSCamera + Start Menu shortcut
   - HKCU (or HKEY_USERS\<sid>) Run\PSCamera autostart value ONLY if it equals
     our installed exe path; HKCU\Software\PSCamera settings/prefs;
     the TARGET user's %LOCALAPPDATA%\PSCamera logs (resolved via ProfileList)
     plus the elevated user's copy; installer transcripts in %TEMP%.
  If VB-CABLE removal is incomplete, state marker + app scripts are PRESERVED
  for a retry and recovery steps are printed (no silent self-delete).
  The unzipped package folder and its zip are NEVER modified (read-only).
#>
[CmdletBinding()]
param([switch]$Elevated, [switch]$SkipVBCable, [string]$LogSuffix = "", [string]$UserSid = "")
$ErrorActionPreference = "Continue"
$script:appExe = "C:\ProgramData\PSCamera\app\pscam-app.exe"
$script:logFile = ""
$stateDir = "C:\ProgramData\PSCamera\state"
$parentDir = "C:\ProgramData\PSCamera"
function Test-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $p = New-Object Security.Principal.WindowsPrincipal($id)
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Test-OurAutostartValue([string]$value) {
  $v = ([string]$value).Trim().Trim('"').Trim()
  return [string]::Equals($v, $script:appExe, [StringComparison]::OrdinalIgnoreCase)
}
function Remove-PSCameraAutostart([string]$sid) {
  $runKey = "Registry::HKEY_USERS\$sid\Software\Microsoft\Windows\CurrentVersion\Run"
  $keys = @($runKey)
  $curSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
  if ($curSid -eq $sid) { $keys += "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" }
  $keys = @($keys | Select-Object -Unique)
  foreach ($key in $keys) {
    try {
      if (-not (Test-Path $key)) { continue }
      $p = Get-ItemProperty -Path $key -Name "PSCamera" -ErrorAction SilentlyContinue
      if ($null -eq $p) { Write-Host "autostart: no PSCamera value in $key"; continue }
      $v = [string]$p.PSCamera
      if (Test-OurAutostartValue $v) {
        Remove-ItemProperty -Path $key -Name "PSCamera" -Force -ErrorAction Stop
        Write-Host "removed autostart value $key\PSCamera (was: $v)"
      } else { Write-Host "KEPT foreign autostart value $key\PSCamera (was: $v) - not exactly our exe path" }
    } catch { Write-Host "AUTOSTART REMOVAL WARNING for $key : $($_.Exception.Message)" }
  }
}
function Remove-EmptyParent {
  for ($i = 0; $i -lt 4; $i++) {
    if (-not (Test-Path $parentDir)) { return $true }
    $children = @(Get-ChildItem -Force $parentDir -ErrorAction SilentlyContinue)
    if ($children.Count -eq 0) {
      Remove-Item -Force $parentDir -ErrorAction SilentlyContinue
      if (-not (Test-Path $parentDir)) { Write-Host "removed empty ProgramData parent: $parentDir"; return $true }
    } else { Write-Host "ProgramData parent still has children: $($children.Name -join ', ')"; return $false }
    Start-Sleep -Seconds 1
  }
  return (-not (Test-Path $parentDir))
}
if (-not (Test-Admin) -and -not $Elevated) {
  Write-Host "PSCamera uninstall-all: exactly one UAC approval will appear for the full uninstall."
  $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
  $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Elevated -UserSid `"$sid`""
  if ($SkipVBCable) { $argList += " -SkipVBCable" }
  if ($LogSuffix) { $argList += " -LogSuffix `"$LogSuffix`"" }
  $proc = Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait -PassThru
  Write-Host "Elevated uninstall process exit code: $($proc.ExitCode)"
  exit $proc.ExitCode
}
$root = Split-Path -Parent $PSScriptRoot
$logDir = Join-Path $env:TEMP "PSCamera-install"
try {
  New-Item -ItemType Directory -Force -Path $logDir | Out-Null
  $script:logFile = Join-Path $logDir ("uninstall-all-elevated$LogSuffix.log")
  Start-Transcript -Path $script:logFile -Force | Out-Null
} catch { $script:logFile = "" }
function Step([string]$name, [string]$script, [string[]]$extraArgs) {
  Write-Host ""
  Write-Host "=== STEP: $name ==="
  Write-Host "    script: $script"
  $a = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $script) + $extraArgs
  $out = & powershell @a 2>&1
  $rc = $LASTEXITCODE
  if ($out) { $out | ForEach-Object { Write-Host $_ } }
  Write-Host "--- STEP RESULT: $name exit=$rc ---"
  return [int]$rc
}
$fail = 0
$retryableFailed = $false
# Tray/engine exit + FrameServer restart FIRST (no DLL/driver mutation under a live tray).
if ((Step "media-source unregister (graceful tray exit + FrameServer)" (Join-Path $PSScriptRoot "register-mediasource.ps1") @("-Elevated", "-Unregister")) -ne 0) { $fail = 1; $retryableFailed = $true }
if ((Step "WinUSB INF removal (packages + certs)" (Join-Path $PSScriptRoot "..\driver\uninstall-driver.ps1") @("-Elevated")) -ne 0) { $fail = 1; $retryableFailed = $true }
# Capture-endpoint name restore (before app-dir removal; warn + continue on failure)
try {
  . (Join-Path $PSScriptRoot "rename-vbcable.ps1")
  $rr = Restore-CableCaptureFriendlyName -BackupJsonPath (Join-Path "C:\ProgramData\PSCamera\app" "rename-backup.json")
  Write-Host "capture name restore: $rr"
} catch { Write-Host "RENAME RESTORE WARNING (continuing uninstall): $($_.Exception.Message)" }
# VB-CABLE step outcome decides whether it is safe to delete app tree + state.
$vbcableFailed = $false
if (-not $SkipVBCable) {
  $vrc = Step "VB-CABLE removal (only if we installed it)" (Join-Path $PSScriptRoot "uninstall-vbcable.ps1") @("-Elevated")
  if ($vrc -ne 0) { $fail = 1; $vbcableFailed = $true; $retryableFailed = $true }
} else { Write-Host "VB-CABLE removal skipped (-SkipVBCable)" }
# Normal-app registration removal (before any payload self-delete):
$uninstallKey = "HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\PSCamera"
if (Test-Path $uninstallKey) { Remove-Item -Path $uninstallKey -Recurse -Force; Write-Host "removed uninstall key: $uninstallKey" }
if (Test-Path $uninstallKey) { Write-Host "UNINSTALL KEY STILL PRESENT"; $fail = 1 }
$shortcutPath = "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\PS Camera.lnk"
if (Test-Path $shortcutPath) { Remove-Item -Force $shortcutPath; Write-Host "removed shortcut: $shortcutPath" }
if (Test-Path $shortcutPath) { Write-Host "SHORTCUT STILL PRESENT"; $fail = 1 }
# User-scoped leftovers: autostart, prefs, target-user logs, transcripts.
$sidToUse = $UserSid
if (-not $sidToUse) {
  $sidToUse = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
  Write-Host "NOTE: -UserSid not supplied; using current user SID (same-user UAC elevation assumed)."
}
Remove-PSCameraAutostart $sidToUse
$prefKeys = @("Registry::HKEY_USERS\$sidToUse\Software\PSCamera")
$curSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
if ($curSid -eq $sidToUse) { $prefKeys += "HKCU:\Software\PSCamera" }
foreach ($pk in ($prefKeys | Select-Object -Unique)) {
  if (Test-Path $pk) { Remove-Item -Recurse -Force $pk -ErrorAction SilentlyContinue; Write-Host "removed prefs key: $pk" }
}
# Resolve the TARGET user's profile from ProfileList (HKEY_USERS\...\Environment
# has no LocalAppData/TEMP on normal Windows, and the elevated user may differ).
$profileKey = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$sidToUse"
$profilePath = (Get-ItemProperty -Path $profileKey -Name "ProfileImagePath" -ErrorAction SilentlyContinue).ProfileImagePath
$logDirs = @()
$tempDirs = @()
if ($profilePath) {
  $logDirs += (Join-Path (Join-Path $profilePath "AppData\Local") "PSCamera")
  $tempDirs += (Join-Path (Join-Path $profilePath "AppData\Local\Temp") "PSCamera-install")
  Write-Host "target profile from ProfileList: $profilePath"
} else {
  Write-Host "NOTE: ProfileImagePath missing for SID $sidToUse - using elevated user's LOCALAPPDATA/TEMP as fallback (may be the wrong user under different-admin UAC)."
}
$logDirs += (Join-Path $env:LOCALAPPDATA "PSCamera")
foreach ($ld in ($logDirs | Select-Object -Unique)) {
  if (Test-Path $ld) { Remove-Item -Recurse -Force $ld -ErrorAction SilentlyContinue; Write-Host "removed app log dir: $ld" }
}
$tempDirs += (Join-Path $env:TEMP "PSCamera-install")
foreach ($td in ($tempDirs | Select-Object -Unique)) {
  if (Test-Path $td) { Remove-Item -Recurse -Force $td -ErrorAction SilentlyContinue; Write-Host "removed installer temp log dir: $td" }
}
# Full-wipe of machine state + app tree ONLY when VB-CABLE removal did not fail.
$appDir = "C:\ProgramData\PSCamera\app"
$payloadMode = ($PSScriptRoot -like "C:\ProgramData\PSCamera\app\scripts")
$parentRemoved = $false
if ($retryableFailed) {
  Write-Host "RETRYABLE FAILURE: preserving external state (driver records/marker) and the app tree for retry. Fix the failing STEP above, then re-run Uninstall.bat. VB-CABLE-specific recovery if applicable: close audio apps using the cable, reboot (vendor-required), re-run uninstall-vbcable.ps1."
} else {
  if (Test-Path $stateDir) { Remove-Item -Recurse -Force $stateDir -ErrorAction SilentlyContinue; Write-Host "removed external state tree: $stateDir" }
  if ($payloadMode) {
    Write-Host "payload mode: app dir + empty parent deletion deferred to detached cleanup at end of script"
  } else {
    if (Test-Path $appDir) { Remove-Item -Recurse -Force $appDir; Write-Host "removed product app dir: $appDir" }
    if (Test-Path $appDir) { Write-Host "APP DIR STILL PRESENT"; $fail = 1 }
    $parentRemoved = Remove-EmptyParent
  }
}

Write-Host ""
Write-Host "=== VERIFY ==="
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "enumerate-camera.ps1")
Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like "*CABLE*" } | ForEach-Object { Write-Host "endpoint remaining: $($_.Class) | $($_.FriendlyName)" }
$leftovers = @()
if (Test-Path $appDir) { $leftovers += $appDir }
if (Test-Path $stateDir) { $leftovers += $stateDir }
if (Test-Path $uninstallKey) { $leftovers += $uninstallKey }
if (Test-Path $shortcutPath) { $leftovers += $shortcutPath }
$rbRun = Get-ItemProperty -Path "Registry::HKEY_USERS\$sidToUse\Software\Microsoft\Windows\CurrentVersion\Run" -Name "PSCamera" -ErrorAction SilentlyContinue
if ($null -ne $rbRun -and (Test-OurAutostartValue $rbRun.PSCamera)) { $leftovers += "Run\PSCamera" }
if (Test-Path $parentDir) { $leftovers += "$parentDir (pending-reboot driver artifacts or locked)" }
if ($payloadMode -and -not $retryableFailed) {
  $cleanupArgs = @('/c', 'timeout', '/t', '5', '/nobreak', '>nul', '&', 'rmdir', '/s', '/q', $appDir, '&', 'rmdir', $parentDir)
  Start-Process cmd.exe -ArgumentList $cleanupArgs -WindowStyle Hidden
  Write-Host "payload cleanup scheduled (detached: deletes $appDir then removes empty $parentDir after this script exits)"
}
Write-Host ""
Write-Host "=== SUMMARY ==="
Write-Host "Removed: driver packages/certs/state records, media-source CLSIDs+DLL, endpoint-name restore, VB-CABLE only if by-us, external state tree, ProgramData app+mediasource trees (and empty parent), HKLM Apps entry, Start Menu shortcut, our exact Run value, HKCU prefs, target-user app logs and installer temp transcripts."
if ($retryableFailed) { Write-Host "PRESERVED for retry: $stateDir records/marker + $appDir scripts (see recovery line above)." }
if ($leftovers.Count -eq 0) { Write-Host "Leftovers expected: none inside ProgramData/registry (only the unzipped installer folder and its zip; OS pending-reboot driver artifacts may remain until reboot)." }
else { Write-Host ("Leftovers still present: {0}" -f ($leftovers -join ' | ')) }
Write-Host "UNINSTALL_ALL_DONE fail=$fail (one UAC approval total; boot binding untouched; package read-only)"
try { Stop-Transcript | Out-Null } catch { }
if ($script:logFile -and (Test-Path $script:logFile)) { Remove-Item -Force $script:logFile -ErrorAction SilentlyContinue }
if (Test-Path $logDir) { Remove-Item -Recurse -Force $logDir -ErrorAction SilentlyContinue }
exit $fail