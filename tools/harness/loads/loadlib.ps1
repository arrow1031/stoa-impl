# loadlib.ps1 -- load selection / installation for the round harness.
#
# Why a separate file: the harness and its offline self-test must run the SAME code. Duplicating
# the copy+hash logic in two places is how 'the log says MATCH but the guest ran something else'
# happens (wr159-wr169 pulled no install line at all because the whole block was skipped).
#
# A 'load' is the guest-side script that the boot's write_boot.cmd runs as C:\stfs\wr_load.cmd.
# Convention:
#   loads\<name>.cmd   entry file, deployed as C:\stfs\wr_load.cmd
#   loads\<name>.<ext> companion (e.g. read1m.ps1), deployed next to it into C:\stfs\
#
# Dot-source this file, then use Resolve-Load / Get-LoadInfo / Install-Load.
$loadDir = $PSScriptRoot

function Resolve-Load([string]$Name) {
  if ([string]::IsNullOrWhiteSpace($Name)) { return $null }
  $cands = @(
    (Join-Path $loadDir ($Name + '.cmd')),
    (Join-Path $loadDir ('wr_load_' + $Name + '.cmd')),
    (Join-Path (Split-Path -Parent $loadDir) ('wr_load_' + $Name + '.cmd'))
  )
  foreach ($c in $cands) {
    if (Test-Path -LiteralPath $c) { return (Get-Item -LiteralPath $c) }
  }
  return $null
}

function Get-LoadInfo([string]$Name) {
  $src = Resolve-Load $Name
  if (-not $src) { return $null }
  return [pscustomobject]@{
    Name   = $Name
    Path   = $src.FullName
    Size   = $src.Length
    Sha256 = (Get-FileHash -LiteralPath $src.FullName -Algorithm SHA256).Hash.ToLower()
  }
}

function Get-LoadCompanions([string]$Name) {
  $src = Resolve-Load $Name
  if (-not $src) { return @() }
  return @(Get-ChildItem -LiteralPath $src.DirectoryName -File -ErrorAction SilentlyContinue |
           Where-Object { $_.BaseName -eq $src.BaseName -and $_.Extension -ne '.cmd' })
}

# Install-Load: copy the chosen load (and its companions) into the guest's C:\stfs and prove it
# by reading the hashes back. Returns $false if the load is missing or any hash differs.
function Install-Load([string]$Name, [string]$GuestStfsDir, [scriptblock]$Log) {
  $src = Resolve-Load $Name
  if (-not $src) {
    & $Log ('GATE-FAIL load=' + $Name + ' not found under ' + $loadDir + ' => refusing to install any load')
    return $false
  }
  $ok = $true
  $dst = Join-Path $GuestStfsDir 'wr_load.cmd'
  $want = (Get-FileHash -LiteralPath $src.FullName -Algorithm SHA256).Hash
  Copy-Item -LiteralPath $src.FullName -Destination $dst -Force
  $got = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
  & $Log ('  load name=' + $Name + ' src=' + $src.FullName + ' ' + $src.Length + ' B sha256=' + $want.ToLower() + ' installed=' + $(if ($got -eq $want) { 'MATCH' } else { 'MISMATCH' }))
  if ($got -ne $want) { $ok = $false }
  foreach ($sib in (Get-LoadCompanions $Name)) {
    $sibDst = Join-Path $GuestStfsDir $sib.Name
    $sibWant = (Get-FileHash -LiteralPath $sib.FullName -Algorithm SHA256).Hash
    Copy-Item -LiteralPath $sib.FullName -Destination $sibDst -Force
    $sibGot = (Get-FileHash -LiteralPath $sibDst -Algorithm SHA256).Hash
    & $Log ('  load-companion ' + $sib.Name + ' ' + $sib.Length + ' B sha256=' + $sibGot.ToLower() + ' ' + $(if ($sibGot -eq $sibWant) { 'MATCH' } else { 'MISMATCH' }))
    if ($sibGot -ne $sibWant) { $ok = $false }
  }
  return $ok
}
