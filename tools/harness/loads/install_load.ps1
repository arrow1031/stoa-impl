# install_load.ps1 -- put a chosen load into the base image WITHOUT running a VM.
#
# Why: round_once.ps1 only deploys the load inside its install block, which is skipped whenever
# the round runs with -NoMount (most rounds lately). Without this, '-Load read1m' would silently
# do nothing and the guest would keep running whatever load was baked in earlier.
#
# Usage:
#   pwsh -File F:\Workspace\_t1tmp\loads\install_load.ps1 -Load read1m
#   pwsh -File ... -Load v17            (restore the default load)
#
# Safety: refuses to touch the image while qemu/qemu-img is running (the base image is the
# running VM's backing file). -Force overrides, and you should not need it.
param(
  [string]$Base = 'F:\Workspace\vm\win11\win11-baked.vhdx',
  [string]$Load = 'read1m',
  [string]$RootProbe = 'Windows\System32\config\SYSTEM',
  [switch]$Force
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'loadlib.ps1')

$src = Resolve-Load $Load
if (-not $src) { Write-Host ('GATE-FAIL load=' + $Load + ' not found under ' + $loadDir); exit 2 }
if (-not (Test-Path -LiteralPath $Base)) { Write-Host ('GATE-FAIL image missing: ' + $Base); exit 2 }
if (-not $Force) {
  $q = @(Get-Process qemu-system-x86_64, qemu-img -ErrorAction SilentlyContinue)
  if ($q.Count -gt 0) { Write-Host ('GATE-FAIL qemu running (pid ' + (($q | ForEach-Object { $_.Id }) -join ',') + '); the base image is its backing file. Stop it first or pass -Force.'); exit 3 }
}
Write-Host ('load=' + $Load + ' src=' + $src.FullName + ' ' + $src.Length + ' B sha256=' + (Get-FileHash -LiteralPath $src.FullName -Algorithm SHA256).Hash.ToLower())

$mounted = $false
try {
  & fsutil.exe sparse setflag $Base 0 2>$null | Out-Null
  $null = Mount-DiskImage -ImagePath $Base -Access ReadWrite -PassThru -ErrorAction Stop
  $mounted = $true
  Start-Sleep -Seconds 3
  $di = Get-DiskImage -ImagePath $Base
  $root = $null
  foreach ($p in (Get-Partition -DiskNumber $di.Number)) {
    foreach ($ap in $p.AccessPaths) {
      if (-not $ap) { continue }
      if ([string]::IsNullOrWhiteSpace($RootProbe)) { $root = $ap; break }
      if (Test-Path -LiteralPath (Join-Path $ap $RootProbe)) { $root = $ap; break }
    }
    if ($root) { break }
  }
  if (-not $root) { Write-Host 'GATE-FAIL no volume matched RootProbe'; exit 4 }
  Write-Host ('root=' + $root)
  $stfs = Join-Path $root 'stfs'
  New-Item -ItemType Directory -Force -Path $stfs | Out-Null
  $ok = Install-Load $Load $stfs { param($m) Write-Host $m }
  $stale = Join-Path $stfs 'wr_load.log'
  if (Test-Path -LiteralPath $stale) { Remove-Item -LiteralPath $stale -Force; Write-Host '  wr_load.log cleared (the boot starts with a clean log)' }
  if ($ok) { Write-Host 'INSTALL-LOAD OK'; exit 0 } else { Write-Host 'INSTALL-LOAD MISMATCH'; exit 5 }
} catch {
  Write-Host ('INSTALL-LOAD ERR ' + $_.Exception.Message)
  exit 6
} finally {
  if ($mounted) { Dismount-DiskImage -ImagePath $Base -ErrorAction SilentlyContinue | Out-Null }
  Write-Host ('attached=' + (Get-DiskImage -ImagePath $Base -ErrorAction SilentlyContinue).Attached)
}
