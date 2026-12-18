<#
.SYNOPSIS
  Obtains the hash-pinned OV580 firmware blob at INSTALL TIME (never bundled).
.DESCRIPTION
  The Sony/OV580 blob is NOT included in this package or the source repository.
  This script first accepts a verified offline side-load copy, then tries the
  primary community source and a mirror. Every candidate is verified against
  fixed size + SHA-256 + SHA-1 + MD5 pins before it is kept. The verified blob
  and a SHA256SUMS manifest are written to -OutDir (installer uses
  C:\ProgramData\PSCamera\app\firmware). With no -OutDir the verified blob\n  and SHA256SUMS go to C:\ProgramData\PSCamera\state\firmware (EXTERNAL\n  STATE, never the package); dev builds needing a repo-local blob must pass\n  -OutDir third_party\firmware explicitly.

  Primary: https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin
  Mirror:  https://raw.githubusercontent.com/Hackinside/PS4-CAMERA-DRIVERS/master/firmware.bin
  Offline side-load (either is accepted, both verified with the same pins):
    <package root>\firmware.bin                       (drop beside Install.bat)
    <root>\third_party\firmware\ov580-firmware.bin   (repo/payload layout)
  Pins: 68,032 bytes; SHA-256 09513d1068b9b5e23b09e03bca5640ed4d01830b034b9802395006b14a927b01;
        SHA-1 8b8a6621d358f6782c2e3b31aac2cdfb25102c00; MD5 24afe3c941dc599aafd23ac5170a4d14.
  Exit 0 = verified blob written; 2 = all sources failed (caller warns + continues).
#>
[CmdletBinding()]
param([string]$OutDir = "", [string]$SideLoadPath = "")
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $OutDir) { $OutDir = "C:\ProgramData\PSCamera\state\firmware" }
$Urls = @(
  "https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin",
  "https://raw.githubusercontent.com/Hackinside/PS4-CAMERA-DRIVERS/master/firmware.bin"
)
$ExpectedSize = 68032
$ExpectedSha256 = "09513d1068b9b5e23b09e03bca5640ed4d01830b034b9802395006b14a927b01"
$ExpectedSha1 = "8b8a6621d358f6782c2e3b31aac2cdfb25102c00"
$ExpectedMd5 = "24afe3c941dc599aafd23ac5170a4d14"
$dest = Join-Path $OutDir "ov580-firmware.bin"

function Test-FirmwareBlob([string]$path) {
  try {
    if (-not (Test-Path $path)) { return $false }
    $size = (Get-Item $path).Length
    $sha1 = (Get-FileHash -Algorithm SHA1 $path).Hash.ToLowerInvariant()
    $md5 = (Get-FileHash -Algorithm MD5 $path).Hash.ToLowerInvariant()
    $sha256 = (Get-FileHash -Algorithm SHA256 $path).Hash.ToLowerInvariant()
    Write-Host ("checked {0} : size={1} sha256={2} sha1={3} md5={4}" -f $path,$size,$sha256,$sha1,$md5)
    if ($size -ne $ExpectedSize -or $sha1 -ne $ExpectedSha1 -or $md5 -ne $ExpectedMd5 -or $sha256 -ne $ExpectedSha256) {
      Write-Host ("  REJECTED hash/size mismatch: expected size={0} sha256={1} sha1={2} md5={3}" -f $ExpectedSize,$ExpectedSha256,$ExpectedSha1,$ExpectedMd5)
      return $false
    }
    return $true
  } catch { Write-Host "  REJECTED (hash check error): $($_.Exception.Message)"; return $false }
}
function Write-FirmwareManifest([string]$path, [string]$source) {
  $sha1 = (Get-FileHash -Algorithm SHA1 $path).Hash.ToLowerInvariant()
  $md5 = (Get-FileHash -Algorithm MD5 $path).Hash.ToLowerInvariant()
  $sha256 = (Get-FileHash -Algorithm SHA256 $path).Hash.ToLowerInvariant()
  $manifest = @(
    "# ov580-firmware.bin - fetched at install time, NOT bundled (see THIRD_PARTY_NOTICES.md)",
    "# Source: $source",
    "SHA256  $sha256  ov580-firmware.bin",
    "SHA1    $sha1  ov580-firmware.bin",
    "MD5     $md5  ov580-firmware.bin",
    "SIZE    68032  ov580-firmware.bin"
  ) -join [Environment]::NewLine
  Set-Content -Path (Join-Path $OutDir "SHA256SUMS") -Value $manifest -Encoding ascii
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$sideLoadCandidates = @()
if ($SideLoadPath) { $sideLoadCandidates += $SideLoadPath }
$sideLoadCandidates += @(
  (Join-Path $root "firmware.bin"),
  (Join-Path $root "third_party\firmware\ov580-firmware.bin")
)
$sideLoadCandidates = @($sideLoadCandidates | Select-Object -Unique)

# 1) Offline side-load first (no network needed).
foreach ($sl in $sideLoadCandidates) {
  if (-not (Test-Path $sl)) { continue }
  if (Test-FirmwareBlob $sl) {
    try {
      $slFull = (Resolve-Path -LiteralPath $sl).ProviderPath
      $destFull = [IO.Path]::GetFullPath($dest)
      if ([string]::Equals($slFull, $destFull, [StringComparison]::OrdinalIgnoreCase)) {
        Write-FirmwareManifest $dest "verified blob already in place: $sl"
        Write-Host "OK: verified offline blob already at destination $dest (no copy needed)"
        exit 0
      }
      Copy-Item -Force $sl $dest
      if (Test-FirmwareBlob $dest) {
        Write-FirmwareManifest $dest "offline side-load: $sl"
        Write-Host "OK: verified offline side-load $sl copied to $dest"
        exit 0
      }
    } catch { Write-Host "  side-load copy failed: $($_.Exception.Message)" }
  }
}
Write-Host ("No verified offline side-load found (checked: {0})." -f ($sideLoadCandidates -join ', '))

# 2) Network: primary then mirror. Hash pins decide, not the URL.
foreach ($url in $Urls) {
  $tmpDir = Join-Path $OutDir ".download-temp"
  $tmp = Join-Path $tmpDir ("fw-" + [guid]::NewGuid().ToString("N") + ".bin")
  try {
    New-Item -ItemType Directory -Force -Path $tmpDir | Out-Null
    Write-Host "Fetching $url"
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $tmp -TimeoutSec 60 -ErrorAction Stop
    if (Test-FirmwareBlob $tmp) {
      Move-Item -Force $tmp $dest
      Write-FirmwareManifest $dest $url
      Write-Host "OK: fetched+verified $url -> $dest"
      exit 0
    }
  } catch { Write-Host "  FETCH FAILED for $url : $($_.Exception.Message)" }
  finally { if (Test-Path $tmp) { Remove-Item -Force $tmp -ErrorAction SilentlyContinue } }
}

# 3) Loud failure; caller continues with app/video/mic install.
Write-Host "FIRMWARE_FETCH_FAILED: no verified ov580-firmware.bin could be obtained."
Write-Host ("  URLs tried: {0}" -f ($Urls -join ' | '))
Write-Host ("  Side-load paths checked: {0}" -f ($sideLoadCandidates -join ' | '))
Write-Host ("  Required pins: size={0} sha256={1} sha1={2} md5={3}" -f $ExpectedSize,$ExpectedSha256,$ExpectedSha1,$ExpectedMd5)
Write-Host "  RETRY: put a verified firmware.bin beside Install.bat (or in third_party\firmware\ov580-firmware.bin) and re-run Install.bat."
Write-Host "  Install continues: app/video/mic are installed; the engine logs a firmware-not-found warning until the blob is present."
exit 2
