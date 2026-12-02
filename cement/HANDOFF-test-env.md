# 测试机环境转交（0x7F 卷 / Windows 驱动线）

> 2026-11-14 由 lead 整理。**只写这一段时间里真机验证过的东西**；没验证过的会标「未验证」。
> 接收方：StFS Windows 驱动流（或任何要在这台 VM 上继续做 0x7F / provider 的人）。

---

## 0. 这套环境能干什么

一台 Windows 11（22621）测试 VM，可以从宿主机**完全无人值守**地：

- 起机 / 关窗 / 截图
- 往客机下发并执行 PowerShell 脚本（返回结果落盘）
- 安装/更新内核驱动（测试签名）
- 热插一块带 0x7F 分区的测试盘
- 读客机上的驱动诊断文件

用它验证过的事情（全部有真机读数）：**0x7F 分区 → 卷设备 → 盘符 D: → 用户态读写 → 分区内容**。

---

## 1. 机器与镜像

| 项 | 值 |
| --- | --- |
| QEMU | `F:/Workspace/.tools/qemu/qemu-system-x86_64.exe`（WHPX 加速） |
| 机型 | q35 / 8 GB / 4 核 / `-nic user,model=e1000e` |
| 固件 | `qemu/share/edk2-x86_64-code.fd` + `F:/Workspace/.tools/gui-vars.fd` |
| 系统盘 | `M:/qemu/gui-fresh.qcow2`（**每次测试前从金备份还原**） |
| 金备份 | `M:/qemu/gui-fresh.qcow2.bak-mtn20` |
| 副盘 | `M:/qemu/target40.img` |
| QMP | `127.0.0.1:4498` |
| 串口日志 | `F:/Workspace/.tools/fresh-serial.log` |

**0x7F 测试盘**：`M:/qemu/hotplug7f.img`（64 MiB，raw）

```
MBR 分区：起始扇区 2048（字节偏移 1048576），类型 0x7F
偏移 1048576      : "MTNTEST1"   （原始内容）
偏移 1048576+512  : "MTNWRITE"   （写回环验证时写入，宿主侧核对过）
```

---

## 2. 起机（固定三步）

```bash
cd /f/Workspace/.tools
taskkill //F //IM qemu-system-x86_64.exe
sleep 3
cp /m/qemu/gui-fresh.qcow2.bak-mtn20 /m/qemu/gui-fresh.qcow2   # 还原金备份
python start_fresh_vm.py        # 起 QEMU（后台）
sleep 34
python qmp-boot7.py             # 在 UEFI shell 里敲 fs0: / cd / bootmgfw.efi
```

⚠️ **`qmp-boot7.py` 打字有抖动**（偶发把 `fs0:` 打成 `s0:`）。起机后先截图确认到了桌面，再往下走。

⚠️ **QEMU 进程要放在常驻后台作业里**，否则调用结束会被连带收掉（实测多次）。

---

## 3. 往客机下发指令（HTTP 通道）

| 项 | 值 |
| --- | --- |
| 服务 | `F:/Workspace/.tools/httpsrv/srv.py`，监听 **18082** |
| 客机轮询 | `http://10.0.2.2:18082/next`（客机里 go.ps1 定时拉） |
| 脚本落点 | 把 PowerShell 写到 `F:/Workspace/.tools/httpsrv/next.ps1` |
| 结果落盘 | 客机 POST 到 `/result?tag=<name>` → `F:/Workspace/.tools/results/YYYYMMDD-HHMMSS-result_tag=<name>.json` |
| 下发文件 | 放进 `F:/Workspace/.tools/drv-pkg/`，客机用 `http://10.0.2.2:18082/drv/<文件名>` 取 |

**纪律：整条通道是单文件单入口**（`next.ps1`）+ 共用结果目录。
**同一时间只能有一台 VM、一个写入者**，否则互相踩脚本（实测踩过：这边的脚本被另一台的标签覆盖）。

写脚本的注意点：客机是 **Windows PowerShell 5.1**——不要用 `? :` 三元、不要用 PS7 语法。

---

## 4. 截图

```bash
cd /f/Workspace/.tools
python qmp-shot.py                                  # 抓 PPM
pwsh -NoProfile -File ppm2png.ps1                   # 转 PNG → vm-shot.png
```

判读（**很重要**）：

| 文件大小 | 含义 |
| --- | --- |
| **6613 B** | 客机死了（QEMU 的 'Guest has not initialized the display' 占位） |
| ~30 KB | UEFI shell 文本界面 |
| **~0.9–1.15 MB** | 桌面正常 |
| ~41 KB | 蓝屏（BSOD）界面 |

---

## 5. 热插 0x7F 盘

QMP 的 HMP 接口：

```
drive_add 0 if=none,id=p1,file=M:/qemu/hotplug7f.img,format=raw,cache=none
device_add usb-storage,drive=p1,id=usb1
```

插盘后等 **45–60 秒**再读诊断（要给点火线程 + MountMgr 时间）。

---

## 6. 构建 / 打包 / 安装驱动

### 6.1 构建

```bash
cd /f/Workspace/.tools
bash build_prov.sh <名字> [-D额外宏...]
```

产物：`F:/Workspace/.tools/drv-pkg/<名字>.sys`（已 patch_pe + 签名 + `signtool verify /pa` 自检）。

常用编译开关（我这段时间加的）：

| 开关 | 作用 |
| --- | --- |
| `-DMTN_DEMO_NO_MOUNT` | demo FSD 主动拒绝挂载，卷保持原始态（验 provider 自己的读写用这个） |

### 6.2 打包（INF + catalog）

- INF 必须 **UTF-16LE + BOM**（`F:/Workspace/nxfs-impl-wt-rename/cement/demo/mtn_prov.inf`）
- **每次换 sys 都要改 `DriverVer`**（日期按 **UTC** 取；本地日期会被 Inf2Cat 判「未来」）
- 生成 catalog：
```bash
CAT="/c/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x86/Inf2Cat.exe"
"$CAT" /driver:"F:\\Workspace\\.tools\\mtnpkg" /os:7_X64,8_X64,10_X64
```
- 签 catalog（有就签，pnputil 才接受）：
```bash
ST="/c/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/signtool.exe"
"$ST" sign /fd SHA256 /a /s My /n 'NXFS Test Driver' <catalog 的 Windows 路径>
```

### 6.3 安装（客机内）

```powershell
devcon.exe install C:\mtnpkg\mtn_prov.inf root\MtnBus
```

会弹 **「Windows 无法验证此驱动程序软件的发布者」**：

- 用 `python F:/Workspace/.tools/qmp-accept2.py` 自动点掉（历史成功率约 3/4）
- 手工备用：QMP `input-send-event` 点 (640, 383) 再回车
- **这个对话框会把 go.ps1 卡死**（脚本停在 devcon 不返回），所以装完先确认 `/next` 还在轮询

---

## 7. 把 provider 切到「发布卷」的那一档

驱动有一个运行期档位 `stage`（默认 1 = 只建 bus，不发布卷）。要验 0x7F 必须切到 **4**。

**用 IOCTL 切，不要用注册表预置**（原因见 §8 坑 1、坑 2）：

| 用途 | 设备 | IOCTL | 十进制 | 入参 |
| --- | --- | --- | --- | --- |
| 切档 | `\\.\mtnprovCtl` | `0x804` | `2236432` | `ULONG stage` |
| 读诊断结构 | `\\.\mtnprovCtl` | `0x803` | `2236428` | 无（出参 `mtn_prov_diag_t`） |
| 计数器 | `\\.\mtnprovCtl` | — | `2236416` | 出参 56 字节，`mok@48 / vol_live@52` |

切完**回读确认** `stage=4`，再插盘。

---

## 8. 已知坑（每条都踩过，带症状与解法）

### 坑 1：装之前预置 `ProvStage=4` 会让兜底抢跑
症状：`bus_via=2`（走了 `IoReportDetectedDevice` 兜底）、真正的 `AddDevice` 撞 `DEVICE_BUSY`、
`IoReadPartitionTableEx` 回 `0xC0000010`、`has_disk=0`，读必然失败。
解法：**先装（stage 保持默认 1）→ 再用 IOCTL 切 4**。

### 坑 2：注册表预置可能根本没落地
症状：`Services\mtnprov` 下只有 `Enum`，没有 `Parameters`；冷启动后 `stage` 仍是 1，且**没有任何报错**。
解法：别依赖注册表预置；用 IOCTL 切并回读确认。

### 坑 3：同版本号 INF 不会替换 sys
症状：`pnputil/devcon` 报「设备上的驱动程序包是最新的」，新 sys 根本没装，diag 一直是装前那份。
解法：每次改 `DriverVer` 重签 cat；或先 `pnputil /delete-driver oem0.inf /uninstall`。

### 坑 4：硬杀 QEMU ⇒ ESP 脏 ⇒ `bcdedit` 打不开
症状：`无法打开启动配置数据存储。文件所在的卷已被外部更改，因此打开的文件不再有效。`
解法（已验证）：**复制 store 法**——
```
mountvol S: /s
copy /y S:\EFI\Microsoft\Boot\BCD C:\bcd.copy
bcdedit /store C:\bcd.copy /set {default} testsigning off
bcdedit /store C:\bcd.copy /enum {default}     # 确认 testsigning
copy /y C:\bcd.copy S:\EFI\Microsoft\Boot\BCD
```
（本机启动是从 UEFI shell 手动跑 `bootmgfw.efi`，所以改 BCD 默认项风险为零。`bcdboot C:\Windows /s S: /f UEFI` 重建也**没**解决这个问题。）

### 坑 5：不要在 IRP 分派路径里写文件
症状：在 `IRP_MJ_CREATE`/`DEVICE_CONTROL` 里调 `ZwCreateFile/ZwWriteFile` 写诊断文件，
装完一有 I/O 活动就整机挂（往 C: 写会再进存储栈）。
解法：**只内存计数**，诊断文件由 tick（PASSIVE、非 I/O 上下文）统一写。

### 坑 6：诊断文件的写入时机决定判据真假
症状：dump 写在 rearrive **之前**，于是读到 `rearrive_n=0 / read_n=0`，而实际已经发生——**连续误判两轮**。
解法：dump 点放在状态变化**之后**；或在 tick 里比对计数变化再写。

### 坑 7：在根 PDO 上接管 I/O 会崩
症状：`SYSTEM_SERVICE_EXCEPTION` / `SYSTEM_THREAD_EXCEPTION_NOT_HANDLED`，安装阶段就崩。
三次带护栏的实现全部崩 ⇒ 已证伪。
解法：**无介质时不要把 READ 往下转发**；卷设备上**未答的 DEVICE_CONTROL 也不转发**，
如实回 `INVALID_DEVICE_REQUEST` 并计数（`pdo_io_n` 应恒为 0）。

### 坑 8：在 FSD 卷设备上直接读会自读死锁
症状：用户态读 `D:` 时客机直接死。
原因：`dev->ops->read` 走的是「被挂载的卷」，也就是 FSD 自己挂出来的那台设备。
解法：FSD 读介质要走 **`Vpb->RealDevice`**（fastfat 同款）。**这条仍待 StFS 侧实现。**

### 坑 9：`Test-Path D:\` 不能用来判盘符
卷没有文件系统时它是 `False`，但盘符其实在。
解法：用 `Get-CimInstance Win32_LogicalDisk` 或 `mountvol D: /L`。

### 坑 10：两台 VM 共用一个通道会互相踩脚本
见 §3。

### 坑 11：测试证书 + 信任层 ≠ 微软签名
实测（2026-11-13）：证书装进 **Root + TrustedPublisher**、`testsigning=No` 之后：
```
devcon install root\MtnBus  →  "Device node created ... devcon.exe failed."
sc query mtnprov            →  1060 指定的服务未安装
C:\mtnprov-diag.txt         →  不存在（驱动一次没跑）
客机本身                    →  正常
```
⇒ Win10 1607+ 内核驱动加载只认 Dev Portal 签名（EV + attestation）。**这是使用方/发布方要解决的，不是驱动代码的问题。**

### 坑 12：测试模式下反作弊拒绝运行
EAC：`Windows Kernel Driver Test Signing-mode is not supported by EasyAntiCheat`
BattlEye：`Failed to initialize BattlEye Service: Windows Test-Signing Mode not supported`
⇒ 给游戏用户发「开测试模式」的方案是不可行的。

---

## 9. 观测面（驱动里的诊断）

**主通道：`C:\mtnprov-diag.txt`**（只在状态变化写，纯文本，一行一个字段）。

关键字段：

| 字段 | 含义 |
| --- | --- |
| `stage` / `bus_via` | 当前档位 / 走的是 INF devnode(1) 还是兜底(2) |
| `has_disk` / `enum_rc` / `enum_part` / `enum_target` / `child_n` | 有没有采纳到 0x7F 分区 |
| `arrive_n` / `arrive_rc` / `md_link` | 到达通知 / MountMgr 建链接 |
| `rearrive_n` | 采纳分区后重发到达的次数 |
| `read_n` / `read_ok` / `read_rc` | 请求进来的读 / 成功的读 |
| `write_n` / `write_ok` / `write_rc` | 同上（写） |
| `pdo_io_n` | 根 PDO 收到的数据面 I/O（**应该恒为 0**） |
| `nomedia_n` | 无介质时拦下的读次数 |
| `dc_unans_n` | 未答 DEVICE_CONTROL 被拦下的次数 |
| `e_null_n` / `e_null_pdo` / `e_null_bus` / `e_null_oth` | 落点不明的 IRP 分类（排障用） |
| `s_pdo` / `s_fdo` / `s_gdo_is_fdo` / `s_dos_is_fdo` | 栈形状探针（指针级） |

---

## 10. 一次完整的 0x7F 验证流程（可直接照抄）

```bash
# 1) 宿主机：还原 + 起机
cd /f/Workspace/.tools
taskkill //F //IM qemu-system-x86_64.exe; sleep 3
cp /m/qemu/gui-fresh.qcow2.bak-mtn20 /m/qemu/gui-fresh.qcow2
python start_fresh_vm.py &   # 常驻作业
sleep 34; python qmp-boot7.py
# 2) 写 next.ps1 = 下载 + devcon install + 回读 sc
# 3) 点掉授权对话框：python qmp-accept2.py
# 4) 写 next.ps1 = IOCTL 0x804 切 stage=4 + 回读 diag 确认
# 5) 热插：drive_add/device_add（见 §5），等 60s
# 6) 写 next.ps1 = 读 C:\mtnprov-diag.txt + mountvol + 读 \\.\D:
```

判据（四条缺一不可）：

```
has_disk=1  enum_target=1  child_n=1        ← 分区被采纳
rearrive_n=1  arrive_n=2  arrive_rc=0       ← 重新宣告生效
md_link>=1   mountvol D: /L 指向我们的卷    ← 卷被发布 + 有盘符
read_ok>0                                   ← Windows 真的读过
pdo_io_n=0                                  ← 根 PDO 干净
```

---

## 11. 当前状态（2026-11-14 定格）

| 判据 | 状态 | 读数 |
| --- | --- | --- |
| 卷 devnode | ✅ | `mountvol D: /L` → `\\?\Volume{…}` |
| 盘符 | ✅ | `Win32_LogicalDisk` 有 `D:` |
| FSD 挂载 | ✅ | `mount_vol=23 / probe_n=23 / probe_ok=1 / mount_ok=1 / vol_live=1` |
| 读回环 | ✅ | 用户态 `\\.\D:` 读回 `MTNTEST1` |
| 写回环 | ✅ | 写 `MTNWRITE`；宿主侧镜像同偏移 `4d544e5752495445` |
| 热插不崩 | ✅ | `pdo_io_n=0`、`dc_unans_n>0` |
| 不依赖测试模式 | ❌（使用方问题） | 见坑 11 |

**注**：读/写回环那两条是在 `-DMTN_DEMO_NO_MOUNT`（demo FSD 拒绝挂载、卷保持原始态）下测的。
FSD 挂载的读/写（也就是用户访问 `D:\file` 那种）**没做**——见 §12。

---

## 12. 没做完的（交给下一手）

1. **FSD 挂载后的文件级读写**：demo FSD 可以在 `fs_mount` 里从 `vpb->RealDevice` 拿底层设备，
   用 `mtn_device_ops_t.read/write` 读介质；**不要**用 `MountVolume.DeviceObject`（会自读死锁，见坑 8）。
2. **写转发改成异步正规形态**：现在是同步骨架（`mtn_prov_write_sync`，整扇区对齐 + 首尾 read-modify-write），
   最终应改成 `IoAllocateIrp(disk->StackSize)` + 抄 stack 参数 + 完成例程回填原 IRP。

---

## 13. 文件清单（相对 `F:/Workspace/`）

```
.tools/start_fresh_vm.py     起机（QMP 4498）
.tools/qmp-boot7.py          UEFI shell 里引导 Windows
.tools/qmp-shot.py           截图 → vm-shot.ppm
.tools/ppm2png.ps1           PPM → PNG
.tools/qmp-accept2.py        点掉「无法验证发布者」
.tools/build_prov.sh         构建+patch+签名 一条龙
.tools/httpsrv/srv.py        HTTP 通道服务（18082）
.tools/httpsrv/next.ps1      下发给客机的脚本（单入口）
.tools/results/              客机回传结果
.tools/drv-pkg/              下发文件目录（sys/cer/inf/devcon 都放这）

nxfs-impl-wt-rename/cement/src/mtn_win_provider.c   provider 全部实现
nxfs-impl-wt-rename/cement/src/mtn_win_priv.h       诊断结构 + 内部声明
nxfs-impl-wt-rename/cement/demo/mtn_testdrv.c       demo FSD + 控制设备 + 编译开关
nxfs-impl-wt-rename/cement/demo/mtn_prov.inf        INF（UTF-16LE，双 HardwareID）
nxfs-impl-wt-rename/cement/README.md                ④ 接口发布的完整实测记录
```

---

## 14. 一句话交接

> 0x7F 卡了很多年的真实原因不是「Windows 不认自定义分区类型」，而是**没人给它发一个卷设备**。
> provider 把这层补上之后，卷、盘符、挂载、读写全通；剩下的都是 FSD 侧的活（读走 `Vpb->RealDevice`），
> 以及签名（使用方/发布方决策）。
