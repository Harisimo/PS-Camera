<#
.SYNOPSIS
  Sanitized PnP summary for the PlayStation (OV580) camera (VID_05A9).
  Prints InstanceId (VID/PID and MI_ parts only; the trailing location/serial
  segment is redacted by default), FriendlyName, Class, Status, and driver
  INF / provider / version / service when available. No serial numbers.
  Read-only; requires no elevation.
.EXAMPLE
  powershell -File scripts/enumerate-camera.ps1
#>
[CmdletBinding()]
param([switch]$FullInstanceId)
$ErrorActionPreference = "Continue"
function Redact-InstanceId([string]$id) {
  if ($FullInstanceId -or [string]::IsNullOrWhiteSpace($id)) { return $id }
  $parts = $id -split '\\'
  if ($parts.Count -ge 3) { $parts[2] = '<redacted>'; return ($parts -join '\') }
  return $id
}
function DevProp($device, [string]$key) {
  try {
    $p = Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName $key -ErrorAction Stop
    if ($p.Data) { return ($p.Data | Out-String).Trim() }
  } catch { }
  return ''
}
$devices = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_05A9*' }
if (-not $devices) {
  Write-Host 'No present VID_05A9 device found.'
  Write-Host '(Boot mode: USB\VID_05A9&PID_0580. Running UVC mode: PID_058A or PID_058B.)'
exit 0
}
foreach ($d in $devices) {
  Write-Host '---'
  Write-Host "InstanceId (sanitized): $(Redact-InstanceId $d.InstanceId)"
  Write-Host "FriendlyName: $($d.FriendlyName)"
  Write-Host "Class: $($d.Class)  Status: $($d.Status)  Problem: $($d.Problem)"
  Write-Host "DriverInfPath: $(DevProp $d 'DEVPKEY_Device_DriverInfPath')"
  Write-Host "DriverProvider: $(DevProp $d 'DEVPKEY_Device_DriverProvider')"
  Write-Host "DriverVersion: $(DevProp $d 'DEVPKEY_Device_DriverVersion')"
  Write-Host "DriverDesc: $(DevProp $d 'DEVPKEY_Device_DriverDesc')"
  $svc = DevProp $d 'DEVPKEY_Device_Service'
  if ($svc) { Write-Host "Service: $svc" }
}
# Controller verdict (read-only, non-gating): parent-chain walk of the first
# present composite camera device; with multiple devices listed, the verdict
# is computed for that first/primary device only (matches summary order).
try {
  $d0 = $devices | Where-Object { $_.InstanceId -notlike '*&MI_*' } | Select-Object -First 1
  if (-not $d0) {
    Write-Host 'Controller verdict: unavailable (no composite camera device in list)'
  } else {
    $chain = @()
    $cur = $d0.InstanceId
    for ($i = 0; $i -lt 5 -and $cur; $i++) {
      $par = (Get-PnpDeviceProperty -InstanceId $cur -KeyName 'DEVPKEY_Device_Parent' -ErrorAction SilentlyContinue).Data
      if (-not $par) { break }
      $chain += $par
      $cur = $par
    }
    Write-Host "Controller chain: $($chain -join ' -> ')"
    $joined = $chain -join ' '
    if ($joined -match 'DEV_43F7') {
      Write-Host 'WARNING: camera is on DEV_43F7 (unsupported - streaming will stall) - move adapter to a DEV_15B7 rear USB3 port'
    } elseif ($joined -match 'DEV_15B7') {
      Write-Host 'Controller: DEV_15B7 (supported)'
    }
  }
} catch { Write-Host 'Controller verdict: unavailable (error)' }
exit 0
