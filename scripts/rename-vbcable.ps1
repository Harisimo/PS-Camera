<#
.SYNOPSIS
  Renames the VB-CABLE *capture* endpoint display name (default:
  'CABLE Output' -> 'PS Camera Microphone') so Windows/browser mic
  pickers show a meaningful name. Dry-run by default (prints intended
  changes, writes nothing). -Apply writes registry (elevated for the
  real HKLM path; sandbox HKCU roots need no elevation). -Restore
  reverts from backup if present.

.DESCRIPTION
  Research finding (2026-12-14):
  - The PS Camera engine selects its RENDER endpoint (CABLE Input)
    BY FRIENDLY NAME (precedence: stripped name == 'cable input'
    + 2ch, else name contains 'cable input' + 2ch; GetId only
    logged). Renaming the render endpoint would break mic
    delivery, so this script REFUSES render renames outright.
    The capture endpoint is never touched by the engine -
    renaming it is engine-safe.
  - Windows displays the capture endpoint as the
    {a45c254e-df1c-4efd-8020-67d146a850e0},2 property value plus
    ' (' + device name {b3f8fa53-...},6 + ')'. Only the first
    value is renamed here.
  - VB-Audio provides no supported rename (control panel v3.3.2
    has latency/sample-rate only; no HKLM\SOFTWARE\VB keys).
    Registry edit is the standard method; driver updates may
    revert it.
  - Installer integration (install-all.ps1) dot-sources this file
    and calls Get/Set/Restore-CableCapture* functions with a JSON
    backup at ProgramData\PSCamera\app\rename-backup.json.
    Standalone -Apply additionally exports a .reg backup to
    C:\ProgramData\PSCamera\state\rename-backup.reg (created on demand),
    or %TEMP%\PSCamera-install\rename-backup.reg if ProgramData is not
    writable. The package/project root is never written to.

.EXAMPLE
  .\scripts\rename-vbcable.ps1                      # dry-run preview
  .\scripts\rename-vbcable.ps1 -Apply               # apply (elevated)
  .\scripts\rename-vbcable.ps1 -Restore             # revert
#>
[CmdletBinding()]
param(
    [string]$NewName = 'PS Camera Microphone',
    [switch]$Apply,
    [switch]$Restore,
    [switch]$IncludeDesc,
    [switch]$IncludeRender,
    [switch]$RestartAudio,
    [string]$KeyRoot = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Capture'
)
$script:PropName = '{a45c254e-df1c-4efd-8020-67d146a850e0},2'
$script:FriendlyPropName = '{a45c254e-df1c-4efd-8020-67d146a850e0},14'
$script:HardOriginal = 'CABLE Output'

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $pr = New-Object Security.Principal.WindowsPrincipal($id)
    return $pr.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}


function Set-EndpointStringValue {
    param(
        [Parameter(Mandatory=$true)][string]$PropsPath,
        [Parameter(Mandatory=$true)][string]$Name,
        [Parameter(Mandatory=$true)][AllowEmptyString()][string]$Value
    )
    # Narrow-rights write (2026-12-14 diag): the MMDevices Properties key ACL
    # grants BUILTIN\Administrators only SetValue+ReadKey (owner SYSTEM).
    # The PS Registry provider writable open (KEY_WRITE) exceeds that and
    # fails even elevated (installer log: 'Requested registry access is not
    # allowed'). RegOpenKeyEx with KEY_QUERY_VALUE|KEY_SET_VALUE (0x3)
    # matches the granted ACEs (verified by read-only probe).
    if (-not ([System.Management.Automation.PSTypeName]'PSCameraRegNarrow').Type) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class PSCameraRegNarrow {
  [DllImport("advapi32.dll", SetLastError=true)] static extern int RegOpenKeyEx(IntPtr hKey, string subKey, int options, int samDesired, out IntPtr result);
  [DllImport("advapi32.dll", SetLastError=true)] static extern int RegSetValueEx(IntPtr hKey, string valueName, int reserved, uint type, byte[] data, uint dataSize);
  [DllImport("advapi32.dll", SetLastError=true)] static extern int RegDeleteValue(IntPtr hKey, string valueName);
  [DllImport("advapi32.dll")] static extern int RegCloseKey(IntPtr hKey);
  public static int SetString(IntPtr hive, string subKey, string valueName, string value) {
    IntPtr hk;
    int hr = RegOpenKeyEx(hive, subKey, 0, 0x3, out hk);
    if (hr != 0) return hr;
    byte[] bytes = System.Text.Encoding.Default.GetBytes(value + "\0"); // ANSI REG_SZ: MMDevices property values are stored ANSI (reg.exe/Windows); UTF-16 bytes read back NUL-interleaved via the PS provider and break -like finders (2026-12-14 diag)
    hr = RegSetValueEx(hk, valueName, 0, 1, bytes, (uint)bytes.Length);
    RegCloseKey(hk);
    return hr;
  }
  public static int DeleteValue(IntPtr hive, string subKey, string valueName) {
    IntPtr hk;
    int hr = RegOpenKeyEx(hive, subKey, 0, 0x3, out hk);
    if (hr != 0) return hr;
    hr = RegDeleteValue(hk, valueName);
    RegCloseKey(hk);
    return (hr == 2) ? 0 : hr; // ERROR_FILE_NOT_FOUND -> already absent
  }
}
'@
    }
    $p = $PropsPath
    if ($p -like 'Microsoft.PowerShell.Core\Registry::*') { $p = $p -replace '^Microsoft\.PowerShell\.Core\\Registry::', '' }
    if ($p -like 'HKEY_LOCAL_MACHINE\*' -or $p -like 'HKLM:*') {
        $hive = New-Object IntPtr -ArgumentList ([long]2147483650)
        $sub = ($p -replace '^HKEY_LOCAL_MACHINE\\', '') -replace '^HKLM:\\', ''
    } elseif ($p -like 'HKEY_CURRENT_USER\*' -or $p -like 'HKCU:*') {
        $hive = New-Object IntPtr -ArgumentList ([long]2147483649)
        $sub = ($p -replace '^HKEY_CURRENT_USER\\', '') -replace '^HKCU:\\', ''
    } else { throw "unsupported hive in path: $PropsPath" }
    $hr = [PSCameraRegNarrow]::SetString($hive, $sub, $Name, $Value)
    if ($hr -ne 0) { throw ('RegSetValueEx failed hr=0x{0:X8} path={1}' -f $hr, $PropsPath) }
}

function Remove-EndpointValue {
    param(
        [Parameter(Mandatory=$true)][string]$PropsPath,
        [Parameter(Mandatory=$true)][string]$Name
    )
    if (-not ([System.Management.Automation.PSTypeName]'PSCameraRegNarrow').Type) {
        # Ensure helper type is loaded via Set-EndpointStringValue definition
        $null = Set-EndpointStringValue -PropsPath 'HKCU:\Environment' -Name '__never__' -Value '' 2>$null
    }
    $p = $PropsPath
    if ($p -like 'Microsoft.PowerShell.Core\Registry::*') { $p = $p -replace '^Microsoft\.PowerShell\.Core\\Registry::', '' }
    if ($p -like 'HKEY_LOCAL_MACHINE\*' -or $p -like 'HKLM:*') {
        $hive = New-Object IntPtr -ArgumentList ([long]2147483650)
        $sub = ($p -replace '^HKEY_LOCAL_MACHINE\\', '') -replace '^HKLM:\\', ''
    } elseif ($p -like 'HKEY_CURRENT_USER\*' -or $p -like 'HKCU:*') {
        $hive = New-Object IntPtr -ArgumentList ([long]2147483649)
        $sub = ($p -replace '^HKEY_CURRENT_USER\\', '') -replace '^HKCU:\\', ''
    } else { throw "unsupported hive in path: $PropsPath" }
    $hr = [PSCameraRegNarrow]::DeleteValue($hive, $sub, $Name)
    if ($hr -ne 0) { throw ('RegDeleteValue failed hr=0x{0:X8} path={1}' -f $hr, $PropsPath) }
}

function Get-CableCaptureEndpoint {
    param([string]$KeyRoot = $script:KeyRoot, [string]$MatchValue = '*CABLE Output*')
    $found = @()
    foreach ($dev in Get-ChildItem $KeyRoot -ErrorAction SilentlyContinue) {
        $props = Join-Path $dev.PSPath 'Properties'
        if (-not (Test-Path $props)) { continue }
        $v = (Get-ItemProperty $props -ErrorAction SilentlyContinue).PSObject.Properties[$script:PropName]
        if ($v -and ([string]$v.Value -like $MatchValue)) {
            $found += [pscustomobject]@{ Guid = $dev.PSChildName; KeyPath = $dev.Name; Props = $props; OldName = [string]$v.Value }
        }
    }
    if ($found.Count -eq 0) { return $null }
    if ($found.Count -gt 1) { throw "Multiple capture endpoints match '$MatchValue' - refusing ambiguous operation" }
    return $found[0]
}

function Set-CableCaptureFriendlyName {
    param(
        [Parameter(Mandatory=$true)]$Endpoint,
        [Parameter(Mandatory=$true)][string]$NewName,
        [string]$BackupJsonPath = $null
    )
    $propsObj = Get-ItemProperty $Endpoint.Props
    $cur = [string]($propsObj.PSObject.Properties[$script:PropName].Value)
    $fnProp = $propsObj.PSObject.Properties[$script:FriendlyPropName]
    $fnPresent = ($null -ne $fnProp)
    $curFn = if ($fnPresent) { [string]$fnProp.Value } else { $null }
    if ($cur -eq $NewName -and $curFn -eq $NewName) {
        if ($BackupJsonPath -and -not (Test-Path $BackupJsonPath)) {
            $bk = [ordered]@{ keyPath = $Endpoint.KeyPath; property = $script:PropName; originalValue = $script:HardOriginal; renamedValue = $NewName; friendlyProperty = $script:FriendlyPropName; friendlyWasPresent = $false; friendlyOriginalValue = $null; timestampUtc = (Get-Date).ToUniversalTime().ToString('o'); note = 'already renamed before install; revert target is the hard original' }
            $bk | ConvertTo-Json | Set-Content -Path $BackupJsonPath -Encoding UTF8
            return 'already-renamed (backup recorded, no write)'
        }
        return 'already-renamed (backup kept, no write)'
    }
    if ($BackupJsonPath) {
        if (-not (Test-Path $BackupJsonPath)) {
            $orig2 = if ($cur -eq $NewName) { $script:HardOriginal } else { $cur }
            $bk = [ordered]@{ keyPath = $Endpoint.KeyPath; property = $script:PropName; originalValue = $orig2; renamedValue = $NewName; friendlyProperty = $script:FriendlyPropName; friendlyWasPresent = $fnPresent; friendlyOriginalValue = $curFn; timestampUtc = (Get-Date).ToUniversalTime().ToString('o') }
            $bk | ConvertTo-Json | Set-Content -Path $BackupJsonPath -Encoding UTF8
        } else {
            # Upgrade existing backup JSON (from ,2-only install) to record ,14 prior state
            $bk = Get-Content $BackupJsonPath -Raw | ConvertFrom-Json
            if (-not ($bk.PSObject.Properties.Name -contains 'friendlyProperty')) {
                $bk | Add-Member -NotePropertyName 'friendlyProperty' -NotePropertyValue $script:FriendlyPropName
                $bk | Add-Member -NotePropertyName 'friendlyWasPresent' -NotePropertyValue $fnPresent
                $bk | Add-Member -NotePropertyName 'friendlyOriginalValue' -NotePropertyValue $curFn
                $bk | ConvertTo-Json | Set-Content -Path $BackupJsonPath -Encoding UTF8
            }
        }
    }
    if ($cur -ne $NewName) {
        Set-EndpointStringValue -PropsPath $Endpoint.Props -Name $script:PropName -Value $NewName
    }
    if ($curFn -ne $NewName) {
        Set-EndpointStringValue -PropsPath $Endpoint.Props -Name $script:FriendlyPropName -Value $NewName
    }
    $nowObj = Get-ItemProperty $Endpoint.Props
    $now2 = [string]($nowObj.PSObject.Properties[$script:PropName].Value)
    $now14 = [string]($nowObj.PSObject.Properties[$script:FriendlyPropName].Value)
    if ($now2 -ne $NewName -or $now14 -ne $NewName) { throw "rename verify failed: ,2='$now2' ,14='$now14', expected '$NewName'" }
    return "renamed ,2='$cur' ,14='$(if ($fnPresent) { $curFn } else { '<absent>' })' -> '$NewName'"
}

function Restore-CableCaptureFriendlyName {
    param([string]$BackupJsonPath = $null, [string]$KeyRoot = $script:KeyRoot)
    if ($BackupJsonPath -and (Test-Path $BackupJsonPath)) {
        $bk = Get-Content $BackupJsonPath -Raw | ConvertFrom-Json
        $guid = ($bk.keyPath -split '\\')[-1]
        $props = Join-Path (Join-Path $KeyRoot $guid) 'Properties'
        if (-not (Test-Path $props)) { throw "backup endpoint key not found: $props" }
        Set-EndpointStringValue -PropsPath $props -Name $script:PropName -Value ([string]$bk.originalValue)
        if ($bk.PSObject.Properties.Name -contains 'friendlyProperty') {
            if ($bk.friendlyWasPresent) {
                Set-EndpointStringValue -PropsPath $props -Name ([string]$bk.friendlyProperty) -Value ([string]$bk.friendlyOriginalValue)
            } else {
                Remove-EndpointValue -PropsPath $props -Name ([string]$bk.friendlyProperty)
            }
        } else {
            Remove-EndpointValue -PropsPath $props -Name $script:FriendlyPropName
        }
        $nowObj = Get-ItemProperty $props
        $now = [string]($nowObj.PSObject.Properties[$script:PropName].Value)
        if ($now -ne [string]$bk.originalValue) { throw "restore verify failed: value is '$now'" }
        Remove-Item $BackupJsonPath -Force
        return "restored '$now' (,14 reverted) from backup"
    }
    $ep = Get-CableCaptureEndpoint -KeyRoot $KeyRoot -MatchValue 'PS Camera Microphone'
    if (-not $ep) { return 'noop (no backup, endpoint not renamed by us)' }
    Set-EndpointStringValue -PropsPath $ep.Props -Name $script:PropName -Value $script:HardOriginal
    Remove-EndpointValue -PropsPath $ep.Props -Name $script:FriendlyPropName
    $now = [string]((Get-ItemProperty $ep.Props).PSObject.Properties[$script:PropName].Value)
    if ($now -ne $script:HardOriginal) { throw "hard-revert verify failed: value is '$now'" }
    return "hard-reverted to '$now' (,14 removed)"
}

# ---------------- standalone CLI (skipped when dot-sourced) ----------------
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    $root = Split-Path -Parent $PSScriptRoot
    $backupPath = "C:\ProgramData\PSCamera\state\rename-backup.reg"
    $backupDir = Split-Path -Parent $backupPath
    if (-not (Test-Path $backupDir)) {
      try { New-Item -ItemType Directory -Force -Path $backupDir | Out-Null }
      catch { $backupPath = Join-Path $env:TEMP 'PSCamera-install\rename-backup.reg'; Write-Host "ProgramData not writable - backup fallback: $backupPath" }
    }
    $isHklm = ($KeyRoot -like 'HKLM:*')
    if ($IncludeRender) {
        Write-Error 'REFUSED: -IncludeRender requested. The PS Camera engine selects the RENDER endpoint by FriendlyName ("cable input", 2ch precedence), NOT by device ID - renaming CABLE Input would silently break mic delivery (video-only mode). Only the CAPTURE endpoint is renamed by this script.'
        exit 2
    }
    $m = Get-CableCaptureEndpoint -KeyRoot $KeyRoot
    if (-not $m) { Write-Error 'No capture endpoint with FriendlyName matching *CABLE Output* found under the KeyRoot. Nothing to do (already renamed? use -Restore with -KeyRoot, or check Sound settings).'; exit 1 }
    $regRoot = $KeyRoot -replace '^HKLM:', 'HKLM' -replace '^HKCU:', 'HKCU'
    $keyPath = "$regRoot\$($m.Guid)"
    Write-Host "capture endpoint: $($m.Guid)"
    Write-Host "  friendly-name property: $script:PropName"
    Write-Host "  current value: '$($m.OldName)'"
    if ($Restore) {
        if ($isHklm -and -not (Test-Admin)) { Write-Error 'Restore to the real HKLM path requires elevation. Re-run from an elevated PowerShell.'; exit 1 }
        if (Test-Path $backupPath) {
            Write-Host "restoring from backup: $backupPath"
            & reg.exe import $backupPath
            if ($LASTEXITCODE -ne 0) { Write-Error "reg import failed $LASTEXITCODE"; exit 1 }
        } else {
            $r = Restore-CableCaptureFriendlyName -KeyRoot $KeyRoot
            Write-Host "restore: $r"
        }
        Write-Host 'restore done. Restart Windows Audio service or reopen the browser if the picker still shows the old name.'
        exit 0
    }
    $mode = if ($Apply) { 'APPLY' } else { 'DRY-RUN (default; nothing written)' }
    Write-Host "mode: $mode"
    Write-Host 'intended changes:'
    Write-Host "  KEY   $($m.Props)"
    Write-Host "  SET   $script:PropName : '$($m.OldName)' -> '$NewName'"
    if ($IncludeDesc) {
        $descHits = @()
        $pp = Get-ItemProperty $m.Props
        foreach ($prop in $pp.PSObject.Properties) {
            if ($prop.Name -eq $script:PropName) { continue }
            if ($prop.Name -match '^\{b3f8fa53-0004-438e-9003-51a46e139bfc\},(2|6)$') { continue }
            if ($prop.Value -is [string] -and $prop.Value -eq $m.OldName) { $descHits += $prop.Name }
        }
        if ($descHits.Count) { Write-Host "  SET (IncludeDesc) also: $($descHits -join ', ') -> '$NewName'" } else { Write-Host '  (IncludeDesc: no other matching properties in this endpoint key)' }
    }
    Write-Host "backup (on apply): reg export '$keyPath' -> $backupPath"
    Write-Host 'render endpoint: NOT renamed (engine name-based selection; see header)'
    Write-Host 'post-apply: if the picker still shows the old name, restart the Windows Audio service (services.msc) or reopen the browser. This script never restarts services unless -RestartAudio is given with -Apply.'
    if ($Apply) {
        if ($isHklm -and -not (Test-Admin)) { Write-Error 'Apply to the real HKLM path requires elevation. Re-run from an elevated PowerShell (dry-run needs no elevation).'; exit 1 }
        $backupDir = Split-Path -Parent $backupPath
        if (-not (Test-Path $backupDir)) { New-Item -ItemType Directory -Force -Path $backupDir | Out-Null }
        & reg.exe export $keyPath $backupPath /y | Out-Null
        if ($LASTEXITCODE -ne 0) { Write-Error "backup export failed $LASTEXITCODE"; exit 1 }
        Write-Host "backup written: $backupPath"
        $r = Set-CableCaptureFriendlyName -Endpoint $m -NewName $NewName
        Write-Host "apply: $r"
        if ($IncludeDesc) {
            $pp = Get-ItemProperty $m.Props
            foreach ($prop in $pp.PSObject.Properties) {
                if ($prop.Name -eq $script:PropName) { continue }
                if ($prop.Name -match '^\{b3f8fa53-0004-438e-9003-51a46e139bfc\},(2|6)$') { continue }
                if ($prop.Value -is [string] -and $prop.Value -eq $m.OldName) { Set-EndpointStringValue -PropsPath $m.Props -Name $prop.Name -Value $NewName }
            }
        }
        if ($RestartAudio) {
            Write-Warning 'Restarting Windows Audio service (audiosrv) per -RestartAudio...'
            Restart-Service audiosrv -Force -ErrorAction Stop
        }
    }
}
