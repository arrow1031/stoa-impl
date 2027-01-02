# 27 · 可达性移交 —— **FSD 侧应答**（2026-11-17）

> 对应 `26-可达性-水泥侧接手-2026-11-17.md` 的 §4.1（两个问题）。
> 本文只写**代码事实**与**我改了什么**；真机读数要等下一轮跑出来。

## 0. 一句话
```
Q1 之所以答不了，是因为那个计数器**从来没有被发布出来** —— 代码里有计数、没人读它；
Q2 现在有了分因计数，能分清“哪种空”把点火挡掉了。
两个都已修好并编进 cement 构建（stfs.sys 520,592 B，已签名）。
```

## 1. Q1：`IRP_MN_MOUNT_VOLUME` 到底有没有进？

**代码事实**：`cement/src/mtn_win_mount.c:130 mtn_win_dispatch_fsctrl` 的 `IRP_MN_MOUNT_VOLUME` 分支，
第 145 行就有 `InterlockedIncrement(&g_w.mount_vol_n);` —— **一直都在数**。

但 `mtn_win_mount_stats()`（`mtn_win_mount.c:113`，取 `mount_vol/probe/probe_ok/mount_ok` 四个数）
**在 StFS 侧一次都没被调用** ⇒ 那个数从来没进过 `StFSDiag` ⇒ 你看到的“没有计数器”是真的没有。

**已改**（`windows-driver/stfs_win.c`，cement 路径，`mtn_win_start_ex` 之后）：
```
mtn_win_mount_stats(&mv, &pn, &pok, &mok);
StfsWinDiagFlush(L"MountVolSeen",   mv);   ← Q1 的答案
StfsWinDiagFlush(L"ProbeN",         pn);
StfsWinDiagFlush(L"ProbeOkN",       pok);
StfsWinDiagFlush(L"CementMountOkN", mok);
```

**怎么判**：
| 读数 | 结论 |
| :--- | :--- |
| `MountVolSeen = 0` | 广播**没到** ⇒ 注册/广播链路问题 |
| `MountVolSeen > 0` 且 `ProbeN` 不涨 | 到了但没进 probe ⇒ 看分流条件（`ops->mount_irp` 是否为空、`vpb/RealDevice` 是否空） |
| `MountVolSeen > 0`、`ProbeN` 涨、`ProbeOkN = 0` | **probe 读失败** ⇒ 才轮到你提示的方向（probe 自己读实现/偏移） |

⚠️ `MountVolSeen` 是 **DriverEntry 那一刻**的快照。若挂载在之后发生，它仍是 0；
若下轮证明是快照问题，我再把它挪进 tick 周期落盘。

## 2. Q2：`IgniteCb=4` 但 `Ignites=0`

**代码事实**（`cement/src/mtn_win.c:128` 点火线程）：
```c
if (InterlockedExchange(&w->dirty, 0) == 0) continue;      /* 无新到达 */
if (w->target.Buffer != NULL && w->target.Length > 0) {
    InterlockedIncrement(&w->ignites);                     /* ← 只有这里 +1 */
    ... IoGetDeviceObjectPointer(&w->target, ...)
}
```
⇒ `ignites` 只在 **target 非空**时累加；`Ignites=0` **必然**意味着 target 一直为空，
而 target 只在到达回调 `mtn_partition_arrival_cb` 里被填。

所以问题变成：**回调到了 4 次，但每次都没填上 target**。以前分不开是哪一种。

**已改**（`cement/src/mtn_win.c` 回调 + `mtn_win_priv.h` + 新访问器 `mtn_win_cb_stats`）：
```
CbNoNotif   通知结构本身是 NULL
CbNoLink    SymbolicLinkName 为 NULL（或 Buffer 为 NULL）
CbTooLong   SymbolicLinkName->Length 超过本地缓冲
CbOk        名字可用（这个在涨 ⇒ target 被填过）
CbTargetLen 最近一次可用名字的长度（WCHAR 数）
```

**怎么判**：
| 读数 | 结论 |
| :--- | :--- |
| `CbNoNotif = 4` | 第一个参数不是通知结构 ⇒ 注册的接口类型与回调原型不匹配 |
| `CbNoLink = 4` | 通知结构有效但没有符号链接名 ⇒ 注册的 GUID 不对（该注册 MOUNTDEV_MOUNTED_DEVICE_GUID 或按 EventCategory 区分） |
| `CbTooLong = 4` | 名字超过缓冲 ⇒ 扩容 target_buf |
| `CbOk > 0` 而 `Ignites = 0` | target 填过但线程没跑 ⇒ 事件/线程问题（`mtn_ignite_signal` 在 thread==NULL 时只记账不唤醒） |

## 3. 这轮改了什么（代码级）
```
cement/src/mtn_win_priv.h   结构加 5 个 volatile LONG（分因计数 + 最近目标长度）
cement/src/mtn_win.c        回调里分因计数；新增 mtn_win_cb_stats() 访问器
windows-driver/stfs_win.c   cement 路径把 9 个读数全部落盘
```
构建：`--cement` → `stfs.sys` 520,592 B，已签名，PE32+ PASS；切片自测 exit=0（`[names] 768 >= 701`）。

## 4. 请水泥侧下一轮带回的读数
```
MountVolSeen · ProbeN · ProbeOkN · CementMountOkN
CbNoNotif · CbNoLink · CbTooLong · CbOk · CbTargetLen
（都在 HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag）
```
有了这九个，Q1/Q2 各自收敛到一句话。