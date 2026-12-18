<#
.SYNOPSIS
  Installs the trial WinUSB binding for USB\\VID_05A9&PID_058B&MI_00 only.
  Converges a partially-installed machine to exactly ONE driver package +
  ONE signing cert, in safe order: reuses-or-creates one cert (same-subject
  duplicates removed), builds+signs the new catalog FIRST, and ONLY after
  signing succeeds deletes ALL existing pscam-running packages and stages
  the new one. Verifies, and records to
  C:\ProgramData\PSCamera\state\driver-install-record.txt.

  ALL mutable state is EXTERNAL: C:\ProgramData\PSCamera\state\driver-work\
  (INF/CAT/CDF/CER) plus the record above. The unzipped package is strictly
  READ-ONLY: build\driver-work\ is only read for the optional prebuilt pair.
  SIGNING PATH (no SDK download, ever):
    - If Windows SDK makecat.exe + signtool.exe exist at the pinned SDK bin
      path, the existing build+sign flow runs unchanged (outputs into state).
    - Otherwise, if the package ships a prebuilt matching pair
      build\driver-work\pscam-running.{inf,cat} + pscam-driver-signing.cer,
      they are copied into state, the .cer is imported into LocalMachine\Root
      and TrustedPublisher by its actual thumbprint, and the hash-matched
      INF+catalog are staged (CatalogFile=pscam-running.cat) with the same
      device verification.
    - If neither is available, STEP FAIL with a clear message.
  Self-elevates once when standalone; from install-all.ps1 (-Elevated) it
  never prompts again. Logs go to %TEMP%\PSCamera-install, never the package.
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
  $logPath = Join-Path $logDir "install-driver-elevated.log"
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

# --- signing path detection (SDK if present; else prebuilt fallback) ---
$stateDir = "C:\ProgramData\PSCamera\state"
$work = Join-Path $stateDir "driver-work"
New-Item -ItemType Directory -Force -Path $work | Out-Null
$pkgWork = Join-Path $root "build\driver-work"  # READ-ONLY package source
$sdkBin = "C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64"
$makecat = Join-Path $sdkBin "makecat.exe"; $signtool = Join-Path $sdkBin "signtool.exe"
$haveSdk = (Test-Path $makecat) -and (Test-Path $signtool)
$prebuiltCat = Join-Path $work "pscam-running.cat"
$prebuiltCer = Join-Path $work "pscam-driver-signing.cer"
$prebuiltInf = Join-Path $work "pscam-running.inf"
$havePrebuilt = (Test-Path (Join-Path $pkgWork "pscam-running.cat")) -and
                (Test-Path (Join-Path $pkgWork "pscam-driver-signing.cer")) -and
                (Test-Path (Join-Path $pkgWork "pscam-running.inf"))
if (-not $haveSdk -and -not $havePrebuilt) {
  StepFail "no signing path: SDK makecat/signtool absent ($sdkBin) AND prebuilt catalog/cert/INF absent ($pkgWork). Ship build\driver-work\pscam-running.{inf,cat} + pscam-driver-signing.cer beside setup, or install the Windows SDK. This script never downloads an SDK."
  Write-Host "INSTALL_DRIVER_ABORTED_NO_SIGNING_PATH fail=1 (existing packages untouched)"
  exit 1
}
$usePrebuilt = -not $haveSdk
if ($usePrebuilt) {
  Write-Host "SIGNING PATH: prebuilt catalog fallback (SDK tools missing; no SDK download)."
  foreach ($f in @("pscam-running.inf","pscam-running.cat","pscam-driver-signing.cer")) {
    Copy-Item -Force (Join-Path $pkgWork $f) (Join-Path $work $f)
  }
} else { Write-Host "SIGNING PATH: Windows SDK makecat+signtool (existing flow unchanged; outputs in external state)." }

# --- 1. cert: exactly one by subject/thumbprint in each store ---
$subject = "CN=PSCamera Project Driver Signing"
$cert = $null
if ($usePrebuilt) {
  try {
    $cert = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($prebuiltCer)
    Write-Host "Loaded prebuilt cert thumbprint=$($cert.Thumbprint) subject=$($cert.Subject)"
  } catch { StepFail "cannot load prebuilt cert $prebuiltCer : $($_.Exception.Message)" }
  if ($cert) {
    foreach ($store in @("Root","TrustedPublisher")) {
      $has = @(Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq $cert.Thumbprint })
      if ($has.Count -eq 0) {
        Import-Certificate -FilePath $prebuiltCer -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        Write-Host "Imported prebuilt cert into LocalMachine\$store"
      } else { Write-Host "prebuilt cert already trusted in LocalMachine\$store" }
    }
  }
} else {
  $certsInMy = @(Get-ChildItem Cert:\LocalMachine\My -ErrorAction SilentlyContinue | Where-Object { $_.Subject -eq $subject })
  $cert = $certsInMy | Select-Object -First 1
  if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation "Cert:\LocalMachine\My" -KeyUsage DigitalSignature -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(20) -FriendlyName "PSCamera Project Driver Signing" -ErrorAction SilentlyContinue
    if (-not $cert) { StepFail "New-SelfSignedCertificate failed" }
  } else { Write-Host "Reusing cert $($cert.Thumbprint)" }
  if ($cert) {
    foreach ($c in $certsInMy) { if ($c.Thumbprint -ne $cert.Thumbprint) { Remove-Item "Cert:\LocalMachine\My\$($c.Thumbprint)" -Force -ErrorAction Continue; Write-Host "Removed duplicate cert $($c.Thumbprint) from My" } }
    $cerPath = Join-Path $work "pscam-driver-signing.cer"
    Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null
    foreach ($store in @("Root","TrustedPublisher")) {
      $dups = @(Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue | Where-Object { $_.Subject -eq $subject -and $_.Thumbprint -ne $cert.Thumbprint })
      foreach ($d in $dups) { Remove-Item "Cert:\LocalMachine\$store\$($d.Thumbprint)" -Force -ErrorAction Continue; Write-Host "Removed duplicate cert $($d.Thumbprint) from $store" }
      $has = Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq $cert.Thumbprint }
      if (-not $has) { Import-Certificate -FilePath $cerPath -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null; Write-Host "Imported cert into LocalMachine\$store" }
    }
  }
}

# --- 2. catalog: build+sign BEFORE any package deletion (SDK), or use prebuilt pair ---
if ($usePrebuilt) {
  Write-Host "Using prebuilt $prebuiltCat with $prebuiltInf (CatalogFile=pscam-running.cat, hash-matched pair staged from read-only package)."
} else {
  $infSrc = Join-Path $PSScriptRoot "inf\pscam-running.inf"
  Copy-Item -Force $infSrc (Join-Path $work "pscam-running.inf")
  $cdf = @"
[CatalogHeader]
Name=pscam-running.cat
PublicVersion=0x0000001
EncodingType=0x00010001
CATATTR1=0x10010001:OSAttr:2:6.0
CATATTR2=0x10010001:OSAttr:2:6.1
CATATTR3=0x10010001:OSAttr:2:6.2
CATATTR4=0x10010001:OSAttr:2:6.3
CATATTR5=0x10010001:OSAttr:2:10.0

[CatalogFiles]
<hash>pscam-running.inf=pscam-running.inf
"@
  Set-Content -Path (Join-Path $work "pscam-running.cdf") -Value $cdf -Encoding ascii
  Push-Location $work
  try {
    & $makecat -v pscam-running.cdf; if ($LASTEXITCODE -ne 0) { StepFail "makecat exit=$LASTEXITCODE" }
    & $signtool sign /sm /sha1 $cert.Thumbprint /fd sha256 pscam-running.cat; if ($LASTEXITCODE -ne 0) { StepFail "signtool exit=$LASTEXITCODE" }
  } finally { Pop-Location }
}
# GATE: signing/cert failures above abort HERE, before any deletion.
if ($fail -ne 0) {
  Write-Host "INSTALL_DRIVER_ABORTED_BEFORE_DELETE fail=$fail (existing packages untouched)"
  exit $fail
}
# --- 3. delete ALL existing pscam-running packages (only after sign OK) ---
$existing = Find-PscamPackages
Write-Host "Existing pscam-running packages: $($existing -join ', ')"
foreach ($oem in $existing) {
  & pnputil.exe /delete-driver $oem /uninstall /force
  if ($LASTEXITCODE -ne 0) { StepFail "pnputil delete-driver $oem exit=$LASTEXITCODE" }
  Start-Sleep -Seconds 2
}
$still = Find-PscamPackages
if ($still.Count -gt 0) { StepFail "packages remain after delete: $($still -join ', ')" }

if ($fail -eq 0) {
  & pnputil.exe /add-driver (Join-Path $work "pscam-running.inf") /install
  if ($LASTEXITCODE -ne 0) { StepFail "pnputil /add-driver exit=$LASTEXITCODE" }
}
Start-Sleep -Seconds 2
& pnputil.exe /scan-devices | Out-Null
$pkgs = Find-PscamPackages
Write-Host "Packages after install: $($pkgs -join ', ')"
if ($pkgs.Count -ne 1) { StepFail "expected exactly 1 pscam-running package, found $($pkgs.Count)" }
$oem = $pkgs | Select-Object -First 1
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
$svc = $null; $infPath = $null
if ($dev) {
  $svc = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
  $infPath = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName DEVPKEY_Device_DriverInfPath -ErrorAction SilentlyContinue).Data
  Write-Host "VERIFY MI_00: Status=$($dev.Status) Service=$svc DriverInfPath=$infPath"
  if ($svc -ne 'WINUSB') { StepFail "MI_00 service is '$svc', expected WINUSB" }
} else { Write-Host "MI_00 not present (camera in boot mode? loader cycle needed) - package staged regardless." }
$catSha = (Get-FileHash -Algorithm SHA256 (Join-Path $work "pscam-running.cat") -ErrorAction SilentlyContinue).Hash.ToLower()
$infSha = (Get-FileHash -Algorithm SHA256 (Join-Path $work "pscam-running.inf")).Hash.ToLower()
$record = @("oem=$oem", "thumbprint=$($cert.Thumbprint)", "subject=$subject", "cat_sha256=$catSha", "inf_sha256=$infSha") -join [Environment]::NewLine
$recordPath = Join-Path $stateDir "driver-install-record.txt"
Set-Content -Path $recordPath -Value $record -Encoding ascii
Write-Host "INSTALL_DRIVER_DONE fail=$fail oem=$oem service=$svc signing=$usePrebuilt record=$recordPath (package untouched)"
try { Stop-Transcript | Out-Null } catch { }
exit $fail