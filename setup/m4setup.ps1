# Helper run by the M4 Board setup. Edits Retro Virtual Machine's machine list and machine files.
#
#   register   -MachineDir <folder>   Creates "Amstrad CPC 6128 M4.rvm" there and adds it to RVM's
#                                     machine list, unless RVM already lists a machine with an M4.
#                                     RVM loads the addon at startup only through such a machine, so
#                                     this is what makes "Expansions > M4 Board" show in its menu.
#   unregister                        Before the addon files are removed: removes the machine that
#                                     "register" created from the list (its SD folder is kept), and
#                                     turns every other machine with an M4 back into a stock CPC,
#                                     so RVM can still open it without the addon.
#
# RVM rewrites machines.lson when it exits, so RVM must be closed while this runs.
param(
  [Parameter(Mandatory)][ValidateSet('register', 'unregister')][string]$Action,
  [string]$MachineDir,
  [string]$AddonDir,
  [string]$ConfigDir
)
$ErrorActionPreference = 'Stop'
# (Windows PowerShell 5.1 has no script path inside the param block)
if (-not $AddonDir) { $AddonDir = Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $ConfigDir) { $ConfigDir = Join-Path $env:APPDATA 'Retro Virtual Machine v2.x' }
$utf8 = New-Object System.Text.UTF8Encoding($false)
$listFile = Join-Path $ConfigDir 'machines.lson'
$marker = Join-Path $AddonDir 'setup-machine.txt'   # the machine "register" created

function Read-List {
  if (-not (Test-Path $listFile)) { return @() }
  $text = [IO.File]::ReadAllText($listFile)
  $paths = @()
  foreach ($m in [regex]::Matches($text, "'((?:\\.|[^'\\])*)'")) {
    $paths += ($m.Groups[1].Value -replace '\\(.)', '$1')
  }
  return $paths
}

function Write-List([string[]]$paths) {
  New-Item -ItemType Directory -Force $ConfigDir | Out-Null
  $items = $paths | ForEach-Object { "  '" + ($_ -replace '\\', '\\' -replace "'", "\'") + "'" }
  $body = if ($items) { "{`n" + ($items -join ",`n") + "`n}" } else { "{`n`n}" }
  [IO.File]::WriteAllText($listFile, $body, $utf8)
}

function Test-M4Machine([string]$path) {
  (Test-Path -LiteralPath $path) -and ((Get-Content -LiteralPath $path -Raw) -match "\.amstradcpc\.(m4\.|devices\.misc\.m4')")
}

function Lson([string]$s) { "'" + ($s -replace '\\', '\\' -replace "'", "\'") + "'" }

# Remove the M4 device and the wrapper class from one machine file (keeps a .m4bak copy)
function Remove-M4FromMachine([string]$path) {
  $lines = [Collections.Generic.List[string]](Get-Content -LiteralPath $path)
  $changed = $false
  while ($true) {
    $i = -1
    for ($k = 0; $k -lt $lines.Count; $k++) {
      if ($lines[$k] -match "^\s*class : 'rvm\.machine\.amstradcpc\.devices\.misc\.m4',?\s*$") { $i = $k; break }
    }
    if ($i -lt 0) { break }
    $indent = ($lines[$i] -replace '^(\s*).*$', '$1').Length - 2
    $pad = ' ' * [Math]::Max($indent, 0)
    $start = $i; while ($start -gt 0 -and $lines[$start] -ne "$pad{") { $start-- }
    $end = $i; while ($end -lt $lines.Count - 1 -and $lines[$end] -notmatch "^$pad\},?\s*$") { $end++ }
    if ($lines[$start] -ne "$pad{" -or $lines[$end] -notmatch "^$pad\},?\s*$") { throw "Unexpected layout in $path" }
    $hadComma = $lines[$end].TrimEnd().EndsWith(',')
    $lines.RemoveRange($start, $end - $start + 1)
    # the entry before the removed one may now be the last: drop its comma
    if (-not $hadComma -and $start -gt 0 -and $lines[$start - 1] -eq "$pad},") { $lines[$start - 1] = "$pad}" }
    $changed = $true
  }
  for ($k = 0; $k -lt $lines.Count; $k++) {
    if ($lines[$k] -match "'rvm\.machine\.amstradcpc\.m4\.") {
      $lines[$k] = $lines[$k] -replace "'rvm\.machine\.amstradcpc\.m4\.", "'rvm.machine.amstradcpc."
      $changed = $true
    }
  }
  if ($changed) {
    Copy-Item -LiteralPath $path -Destination "$path.m4bak" -Force
    [IO.File]::WriteAllText($path, ($lines -join "`r`n") + "`r`n", $utf8)
    Write-Output "Removed the M4 from $path (copy kept as $path.m4bak)"
  }
}

switch ($Action) {
  'register' {
    if (-not $MachineDir) { throw '-MachineDir is required' }
    $paths = Read-List
    $existing = $paths | Where-Object { Test-M4Machine $_ } | Select-Object -First 1
    if ($existing) { Write-Output "RVM already has a machine with an M4: $existing"; return }
    New-Item -ItemType Directory -Force $MachineDir | Out-Null
    $sd = Join-Path $MachineDir 'sd'
    New-Item -ItemType Directory -Force $sd | Out-Null
    $machine = Join-Path $MachineDir 'Amstrad CPC 6128 M4.rvm'
    if (-not (Test-Path -LiteralPath $machine)) {
      $rvm = @(
        '{',
        "  class : 'rvm.machine.amstradcpc.m4.cpc6128',",
        '  devices : {',
        '    {',
        "      class : 'rvm.machine.amstradcpc.devices.misc.m4',",
        "      sd : $(Lson $sd),",
        '      wifi : true,',
        "      netName : 'CPC6128'",
        '    }',
        '  }',
        '}')
      [IO.File]::WriteAllText($machine, ($rvm -join "`r`n") + "`r`n", $utf8)
    }
    if ($paths -notcontains $machine) { Write-List (@($paths) + $machine) }
    [IO.File]::WriteAllText($marker, $machine, $utf8)
    Write-Output "Added $machine to RVM's machine list"
  }
  'unregister' {
    $created = if (Test-Path $marker) { ([IO.File]::ReadAllText($marker)).Trim() } else { '' }
    $paths = Read-List
    $keep = @()
    foreach ($p in $paths) {
      if ($created -and $p -eq $created) {
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
        Write-Output "Removed $p from RVM's machine list"
        continue
      }
      if (Test-M4Machine $p) { Remove-M4FromMachine $p }
      $keep += $p
    }
    if ($keep.Count -ne $paths.Count) { Write-List $keep }
    if (Test-Path $marker) { Remove-Item $marker -Force }
  }
}
