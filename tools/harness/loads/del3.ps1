<#
del3.ps1 - guest-side DELETE verification, registry-free variant of del2.

Why a second variant
  del2 (8 x 4 KiB + 4 x 64 KiB, delete A, verify) was never seen running: in round
  a1del2b the guest stopped uploading 2 s after the load started, before the first
  del2 snapshot. The prime suspect is the load's own per-key reg queries competing
  with write_boot's whole-key dump (the documented del1b KD-loop hazard).
  del3 does the same filesystem work with ZERO registry reads: the A1 counters are
  read from write_boot's own diag.txt upload (same source a1r1 used).

What it does
  1. wait (bounded) for D:\
  2. clear D:\del3 leftovers
  3. free_bytes before
  4. create A = 8 x 4 KiB and B = 4 x 64 KiB; record the sha256 of the bytes written
     and read each file back once
  5. free_bytes after create
  6. delete every A file
  7. verify: A must be unopenable; B sha256 must match; the directory must list no A
  8. free_bytes after delete (the "does delete give space back" reading)
  9. POST the log to <Upload>/del3_log.txt at every milestone

exit 0 = ran to the end; 3 = volume never appeared; 4 = exception; 5 = nothing created
#>
param(
  [string]$Log      = 'C:\stfs\wr_load.log',
  [string]$Vol      = 'D:\',
  [string]$Root     = 'D:\del3',
  [int]$WaitSec     = 60,
  [int]$Small       = 8,
  [int]$SmallBytes  = 4096,
  [int]$Big         = 4,
  [int]$BigBytes    = 65536,
  [string]$Upload   = ''
)

$ErrorActionPreference = 'Continue'

function L([string]$m) {
  $line = (Get-Date).ToString('HH:mm:ss.fff') + ' ' + $m
  try { Add-Content -LiteralPath $Log -Value $line -Encoding ASCII } catch { }
}

# ★2026-12-14（task-72）**自证：我到了**。客机侧也走同一条形态，写进已有的 wr_load.log（不新增通道）：
#   每步一行 STEP=<序号>:<名>，末尾一行 WATCHDOG=<最后步> seq=n steps=m skipped=k|total=T rc=<rc>。
#   读端规则见宿主 tools\harness\selfproof.ps1：缺 WATCHDOG ⇒ INCOMPLETE（这一轮不是「没数据」）。
$script:Steps = @('wait-vol','create','delete','verify','verdict')
$script:sSeq = 0
$script:sSkip = 0
$script:sLast = 'none'
function StepN([string]$n) { $script:sSeq++; $script:sLast = $n; L ('STEP=' + $script:sSeq + ':' + $n) }
function WatchN([int]$rc) {
  L ('WATCHDOG=' + $script:sLast + ' seq=' + $script:sSeq + ' steps=' + ($script:sSeq - $script:sSkip) + ' skipped=' + $script:sSkip + '|total=' + $script:Steps.Count + ' rc=' + $rc)
}

function FreeBytes([string]$v) {
  try {
    $di = New-Object -TypeName System.IO.DriveInfo -ArgumentList $v
    return [long]$di.AvailableFreeSpace
  } catch { return -1 }
}

function ShaOfBytes([byte[]]$b) {
  $h = [System.Security.Cryptography.SHA256]::Create()
  try { return ([System.BitConverter]::ToString($h.ComputeHash($b)) -replace '-','').ToLower() }
  finally { $h.Dispose() }
}

function ShaOfFile([string]$p) {
  try { return (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() } catch { return 'ERR' }
}

function Post([string]$name) {
  if ([string]::IsNullOrWhiteSpace($Upload)) { return }
  $curl = 'curl.exe'
  $c = Join-Path $env:SystemRoot 'System32\curl.exe'
  if (Test-Path -LiteralPath $c) { $curl = $c }
  try {
    $o = (& $curl -s -m 8 --connect-timeout 3 -X POST --data-binary ('@' + $Log) ($Upload.TrimEnd('/') + '/' + $name) 2>&1) -join ' '
    L ('DEL3-post name=' + $name + ' rc=' + $LASTEXITCODE + ' out=' + $o)
  } catch { L ('DEL3-post EXC ' + $_.Exception.Message) }
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()
try {
  L ('DEL3-ps-start ps=' + $PSVersionTable.PSVersion.ToString() + ' A=' + $Small + 'x' + $SmallBytes + ' B=' + $Big + 'x' + $BigBytes)

  StepN 'wait-vol'
  $waited = 0
  while (-not (Test-Path -LiteralPath $Vol)) {
    if ($waited -ge $WaitSec) {
      L ('DEL3-timeout vol=' + $Vol + ' waited=' + $waited)
      WatchN 3
      Post 'del3_log.txt'
      exit 3
    }
    Start-Sleep -Seconds 2
    $waited += 2
  }
  L ('DEL3-vol-ready waited=' + $waited + 's free_bytes=' + (FreeBytes $Vol))

  try {
    if (Test-Path -LiteralPath $Root) { Remove-Item -LiteralPath $Root -Recurse -Force -ErrorAction Stop; L 'DEL3-pre-clean removed' }
    else { L 'DEL3-pre-clean none' }
  } catch { L ('DEL3-pre-clean FAIL ' + $_.Exception.Message) }

  $free0 = FreeBytes $Vol
  New-Item -ItemType Directory -Force -Path $Root | Out-Null
  StepN 'create'

  $aName = @(); $aSha = @()
  $bName = @(); $bSha = @()
  for ($i = 0; $i -lt $Small; $i++) {
    $blk = New-Object byte[] $SmallBytes
    for ($j = 0; $j -lt $SmallBytes; $j++) { $blk[$j] = [byte]((($j * 13 + $i * 31 + 7) -band 0xFF)) }
    $name = 'a' + $i.ToString('00') + '.bin'
    $p = Join-Path $Root $name
    $want = ShaOfBytes $blk
    try {
      [System.IO.File]::WriteAllBytes($p, $blk)
      $got = ShaOfFile $p
      $aName += $name; $aSha += $want
      L ('DEL3-create-A name=' + $name + ' bytes=' + $SmallBytes + ' sha=' + $want + ' readback=' + $got + ' match=' + $(if($got -eq $want){1}else{0}))
    } catch { L ('DEL3-create-A name=' + $name + ' FAIL ' + $_.Exception.Message) }
  }
  for ($i = 0; $i -lt $Big; $i++) {
    $blk = New-Object byte[] $BigBytes
    for ($j = 0; $j -lt $BigBytes; $j++) { $blk[$j] = [byte]((($j * 7 + $i * 53 + 11) -band 0xFF)) }
    $name = 'b' + $i.ToString('00') + '.bin'
    $p = Join-Path $Root $name
    $want = ShaOfBytes $blk
    try {
      [System.IO.File]::WriteAllBytes($p, $blk)
      $got = ShaOfFile $p
      $bName += $name; $bSha += $want
      L ('DEL3-create-B name=' + $name + ' bytes=' + $BigBytes + ' sha=' + $want + ' readback=' + $got + ' match=' + $(if($got -eq $want){1}else{0}))
    } catch { L ('DEL3-create-B name=' + $name + ' FAIL ' + $_.Exception.Message) }
  }
  $free1 = FreeBytes $Vol
  L ('DEL3-created A=' + $aName.Count + ' B=' + $bName.Count + ' free_before=' + $free0 + ' free_after_create=' + $free1 + ' delta=' + ($free1 - $free0))
  Post 'del3_log.txt'

  if (($aName.Count + $bName.Count) -le 0) { L 'DEL3-end rc=5 nothing-created'; WatchN 5; Post 'del3_log.txt'; exit 5 }

  StepN 'delete'
  $del = 0
  foreach ($n in $aName) {
    try { [System.IO.File]::Delete((Join-Path $Root $n)); $del++; L ('DEL3-delete name=' + $n + ' rc=0') }
    catch { L ('DEL3-delete name=' + $n + ' FAIL ' + $_.Exception.Message) }
  }
  $free2 = FreeBytes $Vol
  L ('DEL3-deleted A=' + $del + ' free_after_delete=' + $free2 + ' delta_delete=' + ($free2 - $free1))
  Post 'del3_log.txt'

  StepN 'verify'
  $gone = 0; $still = 0
  foreach ($n in $aName) {
    $p = Join-Path $Root $n
    $exists = $false; $openOk = $false; $bytes = -1; $exc = ''
    try { $exists = Test-Path -LiteralPath $p } catch { }
    try {
      $fs = [System.IO.File]::Open($p, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
      try { $openOk = $true; $bytes = $fs.Length } finally { $fs.Close() }
    } catch { $exc = $_.Exception.GetType().Name + ': ' + $_.Exception.Message }
    if (-not $openOk) { $gone++ } else { $still++ }
    L ('DEL3-verify-A name=' + $n + ' exists=' + $exists + ' open_ok=' + $openOk + ' bytes=' + $bytes + ' exc=' + $exc)
  }

  $bm = 0; $bb = 0
  for ($i = 0; $i -lt $bName.Count; $i++) {
    $p = Join-Path $Root $bName[$i]
    $got = ShaOfFile $p
    $m = ($got -eq $bSha[$i])
    if ($m) { $bm++ } else { $bb++ }
    L ('DEL3-verify-B name=' + $bName[$i] + ' sha_create=' + $bSha[$i] + ' sha_now=' + $got + ' match=' + $(if($m){1}else{0}))
  }

  $files = @()
  try { $files = @([System.IO.Directory]::GetFiles($Root) | ForEach-Object { [System.IO.Path]::GetFileName($_) } | Sort-Object) } catch { L ('DEL3-dir-enum ERR ' + $_.Exception.Message) }
  $dirA = @($files | Where-Object { $_ -like 'a*.bin' })
  $dirB = @($files | Where-Object { $_ -like 'b*.bin' })
  L ('DEL3-dir-enum files=' + $files.Count + ' a_seen=' + $dirA.Count + ' b_seen=' + $dirB.Count + ' list=' + ($files -join ','))

  $freeRose = (($free2 - $free1) -gt 0)
  $okDel = ($still -eq 0 -and $aName.Count -gt 0)
  $okB = ($bb -eq 0 -and $bm -eq $bName.Count -and $bName.Count -gt 0)
  $okDir = ($dirA.Count -eq 0 -and $dirB.Count -eq $bName.Count)
  StepN 'verdict'
  $verdict = 'FAIL'
  if ($okDel -and $okB -and $okDir -and $freeRose) { $verdict = 'PASS' }
  L ('DEL3-summary A_unreadable=' + $gone + '/' + $aName.Count + ' A_still_openable=' + $still + ' B_match=' + $bm + '/' + $bName.Count + ' dir_a_seen=' + $dirA.Count + ' dir_b_seen=' + $dirB.Count + ' free_before=' + $free0 + ' free_after_create=' + $free1 + ' free_after_delete=' + $free2 + ' free_delta_delete=' + ($free2 - $free1))
  L ('DEL3-verdict delete_ok=' + $(if($okDel){1}else{0}) + ' B_intact=' + $(if($okB){1}else{0}) + ' dir_clean=' + $(if($okDir){1}else{0}) + ' free_rose=' + $(if($freeRose){1}else{0}) + ' verdict=' + $verdict)
  L ('DEL3-end rc=0 total_ms=' + [Math]::Round($sw.Elapsed.TotalMilliseconds,1))
  WatchN 0
  Post 'del3_log.txt'
  exit 0
} catch {
  L ('DEL3-exception ' + $_.Exception.Message)
  L ('DEL3-end rc=4 total_ms=' + [Math]::Round($sw.Elapsed.TotalMilliseconds,1))
  WatchN 4
  Post 'del3_log.txt'
  exit 4
}
