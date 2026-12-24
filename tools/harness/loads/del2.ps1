<#
del2.ps1 - guest-side DELETE-verification load (does a delete actually delete?).

Why this exists
  The three basics the human fixed are read / write / delete. Read and write are proven.
  Delete was only ever measured as "the free counters do not move after deleting files"
  (del1). That is a statement about the allocator, not about the delete itself: nobody has
  checked whether the deleted file is really gone (unreadable, absent from the directory
  listing), whether the files that were NOT deleted survived byte for byte, and whether
  free space actually went up.

What it does
  1. wait (bounded) for D:\
  2. clear D:\del2 leftovers (BEFORE the baseline snapshot, so their frees are not counted)
  3. snap0  baseline: A1 claim/mount counters + free space
  4. create A = 8 x 4 KiB and B = 4 x 64 KiB; record each file's sha256 of the bytes
     written, and read each one back once (so "readable at creation" is proven)
  5. snap1  after the creates
  6. delete every A file, one by one
  7. snap2  after the deletes -> free-space delta attributable to exactly this phase
  8. verify:
       - every A file: open must FAIL (or return nothing); the exception is recorded
       - every B file: sha256 must equal the creation value
       - directory listing of D:\del2 must contain no A file and all B files
  9. snap3  final A1 read (does the delete load disturb the claim/mount counters?)
 10. verdict line + POST the log

Contract with the harness
  * deployed as C:\stfs\del2.ps1, invoked by C:\stfs\wr_load.cmd
  * appends ASCII lines to C:\stfs\wr_load.log; write_boot uploads that file
  * every snapshot is ALSO posted to <Upload>/del2_diag_<tag>.txt
  * single instance: a named mutex makes a second invocation exit immediately
  * exit 0 = ran to the end; 3 = volume never appeared; 4 = exception; 5 = nothing created

Deliberately PowerShell 5.1 compatible (the guest has no pwsh).
#>
param(
  [string]$Log      = 'C:\stfs\wr_load.log',
  [string]$Vol      = 'D:\',
  [string]$Root     = 'D:\del2',
  [int]$WaitSec     = 120,
  [int]$Small       = 8,
  [int]$SmallBytes  = 4096,
  [int]$Big         = 4,
  [int]$BigBytes    = 65536,
  [int]$SettleSec   = 7,
  [string]$SnapDir  = 'C:\stfs',
  [string]$Upload   = ''
)

$ErrorActionPreference = 'Continue'
$KeyPath = 'HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag'
# A1 keys first (task A: claim-gate cutover), then the free-space counters.
$SnapKeys = @('ClaimDevSrc1N','ClaimDevSrc2N','ClaimDevSrc3N','ClaimTgtFallbackN',
              'MountEnterN','MountStepBest','MVExit','ClaimGateReason','MountVolRc','Mounted',
              'FsdBuild','FreeCalls','FreeClusters','AllocUsed','AllocFree')

function L([string]$m) {
  $line = (Get-Date).ToString('HH:mm:ss.fff') + ' ' + $m
  try { Add-Content -LiteralPath $Log -Value $line -Encoding ASCII } catch { }
}

# -1 means "could not read it" (never 0: 0 would look like a full disk).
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
  try { return (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() } catch { return 'ERR:' + $_.Exception.Message }
}

function Post([string]$path, [string]$name) {
  if ([string]::IsNullOrWhiteSpace($Upload)) { return }
  $curl = 'curl.exe'
  $c = Join-Path $env:SystemRoot 'System32\curl.exe'
  if (Test-Path -LiteralPath $c) { $curl = $c }
  try {
    $o = (& $curl -s -m 10 --connect-timeout 3 -X POST --data-binary ('@' + $path) ($Upload.TrimEnd('/') + '/' + $name) 2>&1) -join ' '
    L ('DEL2-post name=' + $name + ' rc=' + $LASTEXITCODE + ' out=' + $o)
  } catch { L ('DEL2-post name=' + $name + ' EXC ' + $_.Exception.Message) }
}

# Read the values we need ONE BY ONE (reg query /v NAME) instead of dumping the whole key.
# del1b hung the kernel in the KD loop right after whole-key dumps; write_boot already dumps
# the whole key every 20 s, the load must stay out of that contention path.
function Snap([string]$tag) {
  L ('DEL2-snap-begin tag=' + $tag + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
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
  $out = Join-Path $SnapDir ('diag_del2_' + $tag + '.txt')
  try { Set-Content -LiteralPath $out -Value $outLines -Encoding ASCII } catch { }
  L ('DEL2-snap tag=' + $tag + ' ClaimDevSrc1N=' + $(if($vals.ContainsKey('ClaimDevSrc1N')){$vals['ClaimDevSrc1N']}else{'NA'}) +
     ' ClaimDevSrc2N=' + $(if($vals.ContainsKey('ClaimDevSrc2N')){$vals['ClaimDevSrc2N']}else{'NA'}) +
     ' ClaimDevSrc3N=' + $(if($vals.ContainsKey('ClaimDevSrc3N')){$vals['ClaimDevSrc3N']}else{'NA'}) +
     ' ClaimTgtFallbackN=' + $(if($vals.ContainsKey('ClaimTgtFallbackN')){$vals['ClaimTgtFallbackN']}else{'NA'}) +
     ' MountEnterN=' + $(if($vals.ContainsKey('MountEnterN')){$vals['MountEnterN']}else{'NA'}) +
     ' MountStepBest=' + $(if($vals.ContainsKey('MountStepBest')){('0x' + $vals['MountStepBest'].ToString('x'))}else{'NA'}) +
     ' MVExit=' + $(if($vals.ContainsKey('MVExit')){$vals['MVExit']}else{'NA'}) +
     ' FsdBuild=' + $(if($vals.ContainsKey('FsdBuild')){$vals['FsdBuild']}else{'NA'}) +
     ' FreeCalls=' + $(if($vals.ContainsKey('FreeCalls')){$vals['FreeCalls']}else{'NA'}) +
     ' FreeClusters=' + $(if($vals.ContainsKey('FreeClusters')){$vals['FreeClusters']}else{'NA'}) +
     ' free_bytes=' + $fr)
  Post $out ('del2_diag_' + $tag + '.txt')
  return [pscustomobject]@{ Tag=$tag; V=$vals; FreeB=$fr }
}

$swAll = [System.Diagnostics.Stopwatch]::StartNew()

# --- single instance -----------------------------------------------------------------------
$mtx = $null
try {
  $mtx = New-Object System.Threading.Mutex($false, 'Global\stfs_del2_lock')
  if (-not $mtx.WaitOne(0)) {
    L 'DEL2-skip already-running'
    exit 0
  }
} catch { L ('DEL2-mutex-warn ' + $_.Exception.Message) }

try {
  L ('DEL2-ps-start ps=' + $PSVersionTable.PSVersion.ToString() + ' now_local=' + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss') +
     ' now_utc=' + ([DateTime]::UtcNow).ToString('yyyy-MM-dd HH:mm:ss') + ' A=' + $Small + 'x' + $SmallBytes +
     ' B=' + $Big + 'x' + $BigBytes + ' settle=' + $SettleSec)

  # --- 0. wait (bounded) for the StFS volume ------------------------------------------------
  $waited = 0
  while (-not (Test-Path -LiteralPath $Vol)) {
    if ($waited -ge $WaitSec) {
      L ('DEL2-timeout vol=' + $Vol + ' waited=' + $waited + 's')
      L ('DEL2-end rc=3 total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
      Post $Log 'del2_log.txt'
      exit 3
    }
    Start-Sleep -Seconds 2
    $waited += 2
  }
  L ('DEL2-vol-ready vol=' + $Vol + ' waited=' + $waited + 's')

  # --- 1. clear leftovers BEFORE the baseline ------------------------------------------------
  try {
    if (Test-Path -LiteralPath $Root) {
      $pre = @(Get-ChildItem -LiteralPath $Root -File -ErrorAction SilentlyContinue).Count
      Remove-Item -LiteralPath $Root -Recurse -Force -ErrorAction Stop
      L ('DEL2-pre-clean removed_leftover_files=' + $pre)
    } else { L 'DEL2-pre-clean none' }
  } catch { L ('DEL2-pre-clean FAIL ' + $_.Exception.Message) }

  $s0 = Snap 'snap0-before-create'

  # --- 2. create A (small) and B (big) ------------------------------------------------------
  New-Item -ItemType Directory -Force -Path $Root | Out-Null
  $aName = @(); $aSha = @(); $aSize = @()
  $bName = @(); $bSha = @(); $bSize = @()
  $okA = 0; $failA = 0; $errA = ''
  $okB = 0; $failB = 0; $errB = ''

  $swC = [System.Diagnostics.Stopwatch]::StartNew()
  for ($i = 0; $i -lt $Small; $i++) {
    $blk = New-Object byte[] $SmallBytes
    for ($j = 0; $j -lt $SmallBytes; $j++) { $blk[$j] = [byte]((($j * 13 + $i * 31 + 7) -band 0xFF)) }
    $name = 'a' + $i.ToString('00') + '.bin'
    $p = Join-Path $Root $name
    $want = ShaOfBytes $blk
    try {
      [System.IO.File]::WriteAllBytes($p, $blk)
      $got = ShaOfFile $p
      $aName += $name; $aSha += $want; $aSize += $blk.Length
      $okA++
      L ('DEL2-create-A name=' + $name + ' bytes=' + $blk.Length + ' sha_want=' + $want + ' sha_read=' + $got + ' match=' + $(if($got -eq $want){1}else{0}))
    } catch {
      $failA++; if ($errA -eq '') { $errA = $_.Exception.Message }
      L ('DEL2-create-A name=' + $name + ' FAIL ' + $_.Exception.Message)
    }
  }
  L ('DEL2-create-A done ok=' + $okA + ' fail=' + $failA + ' bytes_each=' + $SmallBytes + ' ms=' + [Math]::Round($swC.Elapsed.TotalMilliseconds,1) + ' first_err=' + $errA)

  $swD = [System.Diagnostics.Stopwatch]::StartNew()
  for ($i = 0; $i -lt $Big; $i++) {
    $blk = New-Object byte[] $BigBytes
    for ($j = 0; $j -lt $BigBytes; $j++) { $blk[$j] = [byte]((($j * 7 + $i * 53 + 11) -band 0xFF)) }
    $name = 'b' + $i.ToString('00') + '.bin'
    $p = Join-Path $Root $name
    $want = ShaOfBytes $blk
    try {
      [System.IO.File]::WriteAllBytes($p, $blk)
      $got = ShaOfFile $p
      $bName += $name; $bSha += $want; $bSize += $blk.Length
      $okB++
      L ('DEL2-create-B name=' + $name + ' bytes=' + $blk.Length + ' sha_want=' + $want + ' sha_read=' + $got + ' match=' + $(if($got -eq $want){1}else{0}))
    } catch {
      $failB++; if ($errB -eq '') { $errB = $_.Exception.Message }
      L ('DEL2-create-B name=' + $name + ' FAIL ' + $_.Exception.Message)
    }
  }
  L ('DEL2-create-B done ok=' + $okB + ' fail=' + $failB + ' bytes_each=' + $BigBytes + ' ms=' + [Math]::Round($swD.Elapsed.TotalMilliseconds,1) + ' first_err=' + $errB)

  $s1 = Snap 'snap1-after-create'

  if (($okA + $okB) -le 0) {
    L 'DEL2-end rc=5 nothing-created'
    Post $Log 'del2_log.txt'
    exit 5
  }

  # --- 3. delete every A file (the measurement) ---------------------------------------------
  L ('DEL2-delete-begin phase=A files=' + $okA + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff'))
  $swDel = [System.Diagnostics.Stopwatch]::StartNew()
  $delA = 0; $dfailA = 0; $derrA = ''
  foreach ($name in $aName) {
    $p = Join-Path $Root $name
    try { [System.IO.File]::Delete($p); $delA++; L ('DEL2-delete name=' + $name + ' rc=0') }
    catch { $dfailA++; if ($derrA -eq '') { $derrA = $_.Exception.Message }; L ('DEL2-delete name=' + $name + ' FAIL ' + $_.Exception.Message) }
  }
  $swDel.Stop()
  L ('DEL2-delete-end phase=A deleted=' + $delA + ' failed=' + $dfailA + ' ms=' + [Math]::Round($swDel.Elapsed.TotalMilliseconds,1) + ' ts=' + (Get-Date).ToString('HH:mm:ss.fff') + ' first_err=' + $derrA)

  $s2 = Snap 'snap2-after-delete-A'

  # --- 4. verify A: must be unreadable ------------------------------------------------------
  $aGone = 0; $aStill = 0
  foreach ($name in $aName) {
    $p = Join-Path $Root $name
    $exists = $false; $openOk = $false; $bytes = -1; $exc = ''
    try { $exists = Test-Path -LiteralPath $p } catch { }
    try {
      $fs = [System.IO.File]::Open($p, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
      try { $openOk = $true; $bytes = $fs.Length } finally { $fs.Close() }
    } catch { $exc = $_.Exception.GetType().Name + ': ' + $_.Exception.Message }
    if (-not $openOk) { $aGone++ } else { $aStill++ }
    L ('DEL2-verify-A name=' + $name + ' exists=' + $exists + ' open_ok=' + $openOk + ' bytes=' + $bytes + ' exc=' + $exc)
  }
  L ('DEL2-verify-A summary unreadable=' + $aGone + ' still_openable=' + $aStill + ' of=' + $aName.Count)

  # --- 5. verify B: byte-for-byte intact ----------------------------------------------------
  $bMatch = 0; $bBad = 0
  for ($i = 0; $i -lt $bName.Count; $i++) {
    $name = $bName[$i]; $p = Join-Path $Root $name
    $got = ShaOfFile $p
    $len = -1; try { $len = (Get-Item -LiteralPath $p).Length } catch { }
    $m = ($got -eq $bSha[$i])
    if ($m) { $bMatch++ } else { $bBad++ }
    L ('DEL2-verify-B name=' + $name + ' size=' + $len + ' sha_create=' + $bSha[$i] + ' sha_now=' + $got + ' match=' + $(if($m){1}else{0}))
  }
  L ('DEL2-verify-B summary match=' + $bMatch + ' bad=' + $bBad + ' of=' + $bName.Count)

  # --- 6. directory enumeration -------------------------------------------------------------
  $dirFiles = @()
  try { $dirFiles = @([System.IO.Directory]::GetFiles($Root) | ForEach-Object { [System.IO.Path]::GetFileName($_) } | Sort-Object) } catch { L ('DEL2-dir-enum ERR ' + $_.Exception.Message) }
  $dirA = @($dirFiles | Where-Object { $_ -like 'a*.bin' })
  $dirB = @($dirFiles | Where-Object { $_ -like 'b*.bin' })
  $dirOther = @($dirFiles | Where-Object { $_ -notlike 'a*.bin' -and $_ -notlike 'b*.bin' })
  L ('DEL2-dir-enum files=' + $dirFiles.Count + ' a_seen=' + $dirA.Count + ' b_seen=' + $dirB.Count + ' other=' + $dirOther.Count + ' list=' + ($dirFiles -join ','))
  try {
    $gi = @(Get-ChildItem -LiteralPath $Root -File -ErrorAction Stop | ForEach-Object { $_.Name } | Sort-Object)
    L ('DEL2-dir-enum-gci files=' + $gi.Count + ' list=' + ($gi -join ','))
  } catch { L ('DEL2-dir-enum-gci ERR ' + $_.Exception.Message) }

  $s3 = Snap 'snap3-final'

  # --- 7. verdict ---------------------------------------------------------------------------
  $delOk = ($aStill -eq 0)
  $bOk = ($bBad -eq 0 -and $bMatch -eq $bName.Count -and $bName.Count -gt 0)
  $dirOk = ($dirA.Count -eq 0 -and $dirB.Count -eq $bName.Count)
  $freeDelta = -1
  if ($s1.FreeB -ge 0 -and $s2.FreeB -ge 0) { $freeDelta = $s2.FreeB - $s1.FreeB }
  $freeRose = ($freeDelta -gt 0)
  $verdict = 'FAIL'
  if ($delOk -and $bOk -and $dirOk -and $freeRose) { $verdict = 'PASS' }
  L ('DEL2-summary createdA=' + $okA + ' createdB=' + $okB + ' deletedA=' + $delA +
     ' A_unreadable=' + $aGone + '/' + $aName.Count + ' A_still_openable=' + $aStill +
     ' B_match=' + $bMatch + '/' + $bName.Count + ' B_bad=' + $bBad +
     ' dir_a_seen=' + $dirA.Count + ' dir_b_seen=' + $dirB.Count +
     ' free_before=' + $s0.FreeB + ' free_after_create=' + $s1.FreeB + ' free_after_delete=' + $s2.FreeB +
     ' free_delta_delete=' + $freeDelta)
  L ('DEL2-verdict delete_ok=' + $(if($delOk){1}else{0}) + ' B_intact=' + $(if($bOk){1}else{0}) +
     ' dir_clean=' + $(if($dirOk){1}else{0}) + ' free_rose=' + $(if($freeRose){1}else{0}) + ' verdict=' + $verdict)
  L ('DEL2-end rc=0 total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
  Post $Log 'del2_log.txt'
  exit 0
} catch {
  L ('DEL2-exception ' + $_.Exception.Message)
  L ('DEL2-end rc=4 total_ms=' + [Math]::Round($swAll.Elapsed.TotalMilliseconds,1))
  Post $Log 'del2_log.txt'
  exit 4
}
