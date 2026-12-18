<#
.SYNOPSIS
  Builds the PSCamera virtual-camera media source DLL and publisher host
  with the installed MSVC toolchain into build/ (gitignored).
#>
[CmdletBinding()]
param()
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { Write-Error "vswhere.exe not found."; exit 1 }
$vsPath = & $vswhere -latest -products * -property installationPath
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { Write-Error "vcvars64.bat not found under $vsPath"; exit 1 }
$objDir = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null
$libs = "mf.lib mfplat.lib mfreadwrite.lib mfsensorgroup.lib mfuuid.lib ole32.lib advapi32.lib uuid.lib"
$dllSrc = Join-Path $root "src\virtual-camera\mediasource.cpp"
$defFile = Join-Path $root "src\virtual-camera\pscam-mediasource.def"
$hostSrc = Join-Path $root "src\virtual-camera\publisher_main.cpp"
$dllExe = Join-Path $objDir "pscam-mediasource.dll"
$hostExe = Join-Path $objDir "pscam-publisher-test.exe"
$cmd1 = "`"$vcvars`" >nul && cl /nologo /std:c++17 /EHsc /W3 /O2 /arch:AVX2 /LD `"$dllSrc`" /Fe:`"$dllExe`" /Fo:`"$objDir\mediasource.obj`" `"$defFile`" $libs"
& cmd.exe /c $cmd1
if ($LASTEXITCODE -ne 0) { Write-Error "mediasource cl failed exit $LASTEXITCODE"; exit $LASTEXITCODE }
$cmd2 = "`"$vcvars`" >nul && cl /nologo /std:c++17 /EHsc /W3 /O2 /arch:AVX2 `"$hostSrc`" /Fe:`"$hostExe`" /Fo:`"$objDir\publisher_main.obj`" $libs"
& cmd.exe /c $cmd2
if ($LASTEXITCODE -ne 0) { Write-Error "publisher cl failed exit $LASTEXITCODE"; exit $LASTEXITCODE }
Write-Host "Built $dllExe"
Write-Host "Built $hostExe"
Get-Item $dllExe, $hostExe | Select-Object Name,Length