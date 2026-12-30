
<#
  bake_chain_check.ps1 —— 烘焙产物的「引导链是否装好」自检（可重跑；任一 FAIL ⇒ exit 1）

  为什么需要这一支（2026-12-09）：
    客机镜像里除了两个计划任务，还躺着一个**旧烘焙残留的服务**：
      HKLM\SYSTEM\ControlSet001\Services\StfsBake
      Type=0x10(OWN_PROCESS) / ImagePath=cmd.exe /c boot_e2e.cmd / Start=0x2
    cmd.exe 不是服务宿主，永不向 SCM 报到 ⇒ 每次启动 SCM 空等 45 s（事件 7009），
    而它对引导链的贡献为 0（引导链只有两条腿：计划任务 stfs_e2e_boot/stfs_e2e_tick，
    外加本地 GPO 的 ar-boot.cmd）。所以「烘焙产物合格」必须写成显式判据，
    否则下一次烘焙又会把残留带回来。

  三种用法：
    1) 离线镜像（烘焙后跑；需要管理员）：
         pwsh -File verify/bake_chain_check.ps1 -Image F:\Workspace\vm\win11\win11-baked.vhdx
       只读挂载 → 找含 SYSTEM hive 的卷 → 逐项检查 → 卸载。
    2) 已挂载的镜像根：
         pwsh -File verify/bake_chain_check.ps1 -Root P:\
    3) 客机内活体自检（烘焙脚本用同一口径）：
         pwsh -File verify/bake_chain_check.ps1 -Live

  判据（任一 FAIL ⇒ exit 1）：
    · StfsBake 服务不存在（或 Start=4 已禁用）
    · 任务 stfs_e2e_boot：存在、<Command> 指向 boot_e2e.cmd、有 BootTrigger
    · 任务 stfs_e2e_tick：存在、<Command> 指向 boot_e2e.cmd、有 TimeTrigger 且间隔 PT3M
    · 任务 stfsd4 不存在（2026-10-16 的旧诊断任务：启动时 copy C:\stfs\stfs.sys 覆盖驱动、
      diskpart attach 自带 medium.vhd、POST /report/d4 ⇒ 会把烘焙的新驱动换回旧件）
    · C:\stfs\boot_e2e.cmd：存在，且仍从 :18080 拉 /drv-e2e/drv_e2e_agent.ps1（语义没被改掉）
    · 驱动服务 stfs：Start=0x2（开机自加载）——整条链的前提
    · **驱动版本对账**：drivers\stfs.sys 的 sha256 必须等于 -ExpectSysSha（宿主当轮构建产物）；
      不给期望值不算绿（要显式 -AllowUnknownDriver 才能跳过）。今晚已栽两次「镜像冻旧件」：
      boot_e2e.cmd 是 12-03 旧版、drivers\stfs.sys 被 d4.ps1 换回 12-03 旧件 ⇒ 版本对账是装置缺的一环。
#>
param(
  [string]$Image = '',
  [string]$Root = '',
  [switch]$Live,
  [string]$Evidence = '',
  [string]$ExpectSysSha = '',
  [switch]$AllowUnknownDriver
)
$ErrorActionPreference = 'Stop'

$checks = New-Object System.Collections.ArrayList
$infos = New-Object System.Collections.ArrayList

function Add-Check([string]$id, [bool]$ok, [string]$detail) {
  $null = $checks.Add([pscustomobject]@{ id = $id; ok = $ok; detail = $detail })
  if ($ok) { Write-Host ('[PASS] ' + $id + '  ' + $detail) } else { Write-Host ('[FAIL] ' + $id + '  ' + $detail) }
}
function Add-Info([string]$s) {
  $null = $infos.Add($s)
  Write-Host ('[info] ' + $s)
}

function Get-RegVal([string]$key, [string]$name) {
  $q = & reg.exe query $key /v $name 2>$null
  if (-not $q) { return '' }
  foreach ($ln in $q) { if ($ln -match ('\s' + [regex]::Escape($name) + '\s+REG_[A-Z_]+\s+(.*)$')) { return $Matches[1].Trim() } }
  return ''
}
function Get-StrsRoot([string]$svcRoot, [string]$name) {
  $q = & reg.exe query ($svcRoot + '\' + $name) 2>$null
  if (-not $q) { return '' }
  foreach ($ln in $q) { if ($ln -match '\sStart\s+REG_DWORD\s+(0x[0-9a-fA-F]+)') { return $Matches[1].ToLower() } }
  return ''
}
function Get-TaskXml([string]$path) {
  $raw = ''
  try { $raw = [IO.File]::ReadAllText($path, [Text.Encoding]::Unicode) } catch { $raw = '' }
  if ($raw -match '<Task') { return $raw }
  try { $raw = [IO.File]::ReadAllText($path) } catch { $raw = '' }
  return $raw
}
function Get-TaskNames([string]$dir) {
  if (-not (Test-Path -LiteralPath $dir)) { return @() }
  return @(Get-ChildItem -LiteralPath $dir -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'stfs' } | ForEach-Object { $_.Name })
}

function Invoke-BakeChainCheck([string]$volRoot, [bool]$live) {
  Write-Host ('=== 目标：' + $volRoot + $(if ($live) { '  (活体)' } else { '  (离线镜像)' }))
  $hiveKey = 'HKLM\BAKECHAIN'
  $loaded = $false
  if (-not $live) {
    $hive = Join-Path $volRoot 'Windows\System32\config\SYSTEM'
    if (-not (Test-Path -LiteralPath $hive)) { throw ('找不到 SYSTEM hive：' + $hive) }
    & reg.exe load $hiveKey $hive 2>&1 | Out-Null
    $loaded = $true
    $svcRoot = $hiveKey + '\ControlSet001\Services'
  } else {
    $svcRoot = 'HKLM\SYSTEM\CurrentControlSet\Services'
  }
  try {
    # ---- 1) StfsBake 残留服务 ----
    $start = Get-StrsRoot $svcRoot 'StfsBake'
    if ($start -eq '') {
      Add-Check 'service.StfsBake.absent' $true '服务不存在（残留已清）'
    } elseif ($start -eq '0x4') {
      Add-Check 'service.StfsBake.absent' $true ('服务存在但 Start=4（已禁用，不参与启动）')
    } else {
      Add-Check 'service.StfsBake.absent' $false ('残留服务仍在：Start=' + $start + '（Type=0x10 + cmd.exe ⇒ 每次启动空等 45 s/7009）')
    }

    # ---- 2) 计划任务 ----
    $tDir = Join-Path $volRoot 'Windows\System32\Tasks'
    $names = Get-TaskNames $tDir
    Add-Info ('stfs 相关根级任务：' + $(if ($names.Count -gt 0) { ($names -join ', ') } else { '（无）' }))

    $bootPath = Join-Path $tDir 'stfs_e2e_boot'
    if (-not (Test-Path -LiteralPath $bootPath)) {
      Add-Check 'task.stfs_e2e_boot' $false '任务文件不存在'
    } else {
      $xml = Get-TaskXml $bootPath
      $cmd = (@([regex]::Matches($xml, '<Command>(.*?)</Command>') | ForEach-Object { $_.Groups[1].Value }) -join ' ')
      $hasCmd = ($cmd -match 'boot_e2e\.cmd')
      $hasBoot = ($xml -match '<BootTrigger>')
      Add-Check 'task.stfs_e2e_boot' ($hasCmd -and $hasBoot) ('Command=' + $cmd + '  BootTrigger=' + $hasBoot)
    }

    $tickPath = Join-Path $tDir 'stfs_e2e_tick'
    if (-not (Test-Path -LiteralPath $tickPath)) {
      Add-Check 'task.stfs_e2e_tick' $false '任务文件不存在'
    } else {
      $xml = Get-TaskXml $tickPath
      $cmd = (@([regex]::Matches($xml, '<Command>(.*?)</Command>') | ForEach-Object { $_.Groups[1].Value }) -join ' ')
      $hasCmd = ($cmd -match 'boot_e2e\.cmd')
      $hasTime = ($xml -match '<TimeTrigger>')
      $has3m = ($xml -match '<Interval>PT3M</Interval>')
      Add-Check 'task.stfs_e2e_tick' ($hasCmd -and $hasTime -and $has3m) ('Command=' + $cmd + '  TimeTrigger=' + $hasTime + '  PT3M=' + $has3m)
    }

    # 旧诊断任务：BootTrigger → powershell -File C:\stfs\d4.ps1；d4.ps1 启动即 copy C:\stfs\stfs.sys
    # 覆盖 drivers\stfs.sys、diskpart attach 自带 medium.vhd ⇒ 会把烘焙的新驱动换回旧件、抢介质。
    $d4Path = Join-Path $tDir 'stfsd4'
    if (Test-Path -LiteralPath $d4Path) {
      $x4 = Get-TaskXml $d4Path
      $c4 = (@([regex]::Matches($x4, '<(Command|Arguments)>(.*?)</\1>') | ForEach-Object { $_.Groups[2].Value }) -join ' ')
      Add-Check 'task.stfsd4.absent' $false ('旧诊断任务仍在（会覆盖驱动 + 自带介质）：' + $c4)
    } else {
      Add-Check 'task.stfsd4.absent' $true '任务不存在'
    }

    # ---- 3) C:\stfs\boot_e2e.cmd 的语义 ----
    $bc = Join-Path $volRoot 'stfs\boot_e2e.cmd'
    if (-not (Test-Path -LiteralPath $bc)) {
      Add-Check 'bootcmd.present' $false ('不存在：' + $bc)
    } else {
      $txt = [IO.File]::ReadAllText($bc)
      $len = (Get-Item -LiteralPath $bc).Length
      $hasBase = ($txt -match '10\.0\.2\.2:18080')
      $hasRepo = ($txt -match '/drv-e2e/drv_e2e_agent\.ps1')
      Add-Check 'bootcmd.present' ($len -gt 0 -and $hasBase -and $hasRepo) ($len.ToString() + ' B  :18080=' + $hasBase + '  agent_url=' + $hasRepo)
    }

    # ---- 4) 驱动服务 stfs 必须开机自加载 ----
    $dstart = Get-StrsRoot $svcRoot 'stfs'
    $dtype = Get-RegVal ($svcRoot + '\stfs') 'Type'
    Add-Check 'driver.stfs.autostart' (($dstart -eq '0x2') -and ($dtype -eq '0x2')) ('Start=' + $dstart + '  Type=' + $dtype)

    # ---- 4b) 驱动版本对账（镜像里的 .sys 必须就是当轮构建产物）----
    $drv = Join-Path $volRoot 'Windows\System32\drivers\stfs.sys'
    if (-not (Test-Path -LiteralPath $drv)) {
      Add-Check 'driver.sys.version' $false ('驱动文件不存在：' + $drv)
    } else {
      $dit = Get-Item -LiteralPath $drv
      $dsha = (Get-FileHash -LiteralPath $drv -Algorithm SHA256).Hash.ToLower()
      $fact = 'actual=' + $dsha + '  len=' + $dit.Length + '  mtime=' + $dit.LastWriteTime.ToString('o')
      if ([string]::IsNullOrWhiteSpace($ExpectSysSha)) {
        if ($AllowUnknownDriver) {
          Add-Info ('驱动版本对账：未给 -ExpectSysSha（显式跳过）；' + $fact)
        } else {
          Add-Check 'driver.sys.version' $false ('未给 -ExpectSysSha（无法对账；真要跳过用 -AllowUnknownDriver）；' + $fact)
        }
      } else {
        $exp = $ExpectSysSha.Trim().ToLower() -replace '^sha256:', ''
        Add-Check 'driver.sys.version' ($dsha -eq $exp) ('expected=' + $exp + '  ' + $fact)
      }
    }

    # ---- 5) 其它 stfs 残留（只报，不判死）----
    $q = & reg.exe query $svcRoot 2>$null
    if ($q) {
      foreach ($ln in $q) {
        if ($ln -match 'HKEY_LOCAL_MACHINE') {
          $n = ($ln -split '\\')[-1]
          if ($n -match 'stfs' -and $n -ne 'stfs' -and $n -ne 'StfsBake') {
            Add-Info ('其它 stfs 服务（非自启，未判死）：' + $n + '  Start=' + (Get-StrsRoot $svcRoot $n))
          }
        }
      }
    }
    foreach ($n in $names) {
      if ($n -ne 'stfs_e2e_boot' -and $n -ne 'stfs_e2e_tick' -and $n -ne 'stfsd4') {
        Add-Info ('其它 stfs 任务（未判死）：' + $n)
      }
    }
  } finally {
    if ($loaded) { & reg.exe unload $hiveKey 2>&1 | Out-Null }
  }
}

$mode = ''
$fail = 0
$mounted = $false
$volRoot = ''
try {
  if ($Live) {
    $mode = 'live'
    $volRoot = (Split-Path -Parent $env:SystemRoot)
    Invoke-BakeChainCheck $volRoot $true
  } elseif ($Root) {
    $mode = 'root'
    $volRoot = $Root
    Invoke-BakeChainCheck $volRoot $false
  } elseif ($Image) {
    $mode = 'image'
    if (-not (Test-Path -LiteralPath $Image)) { throw ('镜像不存在：' + $Image) }
    $null = Mount-DiskImage -ImagePath $Image -Access ReadOnly -PassThru -ErrorAction Stop
    $mounted = $true
    Start-Sleep -Seconds 2
    $di = Get-DiskImage -ImagePath $Image
    foreach ($p in (Get-Partition -DiskNumber $di.Number -ErrorAction Stop)) {
      try {
        $v = Get-Partition -DiskNumber $di.Number -PartitionNumber $p.PartitionNumber | Get-Volume -ErrorAction Stop
        if (-not $v.DriveLetter) { continue }
        if (Test-Path -LiteralPath ($v.DriveLetter + ':\Windows\System32\config\SYSTEM')) { $volRoot = $v.DriveLetter + ':\'; break }
      } catch { }
    }
    if (-not $volRoot) { throw '没找到含 Windows\System32\config\SYSTEM 的卷' }
    Invoke-BakeChainCheck $volRoot $false
  } else {
    throw '必须给 -Image <vhdx/vhd> 或 -Root <已挂载根> 或 -Live'
  }
} catch {
  Add-Check 'harness' $false ('自检本身失败：' + $_.Exception.Message)
} finally {
  if ($mounted) {
    try { Dismount-DiskImage -ImagePath $Image -ErrorAction SilentlyContinue | Out-Null } catch { }
  }
}

foreach ($c in $checks) { if (-not $c.ok) { $fail++ } }
$verdict = if ($fail -eq 0) { 'PASS' } else { 'FAIL' }
Write-Host ''
Write-Host ('BAKE_CHAIN_CHECK=' + $verdict + '  (mode=' + $mode + ', fail=' + $fail + ', target=' + $volRoot + ')')
if ($Evidence) {
  $ev = [ordered]@{
    when = (Get-Date).ToString('o'); mode = $mode; target = $volRoot
    verdict = $verdict; fail = $fail
    checks = @($checks); infos = @($infos)
  }
  ($ev | ConvertTo-Json -Depth 6) | Set-Content -LiteralPath $Evidence -Encoding utf8
  Write-Host ('evidence: ' + $Evidence)
}
if ($fail -eq 0) { exit 0 } else { exit 1 }
