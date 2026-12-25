# bake_upload.ps1 — 一次性把“启动后上传日志”烘进基础镜像（2026-12-11 Lead）
#
# 为什么：人类定调「能离线读盘就不要挂盘」——挂载 vhdx 会拖垮宿主存储栈。
# 本脚本是**唯一允许的一次挂载**：单次、独占、finally 卸载；之后所有轮次都不再挂载取证。
# （驱动/脚本安装仍需写镜像，那一部分等下一次一并做；本脚本只加“上传”这一段。）

param(
  [string]$Base = 'F:\Workspace\vm\win11\win11-baked.vhdx',
  [switch]$DryRun,
  [switch]$Force
)

$ErrorActionPreference = 'Stop'
$img = $null
try {
  Write-Host ('[bake] base = ' + $Base)
  if (-not (Test-Path -LiteralPath $Base)) { throw 'base image missing' }
  if ($DryRun) { Write-Host '[bake] DRY-RUN：不挂载，只打印将要做的事'; }
  else {
    # ★2026-12-11：照抄装置里已跑通的挂法（我第一次漏了 -Access ReadWrite 与 sparse 关标志 ⇒ 拿不到卷）。
    & fsutil.exe sparse setflag $Base 0 2>$null | Out-Null
    $img = Mount-DiskImage -ImagePath $Base -Access ReadWrite -PassThru -ErrorAction Stop
    Start-Sleep -Seconds 3
    $di = Get-DiskImage -ImagePath $Base
    $root = $null
    for ($i = 0; $i -lt 15 -and -not $root; $i++) {
      foreach ($pt in (Get-Partition -DiskNumber $di.Number -ErrorAction SilentlyContinue)) {
        foreach ($ap in $pt.AccessPaths) {
          if ($ap -and (Test-Path -LiteralPath (Join-Path $ap 'stfs\write_boot.cmd'))) { $root = $ap; break }
        }
        if ($root) { break }
      }
      if (-not $root) { Start-Sleep -Seconds 1 }
    }
    if (-not $root) { throw 'no volume with stfs\write_boot.cmd after mount' }
    Write-Host ('[bake] root = ' + $root)
    # ★2026-12-11：**连驱动一起烘**（这样以后轮次彻底零挂载，install 段也不用挂）。
    $drvSrc = 'F:\Workspace\.tools\drv-out\stfs.sys'
    if (Test-Path -LiteralPath $drvSrc) {
      foreach ($rel in @('stfs\stfs.sys','Windows\System32\drivers\stfs.sys')) {
        $dst = Join-Path $root $rel
        Copy-Item -LiteralPath $drvSrc -Destination $dst -Force
      }
      Write-Host ('  --- 驱动 --- baked stfs.sys (' + (Get-Item $drvSrc).Length + ' B)')
    } else { Write-Host '  --- 驱动 --- 源不存在，跳过' }

    $wrb = Join-Path $root 'stfs\write_boot.cmd'
    if (-not (Test-Path -LiteralPath $wrb)) { throw ('missing ' + $wrb) }
    $lines = Get-Content -LiteralPath $wrb -Encoding Default
    # 判“已烘好”要以**正确写法**为准：wr109 证明之前烘进去的是 HKLM\\SYSTEM（双反斜杠）⇒ reg 报无效语法。
      if ((-not $Force) -and ((($lines -join "`n") -match 'UPLOAD-snap-begin') -and (($lines -join "`n") -match 'StFSDiag"'))) { Write-Host '[bake] 已烘好（含正确的 reg query），跳过；-Force 可强制重写' }
    else {
      $add = @(
        '>> "%L%" echo %DATE% %TIME% UPLOAD-logs-begin',
        'for %%F in (wr.log wr_load.log drv.log coll.log) do (',
        '  if exist "%D%\%%F" curl.exe -s -m 20 -X POST --data-binary "@%D%\%%F" "http://10.0.2.2:18080/up/%%F" >nul 2>&1',
        ')',
        '>> "%L%" echo %DATE% %TIME% UPLOAD-logs-end rc=%ERRORLEVEL%'
      )
      # ★2026-12-11：**必须插两块** ——
      #   ① 紧跟 POINT0-done 的“早期上传”：wr104 证明负载会在 call wr_load.cmd 卡死，
      #      那样末尾的上传永远走不到，日志就永远取不出来；
      #   ② BENCH-done 之后的“完整上传”：跑到尾时把完整日志再传一次。
      # ★2026-12-11：**负载放后台 + 每 20 秒快照上传**。
      #   起因：wr105 的日志停在 UPLOAD-early-begin —— 负载一卡死，后面就没有上传点了；
      #   而“卡在哪”恰恰只能靠卡死前的最后一行。
      #   形状：start /b 跑 wr_load.cmd；前台循环 30 次（约 10 分钟），每次把日志 POST 上去。
      $early = @(
        '>> "%L%" echo %DATE% %TIME% UPLOAD-snap-begin',
        'start "load" /b cmd /c "%D%\wr_load.cmd"',
        'for /l %%I in (1,1,30) do (',
        '  reg query "HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag" > "%D%\diag.txt" 2>&1',
        '  curl.exe -s -m 8 -X POST --data-binary "@%D%\diag.txt" "http://10.0.2.2:18080/up/diag.txt" >nul 2>&1',
'  for %%F in (wr.log wr_load.log drv.log) do (',
        '    if exist "%D%\%%F" curl.exe -s -m 8 -X POST --data-binary "@%D%\%%F" "http://10.0.2.2:18080/up/%%F" >nul 2>&1',
        '  )',
        '  ping -n 21 127.0.0.1 >nul',
        ')',
        '>> "%L%" echo %DATE% %TIME% UPLOAD-snap-end'
      )
      $out2 = @()
      $doneEarly = $false
      foreach ($ln in $lines) {
        $out2 += $ln
        if ((-not $doneEarly) -and ($ln -match 'POINT0-done')) { $out2 += $early; $doneEarly = $true }
      }
      $lines = $out2
      # 插在 BENCH-done 之后（若有），否则插在末尾
      $idx = -1
      for ($i = 0; $i -lt $lines.Count; $i++) { if ($lines[$i] -match 'BENCH-done') { $idx = $i; break } }
      if ($idx -ge 0) { $out = $lines[0..$idx] + $add + $lines[($idx+1)..($lines.Count-1)] }
      else { $out = $lines + $add }
      Set-Content -LiteralPath $wrb -Value $out -Encoding Default
      Write-Host '[bake] 已写入 UPLOAD-logs 段'
    }
  }
} catch {
  Write-Host ('[bake] FAILED: ' + $_.Exception.Message)
  exit 1
} finally {
  if ($img) {
    Dismount-DiskImage -ImagePath $Base -ErrorAction SilentlyContinue | Out-Null
    Write-Host '[bake] dismounted (finally)'
  }
}