<#
  verify/task6_dir400_probe.ps1 —— task-6 客机操作门禁（400/1000 条目目录按名查找）

  判据本体（CreateFileW 直调；不用 System.IO 的打开路径，避免把用户态作态算进去）：
    · 在 StFS 卷上建 N 条目目录（f0.bin..fN-1.bin，N 默认 400）；
    · open 已有（100 次随机名）：必须 100/100 成功、mean/median 延迟过阈值、
      DirLkIdxN 的正向计数增长（快速路径真走 40 名字索引）、DirLkFallN/ErrN 不增长、
      SynIrpN 增量每 op 有界（退化回全链 dir_enum 会让它涨到约 100/op）；
    · open 不存在（100 次）：必须 100/100 ERROR_FILE_NOT_FOUND（2）、
      DirLkMissN 增长、FallN/ErrN 不增长、SynIrpN 每 op 有界（直接 NOT_FOUND）；
    · create 新文件（CREATE_NEW）+ 立刻重新打开：必须成功、延迟过阈值；
    · 退出码：0 = 门禁 PASS；1 = 门禁 FAIL；2 = 环境/卷/夹具错误；3 = 参数错。

  构建口径（必须先看）：
    · N=400 严格门**必须在 diag 件上跑**（`drvbuild.py --all --define STFS_WIN_TEST_DIAG_ON`）；
    · prod 产品件的 StfsWinDiagOn()==0，StfsWinDiag 直接早退 ⇒ DirLkIdxN/MissN/FallN/ErrN/SynIrpN
      不更新（读到陈旧/初值），严格门会判 FAIL —— 这是预期，不是 task-6 回归；
    · diag 件上 n==1 或每 64 次写一次键，100 次 open/miss 后等 DiagWaitMs 再读快照即可见增长。

  范围口径（2026-12-31）：
    · N=400 是 task-6 的硬门禁阈值（before 437–562ms/op 的历史口径见 README；
      b1344 prod 实测 N=400 open 约 3.1ms/op、miss 约 0.7ms/op）；
    · N=1000 属 **task-8** 观测范围（task-8 Phase2a 已把 40 dir 索引 rows 512→4096；1000 条目走索引，
      b1344 prod 实测 open≈158ms/op、miss≈78ms/op、create1≈478ms）。本脚本支持
      `-Sizes 400,1000` 记录该退化；但默认只跑 400（1000 的 create 约 4–5 分钟，
      不作为 task-6 门禁失败条件；1000 的正确性仍会检，性能只打 TASK8_SCOPE 标记供 task-8 A/B）。

  用法：
    powershell -NoProfile -ExecutionPolicy Bypass -File verify/task6_dir400_probe.ps1 -Root H:\
    powershell ... -File verify/task6_dir400_probe.ps1 -Root H:\ -Sizes 400,1000 -Out C:\stfs\task6_probe.txt
    powershell ... -File verify/task6_dir400_probe.ps1 -Root H:\ -KeepDir     # 保留夹具目录
#>
param(
  [string]$Root = '',
  [string]$Sizes = '400',
  [int]$OpenCount = 100,
  [int]$DiagWaitMs = 1500,
  [double]$MaxOpenMeanMs = 100.0,
  [double]$MaxOpenMedianMs = 100.0,
  [double]$MaxMissMeanMs = 100.0,
  [double]$MaxMissMedianMs = 100.0,
  [double]$MaxCreateOneMs = 1000.0,
  [double]$MaxOpenSynIrpPerOp = 15.0,
  [double]$MaxMissSynIrpPerOp = 4.0,
  [string]$Out = '',
  [string]$Tag = 't6',
  [switch]$KeepDir,
  [switch]$SkipStrictGate
)

$ErrorActionPreference = 'Continue'
$OutputEncoding = [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$script:lines = New-Object System.Collections.Generic.List[string]
function W([string]$m) { $script:lines.Add([string]$m) | Out-Null; Write-Output $m }
function Finish([int]$rc) {
  if ($Out) {
    try {
      $d = Split-Path -Parent $Out
      if ($d -and -not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
      [IO.File]::WriteAllLines($Out, $script:lines, (New-Object Text.UTF8Encoding($false)))
    } catch { W ('OUT-WRITE-ERR ' + $_.Exception.Message) }
  }
  exit $rc
}

# ---- 参数闸门：sizes = 正整数逗号列表 ----
$sizeList = @()
foreach ($s in ([string]$Sizes -split ',')) {
  $t = $s.Trim()
  if ($t -match '^[0-9]+$') { $n = [int]$t; if ($n -ge 2 -and $n -le 4096) { $sizeList += $n } }
}
if ($sizeList.Count -eq 0) { W 'BADARG -Sizes'; W 'TASK6-VERDICT=FAIL'; Finish 3 }
if ($OpenCount -lt 64) { W 'BADARG -OpenCount 必须 >=64（Diag 计数每 64 次才落一次键）'; W 'TASK6-VERDICT=FAIL'; Finish 3 }
if ($OpenCount -gt 1000) { W 'BADARG -OpenCount 过大'; W 'TASK6-VERDICT=FAIL'; Finish 3 }

$diagKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag'
$diagNames = @('FsdBuild','BuildProof','DirLkIdxN','DirLkMissN','DirLkFallN','DirLkErrN','DirLkErrRc','SynIrpN','RdN','BlockIoN','MapShardRdN','FlushCount','TxnCommits','DevWrN','WcWinOn','CgN','CgMs','CgShareOn')
function Get-Diag {
  $k = @{}
  try {
    $p = Get-ItemProperty -Path $diagKey -ErrorAction Stop
    foreach ($n in $diagNames) {
      if ($p.PSObject.Properties.Name -contains $n) {
        $v = $p.$n
        if ($v -is [int]) { $k[$n] = [int64]([int64]$v -band 0xFFFFFFFFL) }
        elseif ($v -is [long]) { $k[$n] = [int64]$v }
        else { $k[$n] = [string]$v }
      }
    }
  } catch { }
  return $k
}
function Diag-Kv($k) {
  $a = @()
  foreach ($n in $diagNames) { if ($k.ContainsKey($n)) { $a += ($n + '=' + $k[$n]) } }
  return ($a -join ' ')
}
function Delta-Of($a, $b, $n) {
  $x = 0; $y = 0
  if ($a.ContainsKey($n)) { $x = [int64]$a[$n] }
  if ($b.ContainsKey($n)) { $y = [int64]$b[$n] }
  return @{ delta = ($y - $x); has_after = $b.ContainsKey($n); after = $y; before = $x }
}

function Find-StfsRoot {
  $pref = @('H','F','G','E','D')
  $all = @() + $pref
  foreach ($c in [char[]](65..90)) { $l = [string]$c; if ($all -notcontains $l) { $all += $l } }
  foreach ($l in $all) {
    if (-not (Test-Path -LiteralPath ($l + ':\'))) { continue }
    try {
      $t = (& fsutil fsinfo volumeinfo ($l + ':') 2>&1 | Out-String)
      if ($t -match 'File System Name\s*:\s*StFS') { return ($l + ':\') }
    } catch { }
  }
  return ''
}

W ('=== TASK6 PROBE ' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + ' tag=' + $Tag + ' sizes=' + ($sizeList -join ',') + ' ===')
if ($Root) {
  if ($Root -match '^[A-Za-z]:\\?$') { $root = $Root.Substring(0, 2) + '\' }
  else { $root = $Root.TrimEnd('\') }
  if (-not (Test-Path -LiteralPath $root)) { W ('NO_ROOT ' + $Root); W 'TASK6-VERDICT=FAIL'; Finish 2 }
} else {
  $root = Find-StfsRoot
  if (-not $root) { W 'NO_STFS_VOLUME（fsutil 扫 A–Z 无 StFS）'; W 'TASK6-VERDICT=FAIL'; Finish 2 }
}
W ('ROOT=' + $root)
$drvImg = 'NA'; $sha = 'NA'
try {
  $ip = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\stfs' -ErrorAction Stop).ImagePath
  if ($ip) {
    $dp = [string]$ip
    if ($dp -match '^\\SystemRoot\\') { $dp = $env:SystemRoot + '\' + $dp.Substring(12) }
    elseif ($dp -match '^System32\\') { $dp = $env:SystemRoot + '\' + $dp }
    $dp = $dp -replace '^\\\?\?\\', ''
    if (Test-Path -LiteralPath $dp) { $drvImg = $dp; $sha = (Get-FileHash -LiteralPath $dp -Algorithm SHA256).Hash }
  }
} catch { }
W ('DRIVER_IMAGE=' + $drvImg)
W ('DRIVER_SHA256=' + $sha)
$d0 = Get-Diag
W ('DIAG_INIT ' + (Diag-Kv $d0))

Add-Type -TypeDefinition @'
using System;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
public static class Task6Ops {
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern IntPtr CreateFileW(string n, uint a, uint s, IntPtr sa, uint cd, uint f, IntPtr t);
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool CloseHandle(IntPtr h);
  static string F(double v) { return v.ToString("0.00", CultureInfo.InvariantCulture); }
  static string Stats(double[] t, double totalMs, string tail) {
    double sum = 0;
    for (int i = 0; i < t.Length; i++) { sum += t[i]; }
    Array.Sort(t);
    double mean = (t.Length > 0) ? (sum / t.Length) : 0;
    double med = (t.Length > 0) ? t[t.Length / 2] : 0;
    double p95 = (t.Length > 0) ? t[Math.Min(t.Length - 1, (int)Math.Floor(0.95 * (t.Length - 1)))] : 0;
    return "total_ms=" + F(totalMs) + " mean_ms=" + F(mean) + " median_ms=" + F(med) + " p95_ms=" + F(p95) + " " + tail;
  }
  public static string CreateMany(string dir, int n) {
    int ok = 0; int firstErr = 0;
    System.Diagnostics.Stopwatch sw = System.Diagnostics.Stopwatch.StartNew();
    for (int i = 0; i < n; i++) {
      string p = Path.Combine(dir, "f" + i + ".bin");
      IntPtr h = CreateFileW(p, 0x40000000u, 0u, IntPtr.Zero, 1u, 0x80u, IntPtr.Zero);
      if (h.ToInt64() == -1) { int e = Marshal.GetLastWin32Error(); if (firstErr == 0) { firstErr = e; } }
      else { CloseHandle(h); ok++; }
    }
    sw.Stop();
    return "total_ms=" + F(sw.Elapsed.TotalMilliseconds) + " ms_per=" + F(sw.Elapsed.TotalMilliseconds / Math.Max(1, n)) + " ok=" + ok + "/" + n + " first_err=" + firstErr;
  }
  public static string OpenExisting(string dir, int n, int count) {
    Random r = new Random(12345);
    double[] t = new double[count]; int ok = 0; int firstErr = 0;
    System.Diagnostics.Stopwatch sw = System.Diagnostics.Stopwatch.StartNew();
    for (int i = 0; i < count; i++) {
      int k = r.Next(n);
      string p = Path.Combine(dir, "f" + k + ".bin");
      long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
      IntPtr h = CreateFileW(p, 0x80000000u, 7u, IntPtr.Zero, 3u, 0x80u, IntPtr.Zero);
      long t1 = System.Diagnostics.Stopwatch.GetTimestamp();
      if (h.ToInt64() != -1) { CloseHandle(h); ok++; }
      else { int e = Marshal.GetLastWin32Error(); if (firstErr == 0) { firstErr = e; } }
      t[i] = (double)(t1 - t0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency;
    }
    sw.Stop();
    return Stats(t, sw.Elapsed.TotalMilliseconds, "ok=" + ok + "/" + count + " first_err=" + firstErr);
  }
  public static string OpenMissing(string dir, int count) {
    double[] t = new double[count]; int miss = 0; int bad = 0; int firstErr = 0;
    System.Diagnostics.Stopwatch sw = System.Diagnostics.Stopwatch.StartNew();
    for (int i = 0; i < count; i++) {
      string p = Path.Combine(dir, "missing_" + i + ".bin");
      long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
      IntPtr h = CreateFileW(p, 0x80000000u, 7u, IntPtr.Zero, 3u, 0x80u, IntPtr.Zero);
      long t1 = System.Diagnostics.Stopwatch.GetTimestamp();
      if (h.ToInt64() != -1) { CloseHandle(h); bad++; }
      else { int e = Marshal.GetLastWin32Error(); if (e == 2 || e == 3) { miss++; } else { bad++; if (firstErr == 0) { firstErr = e; } } }
      t[i] = (double)(t1 - t0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency;
    }
    sw.Stop();
    return Stats(t, sw.Elapsed.TotalMilliseconds, "notfound=" + miss + "/" + count + " bad=" + bad + " first_err=" + firstErr);
  }
  public static string CreateOne(string path) {
    int err = 0;
    System.Diagnostics.Stopwatch sw = System.Diagnostics.Stopwatch.StartNew();
    IntPtr h = CreateFileW(path, 0x40000000u, 0u, IntPtr.Zero, 1u, 0x80u, IntPtr.Zero);
    if (h.ToInt64() == -1) { err = Marshal.GetLastWin32Error(); }
    else { CloseHandle(h); }
    sw.Stop();
    return "ms=" + F(sw.Elapsed.TotalMilliseconds) + " err=" + err;
  }
  public static string OpenOne(string path) {
    System.Diagnostics.Stopwatch sw = System.Diagnostics.Stopwatch.StartNew();
    IntPtr h = CreateFileW(path, 0x80000000u, 7u, IntPtr.Zero, 3u, 0x80u, IntPtr.Zero);
    sw.Stop();
    if (h.ToInt64() == -1) { return "fail err=" + Marshal.GetLastWin32Error() + " ms=" + F(sw.Elapsed.TotalMilliseconds); }
    CloseHandle(h);
    return "ok ms=" + F(sw.Elapsed.TotalMilliseconds);
  }
}
'@

function Get-Stat([string]$s, [string]$key) {
  $m = [regex]::Match($s, ("\b" + $key + "=([0-9]+(?:\.[0-9]+)?)"))
  if ($m.Success) { return [double]::Parse($m.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture) }
  return -1.0
}

$gateFails = New-Object System.Collections.Generic.List[string]
$task8Notes = New-Object System.Collections.Generic.List[string]
$setupFail = $false

foreach ($N in $sizeList) {
  $stamp = (Get-Date -Format 'HHmmss')
  $dir = Join-Path $root ("task6_" + $Tag + "_" + $N + "_" + $stamp)
  try { New-Item -ItemType Directory -Force -Path $dir | Out-Null } catch { W ('N=' + $N + ' MKDIR_FAIL ' + $_.Exception.Message); $setupFail = $true; continue }
  if (-not (Test-Path -LiteralPath $dir)) { W ('N=' + $N + ' MKDIR_MISSING ' + $dir); $setupFail = $true; continue }
  W ("DIR N=$N path=$dir")
  $isGate = ($N -eq 400 -and -not $SkipStrictGate)
  $cp = [Task6Ops]::CreateMany($dir, $N)
  W ("N=$N CREATE $cp")
  Start-Sleep -Milliseconds $DiagWaitMs

  $b0 = Get-Diag
  $ex = [Task6Ops]::OpenExisting($dir, $N, $OpenCount)
  Start-Sleep -Milliseconds $DiagWaitMs
  $b1 = Get-Diag
  W ("N=$N OPEN_EXIST $ex")
  $dIdx = Delta-Of $b0 $b1 'DirLkIdxN'
  $dSyn = Delta-Of $b0 $b1 'SynIrpN'
  $dFall = Delta-Of $b0 $b1 'DirLkFallN'
  $dErr = Delta-Of $b0 $b1 'DirLkErrN'
  W ("N=$N OPEN_EXIST_DIAG dDirLkIdxN=" + $dIdx.delta + " dSynIrpN=" + $dSyn.delta + " dDirLkFallN=" + $dFall.delta + " dDirLkErrN=" + $dErr.delta + " hasIdxAfter=" + $dIdx.has_after)

  $b2 = Get-Diag
  $ms = [Task6Ops]::OpenMissing($dir, $OpenCount)
  Start-Sleep -Milliseconds $DiagWaitMs
  $b3 = Get-Diag
  W ("N=$N OPEN_MISS $ms")
  $dMiss = Delta-Of $b2 $b3 'DirLkMissN'
  $dSynM = Delta-Of $b2 $b3 'SynIrpN'
  $dFallM = Delta-Of $b2 $b3 'DirLkFallN'
  $dErrM = Delta-Of $b2 $b3 'DirLkErrN'
  W ("N=$N OPEN_MISS_DIAG dDirLkMissN=" + $dMiss.delta + " dSynIrpN=" + $dSynM.delta + " dDirLkFallN=" + $dFallM.delta + " dDirLkErrN=" + $dErrM.delta + " hasMissAfter=" + $dMiss.has_after)

  $newPath = Join-Path $dir 'new1.bin'
  $cr = [Task6Ops]::CreateOne($newPath)
  $opNew = [Task6Ops]::OpenOne($newPath)
  W ("N=$N CREATE_NEW $cr REOPEN $opNew")

  $okExist = ($ex -match ('ok=' + $OpenCount + '/' + $OpenCount))
  $meanEx = Get-Stat $ex 'mean_ms'; $medEx = Get-Stat $ex 'median_ms'
  $okMiss = ($ms -match ('notfound=' + $OpenCount + '/' + $OpenCount)) -and ($ms -match 'bad=0')
  $meanMs = Get-Stat $ms 'mean_ms'; $medMs = Get-Stat $ms 'median_ms'
  $okCreate = ($cr -match 'err=0') -and ($opNew -match '^ok')
  $createMs = Get-Stat $cr 'ms'

  if (-not $okExist) { if ($isGate) { $gateFails.Add("N=$N open existing not all ok") } else { $gateFails.Add("N=$N open existing correctness") } }
  if (-not $okMiss)  { $gateFails.Add("N=$N open missing not all ERROR_FILE_NOT_FOUND") }
  if (-not $okCreate) { $gateFails.Add("N=$N create_new/reopen failed") }

  if ($isGate) {
    if ($ex -match 'first_err=0') { } else { $gateFails.Add("N=$N open existing first_err != 0") }
    if ($meanEx -lt 0 -or $meanEx -gt $MaxOpenMeanMs) { $gateFails.Add(("N=$N open existing mean=" + $meanEx + "ms > " + $MaxOpenMeanMs)) }
    if ($medEx -lt 0 -or $medEx -gt $MaxOpenMedianMs) { $gateFails.Add(("N=$N open existing median=" + $medEx + "ms > " + $MaxOpenMedianMs)) }
    if ($meanMs -lt 0 -or $meanMs -gt $MaxMissMeanMs) { $gateFails.Add(("N=$N open missing mean=" + $meanMs + "ms > " + $MaxMissMeanMs)) }
    if ($medMs -lt 0 -or $medMs -gt $MaxMissMedianMs) { $gateFails.Add(("N=$N open missing median=" + $medMs + "ms > " + $MaxMissMedianMs)) }
    if ($createMs -lt 0 -or $createMs -gt $MaxCreateOneMs) { $gateFails.Add(("N=$N create_new ms=" + $createMs + " > " + $MaxCreateOneMs)) }
    if (-not $dIdx.has_after -or $dIdx.delta -le 0) { $gateFails.Add(("N=$N DirLkIdxN not increased (has=" + $dIdx.has_after + " delta=" + $dIdx.delta + "; prod 件诊断键不更新，须用 diag 件)")) }
    if (-not $dMiss.has_after -or $dMiss.delta -le 0) { $gateFails.Add(("N=$N DirLkMissN not increased (has=" + $dMiss.has_after + " delta=" + $dMiss.delta + "; prod 件诊断键不更新，须用 diag 件)")) }
    if ($dFall.delta -ne 0 -or $dFallM.delta -ne 0) { $gateFails.Add(("N=$N DirLkFallN delta != 0 (" + $dFall.delta + "," + $dFallM.delta + ")")) }
    if ($dErr.delta -ne 0 -or $dErrM.delta -ne 0) { $gateFails.Add(("N=$N DirLkErrN delta != 0 (" + $dErr.delta + "," + $dErrM.delta + ")")) }
    if ($dSyn.delta -gt ($MaxOpenSynIrpPerOp * $OpenCount)) { $gateFails.Add(("N=$N open existing SynIrpN delta=" + $dSyn.delta + " > " + ($MaxOpenSynIrpPerOp * $OpenCount))) }
    if ($dSynM.delta -gt ($MaxMissSynIrpPerOp * $OpenCount)) { $gateFails.Add(("N=$N open missing SynIrpN delta=" + $dSynM.delta + " > " + ($MaxMissSynIrpPerOp * $OpenCount))) }
    if ((-not $dIdx.has_after -or $dIdx.delta -le 0) -and (-not $dMiss.has_after -or $dMiss.delta -le 0)) {
      W ("N=$N HINT 计数未增长：若当前是 prod 件（StfsWinDiagOn()==0）属预期；本门禁须在 diag 件上跑")
    }
    W ("N=$N GATE400 " + $(if (($gateFails | Where-Object { $_ -like ("N=" + $N + " *") }).Count -eq 0) { 'PASS' } else { 'FAIL' }))
  } elseif ($N -ne 400) {
    $task8Notes.Add(("N=$N TASK8_SCOPE open_exist_mean_ms=" + $meanEx + " open_miss_mean_ms=" + $meanMs + " create1_ms=" + $createMs))
    W ("N=$N TASK8_SCOPE=1 （task-8 Phase2a 起 40 dir 索引 rows=4096 ⇒ 1000 条目走索引；此处只记观测值，不作 task-6 门禁失败项）")
    W ("N=$N OPEN_EXIST_PERF mean_ms=$meanEx median_ms=$medEx")
    W ("N=$N OPEN_MISS_PERF mean_ms=$meanMs median_ms=$medMs")
    if ($meanEx -gt $MaxOpenMeanMs -or $meanMs -gt $MaxMissMeanMs) { W ("N=$N TASK8_PERF_WARN 超出 task-6 400 阈值（属 task-8）") }
  }

  if ($KeepDir) { W ("N=$N KEEP_DIR=$dir") }
  else {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    try { Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction Stop } catch { W ("N=$N CLEANUP_WARN " + $_.Exception.Message) }
    $sw.Stop()
    W ("N=$N CLEANUP ms=" + [math]::Round($sw.Elapsed.TotalMilliseconds,1) + " left=" + @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue).Count)
  }
}

$verdict = 'PASS'
if ($setupFail -or $gateFails.Count -gt 0) { $verdict = 'FAIL' }
foreach ($f in $gateFails) { W ('GATE_FAIL ' + $f) }
foreach ($n in $task8Notes) { W ('TASK8_NOTE ' + $n) }
W ('TASK6-VERDICT=' + $verdict)
if ($verdict -eq 'PASS') { Finish 0 }
if ($setupFail -and $gateFails.Count -eq 0) { Finish 2 }
Finish 1
