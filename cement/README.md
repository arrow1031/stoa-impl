# 水泥（Cement）· Windows 文件系统适配契约

> **水泥不建房子，它让任何砖都能砌上墙。**
> 它不实现文件系统，它让任何自定义 FSD 能挂到 Windows 上。

> **对照的参考实现都是公开源码**（可查证，本文多处引用它们的行为）：
> - FastFat：<https://github.com/microsoft/Windows-driver-samples/tree/main/filesys/fastfat>（MIT）
> - ReactOS I/O 管理器：<https://github.com/reactos/reactos/blob/master/ntoskrnl/io/iomgr/file.c>（GPL-2.0）
> - WinFsp：<https://github.com/winfsp/winfsp>（GPLv3 + FLOSS 例外）

---

## 30 秒看懂

```c
/* 你只需要实现 7 个回调 */
static const mtn_fs_ops_t my_fs = {
    my_probe,          /* 这是不是我的卷 */
    my_unique_id,      /* 跨挂载稳定的 16 字节身份 */
    my_device_name,    /* MountMgr 建链接的目标 */
    my_suggested_link, /* 由身份派生 */
    my_verify,         /* 介质还在吗 */
    my_mount,
    my_unmount,
    sizeof(mtn_fs_ops_t)
};

/* 然后注册 */
mtn_register(DriverObject, &my_fs);
```

**其余全归水泥**（★ = 真实状态，别把「实现了」当「接线了」）：

| 地基 | 状态 |
| --- | --- |
| 点火 | ✅ 已接线，**按需**（`mtn_win_start_ex(drv, FALSE)` 可关；fastfat 零 PnP 通知照样工作） |
| MOUNTDEV 三问 | ⚠️ 实现了但**默认没接线**（`-DMTN_ENABLE_MOUNTDEV` 打开；见 §三问） |
| 验卷调度 | ✅ 已接线（`IRP_MN_VERIFY_VOLUME` → `ops->verify`，与 LOAD_FILE_SYSTEM 拆开） |
| 接口发布 | ⚠️ **已真机跑出「卷 + 盘符」**（见 §接口发布）：根设备自己当卷（\Device\MtnVol0）+ MOUNTDEV 接口 + 到达通知 ⇒ `mountvol` 出 `D:\`；**热插 0x7F 盘仍 BSOD（CLASSPNP），未收口** |
| 拆除配对 | ✅ 已接线（反注册 / 删设备 / 逐卷 unmount / 残留六项可读） |

---

### 安装与签名（终端用户须知 —— 不是本层的义务）

驱动要在 Windows（10 1607+）上被加载，只能满足下列之一，**没有第四条路**：

| 方式 | 谁来做 | 代价 |
| --- | --- | --- |
| **微软签名**（生产分发唯一「装完就用、不打扰用户」的路径） | 发布方 | EV 证书 + Partner Center attestation（约 $350–669/年） |
| **测试模式** `bcdedit /set testsigning on` + 重启 | 使用方 | 桌面显示「测试模式」水印；**部分反作弊软件会拒绝在该模式下运行** |
| **企业托管**：证书进 Root + TrustedPublisher，并用 WDAC / 组策略放行 | 使用方 IT | 只对自家机群有效，不是公开分发路径 |

**实测（2026-11-13，本机）**：只把证书装进 Root + TrustedPublisher、`testsigning=No` 时，
`devcon install` 返回失败、服务未注册、驱动一次都没跑起来（客机本身正常）。
⇒ **证书信任层替代不了微软签名。** 这一条已写入上表，不再由本层代为解决。

### 0x7F 端到端状态（2026-11-13 收口）

| 判据 | 状态 | 证据（全部真机） |
| --- | --- | --- |
| 卷 devnode | ✅ | MountMgr 生成 `\\?\Volume{...}`；`mountvol D: /L` 指向它 |
| 盘符 | ✅ | `Win32_LogicalDisk` 出现 `D:` |
| **FSD 挂载** | ✅ | `mount_vol=23 / probe_n=23 / probe_ok=1 / mount_ok=1 / vol_live=1`（23 次里只有我们的 0x7F 卷 probe 成功） |
| **读回环** | ✅ | 用户态 `\\.\D:` 读回 `MTNTEST1` |
| **写回环** | ✅ | 写 `MTNWRITE` 到 +512，读回一致；**宿主侧镜像文件同偏移验到** `4d544e5752495445` |
| 热插不崩 | ✅ | 多配置多轮；`pdo_io_n=0`、`dc_unans_n>0` |
| **不依赖测试模式** | ⚠️ **未达成** | 机制上不依赖（卷能出现是 provider 的功劳，代码里没有任何 testsigning 专属用法）；但**驱动加载**在 Win10 1607+ 仍只认 Dev Portal 签名或测试模式 |

**最后一条：决定性实验已做（2026-11-13）**。

做法：把测试证书灌进 **Root + TrustedPublisher**，然后用「复制 BCD store」的办法关掉测试模式
（`bcdedit` 直接打不开，`/store C:\bcd.copy` 可以；改完再拷回 ESP —— 因为本机启动是从 UEFI shell
手动 `bootmgfw.efi`，不依赖 BCD 默认项），冷启动确认水印消失、`testsigning=No`。结果：

```
devcon install root\MtnBus  → "Device node created ... devcon.exe failed."
sc query mtnprov            → 1060 指定的服务未安装
C:\mtnprov-diag.txt         → 不存在（驱动一次都没跑起来）
客机本身正常（桌面在，1150432 B 截图）
```

⇒ **证书进信任层 + 关闭测试模式 ⇒ 驱动加载不了。**
也就是说「加载」这件事在 Win10 1607+ 上只认 **Dev Portal 签名**（EV 证书 + attestation ≈$350–669/年），
测试证书 + 信任层**不够**。这不是技术缺口，是采购约束；机制本身（provider 的卷发布/转发）
对测试模式没有任何依赖。

### 接口发布（④）实测记录 — 2026-11-13

**做过什么**：把 bus 改成 PnP 函数驱动（INF 绑 `root\MtnBus`，`devcon install` 建 devnode），
AddDevice 拿到的**根 PDO** 直接当卷设备（`DeviceType = FILE_DEVICE_DISK` 才有 VPB / 走挂载判定），
卷 FDO 起名 `\Device\MtnVol0`，在根 PDO 上注册 `MOUNTDEV_MOUNTED_DEVICE_GUID` 并置 TRUE。

**结果（真机）**：
```
if_ok=1  devname_len=30  arrive_rc=0  create_n=102  dc_n=149  md_dev=97  md_link=2
mountvol: \\?\Volume{751039ba-deaa-11f1-b118-525400123456}\   D:\
```

**两个坑（都是实测踩出来的）**：
1. **卷设备名只能定一次**。创建用 A 名、发布阶段又"验一遍"、验不过就上报 B 名（而 B 从没被创建）
   ⇒ MountMgr `IoGetDeviceObjectPointer` 恒回 `C0000034` ⇒ 卷出现在 `mountvol` 但**永远没有盘符**。
2. **发布路径里不能做对象管理器调用**（`ObQueryNameString` / `IoGetDeviceObjectPointer`）：
   PnP 正在重配我们自己的设备时调它们，热插那一下**整机挂死**（两次复现，补丁留 `.tools/*-crashes-on-hotplug.patch`）。

**已达成（2026-11-13，多轮真机读数）**：
- 0x7F 分区被采纳：`enum_target=1 / child_n=1 / has_disk=1`
- 我们造的卷被 MountMgr 接受：Volume GUID 生成、**`D:` 盘符出现**（`Win32_LogicalDisk`）
- **Windows 真的读过这个卷**：`read_n=1 / read_ok=1`
- 热插不崩（stage4 全关 / 只开 `ProvVolIoctl` 两种配置各验过一次）

**设备栈形状（指针级证据，2026-11-13）**：
```
s_pdo=0x9cb99df0  s_fdo=0x9ccb4300
s_pdo_att=0x9ccb4300            ← PDO->AttachedDevice 就是我们的 FDO
IoGetAttachedDevice(pdo)=0x9ccb4300 == IoGetAttachedDevice(fdo)
IoGetDeviceObjectPointer("\Device\MtnVol0") → 0x9ccb4300（FDO）
pdo_stack=1  fdo_stack=2  type=7/7  DO_DEVICE_INITIALIZING=0
```
⇒ **FDO 挂对了层、接口解析也落到 FDO**。「FDO 没挂上去」这条已排除。

**`e==NULL` 的真因是我们自己的兜底转发**：
`\.\D:` → `\??\Volume{…}` → `\Device\MtnVol0`（FDO，e 有效）→ READ 分支要求 `e->disk != NULL`；
装完时 `has_disk=0` ⇒ 不进读分支 ⇒ 落到 forward 尾部 `IoSkip + IoCallDriver(e->lower)` ⇒
**转发到根 PDO** ⇒ PDO 的 dispatch（`e==NULL`）⇒ `STATUS_INVALID_DEVICE_REQUEST`（用户态看到 err=1）。

**读半边闭合（2026-11-13，`read_ok=2`）**：
修掉「无介质时把 READ 丢给根 PDO」的兜底（`nomedia_n` 计数、`pdo_io_n` 保持 0）之后，
在**采纳 0x7F 分区后重新宣告到达**（`rearrive_n=1`），MountMgr 就会以 `disk != NULL` 的状态重读：
```
read_n=2  read_ok=2  read_rc=0   ← Windows 自己发起的读，经 FDO → 同步读 → 分区偏移，成功两次
arrive_n=2  md_uniq=3  md_link=2  pdo_io_n=0
```
⇒ **「卷 → 我们的转发 → 磁盘 0x7F 分区偏移」这条链通了**（读写回环的读半边）。
**用户态 `\\.\D:` 的读落在一个「第三个设备」上（2026-11-13，指针级证据）**：
```
readD: FAILED (INVALID_DEVICE_REQUEST)
e_null_maj=3(READ)  e_null_cod=0x1000
e_null_dev=0xfd994a20  typ=8  stk=3  vpb=0  att=1     ← 既不是 g_pdo，也不是卷 FDO
s_pdo     =0xfe7b2d80                                ← 指针差很远，排除
```
⇒ `\??\D:` 这条路**没有走到 `\Device\MtnVol0`**。`mountvol D: /L` 能报出 Volume GUID
只证明「D: → Volume{GUID}」，**证明不了「Volume{GUID} → 我们的 FDO」**。
**已定位（2026-11-13，指针级）**：那个「第三个设备」的 `typ=8` = **`FILE_DEVICE_DISK_FILE_SYSTEM`**
——它就是 **demo FSD 自己创建的卷设备**（`mtn_testdrv.c:237`），`StackSize=3`。
而 demo 的分派把 `IRP_MJ_READ` **一律转给 `mtn_prov_dispatch`**（`mtn_testdrv.c:330-334`），
provider 在 FSD 卷设备上没有扩展 ⇒ `e == NULL` ⇒ `INVALID_DEVICE_REQUEST` ⇒ 用户态 `err=1`。

⇒ **这不是 provider 的问题**：`s_gdo_is_fdo=1`（`\Device\MtnVol0` 开出来是我们的 FDO）、
`s_dos_is_fdo=1`（内核里开 `\??\D:` 也是我们的 FDO），卷发布、盘符、MountMgr 读（`read_ok=2`）全部成立。
**缺的是 FSD 卷设备上的 READ 实现**（demo 侧），它现在把读转给了不支持读的 provider 分派。

**★ 读回环闭合（2026-11-13，用户态实测）**：让 demo 的 `fs_probe` 主动拒绝挂载
（编译开关 `-DMTN_DEMO_NO_MOUNT`），卷保持「原始卷」状态，用户态的读就直接落到 provider 的卷设备：
```
readD ok n=8  hex=4D 54 4E 54 45 53 54 31  ascii=MTNTEST1
has_disk=1  rearrive_n=1  e_null_n=0
```
⇒ **「0x7F 分区 → provider 卷 → 盘符 D: → 用户态读 → 分区偏移 → MTNTEST1」整条链闭合。**

**FSD 挂载同样成立（2026-11-13，默认 build 的计数器读数）**：
```
mount_seen=23  mount_vol=23  probe_n=23  probe_ok=1  mount_ok=1  vol_live=1
D: \?\Volume{2e8703e4-…}\
```
⇒ demo FSD 收到 23 次 MOUNT_VOLUME，其中**只有我们的 0x7F 卷 probe 成功一次**
（`probe_ok=1` —— 那是它通过 provider 读到了分区里的 `MTNTEST1`）、`mount_ok=1`、`vol_live=1`。
**FSD 挂载这一项成立**；未实现的是「挂载后的文件级读写」（demo 没有文件操作，属 StFS 侧）。

**写回环同样闭合（2026-11-13，宿主侧独立佐证）**：同一配置下用户态先读 @0 得 `MTNTEST1`，
在 **+512** 写入 `MTNWRITE` 再读回一致；而宿主机直接读测试镜像文件：
```
offset 1048576      : 4d544e5445535431  "MTNTEST1"   (原内容)
offset 1048576+512  : 4d544e5752495445  "MTNWRITE"   (我们写进去的)
```
⇒ 写真的落到了那个 0x7F 分区的对应偏移上（不是缓存假象）。
实现：`mtn_prov_write_sync`（整扇区对齐 + 首尾部分扇区的 read-modify-write，
避免写坏邻居），语义与 `mtn_prov_read_sync` 对称；diag 增 `write_ok` / `write_rc`。
（之前读不到，是因为 demo FSD 挂上了这个卷、而它的 READ 没实现/会自读死锁；
原始卷状态下 provider 自己的读路径完全正常。）

**试过、会崩的做法（2026-11-13 记录）**：在 demo 的 FSD 卷设备上直接调 `dev->ops->read`
（水泥的 `mtn_device_ops_t.read`）。装上去一读 `\\.\D:` ⇒ **客机直接死**（`not initialized`）。
原因判断：这条读会绕回**它自己挂载的那个卷**（自读递归/死锁）——FSD 不能通过自己已挂载的卷去读介质。
正解是走 **`Vpb->RealDevice`**（provider 的卷设备）那条路，这也正是 fastfat 的做法。
该补丁已回退，未留在树里。

仍未通的是**用户态** `\\.\D:`（err=1）：它与 Windows 自身的读不是同一个设备路径，
初步判断 `D:` 解析到的不是我们的 FDO（`\??\D:` 直接开也失败），待用
`IOCTL_MOUNTMGR_QUERY_POINTS` 核对点链终点名。

**无介质不转发 + 未答 DC 不转发（2026-11-13，双份独立读数）**：
- 卷设备在 `disk == NULL` 时**不再**把 READ 丢给下层（`nomedia_n` 计数）；
- 卷设备上未答的 `DEVICE_CONTROL` **不再** `IoSkip/IoCallDriver(e->lower)`（那条 lower 是根 PDO，恒回 INVALID），
  改为如实 `STATUS_INVALID_DEVICE_REQUEST` 并计 `dc_unans_n`。
- 判据（两处独立装机都成立）：**`pdo_io_n == 0`**（根 PDO 再没被拖进数据面 I/O）
  + `dc_unans_n > 0`（未答 DC 被拦下）。读数：一处 `dc_unans_n=115`，另一处 `79`。

**一次完整装配的全绿读数（2026-11-13，IOCTL 切 stage + 热插 0x7F 盘）**：
```
stage=4  bus_via=1  has_disk=1  enum_rc=0  enum_part=4  enum_target=1  child_n=1
rearrive_n=1  arrive_n=2  arrive_rc=0  md_link=2
read_n=2  read_ok=2  read_rc=0  pdo_io_n=0  dc_unans_n=108  create_n=300
Win32_LogicalDisk: D: 在   mountvol D: /L → \?Volume{04c6dffe-…}\
```
⚠️ **判据口径**：`Test-Path D:\` 会是 **False**（卷没有文件系统），别用它判断盘符是否存在，
要用 `Win32_LogicalDisk` / `mountvol D: /L`。

**装配顺序陷阱（实测）**：**装之前就把 `ProvStage=4` 写进注册表**会让 tick 的兜底
（`IoReportDetectedDevice`，等 3 拍约 3s）抢在 PnP 的 `AddDevice` 之前建成 bus ⇒
`bus_via=2`、真正的 AddDevice 撞 `DEVICE_BUSY`、并且 `IoReadPartitionTableEx` 回 `0xC0000010`
（拿到的不是磁盘 PDO）⇒ `has_disk=0`，读必然失败。
**稳妥顺序**：先装（stage 保持默认 1）→ 有 devnode 后再切 stage。
**且切 stage 要用 IOCTL（0x804）并回读确认**：实测注册表预置在部分装配下**根本没落地**
（`Services\mtnprov` 下只剩 `Enum`，没有 `Parameters`），冷启动后 `stage` 仍是 1、什么都不发布。

**已证伪的路径（五次真机实验）**：在 forward 里加 `dev == g_pdo` 分支去接管根 PDO 的 I/O，
三次（29acd09 / 0ad04df / a1696c8）全部**安装阶段蓝屏**；带护栏（`disk==NULL` 直接回 INVALID）
也一样崩 ⇒ **崩点不是 read_sync，而是「在根 PDO 上接管/完成 I/O」本身**。
正解方向是修掉上面那条兜底转发（无介质时不该把 I/O 丢给 PDO），而不是在 PDO 上接活。

**观测设施**：`C:\mtnprov-diag.txt`（状态变化时写）+ 三个运行期开关
（`ProvDiskNo` / `ProvVolIoctl` / `ProvPdoMap`，默认全 0 = 稳定基线）。

**未达成（下一阶段）**：
1. 读回分区里的 `MTNTEST1`（需要根 PDO 上的 READ 映射）
2. FSD 挂载（MOUNT_VOLUME → probe → mount）
3. 写转发（`IoAllocateIrp(disk->StackSize)` 正规路径；现行读骨架对 WRITE 回 `INVALID_DEVICE_REQUEST`）

**方法教训（重要）**：这台测试 VM 在 stage4 持续发布 + MountMgr 反复打开（`create_n` 数百）时**本身不稳**，
崩不崩取决于时序。用「一次实验定生死」做二分会产生错误归因（本轮已有三次归因被后续反证推翻）。
**下一阶段第一步不要改代码**：同配置重复 3 次，把「崩/不崩」变成可复现的量，再谈二分。

---

## 为什么需要它

Windows 把四件事推给驱动，而 Linux 的 VFS 自己包了：

| 事 | Windows | Linux |
| --- | --- | --- |
| 让卷被打开（点火） | **你做** | VFS 给 |
| MOUNTDEV 三问 | **你做** | VFS 给 |
| 验卷（VERIFY_VOLUME） | **你做** | VFS 给 |
| 卷接口发布 | **你做** | VFS 给 |
| 拆除配对 | **你做** | **你也得做** |

**实测对比**：同一套库，Linux 侧适配面 ≈2.3%，Windows 侧 ≈27%。
差一个数量级，不是能力差距，是**不知道要交哪些税**。

水泥把这四件税做一次。

---

## 五块地基（每块都有实测教训）

### ① 点火：让卷被打开

```
注册分区到达通知 → 到达时 open 分区一次 → I/O 管理器走挂载判定 → 广播 MOUNT_VOLUME
```

**不做会怎样**：永远没有广播 ⇒ 一次都挂不上。
（实测：全新系统上一个从未挂过的 StFS 分区，连跑 5 轮枚举都收不到 MOUNT_VOLUME。）

**⚠️ 注册时机与重活归属（用 btrfs 源码对照后改定）**

首版把重活放在回调里 ⇒ 客机开机即崩（3 次复现）。当时的结论是「注册挪到第一次挂载
成功之后」——**那是错的，而且是循环的**：全新系统上没有挂载 ⇒ 不注册 ⇒ 不点火 ⇒
永远不会挂载。

第三方成熟驱动（`btrfs.c:6560-6594`）给的正解：

```c
/* DriverEntry 里 */
PsCreateSystemThread(&mountmgr_thread_handle, ..., mountmgr_thread, NULL);  /* 重活交给线程 */
IoRegisterFileSystem(DeviceObject);
/* 三个通知，全部 INCLUDE_EXISTING */
IoRegisterPlugPlayNotification(..., INCLUDE_EXISTING, &GUID_DEVINTERFACE_VOLUME, ...);
IoRegisterPlugPlayNotification(..., INCLUDE_EXISTING, &GUID_DEVINTERFACE_HIDDEN_VOLUME, ...);
IoRegisterPlugPlayNotification(..., INCLUDE_EXISTING, &GUID_DEVINTERFACE_DISK, ...);
```

**水泥照此实现**：DriverEntry 注册三个接口 + 起系统线程；回调只做
`InterlockedIncrement` + `KeSetEvent`，重活在 `mtn_ignite_thread` 里。

**为什么要监听三个而不是一个**：自定义分区类型没有卷 devnode ⇒ 没有
`GUID_DEVINTERFACE_VOLUME` ⇒ 只有 `GUID_DEVINTERFACE_DISK`（盘上线）这条路会到。
只监听 PARTITION 就压根不会点火。

### ② 三问：MOUNTDEV 应答

```
DEVICE_NAME  = 卷设备名（MountMgr 拿它建 \??\Volume{GUID} 与盘符链接的目标）
UNIQUE_ID    = 跨挂载稳定的卷身份（**必须稳定**，否则每次都是新卷）
SUGGESTED    = 由 unique id 派生（拿不到就进 dead mounted device list）
```

**不做会怎样**：缺 UNIQUE_ID ⇒ 卷挂上了但不列；缺 DEVICE_NAME ⇒ 连打开都做不到。

### ③ 验卷：介质还在吗

```
读到 + 身份对  ⇒ 不卸
读到 + 身份错  ⇒ 卸（UNRECOGNIZED_VOLUME）
读失败        ⇒ 重试一次 → 确定性错才卸，瞬态错放过
```

**不做会怎样**：卷永远「活着」⇒ 设备不拆 ⇒ 名字不释放 ⇒ 重挂撞名。

**⚠️ 必须与 LOAD_FILE_SYSTEM 拆开**：后者永远 SUCCESS，不受验卷逻辑影响。

### ④ 接口发布：GUID_DEVINTERFACE_VOLUME

让 MountMgr 把自定义类型当已知类型对待。

**不做会怎样**：能挂能读写，但 `mountvol` / `Get-Volume` 不列。

### ⑤ 拆除配对

```
先 IoUnregisterFileSystem（断 IRP 来源）→ 反注册通知 → 拆卷设备 → 拆 provider → 删控制设备
```

**⚠️ 两条硬约束**：
- 先断 IRP 来源，否则摘之前新广播还会进来 ⇒ 撞正在拆除的卷
- child 是总线 FDO 上的 PDO ⇒ **先拆 child，再删总线 FDO**

---

## 文件

```
cement/
  include/mtn_fs_ops.h    契约（164 行）
  src/mtn_core.c          平台无关核心（154 行）
  src/mtn_win.c           Windows 平台层（239 行）
  test/minimal_fs.c       假 FS 契约测试（15 断言全过）
  demo/stfs_cement_demo.c 真实 StFS 库 demo
  examples/hello.c        40 行最小示例
  demo/build.py           构建（复用仓库 source_closure）
  examples/build_example.py
```

## 跑起来

```bash
# 契约测试（不需要任何介质）
python cement/demo/build.py      # 或直接编 test/minimal_fs.c
./cement/demo/build/cement_demo.exe F:/path/to/image.img 2048

# 真实库 demo
python cement/examples/build_example.py
./cement/examples/build/hello.exe <image> [start_lba]
```

---

## 驱动侧真机验收（2026-11-12 · Windows 11 22621）

| 判据 | 结果 | 怎么证的 |
| --- | --- | --- |
| `sc start` 不崩 | ✅ RUNNING | 修掉 `g_fsdev` 空指针后稳定复现 |
| 点火闭环（已注册 FSD） | ✅ `Callbacks=4 → Ignites=1 → IgniteOkN=1 → IgniteRc=0` | 控制设备 IOCTL 直读 |
| 无热循环 / 无额外 CPU | ✅ 12 s 内计数器不变 | 同上 |
| **在挂载广播链上** | ✅ 热插一块盘：`callbacks 4→6`、`ignites 1→2`、`MOUNT_VOLUME 12→58` | 每 2 s 读 IOCTL 采样 |
| 卸载路径正确 | ✅ 不注册 FSD 时 `UnloadEnter=1 / Unloaded=1 / StopTimeouts=0` | 单变量对照 |
| `sc stop` 停掉已注册 FSD | ❌ **平台不支持** | 同码 NOFS 版 STOPPED，FSD 版 STOP_PENDING 且 `DriverUnload` 不被调用 |
| 关机（poweroff）是否干净 | ✅ QEMU 自行断电退出，无蓝屏 | 带已注册 FSD 执行 `shutdown /s` |
| 关机时 `DriverUnload` 是否执行 | 未验证 | 关机后期 hive 已刷盘，注册表法取不到证据 |

**为什么 `sc stop` 停不掉**：`IoRegisterFileSystem` 把驱动对象挂进已注册文件系统链表并持有引用；
SCM 走 `NtUnloadDriver`，在引用归零前不进 `DriverUnload`，而释放该引用的
`IoUnregisterFileSystem` 恰好写在 `DriverUnload` 里 —— 死锁。
传统 FSD 的拆除发生在关机/重启。**别把「stop 卡住」当成卸载写错。**

细节与踩坑记录见 [FINDINGS-2026-11-12.md](FINDINGS-2026-11-12.md)。

---

## 多系统接线对照（2026-11-12/13）

拿真实第三方 FSD 逐条对照，结论是**各家做法并不一致**，水泥原先只适配了 btrfs 一种形状。
完整证据与行号见 [CONFORMANCE-multi-fs.md](CONFORMANCE-multi-fs.md)。

| 缺口 | 内容 | 状态 |
| --- | --- | --- |
| G6 | 契约没有 VPB 参数 —— FS 没地方把卷设备挂进 VPB | ✅ 已修，真机验证 |
| G5 | 注册后必须 `ObReferenceObject(设备)`（fastfat 这么做） | ✅ 已修，demo + btrfs 验证 |
| G1 | FSD 设备**可命名**（fastfat 用 `\Fat`，注释明说为兼容过滤器） | ✅ 已修，命名设备跑通 |
| G3 | **点火不是必需**（fastfat 零 PnP 通知） | ✅ 已修，`cb=0` 仍能挂上 |
| G8 | 真实 FSD 的 FSD 设备需要**设备扩展 + characteristics** | ✅ 已修，btrfs 接线验证 |
| G2 | 一个驱动可注册多个 FSD 设备（fastfat 磁盘+光盘两个） | 未改（StFS 单设备够用） |
| G4 | 拆除时机三种：fastfat 不反注册 / btrfs 在 IRP_MJ_SHUTDOWN / 水泥强制 unload | 未改 |
| G7 | `IoVerifyVolume`（介质被换，平台回调进 FS）与水泥的 verify 方向相反 | 未改（固定盘用不上） |

### 端到端证据：WinBtrfs 经水泥接线，真 btrfs 卷挂上并读写

```
zig cc + WDK 26100 → 编出 WinBtrfs（60 obj，3.0 MB）→ 真机 RUNNING
设备由水泥建（mtn_win_create_fs_device_ex，带 control_device_extension）
注册由水泥做（mtn_win_register_fs，含 ObReferenceObject）
→ Windows 发 MOUNT_VOLUME → btrfs 认领 → 真 btrfs 卷挂上 D:
→ Get-ChildItem D:\ 可列、写 mtn_probe.txt 读回一致
```

### 一条对 StFS 直接的结论

**分区类型决定有没有挂载广播**：`0x83`（Linux）Windows 不建卷设备 ⇒ 没有 MOUNT_VOLUME；
`0x07` 建卷设备 ⇒ 有广播。自定义分区类型的卷必须**自己发布 GUID_DEVINTERFACE_VOLUME**
（水泥的「接口发布」那块地基就是干这个的），否则 Windows 不会替你打开它。

---

## 纪律（违反即回退）

1. **驱动不做库的重复实现。** 发现驱动里有一段是库已有的 → 删驱动那段，接库。
2. **驱动需要新功能 → 让库做。** 不许在驱动里「先实现再说」。
3. **库和 API 互相对齐，只增不减。**
4. **库是平台无关的独立文件。**
5. **水泥契约与库契约同源。** 水泥不引入第二套语义。
6. **每条改动带判据，判据只认外部事实。**
7. **一次只动一个变量。**
8. **库改语义时，同批删掉适配层里那份旧解释。**

---

## 已知缺口（如实记，不装没看见）

| # | 缺口 | 影响 | 修法 |
| --- | --- | --- | --- |
| ~~1~~ | ~~控制设备匿名~~ | **已修（2026-11-12）**：控制设备命名 + 符号链接，名字按服务名派生（`\Device\<服务名>Ctl`），计数器改由 IOCTL 读 | — |
| 2 | 单卷模型 | 多卷需求出现时失效 | 换按 uuid 索引的注册表 |
| 3 | StFS 公开 API 的 `volume_open` 不按路径开设备 | 第三方无法挂载 | 见下节 |

### 关于第 3 条（2026-11-11 实测）

```
opts->device 在全仓**从未被实现读取**（只有测试在设置它）
40 的 stfs_meta_volume_open 要求 ctx->storage.safe.device 已有效
而 ctx->storage 在私有 stfs_meta_context_t 里
⇒ 第三方只经公开 API **永远打不开卷**，且错误码是 INVALID_ARG(-20)（指向「参数不对」）
```

**已修的部分**：`stfs_library_info_t.volume_ctx_bytes` 此前声明但从不写（读 0 ⇒ 按注释「不需要上下文」理解 ⇒ 必败）。
现已如实填 `sizeof(stfs_meta_context_t)`（实测 19920 B）。

**待修**：`ea_volume_open` 应在 `opts->device != NULL` 时自己打开设备
（`stfs_sp_user_open` → `stfs_sp_offset_attach` → 设 `ctx->storage`），
并支持 `path@lba` 语法表达「卷在分区内的起始 LBA」。

---

## 端到端验证（2026-11-11 实测）

### 正对照：真实 StFS 卷

```
$ cement_demo.exe M:/qemu/target40.img 2048
=== 水泥 demo · 真实 StFS 库 ===
镜像 M:/qemu/target40.img  start_lba=2048  卷扇区=83884032
register           rc=0 OK
check_identity     rc=0 OK(是我的卷)          ← 水泥认出了真实 StFS 卷
stfs_query(1,4)    rc=0 api=非空              ← 真实库可用
  volume_open     入口=00007ff6a6f15490
verify_guarded     rc=0 tries=1 OK(卷还在)     ← 验卷通过
residual           vol=0 prov=0 relkey=0 root=0 pool=0 child=0
```

### 负对照（证明 probe 不是恒真）

```
随机 1 MiB 文件                    ⇒ check_identity rc=1 NO(不是我的)
target40.img 但错偏移（lba=0）     ⇒ check_identity rc=1 NO(不是我的)
```

**三条一起，才说明 probe 有判别力** —— 只报「成功」的测试不算测试。

### StFS 的身份在哪（实测，别再猜）

```
主总账在**卷内相对扇区 2**（偏移 1024 字节），魔数 "STFSLDG1"
次总账在卷内相对扇区 131072

不是 VBR 签名 —— VBR 偏移 3 是 0。
（曾误以为在那里，这是「我以为对的值」的又一例。）
```

