# Builds the DLL, then the installer: setup\Output\M4Board-RVM-Setup-<version>.exe
#   .\setup\build-setup.ps1 -Rom <M4ROM.ROM>   packs the ROM into the setup (as the release does)
#   .\setup\build-setup.ps1                    without the ROM: the setup asks for M4ROM.ROM when it runs
param(
  [string]$Rom,
  [string]$Iscc
)
$ErrorActionPreference = "Stop"
if ($Rom -and -not (Test-Path $Rom)) { throw "ROM not found: $Rom" }
& (Join-Path $PSScriptRoot "..\build.ps1") -NoInstall
if (-not $Iscc) {
  $Iscc = @("${env:ProgramFiles}\Inno Setup 7\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
            "${env:ProgramFiles}\Inno Setup 6\ISCC.exe", "${env:LOCALAPPDATA}\Programs\Inno Setup 6\ISCC.exe") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $Iscc) { throw "Inno Setup (ISCC.exe) not found" }
$defs = @()
if ($Rom) { $defs += "/DRom=$((Resolve-Path $Rom).Path)" }
& $Iscc /Q @defs (Join-Path $PSScriptRoot "M4Board.iss")
if ($LASTEXITCODE -ne 0) { throw "ISCC failed" }
Get-ChildItem (Join-Path $PSScriptRoot "Output\*.exe") | ForEach-Object { Write-Host "Built $($_.FullName)" }
