<#
.SYNOPSIS
  Downloads the official VB-CABLE Pack46 driver zip (VB-Audio) INTO EXTERNAL
  STATE (C:\ProgramData\PSCamera\state\vbcable-cache), never into the unzipped
  package. Verifies size + SHA-256. Vendor publishes no hash; pin below was
  recorded at first fetch (2026-12-11) and cross-checked against the size
  reported by independent projects. Fetch only - this script never installs.
#>
[CmdletBinding()]
param([string]$OutDir = "")
$ErrorActionPreference = "Stop"
if (-not $OutDir) { $OutDir = "C:\ProgramData\PSCamera\state\vbcable-cache" }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$Url = "https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack46.zip"
$ExpectedSize = 1324680
$ExpectedSha256 = "bc44e8974191a5a2427d6c979e2dab08dbb09925f3f435dfa2f0ba3e45b6eb90"
$dest = Join-Path $OutDir "VBCABLE_Driver_Pack46.zip"
if (-not (Test-Path $dest)) {
  Write-Host "Downloading $Url -> $dest (external state; package stays read-only)"
  Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $dest
}
$size = (Get-Item $dest).Length
$sha = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToLowerInvariant()
Write-Host "size=$size sha256=$sha"
if ($size -ne $ExpectedSize -or $sha -ne $ExpectedSha256) {
  Write-Error "VB-CABLE zip size/hash mismatch vs pin (size=$ExpectedSize sha256=$ExpectedSha256) - refusing to use it."
  exit 1
}
$manifest = @(
  "# VBCABLE_Driver_Pack46.zip (VB-Audio, fetch-at-install only; never bundled)",
  "# Source: $Url",
  "SHA256  $sha  VBCABLE_Driver_Pack46.zip",
  "SIZE    $size  VBCABLE_Driver_Pack46.zip"
) -join [Environment]::NewLine
Set-Content -Path (Join-Path $OutDir "SHA256SUMS") -Value $manifest -Encoding ascii
Write-Host "OK verified; SHA256SUMS written in $OutDir."