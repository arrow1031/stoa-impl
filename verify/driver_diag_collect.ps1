<#
.SYNOPSIS
  采集 StFS 驱动的 diag 键（踹门后第一时间用）。

.DESCRIPTION
  读 HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag，输出一张 "键名=值" 的表，
  并**单独列出缺失键**（缺失不是 0 —— 混在一起会让判据把"没发布"读成"值为 0"）。

  纪律（本仓已栽过的坑）：
    · 键名在 .sys 里是 **UTF-16 宽串**，用 ASCII grep 查 .sys 永远查不到（静默假绿）；
    · 读不到注册表时**明确报错并非 0 退出**，不打印空表当成功。

.EXAMPLE
  pwsh -File verify/driver_diag_collect.ps1
  pwsh -File verify/driver_diag_collect.ps1 -Prefix Mount,Jrn,Flush
  pwsh -File verify/driver_diag_collect.ps1 -AsJson > baseline.json
#>
[CmdletBinding()]
param(
    [string[]] $Prefix,
    [switch]   $AsJson,
    # 踹门脚本用：要求 §5 基线清单**全在**，缺一个就非 0 退出（缺失不是 0，别让判据自己脑补）
    [switch]   $RequireBaseline,
    [string]   $KeyPath = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag'
)

$ErrorActionPreference = 'Stop'
$OutputEncoding = [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)

$BaselineKeys = @(
    'FlushCount','FlushShards','FlushBarrier','FlushBarrierTmo',
    'JrnSeen','JrnRej','ReplayOk','ReplayNodes','ReplayGen','ReplayMs',
    'AllocWalkPage','AllocWalkExt','AllocWalkClu','AllocWalkMaxEntries',
    'meta_bind_ok','meta_bind_failures','meta_bind_skipped',
    'MountOkN','MountTry','Mounted','MountFail','MountDevOn'
)

if (-not (Test-Path -LiteralPath $KeyPath)) {
    [Console]::Error.WriteLine('读不到：' + $KeyPath + ' 不存在（驱动没加载过，或 diag worker 没起来）。')
    [Console]::Error.WriteLine('这不是"没有键"，是"读不到" —— 判据不许把两者当同一件事。')
    exit 2
}

$item = Get-ItemProperty -LiteralPath $KeyPath -ErrorAction Stop
$all  = @{}
foreach ($prop in $item.PSObject.Properties) {
    if ($prop.Name -like 'PS*') { continue }
    $all[$prop.Name] = $prop.Value
}
if ($all.Count -eq 0) {
    [Console]::Error.WriteLine('读不到：' + $KeyPath + ' 存在但一个值都没有（驱动可能刚起、还没发布任何键）。')
    exit 3
}

$names = $all.Keys | Sort-Object
if ($Prefix -and $Prefix.Count -gt 0) {
    $names = $names | Where-Object { $n = $_; ($Prefix | Where-Object { $n -like ($_ + '*') }).Count -gt 0 }
}

$rows = foreach ($n in $names) { [pscustomobject]@{ Key = $n; Value = $all[$n] } }
$missing = $BaselineKeys | Where-Object { -not $all.ContainsKey($_) } | Sort-Object

if ($AsJson) {
    [pscustomobject]@{
        KeyPath = $KeyPath
        Keys    = @($rows)
        Missing = @($missing)
        Count   = $all.Count
    } | ConvertTo-Json -Depth 4
    if ($RequireBaseline -and $missing.Count -gt 0) { exit 4 }
    exit 0
}

'# StFSDiag 采集（' + $KeyPath + '）'
'# 共 ' + $all.Count + ' 个值；下面这张表是 键名=值'
$rows | ForEach-Object { '{0}={1}' -f $_.Key, $_.Value }

if ($missing.Count -gt 0) {
    ''
    '# 缺失键 ' + $missing.Count + ' 个（**缺失不是 0**：这些键根本没被发布）'
    $missing | ForEach-Object { 'MISSING {0}' -f $_ }
} else {
    ''
    '# 缺失键 0 个（§5 基线清单全部在）'
}
if ($RequireBaseline -and $missing.Count -gt 0) {
    [Console]::Error.WriteLine('缺 ' + $missing.Count + ' 个基线键（-RequireBaseline）⇒ 判据不成立。')
    exit 4
}
exit 0
