# 真机验收 复跑手册（F.DRV.01/02/03）

> 由 qemu-golden 于 2026-11-11 整理。目的：下一个 build 到位后，一条命令链重跑，不再重复摸索。
> 环境：QEMU nano11 + WHPX，headless；系统盘 M:/qemu/gui-overlay.qcow2；目标盘 M:/qemu/target40.img。

## 0. 环境准备（每次换驱动后）
```powershell
# 宿主：起/重启 VM（脚本已备）
python F:/Workspace/.tools/start_gui_vm2.py
# 客机里（通过遥控通道 http://10.0.2.2:18082/next 下发）：
#   换驱动：拉 http://10.0.2.2:18082/drv/<name> -> C:\stfs\new.sys
#           Get-FileHash 比对 sha256（**认 sha 不认 build id**）
#           Copy-Item 覆盖 C:\Windows\System32\drivers\stfs-fsd.sys
#           sc config stfs start= system ; sc start stfs
#   生效判据：**ArriveProvTry 等新键出现**（不是看服务 RUNNING，FS 驱动不热替换）
#           不出现 => 重启一次（Stop-Process qemu -> 重新 start_gui_vm2.py）
```

## 1. 闸门（每轮采集前先跑，不满足就输出 GATE_FAIL 并退出）
```
外部事实闸（唯一可信）：
  [IO.Directory]::GetFiles('D:\') 成功  AND  dir D:\ 显示 StFS-VOL
  md_entries == 2（C: 与 D:）且 STFSVOL1 只挂一条 DosDevices
参考（last-writer，**不判红绿**）：Mounted / MountOem4 / MountFailRc / CapacitySectorsLo
```

## 2. F.DRV.01（Windows 认得出卷）
```powershell
cmd /c dir D:\        # 期望: 驱动器 D 中的卷是 StFS-VOL / 卷的序列号是 D300-AB44
cmd /c vol D:
[IO.Directory]::Exists('D:\')
# 期望：dir 能列出内容、Exists=True
```

## 3. F.DRV.02（基础读写 + sha）
```powershell
$b=New-Object byte[] 262144; (New-Object System.Random 4242).NextBytes($b)
[IO.File]::WriteAllBytes('D:\acc.bin',$b)
$rb=[IO.File]::ReadAllBytes('D:\acc.bin')
# 三份 sha 必须一致：sha(源) == sha(盘上) == sha(读回)
Remove-Item 'D:\acc.bin'
```

## 4. F.DRV.03（摘-挂循环）—— 当前判据（修正后）
```
每轮两半都成立才算一轮 PASS：
  offline: D:\ GetFiles 必须失败
  online : D:\ GetFiles 必须成功 且 写读 sha 一致 且 MountPtLinkLen > 0
任一半不满足 => INCOMPLETE（不计入通过）
循环前后各采一次 md_entries（泄漏判据：守恒）
```

## 5. 已知坑（都已踩过）
```
1. Mounted 是 last-writer（成功写 1 / 失败写 0 / 摘卷不写）=> 不能当状态闸。
2. MountOem4=0 不等于盘坏：先看 CapacitySectorsLo（32768 表示读到 16MB 无名设备）。
3. 目标盘会被留在 Offline => 开机 Mounted=0、MountFailRc=0xC000014F；先 Set-Disk online，**再重启**。
4. 换驱动后必须确认新键出现（ArriveProvTry），否则加载的是旧映像。
5. 遥控通道：go.ps1 启动后每 5s 拉 /next，改 next.ps1 即执行；POST /result?tag= 回传。
```

## 6. 基线事实（2026-11-11 15:37 / 16:08 两次确认）
```
卷        : StFS-VOL, 序列号 D300-AB44
盘        : Disk1 QEMU HARDDISK 42949672960 MBR, partition1 42496000000 @LBA2048
fsd 530b  : sha256 CBAB4A024A588578A7F66CD9053D1D04CA5A1E5B4C21738F1842C47071B7E2A5
DosDevices: \DosDevices\D: = 53 54 46 53 56 4F 4C 31 (STFSVOL1) + GUID 37774c71-...
```
