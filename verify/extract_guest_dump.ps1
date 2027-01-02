<#
.SYNOPSIS
  从 --dump-capture 生成的 guest.dump.vhdx 里取崩溃转储（需管理员：要挂载磁盘镜像）。
.NOTES
  ★为什么要有这个脚本：Windows 的小转储先写进 pagefile，由**下一次启动**的 SMSS 搬成
    Windows\Minidump\*.dmp。driver_crash_e2e.py --dump-capture 负责那次「再启动一次」
    并把 overlay 转成 vhdx；本脚本只做离线取件，并打印 mtime（判「是不是这次重启之后写的」）。
.EXAMPLE
  pwsh -File verify/extract_guest_dump.ps1 -Image _r\round-01\work\dumpcap\guest.dump.vhdx -Out _r\dmp
#>
param(
  [Parameter(Mandatory=$true)][string]$Image,
  [Parameter(Mandatory=$true)][string]$Out
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$res = [ordered]@{ image=$Image; out=$Out; mounted=$false; items=@(); errors=@() }
try {
  & fsutil.exe sparse setflag $Image 0 2>$null | Out-Null
  $null = Mount-DiskImage -ImagePath $Image -Access ReadOnly -PassThru -ErrorAction Stop
  $res.mounted = $true
  Start-Sleep -Seconds 3
  $di = Get-DiskImage -ImagePath $Image
  $root = $null
  foreach ($p in (Get-Partition -DiskNumber $di.Number)) {
    foreach ($ap in $p.AccessPaths) {
      if ($ap -and (Test-Path -LiteralPath (Join-Path $ap 'Windows\System32\config\SYSTEM'))) { $root = $ap; break }
    }
    if ($root) { break }
  }
  if (-not $root) { throw '找不到系统卷（Windows\System32\config\SYSTEM）' }
  foreach ($rel in @('Windows\Minidump', 'Windows')) {
    $dir = Join-Path $root $rel
    if (-not (Test-Path -LiteralPath $dir)) { continue }
    Get-ChildItem -LiteralPath $dir -File -ErrorAction SilentlyContinue |
      Where-Object { $_.Name -like '*.dmp' } |
      ForEach-Object {
        $dst = Join-Path $Out $_.Name
        Copy-Item -LiteralPath $_.FullName -Destination $dst -Force
        $res.items += [ordered]@{ name=$_.Name; bytes=$_.Length; mtime=$_.LastWriteTime.ToString('o'); copied=$dst }
      }
  }
} catch { $res.errors += $_.Exception.Message }
finally { Dismount-DiskImage -ImagePath $Image -ErrorAction SilentlyContinue | Out-Null }
$res | ConvertTo-Json -Depth 5
if ($res.items.Count -eq 0) {
  Write-Host '没有取到任何 .dmp —— 如实记「已尝试再启动一次，仍无 dump」；请查 System 事件日志里的转储相关事件。'
  exit 3
}
Write-Host ('取到 ' + $res.items.Count + ' 个转储；mtime 必须晚于二次启动开始时刻，否则是继承的旧件。')
exit 0
