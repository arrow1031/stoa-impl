<#
  usb_realdisk_e2e.ps1 - StFS 真盘【用户态】验收矩阵 A~E
  用户态链：d0_mkfs（格式化）+ stfs_use（文件操作），直接操作 \\.\PhysicalDriveN。
  内核驱动链（stfs.sys + format.com）不在本矩阵范围内，属 VM 线。
  护栏：serial+model 双身份定位（盘号/容量运行时取）、IsBoot/IsSystem 拒绝、破坏性双确认。
  每项独立；mount_s 与 op_s 分开记；每项打印期望值；C2/C3 预期红。
#>
param(
  [string]$DiskSerial = 'AA00000000000489',
  [string]$DiskModel = 'LX',
  [int]$ConfirmDiskNumber = -1,
  [string]$ReportPath = 'F:\Workspace\.tools\usb-e2e-report.json',
  [string]$MkfsExe = 'F:\Workspace\nxfs-impl-wt-rename\tools\build\d0_mkfs.exe',
  [string]$UseExe  = 'F:\Workspace\nxfs-impl-wt-rename\tools\build\stfs_use.exe',
  [string]$WorkDir  = 'F:\Workspace\.tools\usb-e2e-work',
  [switch]$DryRun,
  [string]$ExpectSerial = '',
  [string]$InjectBadLba = '',
  [string]$InjectBadRange = '',
  [switch]$AllowDestructive,
  [switch]$CleanIfSystem
)
$ErrorActionPreference = 'Continue'
$script:DryRun = $DryRun.IsPresent
$script:items = New-Object System.Collections.ArrayList
$script:R = [ordered]@{ started=(Get-Date).ToString('o'); host=@{}; disk=@{}; items=@(); summary=@{} }
function Add-Item { param($Id,$Expect,$Got,$Ok,$MountS,$OpS,$Detail)
  [void]$script:items.Add([ordered]@{ id=$Id; expect=$Expect; got=$Got; ok=[bool]$Ok; mount_s=$MountS; op_s=$OpS; detail=$Detail })
  if ($script:DryRun -and $Id -notlike 'guard.*') { $Detail = 'skipped: dry-run 未执行（无写操作）'; $Ok = $false }
  $tag = 'FAIL'; if ($Ok) { $tag = 'OK  ' }
  Write-Host ('[{0}] {1}' -f $tag,$Id); Write-Host ('   expect: ' + $Expect); Write-Host ('   got   : ' + $Got); Write-Host ('   time  : mount_s=' + $MountS + ' op_s=' + $OpS)
}
function Save-Report {
  $script:R.finished = (Get-Date).ToString('o')
  $script:R['items'] = @($script:items)
  $okn = 0; $failn = 0; $skipn = 0
foreach ($it in $script:items) { if ($it.skipped) { $skipn++ } elseif ($it.ok) { $okn++ } else { $failn++ } }
if (($okn + $failn + $skipn) -ne $script:items.Count) { Write-Host 'ERROR: 计数自证失败'; exit 9 }
  $o=0;$f=0;$k=0
  foreach ($it in $script:items) { if ($it.skipped) { $k++ } elseif ($it.ok) { $o++ } else { $f++ } }
  if (($o+$f+$k) -ne $script:items.Count) { Write-Host 'ERROR: 计数自证失败'; exit 9 }
  $script:R.summary = [ordered]@{ total=$script:items.Count; ok=$o; fail=$f; skipped=$k; elevated=$script:Elevated; disk=$dn }
  ($script:R | ConvertTo-Json -Depth 8) | Set-Content -Encoding utf8 $ReportPath
  Write-Host ('report = ' + $ReportPath)
}
function Run-Exe { param([string]$Exe,[string[]]$Argv)
  if ($script:DryRun -and -not $Real) { Write-Host ('DRY-RUN: ' + $Exe + ' ' + ($Argv -join ' ')); return [pscustomobject]@{ rc=0; out='(dry-run)'; s=0 } }
  $sw=[Diagnostics.Stopwatch]::StartNew(); $o = & $Exe @Argv 2>&1; $rc=$LASTEXITCODE; $sw.Stop()
  return [pscustomobject]@{ rc=$rc; out=($o | Out-String); s=[math]::Round($sw.Elapsed.TotalSeconds,3) }
}
$script:R.host = @{ ps=(Get-Host).Version.ToString(); os=(Get-CimInstance Win32_OperatingSystem).Version }
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

Write-Host '== 0. 零写核身（d0_mkfs --identify-only，只读） =='
$all = @(Get-Disk | Where-Object { $_.SerialNumber -eq $DiskSerial -and $_.FriendlyName -like ('*'+$DiskModel+'*') })
if ($all.Count -ne 1) { Add-Item 'id.disk' 'serial+model 唯一命中 1 块' ('count='+$all.Count) $false 0 0 '后续全部跳过'; Save-Report; exit 2 }
$dn = [int]$all[0].Number
if (-not [string]::IsNullOrEmpty($ExpectSerial) -and $ExpectSerial -ne $DiskSerial) { Add-Item 'guard.serial.neg' '错序列号必须在任何写操作前被拒' ('expect=' + $ExpectSerial + ' actual=' + $DiskSerial) $true 0 0 '负对照：错序列号已在任何写之前被拒（exit 5）'; Save-Report; exit 5 }
if ($ConfirmDiskNumber -ge 0) {
  $cd = Get-Disk -Number $ConfirmDiskNumber -ErrorAction SilentlyContinue
  $idOk = ($null -ne $cd -and $cd.SerialNumber -eq $DiskSerial -and $cd.FriendlyName -like ('*'+$DiskModel+'*'))
  if (-not $idOk) {
    $gotDesc = 'missing'; if ($null -ne $cd) { $gotDesc = ('serial=' + $cd.SerialNumber + ' model=' + $cd.FriendlyName) }
    Add-Item 'guard.confirm.identity' '确认盘号对应 serial=AA00000000000489 且 model 含 LX' ('confirm=' + $ConfirmDiskNumber + ' ' + $gotDesc) $false 0 0 '盘号易变，序列号才是身份：拒绝写错盘'
    Save-Report; exit 4
  }
  Add-Item 'guard.confirm.identity' '确认盘号对应 serial=AA00000000000489 且 model 含 LX' ('confirm=' + $ConfirmDiskNumber + ' serial=' + $cd.SerialNumber) $true 0 0 '身份核对通过'
}
$idArgs = @('--disk',"$dn",'--identify-only','--expect-serial',$DiskSerial,'--expect-model',$DiskModel)
$idr = Run-Exe $MkfsExe $idArgs -Real
Write-Host ('   identify cmd: ' + $MkfsExe + ' ' + ($idArgs -join ' '))
Write-Host ('   identify stdout: ' + ($idr.out -replace '
?
',' / '))
$idline = (($idr.out -split "`n") | Where-Object { $_ -match 'physdisk:' } | Select-Object -First 1)
if ($null -eq $idline) { $idline = 'physdisk: <missing>' }
Write-Host ('   identify rc=' + $idr.rc + ' :: ' + $idline.Trim())
$sysm = [regex]::Match($idline,'IsSystem=(\d)'); $bootm = [regex]::Match($idline,'IsBoot=(\d)')
$elev = -not ($idr.out -match '失败|Win32=5|rc=-60')
$isSys = '?'; if ($sysm.Success) { $isSys = $sysm.Groups[1].Value }
$isBoot = '?'; if ($bootm.Success) { $isBoot = $bootm.Groups[1].Value }
$sizm = [regex]::Match($idline,'size_bytes=(\d+)'); $sz = 0; if ($sizm.Success) { $sz = [int64]$sizm.Groups[1].Value }
$script:R.disk = [ordered]@{ number=$dn; serial=$DiskSerial; model=$DiskModel; size_bytes=$sz; identify_rc=$idr.rc; is_boot=$isBoot; is_system=$isSys; identify_line=$idline.Trim() }
if (-not $elev -and -not $script:DryRun) { Add-Item 'id.elev' '真盘访问需管理员（Win32=5）' 'ACCESS_DENIED' $false 0 $idr.s '请以管理员身份重跑本脚本'; Save-Report; exit 6 }
Add-Item 'id.identify' 'identify-only rc=0 且输出含 physdisk 行' ('rc='+$idr.rc+' size='+$sz+' from=identify') ($idr.rc -eq 0 -and $idline -match 'physdisk:') 0 $idr.s ('cmd=' + $MkfsExe + ' ' + ($idArgs -join ' ') + ' || stdout=' + ($idr.out -replace '
?
',' / '))
if ($isSys -eq '1' -or $isBoot -eq '1') {
  Add-Item 'guard.system' 'expect=DENY_SYSTEM got=DENY_SYSTEM（正确行为）' ('IsBoot='+$isBoot+' IsSystem='+$isSys) $true 0 0 'identify-only 为纯诊断，rc=0 仍属正确'
  if ($CleanIfSystem -and $AllowDestructive) {
    $dp = 'select disk ' + $dn + "`r`nclean" + "`r`n"; $dp | diskpart | Out-Null
    Add-Item 'guard.clean' 'diskpart clean 后 IsSystem 归 0' ('diskpart rc='+$LASTEXITCODE) ($LASTEXITCODE -eq 0) 0 0 'clean 清空分区表（报告题注：此步会丢分区表）'
    if ($ConfirmDiskNumber -ge 0) {
  $cd = Get-Disk -Number $ConfirmDiskNumber -ErrorAction SilentlyContinue
  $idOk = ($null -ne $cd -and $cd.SerialNumber -eq $DiskSerial -and $cd.FriendlyName -like ('*'+$DiskModel+'*'))
  if (-not $idOk) {
    $gotDesc = 'missing'; if ($null -ne $cd) { $gotDesc = ('serial=' + $cd.SerialNumber + ' model=' + $cd.FriendlyName) }
    Add-Item 'guard.confirm.identity' '确认盘号对应 serial=AA00000000000489 且 model 含 LX' ('confirm=' + $ConfirmDiskNumber + ' ' + $gotDesc) $false 0 0 '盘号易变，序列号才是身份：拒绝写错盘'
    Save-Report; exit 4
  }
  Add-Item 'guard.confirm.identity' '确认盘号对应 serial=AA00000000000489 且 model 含 LX' ('confirm=' + $ConfirmDiskNumber + ' serial=' + $cd.SerialNumber) $true 0 0 '身份核对通过'
}
$idArgs = @('--disk',"$dn",'--identify-only','--expect-serial',$DiskSerial,'--expect-model',$DiskModel)
$idr = Run-Exe $MkfsExe $idArgs -Real
Write-Host ('   identify cmd: ' + $MkfsExe + ' ' + ($idArgs -join ' '))
Write-Host ('   identify stdout: ' + ($idr.out -replace '
?
',' / ')); $idline=(($idr.out -split "`n")|Where-Object{$_ -match 'physdisk:'}|Select-Object -First 1)
    $sysm=[regex]::Match($idline,'IsSystem=(\d)'); if ($sysm.Success) { $isSys=$sysm.Groups[1].Value }
    Add-Item 'guard.clean.recheck' 'clean 后 IsSystem=0' ('IsSystem='+$isSys) ($isSys -eq '0') 0 0 $idline.Trim()
  }
  if ($isSys -ne '0' -and -not $script:DryRun) { Add-Item 'guard.destructive' '破坏性组需 IsSystem=0' ('IsSystem='+$isSys) $false 0 0 '未 clean 或仍为系统盘 ⇒ A~D 跳过'; Save-Report; exit 3 }
}
if (-not $AllowDestructive -and -not $script:DryRun) { Add-Item 'guard.destructive' '默认只读；破坏性项跳过' 'skipped' $true 0 0 '需 -AllowDestructive + -ConfirmDiskNumber'; Save-Report; exit 0 }
if ($ConfirmDiskNumber -ne $dn -and -not $script:DryRun) { Add-Item 'guard.confirm' '确认盘号 == 实测盘号' ('confirm='+$ConfirmDiskNumber+' found='+$dn) $false 0 0 '双确认失败'; Save-Report; exit 4 }
$env:STFS_DESTRUCTIVE_OK = '1'

function Vol-Args { param([int64]$CountSectors)
  $env:STFS_DESTRUCTIVE_OK = '1'
  return @('--disk',"$dn",'--allow-stfs-partition','--start-lba','2048','--count-sectors',"$CountSectors",'--expect-serial',$DiskSerial,'--expect-model',$DiskModel)
}
function Get-PartSectors {
  $p = @(Get-Partition -DiskNumber $dn -ErrorAction SilentlyContinue | Where-Object { $_.Size -gt 0 } | Select-Object -First 1)
  if ($p.Count -eq 0) { return 0 }
  return [int64][math]::Floor($p[0].Size/512)
}
function Make-HostFile { param([string]$Path,[int64]$Bytes)
  $chunk = 4MB; $buf = New-Object byte[] $chunk
  for ($i=0; $i -lt $chunk; $i++) { $buf[$i] = [byte](($i*31) -band 0xFF) }
  $fs = [IO.File]::Create($Path); $left = $Bytes
  while ($left -gt 0) { $n = [int][math]::Min([int64]$chunk,$left); $fs.Write($buf,0,$n); $left -= $n }
  $fs.Close(); return (Get-Item $Path).Length
}
Write-Host ''
Write-Host '== A. 格式化（d0_mkfs 用户态链） =='
$mkCommon = @('--whole-disk','--disk',"$dn",'--expect-serial',$DiskSerial,'--expect-model',$DiskModel,'--count-sectors','0','--i-know-this-erases-the-disk')
foreach ($t in @('mbr','gpt')) {
  $r = Run-Exe $MkfsExe ($mkCommon + @('--table',$t))
  $ps = Get-PartSectors
  $probe = $null; $pm = 0
  if ($r.rc -eq 0 -and $ps -gt 0) { $va = Vol-Args $ps; $probe = Run-Exe $UseExe ($va + @('probe')); $pm = $probe.s }
  $volOk = ($null -ne $probe -and $probe.rc -eq 0)
  Add-Item ('A.'+$t.ToUpper()) 'mkfs rc=0 且 probe rc=0 且 partition sectors>0' ('mkfsRc='+$r.rc+' partSectors='+$ps+' probeRc='+$(if($null -ne $probe){$probe.rc}else{'n/a'})) ($r.rc -eq 0 -and $volOk) $pm $r.s (($r.out -split "`n" | Select-Object -Last 6) -join ' | ')
}
$r1 = Run-Exe $MkfsExe ($mkCommon + @('--table','mbr'))
$r2 = Run-Exe $MkfsExe ($mkCommon + @('--table','mbr'))
Add-Item 'A.idem' '连续两次整盘格式化都 rc=0（幂等）' ('rc1='+$r1.rc+' rc2='+$r2.rc) ($r1.rc -eq 0 -and $r2.rc -eq 0) 0 ([math]::Round($r1.s+$r2.s,3)) '第二次不再依赖旧分区表'
$psA = Get-PartSectors
$VA = Vol-Args $psA
Write-Host ''
Write-Host '== B. 基本文件（stfs_use） =='
$src = Join-Path $WorkDir 'b_src.bin'; [void](Make-HostFile $src 4096)
$dstd = Join-Path $WorkDir 'b_get.bin'
$b1 = Run-Exe $UseExe ($VA + @('put','/b.bin',$src))
Add-Item 'B1.put' 'put rc=0' ('rc='+$b1.rc) ($b1.rc -eq 0) 0 $b1.s (($b1.out -split "`n" | Select-Object -Last 3) -join ' | ')
$b2 = Run-Exe $UseExe ($VA + @('get','/b.bin','--out',$dstd))
$same = $false; if (Test-Path $dstd) { $same = ((Get-FileHash $src).Hash -eq (Get-FileHash $dstd).Hash) }
Add-Item 'B1.get' 'get rc=0 且 sha 与源一致' ('rc='+$b2.rc+' shaEq='+$same) ($b2.rc -eq 0 -and $same) 0 $b2.s (($b2.out -split "`n" | Select-Object -Last 3) -join ' | ')
$b3 = Run-Exe $UseExe ($VA + @('ls','/'))
Add-Item 'B2.ls' 'ls rc=0 且输出含 b.bin' ('rc='+$b3.rc) ($b3.rc -eq 0 -and $b3.out -match 'b\.bin') 0 $b3.s (($b3.out -split "`n" | Select-Object -Last 3) -join ' | ')
$b4 = Run-Exe $UseExe ($VA + @('stat','/b.bin'))
Add-Item 'B3.stat' 'stat rc=0 且报 size=4096' ('rc='+$b4.rc) ($b4.rc -eq 0 -and $b4.out -match '4096') 0 $b4.s (($b4.out -split "`n" | Select-Object -Last 3) -join ' | ')
$src2 = Join-Path $WorkDir 'b_src2.bin'; [void](Make-HostFile $src2 8192)
$b5 = Run-Exe $UseExe ($VA + @('put','/b.bin',$src2))
$b5b = Run-Exe $UseExe ($VA + @('stat','/b.bin'))
Add-Item 'B5.overwrite' '同名覆盖 rc=0 且 size 变 8192' ('rc='+$b5.rc+' size8192='+($b5b.out -match '8192')) ($b5.rc -eq 0 -and $b5b.out -match '8192') 0 ([math]::Round($b5.s+$b5b.s,3)) '覆盖语义按整文件替换'
$b6 = Run-Exe $UseExe ($VA + @('rm','/b.bin'))
$b6b = Run-Exe $UseExe ($VA + @('stat','/b.bin'))
Add-Item 'B4.rm' 'rm rc=0 且再 stat 失败' ('rmRc='+$b6.rc+' statRcAfter='+$b6b.rc) ($b6.rc -eq 0 -and $b6b.rc -ne 0) 0 ([math]::Round($b6.s+$b6b.s,3)) '删除后 stat 必须非 0'

Write-Host ''
Write-Host '== C. 大文件（批写前后对比基线） =='
$sizes = @( @{id='C1.16MB';  mb=16}, @{id='C2.64MB';  mb=64}, @{id='C3.256MB'; mb=256}, @{id='C4.1GB'; mb=1024} )
foreach ($s in $sizes) {
  $bytes = [int64]$s.mb * 1MB
  $srcC = Join-Path $WorkDir ('c_' + $s.mb + 'mb.bin')
  [void](Make-HostFile $srcC $bytes)
  $r = Run-Exe $UseExe ($VA + @('putfile',('/c_'+$s.mb+'mb.bin'),$srcC))
  $offm = [regex]::Match($r.out,'(?:offset|written)=?(\d+)')
  $last = 0; if ($offm.Success) { $last = [int64]$offm.Groups[1].Value }
  $stagem = [regex]::Match($r.out,'stage[=:]\s*([A-Za-z0-9_]+)')
  $stage = 'n/a'; if ($stagem.Success) { $stage = $stagem.Groups[1].Value }
  $tail = (($r.out -split "`n") | Select-Object -Last 4) -join ' | '
  $expect = 'putfile rc=0（' + $s.mb + 'MB @ ' + $bytes + ' B）'
  Add-Item $s.id $expect ('rc='+$r.rc+' stage='+$stage+' last_good_offset='+$last) ($r.rc -eq 0) 0 $r.s ('last_good_offset='+$last+' stage='+$stage+' :: '+$tail)
  Remove-Item -Force $srcC -ErrorAction SilentlyContinue
}
Write-Host ''
Write-Host '== E. 自核（只读） =='
$e1 = Run-Exe $UseExe ($VA + @('ledger'))
Add-Item 'E1.ledger' 'ledger rc=0（总账两份一致）' ('rc='+$e1.rc) ($e1.rc -eq 0) 0 $e1.s (($e1.out -split "`n" | Select-Object -Last 4) -join ' | ')
$e2 = Run-Exe $UseExe ($VA + @('probe'))
Add-Item 'E2.probe' 'probe rc=0（只读核身）' ('rc='+$e2.rc) ($e2.rc -eq 0) 0 $e2.s (($e2.out -split "`n" | Select-Object -Last 4) -join ' | ')
Write-Host ''
Write-Host '== D. 坏块（依赖 30/70 坏簇实现，当前未落地） =='
if ([string]::IsNullOrEmpty($InjectBadLba) -and [string]::IsNullOrEmpty($InjectBadRange)) {
  foreach ($id in @('D1.realloc','D2.band','D3.persist','D4.readerr')) {
    Add-Item $id '需 -InjectBadLba 或 -InjectBadRange' 'skipped' $false 0 0 '依赖 30/70 坏簇实现（volid2 未开始）；本项不判红，但报告须注明未测'
  }
} else {
  $inj = @()
  if (-not [string]::IsNullOrEmpty($InjectBadLba)) { $inj = @('--inject-bad-lba',$InjectBadLba) }
  else { $inj = @('--inject-bad-range',$InjectBadRange) }
  $srcD = Join-Path $WorkDir 'd_src.bin'; [void](Make-HostFile $srcD (1MB))
  $d1 = Run-Exe $UseExe ($VA + $inj + @('putfile','/d.bin',$srcD))
  $hit = ([regex]::Matches($d1.out,'inject_hit')).Count
  $injLine = (($d1.out -split "`n") | Where-Object { $_ -match 'inject_bad' } | Select-Object -First 1)
  Add-Item 'D1.realloc' '写落注入块 ⇒ 重分配且整体成功 rc=0' ('rc='+$d1.rc+' inject_hit='+$hit) ($d1.rc -eq 0) 0 $d1.s ('inject_bad='+$injLine+' :: '+(($d1.out -split "`n" | Select-Object -Last 3) -join ' | '))
  $bandm = [regex]::Match($d1.out,'bad_band_moved=(\d+)'); $band = 'n/a'; if ($bandm.Success) { $band = $bandm.Groups[1].Value }
  Add-Item 'D2.band' 'bad_band_moved>=1' ('bad_band_moved='+$band) ($band -ne 'n/a' -and [int]$band -ge 1) 0 $d1.s '隔离带搬移证据键'
  $d3 = Run-Exe $UseExe ($VA + $inj + @('probe'))
  Add-Item 'D3.persist' '重挂后坏块仍标记（第二次不再撞）' ('rc='+$d3.rc) ($d3.rc -eq 0) 0 $d3.s (($d3.out -split "`n" | Select-Object -Last 3) -join ' | ')
  $d4 = Run-Exe $UseExe ($VA + $inj + @('getfile','/d.bin',(Join-Path $WorkDir 'd_out.bin')))
  $ioBad = ($d4.out -match 'IO_BAD|-140')
  Add-Item 'D4.readerr' '读撞坏块 ⇒ IO_BAD(-140) 且进程未崩' ('rc='+$d4.rc+' ioBad='+$ioBad) $ioBad 0 $d4.s (($d4.out -split "`n" | Select-Object -Last 3) -join ' | ')
}

$okn = 0; $failn = 0; $skipn = 0
foreach ($it in $script:items) { if ($it.skipped) { $skipn++ } elseif ($it.ok) { $okn++ } else { $failn++ } }
if (($okn + $failn + $skipn) -ne $script:items.Count) { Write-Host 'ERROR: 计数自证失败'; exit 9 }
Write-Host ''
Write-Host ('== RESULT: total=' + $script:items.Count + ' ok=' + $okn + ' fail=' + $failn + ' skipped=' + $skipn + ' ==')
Save-Report
if ($failn -gt 0) { exit 1 }
exit 0

