<#
read1m.ps1 - guest-side 'real 1 MiB sequential read-back' load (criterion 2: batch read path).

Why this exists
  The existing write load (wr_load v17) only WRITES 4/8/32 MiB to the StFS volume; its single
  8 MiB read-back step (`copy /y D:\t8m.bin C:\stfs\back8m.bin`) already returns rc=1, and the
  reads that do happen are metadata-block reads (BlockIoN 5848 x 4088 B). Consequence: the driver's
  batch-read path (io_scratch, 128 KiB, BatchRdN) is never exercised -> BatchRdN=0 every round, so
  the criterion '1 MiB read = 1061 block reads -> ~25 batched reads' cannot be measured.

  This load writes a byte-verifiable 1 MiB file to the StFS volume, reads it back in full, compares
  sha256, and logs bytes + elapsed time + MB/s. Optional cold pass: dismount the volume and read it
  again, so the read cannot be served from the Windows file cache.

Contract with the harness (do not change)
  * deployed as C:\stfs\read1m.ps1, invoked by C:\stfs\wr_load.cmd (the file write_boot calls)
  * appends ASCII lines to C:\stfs\wr_load.log; write_boot uploads that file (UPLOAD-logs block)
  * bounded: waiting for the volume is capped by -WaitSec, so the boot cannot hang here forever
  * exit 0 = read-back verified; 2 = sha mismatch; 3 = volume never appeared;
    4 = exception; 6 = cold pass requested but failed (warm pass still verified)

Deliberately PowerShell 5.1 compatible (the guest has no pwsh):
  [System.IO.File]::ReadAllBytes / FileStream with an explicit buffer / SHA256.Create.
  Not used: Get-Content -AsByteStream (PS7 only), File.OpenHandle (.NET 6+), any C# Add-Type.
#>
param(
  [int]$Bytes    = 1048576,
  [string]$Target = 'D:\read1m.bin',
  [string]$Log    = 'C:\stfs\wr_load.log',
  [int]$WaitSec   = 90,
  [int]$Passes    = 1,
  [int]$Cold      = 1,
  [int]$Chunk     = 65536,
  [string]$Upload = ''
)

$ErrorActionPreference = 'Continue'

function L([string]$m) {
  $line = (Get-Date).ToString('HH:mm:ss.fff') + ' ' + $m
  try { Add-Content -LiteralPath $Log -Value $line -Encoding ASCII } catch { }
}
# ★2026-12-14（task-72）**自证：我到了**（客机侧，写进已有的 wr_load.log，不新增通道）：
#   缺 WATCHDOG ⇒ 读端判 INCOMPLETE（= 脚本没走到头），不许读成「这一步没数据」。
$script:Steps = @('wait-vol','write','warm-read','cold-read','verdict')
$script:sSeq = 0
$script:sSkip = 0
$script:sLast = 'none'
function StepN([string]$n) { $script:sSeq++; $script:sLast = $n; L ('STEP=' + $script:sSeq + ':' + $n) }
function WatchN([int]$rc) {
  L ('WATCHDOG=' + $script:sLast + ' seq=' + $script:sSeq + ' steps=' + ($script:sSeq - $script:sSkip) + ' skipped=' + $script:sSkip + '|total=' + $script:Steps.Count + ' rc=' + $rc)
}
function HexOf([byte[]]$b) { return (([System.BitConverter]::ToString($b)) -replace '-','').ToLower() }
function MBps([long]$bytes, [double]$sec) {
  if ($sec -le 0) { return 0 }
  return [Math]::Round((($bytes / 1MB) / $sec), 2)
}
# Send: push the log to the host now (same channel write_boot's UPLOAD-logs block uses).
# Reason: the round's overlay is thrown away, so a log that only reaches C: is lost if the
# boot is killed before the late upload. Called after the warm passes (numbers already in hand)
# and again at the end, so a hung cold remount cannot cost us the measurement.
function Send([string]$tag) {
  if ([string]::IsNullOrWhiteSpace($Upload)) { return }
  $curl = 'curl.exe'
  $c = Join-Path $env:SystemRoot 'System32\curl.exe'
  if (Test-Path -LiteralPath $c) { $curl = $c }
  try {
    $o = (& $curl -s -m 10 --connect-timeout 3 -X POST --data-binary ('@' + $Log) ($Upload.TrimEnd('/') + '/wr_load_read1m.log') 2>&1) -join ' '
    L ('READ1M-upload tag=' + $tag + ' rc=' + $LASTEXITCODE + ' out=' + $o)
  } catch { L ('READ1M-upload tag=' + $tag + ' EXC ' + $_.Exception.Message) }
}

$rc = 0
$swTotal = [System.Diagnostics.Stopwatch]::StartNew()
try {
  $vol = [System.IO.Path]::GetPathRoot($Target)
  L ('READ1M-start bytes=' + $Bytes + ' target=' + $Target + ' chunk=' + $Chunk + ' passes=' + $Passes + ' cold=' + $Cold + ' ps=' + $PSVersionTable.PSVersion.ToString())

  # --- 1. wait (bounded) for the StFS volume to show up -------------------------------
  StepN 'wait-vol'
  $waited = 0
  while (-not (Test-Path -LiteralPath $vol)) {
    if ($waited -ge $WaitSec) {
      L ('READ1M-timeout vol=' + $vol + ' waited=' + $waited + 's')
      L ('READ1M-end rc=3 total_ms=' + [Math]::Round($swTotal.Elapsed.TotalMilliseconds,1))
      WatchN 3
      Send 'timeout'
      exit 3
    }
    Start-Sleep -Seconds 2
    $waited += 2
  }
  L ('READ1M-vol-ready vol=' + $vol + ' waited=' + $waited + 's')

  StepN 'write'
  # --- 2. deterministic payload: 4 KiB block, block[k] = (k*31+7) & 0xFF, tiled ---------
  $blk = New-Object byte[] 4096
  for ($i = 0; $i -lt 4096; $i++) { $blk[$i] = [byte](($i * 31 + 7) -band 0xFF) }
  $buf = New-Object byte[] $Bytes
  for ($off = 0; $off -lt $Bytes; $off += 4096) {
    $n = [Math]::Min(4096, $Bytes - $off)
    [System.Buffer]::BlockCopy($blk, 0, $buf, $off, $n)
  }
  $sha = [System.Security.Cryptography.SHA256]::Create()
  $want = HexOf $sha.ComputeHash($buf)
  L ('READ1M-expect sha256=' + $want + ' pattern=blk4096(k*31+7)&0xFF size=' + $Bytes)

  # --- 3. write, then flush to disk (a dirty-page read-back would prove nothing) --------
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  # NOTE: File.Open has only 5 parameters in .NET Framework; the 6-argument (FileOptions) form is
  # the FileStream constructor. bench.ps1 died on exactly this line in PS 5.1 -- do not 'simplify'
  # it back to File.Open.
  $fs = New-Object -TypeName System.IO.FileStream -ArgumentList $Target, ([System.IO.FileMode]::Create), ([System.IO.FileAccess]::Write), ([System.IO.FileShare]::Read), $Chunk, ([System.IO.FileOptions]::SequentialScan)
  try {
    for ($off = 0; $off -lt $Bytes; $off += $Chunk) {
      $n = [Math]::Min($Chunk, $Bytes - $off)
      $fs.Write($buf, $off, $n)
    }
    try { $fs.Flush($true) } catch { L ('READ1M-flush-warn ' + $_.Exception.Message) }
  } finally { $fs.Close() }
  $sw.Stop()
  L ('READ1M-write rc=0 bytes=' + $Bytes + ' ms=' + [Math]::Round($sw.Elapsed.TotalMilliseconds,1) + ' mbps=' + (MBps $Bytes $sw.Elapsed.TotalSeconds))

  # --- 4. read-back passes -------------------------------------------------------------
  # pass 1 uses File.ReadAllBytes (the API the task names); later passes use an explicit
  # 64 KiB FileStream buffer so the driver sees a plain sequential read loop.
  $verified = 0
  for ($p = 1; $p -le [Math]::Max(1,$Passes); $p++) {
    $got = $null
    $swR = [System.Diagnostics.Stopwatch]::StartNew()
    if ($p -eq 1) {
      $got = [System.IO.File]::ReadAllBytes($Target)
    } else {
      $got = New-Object byte[] $Bytes
      $fsR = New-Object -TypeName System.IO.FileStream -ArgumentList $Target, ([System.IO.FileMode]::Open), ([System.IO.FileAccess]::Read), ([System.IO.FileShare]::ReadWrite), $Chunk, ([System.IO.FileOptions]::SequentialScan)
      try {
        $read = 0
        while ($read -lt $Bytes) {
          $n = $fsR.Read($got, $read, [Math]::Min($Chunk, $Bytes - $read))
          if ($n -le 0) { break }
          $read += $n
        }
        if ($read -ne $Bytes) { $got = $got[0..([Math]::Max(0,$read-1))] }
      } finally { $fsR.Close() }
    }
    $swR.Stop()
    $msR = [Math]::Round($swR.Elapsed.TotalMilliseconds,1)
    $shaR = HexOf $sha.ComputeHash($got)
    $match = 0
    if ($got.Length -eq $Bytes -and $shaR -eq $want) { $match = 1; $verified = 1 }
    if ($p -eq 0) { StepN 'warm-read' }
    L ('READ1M-read pass=' + $p + ' bytes=' + $got.Length + ' ms=' + $msR + ' mbps=' + (MBps $got.Length $swR.Elapsed.TotalSeconds) + ' sha256=' + $shaR + ' match=' + $match)
  }
  if ($verified -ne 1) { $rc = 2 }
  # numbers are in hand before the cold pass; push them now in case the remount hangs
  Send 'warm'

  # --- 5. optional cold pass: dismount the volume, then read it again ------------------
  # A read is only counted as COLD if fsutil actually dismounted the volume first. If the
  # dismount fails (volume busy / not supported) the read below would still be served from
  # the file cache, so it is logged as cold-skip and rc=6: a warm read must never be
  # reported as cold evidence (same class of error as 'log says success' on a stale probe).
  $coldOk = 0
  $coldWhy = 'not-requested'
  if ($Cold -eq 1) {
    StepN 'cold-read'
    L ('READ1M-cold-begin vol=' + $vol)
    $dmOk = 0
    try {
      $dm = (& fsutil.exe volume dismount ($vol.TrimEnd('\')) 2>&1) -join ' '
      $dmRc = $LASTEXITCODE
      L ('READ1M-cold-dismount rc=' + $dmRc + ' out=' + $dm)
      if ($dmRc -eq 0) { $dmOk = 1 }
    } catch { L ('READ1M-cold-dismount-exception ' + $_.Exception.Message) }
    if ($dmOk -ne 1) {
      $coldWhy = 'dismount-failed'
      L 'READ1M-cold-skip reason=dismount-failed (a read now would be cache-warm; not counted as cold)'
      if ($rc -eq 0) { $rc = 6 }
    } else {
      $w2 = 0
      while (-not (Test-Path -LiteralPath $vol)) {
        if ($w2 -ge 30) { break }
        Start-Sleep -Seconds 2
        $w2 += 2
      }
      if (-not (Test-Path -LiteralPath $vol)) {
        $coldWhy = 'volume-not-back'
        L ('READ1M-cold-skip reason=volume-not-back waited=' + $w2 + 's')
        if ($rc -eq 0) { $rc = 6 }
      } else {
        try {
          $swC = [System.Diagnostics.Stopwatch]::StartNew()
          $gotC = [System.IO.File]::ReadAllBytes($Target)
          $swC.Stop()
          $shaC = HexOf $sha.ComputeHash($gotC)
          $mC = 0
          if ($gotC.Length -eq $Bytes -and $shaC -eq $want) { $mC = 1; $coldOk = 1 }
          $coldWhy = $(if ($mC -eq 1) { 'ok' } else { 'sha-mismatch' })
          L ('READ1M-cold-read cold=1 bytes=' + $gotC.Length + ' ms=' + [Math]::Round($swC.Elapsed.TotalMilliseconds,1) + ' mbps=' + (MBps $gotC.Length $swC.Elapsed.TotalSeconds) + ' sha256=' + $shaC + ' match=' + $mC + ' remount_wait=' + $w2 + 's')
          if ($mC -ne 1 -and $rc -eq 0) { $rc = 6 }
        } catch {
          $coldWhy = 'read-exception'
          L ('READ1M-cold-fail ' + $_.Exception.Message)
          if ($rc -eq 0) { $rc = 6 }
        }
      }
    }
  }

  StepN 'verdict'
  L ('READ1M-end rc=' + $rc + ' verified=' + $verified + ' cold_ok=' + $coldOk + ' cold_why=' + $coldWhy + ' total_ms=' + [Math]::Round($swTotal.Elapsed.TotalMilliseconds,1))
  WatchN $rc
  Send 'final'
  exit $rc
} catch {
  L ('READ1M-exception ' + $_.Exception.Message)
  L ('READ1M-end rc=4 total_ms=' + [Math]::Round($swTotal.Elapsed.TotalMilliseconds,1))
  WatchN 4
  Send 'exception'
  exit 4
}
