<#
.SYNOPSIS
  Removes ALL pscam-running driver packages (enumerated, not just the
  recorded one) and ALL certs matching the recorded thumbprint(s) and/or
  subject CN=PSCamera Project Driver Signing in LocalMachine
  Root/TrustedPublisher/My. Reads records from BOTH
  C:\\ProgramData\\PSCamera\\driver-install-record.txt (primary) and
  build\\driver-install-record.txt (legacy, oem155 migration, READ-ONLY:
  never deleted). Primary state record lives in
  C:\ProgramData\PSCamera\state\driver-install-record.txt. The unzipped
  package is strictly read-only. Verifies absence before deleting records;
  any failure exits non-zero and keeps the records. Never touches the pre-existing boot binding.
#>
[CmdletBinding()]
param([switch]$Elevated, [string]$LogFile = "")
$ErrorActionPreference = "Continue"
function Test-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $p = New-Object Security.Principal.WindowsPrincipal($id)
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
if (-not (Test-Admin) -and -not $Elevated) {
  Write-Host "Requesting elevation (UAC)..."
  $logDir = Join-Path $env:TEMP "PSCamera-install"
  New-Item -ItemType Directory -Force -Path $logDir | Out-Null
  $logPath = Join-Path $logDir "uninstall-driver-elevated.log"
  $proc = Start-Process powershell -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Elevated -LogFile `"$logPath`"" -Wait -PassThru
  if (Test-Path $logPath) { Get-Content $logPath; Remove-Item -Force $logPath -ErrorAction SilentlyContinue }
  Write-Host "Elevated process exit code: $($proc.ExitCode)"
  exit $proc.ExitCode
}
if ($LogFile) { try { Start-Transcript -Path $LogFile -Force | Out-Null } catch { } }
$root = Split-Path -Parent $PSScriptRoot
$fail = 0
function StepFail([string]$msg) { Write-Host "FAIL: $msg"; $script:fail = 1 }
function Find-PscamPackages {
  $enum = & pnputil.exe /enum-drivers
  $found = @()
  for ($i = 0; $i -lt $enum.Count; $i++) {
    if ($enum[$i] -match 'Original Name:\s+pscam-running\.inf') {
      for ($j = $i; $j -ge 0 -and $j -ge $i - 3; $j--) { if ($enum[$j] -match 'Published Name:\s+(\S+)') { $found += $Matches[1] } }
    }
  }
  return @($found | Select-Object -Unique)
}
$subject = "CN=PSCamera Project Driver Signing"
$thumbprints = @()
$recordPaths = @("C:\ProgramData\PSCamera\state\driver-install-record.txt", "C:\ProgramData\PSCamera\driver-install-record.txt", (Join-Path $root "build\driver-install-record.txt"))
# Only our own state records are deletable; the shipped <package>\build\ record is READ-ONLY.
$deletableRecords = @($recordPaths | Where-Object { $_ -notlike "*\build\driver-install-record.txt" })
foreach ($rp in $recordPaths) {
  if (Test-Path $rp) {
    foreach ($line in (Get-Content $rp)) { if ($line -match '^thumbprint=(\S+)') { $thumbprints += $Matches[1].Trim() } }
    Write-Host "Read record: $rp"
  }
}
$thumbprints = @($thumbprints | Select-Object -Unique)

# --- delete ALL packages ---
foreach ($oem in (Find-PscamPackages)) {
  & pnputil.exe /delete-driver $oem /uninstall /force
  if ($LASTEXITCODE -ne 0) { StepFail "pnputil delete-driver $oem exit=$LASTEXITCODE" }
  Start-Sleep -Seconds 2
}
$still = Find-PscamPackages
if ($still.Count -gt 0) { StepFail "packages remain after delete: $($still -join ', ')" }

# --- refresh MI_00 ---
& pnputil.exe /scan-devices | Out-Null
Start-Sleep -Seconds 2
$dev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_05A9&PID_058B&MI_00*' } | Select-Object -First 1
if ($dev) {
  try { Disable-PnpDevice -InstanceId $dev.InstanceId -Confirm:$false -ErrorAction Stop } catch { StepFail "disable MI_00: $($_.Exception.Message)" }
  Start-Sleep -Seconds 2
  try { Enable-PnpDevice -InstanceId $dev.InstanceId -Confirm:$false -ErrorAction Stop } catch { StepFail "enable MI_00: $($_.Exception.Message)" }
  Start-Sleep -Seconds 3
  & pnputil.exe /scan-devices | Out-Null
  Start-Sleep -Seconds 2
  $dev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_05A9&PID_058B&MI_00*' } | Select-Object -First 1
}

# --- certs: thumbprints ∪ subject, all stores ---
$certsToRemove = @()
foreach ($store in @("Root","TrustedPublisher","My")) {
  $inStore = @(Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue)
  foreach ($c in $inStore) {
    if ($thumbprints -contains $c.Thumbprint -or $c.Subject -eq $subject) { $certsToRemove += [PSCustomObject]@{ Store = $store; Thumb = $c.Thumbprint; Subject = $c.Subject } }
  }
}
foreach ($r in $certsToRemove) {
  Remove-Item "Cert:\LocalMachine\$($r.Store)\$($r.Thumb)" -Force -ErrorAction Continue
  if ($LASTEXITCODE -ne 0 -and $?) { }
  Write-Host "Removed cert $($r.Thumb) from $($r.Store)"
}
# verify certs gone
foreach ($store in @("Root","TrustedPublisher","My")) {
  $left = @(Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue | Where-Object { $thumbprints -contains $_.Thumbprint -or $_.Subject -eq $subject })
  if ($left.Count -gt 0) { StepFail "certs remain in $store : $($left.Thumbprint -join ', ')" }
}

# --- verify device state ---
if ($dev) {
  $svc = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
  $infPath = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName DEVPKEY_Device_DriverInfPath -ErrorAction SilentlyContinue).Data
  Write-Host "VERIFY MI_00: Status=$($dev.Status) Service=$svc DriverInfPath=$infPath"
  if ($svc -eq 'WINUSB') { StepFail "MI_00 still WINUSB after uninstall (rebind failed; replug may be required)" }
  elseif ($svc -ne 'usbvideo') { Write-Host "NOTE: MI_00 service is '$svc' (expected usbvideo after rebind; absent/unknown usually resolves on replug) - not failing on this alone." }
} else {
  Write-Host "VERIFY MI_00: device absent (boot mode/off) - rebind expected on replug+loader cycle."
}
if ($fail -eq 0) {
  foreach ($rp in $deletableRecords) { if (Test-Path $rp) { Remove-Item $rp -Force; Write-Host "Deleted record $rp (uninstall verified)" } }
  Write-Host "Shipped legacy <package>\build\driver-install-record.txt (if present) kept read-only; no package files deleted."
} else {
  Write-Host "Records KEPT (uninstall not fully verified)."
}
Write-Host "UNINSTALL_DRIVER_DONE fail=$fail"
exit $fail