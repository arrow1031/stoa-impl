<#
  task12_subdir_open_probe.ps1 —— task-12 的最小复现探针（客机侧，独立可跑）

  为什么存在（2026-12-16 收割轮 §1 task-12）：
    上一版探针（rep12.ps1）用 Get-Volume 找卷，而 **Get-Volume 看不到 StFS 卷**
    （本轮客机 VOLCOUNT=7，N: 不在其中）⇒ 整个脚本走 NO_STFS_LETTER_SKIP_TESTS，
    用例一条没跑。那等于「判据没打」，不是「通过」。
    ⇒ 本脚本三条通道找卷，**每条都留读数**；找不到就红着退，不许静默跳过。

  找卷的三条通道（都不经 PowerShell 的 CIM/WMI 卷提供者）：
    P1  wmic logicaldisk get DeviceID,FileSystem,VolumeName   —— FileSystem=StFS 即命中
    P2  fsutil fsinfo volumeinfo <L>:                          —— "File System Name : StFS" 即命中
    P3  cmd 的 dir + vol（盘符路径解析，不经 CIM）              —— dir rc=0 且卷标含 STFS 即命中
    （P3 里 dir 只证明「这个盘符能进」，vol 才给出卷身份；两者合用才算命中。）

  判据本体（CreateFileW 直调，不走 System.IO）：
    · 子目录里的既有文件按名打开（OPEN_EXISTING）不得 rc=87（ERROR_INVALID_PARAMETER）；
    · 子目录新建、深层 a\b\d.txt 新建、目录句柄（FILE_FLAG_BACKUP_SEMANTICS）可开；
    · 打开不存在的文件必须 rc=2（ERROR_FILE_NOT_FOUND），**不许**是 87。
    每条 CASE 打印 result=OK|FAIL，任一 FAIL ⇒ 退出码 1。

  用法：
    powershell -NoProfile -ExecutionPolicy Bypass -File task12_subdir_open_probe.ps1
    powershell ... -File task12_subdir_open_probe.ps1 -Letter N -Out D:\OUT\task12.txt
    powershell ... -File task12_subdir_open_probe.ps1 -Mode find        # 只找卷

  退出码：0=全绿 / 1=有用例失败 / 2=**没找到卷**（红；三条通道的读数都打印） / 3=参数错
#>
param(
  [string]$Letter = '',
  [ValidateSet('auto', 'find', 'probe')][string]$Mode = 'auto',
  [string]$Out = ''
)

$ErrorActionPreference = 'Continue'
$OutputEncoding = [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)

$script:lines = New-Object System.Collections.Generic.List[string]
function W([string]$m) {
  $script:lines.Add([string]$m) | Out-Null
  Write-Output $m
}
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

W ('=== task12 probe start ' + (Get-Date).ToString('s') + ' host=' + $env:COMPUTERNAME + ' ps=' + $PSVersionTable.PSVersion.ToString() + ' ===')

# ---------------------------------------------------------------- 三条找卷通道
$script:tried = @{}
$script:order = @()

function Note([string]$k, [string]$v) {
  $script:tried[$k] = $v
  $script:order += $k
}

function FindByWmic {
  $rows = @()
  $errs = ''
  try {
    $out = @(& cmd /c 'wmic logicaldisk get DeviceID,FileSystem,VolumeName,Size /format:csv 2>&1')
    foreach ($ln in $out) {
      $t = ([string]$ln).Trim()
      if (-not $t) { continue }
      if ($t -match '^Node,') { continue }
      $p = $t.Split(',')
      if ($p.Count -lt 5) { continue }
      $rows += [pscustomobject]@{
        letter = ([string]$p[1]).Trim()
        fs     = ([string]$p[2]).Trim()
        label  = ([string]$p[3]).Trim()
        size   = ([string]$p[4]).Trim()
      }
    }
  } catch { $errs = $_.Exception.Message }
  $hit = @($rows | Where-Object { $_.fs -match '^StFS' })
  $seen = @($rows | ForEach-Object { $_.letter + '/' + $_.fs + '/' + $_.label })
  Note 'P1' ('rows=' + $rows.Count + ' hit=' + $hit.Count + ' [' + ($seen -join ' ; ') + ']' + $(if ($errs) { ' err=' + $errs } else { '' }))
  foreach ($h in $hit) { W ('P1-HIT ' + $h.letter + ' fs=' + $h.fs + ' label=' + $h.label + ' size=' + $h.size) }
  return @($hit | ForEach-Object { ([string]$_.letter).TrimEnd(':').ToUpper() })
}

function ExistingLetters {
  $ls = @()
  foreach ($c in ([char[]](65..90))) {
    $L = [string]$c
    try { if (Test-Path -LiteralPath ($L + ':\')) { $ls += $L } } catch { }
  }
  return @($ls | Sort-Object -Unique)
}

function FsNameOf([string]$L) {
  # fsutil 直问：返回 "File System Name : StFS" 里那个名字；读不到返回空串。
  $fs = ''
  try {
    $t = (@(& cmd /c ('fsutil fsinfo volumeinfo ' + $L + ': 2>&1')) -join ' ')
    $m = [regex]::Match($t, 'File System Name\s*:\s*(\S+)')
    if ($m.Success) { $fs = $m.Groups[1].Value }
  } catch { }
  return $fs
}

function FindByFsutil([string[]]$letters) {
  $hit = @()
  $seen = @()
  foreach ($L in $letters) {
    $fs = FsNameOf $L
    $seen += ($L + '=' + $fs)
    if ($fs -match '^StFS') { $hit += $L; W ('P2-HIT ' + $L + ': fs=' + $fs) }
  }
  Note 'P2' ('letters=' + $letters.Count + ' hit=' + $hit.Count + ' [' + ($seen -join ' ; ') + ']')
  return $hit
}

function FindByCmdDir([string[]]$letters) {
  $hit = @()
  $seen = @()
  foreach ($L in $letters) {
    $rc = 9
    try { & cmd /c ('dir /a /b ' + $L + ':\ >nul 2>&1'); $rc = $LASTEXITCODE } catch { $rc = 9 }
    $vol = ''
    try { $vol = (((@(& cmd /c ('vol ' + $L + ': 2>&1'))) -join ' ').Trim() -replace '\s+', ' ') } catch { }
    $seen += ($L + ':dir_rc=' + $rc + ':vol=[' + $vol + ']')
    if ($rc -eq 0 -and $vol -match 'STFS') { $hit += $L; W ('P3-HIT ' + $L + ': ' + $vol) }
  }
  Note 'P3' ('letters=' + $letters.Count + ' hit=' + $hit.Count + ' [' + ($seen -join ' ; ') + ']')
  return $hit
}

function ResolveStfsLetter {
  if ($Letter) {
    $L = ([string]$Letter).Trim().TrimEnd(':', '\').ToUpper()
    if ($L.Length -gt 1) { $L = $L.Substring(0, 1) }
    $fs = FsNameOf $L
    W ('LETTER-ARG ' + $L + ': fs=' + $fs)
    if ($fs -match '^StFS') { Note 'ARG' ('accepted ' + $L); return $L }
    W ('LETTER-ARG-REJECT ' + $L + ': 显式盘符不是 StFS（fs=[' + $fs + ']）⇒ 继续走三条通道')
    Note 'ARG' ('rejected ' + $L + ' fs=[' + $fs + ']')
  }
  $letters = ExistingLetters
  W ('EXISTING-LETTERS ' + ($letters -join ''))
  $by = @{}
  foreach ($h in @(FindByWmic)) { $by[$h] = $true }
  if ($by.Count -eq 0) { foreach ($h in @(FindByFsutil $letters)) { $by[$h] = $true } }
  else { Note 'P2' ('skipped: P1 已命中（' + (@($by.Keys) -join ',') + '）') }
  if ($by.Count -eq 0) { foreach ($h in @(FindByCmdDir $letters)) { $by[$h] = $true } }
  else { Note 'P3' ('skipped: 已命中（' + (@($by.Keys) -join ',') + '）') }
  if ($by.Count -eq 0) { return '' }
  return (@($by.Keys | Sort-Object)[0])
}

W '--- 找卷（三条通道，命中即止；未跑的通道也会留一行读数）'
$V = ResolveStfsLetter
foreach ($k in $script:order) { W ('TRIED-' + $k + '=' + $script:tried[$k]) }

if (-not $V) {
  W 'TASK12-VOL=RED'
  W 'TASK12-VOLWHY=没找到 StFS 卷：三条通道都没命中。上面 TRIED-P1/P2/P3 是它们各自的原始读数（不是"没跑"）。'
  W 'TASK12-NEXT=用 -Letter <盘符> 显式指定；或先确认卷已挂上（wmic logicaldisk 里应有 FileSystem=StFS）'
  W ('=== task12 probe end rc=2 ' + (Get-Date).ToString('s') + ' ===')
  Finish 2
}
$ROOT = $V + ':\'
W ('TASK12-VOL=FOUND ' + $V + ':')

if ($Mode -eq 'find') {
  W ('=== task12 probe end rc=0 (find only) ' + (Get-Date).ToString('s') + ' ===')
  Finish 0
}

# ------------------------------------------------------- CreateFileW 直调（最小件）
$cs = @'
using System;
using System.Runtime.InteropServices;
public class K32T12 {
  [DllImport("kernel32", SetLastError=true, CharSet=CharSet.Unicode)]
  public static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sa,
                                          uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32", SetLastError=true, CharSet=CharSet.Unicode)]
  public static extern bool CreateDirectoryW(string name, IntPtr sa);
  [DllImport("kernel32", SetLastError=true)]
  public static extern bool WriteFile(IntPtr h, byte[] buf, uint n, out uint wrote, IntPtr ov);
  [DllImport("kernel32", SetLastError=true)]
  public static extern bool CloseHandle(IntPtr h);
}
'@
$typeOk = $false
try { Add-Type -TypeDefinition $cs -ErrorAction Stop; $typeOk = $true } catch { W ('ADDTYPE-ERR ' + $_.Exception.Message) }
if (-not $typeOk) { W 'TASK12-VERDICT=RED (Add-Type 失败：CreateFileW 直调跑不了)'; Finish 1 }

$GENERIC_READ  = [uint32]0x80000000
$GENERIC_WRITE = [uint32]0x40000000
$SHARE_ALL     = [uint32]0x7
$OPEN_EXISTING = [uint32]3
$CREATE_NEW    = [uint32]1
$CREATE_ALWAYS = [uint32]2
$ATTR_NORMAL   = [uint32]0x80
$FLAG_BACKUP   = [uint32]0x02000000

function ErrText([int]$e) {
  try { return ([ComponentModel.Win32Exception]::new($e)).Message } catch { return '' }
}
function ProcName([IntPtr]$h) { return $h.ToInt64() }
function CloseIf([IntPtr]$h) {
  if (($h.ToInt64() -ne -1) -and ($h -ne [IntPtr]::Zero)) { [void][K32T12]::CloseHandle($h) }
}

$script:fails = 0
function Case([string]$name, [IntPtr]$h, [bool]$ok, [string]$detail) {
  $rs = 'FAIL'
  if ($ok) { $rs = 'OK' }
  if (-not $ok) { $script:fails = $script:fails + 1 }
  W ('CASE ' + $name + ' | result=' + $rs + ' | handle=' + (ProcName $h) + ' | ' + $detail)
  CloseIf $h
}

# 前置：用 Win32 建目录与初始文件（不用 System.IO，保持"直调"口径）
$a = $ROOT + 'task12a'
$deep = $a + '\b'
foreach ($d in @($a, $deep)) {
  $exists = Test-Path -LiteralPath $d
  if (-not $exists) {
    $h = [K32T12]::CreateFileW($d, $GENERIC_READ, $SHARE_ALL, [IntPtr]::Zero, $OPEN_EXISTING, $FLAG_BACKUP, [IntPtr]::Zero)
    $e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    CloseIf $h
    $mk = [K32T12]::CreateDirectoryW($d, [IntPtr]::Zero)
    $emk = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    $exists = Test-Path -LiteralPath $d
    W ('SETUP-MKDIR ' + $d + ' | open_dir_lasterr=' + $e + ' | mkdir_ok=' + $mk + ' err=' + $emk + ' (' + (ErrText $emk) + ') | exists=' + $exists)
  } else {
    W ('SETUP-MKDIR ' + $d + ' | already-exists')
  }
}

$payload = [Text.Encoding]::UTF8.GetBytes('hello-subdir-12')
$bTxt = $a + '\b.txt'
$hset = [K32T12]::CreateFileW($bTxt, $GENERIC_WRITE, [uint32]0, [IntPtr]::Zero, $CREATE_ALWAYS, $ATTR_NORMAL, [IntPtr]::Zero)
if ($hset.ToInt64() -eq -1) {
  $e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
  W ('SETUP-WRITE-OPEN-FAIL ' + $bTxt + ' | lasterr=' + $e + ' (' + (ErrText $e) + ')')
} else {
  $wrote = [uint32]0
  $okw = [K32T12]::WriteFile($hset, $payload, [uint32]$payload.Length, [ref]$wrote, [IntPtr]::Zero)
  $e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
  W ('SETUP-WRITE ' + $bTxt + ' | ok=' + $okw + ' wrote=' + $wrote + ' lasterr=' + $e)
  [void][K32T12]::CloseHandle($hset)
}

W '--- 用例（CreateFileW 直调）'

# ① 子目录既有文件按名打开：判据要的就是这一条（历史上 rc=87）
$h = [K32T12]::CreateFileW($bTxt, $GENERIC_READ, $SHARE_ALL, [IntPtr]::Zero, $OPEN_EXISTING, $ATTR_NORMAL, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
Case 'open-existing-subdir-file' $h ((($h.ToInt64() -ne -1)) -and ($e -ne 87)) ('path=' + $bTxt + ' lasterr=' + $e + ' (' + (ErrText $e) + ') rc87=' + ($e -eq 87))

# ② 子目录新建文件
$h = [K32T12]::CreateFileW(($a + '\c.txt'), $GENERIC_WRITE, [uint32]0, [IntPtr]::Zero, $CREATE_ALWAYS, $ATTR_NORMAL, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
Case 'create-new-subdir-file' $h ($h.ToInt64() -ne -1) ('path=' + $a + '\c.txt lasterr=' + $e)

# ③ 深层两级子目录新建（a\b\d.txt）
$h = [K32T12]::CreateFileW(($deep + '\d.txt'), $GENERIC_WRITE, [uint32]0, [IntPtr]::Zero, $CREATE_NEW, $ATTR_NORMAL, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
Case 'create-new-nested2-file' $h ((($h.ToInt64() -ne -1)) -or ($e -eq 183)) ('path=' + $deep + '\d.txt lasterr=' + $e + ' (183=已存在也算可达)')

# ④ 目录句柄（FILE_FLAG_BACKUP_SEMANTICS 才能开目录）
$h = [K32T12]::CreateFileW($a, $GENERIC_READ, $SHARE_ALL, [IntPtr]::Zero, $OPEN_EXISTING, $FLAG_BACKUP, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
Case 'open-subdir-as-directory-handle' $h ($h.ToInt64() -ne -1) ('path=' + $a + ' lasterr=' + $e)

# ⑤ 不存在的文件：必须是 2（找不到），不是 87（参数错）
$h = [K32T12]::CreateFileW(($ROOT + 'task12-nofile.dat'), $GENERIC_READ, $SHARE_ALL, [IntPtr]::Zero, $OPEN_EXISTING, $ATTR_NORMAL, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
Case 'open-missing-file-expect-2' $h ((($h.ToInt64() -eq -1)) -and ($e -eq 2)) ('lasterr=' + $e + ' （期望 2=ERROR_FILE_NOT_FOUND；87=ERROR_INVALID_PARAMETER 即复现）')

# 附：卷根新建 + dir 复核（不参与判据，只作旁证）
$h = [K32T12]::CreateFileW(($ROOT + 'task12-root.txt'), $GENERIC_WRITE, [uint32]0, [IntPtr]::Zero, $CREATE_ALWAYS, $ATTR_NORMAL, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
Case 'aux-create-root-file' $h ($h.ToInt64() -ne -1) ('lasterr=' + $e)
try { W ('DIR-A | ' + (((@(& cmd /c ('dir /a ' + $a + ' 2>&1'))) -join ' | '))) } catch { }

W ('TASK12-CASES fails=' + $script:fails)
if ($script:fails -eq 0) {
  W 'TASK12-VERDICT=GREEN'
  W ('=== task12 probe end rc=0 ' + (Get-Date).ToString('s') + ' ===')
  Finish 0
} else {
  W ('TASK12-VERDICT=RED fails=' + $script:fails)
  W ('=== task12 probe end rc=1 ' + (Get-Date).ToString('s') + ' ===')
  Finish 1
}
