# selftest.ps1 -- offline self-check for the load harness (no VM, no image mount).
#
# Run:  pwsh -File F:\Workspace\_t1tmp\loads\selftest.ps1
#   or: powershell -File ... (must pass under 5.1 too, the guest has no pwsh)
#
# What it proves, without starting QEMU:
#   1. load resolution (v17 default, read1m, and a missing name)
#   2. Install-Load copies entry + companion into a guest-shaped C:\stfs and the hashes MATCH
#   3. read1m.ps1 writes a 1 MiB pattern, reads it back, and reports the sha256 that an
#      independent implementation (python) computes for the same pattern
#   4. a failed volume dismount is never reported as a cold read (rc=6, cold_ok=0)
#
# Exit 0 = all checks passed, 1 = at least one failed.
$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
. (Join-Path $here 'loadlib.ps1')

$script:fail = 0
function Check([string]$name, [bool]$ok, [string]$detail) {
  if ($ok) { 'PASS  ' + $name + '  ' + $detail }
  else { $script:fail++; 'FAIL  ' + $name + '  ' + $detail }
}

$tmpRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('stfs-selftest-' + [System.Guid]::NewGuid().ToString('N').Substring(0,8))
New-Item -ItemType Directory -Force -Path $tmpRoot | Out-Null
$ps51 = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'

try {
  '== 1. resolve =='
  $v17 = Resolve-Load 'v17'
  Check 'resolve v17' ($null -ne $v17) $(if ($v17) { $v17.FullName + ' ' + $v17.Length + ' B sha256=' + (Get-FileHash -LiteralPath $v17.FullName -Algorithm SHA256).Hash.ToLower().Substring(0,16) } else { 'not found' })
  $r1m = Resolve-Load 'read1m'
  Check 'resolve read1m' ($null -ne $r1m) $(if ($r1m) { $r1m.FullName + ' ' + $r1m.Length + ' B sha256=' + (Get-FileHash -LiteralPath $r1m.FullName -Algorithm SHA256).Hash.ToLower().Substring(0,16) } else { 'not found' })
  $none = Resolve-Load 'no-such-load'
  Check 'resolve missing -> null' ($null -eq $none) 'no-such-load'
  $comp = @(Get-LoadCompanions 'read1m')
  Check 'read1m companion = read1m.ps1' ($comp.Count -eq 1 -and $comp[0].Name -eq 'read1m.ps1') (($comp | ForEach-Object { $_.Name }) -join ',')

  '== 2. install into a guest-shaped C:\stfs (temp stand-in) =='
  $g1 = Join-Path $tmpRoot 'g1\stfs'
  New-Item -ItemType Directory -Force -Path $g1 | Out-Null
  $log1 = New-Object System.Collections.ArrayList
  $ok1 = Install-Load 'read1m' $g1 { param($m) [void]$log1.Add($m) }
  $srcCmd = (Resolve-Load 'read1m').FullName
  $dstCmd = Join-Path $g1 'wr_load.cmd'
  $dstPs1 = Join-Path $g1 'read1m.ps1'
  $hSrc = (Get-FileHash -LiteralPath $srcCmd -Algorithm SHA256).Hash
  $hDst = (Get-FileHash -LiteralPath $dstCmd -Algorithm SHA256).Hash
  Check 'install read1m returns true' ($ok1 -eq $true) ($log1 -join ' | ')
  Check 'wr_load.cmd bytes match' ($hSrc -eq $hDst) ('sha ' + $hDst.Substring(0,16))
  Check 'companion deployed' (Test-Path -LiteralPath $dstPs1) $dstPs1

  $g2 = Join-Path $tmpRoot 'g2\stfs'
  New-Item -ItemType Directory -Force -Path $g2 | Out-Null
  $log2 = New-Object System.Collections.ArrayList
  $ok2 = Install-Load 'v17' $g2 { param($m) [void]$log2.Add($m) }
  $v17Bytes = [System.IO.File]::ReadAllBytes((Join-Path $here 'v17.cmd'))
  $instBytes = [System.IO.File]::ReadAllBytes((Join-Path $g2 'wr_load.cmd'))
  $same = ($v17Bytes.Length -eq $instBytes.Length)
  if ($same) { for ($i = 0; $i -lt $v17Bytes.Length; $i++) { if ($v17Bytes[$i] -ne $instBytes[$i]) { $same = $false; break } } }
  Check 'install v17 returns true' ($ok2 -eq $true) ($log2 -join ' | ')
  Check 'v17 deployed byte-identical' $same ('bytes ' + $instBytes.Length + ' sha256_src=' + (Get-FileHash -LiteralPath (Join-Path $here 'v17.cmd') -Algorithm SHA256).Hash.ToLower().Substring(0,16) + ' sha256_dst=' + (Get-FileHash -LiteralPath (Join-Path $g2 'wr_load.cmd') -Algorithm SHA256).Hash.ToLower().Substring(0,16))

  $g3 = Join-Path $tmpRoot 'g3\stfs'
  New-Item -ItemType Directory -Force -Path $g3 | Out-Null
  $log3 = New-Object System.Collections.ArrayList
  $ok3 = Install-Load 'no-such-load' $g3 { param($m) [void]$log3.Add($m) }
  Check 'missing load refused' (($ok3 -eq $false) -and (($log3 -join ' ') -match 'GATE-FAIL')) ($log3 -join ' | ')

  '== 3. host trial of the 1 MiB read load (PS 5.1, cold=0) =='
  $work = Join-Path $tmpRoot 'trial'
  New-Item -ItemType Directory -Force -Path $work | Out-Null
  $logf = Join-Path $work 'trial.log'
  $target = Join-Path $work 'read1m.bin'
  & $ps51 -NoProfile -ExecutionPolicy Bypass -File (Join-Path $here 'read1m.ps1') -Bytes 1048576 -Target $target -Log $logf -WaitSec 5 -Passes 2 -Cold 0
  $rc1 = $LASTEXITCODE
  $txt = (Get-Content -LiteralPath $logf) -join "`n"
  $expected = '06b7bbfb7824aa03382051691630eb26de85102d1b08a81e907ec0744cd8a286'
  $passes = ([regex]::Matches($txt, 'READ1M-read pass=\d+ bytes=1048576 .*?match=1')).Count
  Check 'rc=0' ($rc1 -eq 0) ('rc=' + $rc1)
  Check 'two passes verified' ($passes -eq 2) ('passes=' + $passes)
  Check 'sha256 == python-computed pattern' ($txt -match $expected) $expected.Substring(0,16)
  Check 'write logged with mbps' ($txt -match 'READ1M-write rc=0 bytes=1048576 ms=[0-9.]+ mbps=[0-9.]+') ''

  '== 4. failed dismount must not be reported as cold =='
  $logc = Join-Path $work 'cold.log'
  & $ps51 -NoProfile -ExecutionPolicy Bypass -File (Join-Path $here 'read1m.ps1') -Bytes 1048576 -Target (Join-Path $work 'read1m.bin') -Log $logc -WaitSec 5 -Passes 1 -Cold 1
  $rc2 = $LASTEXITCODE
  $txtc = (Get-Content -LiteralPath $logc) -join "`n"
  $dmFail = ($txtc -match 'READ1M-cold-dismount rc=[1-9]')
  if ($dmFail) {
    Check 'dismount refused -> rc=6' ($rc2 -eq 6) ('rc=' + $rc2)
    Check 'dismount refused -> cold_ok=0' (($txtc -match 'cold_ok=0') -and ($txtc -notmatch 'READ1M-cold-read')) 'no fake cold line'
  } else {
    Check 'dismount succeeded on this volume -> cold read counted' (($rc2 -eq 0) -and ($txtc -match 'READ1M-cold-read cold=1')) ('rc=' + $rc2)
  }
} finally {
  Remove-Item -Recurse -Force $tmpRoot -ErrorAction SilentlyContinue
}

if ($script:fail -eq 0) { 'RESULT: ALL PASS'; exit 0 } else { 'RESULT: ' + $script:fail + ' FAILED'; exit 1 }
