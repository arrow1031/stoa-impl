# 离线救盘标准流程（今晚第 1 次实战后定稿）

> 适用：客机因驱动改动**起不来**（开机即崩），无法通过客机内命令自救。
> 铁律：**凡动 DriverEntry / 开机路径的改动，先确认这条通道可用**，再动手。

## 0. 前提检查（30 秒）
```powershell
net session > $null 2>&1; if ($LASTEXITCODE -ne 0) { 'NOT-ADMIN：这条流程跑不了，先拿管理员' }
```

## 1. qcow2 → VHD（不需要管理员）
```powershell
qemu-img convert -f qcow2 -O vpc M:/qemu/gui-overlay.qcow2 M:/qemu/overlay-fix.vhd
qemu-img info M:/qemu/overlay-fix.vhd    # 校验：format vpc、virtual size 对上
fsutil sparse setflag M:\qemu\overlay-fix.vhd 0   # 必须：否则 Mount-DiskImage 报 0xc03a001a
```

## 2. 挂载 + 覆盖 + 卸载（**必须管理员**）
```powershell
pwsh -NoProfile -File F:\Workspace\.tools\fix-overlay-elevated.ps1
```
脚本内部等价于：
```
Mount-DiskImage → Get-Disk → Set-Disk -IsOffline $false
→ 找 Windows 分区（Size>10GB）→ 必要时 Add-PartitionAccessPath 分配盘符
→ 备份旧 stfs-fsd.sys 为 .bak → 覆盖成新驱动 → 打印前后 sha
→ Dismount-DiskImage
```
**判读**：打印的『old sha』必须等于坏版本（例如 IGNITE 8854CD8A…），
『new sha』必须等于目标版本；不一致就不要往下走。

## 3. VHD → qcow2（不需要管理员）
```powershell
qemu-img convert -f vpc -O qcow2 M:/qemu/overlay-fix.vhd M:/qemu/gui-overlay-new.qcow2
Move-Item M:/qemu/gui-overlay.qcow2 M:/qemu/gui-overlay.bad.qcow2 -Force
Move-Item M:/qemu/gui-overlay-new.qcow2 M:/qemu/gui-overlay.qcow2
```
注意：转回 qcow2 会**丢 backing 链**（变成 60 GiB 虚拟、约 20 GiB 实的独立镜像），可接受。

## 4. 起机 + 四步确认
```
1) QEMU 进程活着（不是 0）
2) /next 通道活（http-hits.log 有 5 秒一条的轮询）
3) 客机内：driver sha 是目标版本；D:\ 可打开；D_open=True
4) 诊断键：目标版本应有的键在、目标版本不该有的键 absent
   （例：RESTORE 版必须 PpnRegRc/PpnCbN = absent）
5) FsdBootSec 是新值（区别于出事前那个）
```

## 5. 今晚踩过的坑（别再踩）
```
· Mount-DiskImage 对**稀疏** VHD 直接拒绝（0xc03a001a）⇒ 先 fsutil sparse setflag 0
· M: 盘开了压缩也会被拒 ⇒ compact /U <file>
· 权限不足报 0x80070522（A required privilege is not held）—— 不是文件问题
· base 救援盘（nano11-golden-auto.qcow2 + -snapshot=on）**不能当通用救援**：
  它自带的自动化是一次性的（GET /drv/<name> + /ping），不轮询 /next，无法被指挥
· 抢「客机崩溃前的几十秒窗口」下命令不可靠：窗口有时有、有时没有
```

## 6. 一个可选的改进（下次做）
```
HTTP 服务已支持 /setup → setup.ps1、/run.ps1 → run.ps1、/go → go.ps1、/next → next.ps1 四路热更新。
⇒ 只要客机的启动任务固定去拉 /run.ps1（而不是镜像里烤死一份），
   我们就永远能在**下一次开机**时换成任意救援脚本 ⇒ 崩溃时不再需要管理员通道。
建议：把 base 镜像的启动任务改成「每次开机 iwr /run.ps1 → 执行」，即 setup.ps1 的现有形态。
```
