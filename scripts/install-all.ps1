<#
.SYNOPSIS
  SINGLE-APPROVAL installer for the whole installed stack. Run this ONE file;
  you see one UAC approval for the full install (a separate VB-CABLE vendor
  signed-driver confirmation may appear inside it - approve only the
  BUREL VINCENT / Microsoft WHQL dialog). Inside that one elevated process:
    1. registers the media-source DLL (HKLM CLSIDs: legacy + Left + Right)
    2. stages + installs the WinUSB INF for 058B&MI_00 (signed catalog,
       SDK-built or prebuilt-catalog fallback - no SDK download)
    3. deploys the product app (pscam-app.exe + libusb-1.0.dll) to
       C:\ProgramData\PSCamera\app\ with post-copy hash verification
    4. fetches+hash-verifies the OV580 firmware at INSTALL TIME into
       app\firmware\ (primary URL, mirror, or offline side-load; never bundled)
    5. installs VB-CABLE Pack46 silently (mic delivery only), optional
    6. renames the VB-CABLE capture endpoint (cosmetic; -NoRename opts out)
    7. copies a self-contained uninstaller payload and ALWAYS registers the
       app (Settings > Apps + Start Menu shortcut) when core binaries deployed
    8. sets Start-with-Windows (HKCU Run\PSCamera) for the logged-in user and
       launches the tray in that user's desktop session (no second copy)
    9. verifies bindings/files and prints an Installed / warnings / next-steps
       summary with a truthful non-zero exit on any failed item.
  Prerequisite builds (non-elevated): build-virtual-camera.ps1, build-pscam-app.ps1.
  All mutable state (driver work/record, VB-CABLE marker/cache/extract) lives
  in C:\ProgramData\PSCamera\state; the unzipped package is strictly read-only.
  A transcript is written under %TEMP%\PSCamera-install and deleted at exit
  (never inside the unzipped package folder).
#>
[CmdletBinding()]
param([switch]$Elevated, [switch]$SkipVBCable, [switch]$NoRename, [string]$LogSuffix = "", [string]$UserSid = "")
$ErrorActionPreference = "Continue"
$script:appExe = "C:\ProgramData\PSCamera\app\pscam-app.exe"
$script:fwPin = "09513d1068b9b5e23b09e03bca5640ed4d01830b034b9802395006b14a927b01"
$script:logFile = ""
$script:issues = @()
function Add-Issue([string]$item, [string]$detail, [string]$fix) {
  $script:issues += [PSCustomObject]@{ Item = $item; Detail = $detail; Fix = $fix }
}
function Test-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $p = New-Object Security.Principal.WindowsPrincipal($id)
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
# The app's own toggle (pscam-app.cpp SetAutostart) writes HKCU
# Software\Microsoft\Windows\CurrentVersion\Run value "PSCamera" = "<full exe path>".
# We use the SAME key/value/format so the tray checkbox and installer agree.
# HKEY_USERS\<sid> targets the interactive user's hive even when a different
# admin account supplied the UAC elevation; HKCU is aligned when they match.
function Set-PSCameraAutostart([string]$sid) {
  $value = '"' + $script:appExe + '"'
  $ok = $true
  try {
    $key = "Registry::HKEY_USERS\$sid\Software\Microsoft\Windows\CurrentVersion\Run"
    New-Item -Path $key -Force | Out-Null
    New-ItemProperty -Path $key -Name "PSCamera" -Value $value -PropertyType String -Force | Out-Null
    $rb = (Get-ItemProperty -Path $key -Name "PSCamera").PSCamera
    if ($rb -ne $value) { Write-Host "AUTOSTART READBACK MISMATCH ($key): '$rb' != '$value'"; $ok = $false }
    else { Write-Host "autostart set: HKU\$sid\...\Run\PSCamera = $value" }
    $curSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    if ($curSid -eq $sid) {
      $hkcu = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
      New-Item -Path $hkcu -Force | Out-Null
      New-ItemProperty -Path $hkcu -Name "PSCamera" -Value $value -PropertyType String -Force | Out-Null
    }
  } catch { Write-Host "AUTOSTART STEP FAILED: $($_.Exception.Message)"; $ok = $false }
  return $ok
}
function Start-PSCameraTray {
  if (-not (Test-Path $script:appExe)) { Write-Host "TRAY LAUNCH: installed exe missing"; return $false }
  $running = @(Get-Process -Name pscam-app -ErrorAction SilentlyContinue)
  if ($running.Count -gt 0) { Write-Host "tray already running (pid=$($running[0].Id)); not launching a second copy"; return $true }
  try {
    # explorer.exe hands the launch to the existing interactive (unelevated) shell.
    Start-Process -FilePath (Join-Path $env:WINDIR "explorer.exe") -ArgumentList ('"' + $script:appExe + '"') | Out-Null
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt 15) {
      $running = @(Get-Process -Name pscam-app -ErrorAction SilentlyContinue)
      if ($running.Count -gt 0) { Write-Host "tray launched in user session: pscam-app.exe pid=$($running[0].Id)"; return $true }
      Start-Sleep -Milliseconds 500
    }
    Write-Host "TRAY LAUNCH WARNING: no pscam-app.exe appeared within 15s"
    return $false
  } catch { Write-Host "TRAY LAUNCH FAILED: $($_.Exception.Message)"; return $false }
}

if (-not (Test-Admin) -and -not $Elevated) {
  Write-Host "PSCamera install-all: exactly one UAC approval will appear for the full install (a VB-CABLE vendor signed-driver dialog may appear inside it)."
  $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
  Write-Host "Setting Start-with-Windows for the logged-in user (SID $sid) before elevation..."
  if (-not (Set-PSCameraAutostart $sid)) {
    Add-Issue "Autostart" "could not write the Run value before elevation" "Re-run Install.bat; or in the tray right-click > 'Start with Windows'."
  }
  $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Elevated -UserSid `"$sid`""
  if ($SkipVBCable) { $argList += " -SkipVBCable" }
  if ($NoRename) { $argList += " -NoRename" }
  if ($LogSuffix) { $argList += " -LogSuffix `"$LogSuffix`"" }
  $proc = Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait -PassThru
  Write-Host "Elevated install process exit code: $($proc.ExitCode)"
  # Reliable de-elevated launch: this process is the interactive user's session.
  if (Test-Path $script:appExe) {
    $running = @(Get-Process -Name pscam-app -ErrorAction SilentlyContinue)
    if ($running.Count -eq 0) {
      try {
        Start-Process -FilePath $script:appExe -WorkingDirectory (Split-Path -Parent $script:appExe) | Out-Null
        Start-Sleep -Seconds 3
        $running = @(Get-Process -Name pscam-app -ErrorAction SilentlyContinue)
        if ($running.Count -gt 0) { Write-Host "tray launched unelevated in the user session: pscam-app.exe pid=$($running[0].Id)" }
        else { Write-Host "TRAY LAUNCH WARNING: no pscam-app.exe after launch (see task manager / app log)" }
      } catch { Write-Host "TRAY LAUNCH WARNING: $($_.Exception.Message)" }
    } else { Write-Host "tray already running (pid=$($running[0].Id)); second copy avoided" }
  }
  exit $proc.ExitCode
}
$root = Split-Path -Parent $PSScriptRoot
$logDir = Join-Path $env:TEMP "PSCamera-install"
try {
  New-Item -ItemType Directory -Force -Path $logDir | Out-Null
  $script:logFile = Join-Path $logDir ("install-all-elevated$LogSuffix.log")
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
function Get-PSCameraUninstallCommands([string]$ScriptsDir) {
  $target = Join-Path $ScriptsDir "uninstall-all.ps1"
  return @{
    UninstallString = 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File "' + $target + '"'
    QuietUninstallString = 'powershell.exe -WindowStyle Hidden -NoProfile -ExecutionPolicy Bypass -File "' + $target + '"'
  }
}
function New-PSCameraShortcut {
  param([string]$Destination = "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\PS Camera.lnk",
        [string]$TargetPath = "C:\ProgramData\PSCamera\app\pscam-app.exe",
        [string]$WorkingDirectory = "C:\ProgramData\PSCamera\app",
        [string]$Description = "PS Camera webcam and microphone")
  $dir = Split-Path -Parent $Destination
  if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
  $ws = New-Object -ComObject WScript.Shell
  $sc = $ws.CreateShortcut($Destination)
  $sc.TargetPath = $TargetPath
  $sc.WorkingDirectory = $WorkingDirectory
  $sc.IconLocation = "$TargetPath,0"
  $sc.Description = $Description
  $sc.Save()
  Write-Host "shortcut created: $Destination -> $TargetPath"
}

Write-Host "PSCamera install-all (elevated, single prompt already consumed)"
$fail = 0
$appDeployOk = $true
if ((Step "media-source registration" (Join-Path $PSScriptRoot "register-mediasource.ps1") @("-Elevated")) -ne 0) {
  $fail = 1; Add-Issue "Media-source" "CLSID/FrameServer registration failed" "Re-run Install.bat with camera/call apps closed; see the STEP output above."
}
if ((Step "WinUSB INF 058B&MI_00" (Join-Path $PSScriptRoot "..\driver\install-driver.ps1") @("-Elevated")) -ne 0) {
  $fail = 1; Add-Issue "Driver" "WinUSB INF install/fallback failed" "Re-run Install.bat; prebuilt catalog needs build\driver-work\pscam-running.{inf,cat} and pscam-driver-signing.cer (SDK not required)."
}
# Core product deploy: app + libusb. Firmware is fetched below, NOT copied from the package.
$appDir = "C:\ProgramData\PSCamera\app"
$fwDir = Join-Path $appDir "firmware"
New-Item -ItemType Directory -Force -Path $fwDir | Out-Null
$deploy = @(
  @{Src=(Join-Path $root "build\pscam-app.exe"); Dst=(Join-Path $appDir "pscam-app.exe")},
  @{Src=(Join-Path $root "build\libusb-1.0.dll"); Dst=(Join-Path $appDir "libusb-1.0.dll")}
)
foreach ($d in $deploy) {
  if (-not (Test-Path $d.Src)) {
    Write-Host "DEPLOY MISSING SOURCE: $($d.Src)"; $fail = 1; $appDeployOk = $false
    Add-Issue "App binaries" "missing build source $($d.Src)" "Run scripts\build-pscam-app.ps1 and build-virtual-camera.ps1 before Install.bat."
    continue
  }
  Copy-Item -Force $d.Src $d.Dst
  $hs = (Get-FileHash -Algorithm SHA256 $d.Src).Hash
  $hd = (Get-FileHash -Algorithm SHA256 $d.Dst).Hash
  if ($hs -ne $hd) {
    Write-Host "DEPLOY HASH MISMATCH: $($d.Dst)"; $fail = 1; $appDeployOk = $false
    Add-Issue "App binaries" "hash mismatch on $($d.Dst)" "Close apps holding the file, then re-run Install.bat."
  } else { Write-Host "deployed: $($d.Dst)" }
}
# Firmware is obtained at install time (primary URL -> mirror -> offline side-load).
$fwRc = Step "firmware fetch (hash-pinned, side-load fallback)" (Join-Path $PSScriptRoot "fetch-firmware.ps1") @("-OutDir", $fwDir)
if ($fwRc -ne 0) {
  $fail = 1
  Add-Issue "Firmware" "all sources failed (fetch, mirror and offline side-load); app/video/mic still installed" "Connect to the internet and re-run Install.bat, or place a verified firmware.bin beside Install.bat (offline side-load). Engine logs a firmware-not-found warning until present."
} else {
  $fwDst = Join-Path $fwDir "ov580-firmware.bin"
  if (-not (Test-Path $fwDst) -or (Get-FileHash -Algorithm SHA256 $fwDst).Hash.ToLowerInvariant() -ne $script:fwPin) {
    $fail = 1
    Add-Issue "Firmware" "post-fetch hash readback mismatch" "Re-run Install.bat; the blob must match SHA-256 $($script:fwPin)."
  } else { Write-Host "firmware verified in place: $fwDst" }
}
if (-not $SkipVBCable) {
  if ((Step "VB-CABLE mic delivery" (Join-Path $PSScriptRoot "install-vbcable.ps1") @("-Elevated")) -ne 0) {
    $fail = 1
    Add-Issue "VB-CABLE" "silent install did not verify (vendor dialog/reboot may be needed)" "Approve only the BUREL VINCENT / Microsoft WHQL dialog, reboot if VBCABLE_REBOOT_REQUIRED was printed, then re-run Install.bat. Mic works only after cable endpoints exist."
  }
} else { Write-Host "VB-CABLE skipped (-SkipVBCable)" }
# Cosmetic endpoint rename: warn + continue, never fails the install.
if ($NoRename) { Write-Host "capture rename skipped (-NoRename)" }
else {
  try {
    . (Join-Path $PSScriptRoot "rename-vbcable.ps1")
    $ep = Get-CableCaptureEndpoint
    if (-not $ep) { $ep = Get-CableCaptureEndpoint -MatchValue 'PS Camera Microphone' }
    if (-not $ep) {
      Write-Host "RENAME SKIP: no CABLE Output capture endpoint found (cable absent?) - name unchanged"
      Add-Issue "Endpoint name" "no CABLE capture endpoint to rename" "Cosmetic only: select 'CABLE Output' as the microphone if the rename did not apply."
    } else {
      $rr = Set-CableCaptureFriendlyName -Endpoint $ep -NewName "PS Camera Microphone" -BackupJsonPath (Join-Path $appDir "rename-backup.json")
      Write-Host "capture rename: $rr"
    }
  } catch {
    Write-Host "RENAME WARNING (continuing install; rename is cosmetic): $($_.Exception.Message)"
    Add-Issue "Endpoint name" "rename failed (cosmetic; mic still works under the old name)" "Select 'CABLE Output' as the microphone, or re-run Install.bat."
  }
}
# Payload copy (self-contained uninstaller): scripts + driver into app tree.
$payloadScripts = Join-Path $appDir "scripts"
$payloadDriver = Join-Path $appDir "driver"
$payloadBuild = Join-Path $appDir "build"
foreach ($pd in @($payloadScripts, $payloadDriver, $payloadBuild)) { New-Item -ItemType Directory -Force -Path $pd | Out-Null }
$payloadFiles = @(
  @{Src=(Join-Path $PSScriptRoot "uninstall-all.ps1"); Dst=(Join-Path $payloadScripts "uninstall-all.ps1")},
  @{Src=(Join-Path $PSScriptRoot "register-mediasource.ps1"); Dst=(Join-Path $payloadScripts "register-mediasource.ps1")},
  @{Src=(Join-Path $PSScriptRoot "uninstall-vbcable.ps1"); Dst=(Join-Path $payloadScripts "uninstall-vbcable.ps1")},
  @{Src=(Join-Path $PSScriptRoot "enumerate-camera.ps1"); Dst=(Join-Path $payloadScripts "enumerate-camera.ps1")},
  @{Src=(Join-Path $PSScriptRoot "rename-vbcable.ps1"); Dst=(Join-Path $payloadScripts "rename-vbcable.ps1")},
  @{Src=(Join-Path $root "driver\uninstall-driver.ps1"); Dst=(Join-Path $payloadDriver "uninstall-driver.ps1")}
)
foreach ($pf in $payloadFiles) {
  if (-not (Test-Path $pf.Src)) {
    Write-Host "PAYLOAD MISSING SOURCE: $($pf.Src)"; $fail = 1
    Add-Issue "Uninstaller payload" "missing source $($pf.Src)" "Re-run Install.bat from a complete package."
    continue
  }
  Copy-Item -Force $pf.Src $pf.Dst
  if ((Get-FileHash -Algorithm SHA256 $pf.Src).Hash -ne (Get-FileHash -Algorithm SHA256 $pf.Dst).Hash) {
    Write-Host "PAYLOAD HASH MISMATCH: $($pf.Dst)"; $fail = 1
    Add-Issue "Uninstaller payload" "hash mismatch on $($pf.Dst)" "Close apps holding the file, then re-run Install.bat."
  } else { Write-Host "payload: $($pf.Dst)" }
}
$stateDir = "C:\ProgramData\PSCamera\state"
$markerSrc = Join-Path $stateDir "vbcable-installed-by-us.txt"
if (Test-Path $markerSrc) { Copy-Item -Force $markerSrc (Join-Path $payloadBuild "vbcable-installed-by-us.txt"); Write-Host "payload: VB-CABLE marker copied from external state (package read-only)" }
# Normal Windows app registration: created whenever core binaries deployed,
# EVEN IF firmware/VB-CABLE/rename steps warned (item 4). Idempotent.
$uninstallKey = "HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\PSCamera"
if ($appDeployOk) {
  $cmds = Get-PSCameraUninstallCommands $payloadScripts
  $dllPath = "C:\ProgramData\PSCamera\mediasource\pscam-mediasource.dll"
  $dllSize = if (Test-Path $dllPath) { (Get-Item $dllPath).Length } else { 0 }
  $totalBytes = (Get-ChildItem $appDir -Recurse -File -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum + $dllSize
  $sizeKB = [int][Math]::Round($totalBytes / 1024)
  New-Item -Path $uninstallKey -Force | Out-Null
  $vals = @{
    DisplayName = "PS Camera"; DisplayVersion = "1.0.0"; Publisher = "PSCamera Project"
    InstallLocation = $appDir; DisplayIcon = "$appDir\pscam-app.exe,0"
    UninstallString = $cmds.UninstallString; QuietUninstallString = $cmds.QuietUninstallString
  }
  foreach ($k in $vals.Keys) { New-ItemProperty -Path $uninstallKey -Name $k -Value $vals[$k] -PropertyType String -Force | Out-Null }
  foreach ($kv in @(@("EstimatedSize", $sizeKB), @("NoModify", 1), @("NoRepair", 1))) { New-ItemProperty -Path $uninstallKey -Name $kv[0] -Value ([int]$kv[1]) -PropertyType DWord -Force | Out-Null }
  $rb = Get-ItemProperty -Path $uninstallKey
  foreach ($k in $vals.Keys) { if ($rb.$k -ne $vals[$k]) { Write-Host "REGISTRATION READBACK MISMATCH $k : '$($rb.$k)' != '$($vals[$k])'"; $fail = 1; Add-Issue "Apps entry" "registry readback mismatch on $k" "Re-run Install.bat." } }
  if ([int]$rb.EstimatedSize -ne $sizeKB -or [int]$rb.NoModify -ne 1 -or [int]$rb.NoRepair -ne 1) { Write-Host "REGISTRATION READBACK MISMATCH dword values"; $fail = 1; Add-Issue "Apps entry" "dword value readback mismatch" "Re-run Install.bat." }
  Write-Host "registered: $uninstallKey (EstimatedSize=$sizeKB KB)"
  try {
    New-PSCameraShortcut
    $lnk = "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\PS Camera.lnk"
    $ws2 = New-Object -ComObject WScript.Shell
    $sc2 = $ws2.CreateShortcut($lnk)
    $expectExe = Join-Path $appDir "pscam-app.exe"
    if (-not (Test-Path $lnk) -or $sc2.TargetPath -ne $expectExe -or $sc2.WorkingDirectory -ne $appDir) { Write-Host "SHORTCUT VERIFY MISMATCH target=$($sc2.TargetPath) workdir=$($sc2.WorkingDirectory)"; $fail = 1; Add-Issue "Start Menu" "shortcut verification failed" "Re-run Install.bat." }
    else { Write-Host "shortcut verified: $lnk" }
  } catch { Write-Host "SHORTCUT STEP FAILED: $($_.Exception.Message)"; $fail = 1; Add-Issue "Start Menu" "shortcut creation failed" "Re-run Install.bat." }
} else {
  Write-Host "SKIPPED app registration/shortcut: core app binaries were not deployed successfully."
  Add-Issue "Apps entry / Start Menu" "skipped because core binaries were not deployed" "Build the binaries (build-virtual-camera.ps1, build-pscam-app.ps1) then re-run Install.bat."
}
# Autostart (elevated branch): the non-elevated launcher already set the correct
# user hive before elevation; this is idempotent and also covers direct -Elevated runs.
$sidToUse = $UserSid
if (-not $sidToUse) {
  $sidToUse = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
  Write-Host "NOTE: -UserSid not supplied; using current user SID (same-user UAC elevation assumed)."
}
if (-not (Set-PSCameraAutostart $sidToUse)) {
  $fail = 1
  Add-Issue "Autostart" "could not verify the Run value for SID $sidToUse" "Right-click the tray icon > 'Start with Windows', or re-run Install.bat."
}
# Launch the tray at the end of a successful core deploy, in the user session.
if ($appDeployOk) {
  if (-not (Start-PSCameraTray)) {
    $fail = 1
    Add-Issue "Tray launch" "no pscam-app.exe process was observed after launch (install exit is nonzero)" "Start C:\ProgramData\PSCamera\app\pscam-app.exe manually (or reboot/logon: autostart will launch it); re-run Install.bat after fixing any startup error in %LOCALAPPDATA%\PSCamera\pscam-app.log."
  }
} else { Write-Host "Tray launch skipped: core binaries not deployed." }

Write-Host ""
Write-Host "=== VERIFY ==="
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "enumerate-camera.ps1")
Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like "*CABLE*" } | ForEach-Object { Write-Host "endpoint: $($_.Class) | $($_.FriendlyName)" }
if (Test-Path "C:\ProgramData\PSCamera\app") { Get-ChildItem -Recurse "C:\ProgramData\PSCamera\app" | ForEach-Object { Write-Host "app file: $($_.FullName) ($($_.Length))" } } else { Write-Host "APP DIR MISSING"; $fail = 1; Add-Issue "App dir" "C:\ProgramData\PSCamera\app is missing" "Re-run Install.bat." }
$rec = "C:\ProgramData\PSCamera\state\driver-install-record.txt"
if (Test-Path $rec) { Get-Content $rec }

Write-Host ""
Write-Host "=== SUMMARY ==="
Write-Host ("Installed: app {0}; autostart Run\PSCamera={1}; Start Menu + Apps entry {2}" -f $appDir, $script:appExe, $(if ($appDeployOk) { 'created' } else { 'SKIPPED' }))
if ($script:issues.Count -eq 0) { Write-Host "Warnings: none - all steps succeeded." }
else {
  Write-Host ("Warnings: {0} item(s) need attention:" -f $script:issues.Count)
  foreach ($i in $script:issues) {
    Write-Host ("  - {0}: {1}" -f $i.Item, $i.Detail)
    Write-Host ("    How to fix: {0}" -f $i.Fix)
  }
}
Write-Host "Next steps: open your call app and pick 'PSCamera Left'/'PSCamera Right'/'PSCamera Combined' and the 'PS Camera Microphone' input; if the camera was just power-cycled, replug once."
Write-Host "INSTALL_ALL_DONE fail=$fail (one UAC approval total; VB-CABLE vendor dialog may have appeared inside it)"
try { Stop-Transcript | Out-Null } catch { }
if ($script:logFile -and (Test-Path $script:logFile)) { Remove-Item -Force $script:logFile -ErrorAction SilentlyContinue }
if (Test-Path $logDir) { Remove-Item -Recurse -Force $logDir -ErrorAction SilentlyContinue }
exit $fail