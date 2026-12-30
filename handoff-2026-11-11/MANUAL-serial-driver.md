# 人工介入手册：给 nano11 装串口驱动（QGA 路线）

> 什么时候用：队友的 HTTP 计划任务路线不通，且自动注入串口驱动被卡住时。
> 前提：底片已备份 → `M:/qemu/bak/nano11dev.qcow2.MASTER-20261110`（sha256 已校验）。
> **任何操作都不要直接改 `M:/qemu/nano11-golden.vhd` 以外的原件；出问题就用 bak 恢复。**

## 0. 一句话原理

```
qemu-ga 需要一个能打开的串口（COM1/COM2）；
nano11 是精简镜像，缺 serial.sys / msports.inf 这两类驱动 ⇒ 装回去即可。
```

## 1. 挂载镜像（管理员 PowerShell）

```powershell
$vhd = 'M:\qemu\nano11-golden.vhd'
$im  = Mount-DiskImage -ImagePath $vhd -PassThru
$vol = $im | Get-DiskImage | Get-Disk | Get-Partition |
        Where-Object { $_.Type -eq 'Basic' } | Get-Volume |
        Where-Object { $_.FileSystemLabel -ne 'ESP' } | Select-Object -First 1
$P = $vol.DriveLetter + ':'          # 例如 P:
Write-Host "系统盘挂到 $P"
```

确认是系统盘：
```powershell
Test-Path "$P\Windows\System32\config\SYSTEM"    # 应为 True
```

## 2. 确认到底缺什么（先看清，再动手）

```powershell
# 驱动文件在不在
Test-Path "$P\Windows\System32\drivers\serial.sys"
Test-Path "$P\Windows\System32\drivers\msports.sys"
Test-Path "$P\Windows\INF\msports.inf"
```

**结果决定做法：**

| 结果 | 做法 |
| --- | --- |
| 三个都在 | 不是“缺文件”，是**没装/没绑定** ⇒ 跳到 §4 用 pnputil 装 |
| 文件缺 | 从 §3 取文件补进来 |

## 3. 从本机完整 Win11 取 in-box 驱动

```powershell
# 挂一份完整 Win11（VBox 用的那个，今晚已弃用但文件在）
$src = Mount-DiskImage -ImagePath 'F:\Workspace\vm\win11\win11.qcow2' -PassThru
$sv  = $src | Get-DiskImage | Get-Disk | Get-Partition | Get-Volume |
       Where-Object { Test-Path ($_.DriveLetter + ':\Windows\System32') } | Select-Object -First 1
$S = $sv.DriveLetter + ':'

# 拷三个文件进 nano11
Copy-Item "$S\Windows\System32\drivers\serial.sys"  "$P\Windows\System32\drivers\" -Force
Copy-Item "$S\Windows\System32\drivers\msports.sys"  "$P\Windows\System32\drivers\" -Force
Copy-Item "$S\Windows\INF\msports.inf"               "$P\Windows\INF\" -Force
Copy-Item "$S\Windows\INF\msports.PNF"               "$P\Windows\INF\" -Force -ErrorAction SilentlyContinue
```

## 4. 让 Windows 注册这个驱动（离线改注册表）

```powershell
reg load HKLM\NANO11SYSTEM "$P\Windows\System32\config\SYSTEM"
# 确认串口类驱动允许安装（Service 项存在且 Start=1 或 3）
reg query "HKLM\NANO11SYSTEM\ControlSet001\Services\serial" /v Start
reg query "HKLM\NANO11SYSTEM\ControlSet001\Services\msports" /v Start
reg unload HKLM\NANO11SYSTEM
```

如果 `serial`/`msports` 服务项缺失，需要从源镜像导出后导入：
```powershell
reg load HKLM\SRCSYS "$S\Windows\System32\config\SYSTEM"
reg export "HKLM\SRCSYS\ControlSet001\Services\serial"  $env:TEMP\serial.reg /y
reg export "HKLM\SRCSYS\ControlSet001\Services\msports" $env:TEMP\msports.reg /y
reg unload HKLM\SRCSYS
reg load   HKLM\NANO11SYSTEM "$P\Windows\System32\config\SYSTEM"
reg import $env:TEMP\serial.reg
reg import $env:TEMP\msports.reg
reg unload HKLM\NANO11SYSTEM
```

## 5. 卸载、转回 qcow2、起机验证

```powershell
# 卸载两个镜像
Dismount-DiskImage -ImagePath 'M:\qemu\nano11-golden.vhd'
Dismount-DiskImage -ImagePath 'F:\Workspace\vm\win11\win11.qcow2'
```

```powershell
# 转 qcow2（保留新名字，别覆盖底片）
& 'F:\Workspace\.tools\qemu\qemu-img.exe' convert -p -f vpc -O qcow2 `
   'M:\qemu\nano11-golden.vhd' 'M:\qemu\nano11-golden-serial.qcow2'
```

**验证（唯一判据）：**
```powershell
# 用新镜像起机，挂 isa-serial，然后看客机里有没有 COM
# 若 SERIALCOMM 出现 ⇒ 成功
```

队友那边有一条现成的验证命令（`lab.probe.json` 指向新镜像 + `run.cmd probe-golden`），
起来后读 `HKLM\HARDWARE\DEVICEMAP\SERIALCOMM`：**有 COM1/COM2 ⇒ 通**。

## 6. 出问题怎么回滚

```powershell
Copy-Item 'M:\qemu\bak\nano11dev.qcow2.MASTER-20261110' 'M:\qemu\nano11dev.qcow2' -Force
# 或直接用 bak 里的 vhd 重新 convert
```

## 7. 一句话总结

```
缺的是 Windows 自带的 serial.sys/msports.inf 两个文件 + 服务项，
从本机那份完整 Win11 里取，塞进 nano11，转回 qcow2，起机看 SERIALCOMM。
**全程不需要下载任何东西。**
```