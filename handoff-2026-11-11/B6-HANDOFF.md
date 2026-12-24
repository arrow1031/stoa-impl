# B6 交接 — 2026-11-11 01:37（QEMU 环境打通，含一条回归证据）

## 一、最大的成果：可用、可复现、全自动的客机环境

```
引擎   : QEMU 11.1.0 (F:\Workspace\.tools\qemu\qemu-system-x86_64.exe)，whpx，q35
镜像   : M:/qemu/nano11-golden-http.qcow2（13 GB）+ 每轮新 overlay（gui-overlay.qcow2）
         **底片已备份**：M:/qemu/bak/*.MASTER-20261110（sha256 已校验）
启动   : OVMF pflash（code 只读 + vars 每轮从 M:/qemu/nano11-vars.fd 复制）
         SATA 系统盘（if=virtio 会立刻停机，已确认不可用）
网络   : -nic user,model=e1000e ⇒ 客机 10.0.2.15，可访问宿主 10.0.2.2
控制面 : HTTP 服务（.tools/httpsrv/srv.py，端口 18082）
         /ping /go /run.ps1 /setup /drv/<file> /result(POST) /t?step=<step>
自启   : 客机计划任务 StfsAgent + StartUp\stfsagent.cmd ⇒ **开机零输入自动跑**
取证   : 每步 /t?step 上报；transcript POST 到 .tools/results/*.json
```

**实测链路（多次复现）**：
```
01:59:10 /t?step=start → mkdir → ping_ok_200 → go_pulled → go_ran → end
```

## 二、驱动部署链路（已验证）

```
① HTTP 下载 6 个文件（stfs.sys / stfs-fsd.sys / stfs.inf / stfs.cat / cer / devcon.exe）
② certutil -addstore TrustedPublisher + Root
③ pnputil /add-driver stfs.inf /install   ⇒ 装进驱动库（oem0.inf）
④ devcon install stfs.inf root\StfsVolume ⇒ **创建设备节点**（关键：pnputil 不建节点）
⑤ devcon update / restart                 ⇒ 换驱动 / 重启设备
```

## 三、两条硬结论（都有原始证据）

### 结论 1：两个 devnode，一好一坏，坏的是“装了两遍”
```
ROOT\SYSTEM\0001  StFS Volume (MOUNTDEV provider)   OK    CM_PROB_NONE
ROOT\SYSTEM\0002  StFS Volume (MOUNTDEV provider)   Error CM_PROB_FAILED_ADD
```
对应代码（stfs_win.c:4913）：`if (g_stfs_prov_dev != NULL) return STATUS_DEVICE_BUSY;`
**⇒ 今晚在 VBox 上反复看到的 CM_PROB_FAILED_ADD，很可能一直是“第二个实例装不进去”，
   而不是“驱动起不来”。之前所有“设备 Error ⇒ 驱动坏了”的推断都要重看。**
证据：.tools/evidence/two-devnodes-proof.txt

### 结论 2：新驱动（BuildId=526）产生回归
```
旧驱动（10/26 构建）: 0001=OK                              StFSDiag 无 ProvBuildId
新驱动（BuildId=526）: 0001=Error, 0002=Error               ProvBuildId=526
                                                          ProvAddEntry=1 ProvAddPath=1
                                                          ProvAddWin=1  ProvAddDup=1
                                                          ProvIfRc=0xC00000BB (STATUS_NOT_SUPPORTED)
```
**⇒ 今晚的驱动改动把原本 OK 的 devnode 也弄成 Error 了（回归确认）。**
**⇒ `ProvIfRc=0xC00000BB` 是 MOUNTDEV 接口注册失败的直接证据，两版共有，卷发不出去可能死在这里。**
证据：.tools/evidence/2026-11-11_0129_BuildId526_regression.txt + ..._0121_old_driver_baseline.txt

## 四、当前阻塞点（明确、可修）

```
问题：换驱动需要**与 sys 匹配的 .cat**；本机没有 inf2cat（WDK 组件）
     ⇒ 无 cat 时 devcon update rc=2；有旧 cat 时会弹“始终安装”需人工确认
     ⇒ 无人值守在“换驱动”这一步被卡住

证据：无 cat 轮次 devcon update rc=2，ProvBuildId 仍 526；
     有 cat + DriverVer 递增 1.525 的那一轮，用户点“始终安装”后成功换到 526。

解法（按代价排序）：
  a) 装 WDK 的 inf2cat + signtool，每次换 sys 后重新生成并签名 cat（最正）
  b) 把镜像做成“测试签名模式”（bcdedit /set testsigning on），一次性配置
  c) 接受人工点一次“始终安装”（临时）
```

## 五、下一步（环境已就绪，每轮 3 分钟）

```
① 解决 cat 生成（上文 a）⇒ 换驱动全自动
② 用 48f9928 的驱动复测（sha 847d8926…，已构建好放在 /tmp/wt48）
   预期：若 0001 恢复 OK ⇒ 回归出在今晚 4 个提交里 ⇒ 继续二分
③ 查 ProvIfRc=0xC00000BB：
   IoRegisterDeviceInterface 返回 STATUS_NOT_SUPPORTED 的可能原因：
   · 接口 GUID / 类 GUID 未在 INF 注册；
   · 在错误的 IRQL 或错误的设备对象上调；
   · 该 devnode 本就没有 MOUNTDEV 所需的分区/卷 PDO。
```

## 六、可直接复用的命令

```bash
# 起客机（宿主驱动，overlay 起点固定）
pwsh -c 'Stop-Process qemu-system-x86_64 -Force'
cp -f /m/qemu/nano11-vars.fd F:/Workspace/.tools/gui-vars.fd
F:/Workspace/.tools/qemu/qemu-system-x86_64.exe -accel whpx -accel tcg -machine q35 -nodefaults \
  -vga std -no-reboot -no-shutdown -m 8192 -smp 4 -nic user,model=e1000e \
  -device qemu-xhci -device usb-kbd -device usb-tablet \
  -drive if=pflash,format=raw,readonly=on,file=F:/Workspace/.tools/qemu/share/edk2-x86_64-code.fd \
  -drive if=pflash,format=raw,file=F:/Workspace/.tools/gui-vars.fd \
  -drive file=M:/qemu/gui-overlay.qcow2,format=qcow2,media=disk

# 读数
ls -t F:/Workspace/.tools/results/ | head -1 | xargs cat
```
## 七、01:47 追加：回归定位 + 驱动切换机制

### 回归定位（硬证据）

| 驱动 | 文件 | ProvBuildId | ROOT\SYSTEM\0001 |
| --- | --- | --- | --- |
| 48f9928（今晚之前） | stfs-847D8926.sys | **377** | **OK / CM_PROB_NONE** |
| 当前 HEAD（今晚 4 个提交） | stfs.sys | **526** | **Error / CM_PROB_FAILED_ADD** |

⇒ **回归确实出在今晚的提交里**，候选（48f9928..HEAD 的驱动改动）：
```
4f7e984  ChildVol 全局回退（AddDevice 路径上的注册表读）
dfb2f3d  ProvMark 改 PASSIVE 直写（在 AddDevice 里写注册表）
8db657b / ab34793  前置声明（编译修复，逻辑应为 no-op）
bf9d0b8  注释闭合修复（no-op）
```

### 驱动切换机制（重要教训）

```
× 只改服务 ImagePath ⇒ 不生效
  实测 ImagePath=\SystemRoot\System32\drivers\stfs-AD1017BB.sys，但 ProvBuildId 仍 377
  ⇒ root 枚举的 PnP 设备按 DriverStore 绑定加载，ImagePath 不是权威

× devcon disable 后替换 drivers\stfs.sys ⇒ 文件被占，替换静默失败
  实测 disable 后 'service now = Running'，驱动没有真正卸载

√ devcon update <inf> root\StfsVolume + INF DriverVer 递增 ⇒ 能换，但要有有效 .cat
  无 cat ⇒ devcon update rc=2；旧 cat ⇒ 弹“始终安装”需人工点

⇒ 可靠路径 = 让 .cat 与 sys 同源（装 WDK 的 inf2cat 重新生成并签名）
```

### 下一步（按序）

```
1. 装 WDK inf2cat（或等价物）⇒ 每次换 sys 后重新生成并签名 cat ⇒ 无人值守换驱动
2. 用 -DSTFS_PROV_NO_MARKS 构建当前 HEAD（已构建，sha=ad1017bb）验证是否 dfb2f3d 致回归
3. 若排除 ProvMark ⇒ 查 4f7e984 的 ChildVol 全局回退注册表读
4. ProvIfRc=0xC00000BB 单独立项（两版共有，是卷发布失败的直接原因）
```
## 八、01:58 追加：换驱动五条路全部试过，卡在同一个东西上

| 尝试 | 结果 | 真实原因 |
| --- | --- | --- |
| 改服务 ImagePath | **不生效** | root 枚举的 PnP 设备按 DriverStore 绑定加载 |
| 替换 drivers\stfs.sys | **静默失败** | 文件被占（devcon disable 后 service 仍 Running） |
| 删掉 CatalogFile | devcon update rc=2 | devcon 仍校验驱动包 |
| 无匹配 cat + pnputil | rc=0xE000024B | 哈希不在目录文件中（cat 与 sys 不匹配） |
| testsigning + nointegritychecks | **客机起不来（QEMU 暂停）** | 该 nano11 镜像不接受 |

**⇒ 全部卡在 `.cat`。唯一根治：装 WDK 的 `inf2cat`（本机没有），每次构建后重新生成并签名 catalog。**

**在那之前，装驱动的可行路径只有一条：`devcon update` + 人工点「始终安装」（你已点过两次，都成功）。**

### 环境可重建性（今晚最值钱的资产）

```bash
# 任何时候回到干净起点（已验证可用）
rm -f M:/qemu/gui-overlay.qcow2
F:/Workspace/.tools/qemu/qemu-img.exe create -f qcow2 \
  -b M:/qemu/nano11-golden-http.qcow2 -F qcow2 M:/qemu/gui-overlay.qcow2
cp -f M:/qemu/nano11-vars.fd F:/Workspace/.tools/gui-vars.fd
# 起机（见第七节命令）
```

**实测：重建后 QEMU 正常启动（窗口标题 `QEMU`，非 `[Paused]`）。**
**⇒ 任何一轮跑坏，30 秒回到同一状态；这与 VBox 那条线有本质区别。**

### 停工时的状态

```
客机       : 干净 overlay，已启动，未装 StFS 驱动（= 已知基线）
HTTP 服务  : 18082 运行中（/ping /go /run.ps1 /setup /drv/<file> /result /t）
结果目录   : .tools/results/ 保存全部历史 transcript
驱动包     : .tools/drv-pkg/（当前放的是 HEAD+NO_MARKS，sha=ad1017bb）
待办第一件 : 装 inf2cat，让 cat 与 sys 同源
待办第二件 : 用 4f7e984 / dfb2f3d 各构建一次，二分出回归提交
```
## 九、03:22 决定性结论：FAILED_ADD 是重复安装的产物，不是驱动缺陷

### 干净环境的首次安装（全新 overlay，无任何驱动残留）

```
cat bytes = 2206（完整 catalog，含 stfs.sys + stfs-fsd.sys + stfs.inf）
pnputil : 已成功添加驱动程序程序包（oem0.inf）      rc=0
devcon  : Device node created / Drivers installed successfully  rc=0

stfsvol : Running

Status            Problem        FriendlyName                    InstanceId
OK                CM_PROB_NONE   即插即用软件设备枚举器          ROOT\SYSTEM\0000
OK                CM_PROB_NONE   StFS Volume (MOUNTDEV provider) ROOT\SYSTEM\0001

StFSDiag:
  ProvAdd = 1        ProvAddEntry = 1    ProvAddName = 1
  ProvAddPath = 1    ProvAddWin = 1      ProvAlive = 1
  ProvIfRc = 3221225659 (0xC00000BB)    VolBusRel = 0
```

**⇒ 结论 1：干净环境首次安装，设备 = OK / CM_PROB_NONE，服务 = Running，驱动活着。**
**⇒ 结论 2：`CM_PROB_FAILED_ADD` 一直是“在已有节点上重跑 AddDevice”的产物**
```
stfs_win.c:4913  if (g_stfs_prov_dev != NULL) return STATUS_DEVICE_BUSY;
⇒ devcon update / restart 会再触发 AddDevice，旧 FDO 还在 ⇒ DEVICE_BUSY ⇒ FAILED_ADD
⇒ 今晚在 VBox 上反复看到的 Error，全部是这一类，不是驱动损坏
```

### 仍未解决的问题（唯一）

```
ProvIfRc = 0xC00000BB (STATUS_NOT_SUPPORTED)  ⇒ MOUNTDEV 接口注册失败
⇒ 卷发布不了，就是这个原因
⇒ 两版驱动（377 / 526）都有，是长期存在的缺陷，不是今晚引入的
```

### 修好的两条关键链路（今晚新增）

```
① 完整 catalog 生成（无需 inf2cat）：
     makecat.exe（WDK 自带）+ 手写 CDF（必须列全 INF 会安装的所有文件）
     + signtool /fd sha256 签名
     实测：pnputil rc 从 -536870325(哈希不匹配) 变成 0
     坑：MSYS/Git-Bash 会把 /fd 转成路径 ⇒ 必须 export MSYS_NO_PATHCONV=1

② 开机自启固化进镜像（已注入 nano11-golden-auto.qcow2）：
     StartUp\stfsagent.cmd → 每次开机拉 http://10.0.2.2:18082/run.ps1 并运行
     实测：新 overlay 启动零输入即上报 /t?step=go_launched
```

### 下一轮的第一件事

```
查 ProvIfRc=0xC00000BB：为什么 IoRegisterDeviceInterface(MOUNTDEV) 返回 NOT_SUPPORTED
线索方向：接口 GUID 是否在 INF 的 [Interfaces] 或 driver 里正确引用；
          该调用是否在正确的设备对象上；MOUNTDEV 类接口的注册要求。
而这一轮已经具备条件：改一行 → 3 分钟拿到读数。
```
## 十、03:26 澄清：`ProvIfRc = 0xC00000BB` **不是缺陷，是设计**

```c
/* ★2026-11-07（B 方案关键）：静态/root 枚举路径不再注册 MOUNTDEV 接口。
   原因：这条路径的 PDO 是 root 枚举出来的假设备，在它上面注册接口会让 MountMgr
   给假设备建卷，而真实分区永远拿不到 \\?\Volume{GUID}。
   现在只保留"真实卷设备"那条路径（StfsWinDynamicProviderCreate）负责发布。 */
ist = STATUS_NOT_SUPPORTED;                 /* 故意的 */
StfsWinProvMark(L"ProvStaticSkip", 1u);
StfsWinProvMark(L"ProvIfRc", (ULONG)ist);
```

**⇒ `ProvIfRc=0xC00000BB` + `ProvStaticSkip=1` = 静态路径按设计跳过，不是错误。**
**（这是今晚第三次“把有意的标记当成故障” —— 前两次：`letter='3'`、`FAILED_ADD`）**

### 那真正要跑的是哪条路径

```
静态/root 路径  : 已跳过（设计如此）
动态卷路径      : StfsWinDynamicProviderCreate —— 需要**真实的卷设备**（child PDO）
                  即：要有挂载中的 StFS 卷，才会注册 MOUNTDEV 接口、才会发布 Volume GUID
```

**⇒ 所以下一步不是“修 ProvIfRc”，而是“让客机里真的有一个挂载的 StFS 卷”。**

### 下一轮的正确任务

```
1. 给 QEMU 客机挂一块文件型目标盘（第二块 SATA 盘，qcow2）
2. 在客机里用 StFS 工具分区 + 格式化（tools/stfs_use 或 format provider）
3. 挂载 ⇒ 触发 StfsWinDynamicProviderCreate ⇒ 观察：
     VolChildN / VolFdoN / VolIfRc / VolNameQ / VolIdQ / VolIfEnabled
4. 判据：mountvol 出现 \\?\Volume{GUID}，Get-Volume 报 FileSystem=StFS
```

**而这条路径今晚第一次可以“改一行 → 3 分钟拿到读数”地跑起来。**
## 十一、03:52 突破：卷发布的链路是通的，断在 CRC

### FSD 已正确加载（今晚第一次）

```
sc create stfs type= filesys start= system      ← 正确规格（之前两次都错了）

stfs     Running  System          ← FILE_SYSTEM_DRIVER + SYSTEM_START
stfsvol  Running  Manual
DriverLoaded = 1   FsRegistered = 1   FsdBuild = 367
```

**⇒ 之前“卷发布不了”的另一半原因：FSD 从来没有以正确身份注册过。**
（`type= kernel` 缺 PnP 语义；`type= filesystem` 是拼写错误，`sc` 只认 `filesys`）

### 挂载尝试的真实失败点

```
MountCalls    = 1        收到卷到达
MountVolIrp   = 1        卷到达 IRP 到手
MountVolTgtStack = 9     目标设备栈深度正常
MountVolRealDevNull/TgtNull/VpbNull = 0/0/0   ← 三个指针都不是空
MountTry      = 4        尝试 4 次
MountFail     = 1                                                
MountFailRc   = 3221225807 = **0xC000003F = STATUS_CRC_ERROR**
MountVolRc    = 0xC000003F
IoReads       = 2   IoOffLo = 67108864（64 MB = 次级账本 LBA 131072）
LedgerParseRc = 0xFFFFFFDB（-37）
Mounted       = 0
```

**⇒ 链路每一环都通了：IRP 收到、栈正常、指针非空、读到了次级账本 —— 然后 CRC 校验失败。**

### 这意味着什么

```
不是“卷发不出去”，而是“读到盘上的数据 CRC 不对”。
两个可能：
  a) d0_mkfs 写出的账本与驱动期望的格式/版本不一致
  b) 读取偏移或长度不对（读了 64MB 处 = 次级账本，可能该读主账本 LBA 65536 = 32MB）
```

**`IoOffLo=67108864` 是最值得查的一行：64 MB = LBA 131072 = `secondary_ledger_lba`。**
**如果驱动在“首次挂载”时不该先读次级账本，那就是读路径的问题而不是格式问题。**

### 这一刻的意义

```
今晚之前："卷发布不了，不知道为什么"（一晚上在红/绿之间猜）
现在    ："FSD 收到卷到达、栈正常、读到次级账本、CRC 失败、读偏移 64MB"

⇒ 问题被压缩到一行可验证的假设上，而验证它只需要改一行 + 3 分钟一轮。
```
## 十二、04:00 **卷发布成功** —— 今晚的核心目标达成

### 完整的成功链路（全部有诊断键为证）

```
0x7F 分区（tools/build/d0_mkfs.exe 新格式，OEM="STFS    "）
  ↓
FSD 认领   : stfs Running / System（type=filesys start=system）
账本解析   : ClusterCountLo=23878  ClusterSize=4096      ← 解析成功
卷到达     : MountVolIrp=1  MountVolRc=0  MountVolTgtStack=9
挂载       : Mounted=1  MountFail=0  MetaOpenRc=0
发布       : MountPublished=1  MountPublishRc=0
MountMgr   : MountDevNameQ=1（来问设备名了）
  ↓
**\\?\Volume{5aa48ed9-0000-0000-0000-100000000000}\**   ← mountvol 里真的出现了
```

**`5aa48ed9` 正是 d0_mkfs 写入的 MBR 磁盘签名 ⇒ 卷身份与盘上数据对得上。**

### 今晚一共修掉四层（每层都“看起来在工作”）

| 层 | 症状 | 根因 | 修法 |
| --- | --- | --- | --- |
| 环境 | 同一命令三种结果 | VBox 状态污染 | 换 QEMU，overlay 每轮重建 |
| 驱动安装 | pnputil rc=0xE000024B | .cat 与 .sys 不匹配 | makecat + 手写 CDF（列全所有文件）+ signtool |
| FSD 身份 | 分区无人认领 | `sc create type=filesystem` 拼错（只认 `filesys`）；`type=kernel` 也错 | `type= filesys start= system` |
| 盘格式 | 账本 CRC 失败 0xC000003F | 用了 40 天前的 d0_mkfs（写 `NXFS`），驱动找 `STFS` | 改用 `tools/build/d0_mkfs.exe` |

### 现在的状态

```
✅ 客机：QEMU nano11，30 秒可回到干净起点，开机零输入自启
✅ 驱动：部署无人值守、provider + FSD 都正确运行
✅ 卷  ：发布到 MountMgr，\\?\Volume{GUID} 可见
⏳ 待办：给卷分配盘符（Set-Partition 卡住，新卷无载体时较慢/可能需 \\?\Volume{} 路径）
⏳ 待办：读写验证（盘符可访问后 dir/mkdir/write/read）
```

### 一句话

**“0x7F 平台不认”这个结论是错的 —— 卷能发布，只是中间有四层各自“看起来在工作”的错位。**
## 十三、04:28 **端到端全部打通** —— B6 核心目标达成

### 完整链路（每一步都有诊断键/实测输出）

```
格式化   : tools/build/d0_mkfs.exe，OEM="STFS    "，ledger valid=1
挂载     : FSD（type=filesys start=system）认领 0x7F 分区
账本     : ClusterCountLo=23878  ClusterSize=4096
发布     : Mounted=1  MountPublished=1  MountPublishRc=0  MountDevNameQ=1
Volume   : \\?\Volume{5aa48ed9-0000-0000-0000-100000000000}\  （mountvol 可见）
盘符     : D:（Explorer 自动挂载，卷标 StFS-VOL，93.0 MB）
读       : dir D:\ → 卷序列号 3992-E4C8，根目录可枚举，97,611,776 可用字节
写       : RwMount=1 重启后  RwOptinSeen=1 RwOptinRc=0 RwMounted=1 IoWrites=116
          write OK / content = hello-stfs-from-guest（回读一致）
```

### 读写开关的正确用法（今天踩的最后一坑）

```
驱动在**挂载卷时**读 `Parameters\RwMount`，不是随时读。
⇒ 顺序必须是：写 RwMount=1 → **重启** → 挂载时读到 → RwMounted=1 → 可写
⇒ 先挂载再改注册表无效：RwOptinSeen=0 / RwOptinRc=0xC0000034 / RwMounted=0
```

### 今晚从“不知道为什么”到“知道为什么”的完整清单

| # | 现象（曾以为是） | 真因 | 判据 |
| --- | --- | --- | --- |
| 1 | 卷发布不了（0x7F 平台不认） | 四层错位叠加 | Volume GUID 出现在 mountvol |
| 2 | 驱动装不上（签名） | cat 漏了 stfs-fsd.sys | pnputil rc=0 |
| 3 | 分区无人认领 | `sc create type=filesystem` 拼错 | stfs Running/System |
| 4 | 挂载 CRC 失败 | 旧 mkfs 写 NXFS | LedgerParseRc + ClusterCountLo 有值 |
| 5 | 写入被拒（写保护） | RwMount 读取时机 | RwOptinSeen=1 → RwMounted=1 |

### 结论修正（三条“看起来像故障、其实是设计”）

```
✗ CM_PROB_FAILED_ADD    → 多为“装第二遍”的产物
✗ ProvIfRc=0xC00000BB   → 静态路径**故意**跳过
✗ 磁盘写保护            → RO 模式的预期行为（RwMount=0）
```