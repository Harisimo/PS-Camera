<#
.SYNOPSIS
  Builds src/pscam-app/pscam-app.cpp into build/pscam-app.exe (gitignored),
  locates the project-vendored libusb 1.0.30 headers/lib under
  third_party/libusb/_extract, verifies the staged DLL SHA-256 against the
  hash pin, and copies libusb-1.0.dll next to the exe (explicit sidecar,
  never System32). Rebuild the media source too for a consistent set.
#>
[CmdletBinding()]
param()
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -property installationPath
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$objDir = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null
$extract = Join-Path $root "third_party\libusb\_extract"
$libusbInc = Get-ChildItem -Recurse -Filter "libusb.h" -Path $extract -ErrorAction SilentlyContinue | Where-Object { $_.DirectoryName -like "*include*" } | Select-Object -First 1
if (-not $libusbInc) { Write-Error "libusb.h not found under $extract (run scripts/fetch-libusb.ps1)"; exit 1 }
$incDir = $libusbInc.Directory.FullName
$libFile = Get-ChildItem -Recurse -Filter "libusb-1.0.lib" -Path $extract -ErrorAction SilentlyContinue | Where-Object { $_.FullName -like "*VS2022*MS64*" } | Select-Object -First 1
if (-not $libFile) { Write-Error "libusb-1.0.lib (VS2022 MS64) not found under $extract"; exit 1 }
$dllSrc = Join-Path $root "third_party\libusb\libusb-1.0.dll"
$expectedDllSha = "7cbf37e76dae9c840c7e8dbf7348ee8897dcc86c8ba45e46ada60b89411569f7"
if (Test-Path $dllSrc) {
  $h = (Get-FileHash -Algorithm SHA256 $dllSrc).Hash.ToLowerInvariant()
  Write-Host "libusb dll sha256=$h"
  if ($h -ne $expectedDllSha) { Write-Error "libusb DLL hash mismatch vs the hash pin - refusing to bundle."; exit 1 }
  Copy-Item -Force $dllSrc (Join-Path $objDir "libusb-1.0.dll")
} else { Write-Warning "staged libusb-1.0.dll not found at $dllSrc (run scripts/fetch-libusb.ps1)" }

# --- App icon (build-time generated, no binary asset in repo) ---
# Draws the same camera glyph as the runtime tray icon (32x32 design
# coords scaled per size): blue rounded body, viewfinder nub, lens.
Add-Type -AssemblyName System.Drawing
function Draw-CameraGlyph([System.Drawing.Graphics]$g, [float]$s) {
  # Solid slate rounded-square background (opaque, contrasts light+dark
  # search UI) with the tray glyph geometry (32x32 design coords from
  # CreateTrayIcon in pscam-app.cpp) redrawn light-on-dark inside it.
  $bg = [System.Drawing.Color]::FromArgb(255,23,52,84)
  $body = [System.Drawing.Color]::FromArgb(255,234,242,250)
  $dark = [System.Drawing.Color]::FromArgb(255,23,52,84)
  $bgPath = New-Object System.Drawing.Drawing2D.GraphicsPath
  $bx=1*$s; $by=1*$s; $bw=30*$s; $bh=30*$s; $bd=7*$s
  $bgPath.AddArc($bx,$by,$bd,$bd,180,90); $bgPath.AddArc($bx+$bw-$bd,$by,$bd,$bd,270,90)
  $bgPath.AddArc($bx+$bw-$bd,$by+$bh-$bd,$bd,$bd,0,90); $bgPath.AddArc($bx,$by+$bh-$bd,$bd,$bd,90,90); $bgPath.CloseFigure()
  $g.FillPath((New-Object System.Drawing.SolidBrush($bg)), $bgPath)
  $path = New-Object System.Drawing.Drawing2D.GraphicsPath
  $x=3*$s; $y=9*$s; $w=26*$s; $h=17*$s; $d=5*$s
  $path.AddArc($x,$y,$d,$d,180,90); $path.AddArc($x+$w-$d,$y,$d,$d,270,90)
  $path.AddArc($x+$w-$d,$y+$h-$d,$d,$d,0,90); $path.AddArc($x,$y+$h-$d,$d,$d,90,90); $path.CloseFigure()
  $g.FillPath((New-Object System.Drawing.SolidBrush($body)), $path)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush($body)), (8*$s),(5*$s),(7*$s),(5*$s))
  $g.FillEllipse((New-Object System.Drawing.SolidBrush($dark)), (11*$s),(12*$s),(10*$s),(10*$s))
  $g.FillEllipse((New-Object System.Drawing.SolidBrush($body)), (13*$s),(14*$s),(6*$s),(6*$s))
}
function Get-IconImageBytes([int]$size) {
  $bmp = New-Object System.Drawing.Bitmap($size,$size,[System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.Clear([System.Drawing.Color]::Transparent)
  Draw-CameraGlyph $g ([float]$size/32.0)
  $g.Dispose()
  if ($size -ge 256) {
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms,[System.Drawing.Imaging.ImageFormat]::Png)
    $bytes = $ms.ToArray(); $ms.Dispose(); $bmp.Dispose()
    return ,$bytes
  }
  $rect = New-Object System.Drawing.Rectangle(0,0,$size,$size)
  $data = $bmp.LockBits($rect,[System.Drawing.Imaging.ImageLockMode]::ReadOnly,[System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $stride = $data.Stride
  $raw = New-Object byte[] ($stride*$size)
  [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0,$raw,0,$raw.Length)
  $bmp.UnlockBits($data); $bmp.Dispose()
  $xor = New-Object System.Collections.Generic.List[byte]
  for ($r=$size-1; $r -ge 0; $r--) { $off=$r*$stride; $xor.AddRange([byte[]]($raw[$off..($off+$size*4-1)])) }
  $maskRowBytes = [int](([Math]::Ceiling($size/32.0))*4)
  $mask = New-Object byte[] ($maskRowBytes*$size)
  $hdr = New-Object byte[] 40
  [BitConverter]::GetBytes(40).CopyTo($hdr,0)
  [BitConverter]::GetBytes($size).CopyTo($hdr,4)
  [BitConverter]::GetBytes($size*2).CopyTo($hdr,8)
  [BitConverter]::GetBytes([int16]1).CopyTo($hdr,12)
  [BitConverter]::GetBytes([int16]32).CopyTo($hdr,14)
  [BitConverter]::GetBytes($xor.Count+$mask.Length).CopyTo($hdr,20)
  $all = New-Object System.Collections.Generic.List[byte]
  $all.AddRange($hdr); $all.AddRange($xor); $all.AddRange($mask)
  return ,$all.ToArray()
}
$sizes = @(16,24,32,48,256)
$images = @{}
foreach ($sz in $sizes) { $images[$sz] = Get-IconImageBytes $sz }
$icoPath = Join-Path $objDir "pscam-app.ico"
$fs = [System.IO.File]::Create($icoPath)
$bw = New-Object System.IO.BinaryWriter($fs)
$bw.Write([int16]0); $bw.Write([int16]1); $bw.Write([int16]$sizes.Count)
$offset = 6 + 16*$sizes.Count
foreach ($sz in $sizes) {
  $img = $images[$sz]
  if ($sz -ge 256) { $bw.Write([byte]0); $bw.Write([byte]0) } else { $bw.Write([byte]$sz); $bw.Write([byte]$sz) }
  $bw.Write([byte]0); $bw.Write([byte]0)
  $bw.Write([int16]1); $bw.Write([int16]32); $bw.Write([int32]$img.Length); $bw.Write([int32]$offset)
  $offset += $img.Length
}
foreach ($sz in $sizes) { $bw.Write($images[$sz]) }
$bw.Flush(); $bw.Close(); $fs.Close()
Write-Host "generated icon $icoPath ($((Get-Item $icoPath).Length) bytes, sizes $($sizes -join ','))"
# --- Compile resources (icon + VERSIONINFO) ---
$rcExe = Get-ChildItem -Recurse -Filter "rc.exe" -Path "C:\Program Files (x86)\Windows Kits\10\bin" -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\x64\\rc\.exe$' } | Select-Object -First 1
if (-not $rcExe) { Write-Error "rc.exe not found under Windows Kits bin"; exit 1 }
$resFile = Join-Path $objDir "app.res"
$rcSrc = Join-Path $root "src\pscam-app\app.rc"
$kitsRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $rcExe.FullName)))
$inclVer = Get-ChildItem (Join-Path $kitsRoot "Include") -Directory | Sort-Object Name -Descending | Select-Object -First 1
$rcArgs = @('/nologo')
foreach ($sub in 'um','shared','ucrt') { $p = Join-Path $inclVer.FullName $sub; if (Test-Path $p) { $rcArgs += '/I' + $p } }
$rcArgs += @('/fo', $resFile, $rcSrc)
Push-Location $root
& $rcExe.FullName $rcArgs
$rcExit = $LASTEXITCODE
Pop-Location
if ($rcExit -ne 0) { Write-Error "rc.exe failed exit $rcExit"; exit $rcExit }
Write-Host "compiled resources $resFile"

$src = Join-Path $root "src\pscam-app\pscam-app.cpp"
$exe = Join-Path $objDir "pscam-app.exe"
$vcInc = Join-Path $root "src\virtual-camera"
$libs = "mf.lib mfplat.lib mfreadwrite.lib mfsensorgroup.lib mfuuid.lib ole32.lib uuid.lib bcrypt.lib mmdevapi.lib advapi32.lib winusb.lib setupapi.lib cfgmgr32.lib user32.lib shell32.lib gdi32.lib"
$cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /EHsc /W3 /O2 /arch:AVX2 /I`"$incDir`" /I`"$vcInc`" `"$src`" `"$resFile`" /Fe:`"$exe`" /Fo:`"$objDir\pscam-app.obj`" `"$($libFile.FullName)`" $libs /link /SUBSYSTEM:WINDOWS"
& cmd.exe /c $cmd
if ($LASTEXITCODE -ne 0) { Write-Error "pscam-app cl failed exit $LASTEXITCODE"; exit $LASTEXITCODE }
Write-Host "Built $exe"
Get-Item $exe | Select-Object Name,Length
if (Test-Path (Join-Path $objDir "libusb-1.0.dll")) { Get-Item (Join-Path $objDir "libusb-1.0.dll") | Select-Object Name,Length }