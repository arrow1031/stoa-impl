# 多系统接线对照：水泥 vs 四个成熟 FSD（2026-11-12）

> 目的：按「拿其他文件系统做接线测试，多拿几个」的要求做的对照。
> 结论先说：**各家并不一致，水泥当前只适配了 btrfs 一种形状，有 7 处需要放宽或补充。**
> 证据全部带源码行号，可复查。

## 样本

| 系统 | 来源 | 规模 | 角色 |
| --- | --- | --- | --- |
| **fastfat** | microsoft/Windows-driver-samples `filesys/fastfat` | 74,419 行 | 微软官方参考 FSD，最权威的标准形状 |
| **WinBtrfs** | maharmstone/btrfs | 全量源码（mingw/CMake） | 此前唯一的对照物 |
| **ZFS on Windows** | openzfs win 分支（抽样） | `ozonw-mount.c` 1369 行 | 另一条独立路线 |
| **WinFsp** | winfsp（抽样） | `winfsp-volume.c` 1651 行 | 内核态卷管理 |
| Dokan | dokany（抽样） | 挂载管理在用户态 | 边界样本 |

## 接线动作矩阵

| 系统 | 建 FSD 设备 | 设备命名 | 点火(PnP 通知) | 注册后加引用 | 反注册时机 |
| --- | --- | --- | --- | --- | --- |
| **fastfat** | 2 个（disk + cdrom） | **命名** `\\Fat` / `\\FatCdrom` | **0 个** | **ObReferenceObject(dev)** | **卸载里不反注册** |
| **WinBtrfs** | master + bus + 每卷一个 | master **命名**，卷设备匿名 | **3 个** | 有 | **IRP_MJ_SHUTDOWN 里**逐卷 dismount 后反注册 |
| **ZFS-win** | 有 | — | 0（抽样内） | 有 | — |
| **WinFsp** | 有 | — | 0（抽样内） | — | — |
| **水泥 cement** | 1 个 | **强制匿名** | **强制 3 个** | **无** | **强制在 DriverUnload 里** |

## 七处对不上

### G1 · FSD 设备必须匿名是错的

水泥在 `mtn_testdrv.c` 里写着：命名会把 FSD 设备塞进对象命名空间，与 I/O 管理器的枚举/打开路径不一致。
**fastfat 恰恰是命名的**（fatinit.c:106-113）：

```c
RtlInitUnicodeString( &UnicodeString, L"\\Fat" );
IoCreateDevice( DriverObject, 0, &UnicodeString, FILE_DEVICE_DISK_FILE_SYSTEM, ..., &FatDiskFileSystemDeviceObject );
```

它的注释还解释了原因：**To avoid problems with filters who know this name, we must keep it.**
btrfs 的 master 设备同样命名（btrfs.c:6488）。
=> 命名是允许的、有时是必须的。水泥应改为可选命名，并说明命名影响过滤器可见性。

### G2 · 一个驱动可以有多个 FSD 设备

fastfat 同时注册两个：`\\Fat`（DISK_FILE_SYSTEM）与 `\\FatCdrom`（CD_ROM_FILE_SYSTEM），fatinit.c:404-407 两个都 IoRegisterFileSystem。
=> 水泥契约只有一个 g_fsdev，表达不了磁盘 FS + 光盘 FS 这种拆分。

### G3 · 点火不是平台硬性要求

**fastfat 全量 74k 行里 IoRegisterPlugPlayNotification 出现 0 次，IoGetDeviceObjectPointer 也是 0 次。**
它照样是系统主力 FSD。
=> 点火真正解决的是「卷早于驱动到达」这一种情形（今晚实测：驱动开机后才启动，热插一块盘才收到 MOUNT_VOLUME）。
水泥把它写成五块地基之一、必做，应降级为按需。

### G4 · 卸载/拆除时机三家三种

| | 拆除发生在 | 做什么 |
| --- | --- | --- |
| fastfat | DriverUnload | **只** ObDereferenceObject 两个设备，**不反注册** |
| btrfs | IRP_MJ_SHUTDOWN（do_shutdown, btrfs.c:5413） | 遍历 VCB 逐卷 dismount_volume，最后 IoUnregisterFileSystem（:5492） |
| 水泥 | DriverUnload | 强制先 IoUnregisterFileSystem 再删设备 |

=> 真实系统里「先逐卷 unmount、再反注册」的顺序，水泥的契约没有强制表达（mtn_fs_ops_t 只有单个 unmount）。

### G5 · IoRegisterFileSystem 之后要 ObReferenceObject(设备)

fatinit.c:404-407 注册后立刻 ObReferenceObject 两个设备，对应 FatUnload:464-465 两次 ObDereferenceObject。
水泥没有这对引用 —— 少一个引用在卸载竞态下是隐患。

### G6 · VPB 是 I/O 管理器给的，不是 FS 建的

fastfat 全量源码里 **IoCreateVpb 出现 0 次**，它从挂载 IRP 里拿：

```c
// fsctrl.c:803-805
Status = FatMountVolume( IrpContext, IrpSp->Parameters.MountVolume.Vpb, ... );
// fsctrl.c:1141
Vpb->DeviceObject = (PDEVICE_OBJECT)VolDo;
// Vpb->SerialNumber / Vpb->VolumeLabelLength 由 FS 填
```

=> 水泥契约里完全没有 VPB 概念，挂载回调签名里没有 Vpb 参数，FS 没法把卷设备挂进 VPB。这是接口层缺失，不是文档问题。

### G7 · IoVerifyVolume 不等于我们的 verify 回调

fastfat 用 4 处、ZFS-win 用 1 处 IoVerifyVolume。语义是「介质可能被换掉了，请重新确认」（可移动介质），
是平台回调进 FS 的，不是 FS 去验卷。水泥的 verify 是 FS 主动验卷，方向相反。两者都需要，水泥只做了后者。

## 水泥真正覆盖到的部分（这些是对的）

| 水泥地基 | 对照结果 |
| --- | --- |
| 回 STATUS_UNRECOGNIZED_VOLUME 放行 | fastfat 5 处、btrfs 10 处、ZFS-win 5 处 —— **全行业一致** |
| 卷设备匿名 | fastfat 的卷设备也是匿名（\\Fat 是 FSD 设备，卷设备另建）—— 这条水泥是对的 |
| MOUNTDEV 三问 | fastfat 无对应（它不建 MountMgr 链接）；btrfs 有 —— 是新 FS 要自己发布接口的税，与两家都不冲突 |
| 挂载失败回滚 | fastfat 有 OldVpb 处理；水泥有 unmount 配对 |

## 结论

「大家都没问题」这个前提**不成立**：四个成熟系统里至少三家的做法与水泥的强制形状冲突。
好消息是冲突都集中在**接口形状**（G1/G2/G5/G6），不是机制问题，改契约即可，不用重写平台层。

优先级：**G6（VPB 参数）> G5（引用配对）> G1（命名可选）> G3（点火按需）> G2（多设备）> G4（拆除语义）> G7（VerifyVolume）**。

## 下一步

1. 改 mtn_fs_ops.h：mount 回调加 PVPB Vpb；FSD 设备命名可选；支持多设备注册；点火改为按需。
2. 补 ObReferenceObject / ObDereferenceObject 配对。
3. 改完拿 fastfat 的真实挂载路径做第二次对照，再挑一个真接线跑真机。

---

## 接线验证结果（2026-11-12 深夜，真机）

改完契约后把挂载管线收进水泥，在真机上验证「MOUNT_VOLUME → probe → mount(vpb)」整条链：

```
cb=6  ign=2  fsc=7  mv=4  probe=4  pok=1  mok=1
```

| 计数 | 含义 | 说明 |
| --- | --- | --- |
| mv=4 | 水泥收到 IRP_MN_MOUNT_VOLUME | 热插一块 64 MiB 盘触发 |
| probe=4 | 水泥真的调用了 ops->probe | 每个卷都问一次 |
| pok=1 | probe 回 MTN_OK | 只有带魔数 MTNTEST1 的那个卷 |
| mok=1 | mount 回 SUCCESS，IRP 回 STATUS_SUCCESS | I/O 管理器接受了 |

**外部事实佐证**（不是自报）：热插盘的分区拿到了盘符：

```
DiskNumber : 2   PartitionNumber : 1   DriveLetter : D   Type : IFS   Size : 51200000
```

这条比任何计数器都硬：Windows 只有在 MOUNT_VOLUME 回 STATUS_SUCCESS 且
Vpb->DeviceObject 已就位时才会给盘符。也就是说：

1. probe 通过水泥给的 dev->ops->read **真的读到了磁盘**（IRP 读，不是内存里编的答案）；
2. VPB 由水泥从挂载 IRP 取出并原样递给 FS（G6 已按 fastfat 的做法落地）；
3. FS 把卷设备填进 Vpb->DeviceObject，Windows 认账。

### 这一路暴露的三个「契约说有、代码没有」

| 缺口 | 症状 | 处理 |
| --- | --- | --- |
| mount 回调从未被调用 | 水泥只声明 7 个回调，分发写在 demo 里 | 收进水泥 mtn_win_mount.c |
| mtn_core_ops 只有声明 | 链接期 undefined symbol | 在 mtn_core.c 补实现 |
| 契约无 VPB 参数 | FS 没地方把卷设备挂进 VPB | mount/unmount 增加 vpb 参数（G6） |

**教训**：这三个都不是读代码能看出来的 —— 只有真的把一条挂载路径跑起来才会暴露。
「声明存在」和「实现存在」之间是空的，这也是为什么要拿真实系统做接线测试。

### G1 / G5 落地验证（同日稍后）

把「建 FSD 设备 + 注册」收进水泥（```mtn_win_create_fs_device / mtn_win_register_fs```），
并**刻意改用命名设备** ```\\Device\\MtnDemo``` 跑一遍回归：

```
cb=6  ign=3  fsc=16  mv=13  probe=13  pok=1  mok=1
Disk 2  Partition 1  DriveLetter=D  Type=IFS
```

⇒ 命名不再被当成禁忌，注册后的 ```ObReferenceObject``` 配对也没有破坏挂载路径。

### 进度

| 缺口 | 状态 |
| --- | --- |
| G6 VPB 参数 | ✅ 已改，真机验证 |
| G5 引用配对 | ✅ 已改，真机回归通过 |
| G1 命名可选 | ✅ 已改，用命名设备跑通 |
| G3 点火按需 | 未改（fastfat 零 PnP 照样工作，水泥仍强制注册） |
| G2 多 FSD 设备 | 未改（契约仍单设备） |
| G4 拆除语义 | 未改（仍强制 DriverUnload 反注册） |
| G7 IoVerifyVolume 回调 | 未改（分发里已处理 VERIFY_VOLUME → verify 回调，但平台侧回调进 FS 的路径没有） |

---

## 真实第三方 FSD 能不能编进来（fastfat 实测，2026-11-12）

目标里「挑可行的真接线」的前置问题是：**我们的工具链（zig cc 0.16 + WDK 26100 头）能不能编别人的 FSD**。
拿微软官方 fastfat（34 个 .c，74,419 行）实测：

| 结论 | 证据 |
| --- | --- |
| **能**，只要补 4 个宏 | MSVC 的 ```try/except/finally/leave``` 是宏，clang 侧要显式定义：```-Dtry=__try -Dexcept=__except -Dfinally=__finally -Dleave=__leave``` |
| clang 支持内核 SEH | 裸 ```__try/__except``` 测试文件编译通过；加宏后 fsctrl.c 等大文件全部编过 |
| 不能带 ```INITGUID``` | 会与 ```ntddstor.h``` 的 DEFINE_GUID 重复定义冲突；去掉即可（fastfat 的 GUID 来自 ntoskrnl） |
| 33/34 编过 | 唯一需要改源码的是 allocsup.c:5084 的 lvalue cast（MSVC 允许、clang 不允许），一行可替换 |
| **1 个文件编不过** | ```create.c```（6913 行）zig 静默退出 5、零诊断；```-O0``` / ```-fno-inline``` 均无效，判断为编译器 ICE 或资源耗尽 |

所以「把 fastfat 接上水泥」目前卡在 ```create.c``` 这一个文件上，不是架构问题。
下一步换 WinBtrfs（自带 mingw 工具链，x86_64-windows-gnu 目标）试，或者找 MSVC 编 create.c 做混合构建。

### G3 落地验证：不注册 PnP 通知照样挂上（fastfat 形态）

```-DMTN_NO_IGNITE=1``` 构建：DriverEntry 里不调 ```IoRegisterPlugPlayNotification```（与 fastfat 一致），
其余完全相同。真机热插一块带魔数的 64 MiB 盘，每 2 s 读一次 IOCTL：

```
t+2s  : cb=0 ign=0 fsc=0  mv=0  probe=0 pok=0 mok=0
        ↑ 此刻热插
t+4s  : cb=0 ign=0 fsc=2  mv=1  probe=1 pok=1 mok=1   ← 2 秒内挂上
t+56s : cb=0 ign=0 fsc=15 mv=13 probe=13 pok=1 mok=1
Disk 2 Partition 1 → DriveLetter=D  Type=IFS
```

**```cb=0``` 全程为零**，卷照样挂上、照样拿到盘符。

⇒ 结论：**点火（PnP 通知）只解决「卷早于驱动到达」**。
新卷到达时的 MOUNT_VOLUME 是 I/O 管理器发的，不依赖 FSD 自己的通知。
水泥原先把它当「五块地基之一、必做」是过严 —— 现在 ```mtn_win_start_ex(drv, FALSE)``` 可以关掉。

这正好解释了两家的分歧：btrfs 注册 3 个通知（它要处理「系统里已有的 btrfs 卷」），
fastfat 一个都不注册（FAT 卷在开机早期就已就位）。

### 进度更新

| 缺口 | 状态 |
| --- | --- |
| G6 VPB 参数 | ✅ 已改，真机验证 |
| G5 引用配对 | ✅ 已改，真机回归通过 |
| G1 命名可选 | ✅ 已改，命名设备跑通 |
| G3 点火按需 | ✅ 已改，```-DMTN_NO_IGNITE``` 真机验证（cb=0 仍挂上） |
| G2 多 FSD 设备 | 未改（契约仍单设备） |
| G4 拆除语义 | 未改（仍强制 DriverUnload 反注册） |
| G7 IoVerifyVolume 平台回调 | 未改（分发已处理 VERIFY_VOLUME → verify 回调） |

### WinBtrfs 能不能编进来（同日实测）

| 结论 | 证据 |
| --- | --- |
| mingw/gnu 目标不行 | WDK 头直接 ```#error Compiler version not supported by Windows DDK```，且与 mingw 头类型冲突 |
| **msvc 目标可行** | ```-target x86_64-windows-msvc``` + WDK 26100 头，```src/btrfs.c```（DriverEntry 所在文件）零错误编过，obj 1.18 MB |
| 需要子模块 | zstd / zlib 是 git submodule，不拉下来缺 ```zstd/lib/common/xxhash.h``` |
| **31/32 编过** | 唯一失败 ```fileinfo.c``` |

```fileinfo.c``` 的失败不是语法问题，是 **SDK 版本差**：

```c
// fileinfo.c:3031 —— WinBtrfs 假设 FILE_RENAME_INFORMATION 有 Flags 成员
flags = fri->Flags;
// 而 WDK 26100 的 FILE_RENAME_INFORMATION 只有 BOOLEAN ReplaceIfExists
// （Flags 是 Win11 24H2 SDK 才有的布局）
// 另外还缺三个新常量：FILE_RENAME_POSIX_SEMANTICS / IGNORE_READONLY_ATTRIBUTE / REPLACE_IF_EXISTS
```

### 两个第三方 FSD 的阻塞点对比

| 系统 | 编译结果 | 阻塞点 | 性质 |
| --- | --- | --- | --- |
| **fastfat** | 33/34 | ```create.c```（6913 行）zig 静默退出 5、零诊断 | 编译器 ICE / 资源 |
| **WinBtrfs** | 31/32 | ```fileinfo.c``` 用了 Win11 24H2 SDK 的 FILE_RENAME_INFORMATION 布局 | **SDK 版本差** |

**两者都不是水泥契约的问题** —— 是「我们的工具链与 SDK 版本比上游旧」这件事。
这本身是个有用的结论：接第三方 FSD 的第一道墙不是接口设计，是构建环境。

下一步（下一轮）：
1. 给 ```fileinfo.c``` 打一个 4 行以内的兼容补丁（用 ReplaceIfExists 语义替代 Flags），把 WinBtrfs 编全
2. 编 zstd/zlib（CMakeLists 里有显式源文件清单）
3. 链接成 btrfs.sys，先原样跑通（基线），再把它的 DriverEntry 换成水泥

---

## ★ 里程碑：WinBtrfs 用我们的工具链编出来并在真机 RUNNING（2026-11-12 深夜）

这是第一个「第三方 FSD 在真机上跑起来」的结果。

```
SERVICE_NAME: btrfszig
        TYPE               : 2  FILE_SYSTEM_DRIVER
        STATE              : 4  RUNNING
        WIN32_EXIT_CODE    : 0  (0x0)
  uptime=1378（未重启，无蓝屏）
```

### 编出来需要的全部改动（都可复现，脚本在 cement/tools/winbtrfs/）

| # | 问题 | 解法 |
| --- | --- | --- |
| 1 | WDK 头拒绝非 MSVC 编译器 | 用 ```-target x86_64-windows-msvc```（不是 gnu） |
| 2 | MSVC 的 ```try/except/finally/leave``` 是宏 | ```-Dtry=__try -Dexcept=__except -Dfinally=__finally -Dleave=__leave``` |
| 3 | 缺 zstd/zlib | ```git submodule update --init --depth 1``` |
| 4 | ```fileinfo.c``` 用 ```FILE_RENAME/LINK_INFORMATION.Flags``` | 2 行补丁：WDK 26100 无该成员，但 24H2 布局里它就在首 4 字节（与 ReplaceIfExists 同偏移），改读 ```*(PULONG)fri``` |
| 5 | 缺 3 个 24H2 常量 | ```-DFILE_RENAME_*``` / ```-DFILE_LINK_*``` 共 8 个宏 |
| 6 | ```calc_crc32c_sw/hw```、```do_xor_*``` 在 MASM 汇编里 | GAS 版 ```crc32c-gas.S``` 用 zig 汇编出 CRC 两函数；```do_xor_*``` 用 C 循环补 |
| 7 | ```KeQuerySystemTime``` 在 22621 导入库里没有 | 用 ```KeQuerySystemTimePrecise``` 转接 |
| 8 | ```__readcr4```、```_byteswap_*``` 是 MSVC 内建 | C 补丁（```__readcr4``` 回 0 ⇒ 不走 AVX，退 SSE2，安全） |
| 9 | zstd 的 SSE 内建（```_mm_*```）clang 不内联 | zstd 自带开关 ```-DZSTD_NO_INTRINSICS```（无需改源码） |
| 10 | sanitizer 运行时缺失 | ```-fno-sanitize=all``` |

### 这一步的意义

- 证明「第三方 FSD 能进我们的工具链」——**障碍全在构建环境，不在水泥契约**
- 也说明之前「接不上第三方」的结论是错的：接得上，只是要 10 处适配
- 现在有了可加载的 btrfs.sys 基线，下一步就能把它的 DriverEntry 换成水泥调用，做**真正的第三方接线**

### 第一次真实第三方接线尝试：基线能跑，接线版崩了（2026-11-12 23:47）

把 btrfs 的 FSD 接线三处换成水泥（补丁见 ```cement/tools/winbtrfs/patch_wire.py```）：

| 位置 | 原来 | 换成 |
| --- | --- | --- |
| btrfs.c:6499 | ```IoCreateDevice(... sizeof(control_device_extension), FILE_DEVICE_SECURE_OPEN ...)``` | ```mtn_win_create_fs_device_ex(...)``` |
| btrfs.c:6603 | ```IoRegisterFileSystem(DeviceObject)``` | ```mtn_win_register_fs(DeviceObject)```（含 G5 的 ObReferenceObject） |
| btrfs.c:5502 | ```IoUnregisterFileSystem(master_devobj)``` | ```mtn_win_unregister_fs(master_devobj)``` |

| 版本 | 结果 |
| --- | --- |
| **基线**（上游原样，zig 编） | ```STATE: RUNNING```，无蓝屏，uptime 未重置 |
| **接线版**（三处换成水泥） | 加载后 guest 挂死（屏幕回到 not initialized） |

这暴露了第 8 条缺口（已在水泥侧修掉）：
**真实 FSD 的 FSD 设备需要设备扩展与 characteristics** ——
btrfs 用 ```sizeof(control_device_extension)``` + ```FILE_DEVICE_SECURE_OPEN```，
而水泥第一版把这两个参数写死成 0；那样的设备一进 btrfs 的 dispatch 就会按空扩展解引用。
现已加 ```mtn_win_create_fs_device_ex``` 透传这两个参数。

**待办（下一轮）**：崩溃是接线版引入的，用二分定位——三处补丁逐个单独回退：
① 只换设备创建 ② 只换注册 ③ 只换反注册，找出是哪一处。
最可疑的是 G5 的 ```ObReferenceObject(设备)```（基线版没有这一步）。

### 接线结论更正：不是崩溃，是我的测试错误

上一节说「接线版加载后 guest 挂死」——**这个结论是错的**，原因是测试方法：
接线版是在**基线版还加载着**的同一个 VM 里加载的，两个 btrfs 实例抢同一个设备名 ```\\Device\\btrfs```。

干净重启、只加载接线版：

```
SERVICE_NAME: btrfscem
        TYPE               : 2  FILE_SYSTEM_DRIVER
        STATE              : 4  RUNNING          ← 无崩溃
  uptime=42（未重启）
  open \\.\btrfs = OK                        ← btrfs 的控制设备在（由水泥建，带设备扩展）
  驱动类型: File System   状态: Running  状态: OK
```

**这是第一份「真实第三方 FSD 通过水泥接线跑起来」的证据。**
三处接线（设备创建 / 注册 / 反注册）都换成了水泥，其中设备创建带 ```sizeof(control_device_extension)``` 与
```FILE_DEVICE_SECURE_OPEN```（G8），注册带 ```ObReferenceObject``` 配对（G5）。

### 没做到的：真 btrfs 卷没被挂上

用 WSL 装了 btrfs-progs，造了真 btrfs 镜像（128 MiB，MBR 分区 + ```mkfs.btrfs```），热插进 VM：

```
Disk 2  Partition 1  DriveLetter=(无)  Type=Unknown   Size=133169152
Get-Volume 里没有 btrfs 卷
```

分区可见但没人认领。判断是 WinBtrfs 的**自动挂载依赖它自己的挂载管理器/注册表设置**
（它的 ```volume_notification``` 只是登记，真正挂载要走它的 MountVol 逻辑），与水泥无关。
**未验证**：给它配上 WinBtrfs 的挂载设置后能否挂上——这一条留给下一轮。

### 教训（这一轮最有价值的一条）

「接线版崩了」这个结论，差一步就把水泥判死。真实原因是**同机两个实例抢设备名**。
以后凡是「A 能跑、A+接线崩」，先确认测试环境里只有一个实例。

### ★★ 端到端跑通：真 btrfs 卷挂上并读写成功（2026-11-13 00:04）

用 WSL 的 btrfs-progs 造了真 btrfs 镜像（128 MiB，MBR 分区 **type=0x07**，```mkfs.btrfs -L MTNBTRFS```），
热插进加载了**水泥接线版 btrfs** 的 Windows 11：

```
t+44s: BTRFS=D
DriveLetter FileSystemLabel FileSystem        Size
D           MTNBTRFS        Btrfs        133169152
```

卷可用性验证（不是只看挂上）：

```
Get-ChildItem D:\        → items=1
写 D:\mtn_probe.txt      → OK，读回 "cement-wiring-test"，删除成功
btrfscem 状态            → RUNNING
```

### 这条链的完整含义

```
zig cc + WDK 26100  →  编出 WinBtrfs（60 个 obj）
        ↓
btrfs 的 FSD 设备由水泥建（mtn_win_create_fs_device_ex，带 control_device_extension）
        ↓
注册由水泥做（mtn_win_register_fs，含 ObReferenceObject 配对）
        ↓
Windows 发 MOUNT_VOLUME → btrfs 认领 → 真 btrfs 卷挂上 D:
        ↓
读写正常
```

**这是「水泥契约能承载真实第三方 FSD」的完整证据链**，不再是自报计数器。

### 顺带查清的一件事：分区类型决定有没有挂载广播

| 分区类型 | Windows 行为 | 结果 |
| --- | --- | --- |
| ```0x83```（Linux） | 不建卷设备 ⇒ 没有 MOUNT_VOLUME 广播 | btrfs 永远等不到，分区显示 Type=Unknown |
| ```0x07```（NTFS/IFS） | 建卷设备 ⇒ 发广播 | btrfs 认领并挂上 |
| 整盘 btrfs（无分区表） | 无卷设备 | 同样挂不上 |

这条对 StFS 直接有用：**自定义分区类型的卷，必须自己发布 GUID_DEVINTERFACE_VOLUME**
（水泥的「接口发布」那块地基就是干这个的），否则 Windows 不会替你打开它。

### wire5 证据（水泥接管 MOUNT_VOLUME）

```
t+54s: disks=0,1,2 BTRFS=D
D  MTNBTRFS  Btrfs  133169152
write OK readback=wire5-cement
```

这条链现在是完整的：

```
水泥建 FSD 设备（G8 扩展+characteristics）
  → 水泥注册（G5 ObReferenceObject）
  → Windows 发 MOUNT_VOLUME
  → **水泥分派**（mount_irp：不再单独 probe，IRP 由水泥完成）
  → btrfs 的 mount_vol 认领并建卷
  → 真 btrfs 卷挂上 D:，读写正常
```

中间踩的两个坑都已写进契约注释：
1. **IRP 完成权**：btrfs 的 mount_vol 不完成 IRP，靠外层完成。水泥按「FSD 完成」写 ⇒ 非本 FS 的卷没人完成 ⇒ 整机挂死。
2. **不要重复 probe**：实现 mount_irp 时不再单独调 probe（FS 的 mount 内部自带认卷），否则卷拿到盘符但 FileSystem 为空、Size=0。
