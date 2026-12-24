<#
del1.ps1 - guest-side DELETE-path load (free ratio on the delete path).

Why this exists
  free2 measured the WRITE path: 81 WinAllocFree calls / 2712 clusters (33.5 clusters per
  call). Every one of those frees came from a failed large copy being rolled back -- NOT from
  deleting data that already existed. The delete path
      IRP_MJ_SET_INFORMATION -> file.c segment loop -> stfs_meta_object_free -> WinAllocFree
  has never been measured, so it is unknown whether a delete gives its clusters back in one
  batched call (clusters_per_call > 1) or one call per cluster (clusters_per_call == 1).
  That ratio is what decides whether batching the delete path is worth anything.

What it does
  snap0   counters before anything (baseline)
  A       create N small files (default 24 x 4 KiB) in D:\del1\
  snap1a  counters after the small creates
  B       create M larger files (default 8 x 64 KiB), bounded by free space and time
  snap1b  counters after the large creates
  C       DELETE every small file
  snap2   counters after deleting the small files  -> small-file delete ratio
  D       DELETE every large file
  snap3   counters after deleting the large files  -> multi-cluster delete ratio

Why the phases are split
  The counters are cumulative for the whole boot, so one before/after pair around the whole
  load cannot separate create-free from delete-free. Each phase is bracketed by its own
  snapshot, so every delta is attributable to exactly one phase.

Why the snapshots read the values ONE BY ONE (reg query /v NAME) instead of dumping the key
  Run 1 (del1) dumped the whole 50 KB StFSDiag key four times; run 2 (del1b) hung the kernel in
  the KD loop before the first snapshot. The dump is a 50 KB read of a key the driver is writing
  at the same time, and write_boot's own upload loop already does exactly that every iteration.
  Reading only the eight values we need keeps the load out of that contention path.

Contract with the harness (do not change)
  * deployed as C:\stfs\del1.ps1, invoked by C:\stfs\wr_load.cmd (the file write_boot calls)
  * appends ASCII lines to C:\stfs\wr_load.log; write_boot uploads that file
  * every snapshot is ALSO posted to <Upload>/del1_diag_<tag>.txt, so the pre/post-delete
    readings survive a round that kills the VM in the middle of the load
  * bounded: volume wait is capped by -WaitSec, phase B stops on a space/time budget
  * exit 0 = ran to the end; 3 = volume never appeared; 4 = exception; 5 = nothing created

Deliberately PowerShell 5.1 compatible (the guest has no pwsh).
#>
param(
  [string]$Log       = 'C:\stfs\wr_load.log',
  [string]$Vol       = 'D:\',
  [string]$Root      = 'D:\del1',
  [int]$WaitSec      = 120,
  [int]$Small        = 24,
  [int]$SmallBytes   = 4096,
  [int]$Big          = 8,
  [int]$BigBytes     = 65536,
  [int]$SettleSec    = 6,
  [long]$MinFreeB    = 1500000,
  [int]$BigBudgetSec = 180,
  [string]$Upload    = ''
)

$ErrorActionPreference = 'Continue'
$KeyPath = 'HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag'
$SnapKeys = @('FreeCalls','FreeClusters','FreeViaHold','FsdBuild','AllocUsed','AllocFree','CooledOffN','ReleaseCooledValue')

function L([string]$m) {
  $line = (Get-Date).ToString('HH:mm:ss.fff') + ' ' + $m
  try { Add-Content -LiteralPath $Log -Value $line -Encoding ASCII } catch { }
}

# Free space on the StFS volume. -1 means "could not read it" (never 0: 0 would look like a
# full disk and the phase-B guard would stop for the wrong reason).
function FreeBytes([string]$v) {
  try {
    $di = New-Object -TypeName System.IO.DriveInfo -ArgumentList $v
    return [long]$di.AvailableFreeSpace
  } catch { return -1 }
}

function Post([string]$path, [string]$name) {
  if ([string]::IsNullOrWhiteSpace($Upload)) { return }
  $curl = 'curl.exe'
  $c = Join-Path $env:SystemRoot 'System32\curl.exe'
  if (Test-Path -LiteralPath $c) { $curl = $c }
  try {
    $o = (& $curl -s -m 10 --connect-timeout 3 -X POST --data-binary ('@' + $path) ($Upload.TrimEnd('/') + '/' + $name) 2>&1) -join ' '
    L ('DEL1-post name=' + $name + ' rc=' + $LASTEXITCODE + ' out=' + $o)
  } catch { L ('DEL1-post name=' + $name + ' EXC ' + $_.Exception.Message) }
}

# Snap: read the eight values we need, one reg query per value, log one line, post the small file.
# The settle sleep is not cosmetic: the free counters are memory-side accumulators that a worker
# copies into the registry every few seconds, so a snapshot taken immediately after a phase would
# report the PREVIOUS phase value.
function Snap([string]$tag) {
  L ('DEL1-snap-begin tag=' + $tag + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  if ($SettleSec -gt 0) { Start-Sleep -Seconds $SettleSec }
  $vals = @{}
  $outLines = @()
  foreach ($k in $SnapKeys) {
    $q = @()
    try { $q = @(& reg.exe query $KeyPath /v $k 2>&1) } catch { $q = @() }
    foreach ($ln in $q) {
      if ($ln -match ('^\s*' + $k + '\s+REG_DWORD\s+0x([0-9a-fA-F]+)')) {
        $vals[$k] = [Convert]::ToInt64($Matches[1], 16)
      }
    }
    if ($vals.ContainsKey($k)) { $outLines += ($k + ' = ' + $vals[$k]) } else { $outLines += ($k + ' = NA') }
  }
  $fr = FreeBytes $Vol
  $outLines += ('free_bytes = ' + $fr)
  $outLines += ('snap_tag = ' + $tag)
  $outLines += ('snap_ts_local = ' + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss'))
  $outLines += ('snap_ts_utc = ' + ([DateTime]::UtcNow).ToString('yyyy-MM-dd HH:mm:ss'))
  $out = Join-Path 'C:\stfs' ('diag_del1_' + $tag + '.txt')
  try { Set-Content -LiteralPath $out -Value $outLines -Encoding ASCII } catch { }
  $fc = -1; $fcl = -1; $fh = -1; $fb = -1; $au = -1; $af = -1; $co = -1
  if ($vals.ContainsKey('FreeCalls'))          { $fc  = [long]$vals['FreeCalls'] }
  if ($vals.ContainsKey('FreeClusters'))       { $fcl = [long]$vals['FreeClusters'] }
  if ($vals.ContainsKey('FreeViaHold'))        { $fh  = [long]$vals['FreeViaHold'] }
  if ($vals.ContainsKey('FsdBuild'))           { $fb  = [long]$vals['FsdBuild'] }
  if ($vals.ContainsKey('AllocUsed'))          { $au  = [long]$vals['AllocUsed'] }
  if ($vals.ContainsKey('AllocFree'))          { $af  = [long]$vals['AllocFree'] }
  if ($vals.ContainsKey('CooledOffN'))         { $co  = [long]$vals['CooledOffN'] }
  L ('DEL1-snap tag=' + $tag + ' FreeCalls=' + $fc + ' FreeClusters=' + $fcl + ' FreeViaHold=' + $fh + ' FsdBuild=' + $fb + ' AllocUsed=' + $au + ' AllocFree=' + $af + ' CooledOffN=' + $co + ' free_bytes=' + $fr)
  Post $out ('del1_diag_' + $tag + '.txt')
  return [pscustomobject]@{ Tag = $tag; Calls = $fc; Clusters = $fcl; ViaHold = $fh; Fsd = $fb; AllocUsed = $au; AllocFree = $af; FreeB = $fr }
}

function Ratio([string]$phase, $a, $b, [int]$files) {
  if ($a.Calls -lt 0 -or $b.Calls -lt 0) { L ('DEL1-ratio phase=' + $phase + ' NA counters-missing'); return }
  $dc  = $b.Calls - $a.Calls
  $dcl = ($b.Clusters + $b.ViaHold) - ($a.Clusters + $a.ViaHold)
  $perCall = 0; $callsPerFile = 0; $cluPerFile = 0
  if ($dc -gt 0) { $perCall = [Math]::Round(($dcl / $dc), 3) }
  if ($files -gt 0) { $callsPerFile = [Math]::Round(($dc / $files), 3); $cluPerFile = [Math]::Round(($dcl / $files), 3) }
  L ('DEL1-ratio phase=' + $phase + ' files=' + $files + ' dCalls=' + $dc + ' dClusters=' + $dcl + ' clusters_per_call=' + $perCall + ' calls_per_file=' + $callsPerFile + ' clusters_per_file=' + $cluPerFile)
}

$swAll = [System.Diagnostics.Stopwatch]::StartNew()
try {
  L ('DEL1-ps-start ps=' + $PSVersionTable.PSVersion.ToString() + ' now_local=' + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss') + ' now_utc=' + ([DateTime]::UtcNow).ToString('yyyy-MM-dd HH:mm:ss') + ' small=' + $Small + 'x' + $SmallBytes + ' big=' + $Big + 'x' + $BigBytes + ' settle=' + $SettleSec)

  # --- 0. wait (bounded) for the StFS volume ----------------------------------------------
  $waited = 0
  while (-not (Test-Path -LiteralPath $Vol)) {
    if ($waited -ge $WaitSec) {
      L ('DEL1-timeout vol=' + $Vol + ' waited=' + $waited + 's')
      L ('DEL1-end rc=3 total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
      Post $Log 'del1_log.txt'
      exit 3
    }
    Start-Sleep -Seconds 2
    $waited += 2
  }
  L ('DEL1-vol-ready vol=' + $Vol + ' waited=' + $waited + 's')

  # --- 1. clear any leftover of an earlier aborted del1 run (BEFORE snap0, so its frees are
  #        not attributed to the create phase) ----------------------------------------------
  try {
    if (Test-Path -LiteralPath $Root) {
      $pre = @(Get-ChildItem -LiteralPath $Root -File -ErrorAction SilentlyContinue).Count
      Remove-Item -LiteralPath $Root -Recurse -Force -ErrorAction Stop
      L ('DEL1-pre-clean removed_leftover_files=' + $pre)
    } else { L 'DEL1-pre-clean none' }
  } catch { L ('DEL1-pre-clean FAIL ' + $_.Exception.Message) }

  # --- 2. snap0: baseline ------------------------------------------------------------------
  $s0 = Snap 'snap0-before-create'

  # --- 3. phase A: small files -------------------------------------------------------------
  New-Item -ItemType Directory -Force -Path $Root | Out-Null
  $blkA = New-Object byte[] $SmallBytes
  for ($i = 0; $i -lt $SmallBytes; $i++) { $blkA[$i] = [byte](($i * 31 + 7) -band 0xFF) }
  L ('DEL1-createA-begin files=' + $Small + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  $swA = [System.Diagnostics.Stopwatch]::StartNew()
  $okA = 0; $failA = 0; $errA = ''
  for ($i = 0; $i -lt $Small; $i++) {
    $p = Join-Path $Root ('a' + $i.ToString('0000') + '.bin')
    try { [System.IO.File]::WriteAllBytes($p, $blkA); $okA++ }
    catch { $failA++; if ($errA -eq '') { $errA = $_.Exception.Message } }
    if ((($i + 1) % 8) -eq 0) { L ('DEL1-createA progress=' + ($i + 1) + ' ok=' + $okA + ' fail=' + $failA + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff')) }
  }
  $swA.Stop()
  L ('DEL1-createA done ok=' + $okA + ' fail=' + $failA + ' bytes_each=' + $SmallBytes + ' ms=' + [Math]::Round($swA.Elapsed.TotalMilliseconds,1) + ' first_err=' + $errA)
  $s1a = Snap 'snap1a-after-create-A'

  # --- 4. phase B: larger files (bounded by free space and time) ---------------------------
  $bufB = New-Object byte[] $BigBytes
  for ($i = 0; $i -lt $BigBytes; $i++) { $bufB[$i] = [byte](($i * 31 + 7) -band 0xFF) }
  L ('DEL1-createB-begin files=' + $Big + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  $swB = [System.Diagnostics.Stopwatch]::StartNew()
  $okB = 0; $failB = 0; $errB = ''
  $stopB = 'completed'
  for ($i = 0; $i -lt $Big; $i++) {
    if ($swAll.Elapsed.TotalSeconds -gt $BigBudgetSec) { $stopB = 'time-budget'; break }
    $fr = FreeBytes $Vol
    if ($fr -ge 0 -and $fr -lt $MinFreeB) { $stopB = 'low-free'; break }
    $p = Join-Path $Root ('b' + $i.ToString('0000') + '.bin')
    try { [System.IO.File]::WriteAllBytes($p, $bufB); $okB++ }
    catch { $failB++; if ($errB -eq '') { $errB = $_.Exception.Message } }
    L ('DEL1-createB progress=' + ($i + 1) + ' ok=' + $okB + ' fail=' + $failB + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  }
  $swB.Stop()
  L ('DEL1-createB done ok=' + $okB + ' fail=' + $failB + ' bytes_each=' + $BigBytes + ' stop=' + $stopB + ' ms=' + [Math]::Round($swB.Elapsed.TotalMilliseconds,1) + ' first_err=' + $errB)
  $s1b = Snap 'snap1b-after-create-B'

  if (($okA + $okB) -le 0) {
    L 'DEL1-end rc=5 nothing-created'
    Post $Log 'del1_log.txt'
    exit 5
  }

  # --- 5. phase C: DELETE the small files (this is the measurement) ------------------------
  L ('DEL1-delete-begin phase=A files=' + $okA + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  $swC = [System.Diagnostics.Stopwatch]::StartNew()
  $delA = 0; $dfailA = 0; $derrA = ''
  for ($i = 0; $i -lt $Small; $i++) {
    $p = Join-Path $Root ('a' + $i.ToString('0000') + '.bin')
    if (-not (Test-Path -LiteralPath $p)) { continue }
    try { [System.IO.File]::Delete($p); $delA++ }
    catch { $dfailA++; if ($derrA -eq '') { $derrA = $_.Exception.Message } }
    if ((($i + 1) % 8) -eq 0) { L ('DEL1-deleteA progress=' + ($i + 1) + ' deleted=' + $delA + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff')) }
  }
  $swC.Stop()
  L ('DEL1-delete-end phase=A deleted=' + $delA + ' failed=' + $dfailA + ' ms=' + [Math]::Round($swC.Elapsed.TotalMilliseconds,1) + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff') + ' first_err=' + $derrA)
  $s2 = Snap 'snap2-after-delete-A'

  # --- 6. phase D: DELETE the large files --------------------------------------------------
  L ('DEL1-delete-begin phase=B files=' + $okB + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  $swD = [System.Diagnostics.Stopwatch]::StartNew()
  $delB = 0; $dfailB = 0; $derrB = ''
  for ($i = 0; $i -lt $Big; $i++) {
    $p = Join-Path $Root ('b' + $i.ToString('0000') + '.bin')
    if (-not (Test-Path -LiteralPath $p)) { continue }
    try { [System.IO.File]::Delete($p); $delB++ }
    catch { $dfailB++; if ($derrB -eq '') { $derrB = $_.Exception.Message } }
    L ('DEL1-deleteB progress=' + ($i + 1) + ' deleted=' + $delB + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  }
  $swD.Stop()
  L ('DEL1-delete-end phase=B deleted=' + $delB + ' failed=' + $dfailB + ' ms=' + [Math]::Round($swD.Elapsed.TotalMilliseconds,1) + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff') + ' first_err=' + $derrB)
  $s3 = Snap 'snap3-after-delete-B'

  # --- 7. remove the now-empty directory (bracketed: its free is not part of the ratios) ---
  try { Remove-Item -LiteralPath $Root -Recurse -Force -ErrorAction Stop; L 'DEL1-rmdir rc=0' }
  catch { L ('DEL1-rmdir FAIL ' + $_.Exception.Message) }
  $s4 = Snap 'snap4-after-rmdir'

  # --- 8. ratios ---------------------------------------------------------------------------
  L ('DEL1-expect-clusters small_each=2 big_each=17 (4096 B cluster / 4088 B payload) small_total=' + ($okA * 2) + ' big_total=' + ($okB * 17))
  Ratio 'createA' $s0 $s1a $okA
  Ratio 'createB' $s1a $s1b $okB
  Ratio 'deleteA' $s1b $s2 $delA
  Ratio 'deleteB' $s2 $s3 $delB
  L ('DEL1-summary created_A=' + $okA + ' created_B=' + $okB + ' deleted_A=' + $delA + ' deleted_B=' + $delB + ' free_before=' + $s0.FreeB + ' free_after=' + $s3.FreeB + ' alloc_used_before=' + $s0.AllocUsed + ' alloc_used_after=' + $s3.AllocUsed + ' total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
  L ('DEL1-end rc=0 total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
  Post $Log 'del1_log.txt'
  exit 0
} catch {
  L ('DEL1-exception ' + $_.Exception.Message)
  L ('DEL1-end rc=4 total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
  Post $Log 'del1_log.txt'
  exit 4
}
