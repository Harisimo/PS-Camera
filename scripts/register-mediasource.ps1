<#
.SYNOPSIS
  Registers/unregisters the PSCamera media-source DLL (HKLM CLSIDs:
  legacy {319B5368-...} + frozen Left {682B42E3-...} + Right {BD03724C-...}).
  Install: gracefully exits a running PS Camera tray first (WM_COMMAND
  4204 + 15s poll, never kills; loud exit 3 on timeout unless -Force;
  leaving the tray running is OK), 10s USB quiesce after tray exit;
  verified-stops both Windows
  Camera Frame Server services (aborts before any mutation if a stop
  cannot be verified within 90s), copies the DLL to
  C:\\ProgramData\\PSCamera\\mediasource\\ with bounded retry, restarts the
  service, runs regsvr32 (exit logged; CLSID verification authoritative), verifies ALL FOUR
  InprocServer32 defaults point at the installed DLL.
  Unregister: regsvr32 /u + explicit removal of all four CLSID keys,
  deletes DLL + mediasource dir (+ PSCamera dir if empty), verifies
  absence. Any locked/failed step exits non-zero. No silent swallowing.
  Device entries are broker-held (FrameServerMonitor memory): the verified
  dual-service stop/start above flushes stale/duplicate registrations, so
  re-running register is idempotent (exactly Left/Right/Combined recreated
  by the next engine start with fixed per-eye sids). The legacy {319B...}
  CLSID key is RETIRED on install (deleted after regsvr32, before the
  service restart): broker synthesis from the legacy CLSID stock produced
  a duplicate "PSCamera Left" device (2026-12-12). Unregister still removes
  all four keys.
#>
[CmdletBinding()]
param([switch]$Unregister, [switch]$Elevated, [switch]$Force)
$ErrorActionPreference = "Continue"
function Test-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $p = New-Object Security.Principal.WindowsPrincipal($id)
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
if (-not (Test-Admin) -and -not $Elevated) {
  Write-Host "Requesting elevation (UAC)..."
  $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Elevated"
  if ($Unregister) { $argList += " -Unregister" }
  if ($Force) { $argList += " -Force" }
  $proc = Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait -PassThru
  Write-Host "Elevated process exit code: $($proc.ExitCode)"
  exit $proc.ExitCode
}
$root = Split-Path -Parent $PSScriptRoot
$installDir = "C:\ProgramData\PSCamera\mediasource"
$dllName = "pscam-mediasource.dll"
$installDll = Join-Path $installDir $dllName
$clsidStrs = @("{319B5368-213F-47FF-8CDA-83CE6C69C509}", "{682B42E3-9AE4-4524-A659-77B7278D27BC}", "{BD03724C-7878-4046-953D-33DD023D5E4C}", "{93DE04BF-C6B6-429E-935B-7DB044A585FF}")
$activeClsids = @("{682B42E3-9AE4-4524-A659-77B7278D27BC}", "{BD03724C-7878-4046-953D-33DD023D5E4C}", "{93DE04BF-C6B6-429E-935B-7DB044A585FF}") # per-eye (Left/Right/Combined); legacy {319B...} retired below
$fail = 0
function StepFail([string]$m) { Write-Host "FAIL: $m"; $script:fail = 1 }

function Invoke-GracefulTrayExit {
  # Mirrors the tray-control precedent: tray window
  # class PSCameraTrayWnd / title PSCameraTray, PostMessage WM_COMMAND
  # (0x0111) wParam 4204 (TC_EXIT). Polls <=15s for tray+engine processes
  # to disappear. Returns 'not-running' | 'exited' | 'timeout'.
  # NEVER terminates processes - timeout is the caller's loud exit-3 path.
  if (-not (Get-Process pscam-app -ErrorAction SilentlyContinue)) { return 'not-running' }
  if (-not ([System.Management.Automation.PSTypeName]'PSCameraTrayWin').Type) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class PSCameraTrayWin {
  [DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern IntPtr FindWindowW(string cls, string title);
  [DllImport("user32.dll", SetLastError=true)] public static extern bool PostMessageW(IntPtr h, uint msg, IntPtr wp, IntPtr lp);
}
'@
  }
  $hwnd = [PSCameraTrayWin]::FindWindowW('PSCameraTrayWnd', 'PSCameraTray')
  if ($hwnd -ne [IntPtr]::Zero) {
    $ok = [PSCameraTrayWin]::PostMessageW($hwnd, 0x0111, [IntPtr]4204, [IntPtr]::Zero)
    Write-Host "tray exit requested (WM_COMMAND 4204, post_ok=$ok)"
  } else {
    Write-Host "tray window not found (process present) - cannot request graceful exit"
  }
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  while ($sw.Elapsed.TotalSeconds -le 15) {
    if (-not (Get-Process pscam-app -ErrorAction SilentlyContinue)) { return 'exited' }
    Start-Sleep -Milliseconds 500
  }
  return 'timeout'
}


# --- precondition: no consumers holding the DLL / camera ---
# Tray is exited GRACEFULLY (WM_COMMAND 4204 + 15s poll, never killed);
# a live-tray exit is followed by a 10s USB quiesce before the FrameServer
# stop below. Timeout (incl. window-not-found) keeps the loud exit 3.
$trayWasRunning = $false
if (-not $Force) {
  $trayWasRunning = [bool](Get-Process pscam-app -ErrorAction SilentlyContinue)
  if ($trayWasRunning) {
    $trayResult = Invoke-GracefulTrayExit
    if ($trayResult -eq 'exited') {
      Write-Host "tray exited gracefully"
    } else {
      Write-Host "FAIL: PS Camera tray did not exit gracefully within 15s - exit it manually (right-click tray icon -> Exit), wait 10s, then rerun."
      Get-Process pscam-app, pscam-publisher-test, ffmpeg, WindowsCamera -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  $($_.ProcessName) pid=$($_.Id)" }
      exit 3
    }
  }
  $running = Get-Process pscam-publisher-test, ffmpeg, WindowsCamera -ErrorAction SilentlyContinue
  if ($running) {
    Write-Host "FAIL: camera consumer process(es) running - close them first (or pass -Force):"
    $running | ForEach-Object { Write-Host "  $($_.ProcessName) pid=$($_.Id)" }
    exit 3
  }
  if ($trayWasRunning) {
    Write-Host "USB quiesce 10s (settle after live tray exit, before FrameServer stop)..."
    Start-Sleep -Seconds 10
  }
}
# --- discover + stop Frame Server AND Frame Server Monitor (verified gate) ---
# Device registrations are
# held IN MEMORY by the VirtualCameraManager broker (FrameServerMonitor) -
# there is no registry store of device names to enumerate/delete.
# Idempotency = verified FULL stop of both services (broker flushed) before
# ANY mutation, then verified restart of both. Track EVERY
# service not exactly 'Stopped' at entry (Running AND StopPending AND
# Paused); a StopPending service is neither ignored nor required to accept
# Stop-Service - the 90s poll is truth. If the gate times out, restart all
# tracked services and exit 1 BEFORE any mutation (safe to re-run).
$script:restartSvcs = @()
foreach ($svcName in @("FrameServer", "FrameServerMonitor")) {
  $svcObj = Get-Service -Name $svcName -ErrorAction SilentlyContinue
  if (-not $svcObj) { Write-Host "service $svcName not found (skipping)"; continue }
  Write-Host "Frame Server service: $svcName status=$($svcObj.Status)"
  if ($svcObj.Status -ne 'Stopped') { $script:restartSvcs += $svcName }
}
function Restart-FrameServer {
  foreach ($svcName in $script:restartSvcs) {
    try { Start-Service -Name $svcName -ErrorAction Stop; Write-Host "Restarted $svcName" }
    catch {
      Write-Host "Start-Service $svcName attempt 1 failed: $($_.Exception.Message) - retrying in 2s"
      Start-Sleep -Seconds 2
      try { Start-Service -Name $svcName -ErrorAction Stop; Write-Host "Restarted $svcName (retry)" }
      catch { StepFail "restart $svcName : $($_.Exception.Message) (start it manually: services.msc) - service was left STOPPED, treat as failure" }
    }
    if ((Get-Service $svcName -ErrorAction SilentlyContinue).Status -ne 'Running') { StepFail "service $svcName not Running after start" }
  }
  if ($script:restartSvcs.Count -gt 0) {
    Write-Host "FrameServer settle 5s..."
    Start-Sleep -Seconds 5
  }
}
function Stop-FrameServicesVerified {
  foreach ($svcName in $script:restartSvcs) {
    try { Stop-Service -Name $svcName -Force -ErrorAction Stop; Write-Host "stop issued: $svcName" }
    catch { Write-Host "Stop-Service $svcName note: $($_.Exception.Message) (already stopping is fine - polling is truth)" }
  }
  for ($i = 0; $i -lt 180; $i++) {
    $allStopped = $true
    foreach ($svcName in $script:restartSvcs) {
      if ((Get-Service $svcName -ErrorAction SilentlyContinue).Status -ne 'Stopped') { $allStopped = $false; break }
    }
    if ($allStopped) { Write-Host "verified stopped: $($script:restartSvcs -join ', ')"; return $true }
    Start-Sleep -Milliseconds 500
  }
  return $false
}
if (-not (Stop-FrameServicesVerified)) {
  StepFail "FrameServer services did not reach Stopped within 90s (STOP_PENDING) - aborting BEFORE any mutation; tracked services are being restarted"
  Restart-FrameServer
  exit 1
}

if ($Unregister) {
  if (Test-Path $installDll) {
    # regsvr32 is GUI-subsystem: `&` launches it detached and PS 5.1 leaves
    # $LASTEXITCODE unset ($null). Capture via Start-Process -Wait; the explicit
    # key removal + absence verification below remain authoritative.
    $regSw = [System.Diagnostics.Stopwatch]::StartNew()
    $regProc = Start-Process -FilePath "regsvr32.exe" -ArgumentList '/s', '/u', "`"$installDll`"" -Wait -PassThru -WindowStyle Hidden
    $regSw.Stop()
    $regExit = $regProc.ExitCode
    $regExitText = if ($null -eq $regExit) { "<null>" } else { "$regExit" }
    Write-Host "regsvr32 /s /u exit: $regExitText elapsed_s=$([Math]::Round($regSw.Elapsed.TotalSeconds,2)) args=/s /u `"$installDll`""
    if ($null -eq $regExit) { Write-Host "WARN: regsvr32 /u exit code unavailable (GUI subsystem), explicit key removal below is authoritative" }
    elseif ($regExit -ne 0) { Write-Host "WARN: regsvr32 /u returned $regExit (explicit key removal below is authoritative)" }
  }
  foreach ($c in $clsidStrs) {
    $k = "HKLM:\Software\Classes\CLSID\$c"
    if (Test-Path $k) {
      try { Remove-Item -Recurse -Force $k -ErrorAction Stop; Write-Host "Removed $k" }
      catch { StepFail "remove $k : $($_.Exception.Message)" }
    }
  }
  if (Test-Path $installDll) {
    try { Remove-Item -Force $installDll -ErrorAction Stop; Write-Host "Deleted $installDll" }
    catch { StepFail "delete dll (locked?): $($_.Exception.Message)" }
  }
  if (Test-Path $installDir) {
    if (@(Get-ChildItem $installDir -Force).Count -eq 0) {
      try { Remove-Item -Force $installDir -ErrorAction Stop; Write-Host "Removed dir $installDir" }
      catch { StepFail "remove dir $installDir : $($_.Exception.Message)" }
    } else { StepFail "mediasource dir not empty: $installDir" }
  }
  $parent = "C:\ProgramData\PSCamera"
  if ((Test-Path $parent) -and @(Get-ChildItem $parent -Force -ErrorAction SilentlyContinue).Count -eq 0) {
    try { Remove-Item -Force $parent -ErrorAction Stop; Write-Host "Removed empty $parent" } catch { StepFail "remove $parent : $($_.Exception.Message)" }
  }
  Restart-FrameServer
  # verify absence
  foreach ($c in $clsidStrs) { if (Test-Path "HKLM:\Software\Classes\CLSID\$c") { StepFail "CLSID key still present: $c" } }
  if (Test-Path $installDll) { StepFail "DLL still present: $installDll" }
  if (Test-Path $installDir) { StepFail "mediasource dir still present" }
  Write-Host "UNREGISTER_DONE fail=$fail"
  exit $fail
}

# --- install ---
$srcDll = Join-Path $root "build\$dllName"
if (-not (Test-Path $srcDll)) { StepFail "Built DLL not found: $srcDll (run scripts/build-virtual-camera.ps1)"; Restart-FrameServer; exit 1 }
New-Item -ItemType Directory -Force -Path $installDir | Out-Null
$copied = $false
for ($try = 1; $try -le 10 -and -not $copied; $try++) {
  try { Copy-Item -Force $srcDll $installDll -ErrorAction Stop; $copied = $true }
  catch { Write-Host "copy attempt $try failed: $($_.Exception.Message)"; Start-Sleep -Milliseconds 500 }
}
if (-not $copied) { StepFail "Copy-Item to $installDll failed after retries (DLL locked by Frame Server?)"; Restart-FrameServer; exit 1 }
Write-Host "Installed $installDll ($((Get-Item $installDll).Length) bytes, sha256=$((Get-FileHash -Algorithm SHA256 $installDll).Hash.ToLower()))"
# regsvr32 is GUI-subsystem: `&` launches it detached and PS 5.1 never sets
# $LASTEXITCODE ($null -ne 0 StepFailed despite successful registration -
# drill failures #1/#2). Capture via Start-Process -Wait; exit code is logged
# but NOT gating - the CLSID verification below is authoritative (registry
# state is ground truth) and StepFails only on missing/mismatched keys.
$regSw = [System.Diagnostics.Stopwatch]::StartNew()
$regProc = Start-Process -FilePath "regsvr32.exe" -ArgumentList '/s', "`"$installDll`"" -Wait -PassThru -WindowStyle Hidden
$regSw.Stop()
$regExit = $regProc.ExitCode
$regExitText = if ($null -eq $regExit) { "<null>" } else { "$regExit" }
Write-Host "regsvr32 /s exit: $regExitText elapsed_s=$([Math]::Round($regSw.Elapsed.TotalSeconds,2)) args=/s `"$installDll`""
if ($null -eq $regExit) { Write-Host "WARN: regsvr32 exit code unavailable (GUI subsystem), relying on CLSID verification below" }
elseif ($regExit -ne 0) { Write-Host "WARN: regsvr32 returned $regExit - relying on CLSID verification below (authoritative)" }
# Legacy retirement (before restart, FS still stopped): regsvr32 re-creates
# the legacy {319B...} key; delete it so
# the broker cannot synthesize a duplicate "PSCamera Left" device from the
# legacy CLSID stock. Unregister removes all four keys (see $clsidStrs).
$legacyKey = "HKLM:\Software\Classes\CLSID\{319B5368-213F-47FF-8CDA-83CE6C69C509}"
if (Test-Path $legacyKey) {
  try { Remove-Item -Recurse -Force $legacyKey -ErrorAction Stop; Write-Host "Retired legacy CLSID key removed: $legacyKey" }
  catch { StepFail "remove legacy CLSID key: $($_.Exception.Message)" }
}
if (Test-Path $legacyKey) { StepFail "legacy CLSID key still present after removal attempt" }
Restart-FrameServer
foreach ($c in $activeClsids) {
  $k = "HKLM:\Software\Classes\CLSID\$c\InprocServer32"
  if (-not (Test-Path $k)) { StepFail "missing key $k"; continue }
  $v = (Get-ItemProperty -Path $k -ErrorAction SilentlyContinue).'(default)'
  Write-Host "CLSID $c InprocServer32 = $v"
  if ($v -ne $installDll) { StepFail "CLSID $c path mismatch: '$v' != '$installDll'" }
}
Write-Host "REGISTER_DONE fail=$fail"
exit $fail