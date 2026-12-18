<#
.SYNOPSIS
  Downloads the official libusb 1.0.30 Windows binaries archive, verifies its
  SHA-256, extracts it under third_party/libusb/, and stages ONE x64
  libusb-1.0.dll at third_party/libusb/libusb-1.0.dll (gitignored).
  The DLL is loaded by explicit path by the firmware loader; it is never
  copied to System32 or any system location.
.DESCRIPTION
  Archive URL: https://github.com/libusb/libusb/releases/download/v1.0.30/libusb-1.0.30.7z
  Archive SHA-256 (upstream expanded_assets listing):
    7fb1dfec805b97983763d7d0ae244320da12add1003d4249c96cc4d586398c79
  Extraction uses Windows tar.exe (libarchive) which can read .7z.
#>
[CmdletBinding()]
param()
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dir = Join-Path $root "third_party/libusb"
$archiveDir = Join-Path $dir "archive"
$extractDir = Join-Path $dir "_extract"
New-Item -ItemType Directory -Force -Path $archiveDir, $extractDir | Out-Null
$Url = "https://github.com/libusb/libusb/releases/download/v1.0.30/libusb-1.0.30.7z"
$ExpectedSha256 = "7fb1dfec805b97983763d7d0ae244320da12add1003d4249c96cc4d586398c79"
$archive = Join-Path $archiveDir "libusb-1.0.30.7z"
if (-not (Test-Path $archive)) {
  Write-Host "Downloading $Url"
  Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $archive
}
$sha256 = (Get-FileHash -Algorithm SHA256 $archive).Hash.ToLowerInvariant()
Write-Host "archive sha256=$sha256 size=$((Get-Item $archive).Length)"
if ($sha256 -ne $ExpectedSha256) { Write-Error "libusb archive SHA-256 mismatch - refusing to extract."; exit 1 }
& tar.exe -xf $archive -C $extractDir
if ($LASTEXITCODE -ne 0) { Write-Error "tar.exe failed to extract archive (exit $LASTEXITCODE)"; exit 1 }
$candidates = Get-ChildItem -Recurse -Filter "libusb-1.0.dll" -Path $extractDir |
  Where-Object { $_.FullName -like "*\MS64\dll\libusb-1.0.dll" -and $_.FullName -notlike "*hotplug*" }
if (-not $candidates) { Write-Error "No x64 (MS64) libusb-1.0.dll found in extracted archive."; exit 1 }
$preferred = $candidates | Where-Object { $_.FullName -like "*VS2022\MS64*" } | Select-Object -First 1
if (-not $preferred) { $preferred = $candidates | Where-Object { $_.FullName -like "*VS2025\MS64*" } | Select-Object -First 1 }
if (-not $preferred) { $preferred = $candidates | Select-Object -First 1 }
$dest = Join-Path $dir "libusb-1.0.dll"
Copy-Item -Force $preferred.FullName $dest
$dllSha = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToLowerInvariant()
$relSrc = $preferred.FullName.Substring($extractDir.Length).TrimStart([char]92)
Write-Host "staged: $relSrc -> $dest sha256=$dllSha"
$manifest = @(
  "# libusb 1.0.30 (Windows) - see docs/third-party.md in the source repository / THIRD_PARTY_NOTICES.md in the release package",
  "# Archive: $Url",
  "# Archive SHA256  $ExpectedSha256  libusb-1.0.30.7z",
  "# DLL SHA256      $dllSha  libusb-1.0.dll",
  "# DLL source in archive: $relSrc"
) -join [Environment]::NewLine
Set-Content -Path (Join-Path $dir "SHA256SUMS") -Value $manifest -Encoding ascii
Write-Host "OK: SHA256SUMS written."
