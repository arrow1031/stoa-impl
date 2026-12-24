<#
  clear_stfsdiag_after_load.ps1 —— task-132 的客机侧一步：**新驱动加载之后再清一次 StFSDiag**

  为什么需要（2026-12-16 收割轮）：换件后 FsdBuild 读到 969（上一版的号），本轮真值 1002。
  原因是那个键**跨启动持久**：旧驱动在关机时把自己的自证值刷进 hive，删键时它还没关完，
  于是"先删再信"这条纪律在时间顺序上就不成立。
  ⇒ 顺序必须是：换件(离线) → 起机(新驱动加载) → **再清一次键** → 再读。

  这一环做什么（只动诊断键，不动产品路径）：
    ① 确认 stfs 服务在跑（STATE 4 RUNNING）+ 映像路径/sha/proof（内嵌凭据，来自文件不是键）；
    ② **快照**删除前的 StFSDiag 值（这是"旧驱动残留 vs 新驱动自写"的唯一现场证据）；
    ③ 删掉 HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag 整支；
    ④ 复核确实没了；⑤ 告诉你下一步（挂一次卷再读，读到的就只可能来自新驱动）。

  用法（客机内，管理员）：
    powershell -NoProfile -ExecutionPolicy Bypass -File clear_stfsdiag_after_load.ps1
    powershell ... -File clear_stfsdiag_after_load.ps1 -ExpectSha <签后 sha256> -Out C:\stfs\clear.txt

  退出码：0 = 键已清干净 / 1 = 服务没跑 或 键还在 / 2 = 参数错
#>
param(
  [string]$ExpectSha = '',
  [string]$Out = ''
)

$ErrorActionPreference = 'Continue'
$OutputEncoding = [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)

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

$KEY = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag'
$DIAG = 'HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag'

W ('=== clear-diag start ' + (Get-Date).ToString('s') + ' host=' + $env:COMPUTERNAME + ' who=' + ([string](& whoami 2>&1)) + ' ===')

# ① 服务与映像
$state = 'unknown'
try {
  $q = @(& sc.exe query stfs 2>&1) -join ' '
  $m = [regex]::Match($q, 'STATE\s*:\s*\d+\s+(\w+)')
  if ($m.Success) { $state = $m.Groups[1].Value }
  W ('SERVICE stfs state=' + $state + ' raw=' + ($q -replace '\s+', ' '))
} catch { W ('SERVICE query fail: ' + $_.Exception.Message) }
if ($state -ne 'RUNNING') {
  W 'CLEARDIAG-VERDICT=RED（服务没在跑：新驱动还没加载，此时清键没有意义，也不该当作"新驱动自证"）'
  W ('=== clear-diag end rc=1 ' + (Get-Date).ToString('s') + ' ===')
  Finish 1
}

$ip = ''
try { $ip = [string](Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\stfs' -ErrorAction Stop).ImagePath } catch { }
$p = $ip
if ([string]::IsNullOrWhiteSpace($p)) { $p = Join-Path $env:SystemRoot 'System32\drivers\stfs.sys' }
else {
  $p = $p.Trim() -replace '^\\\?\?\\', '' -replace '^\\SystemRoot\\', ($env:SystemRoot + '\')
  if ($p -notmatch '^[A-Za-z]:') { $p = Join-Path $env:SystemRoot $p }
}
$sha = ''
$proof = ''
if (Test-Path -LiteralPath $p) {
  $sha = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower()
  try {
    $bytes = [IO.File]::ReadAllBytes($p)
    foreach ($off in @(0, 1)) {
      $n = $bytes.Length - $off
      if ($n -le 1) { continue }
      $txt = [Text.Encoding]::Unicode.GetString($bytes, $off, $n - ($n % 2))
      $mm = [regex]::Match($txt, 'b[0-9]+-[0-9a-f]{16}')
      if ($mm.Success -and -not $proof) { $proof = $mm.Value }
    }
  } catch { W ('PROOF-SCAN-ERR ' + $_.Exception.Message) }
}
W ('IMAGE path=' + $p + ' sha=' + $sha + ' proof=' + $proof)
if ($ExpectSha -and ($sha -ne $ExpectSha.ToLower())) {
  W ('SHA-MISMATCH 期望=' + $ExpectSha.ToLower() + ' 实际=' + $sha + ' ⇒ 装错件，先别清键（先修件）')
  W ('=== clear-diag end rc=1 ' + (Get-Date).ToString('s') + ' ===')
  Finish 1
}

# ② 删前快照（现场证据：这些值是谁写的）
$before = @()
try {
  $vals = Get-ItemProperty -LiteralPath $KEY -ErrorAction Stop
  foreach ($n in $vals.PSObject.Properties.Name) {
    if ($n -like 'PS*') { continue }
    $before += ($n + '=' + [string]$vals.$n)
  }
} catch { W ('SNAPSHOT none（键本来就不存在）: ' + $_.Exception.Message) }
W ('BEFORE count=' + $before.Count)
foreach ($b in $before) { W ('BEFORE-VAL ' + $b) }

# ③ 删整支（FSD 与 provider 共用这一个键；两侧的自证值一起清）
$rc = 9
try { $null = @(& reg.exe delete $DIAG /f 2>&1); $rc = $LASTEXITCODE } catch { }
W ('DELETE rc=' + $rc)

# ④ 复核
$still = $true
try { $null = @(& reg.exe query $DIAG 2>&1); $still = ($LASTEXITCODE -eq 0) } catch { $still = $true }
W ('AFTER present=' + $still)

if (-not $still) {
  W 'CLEARDIAG-VERDICT=GREEN（键已清；下一步：挂一次卷让新驱动自己写，再读 FsdBuild/BuildProof）'
  W 'NEXT=python verify/check_build_proof.py（宿主侧读内嵌凭据；键只作旁证）'
  W ('=== clear-diag end rc=0 ' + (Get-Date).ToString('s') + ' ===')
  Finish 0
} else {
  W 'CLEARDIAG-VERDICT=RED（删完还在：权限/句柄/路径写错，先别读键，读数会骗人）'
  W ('=== clear-diag end rc=1 ' + (Get-Date).ToString('s') + ' ===')
  Finish 1
}
