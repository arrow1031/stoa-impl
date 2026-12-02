# B6 原生卷身份实现方案（不走虚拟盘）

## 结论

StFS 继续作为原生 FSD：保留 IoRegisterFileSystem、IRP_MN_MOUNT_VOLUME、共享核心与现有读写路径；不改成 VHD/虚拟磁盘。

但 Windows 的卷身份不是 FSD 自己凭命名设备对象就能发布的。系统文档规定：

- VPB 把物理/虚拟磁盘设备对象与 FSD 的卷设备对象关联；RealDevice 由 I/O 管理器设置，DeviceObject 才由 FSD 设置。
- MountMgr 客户端必须通过 PnP 设备接口通知到达；IoRegisterDeviceInterface 的第一个参数必须是真正的 PDO。
- MountMgr 随后向卷驱动发送 QUERY_DEVICE_NAME、QUERY_UNIQUE_ID、QUERY_SUGGESTED_LINK_NAME。

官方依据：

- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_vpb
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-ioregisterdeviceinterface
- https://learn.microsoft.com/en-us/windows-hardware/drivers/storage/supporting-mount-manager-requests-in-a-storage-class-driver

当前代码把 \\Device\\StfsVolumeN 交给 MountMgr，但它是 FSD 自建的非-PnP DO；IoRegisterDeviceInterface(fsdo, ...) 因此返回 STATUS_INVALID_DEVICE_REQUEST。arrival-notification/手工盘符不能替代 PDO 设备接口。

## 原生实现边界

要保持冻结的 StFS 分区类型并让 Windows 正常建立 Volume GUID/盘符，需要增加原生存储卷提供层，不是虚拟盘：

1. 在现有物理磁盘/分区 PDO 的 PnP 设备栈中提供一个合法的 volume-provider/class/filter 设备对象；
2. 让该层在真实 PDO 上注册 MOUNTDEV_MOUNTED_DEVICE_GUID 接口并处理 MOUNTDEV 查询；
3. 由同一真实卷设备与 StFS FSD 的 VPB 关联，FSD 只负责 IRP_MN_MOUNT_VOLUME 和文件语义；
4. MountMgr 通过标准 PnP 到达通知生成 \\??\\Volume{GUID}\\、AccessPaths 与系统盘符；
5. 再验证 Explorer、生命周期和 Format-Volume，禁止把手工 MountMgr point 当作成功。

禁止：改 0x7F/GPT GUID、DefineDosDevice、固定/伪造 Volume GUID、盲目恢复 fsdo->Vpb = vpb、把 VHD/虚拟磁盘冒充原生路径。

## 实施顺序

- P0：只读设计审查，确定现有目标分区 PDO、VPB 的 RealDevice 与设备栈边界；不得改 VPB 所有权。
- P1：实现最小原生 volume-provider 发布面（只注册真实 PDO 接口，设备控制转发与 MOUNTDEV 查询分离）；编译、自测。
- P2：真实 Win11 只读挂载，验收 Volume GUID、OpenVol、FSCTL_IS_VOLUME_MOUNTED、根目录枚举。
- P3：RW 与 Explorer/Format-Volume 完整 E2E。
- P4：只有 B6 全绿后才允许 B5/B7/78 步门禁。

## 现有事实

最新真实 Win11 复测为 143 绿 / 59 红；RW 核心和宿主 H1/H2/H3 全绿，但 MountDevRegRc=0xC0000010、MountPublishRc=0xC0000008。诊断为 VpbInDev=0、VpbInRef=0、VpbRealMe=1、VpbTgtMe=0。历史提交 b6574ea 记录盲目设置 fsdo->Vpb 会触发 VPB double-free，因此必须先完成上述生命周期设计。

---

## 2026-11-08 追加：卷身份现场归因与本条线改动（卷身份/格式化并行流）

### 1. 根因（已证实部分）

run-58（2026-11-08 12:28，`F:/Workspace/vm/drv-write-e2e/last/report.json`）把"卷身份到底断在哪"
钉成了可判事实：

- FSD 在真实 0x7F 分区上已经挂上：`MountVolIrp=1, MountVolRc=0, Mounted=1, StepOk=8`。
- 动态 provider 的"接口四件套"全绿：`ProvRealIfRc=0`、`ProvEnableRc=0`、`ProvNameQ=1`、`ProvIdQ=1`
  ⇒ **MountMgr 确实来问过我们，也拿到了 name 与 unique id**。
- 但 `ProvLinkAdd` 从未出现；`mountvol` 只有 3 个系统卷；`Get-Partition.AccessPaths=['']`；
  `Get-Volume` 无 StFS。`TgtNameLen=0`、`ProvPdoTgtSame=0` 说明挂载目标是真实分区栈顶/PDO，
  而 `ProvPdoHasVpb=1` 只证明"这个设备有 VPB"，**不证明它是卷 devnode**。

结论：现有 provider 是**挂在真实分区 PDO 上的过滤器**。Windows 的 `\\?\Volume{GUID}` 与
`Get-Partition.AccessPaths` 只认 **卷 devnode**（volmgr 的 STORAGE\Volume 那类），
而 0x7F 是冻结的自定义 MBR 类型，volmgr 不会为它建卷 devnode。过滤器方案的上限就是
"被 MountMgr 问两句"，到不了"成为一个卷"。WinBtrfs 能拿到卷 GUID，靠的是它**自己枚举
一个卷 PDO + 卷 FDO**（bus-enumerated，INF 只装 bus），而不是在别的 PDO 上注册接口。

### 2. 改法（本条线已交付 / 需 stfs_win.c 的精确请求）

- **已交付（windows-format/**）**：
  - `test/test_format_image.py`：在 %TEMP% 的 256 MiB 普通镜像上跑**完整真实格式化路径**
    （本地、零介质风险）。这是 A4 崩溃唯一能本机覆盖的一段。
  - `uStfs.c`：`USTFS_TRACE=1` 时把 `FormatEx` 每阶段写入 `%TEMP%\uStfs-trace.log`。
    目的不是修 A4，而是把"我们崩 / format.com 崩"变成下一次 VM 跑就能读出的判据
    （末行 `FormatEx-return` ⇒ 崩溃在系统侧；`before-finished-cb` ⇒ 回调 ABI；更早 ⇒ 我们的阶段）。
  - `stfs.inf` 注释纠正：root devnode **永远不是卷**，卷身份只能来自 child PDO。
- **已交付（windows-driver/stfs.inf）**：生产形态 INF：FSD 服务 + `root\StfsBus` provider bus
  （不再把 root devnode 描述成 MOUNTDEV 卷）。在 R1 落地前不替换 e2e 消费的
  `windows-format/stfs.inf`，避免并行流红点漂移。
- **需 stfs_win.c（本条线禁改）**：精确旧文本/新文本见
  `F:/Workspace/.tools/volid-REQUEST-stfs_win.md`。主体是 **R1**：
  - bus FDO 应答 `IRP_MN_QUERY_DEVICE_RELATIONS(BusRelations)`；
  - `StfsWinDynamicProviderCreate` 改为创建 **bus-enumerated child PDO**（FILE_DEVICE_DISK，
    DO_BUS_ENUMERATED_DEVICE），`IoInvalidateDeviceRelations(busPdo, BusRelations)`；
  - child 的 AddDevice 建**卷 FDO**，把 `MOUNTDEV_MOUNTED_DEVICE_GUID` 注册在 **child PDO** 上，
    READ/WRITE/GEOMETRY 转发给真实分区；
  - FSD 在 child PDO 上收到第二次 `IRP_MN_MOUNT_VOLUME` 后，经 SET_IDENTITY 交名字/uuid，再 Enable；
  - 递归护栏：`d->target` 已是自己的卷 FDO ⇒ 不再建 child（只记 `ProvRecurseSkip=1`）。
- **先做的可判定实验（R0，零行为变化）**：Enable 成功后向 MountMgr
  `IOCTL_MOUNTMGR_QUERY_POINTS` 查一次，记 `ProvMgrPoints`。
  `=0` ⇒ arrival 没被接受（必须 R1）；`>0` ⇒ 卷已建但 Storage WMI 关联不上（再查 extents 转发）。

### 3. 本条线做了哪些验证（本机，全部可复跑）

| 验证 | 命令 | 结果 |
|---|---|---|
| 格式化 provider 构建 | `python windows-format/build_uStfs.py --force` | OK，444416 B |
| 使用工具构建 | `python tools/build_stfs_use.py` | OK，`tools/build/stfs_use.exe` |
| 原有导出/入参单测 | `python windows-format/test/test_exports.py` | PASS 15/0（本轮实测；README §4 的 "14" 是旧计数，已同步） |
| **真实格式化路径（新）** | `python windows-format/test/test_format_image.py` | **PASS checks=9 failed=0**（256 MiB 镜像：两次格式化、0→100→FINISHED、STFS VBR/0x55AA、STFSLDG1、幂等、非法路径拒绝） |
| 追踪通道 | `USTFS_TRACE=1 python windows-format/test/test_format_image.py` | `%TEMP%\uStfs-trace.log` 出现完整 12 阶段；失败路径记录 `root-shape-fail lasterr=1` |

**这些不证明 A4 通过**：本机不是管理员，不能建/挂 VHD，也没有 VM 权限；
普通文件与 `\\.\X:` 卷句柄的容量/对齐/缓存语义不同。

### 4. 还没验证什么（明确）

- `format.com` / `\\.\E:` 卷句柄上的 A4 崩溃**未复现、未修**。现有证据只能排除
  "我们的格式化路径在普通文件上崩"；卷句柄路径 + format.com 后续查询仍未验证。
  下一次 VM 跑请带 `USTFS_TRACE=1`，按 §2 的末行判据分流。
- R1 child PDO 方案**没有编译、没有运行**（stfs_win.c 禁改、无 VM 权限）。
  "child PDO ⇒ Get-Partition.AccessPaths 出现 GUID"依赖 Storage WMI 对
  `IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS` 的关联，必须在真实 VM 上看；
  不许用 "mountvol 有卷" 代替 AccessPaths 判据。
- 0x7F 之外的介质形状（superfloppy / GPT 自定义 GUID）仍按原 A/B/D 组证据，未在本条线重跑。
- 生产 INF（`windows-driver/stfs.inf`）只做了静态审查，未在 Win11 上 `pnputil` 安装验证。


## 2026-11-08 run-68 现场：CREATE_POINT 被 MountMgr 拒绝（卷身份路线收敛）

证据（`F:/Workspace/vm/drv-write-e2e/last/report.json` → `guest_report.rw.diag_after`）：

| 字段 | 值 | 含义 |
| --- | --- | --- |
| `ProvMgrOpen` | 0 | 能打开 `\Device\MountPointManager` |
| `ProvMgrQrc` | 0 | `IOCTL_MOUNTMGR_QUERY_POINTS` 成功 |
| `ProvMgrPoints` | 2 | MountMgr 里有 2 条挂载点记录 |
| `ProvMgrFirstLen` | 96 | 第一条符号链接名 96 B = 48 WCHAR = `\??\Volume{GUID}` 的长度 |
| `ProvSymRc` | `0xC0000035` | 自己 `IoCreateSymbolicLink` 报**名字已存在** |
| `ProvCreatePtRc` | `0xC000000D` | `IOCTL_MOUNTMGR_CREATE_POINT` 被拒（INVALID_PARAMETER） |

结论（三条硬事实推导出来，不是猜）：
1. MountMgr **知道**这个卷（2 条记录、GUID 长度正确），但
2. 名字已经存在而我们建不了（`0xC0000035`），说明那条 `\??\Volume{...}` 已经由 MountMgr 建过；
3. 而 `mountvol` / `Get-Volume` / `Get-Partition.AccessPaths` 全都看不到它 —— 因为它指向的**卷 devnode 不存在**
   （volmgr 不给 0x7F 分区建 `STORAGE\Volume`）。没有卷 devnode，MountMgr 就拒绝再为同 unique id 建点
   （`0xC000000D`），于是这条路到此为止。

⇒ **卷身份只能用 R1**：bus 应答 `BusRelations` + 建 child PDO + child 上建卷 FDO 并注册 MOUNTDEV +
READ/WRITE/GEOMETRY 转发真实分区 + FSD 在 child 上二次 `IRP_MN_MOUNT_VOLUME` 后交身份再 Enable。
（`volid` 给的精确改法见 `F:/Workspace/.tools/volid-REQUEST-stfs_win.md`；那两条符号链接/创建点的尝试
可以留着当诊断，不再指望它过关。）

### 同时确认的两件事（对判据很重要）
- **C2 RW 挂载本身是好的**：`Mounted=1 RwMounted=1 StepOk=8 JrnBound=1`。run-68 里 `LedgerParseRc=-101`
  出现在**收尾**（A4 格式化把卷拆了之后的再挂载），不代表 RW 挂载失败 —— 别被这个数误导。
- **C1 RO 摘盘失败会连带 C2 一条红**（`how=already`：RO 没摘掉 ⇒ RW 看到"本就已附加"）。
  所以 C1 那 4 条红的真实代价是 **5 条**。

## 2026-11-08 决策：改掉系统的“未知判定”（盘级过滤重写分区类型），而不是改我们自己的 0x7F

> 用户拍板：**不走简单路径（不改盘上类型字节），直接改系统的“未知判定”。**

### 判定的实际发生点
`volmgr` 要不要为某个分区建**卷 devnode**，取决于它从**分区表**里读到的 `PartitionType` 是不是它认识的类。
它读分区表走的是磁盘设备上的 `IOCTL_DISK_GET_DRIVE_LAYOUT_EX`（以及非 EX 版）。现场看到的
`Get-Partition`：`Type: Unknown` / `IsHidden: True` / `AccessPaths: ['']`，就是这条判定链的产物。

### 改法（盘级过滤，不动盘上字节、不动 0x7F 常量）
1. 在**磁盘设备栈**挂一层上层过滤，重写 `IOCTL_DISK_GET_DRIVE_LAYOUT_EX` / `_GET_DRIVE_LAYOUT` 的**应答**：
   遍历返回的分区条目，把 `PartitionType == 0x7F` 改写成 **0x07**（IFS 家族）再返回，
   并记 `PartFakeN`（改写次数）/ `PartFakeOff`（最后一次被改写分区的起始偏移）。
2. **只改写确认是 StFS 的分区**：读该分区第 0 扇区（VBR），校验 OEM 名 `STFS    ` 与偏移 1024 处
   精简超级块的 magic + CRC32C。校验不过就不改写（绝不把别人的 0x7F 冒充成 IFS）。
3. 写路径 `IOCTL_DISK_SET_DRIVE_LAYOUT(_EX)` **原样透传**（盘上字节保持 0x7F），并记 `PartSetLayoutN`：
   任何试图把我们的类型改掉的写入都要留痕。
4. ~~启用条件：opt-in~~ —— **该补丁已按用户裁定彻底删除，不留开关**（见 NONSTANDARD-AUDIT D1）。

### 预期收益与风险
- 收益：volmgr 走“正常类型”分支 ⇒ 建卷 ⇒ `\\?\Volume{GUID}`、AccessPaths、`mountvol`、`format` 入口成立；
  C1 的 `Dismount-DiskImage` 也随之有走通的可能。
- 风险：盘级过滤器是 BSOD 高发区（attach/detach、IRP 直通、METHOD_BUFFERED 缓冲边界）；
  且“以 IFS 家族语义探测”会让 volmgr/MountMgr 再多问一串 IOCTL —— 这些都要逐条留痕，不许静默。

### 验收（不可放宽）
1. `Get-Partition` 里该分区不再 `Type: Unknown`/`IsHidden: True`，且 `AccessPaths` 出现 `\\?\Volume{...}`；
2. `mountvol` 列出该卷；3. `Get-Volume` 报文件系统与我们的卷标；4. `format`/`Format-Volume` 走完（A4 组）；
5. 盘上字节仍是 0x7F（宿主按偏移核对）；6. 关掉 opt-in 时行为与今天完全一致（可回退）。
## 2026-11-08 决策二：动全局 —— 盘范围过滤，按内容判定，盘上仍是 0x7F

> 用户拍板：要动就动全局；我们只动自己的字节，这才干净。

### 与前一版的区别
- 前一版（已提交 626a785，opt-in）只在**本分区**上改写 `IOCTL_DISK_GET_PARTITION_INFO_EX` 的应答；
- 全局版把改写点搬到**磁盘**：重写 `IOCTL_DISK_GET_DRIVE_LAYOUT_EX` / `_GET_DRIVE_LAYOUT` 的应答。
  存储栈（volmgr/partmgr/MountMgr）读分区表的唯一来源就是这两个 IOCTL，
  改这里等于改它对「这张盘上有什么分区」的全部认知，效果全局（一块盘上所有 StFS 分区都受益）。

### 判定仍然只认内容，不认字节
对每个类型为 0x7F 的分区，读该分区 LBA 0 的 VBR 并校验：OEM 名 `STFS    ` + 偏移 1024 的
精简超级块 magic 与 CRC32C。校验通过则在**应答**里把该条目类型改报 0x07；不通过则原样返回。
因此别人真用 0x07 的 NTFS 分区与我们互不干扰，我们的盘上字节一个都不动。

### 实现要点（下一步落的代码）
1. `IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, GUID_DEVINTERFACE_DISK)`
   拿到每块盘的 FDO，`IoCreateDevice` 一个过滤 FDO 并用 `IoAttachDeviceToDeviceStack` 挂上去；
2. 过滤 FDO 的 dispatch 全量直通；只对两个 GET_DRIVE_LAYOUT IOCTL 挂完成例程做改写；
3. 改写前直读该分区 LBA0 校验 VBR（走磁盘句柄/同步 IRP）；
4. 写路径 `SET_DRIVE_LAYOUT(_EX)` 原样透传，并记 `PartLayoutSetN`（有人想改盘上类型就留痕）；
5. 证据：`PartLayoutFakeN` / `PartLayoutOff` / `PartVbrOkN` / `PartVbrBadN`；
6. ~~opt-in~~ —— **已删除**：驱动不做任何应答改写。

### 风险（必须正视）
盘级过滤是 BSOD 高发区：attach/detach 竞态、IRP 直通栈位、METHOD_BUFFERED 输出缓冲长度
（`GET_DRIVE_LAYOUT_EX` 的返回可能大于调用者给的缓冲，改写必须落在 `IoStatus.Information` 允许范围内），
以及改写后 volmgr 以 IFS 家族语义探测时会多问一串 IOCTL。所有这些都是**新增**路径，
必须逐步留痕，且首轮只跑只读（不挂载、不格式化）确认不崩。

## 2026-11-08 决策三（最终口径）：不做任何应答改写 —— 我们是基建，不是病毒

> 用户拍板：**应答也一字不改**。基建不会为了一棵树绕一条路。

因此：
- 决策一的「盘级过滤重写类型」、决策二的「全局盘布局改写」、以及已提交的 **626a785（分区级应答改写）**
  全部**不启用**（626a785 的应答改写已彻底删除；那段历史只作为记录留在本文件，
  不参与任何判据，也不进默认路径）。
- 唯一正确的做法是 **R1：把卷设备本身建出来**（见本文件前面 R1 段与 `F:/Workspace/.tools/volid-REQUEST-stfs_win.md`）：
  我们提供**真的**卷对象（FILE_DEVICE_DISK + VPB + MOUNTDEV 三问 + 读写/几何转发），
  让 MountMgr/volmgr 按它们自己的规则认我们 —— 不是靠改它们的输入。
- 0x7F 保持不动；盘上字节不动；系统应答不动。

## R1 落地清单（代码级，按本仓现有函数定位）

### 技术前提（已验证）
IoRegisterDeviceInterface 只对 PnP 设备对象（有 devnode 的 FDO）成功；驱动自己 IoCreateDevice 出来的设备不是 PnP 设备，调用恒回 0xC0000010（本文件 3390 行注释即此教训）。所以要有一个属于我们的 PnP devnode，唯一合法来源是 bus 枚举出的 child PDO。

### 步骤
1. bus 侧（现有 StfsWinProvAddDevice 建的 root FDO）：在 IRP_MN_QUERY_DEVICE_RELATIONS(BusRelations) 里返回我们建的 child PDO 列表；在 IRP_MN_START_DEVICE 里 IoCreateDevice(g_stfs_driver_object, sizeof(STFS_WIN_VOL_EXT), NULL, FILE_DEVICE_DISK, FILE_DEVICE_SECURE_OPEN, FALSE, &childPdo)，加 DO_BUS_ENUMERATED_DEVICE，再 IoInvalidateDeviceRelations(parent, BusRelations)。STFS_WIN_VOL_EXT 里存 RealPartition（= 现在 p->Lower / d->target）与卷名 / unique id 缓冲。
2. child 的 FDO：PnP 会对 child PDO 调我们的 AddDevice —— 在那里 IoCreateDevice 出卷 FDO、IoAttachDeviceToDeviceStack(fdo, childPdo)，然后 IoRegisterDeviceInterface(fdo, &MOUNTDEV_MOUNTED_DEVICE_GUID, NULL, &ifname)（此时会成功）。
3. 卷 FDO 的 IOCTL 面：答 MountMgr 三问（DEVICE_NAME / UNIQUE_ID / SUGGESTED_LINK_NAME，代码已在 StfsWinProvIoctl 里写好，搬过去复用）；其余全部转发 child PDO（IoSkipCurrentIrpStackLocation + IoCallDriver）。
4. 认领与挂载：IoSetDeviceInterfaceState(&ifname, TRUE) → MountMgr 到达 → 把 child 当卷 → 向已注册的 FSD 发 IRP_MN_MOUNT_VOLUME → 我们的 FSD 在 child 上挂载并设 VPB（现有 StfsWinFsControl 的 MOUNT_VOLUME 分支不用改，它本来就接受任意 target）。
5. 拆除：IRP_MN_REMOVE_DEVICE 里 IoSetDeviceInterfaceState(FALSE) → IoDetachDevice → IoDeleteDevice，复用 StfsWinReleaseVolumeRefs。

### 首轮纪律
- 新代码全部走同一个开关（VolDevEnable），默认 0；
- 首轮只验证 child PDO 出现 + 卷 FDO 注册成功 + MountMgr 来问三问，不挂载、不格式化；
- 证据字段：VolChildN / VolFdoN / VolIfRc / VolIfEnabled / VolNameQ / VolIdQ / VolSuggestQ。

## 2026-11-08 R1 第一版实现记录（代码已落盘，等 run-71 现场判定）

开关：服务键 `HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters\ChildVol=1`（DWORD，**默认 0**）。
宿主入口：`verify/driver_write_e2e.py --child-vol`（写进 serve/flags.txt 的 `childvol=1`，
客机 agent 在 p4 装完 provider 之后、**第一次挂载之前**写注册表；驱动每次挂载重读）。

### 实际形状（与上面"步骤"清单的三处**有意偏离**，都以现场事实为准）

1. **转发目标不是 child PDO，而是真实分区栈顶。**
   上面第 3 步写的"其余全部转发 child PDO"是错的：child PDO 的 DriverObject 就是我们自己，
   `IoSkipCurrentIrpStackLocation + IoCallDriver(childPdo)` 会自我递归到栈溢出。
   实际实现：`StfsWinProvForwardTo(RealPartition, Irp)` —— 手工 `IoAllocateIrp(Target->StackSize)`、
   整体复制下一个栈位、**借用**原 IRP 的 MDL/SystemBuffer（绝不复制 IRP_DEALLOCATE_BUFFER）、
   完成例程等事件、PASSIVE 同步等待后回填 `IoStatus`；非 PASSIVE 如实失败并记 `ProvFwdIrql`。
2. **接口注册在 child PDO，但 MOUNTDEV 问答由卷 FDO 接。**
   名字解析到栈顶（与真实存储栈同理），所以"注册在 PDO / 应答在 FDO"是标准形态，不是笔误。
3. **child 设备在驱动装载期内不删。**
   摘卷只 `IoSetDeviceInterfaceState(FALSE)` + 清身份（`ProvChildUnpub`）。在 FSD 拆除窗口里
   和 PnP 抢设备删除是 BSOD 高发点，而删设备对判据没有任何收益。同一介质重复挂载按盘上 uuid
   复用同一个 child（`ProvChildReuse`），不会堆出一串残件。

### 第一轮刻意不做的事
- **不做二次挂载**：FSD 在 MOUNT_VOLUME 入口遇到自己的卷设备直接拒挂
  （`ProvChildMountSkip=1`，返回 `STATUS_UNRECOGNIZED_VOLUME`）。理由：同一份盘上元数据被两个
  `STFS_WIN_DEV` 同时持有，在 RW 下是数据损坏风险，而"写入绝不允许产生损坏"是硬规则。
  本轮要验的是"Windows 认不认这个卷"，不是"能不能二次挂"。
- **卷设备路径不再走旧的三个补丁**（反查挂载点 / 请 MountMgr 重扫 dead list / 自己 CREATE_POINT）。
  它们在 0x7F 上已被证明无效（CREATE_POINT 恒 0xC000000D），且 run-70 现场把访客拖死过一次
  （第 9 分钟后零上报，冻在 `p5.4 ro wait mounted`）。

### 判据 parity（不为换路径而放宽）
卷设备路径同样写 `ProvRealIfRc`（接口注册 rc）、`ProvDynStep=5`、`ProvPdoType`、`ProvPdoHasVpb`；
MOUNTDEV 问答沿用 `ProvNameQ`/`ProvIdQ`，使能沿用 `ProvEnableRc`。
⇒ 现有三条 provider 判据（`ProvAdd=1`、`ProvRealIfRc=0 ∧ ProvEnableRc=0`、`ProvNameQ=1 ∧ ProvIdQ=1`）不需要改动。

### 本轮要读的新证据字段
`ProvChildAdd`（child PDO 已建并已 InvalidateRelations）、`ProvChildAddDev`（AddDevice 走了卷分支）、
`ProvChildFdo` / `ProvChildFdoRc`（卷 FDO 建成与否及 rc）、`ProvChildIfRc`（接口注册 rc）、
`ProvChildPdoRc`（PDO 创建 rc）、`ProvBusRel`（BusRelations 返回条数）、`ProvChildReuse`、
`ProvChildRc`、`ProvChildUnpub`、`ProvRecurseSkip`（递归护栏是否触发）、`ProvChildMountSkip`、
`ProvBusMissing`、`ProvFwdIrql`、`ProvSuggestQ`、`ProvLinkAdd`（MountMgr 真的建了链接才会有）。

宿主侧判据仍然只认：`mountvol` 里出现**新**的 `\?\Volume{...}`、`Get-Partition -DiskNumber N`
的 `AccessPaths` 真的出现 GUID、`Get-Volume` 报出我们的卷。**不许**用"我们自己建了符号链接"代替。


## 2026-11-08 20:2x 「卷身份」分层收口：R1 的定位被重新划定（**先做四读实验，再决定动哪个方向**）

> 来源：`[Windows 驱动集成流]` 的答题块（WDK `10.0.22621.0` 头文件全文通读）+ 主控逐条复核。
> 本节**修正了本文前面几节的隐含前提**：过去把「系统不列该卷」当一个信号用，其实它是**两层读数混在一起**。

### 一、两个层，各自独立可观测

| 层 | 内容 | 依赖什么 |
| --- | --- | --- |
| **层① MountMgr** | `\??\Volume{GUID}`、`FindFirstVolume`、`mountvol` | 设备**注册并回答了 MOUNTDEV**（与 MBR 类型字节**无直接绑定**） |
| **层② volmgr/partmgr** | `STORAGE\Volume` devnode、`Get-Volume`、`Get-Partition.AccessPaths` | 分区被系统**认出**（`RecognizedPartition` 那条链） |

**因果**：FSD 的挂载入口是 `IRP_MN_MOUNT_VOLUME`，**只有卷设备存在时才会下发**。
⇒ volmgr 不建卷 devnode，我们连「被问一次」的机会都没有。
⇒ **「provider 四件套全绿却仍不列卷」= provider 只解决了层①，层②没通**。

### 二、R1 因此被重新定位

- R1（自建 bus + child PDO + 卷 FDO）本质上是**我们自己制造层②的卷设备** —— 不是「绕过」volmgr 的判定，而是**由我们提供那个卷**。
- 关键推论：**R1 建出的卷设备一旦存在，我们的 FSD 就会收到它的 `IRP_MN_MOUNT_VOLUME`**。
  而本文「R1 第一版」里那条**拒绝二次挂载**（`ProvChildMountSkip=1`）恰好把这件事挡住了。
  ⇒ 若实验判定走 R1，这条拒绝必须改成**允许在该卷设备上挂载**（只读优先），否则 R1 永远只是个空壳卷。
- 但 R1 **不解决**「那个 0x7F 分区的 `Get-Partition.AccessPaths`」—— 那仍然只属于层②对**该分区**的认领，与 A3 的判决一致。

### 三、先做的实验（零写盘、零改代码，一轮 3–6 分钟；用 `StfsDev2` 迭代机）

现有 `0x7F` 盘上什么都不改，同一轮只读四条并**分别记录**：

| 读 | 层 | 信号 |
| :-: | :-: | --- |
| ① | 层② | `Get-Partition` 的 `Type` / `AccessPaths` |
| ② | 层② | `Get-Volume` |
| ③ | 层① | `mountvol` |
| ④ | 层① | 驱动诊断 **`LINK_CREATED` 是否到达** |

**决策树**：
- **①② 空、③④ 有 ⇒ 层①通层②不通 ⇒ 走路线 B（分区类型）或 R1（自建卷设备），别再去修 provider 形态。**
- **①②③④ 全空 ⇒ provider 根本没进 MountMgr 的卷集合 ⇒ 才轮到查接口注册 / unique id。**

### 四、顺手可做的两个零成本改进（不依赖上面结论）

1. **`IOCTL_MOUNTDEV_QUERY_STABLE_GUID`**（`mountdev.h:64`、`MOUNTDEV_STABLE_GUID{GUID}`）：答它 ⇒ 卷 GUID 由我们定、跨插拔稳定；
   不答 ⇒ MountMgr 自行推导（每次插拔可能变）。后续任何按卷名缓存的东西（挂载点/盘符/注册表项）都吃这个稳定性。
2. **把「链接已建」的证据换成 `IOCTL_MOUNTDEV_LINK_CREATED` 到达**（`mountdev.h:29`），比从用户态查 `mountvol` 更早更准。

### 五、改路线前必读的一条纪律（比结论本身更容易造成事故）

> 交接文件第 13 行「FSD 自建非-PDO 设备不得向 MountMgr 发布卷身份，不得恢复 `fsdo->Vpb = vpb`」**只管 provider filter FDO，不管卷 FSDO**。
> 卷 FSDO **必须**按 WDM 常规设 `vpb->Flags |= VPB_MOUNTED`（`stfs_win.c:5499`）。
> **改走路线 B 或启用 R1 时，不要「顺手把那行删掉」** —— 那会让标准挂载路径一起失效。

### 六、路线 B 的已知代价（要提前写进验收，别在现场第一次遇到）

`0x07` 会让 Windows 把它当 IFS 家族并**尝试 NTFS** ⇒ 可能弹「需要格式化」。这是**已知代价**，不是故障。

## 2026-11-09 task-9 收口：0x7F 的正解 = FSD 自己向 MountMgr 建挂载点（不靠 R1 也能通层①）

### 一、结论（文档原文）

`IOCTL_MOUNTMGR_CREATE_POINT` 的官方语义是"客户端请求 MountMgr 为指定卷建**持久**符号链接名"，
且**不要求** MountMgr 已经收到该卷的 `MOUNTDEV_MOUNTED_DEVICE_GUID` 到达通知：

> ... the mount manager allows the creation of a new persistent symbolic link name even if it
> has not yet been notified of the given volume in the MOUNTDEV_MOUNTED_DEVICE_GUID device
> interface notification. In such a case, the mount manager simply creates the symbolic link
> and updates the mount manager database.
> —— <https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/mountmgr/ni-mountmgr-ioctl_mountmgr_create_point>

⇒ 对 0x7F（`ntdddisk.h` 的 `PARTITION_*` 表里没有这个类型 ⇒ volmgr 不建卷 devnode ⇒ 到达通道
永远不来）这就是"正解"：**缺的不是卷身份，是那条没人建的挂载点**。

### 二、run-68 的 0xC000000D 不是"此路不通"，是"结构体填错"

- `mountmgr.h`：`MOUNTMGR_CREATE_POINT_INPUT` = 4 × USHORT = **8 B**，没有内嵌 WCHAR 数组；
- MSDN 伪代码：`SymbolicLinkNameOffset = sizeof(...)`、`DeviceNameOffset = SymbolicLinkNameOffset +
  SymbolicLinkNameLength`（两段首尾相接，不额外对齐）；
- run-68 时代码按 `MOUNTMGR_MOUNT_POINT` 布局填（字段宽度/位置全不同）⇒ `DeviceNameLength` 变成 0
  ⇒ MountMgr 恒回 `STATUS_INVALID_PARAMETER`。d7a4178 修了结构，但该路径一直被 `MgrProbe=0` 关着，
  **修正后的结构从未在 VM 上跑过**。task-9 把它作为默认路径接上（`Parameters\MountPt`，默认 1）。

### 三、实现要点（`windows-driver/stfs_win.c`）

- `StfsWinMountMgrCreatePointLink()`：唯一建点入口（自包含缓冲 + 文档偏移）；
- GUID 形式 `\??\Volume{uuid}` 优先；失败走 `IOCTL_MOUNTMGR_NEXT_DRIVE_LETTER`（字母由 MountMgr
  分配）+ `\DosDevices\<X>:` 形式兜底；
- 时机：挂载成功之后 2 s 的延迟 work item（避开 MountMgr 到达/移除窗口；run-70 冻结归因）；
- 生命周期：worker 持 `fsdo` 引用 + `remove_lock`；拆除先 `IoReleaseRemoveLockAndWait`；
- 所有 MountMgr 调用**有界**（`IoBuildDeviceIoControlRequest` + 5 s 等待 + `IoCancelIrp`），
  超时只记 `MountPtTmo`，绝不用同步 Zw 把 worker/拆除路径一起挂死；
- 拆除时按 SymbolicLinkName 删点（先盘符、后 GUID）。

### 四、新增判据与边界

- 驱动侧自证：`MountPtSeen=1` 仅当 `IOCTL_MOUNTMGR_QUERY_POINTS` 按本卷设备名查回 ≥1 条挂载点
  （`MountPtQn`/`MountPtQrc`/`MountPtForm`/`MountPtTmo` 一并留痕；fail-closed）；
- 证明的是**层①（MountMgr：mountvol / FindFirstVolume）**；**不**证明层②（`Get-Partition.AccessPaths`
  / `Get-Volume`：仍要 volmgr 的卷 devnode，属 R1 或路线 B 的范畴）；
- 宿主侧门禁若要加"mountvol 出现新卷"，需另开 verify/ 任务（本任务写范围仅 `windows-driver/`）；
- 本机验证：`python windows-driver/drvbuild.py --all --no-sign` 通过（共享 64/64，`.sys` 链接 + PE 补丁 PASS）；
- **未在 VM 运行**：`MountPtSeen` 是否为 1、GUID 名是否与 MountMgr 已派生的名字冲突，都要下一轮现场判定。
## 2026-11-09 task-13：CREATE_POINT "rc=0 但查不回 0 条" 的取证轮

现场（run 172 绿/50 红，构建含 f24def7）：`MountPtForm=1 / MountPtGuidRc=0 / MountPtQrc=0 / Qn=0 / Seen=0`。
即建点调用自称成功，但按本卷设备名查 MountMgr 0 条。先不改语义，先把"谁吃掉输入"变成可判事实。

### 一、布局核对（结论：本实现没有"长度按字符 / 含 NUL / 顺序反了"这三类错）

- `mountmgr.h`（本机 WDK nuget 10.0.26100.0）：`MOUNTMGR_CREATE_POINT_INPUT` = 4 × USHORT = **8 B**，无内嵌数组；
- MSDN 伪代码：`SymbolicLinkNameOffset = sizeof(struct)`（=8）、`DeviceNameOffset = 8 + SymbolicLinkNameLength`、
  两段首尾相接；长度都是**字节**、名字不带 NUL、链接在前设备在后 —— 与本实现一致；
- WinBtrfs `src/shellext/mountmgr.cpp`（`mountmgr::create_point`）用同一套偏移/长度写法（真实项目交叉验证）。
- QUERY 侧：`MOUNTMGR_MOUNT_POINT` 输入偏移从结构起点算；只给 DeviceName 时偏移 = `sizeof(struct)`（=24）、
  空成员偏移 0 —— 与 WinBtrfs 的 `query_points`/`delete_points` 同一写法；
  文档原文："If the caller inputs a device pathname, the mount manager returns only the triples for that device pathname."

### 二、本轮新增的取证键（全部只增，不改 Seen 口径）

- 发送侧：`MountPtCreateRc`（建点 rc 独立）、`MountPtInBytes`、`MountPtSymLen`/`MountPtDevLen`（字节）、
  `MountPtHdr0`/`MountPtHdr1`（两个偏移/长度打包成 ULONG 原样落盘）、`MountPtSymFirst4`/`MountPtDevFirst4`；
- 查询侧：`MountPtQueryRc`（查询 rc 独立）、`MountPtQLinkRc`/`MountPtQLinkN`（按我们的链接名查）、
  `MountPtQAllRc`/`MountPtQAllN`（全表）、`MountPtMatchDev`/`MountPtMatchLink`（全表里字节精确匹配）、
  `MountPtP0Sym4`/`MountPtP0Dev4`（全表第 0 条的名字前 4 字节）、`MountPtQTry`（按设备名查询最多 3 次、间隔 200 ms）；
- 口径不变：`MountPtSeen` 仍只在"按本卷设备名查回 ≥1 条"时为 1（不许用链接名查询或全表匹配冒充）。

### 三、下一轮判读表

| 证据 | 结论 |
| --- | --- |
| `QLinkN ≥ 1` 或 `MatchLink=1` | 点**已落地**，Qn=0 是设备名口径问题（对比 `P0Dev4`/`MatchDev` 找差异） |
| `QAllN ≥ 1` 且 `MatchDev=0`/`MatchLink=0` | 全表可查但我们的点不在 DB ⇒ CREATE_POINT 只创建了链接/什么都没落地 |
| `QAllN=0` 且 `QAllRc=0` | 查询本身被误解析（输入偏移/长度）⇒ 看 `Hdr*` 与 WinBtrfs 写法逐字节对 |
| `QTry=3` 仍 0 | 排除"异步落地" |
| `SymLen/DevLen` 与 `Hdr0/Hdr1` 和预期不符 | 发送侧长度/偏移错（本轮已按文档核对，理论上不会） |

### 四、验证

`python windows-driver/drvbuild.py --all --no-sign` 通过（共享 64/64，链接 + PE 补丁 PASS，stfs.sys 350208 B）。
未跑 VM：判读依赖下一轮现场；若 `MatchLink=1` 则把 `MountPtSeen` 的判据改成"链接/设备任一口径确认"需要单独裁定（本轮不动）。

## 2026-11-09 task-13b：点已落地，坏的是"按设备名查询"这条输入

现场（task-13 取证轮）：`CreateRc=0 / QAllN=7 / MatchDev=1 / MatchLink=0 / Qn=0 / QTry=4 /
InBytes=142 / SymLen=96 / DevLen=38 / Hdr0=6291464 / Hdr1=2490472`。

### 一、事实判定（不是猜）

1. 发送侧合规：`142 = 8 + 96 + 38`；`Hdr0 = 8 | (96<<16)`；`Hdr1 = 104 | (38<<16)`，与 MSDN 伪代码逐字节一致；
2. **点已落地**：不过滤查询回 7 条，其中一条 `DeviceName` 与本卷字节精确相等（`MatchDev=1`）；
3. `MatchLink=0`：我们的链接名不在表里 ⇒ MountMgr 存了另一个名字（很可能是它按 unique id 派生的 GUID）；
4. `Qn=0` 且连查 3 次（`QTry=4`）仍 0 ⇒ 失败在**查询输入/API 口径**，不是异步、不是建点。

### 二、本轮对照实验（只读；Seen 口径不动）

- `MountPtQDevN`：设备名口径别名（Seen 仍只看这条）；
- `MountPtMatchSymLen/Sym0/Sym1` + `MountPtMatchUidLen/Uid0`：匹配条目实际存的名字/uid；
- `MountPtQLnkMRc/QLnkMN` + `MountPtLinkSeen`：用它自己的链接名反查（诊断判据，**不替代** Seen）；
- `MountPtQUidMRc/QUidMN` + `MountPtUidSeen`：用它自己的 unique id 反查；
- `MountPtMatchLnkRc`：`IoGetDeviceObjectPointer(匹配到的链接名)` ⇒ 卷名能否解析（层① 是否真的对外发布）；
- `MountPtQDevNulRc/N`（名字含 NUL）与 `MountPtQDevEORc/N`（空段偏移非零）两种输入变体。

### 三、判读与层归属

| 证据组合 | 结论 |
| --- | --- |
| `QLnkMN≥1` 且 `QDevNulN`/`QDevEON` 仍 0 | 只有"按设备名查"坏；DB 与链接都在 |
| `MatchLnkRc=0`（且 Sym0 是 `\??\`） | 层①（MountMgr 发布）已通：卷名可解析；A1/AccessPaths 的红是层②（volmgr 不建 0x7F 卷 devnode） |
| `MatchLnkRc≠0` | DB 有点但卷名解析不到 ⇒ "挂载管理器不对外发布"这一支 |
| QDevNulN/QDevEON 有 1 条 | 设备名查询的输入语义找到了（按变体修 Seen 口径的**输入**，不是放宽判据） |

**层归属结论（本轮可先定）**：`MountPtSeen` 失败已是**查询输入问题**，不再能当作"层① 未通"的证据；
层① 的真实状态要看 `MatchLnkRc` + `MountPtLinkSeen`。A1 卷 / AccessPaths 属于层②（`STORAGE\Volume` devnode），
即使层① 全通也仍会红 —— 那条只能靠 R1（自建卷设备）或路线 B 解决，不在本任务写范围。

### 四、验证

`python windows-driver/drvbuild.py --all --no-sign` 通过（共享 64/64，链接 + PE 补丁 PASS，stfs.sys 353280 B）。
未跑 VM：结果依赖下一轮现场；`MountPtSeen` 仍严格按设备名口径，不放宽。
## 2026-11-09 task-13 定稿：层① 未发布（链接不可解析），R1 边界与代价

### 一、定稿证据（取证轮 2，全部来自驱动 diag）

| 键 | 值 | 含义 |
| --- | --- | --- |
| `MountPtCreateRc` | 0 | 建点调用成功 |
| `MountPtQAllN` | 7 | 全表 7 条 |
| `MountPtMatchDev` | 1 | 有一条 DeviceName 与本卷**字节精确相等** |
| `MountPtMatchSym0` | 4128860（0x003F005C） | 匹配条目的名字以 UTF-16 `\?` 开头 ⇒ `\??\...` 形态 |
| `MountPtMatchSymLen` | 96 | 48 WCHAR = `\??\Volume{GUID}` 的长度 |
| `MountPtMatchLnkRc` | 0xC000003A | `IoGetDeviceObjectPointer(该链接名)` 解析失败（OBJECT_PATH_NOT_FOUND） |
| `MountPtLinkSeen` / `QLnkMN` | 1 / 1 | 按该链接名仍能查到记录（库里有） |
| `MountPtQn` / `MountPtSeen` | 0 / 0 | 按设备名查询仍 0（查询侧口径问题，次要） |

**归因**：MountMgr 的持久名数据库里确实有这条记录（`\??\Volume{GUID}`、DeviceName 也对），
但该符号链接在对象命名空间**解析不到**（`0xC000003A`）。所以 `mountvol` / `FindFirstVolume` /
`Win32_Volume` 都看不到它。根因链：0x7F 是未分配 MBR 类型 → volmgr 不建 `STORAGE\Volume` 卷 devnode
→ MountMgr 为"卷到达"建出的 `\??\Volume{GUID}` 没有真实卷设备可指 → 链接不可解析。
**CREATE_POINT 只补数据库记录，补不出卷 devnode；这不是建点失败，也不是 CREATE 输入结构问题。**

⇒ 层①（MountMgr 发布）未通；层②（该物理分区的 `Get-Partition.AccessPaths` / `Get-Volume` 关联）
结构性不可达。挂载点 API 这条路到此为止。

### 二、R1（自建卷设备）可行性边界：只给结论与代价

**R1 做什么（本仓 R1 骨架已覆盖一半）**：
1. 由我们的 bus 枚举出 child PDO（`FILE_DEVICE_DISK`，`DO_BUS_ENUMERATED_DEVICE`）；
2. 在 child PDO 上由 AddDevice 建**卷 FDO**，把 `MOUNTDEV_MOUNTED_DEVICE_GUID` 注册在 child PDO 上；
3. 卷 FDO 回答 MountMgr 三问（DEVICE_NAME / UNIQUE_ID / SUGGESTED_LINK_NAME），READ/WRITE/GEOMETRY 转发真实分区；
4. `IoSetDeviceInterfaceState(TRUE)` → MountMgr 按**真实 devnode** 建 `\??\Volume{GUID}`（这次链接可解析）
   → 可再 `NEXT_DRIVE_LETTER` 拿盘符；mountvol / Get-Volume / Explorer 能看到这个新卷。

**R1 不做什么**：不会让**物理 0x7F 分区**的 `Get-Partition.AccessPaths` 变绿。AccessPaths 属于
Storage WMI 对"该分区对象"的关联，需要 volmgr 为那个分区建 `STORAGE\Volume` devnode；R1 建的是
我们 bus 下的**另一个**卷设备，与物理分区在 Storage 栈里的身份无关。同理 `Get-Partition` 的
`Type=Unknown / IsHidden=True` 也不会改变。

**先例**：WinBtrfs 就是"自建卷设备 + MountMgr arrival"：它有自己的卷/子设备对象模型（src/volume.c、
src/pnp.c；DeepWiki「Volume and Device Management」：PDO / volume device / volume child、mountmgr
`volume_arrival`），MountMgr 为它建的卷名可解析、能拿盘符；但 Linux 分区在 Windows 的
`Get-Partition.AccessPaths` 同样不是它的产物。Dokan 走的是虚拟盘/卷设备 + 用户态 MountMgr 通知，
也不是"让物理分区被 volmgr 认领"。⇒ 先例支持层① 可达；没有"自定义分区类型 + 层② 可达"的先例。

**代价（按本仓现状估）**：
- 代码：R1 骨架已有（child PDO 创建、卷 FDO、MOUNTDEV 三问、转发目标；开关 `Parameters\ChildVol`，
  当前 `ProvChildMountSkip` 拒绝二次挂载）；缺口是**允许在该卷设备上真正挂载**（只读优先）、
  READ/WRITE/GEOMETRY 全量转发、I/O 串行化（同一份元数据不能被两个 `STFS_WIN_DEV` 同时持有）、
  PnP 生命周期/拆除与 BSOD 防护；
- 风险：自建 PnP 设备栈是蓝屏高发区（本仓已踩过 `IoInvalidateDeviceRelations` 传错对象 →
  `PNP_DETECTED_FATAL_ERROR`）；"同一介质双挂"是数据损坏风险，需要单写者模型；
- 门禁：必须**改口径**——把 A1 的 `Get-Partition.AccessPaths` 换成 "mountvol/Get-Volume 出现我们的卷（名字/卷标/容量）"，
  否则 R1 做完该门禁仍红；
- 工作量：驱动改动中等偏大 + 多轮 VM；离线 FS 核心零改动。

**结论**：
- 若目标是"Windows 能看见一个可用的 StFS 卷"（层①）：**R1 可行**，WinBtrfs 同构，代价是自建 PnP
  卷设备与门禁改口径；
- 若目标是"物理 0x7F 分区的 `Get-Partition.AccessPaths` / `Get-Volume` 关联"（层②）：**不可达**，
  除非路线 B（改写 `GET_DRIVE_LAYOUT` 应答让系统按 0x07 认领）—— 已由用户裁定否决（"我们是基建，
  不是病毒"），且 BSOD 风险最高；
- 因此 0x7F 这条的最终口径应写成：**层① 可修（R1），层② 结构性不可达；CREATE_POINT 单独不够。**
## 2026-11-09 task-17：启用 R1（首轮只到 child PDO + 卷 FDO + MountMgr 三问）

用户拍板走 A = R1（自建卷设备），不做 B（改分区类型）/C（合并判据）。本轮只做 PLAN 首轮纪律：
**不挂载、不格式化**，验证到 MountMgr 三问为止。

### 一、复核 HEAD 发现的四处缺口（不补则 R1 走不到三问）

1. **bus FDO 没登记到 `g_stfs_prov_dev`**（`StfsWinProvAddDevice`）。bd3cee5 撤回层①隔离实验钩子时
   把 `g_stfs_prov_dev = fdo;` 连带删了。后果：`StfsWinDispatch` 无法把 bus FDO 的 IRP 分流到
   `StfsWinProvDispatch`（会掉进 FSD 生命周期，扩展布局不同 → 蓝屏/垃圾），`StfsWinProvExt()` 恒 NULL
   ⇒ `CreateChildById` 直接 `ProvBusMissing=1`。R1 依赖它，本轮恢复。
2. **child 设备分流以 `g_stfs_childvol` 为前提**（`StfsWinDispatch`）。provider 是另一个服务键
   （`stfsvol\Parameters`），FSD 写的 `ChildVol=1` 传不过去 ⇒ provider 实例里分流被跳过；
   而 **provider 的 AddDevice 里创建 child 时，PnP 对 child PDO 的 IRP 就会掉进 FSD 生命周期**。
   本轮改为只按 `StfsWinProvIsChildVolume()` 判定（provider 有 bus；FSD bus==NULL 天然 FALSE）。
3. **FSD 侧无法识别 child 目标**：`StfsWinProvIsChildVolume()` 依赖 bus，FSD 实例里恒 FALSE，
   于是首轮纪律「不挂载 child」根本不会触发（同一介质双挂=数据损坏风险）。本轮新增
    `StfsWinIsChildVolTarget()`：按设备名 `\Device\StfsVolChild<N>` 跨实例识别，命中则
    `ProvChildMountSkip=1` 并回 `STATUS_UNRECOGNIZED_VOLUME`，另记 `ProvChildSkipByName` 区分探测器。
4. **卷 FDO 的 PnP/Power 被转发到空 `RealPartition`**（`StfsWinProvForward`）：child FDO 的每一条转发都
   走 `ForwardTo(p->RealPartition)`，而首轮 RealPartition 为空 ⇒ `IRP_MN_START_DEVICE` 回
    `STATUS_DEVICE_NOT_READY` ⇒ devnode 起不来 ⇒ `IoSetDeviceInterfaceState` 失败 ⇒ MountMgr 不会来问
    （现场形态：`VolIfRc=0 / VolIfEnabled=0 / VolNameQ=0`，与 `ProvChildNoEndpt` 完全不同）。已改为
    PnP/Power 下发 child PDO、只有卷级 IOCTL 才转发 RealPartition；并在 START 之后补一次使能重排（CAS no-op）。

### 二、首轮证据键（全部只增；判读表见 README §9「R1 首轮启用与证据」）

`ProvChildAdd` / `ProvChildAddDev` / `ProvChildFdo` / `ProvChildFdoRc` / `ProvChildIfRc` / `ProvBusRel`
（原有）＋ 本轮新增：`VolChildN`、`VolFdoN`、`VolFdoRc`、`VolIfRc`、`VolIfEnabled`、`VolNameQ`、
`VolIdQ`、`VolSuggestQ`、`VolBusRel`、`VolLnkAdd`、`VolAddDev`、`ProvChildSkipByName`。

### 三、启用方式（宿主命令，worktree 根目录）

```
python verify/driver_write_e2e.py --child-vol
```

`--child-vol` → flags `childvol=1` → 客机 agent 在挂盘前写 `Services\stfs\Parameters\ChildVol=1`。

### 四、最可能先失败的一步（供下一轮判读，按概率排序）

1. **`ProvChildNoEndpt` / `ProvBusMissing`**：provider 没起来（stfsvol 未加载 / devnode 未 START / 老映像）。
   现场：`StfsWinProvRequestChild` 打开 `\Device\StfsProvider` 失败 → `ProvChildNoEndpt`；若端点通但
   `ProvChildIoctlRc≠0` 且 `ProvBusMissing=1` ⇒ provider 映像没有本轮修复（`ProvBuildId` 应为 367）。
   注：`windows-format/stfs.inf` 其实**同时注册** `stfs` FSD、`stfsvol` provider 与 `root\StfsVolume` devnode；
   "provider 在不在"取决于基座镜像里那个 devnode 有没有安装/START，不是 INF 缺项。
2. **`VolIfRc≠0`**：`IoRegisterDeviceInterface` 在 child PDO 上失败（child 不是 PnP devnode，或
   `MOUNTDEV_MOUNTED_DEVICE_GUID` 未定义/INF 未匹配）。
3. **`VolIfEnabled=0` / 三问全 0**：START 之后使能仍失败或 MountMgr 未接受到达 —— 本轮已修 PnP START
   转发与"START 后再排使能"；若仍 0，看 `ProvEnableRc`、`VolAddDev`、`ProvChildDevType/DevStack`。
4. **`ProvChildAddDev=0`**（`ProvBusRel≥1` 但 PnP 没调 AddDevice）：本轮已修 bus FDO 登记与分流前提，
   需现场复验。
5. **`VolIfRc=0` 且 `VolIfEnabled=1` 但 `VolNameQ=0`**：到达被接受却没人来问 —— 目标设备打不开或接口 GUID 不匹配。

### 五、验证

`python windows-driver/drvbuild.py --all --no-sign` 通过（共享 64/64，链接 + PE 补丁 PASS，stfs.sys 354816 B）。
本构建：`ProvBuildId=367`、`FsdBuild=369`（判部署只看 `ProvBuildId`：365=修复前、366=缺 PnP START 转发修复）。
未跑 VM、未 push；`MountPtSeen` 等既有判据不动（只增不减）。
## 2026-11-09 task-19：B-FSD —— FSD 用 IoReportRootDevice 自报 root 设备（拆掉 devnode 墙）

现场 19:01 轮：p4 候选 devnode n=0；`ProvChildRc=0xC0000010`；`Vol*/ProvBuildId` 全无；但 `ProvChildVolOn=1`，
且 `ProvChildOpened=1 / ProvChildDevType=4 / ProvChildIrpOk=1` 是 **FSD 侧**写的 ⇒ 当时 `\Device\StfsProvider`
确实存在并被打开 ⇒ `0xC0000010` 更像「旧映像按 FSD 路径处理了 IOCTL」，不只是 devnode 不在。
用户拍板 B（自报），一次消掉「devnode 依赖」与「provider 旧映像」两个变量。

### 一、为什么是 IoReportRootDevice，而不是「FSD 造非 PnP FDO 当 bus」

- `IoInvalidateDeviceRelations` 文档参数 = **Pointer to the PDO**；传 FDO 已踩 `PNP_DETECTED_FATAL_ERROR`（run-86）；
- `IoRegisterDeviceInterface` 第一个参数 = PDO；非 PnP 设备回 `0xC0000010`（现场同码）；
- `IoReportRootDevice`（Win8+）：DriverEntry 自报 → PnP 当 root 设备配置 → **会调 AddDevice**；
  自动 Hardware ID = `ROOT\<服务名>`；一个驱动一个设备；身份跨重启持久；需要匹配 INF。

### 二、本版实现（B-FSD 第一版）

- 开关 `Parameters\RootSelfReport`（DWORD，默认 1；0 回退）；
- FSD DriverEntry 末尾调用；失败只记 `ProvRootRptRc/ProvRootFail`，挂载照常；
- AddDevice：每实例一个 bus（`ProvAddDup`），名字冲突改 `\Device\StfsRootBus`（`ProvAddName=2`），
  `StfsWinProvRequestChild` 优先用本实例 bus 指针（`ProvChildLocal=1`）；
- INF：两份都加 `root\stfs` → StfsVol_Install（stfsvol，type 1）；预留 `root\stfsvol` 兜底。

### 三、判读与兜底

| 证据 | 结论 |
| --- | --- |
| `ProvRootRptRc=0` ∧ `ProvRootDev=1` ∧ `ProvAdd=1` | 自报/绑定/bus 全成立 → 看 `Vol*` |
| `ProvRootRptRc=0` ∧ 无 `ProvAdd` | PnP 未绑定：INF 未匹配/未入库/设备未按新 INF 配置 → 重装 INF 包 + `pnputil /scan-devices` |
| `ProvRootRptRc≠0` | API 失败 → 搬 provider DriverEntry + `sc start stfsvol`（兜底） |
| `ProvAdd=1` 无 `VolChildN` | bus 有了、BusRelations 没通 → 看 `VolBusRel`/`ProvChildAddDev` |

### 四、验证轮怎么起（重要）

1. 自报在开机 DriverEntry；PnP 只按当时的 DriverStore 匹配 `ROOT\STFS`。本轮 INF 变了 ⇒ **必须重装包**；
2. p4 安装后执行 `pnputil /scan-devices`（无需重启）让未配置设备重新匹配；fallback = 重启一次；
3. 之后设备身份跨重启持久，后续轮不必再 scan；
4. 构建：`FsdBuild=370`、`ProvBuildId=368`（部署只看 `ProvBuildId`；367=缺自报）。

`python windows-driver/drvbuild.py --all --no-sign` 通过（共享 64/64，链接 + PE 补丁 PASS，stfs.sys 355328 B）。
未跑 VM、未 push。

## 2026-11-09 task-20：B 定为运行时主路（Win8+），INF 为产品安装路径；两条判据不合并

**用户拍板**：走 B 的合法形态 `IoReportRootDevice`（Win8+）；不为 Win7/XP 做兼容，先进特性直接用。
INF 仍是客户环境的真实安装路径；自报是增量能力，两条路**独立成立**，harness 两条判据不合并：
`卷身份路径[INF]`（`ProvAddPath=1`）与 `卷身份路径[自报]`（`ProvRootRptRc=0 ∧ ProvRootDev=1 ∧ ProvAddPath=2`）。

### pre-purge 究竟对 devnode 做了什么（读 agent.ps1 的结论）

- 计数：`Get-PnpDevice -PresentOnly` 只匹配 `InstanceId -like ROOT\StfsVolume*` 或 `Service=stfsvol`；
  真实实例常是 `ROOT\SYSTEM\####`（脚本自己在 2774 行走写死 `ROOT\SYSTEM\0001`，3050 行用
  `devcon findall =System` + 描述匹配）⇒ **n=0 可能是假阴性**，不等于 devnode 不存在；
- 对找到的 devnode：**只 disable**（pnputil /disable-device + devcon disable），保留在 `$prePurge.kept`；
- 但紧接着 **每轮 `sc delete stfsvol`**（2753 行）——devnode 保留、服务被删；
- 拷贝后：re-enable → `devcon restart` 或 `devcon install`；随后 “stale 清理”块 **remove devnode**
  （`devcon remove root\StfsVolume`、`pnputil /remove-device ROOT\SYSTEM\####`、按 deviceid 枚举全删）；
- 最后 `pnputil /add-device /install`（失败退 devcon install）+ enable。

⇒ **能改成“只禁用、不删除”**（A 兜底可行的前提）：脚本已有 unique-image 机制（2790-2806 把 ImagePath 指向
本轮唯一文件名），本来不需要卸载旧映像；改动为：① 不 `sc delete stfsvol`；② 不做 remove-device；
③ 计数兼容 `ROOT\SYSTEM\####`；④ disable → 更新 ImagePath → enable/restart。这样 devnode 在快照里稳定存在。

### INF 路完整闭环（标准安装流程，供交接）

```
# 1) 镜像内（管理员，测试签名已开、证书入 Root+TrustedPublisher）
pnputil /add-driver C:\stfs\stfs.inf /install
devcon install C:\stfs\stfs.inf root\StfsVolume
# 期望：Device node created successfully；服务 stfsvol 注册

# 2) 验证（打快照前）
pnputil /enum-devices /deviceid ROOT\StfsVolume     # 期望：1 个设备
sc query stfsvol                                     # 期望：STATE=4 RUNNING
# 驱动 diag：ProvBuildId=370、ProvAdd=1、ProvAddPath=1

# 3) 干净关机 → 打快照（此时 Enum\ROOT\… 与 Services\stfsvol 都已在基座盘里）
# 4) restore 后验证
pnputil /enum-devices /deviceid ROOT\StfsVolume     # 期望：仍 1 个（身份持久）
sc query stfsvol                                     # 期望：RUNNING
# 若 n=0：先看是否被 pre-purge 删掉（见上），再看实例是否落成 ROOT\SYSTEM\####
```

### 自报路验证轮怎么起

1. 先把**新 INF**（含 `root\stfs`）装进 DriverStore（p4 装包步骤）；
2. `pnputil /scan-devices` 让已报出的 `ROOT\STFS` 设备重新匹配（**无需重启**；scan 不生效再重启）；
3. 期望：`ProvRootRptRc=0 / ProvRootDev=1 / ProvAddPath=2`；`ProvAddPath=1` 说明赢的是 INF devnode，
   `ProvAddDupPath` 记录落败方；
4. 自报失败（`ProvRootRptRc≠0` 或无 `ProvAdd`）时：写 `RootSelfReport=2` + `sc start stfsvol` 走 provider 兜底。

## 2026-11-09 task-21：测量层角色隔离（provider 不得写 FSD 键）+ 实例累积

**事故**：provider DriverEntry 把 FSD 专有键 Um*/Cre*/Ren*/SetInfoCls/Si*/OpenTargetDir/FsdBuild 用 0 预占；
两角色共用 StFSDiag，D39 worker 重开键后重发全部历史值 ⇒ provider 0 覆盖 FSD 真实计数。
现场 RO `FsdBuild=372` / RW 基线 `FsdBuild=0`、Um* 全 0 ⇒ C3/C6/C8 "增量=0" 是假红。

**修法**：删除 provider 的 FSD 键预占；新增 `DiagOwnerFsd`/`DiagOwnerProv` 两个**互不覆盖**的角色标记；
provider 只写 Prov*。构建 `ProvBuildId=371 / FsdBuild=373`。判读：两 owner 都在=两角色都写；
某角色键整体缺席=该角色没跑，不再是"被清 0"。

**实例累积（n=3）**：`ROOT\SYSTEM\0001/2/3` 来自 agent 每轮同时 `pnputil /add-device` 与 `devcon install`
且不先去重（移除 sc delete/remove-device 后实例只增不减）。后果：多个 provider FDO 抢同一个
`\Device\StfsProvider` 名字（先到者占名，其余 ProvAddDup），占名实例被停/删后 FSD 按名字打开即
`0xC000000E` —— 与本轮 RW 的 `ProvChildNoEndpt` 完全一致。
建议：安装前先枚举，已有实例则跳过 add-device；多余实例只在 p4 清理一次。


## 2026-11-09 task-24/25：卷身份官方协议 + 实例代次隔离

- 发布：Arrive → NEXT_DRIVE_LETTER → CREATE_POINT(\DosDevices\X:)；删掉自建 \??\Volume{GUID}；
  补 QUERY_STABLE_GUID / MOUNT_POINT_CREATED/DELETED；成功必须 MountPtSeen=1 自证（附着 LnkResolveRc）。
- 代次：ProvBootSec/FsdBootSec（2000 纪元秒）、ProvAlive、ProvGenStale；旧实例残留可判。
- 构建 372/374。下一轮验证：ArriveRc、LnkForm=2、MountPtSeen=1、StableGuidQ≥1、无旧实例污染。


### 平台边界（用户裁定，硬约束）

**不改分区类型（`0x7F` 保持）、不改盘上格式；卷身份只能通过“自建 PnP 卷设备 + 官方到达协议”获得。**
非 PDO 的合成卷设备会被 MountMgr 拒绝（`ArriveRc=0xC0000008 INVALID_HANDLE`）⇒ 顺序固定为：
先让 provider 部署运行新映像 → R1 child PDO 出现 → 对该 child PDO 发到达通知并建盘符链接。
