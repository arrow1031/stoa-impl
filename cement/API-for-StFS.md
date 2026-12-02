# 水泥 API 答复（给 StFS 侧）

> 回答三件事：接入形式、多卷、flush/barrier。另附两条你会关心的（残留量宽度、IRP 完成权）。
> 全部结论都对着代码核过，给了文件:行号；**没实现的地方我直说没实现**。
> 更新：2026-11-13

---

## (a) 接入形式：按设备路径？按分区？

**都不是。目前只有一种接入方式：注册成驱动，卷由平台推过来。**

```c
// cement/include/mtn_fs_ops.h:147
mtn_status_t mtn_register(void *driver_object, const mtn_fs_ops_t *ops);
```

流程是：你的驱动 DriverEntry 里 `mtn_register(DriverObject, &ops)` 交出 7+1 个回调，
之后**卷不是你去要的，是 Windows 推给你的**：

```
IRP_MN_MOUNT_VOLUME  →  水泥按 MountVolume.DeviceObject 造一个 mtn_device_t
                     →  调你的 mount_irp（或 probe → mount）
                     →  你回 MTN_OK / MTN_NO
```

给到你的 `mtn_device_t` 里只有四样东西（`include/mtn_fs_ops.h:70-75`）：

| 字段 | 含义 |
| --- | --- |
| `ops` | read / write / sectors / sector_size |
| `plat` | 平台私有句柄（Windows 侧就是那个卷的 PDEVICE_OBJECT） |
| `sectors` | 缓存的总扇区数 |
| `sector_size` | 扇区大小 |

> **2026-11-13 打磨时的补充（你们要知道的一条）**：
> 水泥的 **MOUNTDEV 三问**（`IOCTL_MOUNTDEV_QUERY_DEVICE_NAME` / `QUERY_UNIQUE_ID` / `LINK_CREATED`）
> 实现是有的，但**默认没接到分派上**（打磨前它是彻底的死代码）。
> 要用 MountMgr 命名（自定义分区类型必须自己发布接口时），编译时加 `-DMTN_ENABLE_MOUNTDEV`。
> 默认关的理由：一旦回答 `QUERY_DEVICE_NAME`，MountMgr 就可能替我们建 `\??\Volume{GUID}` 链接，
> 那会改变「谁给卷起名」的外部表现。**要不要默认打开，你定。**

**没有「按路径 / 按分区号 / 按 LBA 挂载」的 API。** 这有两条后果：

1. 内核态没有「挂某个镜像文件」的入口 —— 那是 filter driver 的活，不在水泥范围。
2. 你想指定「挂第 3 号分区的第 2048 扇区开始的卷」，现在做不到。
   StFS 用户态 demo 里那个 `cement_demo.exe <image> <lba>` 走的是 **StFS 库自己的路径**，
   不是水泥 —— 这点容易混，特意点出来。

### 已补：主动接入 API（2026-11-13，按维护者要求「会做总比以后需要强」）

```c
// src/mtn_win_priv.h
NTSTATUS mtn_win_attach_volume(PDEVICE_OBJECT volume_device, void **out_ctx);
NTSTATUS mtn_win_attach_volume_by_name(PCUNICODE_STRING device_name, void **out_ctx);
NTSTATUS mtn_win_detach_volume(void *ctx);
```

语义：立刻跑 probe → mount（**vpb = NULL**）→ 登记进多卷槽表；detach 时先摘槽再调 unmount。

**真机验证过**（按名字接，三个卷里只有一个是我们认的）：

```
attach \??\Volume{52cb...} -> FAILED err=1005   （C: NTFS，probe 说不是我的，正确拒绝）
attach \??\Volume{735d...} -> FAILED err=1005   （ESP FAT32，同上）
attach \??\Volume{9f39...} -> OK ctx=0xFFFFE402EFF1FE10
after attach:  mok=3 vol_live=1
detach                     -> OK
after detach:  mok=3 vol_live=0
```

两条硬限制（写在头文件里，免得误用）：

1. **只对实现了 `mount` 的 FSD 有效** —— `mount_irp` 必须有 IRP，脱离 IRP 用不了；
   对 mount_irp-only 的 FSD 返回 `STATUS_NOT_SUPPORTED`，不假装成功。
2. **没有 VPB**：mount 拿到的 vpb 是 NULL，FS 必须能容忍。

另外：按名字接入时水泥持有 `IoGetDeviceObjectPointer` 给的 FILE_OBJECT 引用，
detach / unmount_all 时成对 `ObDereferenceObject`，不会把设备拆在半路。

---

## (b) 同一驱动挂两个卷？

> **2026-11-13 更新：已实现。** 单槽 `g_w.vol_ctx` 换成了 16 槽表（`MTN_MAX_VOLUMES`），
> 按**卷设备**做键（挂载成功那一刻设备唯一，且不用再读一次介质拿 uuid）。
> 同时补上了**从来没被调用过的 `ops->unmount`**，以及卸载驱动时的 `mtn_win_unmount_all()`。
> 残留量里的 `vol_left` 之前恒为 0（那条判据等于没测），现在由平台层实时上报活卷数。
>
> 真机验证：attach 一个卷 `vol_live 0→1`，detach 后 `1→0`。
> **两卷同时**还没在真机上摆出来（这台 VM 的 USB 第二个盘枚举不稳定），
> 槽表逻辑是 N 份的，但「同时挂两个」这一步标为**未验证**，不吹。

下面是改之前的说明，保留作为背景：

**契约形状支持，平台层原先只记一个。** 这个区别很重要：

| 层 | 状态 |
| --- | --- |
| 契约 | ✅ 支持 —— `mount(dev, vpb, out_ctx)` 每次挂载返回一个 ctx，天然可以 N 份 |
| 平台层 | ❌ 单卷 —— `g_w.vol_ctx`（`src/mtn_win_priv.h:50`）只有一个槽，`g_w.vol` 也只有一个卷设备 |

代码里是**显式声明**的，不是随手写死：

```c
// src/mtn_core.c:12-16
 * 一、注册表（单卷模型显式声明 —— 见 CEMENT-FLOW.md §五）
 * ⚠️ 单卷模型是**显式声明**，不是随手写死：
 *    将来要多卷必须换成「按 uuid 索引的注册表」，并在 IoCreateDevice 之前拿到 uuid。
```

所以现在的真实行为：**第二个卷挂上来时，`g_w.vol_ctx` 被覆盖**，第一个卷的 unmount 会拿到错的 ctx。
对「一次只挂一个卷」的用法没问题，对「同一驱动两个卷」是**会出错**的。

**要多卷，改三处**：
1. `g_w.vol_ctx` → 按 uuid 索引的小表（挂载时 unique_id 已在手上）
2. `unmount` 的 ctx 路由改成查表
3. `g_w.vol` 单卷设备 → 每卷一个（或复用同一设备 + 按 uuid 分派）

工作量不大，但**会动契约语义**（unmount 要能定位到是哪一卷），所以想先跟你确认要不要现在做。

---

## (c) 能不能指定 / 控制 flush / barrier？

**不能。水泥里根本没有 flush 这个概念。**

```c
// include/mtn_fs_ops.h:59-66 —— device ops 只有四个
typedef struct mtn_device_ops {
    mtn_status_t (*read )(...);
    mtn_status_t (*write)(...);   /* 且未实现：src/mtn_win_mount.c:77-83 直接回 MTN_FAIL */
    uint64_t     (*sectors)(...);
    uint32_t     (*sector_size)(...);
} mtn_device_ops_t;
```

两条要分清：

1. **水泥的设备通道是「元数据只读通道」** —— 给 probe / verify 读超级块用的。写都没实现（如实回 FAIL，不假装成功）。
2. **真实 FSD 的 flush 走 IRP_MJ_FLUSH_BUFFERS**，由 FSD 自己处理。水泥**不拦**这个 major（全仓 grep `FLUSH_BUFFERS` 零命中）。

所以你的 **FlushCount 判据要看屏障，只能在你自己的 FSD 里数**：

```c
case IRP_MJ_FLUSH_BUFFERS:
    InterlockedIncrement(&g_flush_count);
    ... 真正下发屏障 ...
    break;
```

**如果希望水泥也提供 flush 语义**（比如统一的屏障计数、或让水泥代你下发），
需要给 `mtn_device_ops_t` 加 `flush`，并明确「谁的 flush 才算数」。
这条我建议**先别加** —— 屏障语义跟具体 FS 的写路径强绑定，水泥代做容易变成第二套语义。

---

## 附一：宽度审计（root_left）—— 已修，谢谢

你说得对。`mtn_residual_t` 里 `root_left` 是地址语义、`relkey_left` 是句柄语义，
x64 上都是 8 字节，用 `uint32_t` 会被截断；B7 把地址域放宽到 u64 之后，16 TiB 以上（4 KiB 簇）必撞。

**六个字段已统一加宽到 `uint64_t`**（`include/mtn_fs_ops.h:149-166`），
计数量级永远到不了 2^32，加宽只消除截断、不损失信息。

⚠️ 这是**契约宽度变更**：消费方要用同一份头重新编译（这个结构体没有版本字段）。
单元测试与 StFS demo 都已重建通过：

```
RESULT: PASS (fail=0, reads=5)
residual           vol=0 prov=0 relkey=0 root=0 pool=0 child=0
```

这条**不用你改**，水泥这边改完了。

---

## 附二：IRP 完成权（你实现 mount 时一定会踩）

接 WinBtrfs 时踩到一个坑，写给你，省得你再踩一遍：

**真实 FSD 的 mount 函数通常不完成 IRP** —— btrfs 的 `mount_vol` 无论成功失败都只 `return Status`，
由外层 `drv_file_system_control` 在尾部统一 `IoCompleteRequest`。

水泥第一版按「FSD 负责完成」写，结果**非本 FS 的卷 early-return 时 IRP 永远没人完成 ⇒ 整机挂死**
（不是蓝屏，是挂死，屏幕停在初始化前，非常难查）。

**现在的规则（已写进契约注释）**：

| 情况 | 谁完成 IRP |
| --- | --- |
| 实现 `mount_irp` | **水泥**完成；你只返回 MTN_OK / MTN_NO，**不要**自己 IoCompleteRequest |
| 实现 `mount`（非 IRP 驱动） | 水泥完成 |

另外：实现了 `mount_irp` 就**不再单独调 probe** —— 因为真实 FSD 的 mount 内部自带认卷
（btrfs 的 mount_vol 第一件事就是 is_btrfs_volume）。对同一个卷连探两次会踩状态，
实测症状是「卷拿到盘符但 FileSystem 为空、Size=0」。

---

## 给 StFS 的接入清单

你要实现的就是这些（`include/mtn_fs_ops.h` 的 `mtn_fs_ops_t`）：

| # | 回调 | 你要做什么 | 注意 |
| --- | --- | --- | --- |
| 1 | `probe` | 读介质验签名 | 用 `dev->ops->read`；瞬态错原样回 MTN_NOT_NOW，别吞成 MTN_NO |
| 2 | `unique_id` | 16 字节、跨挂载稳定 | 用磁盘 uuid，别用分区号/时间戳 |
| 3 | `device_name` | MountMgr 建链接的目标 | 水泥已建好卷设备，回它的名字 |
| 4 | `suggested_link` | 由 id 派生 | 水泥会校验一致性 |
| 5 | `verify` | 介质还在吗 | MTN_FAIL=卸卷，MTN_NOT_NOW=别卸 |
| 6 | `mount_irp` 或 `mount` | 挂载 | **二选一**；IRP 驱动的选前者，别自己完成 IRP |
| 7 | `unmount` | 卸载 | 单卷模型下 ctx 只有一个槽（见 (b)） |

---

## 当前验证状态（别把没验的当验过）

| 项 | 状态 | 证据 |
| --- | --- | --- |
| 水泥建 FSD 设备 + 注册（G1/G5/G8） | ✅ 真机验过 | WinBtrfs 经水泥接线 → 真 btrfs 卷挂上 D:，写入读回一致 |
| 水泥分派 MOUNT_VOLUME（mount_irp） | ✅ **真机验过（2026-11-13 02:29）** | 水泥接管分派 → 真 btrfs 卷挂上 D:（FileSystem=Btrfs）→ 写 w5.txt 读回一致 |
| 多卷 | ❌ 未实现 | 单卷显式声明 |
| flush / barrier | ❌ 无此概念 | device ops 只有四个函数 |
| 残留量宽度 | ✅ 已修 | 六字段 u64，单测与 demo 重建通过 |

有异议或要我先做哪一条，直接说 —— 我按你的优先级来。
