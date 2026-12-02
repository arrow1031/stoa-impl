# 水泥 · 第三方成熟驱动对照报告

> **目的**：用真实存在的成熟 FSD（btrfs / dokan / fastfat / winfsp）当基准，
> 逐条核对水泥的设计。**不是"我们觉得对"，是"别人成熟实现怎么做"**。
>
> 证据来源：`.tools/research-fsvol/`（本机已有的第三方源码）：
> `btrfs.c`（214 KB）、`btrfs-volume.c`（43 KB）、`btrfs-pnp.c`、
> `dokan-sys-volume.c`、`dokan-sys-mountmgr.c`、`ext2fsd-MountPoints.cpp`、
> `winfsp-ku-mountmgr.c`、`fastfat-fsctrl.c`（222 KB）。
>
> 对照时间：2026-11-11。

---

## 一、结论摘要

| # | 事项 | 水泥 | btrfs | 判定 |
| --- | --- | --- | --- | --- |
| ① | **点火：监听哪些接口** | 只 `GUID_DEVINTERFACE_PARTITION` | **三个**：DISK / VOLUME / HIDDEN_VOLUME | ❌ **水泥漏了两条** |
| ① | **点火：注册时机** | 第一次挂载成功之后 | DriverEntry 立即注册（INCLUDE_EXISTING） | ❌ **水泥是循环的** |
| ① | **点火：重活归属** | 回调 → work item | 回调 → **系统线程**（`mountmgr_thread`） | ✅ 方向一致 |
| ② | **三问** | MOUNTDEV 三问 + 长度协商 | `btrfs-volume.c` 7 处 `IOCTL_MOUNTDEV` | ✅ 一致 |
| ③ | **验卷** | `IRP_MN_VERIFY_VOLUME` 真验 + 与 LOAD_FS 拆开 | btrfs/dokan 都处理该 minor | ✅ 一致 |
| ④ | **接口发布** | `IoRegisterDeviceInterface(Pdo, GUID_DEVINTERFACE_VOLUME)` + `SetState(TRUE)` | **完全相同**（`btrfs-volume.c`） | ✅ 一致 |
| ⑤ | **拆除配对** | 顺序照抄 PnP REMOVE | btrfs 有完整 PnP 处理 | ✅ 方向一致 |

**⇒ 五件里三件完全对上，两件（都属①点火）是水泥的真缺口。**

---

## 二、缺口一：只监听一个接口

### btrfs 的做法（`btrfs.c:6569-6580`）

```c
IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
    PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
    (PVOID)&GUID_DEVINTERFACE_VOLUME,        DriverObject, volume_notification, NULL, &notification_entry2);

IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
    PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
    (PVOID)&GUID_DEVINTERFACE_HIDDEN_VOLUME, DriverObject, volume_notification, NULL, &notification_entry3);

IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
    PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
    (PVOID)&GUID_DEVINTERFACE_DISK,          DriverObject, pnp_notification,    DriverObject, &notification_entry);
```

### 为什么水泥漏了就是致命

```
自定义分区类型（0x7F）⇒ volmgr 不建卷 devnode ⇒ **没有 GUID_DEVINTERFACE_VOLUME**
⇒ 只有 GUID_DEVINTERFACE_DISK（盘上线）这一条路会到
⇒ 水泥只监听 PARTITION ⇒ **这条路径可能压根不触发**
```

**⇒ 这解释了 2026-11-11 那个观测：全新系统上裸 StFS 分区收不到 MOUNT_VOLUME。**

---

## 三、缺口二：注册时机是循环的

### 水泥原设计

```
第一次挂载成功之后 → 注册分区到达通知
```

### 为什么循环

```
全新系统：没有挂载 ⇒ 不注册 ⇒ 不点火 ⇒ 永远不会挂载
```

### btrfs 的解法（`btrfs.c:6560-6594`）

```c
finished_probing = true;
KeInitializeEvent(&mountmgr_thread_event, NotificationEvent, false);
Status = PsCreateSystemThread(&mountmgr_thread_handle, 0, &system_thread_attributes,
                              NULL, NULL, mountmgr_thread, NULL);   /* ← 重活交给线程 */
if (!NT_SUCCESS(Status)) WARN("PsCreateSystemThread returned %08lx\n", Status);

IoRegisterFileSystem(DeviceObject);
check_system_root();
return STATUS_SUCCESS;
```

**⇒ 模式是：DriverEntry 注册 + 起系统线程；回调只做轻量登记，重活在线程里。**

---

## 四、今晚那次崩机的教训被读错了

| | 内容 |
| --- | --- |
| **崩机现象** | 首版把 `IoRegisterPlugPlayNotification` 放 DriverEntry，客机开机即崩（3 次复现） |
| **当时的结论** | 「注册挪到第一次挂载成功之后」 |
| **为什么错** | 那是循环的（见 §三），而且它只消除了症状 |
| **真因** | 回调里做了重活（`IoGetDeviceObjectPointer` 发 IRP + 写注册表 `Zw*`）在开机早期 |
| **正解** | 注册留在 DriverEntry，**回调只登记，重活放系统线程**（btrfs 的做法） |

**⇒ 这是「改了症状、没改根因」的典型；而第三方成熟驱动正好给出正解。**

---

## 五、对上的三件（可以放心）

### ② 三问

```
btrfs-volume.c: 7 处 IOCTL_MOUNTDEV
水泥: MOUNTDEV_QUERY_DEVICE_NAME / QUERY_UNIQUE_ID / LINK_CREATED + 长度协商
⇒ 一致
```

### ③ 验卷

```
btrfs / dokan 都处理 IRP_MN_VERIFY_VOLUME
水泥: 真验（读介质验身份）+ 与 IRP_MN_LOAD_FILE_SYSTEM 严格拆开
⇒ 一致，且水泥更细（三层保护：重试一次 / 瞬态不卸 / 只有确定性失败才 FAIL）
```

### ④ 接口发布

```
btrfs-volume.c:
  IoRegisterDeviceInterface(PhysicalDeviceObject, &GUID_DEVINTERFACE_VOLUME, NULL, &vde->bus_name);
  IoSetDeviceInterfaceState(&vde->vde->bus_name, true);
水泥: 完全相同
⇒ 一致
```

---

## 六、要改的（按优先级）

```
P0  注册三个接口（DISK / VOLUME / HIDDEN_VOLUME），全部 INCLUDE_EXISTING
P0  注册时机回到 DriverEntry；重活移到系统线程（不是 work item —— 线程能阻塞、能做多步）
P1  回调只做：InterlockedIncrement + 置事件；绝不发 IRP、不写注册表
P1  保留 InitDone 门：线程启动完成前，回调直接返回
```

---

## 七、未核实

```
U1  btrfs 的 volume_notification / pnp_notification 函数体不在本机样本里
    （声明在 btrfs_drv.h:1280/1287，实现未随样本提供）
    ⇒ 「回调只做轻量登记」是根据 mountmgr_thread 的存在与首次崩机反推的，
       未逐行核实回调体
U2  dokan / winfsp 是用户态框架（dokan2.dll / winfsp dll），其内核侧做法未逐行核对
U3  ext2fsd 样本只有 MountPoints.cpp 与 FAQ，未覆盖其 PnP 面
```
