# Builds m4rvm.dll with MSVC and installs the addon next to RetroVirtualMachine.exe.
#   .\build.ps1 -RvmDir G:\Amstrad -Rom G:\Amstrad\1984\roms\M4ROM.ROM
param(
  [string]$RvmDir = "G:\Amstrad",
  [string]$Rom = "G:\Amstrad\1984\roms\M4ROM.ROM",
  [switch]$NoInstall   # only build build\m4rvm.dll (used by setup\build-setup.ps1)
)
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$candidates = & $vswhere -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$vcvars = $candidates | ForEach-Object { Join-Path $_ "VC\Auxiliary\Build\vcvars64.bat" } |
  Where-Object { (Test-Path $_) -and (Test-Path (Join-Path (Split-Path $_) "vcvarsall.bat")) } | Select-Object -First 1
if (-not $vcvars) { throw "MSVC (C++ build tools) not found" }

$out = Join-Path $here "build"
New-Item -ItemType Directory -Force $out | Out-Null
$cmd = "`"$vcvars`" >nul 2>nul && cl /nologo /O2 /W3 /LD /MT `"$here\src\m4rvm.c`" /Fo`"$out\\`" /Fe`"$out\m4rvm.dll`" /link /NOLOGO"
cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw "build failed" }
if ($NoInstall) { Write-Host "Built $out\m4rvm.dll"; return }

Copy-Item "$here\lua" $RvmDir -Recurse -Force   # device module + wrapper machine classes
$dest = Join-Path $RvmDir "lua\rvm\machine\amstradcpc\devices\misc"
New-Item -ItemType Directory -Force (Join-Path $dest "m4") | Out-Null
Copy-Item "$out\m4rvm.dll" (Join-Path $dest "m4") -Force
if ($Rom -and (Test-Path $Rom)) { Copy-Item $Rom (Join-Path $dest "m4\M4ROM.ROM") -Force }
Write-Host "Installed to $dest"
