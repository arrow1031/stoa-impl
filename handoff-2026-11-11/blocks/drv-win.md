# drv-win · 驱动-Win 块报告（`windows-driver/` + `A0-Windows集成层/`）

> 作者：队友 `drv-win`（task-5）｜工作树 `F:/Workspace/nxfs-impl-wt-rename`｜分支 `dev/onsite-112`
> 写入域：`windows-driver/`、`A0-Windows集成层/`、本文件。**不碰 `cement/`**（旧流在推）、不碰 `fs-api-design/`（Lead 的 API 仓）。
> 口径：CEMENT-FLOW 第 6 条 —— 全量整库，不做延后/排除；唯一例外 = SSD 混合加速（NAND/SLC 缓存）禁止；SSD 本体与 discard/TRIM 在范围内。
> 铁律：驱动只做**翻译 + 五件平台税**，零库逻辑；结论必须带 `文件:行号`；不确定写「未验证」。
> 状态：**第一轮（①–⑤）2026-11-11 21:2x 落盘；第二轮 7 条已改、1 条按 Lead 裁定暂缓、1 条判定不改**（进度与判据见 §6）。
> ⚠️ **本轮 `*.c` 改动未经编译器**（沙箱禁止子进程建目录 ⇒ zig 无法运行），编译判据须由 Lead 执行，命令见 §6.3。

---

## 0. 基线、行号漂移、范围

| 文件 | 行数 | 性质 |
| --- | --: | :--- |
| `windows-driver/stfs_win.c` | 10825 | 唯一驱动源（单体：FSD + PDO/provider + MountMgr 发布 + 诊断 D39 + 自造同步 IRP） |
| `windows-driver/stfs_names.h` | 14 | 设备名/镜像名/符号名 |
| `windows-driver/drvbuild.py` | 436 | zig + WDK 构建；共享库以 `ar` 归档后链接（`:186-236`），`stfs_win.c` 单独编译（`:336-340`） |
| `A0-Windows集成层/path_win.c` | 302 | 保留名 + WTF-8 编解码 + 分隔符替换 |
| `A0-Windows集成层/semantics.c` | 104 | 打开/共享/属性位映射 |
| `A0-Windows集成层/adapter.c` | 79 | 枚举/刷盘/大小写能力协商（核心操作表由调用方注入） |
| `A0-Windows集成层/ipc_client.c` | 111 | 05 装配面取表 + 填操作表 |
| `A0-Windows集成层/stfs_winmap.h` | 265 | A0 公开头（12 个公开符号） |

**行号漂移（实测值优先于旧文）**：`caps = 0u` = `stfs_win.c:2967`、`discard_sectors = NULL` = `:2969`；
T19-CORRECTION §1.2 记的 `2898/2900` 已漂移 **+69 行**。`mctx.storage.host` 三行 = `:3153-3155`（AUDIT-WIRING:30 记的 `3027-3029` 同漂移）。

**范围外但同属 Windows 交付面**（本报告只点名，不动）：`windows-format/uStfs.c`（格式化引擎 provider，`:33` unity-include `tools/d0_mkfs.c`，**无复制**）；`cement/`（旧流）。

---

## 0z. 本块最该记住的一条纪律（Lead 2026-11-11 要求写在显眼处）

> ### **先读实现再下结论 —— 别凭印象判「不可替换」。**

本轮实证（我自己踩的）：我一开始判定 `dir_create`/`dir_enum`/`dir_remove`/`dir_rename` **不能搬进公开 ABI 表**，
理由是"驱动会把 `d->vol` 当 parent 传进去，而 `ea_dir_*` 适配器用 `stfs_meta_slot_of(parent)` 恢复卷，卷句柄不是槽 ⇒ 会失败"。
**这个推理每一步看起来都对，但结论是错的** —— 读了 `05-API装配层/assembly.c:196/220/240/262` 才发现：
`ea_dir_*` 的**第一件事**就是 `if (stfs_meta_ctx_of(parent) != NULL) ⇒ 父句柄即根目录`，两种形态都覆盖。
⇒ 差一点就把 4 个**本来可以搬**的成员判成"必须等 API 改"，把可做的工作推给下一轮。

**同一天的第二例**（lib-40 的补丁）：补丁说「`.alloc_walk = stfs_meta_alloc_walk` 一行别名即可」，
我读了 `stfs.h:2212-2214` 与 `meta.h:1736-1740` 才发现**两者签名不同**（API 是 opts/result 数组形态、40 是回调形态），
且 `05/assembly.c` 根本没有 `.alloc_walk` 初始化器（表里是 NULL）⇒ 照抄就会**每次挂载都失败**。

**可执行的形式**（不是口号）：
1. 判"能不能替换"之前，**打开被替换方的实现**（不是只看声明、不是只看文档）；
2. 判据要写成"两侧行为逐字相同"的具体条款（哪个字段、哪个分支），写不出来就说明还没读够；
3. 结论里带 `文件:行号` + 时刻 —— 行号会漂，符号名不会。

---

## ① 唯一权威面清单（逐入口 + 行号）

判据：**Windows 能打到本驱动的每一条路** + **本驱动打到库的每一个符号**。前者是"产品面"，后者是"依赖面"。

### 1.1 产品面 A：FSD 卷设备（`\Device\StfsVol`，单卷模型见 `:4122-4135`）

> **行号口径**：本表按 **2026-11-11 21:5x（第二轮+收口第一段+alloc-truth 之后）** 的工作树取，
> 每个数字都用"锚点字符串 → 行号"实测过（不是按偏移推算）。`stfs_win.c` 现 11220 行。
> **第二轮之前的旧行号一律不可再用**（整体 +395 行）；`AUDIT-WIRING`/`T19-CORRECTION` 引的旧值同理。

分派总入口：`StfsWinDispatch` `:10797` → `StfsWinDispatchImpl` `:10754`。
生命周期闸：`IoAcquireRemoveLock` `:10839`、`state>=2 ⇒ LateClose` `:10845`；**电源 IRP 在闸之前**（`:10838`）。

| # | IRP/入口 | 处理函数 | 行号 | 落到库的哪个面 |
| --: | :--- | :--- | :--- | :--- |
| 1 | `IRP_MJ_CREATE` | `StfsWinCreate` → `StfsWinCreateLeaf` / `StfsWinCreateBody` | `:8977` / `:8322` / `:8544` | `stfs_meta_path_resolve` `:4064`、**`d->api->file_open`** `:8369`/`:8502`、`stfs_meta_dir_create` `:8373` |
| 2 | `IRP_MJ_CLEANUP` | `StfsWinCleanup` | `:9013` | `stfs_meta_dir_remove_subject` `:9043` |
| 3 | `IRP_MJ_CLOSE` | `StfsWinClose` | `:9053` | `stfs_meta_slot_free`（多处，见 §A.1） |
| 4 | `IRP_MJ_READ` | `StfsWinRead` | `:9196` | `stfs_meta_file_read` `:9264` |
| 5 | `IRP_MJ_WRITE` | `StfsWinWrite` | `:9272` | `stfs_meta_file_write` `:9362` |
| 6 | `IRP_MJ_QUERY_INFORMATION` | `StfsWinQueryInfo` → `…Impl` | `:9648` → `:9419` | `stfs_meta_file_get_attr` `:9144`（经 `StfsWinGetAttr`） |
| 7 | `IRP_MJ_SET_INFORMATION` | `StfsWinSetInfo` | `:9674`（到达记账 `:10772` 一带） | `file_truncate` `:9729`、`file_set_attr` `:9771`、`dir_rename` `:9970` |
| 8 | `IRP_MJ_DIRECTORY_CONTROL` | `StfsWinDirControl` / `StfsWinDirRowFill` | `:10150` / `:10080` | `stfs_meta_dir_enum` `:10310`（查找走 `:3882`） |
| 8b | └ `IRP_MN_NOTIFY_CHANGE_DIRECTORY` | **如实拒绝** | `:10189` | —（`STATUS_NOT_SUPPORTED`） |
| 9 | `IRP_MJ_QUERY_VOLUME_INFORMATION` | `StfsWinQueryVolInfo` → `…Impl` | `:10506` → `:10400` | `d->info`（`volume_open` 出参） |
| 10 | `IRP_MJ_FLUSH_BUFFERS` / `IRP_MJ_SHUTDOWN` | `StfsWinFlush` | `:9069` | `stfs_meta_volume_flush` `:9104` |
| 11 | `IRP_MJ_FILE_SYSTEM_CONTROL` | `StfsWinFsControl` | `:7488` | — |
| 11a | └ `IRP_MN_MOUNT_VOLUME` | 参数门 `:7568`；child-skip `:7583`；DUP 闸 `:7628`；**ID-EARLY OEM4 预读** `:7674`；建卷 `StfsWinOpenVolume` `:7838` | `:7531` | `StfsWinOpenVolume` `:3091` |
| 11b | └ `IRP_MN_LOAD_FILE_SYSTEM` | 只计数，恒 SUCCESS | `:7994` | — |
| 11c | └ `IRP_MN_VERIFY_VOLUME` | 真验卷（读扇区 0 判 OEM4，重试 1 次 100 ms） | `:8002`（块 `:7990-8072`） | —（**不经库**，见 §2.4 / D-39） |
| 11d | └ `IRP_MN_USER_FS_REQUEST` | `IS_VOLUME_DIRTY` `:8085`；`MARK_VOLUME_DIRTY` `:8103`；`IS_VOLUME_MOUNTED` `:8108`；`LOCK/UNLOCK/DISMOUNT` `:8113` | `:8083` | `info.vol_attrs` |
| 12 | `IRP_MJ_DEVICE_CONTROL` | `StfsWinVolIoctl` | `:7364` | — |
| 12a | └ `STFS_CTL_RELEASE_VOLUME` | 清 `VPB_MOUNTED` | `:7384`（码定义 `:1828`） | — |
| 12b | └ `STFS_IOCTL_WAKE_RELEASE` | 唤醒 release worker | `:7408`（码定义 `:2058`） | — |
| 12c | └ `IOCTL_MOUNTDEV_QUERY_DEVICE_NAME` | | `:7416` | |
| 12d | └ `IOCTL_MOUNTDEV_QUERY_UNIQUE_ID` | `"STFSVOL1"`+`uuid[16]` | `:7435` | `info.uuid` |
| 12e | └ `LINK_CREATED/DELETED` | 只记录 | `:7456` | — |
| 12f | └ `QUERY_STABLE_GUID` | `uuid` 直用 | `:7461` | — |
| 12g | └ `QUERY_INTERFACE_NAME` | 如实 `NOT_SUPPORTED` | `:7475` | — |
| 12h | └ `MOUNTMGR_VOLUME_MOUNT_POINT_CREATED/DELETED` | 只记录 | `:7481` | — |
| 12i | └ 其余全部 | **1:1 转发下层** | `:7495-7496` | — |
| 13 | `IRP_MJ_PNP` | `StfsWinPnp` | `:10680`（flush 在 `:10740`） | `stfs_meta_volume_flush` `:10740` |
| 14 | `IRP_MJ_POWER` | **`StfsWinPower`**（第二轮新增，`:4150`）；在 remove_lock/ERESOURCE **之前** | `:10838` | — |
| 15 | `DriverUnload` | `StfsWinUnload` | `:10868` | — |

### 1.2 产品面 B：控制设备与 PnP/provider 设备

| # | 入口 | 行号 | 说明 |
| --: | :--- | :--- | :--- |
| 16 | 控制设备 `\Device\StfsCtl`（FSD 角色） | `:10494-10497` | 只接 `IRP_MJ_FILE_SYSTEM_CONTROL`，其余如实拒 |
| 17 | `DriverEntry`（FSD 分支） | `:10643`，FSD 分支 `:10700-10824` | `IoCreateDevice` `:10754`、全表挂 `StfsWinDispatch` `:10760-10762`、清 `DO_DEVICE_INITIALIZING` `:10774`、`IoRegisterFileSystem` `:10775` |
| 18 | `DriverEntry`（provider 分支 `stfsvol`） | `:10657-10699` | 不 `IoRegisterFileSystem`；`ProvBuildId` `:10684`；`RootSelfReport=2` 自报 root `:10689-10696` |
| 19 | provider/PDO 分派 | `StfsWinProvDispatch` `:5042-5096`；`StfsWinProvIoctl` `:4633`；`StfsWinProvAddDevice` `:5220` | 由 `:10486` / `:10492` 按设备对象路由 |
| 20 | 自报卷设备（S1，默认关） | `StfsWinRepVolDispatch` `:5883`（路由 `:10485`）；`StfsWinReportedVolInit` `:5916` | `Parameters\ReportedDev=1` 才建（`:10821-10823`） |
| 21 | provider 电源 | `StfsWinProvPower` `:5032` | **只有 provider 面有电源处理；FSD 卷设备没有**（§3.3 D-03） |

### 1.3 产品面 C：A0 集成层（12 个公开符号，全部纯函数、无 OS 头）

| # | 符号 | 定义 | 声明 | 消费者（全仓非测试） |
| --: | :--- | :--- | :--- | :--- |
| 22 | `stfs_win_map_open_flags` | `semantics.c:19-59` | `stfs_winmap.h:77` | **0** |
| 23 | `stfs_win_map_share_flags` | `semantics.c:65-89` | `stfs_winmap.h:83` | **0** |
| 24 | `stfs_win_map_ntfs_attrs` | `semantics.c:95-103` | `stfs_winmap.h:87` | **0** |
| 25 | `stfs_win_is_reserved_name` | `path_win.c:54-89` | `stfs_winmap.h:96` | **0** |
| 26 | `stfs_win_utf16_to_wtf8` | `path_win.c:123-170` | `stfs_winmap.h:188` | **0** |
| 27 | `stfs_win_wtf8_to_utf16` | `path_win.c:226-276` | `stfs_winmap.h:196` | **0** |
| 28 | `stfs_win_path_to_stfs` | `path_win.c:278-301` | `stfs_winmap.h:205` | **0** |
| 29 | `stfs_win_enum_step` | `adapter.c:17-50` | `stfs_winmap.h:135` | **0** |
| 30 | `stfs_win_flush` | `adapter.c:52-64` | `stfs_winmap.h:145` | **0** |
| 31 | `stfs_win_case_caps_missing` | `adapter.c:66-69` | `stfs_winmap.h:161` | 仅 `adapter.c:73`（包内） |
| 32 | `stfs_win_require_case_caps` | `adapter.c:71-78` | `stfs_winmap.h:164` | **0** |
| 33 | `stfs_win_ipc_attach` | `ipc_client.c:49-104` | `stfs_winmap.h:253` | 仅 `ipc_client.c:109`（包内） |
| 34 | `stfs_win_ipc_attach_default` | `ipc_client.c:106-110` | `stfs_winmap.h:257` | **0** |

> **A0 的定位（必须写清，否则 ③ 的 6 条会被误修）**：A0 头 `:10-14` 自述"**不碰驱动、不做真实挂载**"，且 `:13` 要求"核心与适配层之间必须是**进程边界**（IPC），不是链接边界"。
> 也就是说 A0 是**用户态适配层**（WinFsp/Dokany 形态）的骨架，而产品走的是**内核 FSD**。二者是同一个"Windows 集成"职责的**两条平行实现** —— 这才是 A0 那 6 个符号没有消费者的根本原因，不是"忘了接线"。
> 但 A0 的 6 个符号是**无 OS 头的纯 C**（`path_win.c`/`semantics.c` 只 include `stfs_winmap.h`），**可以被编进内核 .sys** ⇒ 收口方向见 §2.6 / §5。

### 1.4 依赖面：驱动打到库的 44 个符号（`stfs_win.c` 全量普查）

include 面（`:109-114`）：`stfs.h`、`safepath.h`、`storage.h`、`meta.h`、`stfs_block_alloc.h`、`journal.h` —— **6 个包根头，不是公开 ABI 表**。

| 包 | 符号数 | 站点数 | 符号（行号为首个站点） |
| :--- | --: | --: | :--- |
| 70 `stfs_blk_*` | 11 | 14 | reserve `:2260`、release `:2280`、hold `:2284`、unhold `:2289`、states `:2314`、space `:2334`、note_extent `:2370`、init `:2525`、seal `:2542`、diag `:2549`、ctx_bytes `:2468` |
| 50 `stfs_journal_*` | 5 | 5 | open `:2630`、close `:2418`、head_read `:2637`、head_init `:2658`、head_write `:2661` |
| 40 `stfs_meta_*` | 23 | 54 | volume_open `:3173`、volume_close `:3247`、volume_flush `:8782`、file_open `:8082`、file_read `:8942`、file_write `:9040`、file_truncate `:8224`、file_get_attr `:8822`、file_set_attr `:9449`、dir_create `:8069`、dir_enum `:3616`、dir_remove `:8155`、dir_remove_subject `:8721`、dir_rename `:9638`、path_resolve `:3798`、name_fold_eq `:3625`、slots_attach `:3162`、slot_alloc `:3297`、slot_of `:3710`、slot_free `:3711`、journal_bind `:2413`、journal_set_commit_hook `:2412`、alloc_walk_used `:2534` |
| 30 `stfs_st_*` | 3 | 4 | flush `:2087`、cluster_is_bad `:2236`、geometry_default `:2476` |
| 20 `stfs_sp_*` | 2 | 3 | get_safepath_v1 `:3011`、crc32c `:3530/3542` |
| 05 `stfs_query_interface` | **0** | **0** | — |
| 80/60/90/05(`ea_`)/40(`recycle`/`event`/`object_free`)/30(`stats`/`smart`/`discard`) | **0** | **0** | — |

**判读**：驱动对库的依赖是"**6 个包根头 + 44 个包内符号**"，与冻结的公开 ABI（`stfs_api_v1_t`）**零交集**。这就是 §4 要裁的那件事。

---

## ② 驱动内「重复实现库能力」清单（逐条核实 + 行号）

CEMENT-FLOW §二 点名旧流的病：「Windows 驱动里长出了**分配器、CoW、目录增长、布局解析**」。逐条核实结果：**前三个已经清了，第四个还在，另外多出一族（A0 的纯函数）**。

### 2.1 分配器 —— **已清，不是重复**（核实通过）

`WinAlloc*` 五个宿主回调（`:2244-2341`）全部是 **70 分配器公开面的适配**，无本地位图/无本地空闲链：

| 回调 | 行号 | 转给谁 |
| :--- | :--- | :--- |
| `WinAllocClusters` | `:2244-2269` | `stfs_blk_alloc_reserve` `:2260` |
| `WinAllocFree` | `:2271-2300` | `stfs_blk_alloc_release` `:2280`；`NOT_HELD` 时走授权通道 `hold`→`unhold` `:2284-2289` |
| `WinAllocQueryStates` | `:2303-2321` | `stfs_blk_alloc_states` `:2314` |
| `WinAllocSpaceUsed` | `:2324-2341` | `stfs_blk_alloc_space` `:2334` |
| `WinAllocWalkNote` | `:2354-2383` | `stfs_blk_alloc_note_extent` `:2370/2376` |
| `WinAllocBadQuery` | `:2229-2240` | `stfs_st_cluster_is_bad` `:2236` |
| `StfsWinAllocRebuild` | `:2454-2562` | `stfs_blk_alloc_init` `:2525` + `stfs_meta_alloc_walk_used` `:2534` |

代码自己也声明了这条纪律：`:2343`「40 层 used-walker 的 70 分配器消费者（S2 工具范式）：**布局解释不在这里重复**」。
⇒ 判定：**无重复实现**。判据（外部事实）：`grep -c 'bitmap' stfs_win.c` = 3，全部是缓冲尺寸常量（`:2894`、`:3066`、`:3075`），无位图算法。

### 2.2 CoW —— **已清，零实现**（核实通过）

`cow`/`CoW` 在 `stfs_win.c` 仅 3 处命中，全是注释：`:6`（文件头"CoW 一律调共享核心"）、`:67`（"host 分配器回调 / CoW / 目录增长尚未接线"）、`:2089`。
⇒ 判定：**无重复实现**。CoW 全在 40 层（`40-元数据引擎/cow.c`），驱动只通过 `file_write`/`file_truncate` 间接触发。

### 2.3 目录增长 —— **已清，零实现**（核实通过）

`grow`/`extend`/`dirhead` 在驱动 0 命中（`dirhead` 只在 40 层）。
⇒ 判定：**无重复实现**。目录增长全在 40 层（`dir.c`），驱动只调 `dir_create`（`:8069`）。

### 2.4 布局解析 —— **仍在：首扇区 OEM 常量在驱动里硬编码 3 份**（必须修）

| # | 位置 | 做了什么 | 问题 |
| --: | :--- | :--- | :--- |
| R-1 | `:2984-3007`（`StfsWinOpenVolume` 内，记 `MountIdLate`） | 自读扇区 0，比 `vbr[3..6] == 'S','T','F','S'` `:2999` | 盘上身份常量第 1 份 |
| R-2 | `:7354-7384`（MOUNT_VOLUME 早门，记 `MountIdEarly`） | `WinRawIo` 读 LBA0，比 `evbr[3..6]` `:7377` | 第 2 份 |
| R-3 | `:7722-7746`（VERIFY_VOLUME 真验） | `WinRawIo` 读 LBA0，比 `vbr[3..6]` `:7733` | 第 3 份 |

**事实源**：`D0-卷与分区管理/d0_selfdesc.h:57` `#define D0_VBR_OEM_ID "STFS    "`（**恰 8 字节**）；写侧 `D0-卷与分区管理/d0_selfdesc.c:82/143`。
**驱动的比较是弱化版**：只比**前 4 字节**，不比 8 字节全等，也不校 `0x55AA`（`tools/test_mkfs_selfdesc.py:143/187` 的判据是 8 字节 + 55AA）。

**且与文件头自述相反**：`:41-50`（F5）与 `:2386-2388`、`README.md:248` 明写「**不再读扇区 0 做魔数判断**」，`:3020` 也写「卷识别 = 读总账，**唯一判据**」。⇒ **文档过期 + 同一语义三份实现**。
**判定：重复实现（格式知识），必须收口**。收口方向见 §5 R5（库侧提供轻量身份入口）；驱动侧至少先收成 1 份（单变量）。

### 2.5 A0 那族纯函数 vs 驱动自己那份 —— 6 组逐条核实

这是本轮最需要"别修错"的地方：**A0 有 7 个函数，驱动对其中 2 个是"真重复"、1 个是"层不匹配"、1 个是"语义可能不同"、1 个是"缺"、1 个是"纯透传"**。

| # | 驱动侧实现 | 行号 | A0 对应 | 判定 | 依据（外部事实） |
| --: | :--- | :--- | :--- | :--- | :--- |
| R-4 | **保留设备名：无任何实现** | `grep reserved` = 0 命中（`:1864/7333/10164/10281` 全是别义） | `stfs_win_is_reserved_name` `path_win.c:54` | **不是重复，是缺**：产品上 `CON`/`NUL.txt` 不会被拦 | A0 头 `:95` 声称"核心侧也拦一份"；实测 20/30/40 全仓 **0 命中**（`grep -i 'reserved_name'` 只命中 `40/cow.c:529` 的 `cow_reclaim_is_reserved`，是回收区保留，不是设备名）⇒ **A0 的承诺不成立** |
| R-5 | `StfsWinUniToUtf8` / `StfsWinUtf8ToUni` | `:3502-3513` / `:3515-3525`（`RtlUnicodeToUTF8N` / `RtlUTF8ToUnicodeN`） | `path_win.c:123` / `:226`（手写 WTF-8） | **语义可能不同 ⇒ 不可盲目替换**（未验证） | A0 的契约是"未配对代理**原样保留**"（`path_win.c:118`、头 `:195`）；`RtlUnicodeToUTF8N` 对未配对代理的行为**本机未验证**（需构造 `UNICODE_STRING{L"\xD800"}` 跑一次看是否 `ED A0 80`）。库侧 **无任何 WTF-8 编解码**（`grep -i wtf8` 在 05..90 = **0**）⇒ 这不是"库已有"，是"A0 有、库没有" |
| R-6 | `'\'→'/'` **就地**替换两处 | `:8387`（create 路径）、`:9547`（rename 路径） | `path_win.c:278-301` | **真重复，可接** | A0 同语义（只换分隔符、`..` 原样保留，`path_win.c:295`）。差异：A0 写**独立缓冲**并补 NUL；驱动是**就地**改 ⇒ 需 A0 增一个"就地"变体或驱动先拷。位值/规则完全一致 |
| R-7 | `StfsWinOpenShareValid` + `StfsWinOpenReqFill` | `:958-962` + `:965-979` | `semantics.c:65-89` | **真重复（位映射部分），可接** | 同语义：拒绝未知位 + `READ/WRITE/DELETE` 逐位映射；`FILE_SHARE_*` 与 `STFS_W32_FILE_SHARE_*` 位值相同（`stfs_winmap.h:47-49`）。**但驱动的共享矩阵** `StfsWinOpenConflict` `:1053-1062` **A0 没有** ⇒ 保留驱动那份 |
| R-8 | `StfsWinCreatePlanOf` + `StfsWinCreateFlagsBad` + `StfsWinReCreateDecide` | `:7955-7988` + `:7991-7997` + `:8011-8024` | `semantics.c:19-59` | **层不匹配 ⇒ 不可替换（会出错）** | A0 吃的是 **Win32** `dwCreationDisposition`（`STFS_W32_CREATE_NEW=1`、`OPEN_EXISTING=3`，`stfs_winmap.h:41-45`）；驱动看到的是 **NT** `CreateDisposition`（`FILE_SUPERSEDE=0, FILE_OPEN=1, FILE_CREATE=2, FILE_OPEN_IF=3, FILE_OVERWRITE=4, FILE_OVERWRITE_IF=5`，`:7964-7982`）。**值域冲突**：`FILE_OPEN(1)` 会被 A0 当成 `CREATE_NEW(1)` ⇒ 把驱动参数喂给 A0 = 把"打开"变成"独占创建"。**这条必须写成反向判据，防下一个人"顺手统一"** |
| R-9 | `ntfs_attrs` 裸透传 | `:8850-8851`（目录）、`:9449`（`file_set_attr` 直传） | `semantics.c:95-103`（恒等） | **真重复但零收益** | 两侧都是恒等。接过去只买到"单一权威"，无行为差 ⇒ 优先级最低 |

### 2.6 A0 的 6 个"必须修·接线"符号：为什么不能靠"在 A0 里找调用点"修

T19-CORRECTION #42-47 的修法是"必须修·接线"，但它自己加了前提：「**接线前必须先查驱动是否另有一份同类实现**（`DESIGN-VS-IMPL.md:303-307` 的"接在旁路上"教训）」。
本轮查完（§2.5）：**驱动确实另有 4 份同类实现（R-5/R-6/R-7/R-9）+ 1 处缺失（R-4）+ 1 处层不匹配（R-8）**。
⇒ 正解不是"给 A0 加调用点"，而是 **把驱动那份删掉、改调 A0**（这正是 CEMENT-FLOW 铁律 1/8 的要求）。可行性判据：A0 三个 .c 只 include `stfs_winmap.h`（无 `<windows.h>`、无 stdio），**可编进内核**；`drvbuild.py:186-236` 的归档机制允许新增源。

### 2.7 其余"看起来像重复、其实不是"（防误修，登记）

| 项 | 行号 | 为什么不是重复 |
| :--- | :--- | :--- |
| `StfsWinVolumeSerial` | `:3534-3543` | 用**库的** `stfs_sp_crc32c` `:3542`（不是自造哈希）—— 正确 |
| `StfsWinNameLimitCheck` / `StfsWinNameUtf16Units` | `:3334-3358` | 纯 Windows 侧名字上限判据（UTF-8 字节 + UTF-16 单元双上限），库无等价面 |
| `StfsWinNameUtf16Units` 的 UTF-8 首字节分类 | `:3348-3357` | 只做**计数**，非法序列交给转换 API 拒绝（`:3354` 注释），不是编解码器 |
| `StfsWinAttrOf` 的目录分支 | `:8843-8855` | 库**明确不提供**目录属性（40 层约定），这是 Windows 侧缓存 —— 不是复刻 |
| 打开表 `StfsWinOpen*` | `:941-1266` | Windows 共享/删除中语义，库无等价面（A0 只有位映射） |
| `WinFsdSync`/`WinRawIo`/`WinQueryBytes` | `:1432`/`:1663`/`:1744` | 平台税：IRP 组装与设备几何 |
| `StfsWinMountPt*` / `StfsWinMountMgr*` | `:6030-7040` | 平台税：MountMgr 协议 |
| `StfsWinProv*` | `:4048-5800` | 平台税：PDO/bus 枚举 |

---

## ③ 全量交付缺口清单（属驱动 / A0 的部分）

来源分三组：**③.1** T19-CORRECTION 50 条「必须修」里属驱动/A0 的 **21 条**；**③.2** AUDIT-WIRING 主表里落在驱动侧的 **12 条**；**③.3** 本轮新发现 **5 条**。共 **38 条**。

### ③.1 T19-CORRECTION 的 50 条中属驱动/A0 的 21 条

| ID | T19# | 符号 | 定义/声明 | 驱动/A0 侧现状（行号） | 修法 |
| :--- | --: | :--- | :--- | :--- | :--- |
| D-01 | 42 | `stfs_win_is_reserved_name` | `path_win.c:54` / `stfs_winmap.h:96` | 驱动 **无**保留名逻辑；产品上 `CON` 可被创建 | 驱动 CREATE/RENAME 前调 A0（§2.5 R-4） |
| D-02 | 43 | `stfs_win_map_ntfs_attrs` | `semantics.c:95` / `:87` | 驱动自做恒等透传 `:8850/9449` | 改调 A0（零行为差，优先级低） |
| D-03 | 44 | `stfs_win_map_share_flags` | `semantics.c:65` / `:83` | 驱动自做位映射 `:965-979` | 改调 A0；共享矩阵 `:1053` 保留 |
| D-04 | 45 | `stfs_win_path_to_stfs` | `path_win.c:278` / `:205` | 驱动就地替换 `:8387/9547` | 改调 A0（需就地变体） |
| D-05 | 46 | `stfs_win_utf16_to_wtf8` | `path_win.c:123` / `:188` | 驱动用 `RtlUnicodeToUTF8N` `:3502` | **先验证**未配对代理语义再换（§2.5 R-5） |
| D-06 | 47 | `stfs_win_wtf8_to_utf16` | `path_win.c:226` / `:196` | 驱动用 `RtlUTF8ToUnicodeN` `:3515` | 同上 |
| D-07 | 22 | `stfs_meta_event_push` | `40/event.c:16` / `meta.h:1624` | 驱动对变更通知**如实拒绝** `:9857-9861`（`README.md:202-203` F12 已登记） | 需库先有生产者，再驱动 `IRP_MN_NOTIFY_CHANGE_DIRECTORY` 挂起+完成 |
| D-08 | 26 | `stfs_prog_kernel_placement_stable` | `90/layout.c:185` / `stfs_proglayout.h:156` | 驱动 0 命中 | 由 90 接（驱动不是消费者） |
| D-09 | 27 | `stfs_prog_mark_from_dir_create` | `90/mark.c:56` / `stfs_progdetect.h:143` | 驱动 0 命中 | 驱动 CREATE 目录后调（`:8069` 现恒传 `STFS_PROGRAM_FOLDER_INHERIT`） |
| D-10 | 28 | `stfs_prog_mark_set` | `90/mark.c:148` / `:167` | 驱动 0 命中 | 同 D-09 |
| D-11 | 29 | `stfs_prog_region_select` | `90/layout.c:104` / `stfs_proglayout.h:130` | 驱动 0 命中 | 同 D-09（放置类，注意 T19 §8.4：**不得**以"SSD 优化"名义接语义化放置） |
| D-12 | 31 | `stfs_st_batch_run_ring` | `30/storage.c:2295` / `storage.h:653` | 驱动 0 命中（数据面 ring 未启） | 驱动侧需先启 `ring_capacity`（`stfs_volume_open_options_t:915`，现恒 0） |
| D-13 | 33 | `stfs_tl_cache_init` | `80/cache.c:70` / `stfs_translate.h:198` | 驱动 0 命中 | 80 九条同一裁定（T19 C4 未核 → **本轮已核：驱动绕开 80**，见 D-13…D-21） |
| D-14 | 34 | `stfs_tl_cache_commit` | `80/cache.c:185` / `:316` | 0 | 同上 |
| D-15 | 35 | `stfs_tl_cache_stage_abort` | `80/cache.c:206` / `:319` | 0 | 同上 |
| D-16 | 36 | `stfs_tl_gen_map_init` | `80/invalidate.c:65` / `:158` | 0 | 同上 |
| D-17 | 37 | `stfs_tl_gen_map_register` | `80/invalidate.c:83` / `:161` | 0 | 同上 |
| D-18 | 38 | `stfs_tl_hot_read` | `80/hotpath.c:97` / `:398` | 0 | 同上 |
| D-19 | 39 | `stfs_tl_hotpath_init` | `80/hotpath.c:23` / `:375` | 0 | 同上 |
| D-20 | 40 | `stfs_tl_ring_produce_abort` | `80/ring.c:199` / `:274` | 0 | 同上 |
| D-21 | 41 | `stfs_tl_subject_invalidate` | `80/invalidate.c:149` / `:190` | 0 | 同上 |

> **D-13…D-21 的裁定依据（回答 T19 §六 C4"驱动当前是否绕开翻译层直连"）**：**是，完全绕开**。`stfs_win.c` 里 `stfs_tl_*` 0 命中（44 个依赖符号清单见 §1.4），读路径直接 `stfs_meta_file_read`（`:8942`）。修法是"驱动改走 80"，不是"在 80 里找调用点"。

### ③.2 AUDIT-WIRING 主表里落在驱动侧的 12 条

| ID | AW# | 缺口 | 驱动侧证据（行号） | 修法 / 判据 |
| :--- | --: | :--- | :--- | :--- |
| D-22 | 2 | `host.smart_read` 从未赋值 ⇒ `smart_available` 恒 0 | `host` 只填 3 个成员：`:3153-3155`（`struct_size`/`cookie`/`barrier`） | 驱动实现 `smart_read`（`IOCTL_ATA_PASS_THROUGH`/`SMART_RCV`）并周期调 `stfs_st_smart_poll`；否则把 AC-30.7 降级并写明 |
| D-23 | 3 | `host.event_notify` 从未赋值 ⇒ `events_notified` 恒 0 | 同上（`:3153-3155` 无此成员） | 驱动装 `event_notify`，至少落一个 `EvDropped` diag |
| D-24 | 4 | `stfs_st_stats()` 无产品消费者（"运维断言面"不存在） | 驱动 0 命中；驱动另起 `IoReads/IoWrites` `:2927`（另 `:3053-3054`） | 把若干计数器落 StFSDiag 或开 IOCTL |
| D-25 | 5 | 运行期 discard/TRIM 不存在 | `caps = 0u` `:2967`；`discard_sectors = NULL` `:2969`；`stfs_st_discard_*` 0 命中 | 驱动实现 `discard_sectors`（`IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES`）并在删除/截断提交后调 `stfs_st_discard_clusters`。**注意**：还需 40 层在 `dir_remove`/`file_truncate` 后触发 ⇒ 库侧改动，报 Lead（§5 R7） |
| D-26 | 6 | 回收站默认开，但驱动既没关也没 sweep ⇒ **删除不回收空间、30 天宽限永不执行** | 驱动 `recycle` 0 命中；删除只走 `stfs_meta_dir_remove` `:8155` / `dir_remove_subject` `:8721` | 二选一：①RW 挂载前 `stfs_meta_recycle_configure(enabled=0, grace=0)`（退回 TOMB，与 `README.md:140` 一致）；②接 `sweep`。**两条都要先改 `README.md:140`**（现文"完整墓碑 + 属性槽清零"在默认配置下不成立） |
| D-27 | 7 | 公开 ABI 无产品取表者 | 驱动 `stfs_query_interface` **0 命中**；`stfs_win.c:109-114` 直接 include 6 个包根头 | 见 §4 裁定 |
| D-28 | 10 | 程序文件夹优化在产品上永不激活 | 驱动 0 命中 `stfs_prog_*`；`:8069` 恒传 `STFS_PROGRAM_FOLDER_INHERIT` | 同 D-09 |
| D-29 | 11 | `README.md:117-118`「DriverEntry 一次性读取」**文档过期** | 实现为每次挂载重读：`StfsWinRefreshRwOptin` `:2857`，挂载路径调 `:2923` | 改 `README.md:118`（并同改 `verify/driver_write_e2e.py:17-18`，非本块写入域 ⇒ 报 Lead） |
| D-30 | 12 | `README.md:264` 列 `AttachRc`，**该键不存在** | 全仓只有 `ReportedAttachRc` `:5707` | 文档改名 |
| D-31 | 13 | **部分不成立（本轮更正 AUDIT-WIRING #13）**：文档"不设 INIT_TABLES"只描述**只读挂载**（在"默认只读"段落），RW 重开在 `:3399` 注释 + `:3466` 代码里**明写**置位 ⇒ **不是"声明与实现相反"**。真缺口是另一半：驱动**从不读** `tables_present`/`tables_created`（全仓只有 `:3303-3304` 一句注释说"如实回报 tables_present"，代码从未读它）⇒ "表本该在却不在"在产品上不可见 | `:3466`（置位）；`:3303-3304`（没做到的注释）；无 `tables_present` 读取点 | 读 `d->mctx.status.tables_present`/`tables_created` 落 diag；改掉 `:3303-3304` 的措辞 |
| D-32 | 14 | `host.release_cooled = NULL`（故意跳过）但**无 diag 记录降级** | 驱动未赋该成员（`:3153-3155`） | 保持不接线，落 `PackReleaseOff=1` diag |
| D-33 | 16 | 门禁驱动步 **RO-only**，RW 写路径无门禁见证 | `README.md:126/232/285` 三处口径不一 | 把 `verify/driver_write_e2e.py` 真跑接入 `gate_all.py`（verify 域 ⇒ 报 Lead） |

### ③.3 本轮新发现（驱动独有，5 条）

| ID | 缺口 | 证据（行号） | 判据 / 修法 |
| :--- | :--- | :--- | :--- |
| D-34 | **`IRP_MJ_POWER` 无处理**：卷设备收到电源 IRP 时走 `default` ⇒ `STATUS_NOT_IMPLEMENTED`，且未 `PoStartNextPowerIrp`/未下转 | 分派表 `:10434-10466` 无 `IRP_MJ_POWER`；`:10502` 只截 `IRP_MJ_PNP`；`StfsWinNotSupported` `:3869-3873` | 影响（睡眠/休眠路径）**未验证**：需 VM 上 `powercfg /hibernate` + 睡眠一次看是否卡住/BSOD。修法：照 `StfsWinProvPower` `:5032` 的形状加卷设备分支，下转 `d->target` |
| D-35 | **首扇区 OEM 常量 3 份硬编码**（布局解析复刻） | `:2999`、`:7377`、`:7733`；事实源 `D0-卷与分区管理/d0_selfdesc.h:57` | 见 §2.4；驱动侧先收 1 份，库侧补身份入口（§5 R5） |
| D-36 | **保留设备名在整条产品路径上不存在** | §2.5 R-4（驱动 0 命中；20/30/40 0 命中） | 见 D-01；另需 A0 头 `:95` 的"核心也拦"承诺落地或改写 |
| D-37 | **A0 与 windows-driver 是同一个职责的两条平行实现**（用户态骨架 vs 内核 FSD），A0 的 12 个符号里 10 个零消费者 | §1.3 表；A0 头 `:10-14` | 不是"接线遗漏"，是**架构分叉**。裁定见 §4.3；修法见 D-01…D-06 |
| D-39 | **验卷只比 4 字节 OEM ⇒ 两块不同的 StFS 盘互换时验卷仍回 SUCCESS**（"还是不是同一卷"这个语义没有判据） | `:7980` 的比较；`d->info.uuid` 在 `:3541` 已可用、总账里也有 uuid | 改走 `stfs_volume_identify`（§6.9 ③）后比 uuid；**当前状态 = 判据错，不是缺功能** |
| D-38 | `stfs_win_map_open_flags` 的 **Win32/NT 值域冲突**是一个"接上就错"的陷阱 | `stfs_winmap.h:41-45`（Win32 1..5）vs `stfs_win.c:7964-7982`（NT 0..5） | **反向判据**：任何把 `Parameters.Create.Options>>24` 直接喂给 `stfs_win_map_open_flags` 的改动一律拒（`FILE_OPEN=1` 会变成 `CREATE_NEW`） |

### ③.4 缺口计数

| 组 | 条数 |
| :--- | --: |
| ③.1 T19 的 50 条中属驱动/A0 | **21** |
| ③.2 AUDIT-WIRING 落驱动侧 | **12** |
| ③.3 本轮新发现 | **6** |
| **合计** | **39** |

（T19 里其余 29 条不属本块：3 条 B0 豁免、1 条已接线、9 条"收窄为内测"、16 条 60/05 面 ⇒ 归各库块。）

**第二轮已动（详见 §6.1）**：D-01（保留名落地）、D-03（共享位改接 A0）、D-04（分隔符改接 A0）、D-22（SMART）、D-23（event_notify）、D-34（POWER）、D-35（OEM 3 份→1 份）。
**按裁定暂缓**：D-25（discard 触发点归 40）。**判定不改**：D-02（ntfs_attrs 恒等）。**其余 28 条**：见 §6.4 的理由分类。

---

## ④ 关键裁定：驱动是否必须经 05 取表

### 4.1 现状（先给事实，不给立场）

- 公开 ABI 的唯一取表入口是 `stfs_query_interface`（`05-API装配层/assembly.c:814-829`），表 = `stfs_api_v1_t`（`assembly.c:696-770`，**46 个成员**已装配）。
- 本仓现在有 **2 个非测试取表者**，都**不在驱动路径**上：
  - `05-API装配层/assembly_host.c:32-61` `stfs_ea_host_open()`（E5 切片，自述"唯一取表生产入口"）+ 信封派发 `stfs_ea_host_serve` `:63-112`（只服务 3 个 op：`LIBRARY_INFO`/`VOLUME_FLUSH`/`DIR_ENUM`）；
  - `A0-Windows集成层/ipc_client.c:34`（经 `win_query_direct`），生产入口 `stfs_win_ipc_attach_default` `:106-110`。
- **驱动 0 命中**：`stfs_query_interface`、`stfs_api_v1_t`、`stfs_ea_*` 在 `stfs_win.c` 全无；它 include 的是 6 个包根头（`:109-114`）。
- ⇒ **AUDIT-WIRING #7 的「产品取表者=无」在 2026-11-11 之后已部分过期**（05 有了自己的生产取表者），但**它的实质结论仍然成立**：**出货路径（内核 .sys）与公开 ABI 零交集**。

### 4.2 裁定

**结论：是，驱动必须经 05 取表 —— 但"今天全量改走表"做不到，因为表缺 3 类成员；所以当前状态的准确表述是「驱动绕过公开 ABI」，且必须写进文档。**

拆成三条可执行裁定：

**裁定一（原则）**：驱动对库的依赖必须收敛到**一个有版本号、被文档登记的面**，不许"6 个包根头随便 include"。`stfs_api_v1_t` 就是那个面。理由不是形式主义，是三条可验证的外部事实：
1. 现在的 44 个符号里，**只有 05 表覆盖的那部分**有任何版本/ABI 保护；其余（slot/journal/blk_alloc/st）一旦库改签名，驱动是**编译期硬错**，且没有任何"谁在用"清单。
2. CEMENT-FLOW 铁律 1（驱动不做重复实现）**在结构上不可执行**：驱动能 include `meta.h` 就能顺手写一段库逻辑。经表取用后，"表里没有的能力"会变成**API 需求**，而不是"先实现再说"。
3. T19 #7 的唯一正解是"**有产品取表者**"。A0/05 的取表者都不是产品 ⇒ 这条绿灯只能由驱动自己点亮。

**裁定二（今天可做与不可做）**：表已覆盖的成员（`volume_open/volume_close/volume_flush/volume_query/dir_*/file_*/safepath`）驱动**可以且应该**改走表；表**没有**的 3 类，驱动**不得**继续以"直连包根头"的方式使用，而必须作为 API 需求上报：

| 缺失面 | 驱动用量 | 为什么表里没有 | 处置 |
| :--- | :--- | :--- | :--- |
| 句柄槽（`slots_attach/slot_alloc/slot_of/slot_free`） | 4 符号 / **24 站点**（`:3162/3297/3710/3711/3734/3736/3822/3823/3827/3828/8116/8117/8159/8161/8169/8171/8226/8227/8628/8629/9658/9659` 等） | 槽是库的**句柄分配策略**，公开 ABI 故意不暴露 | 报 Lead：要么表增"内核卷生命周期"成员组，要么另开 `stfs_kernel_v1_t`（见 §5 R2） |
| 日志桥（`journal_open/close/head_read/head_write/head_init` + `meta_journal_bind/set_commit_hook`） | 7 符号 / 8 站点（`:2412/2413/2418/2630/2637/2658/2661/2676/2682/2684`） | 表里没有任何 journal 成员 | 同上（§5 R3） |
| 分配器宿主面（`blk_alloc_*` 11 个 + `st_cluster_is_bad/st_flush/st_geometry_default`） | 14 符号 / 18 站点 | 表只暴露 `host_alloc` 三函数（`stfs_host_alloc_fns_t`，`stfs.h:896-903`），不够 | 同上（§5 R4） |

**裁定三（文档义务，立刻可做）**：在 `windows-driver/README.md` 与 `05-API装配层/README.md` 各写一段**同名**声明，措辞必须包含"**驱动绕过公开 ABI**"这七个字 + 44 个符号清单的位置（§1.4）+ 本裁定的收口路径。理由：现在两边的 README 都让人以为"46 个成员已装配 ⇒ 出货面已受 ABI 保护"，而事实相反（`05-API装配层/README.md:41` 甚至还说"info 为唯一已装配成员"）。

### 4.3 附带裁定：A0 的定位（D-37）

A0 是**用户态**适配层骨架（头 `:13` "进程边界"），产品是**内核** FSD ⇒ 二者不是"上游/下游"，是**两条平行实现**。
**裁定**：不把 A0 当"驱动的上游"来接线（那会把两条平行实现焊死）；而是**把 A0 的纯函数当作"Windows 语义的唯一权威实现"，让驱动直接调用它**（A0 三个 .c 无 OS 头，可编进内核）。
依据：CEMENT-FLOW 铁律 1/8（"库改语义时，同批删掉适配层里那份旧解释"）；反向判据：若某天 A0 引入 `<windows.h>`/stdio/分配，则本条裁定作废，改为"驱动自持一份并在 A0 标注重复"。

---

## ⑤ 本块对 stfs-api 的需求（只报不改）

> 全部为**只增不减**的加法需求。每条带：要什么 / 谁卡住 / 判据（外部事实）。

| ID | 需求 | 卡住什么 | 判据 |
| :--- | :--- | :--- | :--- |
| **R1** | `stfs_volume_open_options_t` 增加 per-volume 缓冲供给字段（`stage_memory/stage_bytes`、`obj_scratch/bytes`、`cluster_scratch/bytes`、`cache_memory/cache_slots`、`io_scratch/bytes`、`slots/slot_cap`、`storage.safepath`）。今天这些只能塞进 `opts->ctx_storage` 指向的 `stfs_meta_context_t`（40 层类型）⇒ 驱动必须认识 40 层的内部结构 | D-27（驱动无法只经表挂载）。`stfs.h:905-927` 只有 `ctx_storage/ctx_size/host_alloc`；`05/assembly.c:151-172` 的 `ea_volume_open` 也只透传这三项 | 改完后驱动 `stfs_win.c` 里 `stfs_meta_context_t` 的所有字段写入点归零（现在是 `:3110-3162` 共 30+ 行） |
| **R2** | 句柄槽面进表（或新开 `stfs_kernel_v1_t`）：`slots_attach`、`slot_alloc`、`slot_of`、`slot_free` | 24 个站点无法搬迁（§4.2 表） | 表成员非 NULL，且驱动 `stfs_meta_slot_*` 直接调用归零 |
| **R3** | 日志桥进表：`journal_open/close/head_read/head_write/head_init`、`meta_journal_bind`、`meta_journal_set_commit_hook` | RW 挂载的提交点桥（`:2599-2708` `StfsWinJournalWire`）无法经表 | 同上 |
| **R4** | 分配器宿主面进表：`blk_alloc_{init,reserve,release,hold,unhold,states,space,note_extent,seal,diag,ctx_bytes}`、`st_cluster_is_bad`、`st_flush`、`st_geometry_default` | 18 个站点无法搬迁 | 同上 |
| **R5** | **卷身份轻量入口**（替代驱动 3 份 OEM4 硬编码）：`stfs_status_t (*identify)(const stfs_sp_device_t *, uint32_t *out_is_stfs)` 或 `ledger_probe`。要求：**内部**读 LBA0 + 校 8 字节 `D0_VBR_OEM_ID` + `0x55AA` + 总账魔数，返回布尔 | D-35（布局解析复刻 3 份）。今天驱动只能自己读扇区 0 | 驱动里 `'S','T','F','S'` 字面量归零（现在 3 处：`:2999/7377/7733`） |
| **R6** | **保留名**在库侧落地（A0 头 `:95` 已承诺"核心侧也拦一份"，实测 20/30/40 = 0 命中） | D-36 | 库内出现保留名判定，且 `NUL.txt` 经库 `dir_create` 被拒 |
| **R7** | **提交后 discard 的触发点**：`dir_remove`/`file_truncate` 提交成功后由 40 层调 `stfs_st_discard_clusters`（或返回待丢弃区间给宿主） | D-25（驱动侧即使实现 `discard_sectors` 也没有"何时丢"的权威时刻） | 删除一个文件后设备收到 discard/UNMAP（可用 `tools/d0_discard_probe.c` 同款探针断言） |
| **R8** | `stfs_st_stats()` 的**对外通道**裁定：进表 / 开 IOCTL / 只做 diag 键 | D-24 | 运维能在不改驱动的条件下读到 15 个计数器 |
| **R9** | `host.smart_read` 的**调用时机**归属裁定（驱动定时器？库内轮询？） | D-22 | `smart_available` 在产品上能非 0，或有明确"包内能力，宿主自备"的登记 |
| **R10** | A0 补 **NT 层**入口：`stfs_win_map_nt_create_disposition`（吃 `FILE_*`，输出 可建/截断/Information）与 `stfs_win_path_to_stfs_inplace` | D-38（Win32/NT 值域冲突）、D-04（就地替换） | 驱动 `:7955-7988` 的处置表与 `:8387/9547` 的就地循环归零 |
| **R11** | `stfs_volume_open_options_t.ring_capacity` 的接线（现驱动恒 0 ⇒ 数据面 ring 永不启） | D-12（`stfs_st_batch_run_ring` 无消费者） | 驱动侧 ring 起来后 `stfs_st_batch_run_ring` 有非测试调用者 |

---

## 6. 第二轮进度（按 ③ 逐条修：先删驱动内重复实现，再改接库）

### 6.0 曾经的硬阻塞：**本会话一度不能编译**（**已解决，见 §6.16**；保留原文以留下证据链）

- 工具链**齐备**：`F:/Workspace/.tools` 有 zig + WDK nuget；`python windows-driver/drvbuild.py --check` **rc=0**（zig / WDK km 头 / km 库 / SDK shared+ucrt / signtool 全 OK，build_id=537）。
- 但 **zig 跑不起来**：它要在 cache 下建 `tmp/<hash>` 目录，而本会话的沙箱**禁止子进程建目录**。三条实证：
  ① `python -c "os.makedirs(...)"` → `PermissionError: [WinError 5]`；
  ② `cmd /c mkdir ...` → `Access is denied`；
  ③ `zig cc ...` → `error: failed to create output directory '<zig-local-cache>/tmp/<hash>': AccessDenied`。
- `drvbuild.py` 自身也要 `OBJROOT/<pkg>.mkdir(parents=True)`（`:216`），同样被拒。
- ⇒ 当时**本轮所有 `*.c` 改动都没过编译器**，只能请 Lead 代跑（命令见 §6.3）。
- ✅ **该阻塞已在 §6.16 解决**：根因不是权限而是 **zig 缓存目录不可写**（`F:/Workspace/.tools` 对子进程不可建目录）；把 objdir/outdir/两个 cache 指到可写处即可本机自编。原文保留 —— 「全部源同时 FAIL 其实是环境」这个误判值得留痕。
- 已做的**替代**判据（弱，但都是外部事实，不是自报）：
  · `drvbuild.py` 通过 `ast.parse`（语法有效）；
  · `stfs_win.c` 全文件花括号/圆括号平衡（`{`1651 / `}`1651；`(`6580 / `)`6580）；
  · 新插入的 SMART/event 段**自平衡**（braces 15/15、parens 78/78，按剥离注释与字面量后统计）；
  · `StfsWinPower` 整函数打印复核（逐行看，见 §6.1 E7）。

### 6.1 已改（每条 = 一个变量；顺序即执行顺序）

| ID | 改了什么 | 文件:行号 | 判据（外部事实） | 状态 |
| :--- | :--- | :--- | :--- | :--- |
| **E1** (D-04) | **分隔符替换改接 A0**：A0 新增就地变体；驱动 CREATE/RENAME 两处就地循环删除 | A0 `path_win.c:303-330`（新函数）+ `stfs_winmap.h:208-216`（声明）；驱动 `:8399`、`:9622` 改为 `(void)stfs_win_path_to_stfs_inplace(...)` | 驱动里反斜杠字符比较**归零**（原 `:8387`/`:9547` 两处；现存命中只有 A0 的 helper 与注释） | 已改，**待编译** |
| **E2** (D-03) | **共享位映射改接 A0**：合法位判定 + 位映射都走 `stfs_win_map_share_flags` | 驱动 `:967-980`（ShareValid）、`:994-1005`（ReqFill） | `FILE_SHARE_*` 与 `STFS_W32_FILE_SHARE_*` 位值同为 0x1/0x2/0x4；A0 对 0x7 之外返回 INVALID_ARG = 原掩码判据同判 ⇒ 行为等价（外部事实：两侧常量逐字比对） | 已改，**待编译** |
| **E3** (D-01/D-36) | **保留设备名落地**：CREATE 与 RENAME(目标名) 各加一道闸，判据来自 A0 | 驱动 `:8680-8696`（CREATE，诊断键 `NameReserved`）、`:9882-9894`（RENAME，诊断键 `RenReserved`） | 驱动原来**完全没有**这道闸（`grep reserved` = 0 命中）；现在 `NUL`/`con.txt`/`aux.` 回 `STATUS_OBJECT_NAME_INVALID`，`nulx`/`con1` 不受影响 | 已改，**待编译 + 待真机** |
| **E4** (D-35) | **OEM 常量 3 份 → 1 份**：新增 `StfsWinVbrIsStfs()`，三处都调它 | 驱动 helper `:2383-2393`；调用点 `:3192`（挂载晚门）、`:7624`（挂载早门）、`:7980`（验卷） | `grep "== 'S'" stfs_win.c` 只剩 helper 自身 1 处（原 3 处）；判定仍是**只比前 4 字节**（不在此处加强 —— 那是另一个变量，且真正的收口是 R5） | 已改，**待编译** |
| **E5** (D-23) | **`host.event_notify` 装配**（改前从未赋值 ⇒ `events_notified` 恒 0） | 回调 `:2222-2240`（`WinEventNotify`）；装配 `:3354-3355` | 30 层只在"恶化超阈值"时才调它（`storage_smart.c:242`）⇒ `EvNotifyN` 非 0 就证明阈值跃迁事件真的到了宿主 | 已改，**待编译 + 待真机** |
| **E6** (D-22) | **`host.smart_read` 装配 + 挂载后采一次**：ATA SMART 属性页 → `{id, sem, raw}` 数组（归一化留在 30 层） | 回调 `:2249-2312`（`WinSmartRead`，取页 = `IOCTL_STORAGE_PREDICT_FAILURE`，`ntddstor.h:219/:885`）；采集 `:2315-2331`（`StfsWinSmartPollOnce`，调 `stfs_st_smart_poll`）；装配 `:3354-3355`；挂载后调用 `:3387`；SIO 缓冲 128→520（`:1372`）+ `#include <ntddstor.h>`（`:95-99`） | 真 ATA 盘：`SmartAvail=1` 且 `SmartHealth/SmartRealloc` 至少一项非 0；虚拟盘/非 ATA：`SmartAvail=0` 且 `SmartIoctlRc` 有值（两种可区分，不是恒 0 装绿） | 已改，**待编译 + 待真机（本机无 VM）** |
| **E7** (D-34) | **`IRP_MJ_POWER` 分支**（改前无分支 ⇒ default ⇒ `STATUS_NOT_IMPLEMENTED`，不下转也不 `PoStartNextPowerIrp`） | 处理函数 `:4105-4123`（`StfsWinPower`）；分派 `:10779`（在**取生命周期锁之前**，因为 `ExAcquireResourceSharedLite` 不能在 DISPATCH_LEVEL 取） | 影响 **未验证**（无 VM）。反向自检：去掉该分支，同一睡眠实验应卡在电源转换 —— 改前即此形态 | 已改，**待编译 + 待 VM** |
| **E8** (D-25) | **discard/TRIM：按 Lead 裁定暂缓** | 驱动仍 `caps = 0u` `:2967`、`discard_sectors = NULL` `:2969` | Lead 2026-11-11：API 加成员（v1.8.0）、触发点归 40，"驱动侧等库侧触发点就绪再接，别自己造"。⇒ 本轮**不写 IOCTL 协议**，只登记（见 §6.5） | **按裁定不做** |
| **E9** (D-02) | **`ntfs_attrs` 恒等透传：判定不接** | 驱动 `:8850-8851`、`:9449` | A0 的 `stfs_win_map_ntfs_attrs` 是**恒等赋值**（`semantics.c:101`）⇒ 接过去零行为差，只多一次调用。真正的权威是 40 层属性区，驱动本来就只是搬运 | **明确不改**（理由入档，防下一个人当缺陷重报） |

### 6.2 构建脚本改动（让 A0 进内核）

| 改动 | 行号 | 为什么 |
| :--- | :--- | :--- |
| 新增 `A0_DIR` / `A0_SRCS = (path_win.c, semantics.c)` | `drvbuild.py:69-83` | 驱动现在真的调 A0（E1/E2/E3），必须编进闭包 |
| `base_inc` 加 `-I A0-Windows集成层` | `drvbuild.py:341-344` | 让 `#include "stfs_winmap.h"` 可解析 |
| 新增 `[1b]` 步骤：编 A0 两个源 | `drvbuild.py:355-372` | 与共享库同一套 CFLAGS（`-ffreestanding -mno-red-zone`）—— A0 无 OS 头，可编 |
| 链接列表加 `*a0_objs` | `drvbuild.py:376-380` | 否则 `stfs_win_is_reserved_name` 等符号 undefined |
| **`adapter.c` 不编** | 同上（注释写明） | 它的操作表形态假定"核心由调用方注入"（进程边界），内核里没有对端；继续由 A0 自己的用户态测试覆盖 |

### 6.3 Lead 侧需要的判据命令（我跑不了的那一步）

```
set STFS_TOOLS=F:/Workspace/.tools
python windows-driver/drvbuild.py --check
python windows-driver/drvbuild.py --all
```
期望：rc=0、`[1b] a0 objs = 2`、产出 `stfs.sys`。若 A0 的源在 WDK 头集下报错，最可能的两处是
（a）`stfs_winmap.h` 里的 `STFS_ALIGN8` 与 km 头冲突、（b）`path_win.c` 用了 km 不提供的 `stdint` 形式 —— 都在编译输出里一眼可判。

### 6.4 本轮明确没做（附理由，避免被当成漏项）

| 项 | 理由 |
| :--- | :--- |
| D-05 / D-06（WTF-8 编解码换 A0） | 语义**未验证**：`RtlUnicodeToUTF8N` 对未配对代理的行为没有实测；换错会把"名字变了"带进盘上数据。前置判据 = 构造 `UNICODE_STRING{L"\xD800"}` 看是否 `ED A0 80` |
| D-07（`event_push` / 变更通知） | 需要 40 层先有生产者；驱动侧只能"挂起 IRP"，没有生产者就是永远不完成 —— 现状"如实拒绝"是对的 |
| D-08…D-21（80 翻译层 9 条 / 90 prog_* 4 条 / 60） | 不是驱动单方面能接的：80 需要驱动改走翻译层（大改，须单独一轮 + 性能判据）；90 需要策略归属裁定；60 需要 05 表成员 |
| D-12（`stfs_st_batch_run_ring`） | 需先启 `ring_capacity`（现恒 0）⇒ 与 80 的接线同一条线 |
| D-24 / D-26 / D-31（stats 通道 / 回收站 / tables_present） | 三条都要"先裁定再动"：stats 是 API 通道问题（R8）；回收站是**语义选择**（关掉 or 接 sweep，须人类定）；tables_present 要与文档同批改 |
| D-29 / D-30 / D-33（README 两处过期 + 门禁 RO-only） | D-33 在 `verify/` 写入域（Lead 的），D-29/D-30 要跟 D-27 的"驱动绕过公开 ABI"声明同批改，避免同一段文字改两次 |

### 6.5 Lead 转派两条：**驱动侧证据**（按你的要求补列）

| 项 | 驱动侧证据（改前 → 改后） | 判据 | 状态 |
| :--- | :--- | :--- | :--- |
| **① SMART 全链** | 改前 `mctx.storage.host` 只填三项（struct_size/cookie/barrier，原 `:3153-3155`）⇒ `smart_read` 恒 NULL ⇒ `storage_smart.c:188` 走不可用分支、`:153` `smart_available=0`；`stfs_st_smart_poll` 产品侧 0 调用者。改后：`smart_read = WinSmartRead`（`:3354-3355`）、挂载后 `StfsWinSmartPollOnce`（`:3387`）、取页 `IOCTL_STORAGE_PREDICT_FAILURE`、属性页按 ATA 12 B 布局解析（id/flags/value/worst/raw48） | 真 ATA 盘：diag `SmartAvail=1` + `SmartHealth`/`SmartRealloc` 非 0；非 ATA：`SmartAvail=0` + `SmartIoctlRc` 有值。**这是可红可绿的判据，不是恒 0** | 代码已落，**未编译、未真机** |
| **① event_notify（阈值跃迁）** | 改前该成员从未赋值 ⇒ `storage.c:240-242` 恒 `NOT_SUPPORTED`、`events_notified` 恒 0。改后 `event_notify = WinEventNotify`（`:3354-3355`），落 `EvNotifyN/EvKind/EvOffLo/EvLen` | 30 层只在 `storage_smart.c:225-247` 的"未恶化→恶化"跃迁时调一次 ⇒ `EvNotifyN≥1` 即证明阈值事件真的到了宿主；无事件时应恒 0（双向可判） | 代码已落，**未编译、未真机** |
| **② discard/TRIM** | 驱动侧现状（未动）：`caps = 0u` `:2967`、`discard_sectors = NULL` `:2969`；`stfs_st_discard_*` 0 命中。按你的裁定：**触发点归 40、API 成员你加、Windows IOCTL 归水泥** ⇒ 驱动这边**只保留回调位**，等库侧就绪再接，不自造协议 | 将来：删除文件后设备收到 UNMAP（`tools/d0_discard_probe.c` 同款探针）；卸载态批量 TRIM | **按裁定暂缓** |

### 6.6 新增 API 需求（本轮发现的第 12 条）

| ID | 需求 | 证据 |
| :--- | :--- | :--- |
| **R12** | `stfs_device_health_t`（`stfs.h:1738-1747`）**没有温度字段**，而 30 层内部 `stfs_st_smart_state_t.temperature_celsius`（`storage.h:270`）有值。你在判据里要的"非 0 温度"**在产品面取不到** | 驱动能拿到的只有 `stfs_st_smart_poll` 的 `stfs_device_health_t` 出参（7 个字段，无温度）⇒ 要么给结构尾部加 `temperature_celsius`（只增不减，MINOR），要么把"温度"从判据里去掉，只留健康度/重映射扇区 |


---

### 6.7 工作树卫生（需要 Lead 收尾，我做不了）

本会话**禁止删除文件**（`Remove-Item` / `cmd del` / `node fs.unlink` 全部 `Access is denied`；只能写、不能建目录、不能删）。因此留下两个**我造的探针产物**（都不是产品文件）：

- `windows-driver/_drvwin_probe.txt`（1 字节，为验证写权限）
- `windows-driver/_mkdirtest/x.txt`（为验证"能否建目录"）

请在你的提交前 `git clean -fdx windows-driver/_drvwin_probe.txt windows-driver/_mkdirtest`，或手工删掉。两个文件都**不在** `git status` 的已跟踪集合里（是 `??`），不影响 diff。

### 6.8 diff 复核记录（我唯一能做的"编译替代"）

`git diff` 逐 hunk 读过：`stfs_win.c` +286 行 / −16 行；`A0/path_win.c` +30；`A0/stfs_winmap.h` +10；`drvbuild.py` +34。
复核过的点：① 三处 OEM 比较都被 helper 取代且**返回码不变**（`!= FALSE` / `== FALSE` 的方向逐个看过）；
② 两处分隔符替换的**入参缓冲所有权**与原来一致（都是自有池块，就地改）；③ 保留名闸的两条退出路径都做了资源归还（`DropHandles` + `ExFreePoolWithTag` + `ObDereferenceObject`）；
④ `IRP_MJ_POWER` 分支在 `IoAcquireRemoveLock` 与 `ExAcquireResourceSharedLite` **之前**；
⑤ 新回调用 `InterlockedIncrement` 计数（不是布尔写常量 1 —— 那是本仓 §九 明确点名的坏模式）。

### 6.9 R5 事实交底（Lead 第 3 条要的三问）

**① 三处 OEM4 判定的各自用途（改后行号）**

| 站点 | 位置 | 判定用途 | 判据强度 |
| :--- | :--- | :--- | :--- |
| 早门 | `:7600-7632`（`IRP_MN_MOUNT_VOLUME` 内，**`IoCreateDevice` 之前**） | **避免抢占设备名**：非 StFS 的 spurious 广播（系统盘 Reserved/MSR 分区，空闲时约 6 次/分钟）不得先占住 `\Device\StfsVol`（否则真挂载撞 `DevNameBusy`）。它**不是**身份判据 | 最弱（4 字节） |
| 晚门 | `:3170-3200`（`StfsWinOpenVolume` 内，`ledger_parse` **之前**） | 纵深防御：早门被跳过（取不到容量/预读失败 ⇒ `MountIdEarlySkip`）时仍能拦 | 弱（4 字节） |
| 验卷 | `:7955-8005`（`IRP_MN_VERIFY_VOLUME`） | **介质是否还是我挂的那个**（I/O 管理器在"介质可能变了"时问） | **最弱且不安全** —— 见 ② |

**② 只靠总账魔数 + 格式版本够不够？—— 够，而且比现在**更强**；但有一个前提必须先说清**

- 总账解析（`stfs_sp_get_safepath_v1().ledger_parse`）读**分区相对 LBA 65536**，校验魔数 `STFS_LEDG1` + CRC，是**唯一权威身份**（`stfs_win.c:3019-3029` 的注释与 `README.md:248` 都这么写）。
- ⇒ 用总账判身份**不比 OEM4 弱**（OEM4 只是"同构 NTFS 的 VBR 串"，任何 StFS 卷都有）。
- ⇒ 但**成本不同**：早门的全部价值是"别为不是我的盘付代价"；`ledger_parse` 需要一个 `stfs_safe_context_t` + `stfs_safe_ledger_result_t`（后者约数百字节，驱动今天要 `ExAllocatePoolWithTag`，见 `:3228-3230`）。早门若改走它，就要在**建设备之前**分配池块 —— 可接受，但要一次单独的改动。
- **②的一个真缺陷（本轮新发现，D-39）**：验卷只比 4 字节 OEM ⇒ **两块不同的 StFS 盘互换时，验卷照样回 SUCCESS**。而 `d->info.uuid`（盘上 uuid，`:3541` 已用于 VolumeSerialNumber）就在手边，总账里也有 uuid —— 只差一个"读回来比对"的入口。**这不是"加强"，这是修一个判据错**：验卷的语义就是"还是不是同一卷"。

**③ 我希望的 API 形态（不建卷上下文、不分配、一次扇区读）**

```c
typedef struct stfs_volume_identity {
    uint32_t struct_size;                 /* = sizeof */
    uint32_t is_stfs;                     /* 1 = 总账魔数+CRC 通过；0 = 不是本文件系统 */
    uint8_t  uuid[16];                    /* 盘上卷身份 —— 验卷靠它，不靠 OEM 串 */
    uint32_t cluster_size;
    uint32_t format_version_disk;         /* 四个格式版本，供"认不认得这卷"的判定 */
    uint32_t format_version_storage;
    uint32_t format_version_meta;
    uint32_t format_version_journal;
    uint64_t vol_attrs;                   /* 含 STFS_VOLATTR_DIRTY_FROM_CRASH */
    uint64_t total_sectors;
} STFS_ALIGN8 stfs_volume_identity_t;

/* 只读一次总账（+ 可选一次 VBR），**不建卷上下文、不分配、不取句柄**。
 * 语义与 ledger_parse 同一权威，只是把"识别"从"挂载"里拆出来。 */
stfs_status_t stfs_volume_identify(const stfs_sp_device_t *dev, uint32_t timeout_ms,
                                   stfs_volume_identity_t *out);
```

落地后驱动三处变成：早门 `identify(...).is_stfs == 0 ⇒ UNRECOGNIZED_VOLUME`（不建设备）；晚门同判；
验卷 `identify(...).uuid != d->info.uuid ⇒ 卸卷`。**驱动里 `'S','T','F','S'` 字面量与 `StfsWinVbrIsStfs` 整段删除**（这就是 §6.1 E4 说的"届时整段删除"）。
不这么做的代价：这三处会永远停在"4 字节 OEM"，而 `stfs_volume_identify` 一旦有 uuid，驱动就再没有理由自己读扇区 0。

### 6.11 公开 ABI 收口 · 第一段（Lead 2026-11-11 指派「先把 15 条收口」）

**做了什么**（一个变量：依赖面从"包根头直连"变成"公开表"）：

| 项 | 改动 | 位置 |
| :--- | :--- | :--- |
| 设备扩展加表指针 | `const stfs_api_v1_t *api` | `stfs_win.c:1943-1950`（`STFS_WIN_DEV` 尾部） |
| **挂载第一件事取表 + 验表** | `stfs_query_interface(ABI_MAJOR, ABI_MINOR, &api)`；校验 `struct_size` / `abi_major` / `safepath`/`volume_close`/`file_open` 非 NULL；任一不符 ⇒ **挂载失败**（fail-closed，**不退回直连**） | `:3128-3158`（在 `StfsWinOpenVolume` 里，早于任何库调用） |
| L4 入口表改走表 | `stfs_sp_get_safepath_v1(&d->sp)` → `d->api->safepath(&d->sp)` | `:3244` |
| 卷关闭改走表 | `stfs_meta_volume_close(d->vol)` → `d->api->volume_close(d->vol)`（两处；FreeDev 侧的不变量是 `opened ⇒ api != NULL`，**不写 NULL 兜底**，否则又留一条旁路） | `:2629`、`:3496` |
| 文件打开改走表 | `stfs_meta_file_open(...)` → `d->api->file_open(...)`（两处） | `:8369`、`:8502` |
| 构建闭包 | `[1c]` 步骤编 `05/assembly.c` + `D0/{d0_format.c, d0_selfdesc.c}` 并链进 .sys | `drvbuild.py:84-105`（常量）、`:390-407`（步骤）、`:410`（链接） |

**为什么这条最便宜**：`.safepath = stfs_sp_get_safepath_v1`、`.volume_close = stfs_meta_volume_close`、
`.file_open = stfs_meta_file_open` 在 `05/assembly.c:708/715/742` 都是**直接别名**（签名逐字一致）⇒ 零适配。

**判据（外部事实）**：
- `grep -c "stfs_sp_get_safepath_v1(" stfs_win.c` = **0**；`stfs_meta_volume_close(` = **0**；`stfs_meta_file_open(` = **0**（改前分别 1/2/2 处）。
- diag：`ApiRc=0` + `ApiStruct=sizeof(stfs_api_v1_t)` + `ApiMinor=<ABI minor>` + `ApiOk=1`。
- **反向自检**：把请求的 minor 改成 `STFS_ABI_MINOR+1` ⇒ `stfs_query_interface` 必回 `ABI_MISMATCH`
  （`assembly.c:823-826`）⇒ `ApiBad=1` 且挂载失败。这条能证明"取表真的在跑"，不是摆设。

**已知代价（如实记账，不粉饰）**：链接 `assembly.c` 会拖进 `.volume_format = d0_volume_format`
（`assembly.c:758`）⇒ 必须把 `d0_format.c` + `d0_selfdesc.c` 编进 .sys。**内核里会多进一条本层永不调用的"格式化"实现。**
彻底解法就是 Lead 已裁的 `stfs_kernel_v1_t`（v1.10.0）—— 那张表不含 `volume_format`，届时本项退回只编 `assembly.c`。

**还剩 12 条没搬（都在 `ea_*` 适配器后面，需要构造 `stfs_*_options_t`）**：
`volume_flush`（表成员要 `(volume, sync)`，驱动现在调 40 的 `(vol, 1u, &result)`）、
`file_read`/`file_write`/`file_truncate`/`file_get_attr`/`file_set_attr`、
`dir_create`/`dir_enum`/`dir_remove`/`dir_rename`（表侧走 `ea_dir_*`，从父句柄反推卷）、
`dir_remove_subject`（**表里没有这个成员**，只有按名字的 `dir_remove` ⇒ 要么补成员，要么驱动改按名字删）。
这 12 条的搬迁**不是机械替换**：每一条都要把驱动当前的实参拼成 API 的 options 结构，并处理"出参结构"的差异 ⇒
必须单独一轮 + 逐条判据（建议每条一提交，一条一个 `--only-drv` 门禁）。


### 6.12 【**P0 安全缺陷**】alloc-truth 改分页 + incomplete 纪律（lib-40 交来的补丁，已落）

**改了什么**（`stfs_win.c:2735-2800`，`StfsWinAllocRebuild`）：
- `stfs_meta_alloc_walk_used`（一次遍历）→ **`stfs_meta_alloc_walk_paged`** 分页循环（`meta.h:1722`）
- 逐页 `page.incomplete != 0 ⇒ incomplete = 1`（**不跨页累计** —— 40 侧每页 memset，契约如此）
- `incomplete ⇒ AllocWalkIncomplete=1 + return 1` ⇒ **不 seal / 不 defrag / 不回收**，挂载失败
- 新 diag：`AllocWalkPage` / `AllocWalkRc` / `AllocWalkSkipped` / `AllocWalkIncomplete`（原 AllocWalkExt/Clu/AllocNoteFail 保留）
- 上界 `pages < 1000000`（令牌不前进 = 实现坏了，别死循环）；回调 `WinAllocWalkNote` **未改**

**Lead 2026-11-11 裁定：按 P0 安全缺陷记账，不是「纪律对齐」。** 理由：改前 `ws.incomplete` 被**完全忽略** ⇒ 冻结视图（快照/子卷）损坏时库按设计少报，本层却照样 `seal` 并把少报的簇当空闲发出去 —— **不可恢复的覆盖**。

**为什么仍是直连而不是表成员（关键，别被下一份补丁误导）**：
- API 成员 `alloc_walk` 的签名是 `(volume, const stfs_alloc_walk_options_t *, stfs_alloc_walk_result_t *)`（`stfs.h:2212-2214`），**发 `stfs_alloc_entry_t` 记录**、数组由调用方给；
- 40 的实现 `stfs_meta_alloc_walk` 是 `(volume, cursor, fn, cookie, max_extents, stats, next)`（`meta.h:1736-1740`），**回调形态**；
- ⇒ **两者不是同签名**，`meta.h:1728` 那句「与 API 成员同签名」是**头文件里的错误陈述**（已回给 lib-40）；
- ⇒ 且 `05/assembly.c` **没有** `.alloc_walk` 初始化器（grep = 0）⇒ 表里是 NULL ⇒ 现在若把 `api->alloc_walk == NULL` 加进 fail-closed 校验，**每次挂载都会失败**。所以**没加**，等 05 接好。

**判据**：正 = 挂载成功且 `AllocWalkIncomplete` 不出现；负 B = `max_extents` 改 1 ⇒ `AllocWalkPage > 1`（默认 0 ⇒ 通常 1 页；要这条判据就得加 `Parameters\AllocWalkMaxExtents` 开关，等 lib-40 点头再加）；负 A（不完整必须拒）需要"冻结视图读不出"的卷夹具 —— **我这边造不出来**（无 VM、驱动不造卷），等 lib-40 的夹具。

### 6.13 新增 API 需求 R13 / R14

| ID | 需求 | 证据 / 卡住什么 |
| :--- | :--- | :--- |
| **R13** | 表里补 **按主体删除**（`dir_remove_subject` 形态）。Lead 倾向「驱动改按名字删」，我**反对**：驱动自己的历史记录 `stfs_win.c:9007-9010` 写明 task-26 的缺陷正是「用 FCB 自含旧名直接 `dir_remove`，别的句柄改名后又新建同名文件时会**删错对象**」；`:9043` 现用 `dir_remove_subject` 是**修好的形态** ⇒ 按名字删**可达但错误**（不是不可达），不能为省一个表成员退回旧缺陷 | 表里只有按名字的 `dir_remove` |
| **R14** | 05 需要 `ea_alloc_walk` 适配器：把 40 的回调形态翻成 API 的 `opts->entries[]` + `result`；并要定 `stfs_alloc_entry_t.owner_generation`/`owner_log_cluster` 在回调不给这两字段时怎么填（允许 0 还是扩回调） | `stfs.h:2212` vs `meta.h:1736` 签名不同；`05/assembly.c` 无 `.alloc_walk` |


### 6.14 编译判据（Lead 代跑，逐轮原文摘要）—— 这是我唯一拿不到的那一步

| 轮 | 命令 | 结果 |
| :--- | :--- | :--- |
| 第二轮（E1–E7） | `STFS_TOOLS=F:/Workspace/.tools python windows-driver/drvbuild.py --all` | rc=0；共享各包 **OK=64 FAIL=0**；`[1]` obj **644885 B**；`[1b]` **a0 objs = 2**；`[2]`/`[3]`/`[4]` PASS；`stfs.sys` **388608 B**。唯一失败 `[5] 签名`（证书库无该 subject，与代码无关） |
| 收口第一段（§6.11） | 同上 | rc=0；obj **662881 B**（+18 KB，符合"多接了表"）；`[1c]` **api objs = 3**；`stfs.sys` **415232 B**。**`d0_format.c` 在 `-ffreestanding` 下没有报 memcpy/memset 缺失**（我预判的风险点未发生） |

⇒ 结论：**E1–E7 + 收口第一段 全部过编译器、过链接、过 PE 校验**。仍未验证的只有真机行为（SMART / POWER / 保留名三条）与 alloc-truth 的负对照 A。

### 6.15 反向自检已固化成编译变体（Lead 要求"保留成用例"）

`-DSTFS_WIN_TEST_API_MINOR_PLUS1`（`stfs_win.c:3153-3159`，默认关，与 `STFS_WIN_TEST_BAD_SPDEV_MAGIC` 同一套路）：
请求 `STFS_ABI_MINOR + 1` ⇒ `assembly.c:823-826` 拒发表 ⇒ 期望 `ApiRc = ABI_MISMATCH`、`ApiBad = 1`、
`Mounted = 0`、`MountFail = 1`，且 **`IoReads == 0`**（一个盘字节都不读就拒绝）。
这条比"正向 grep 到调用点"更硬：它证明取表结果**真的在闸挂载**。


### 6.16 本会话现在能自己编译了（环境修复 + 三份构建证据）

**结论**：不再是"只能等 Lead 代跑"。根因是**环境**，不是权限：

1. `F:/Workspace/.tools` 对子进程**不可建目录**（`python os.makedirs` → `WinError 5`；`New-Item` 也拒），
   而 zig 每次编译都要在 `ZIG_LOCAL_CACHE_DIR` 下建 `tmp/<hash>` ⇒ 每个源文件都报
   `failed to create output directory ...: AccessDenied`，**看起来像 64 个编译失败**，其实是环境不可写。
2. `drvbuild.py:_env()` 原来**硬编码** cache 到 `TOOLS` ⇒ 无法绕开。已改为可覆盖
   （`STFS_ZIG_GLOBAL_CACHE` / `STFS_ZIG_LOCAL_CACHE`，默认行为不变，`drvbuild.py:163-176`）。
3. 把 objdir / outdir / 两个 cache 全指到 `F:/Workspace/.tmp-drvwin/`（可写）⇒ **构建成功**。

**我这边实跑的三份产物（本机，`--no-sign`）**：

| 构建 | 命令 | obj | .sys | rc |
| :--- | :--- | --: | --: | --: |
| 正常 | `drvbuild.py --all --no-sign` | 665107 B | **416256 B** | 0 |
| 负对照 A | `--define STFS_WIN_TEST_API_MINOR_PLUS1 --out-name stfs-nc-api.sys` | 同 | 416256 B | 0 |
| 负对照 B | `--define STFS_WIN_TEST_ALLOC_INCOMPLETE --out-name stfs-nc-alloc.sys` | 同 | 416768 B | 0 |

**二进制层面的外部判据（不是源码 grep）**：UTF-16 宽字符串在产物里的存在性——
`AllocWalkInjected` 只出现在**负对照 B** 的 `.sys` 里，正常构建与负对照 A 都没有
（`stfs.sys`=false / `stfs-nc-alloc.sys`=**true** / `stfs-nc-api.sys`=false）。
⇒ 证明 `#ifdef` 变体**真的进了二进制**，不是"写了没生效"。

**新增的两个可判开关**（都在驱动侧，lib-40 要求）：

| 开关 | 类型 | 作用 | 判据 |
| :--- | :--- | :--- | :--- |
| `Parameters\AllocWalkMaxExtents` | 注册表 DWORD（默认 0 = 不限） | 分页页大小。非 0 ⇒ 直接传给 `stfs_meta_alloc_walk_paged` 的 `max_extents` | 非 0 时 `AllocWalkPage > 1`；**只断言"页数>1 且总条数/总簇不变"**（粒度是项，一页可能超发，契约 ②） |
| `-DSTFS_WIN_TEST_ALLOC_INCOMPLETE` | 编译变体（默认关） | 把 `incomplete` 硬置 1 | `AllocWalkInjected=1` + `AllocWalkIncomplete=1` + **`AllocSealRc` 不出现** + 挂载失败 |

**仍未验证的（诚实）**：以上全是**编译/链接/产物**层面。真机行为（SMART、POWER、保留名、
以及负对照 A/B 的 diag 读数）需要 VM；本会话无 VM。


### 6.17 公开 ABI 收口 · 剩余 12 条：**已搬 10 条，剩 2 条有硬理由**（每条都编过）

**结果**：表成员使用面从 3 个扩到 **12 个**；驱动里对这 12 个包内符号的**直接调用归零**（grep 实测）。

| # | 表成员 | 驱动调用点（改后） | 等价性依据（外部事实） |
| --: | :--- | :--- | :--- |
| 1 | `safepath` | `StfsWinOpenVolume` 取 L4 表 | 直接别名（`assembly.c:708`） |
| 2 | `volume_close` | `StfsWinFreeDev`、RW 重开 | 直接别名（`assembly.c:715`） |
| 3 | `file_open` | `StfsWinCreateLeaf` ×2 | 直接别名（`assembly.c:742`） |
| 4 | `file_get_attr` | `StfsWinGetAttr`、追加写路径 | `ea_file_get_attr`（`assembly.c:281-289`）= `slot_of(handle)→volume` + 同一实现 |
| 5 | `file_truncate` | `CreateLeaf` ×2、`SetInfo(EndOfFile)` | `ea_file_truncate`（`:360-368`）同上 |
| 6 | `file_set_attr` | `SetInfo(Basic)` | `ea_file_set_attr`（`:291-300`）同上 |
| 7 | `file_read` | `StfsWinRead` | `ea_file_read`（`:346-357`）= `slot_of(opts->handle)` + 同一实现 |
| 8 | `file_write` | `StfsWinWrite` | `ea_file_write`（`:371-382`）同上 |
| 9 | `dir_create` | `StfsWinCreateLeaf` | `ea_dir_create`（`:187-206`）**先试 `stfs_meta_ctx_of(parent)`：卷句柄 = 根目录**，否则 slot→volume |
| 10 | `dir_enum` | `StfsWinLookupRaw`、`StfsWinDirControl` | `ea_dir_enum`（`:212-228`）同上（两种父句柄都覆盖） |
| 11 | `dir_remove` | `CreateLeaf` 回滚路径 | `ea_dir_remove`（`:231-250`）同上 |
| 12 | `dir_rename` | `SetInfo(Rename)` | `ea_dir_rename`（`:253+`）同上 |

> **关键核对（差点判错）**：我一开始以为 `dir_*` 不能搬，理由是"驱动会把 `d->vol` 当 parent 传进去，而 ea_ 用 `slot_of` 会失败"。
> 读了 `assembly.c:196/220/240/262` 才发现 ea_ **第一件事就是 `if (stfs_meta_ctx_of(parent) != NULL) ⇒ 父句柄就是根目录`** ⇒ 两种形态都覆盖。
> **结论：先读实现再下结论**（这条写下来防我下次又凭印象判）。

**判据（全部本机实跑，不是转述）**：

| 判据 | 结果 |
| :--- | :--- |
| 12 个符号的直接调用 grep | **全部 0 命中**（`stfs_meta_file_get_attr` 我把注释里的调用形式也改掉了，免得把注释算成调用点） |
| 构建 | `drvbuild.py --all --no-sign` **rc=0**；`stfs.sys` **416256 B**；PE 校验 PASS |
| 表成员使用面 | `d->api->{dir_create,dir_enum,dir_remove,dir_rename,file_get_attr,file_open,file_read,file_set_attr,file_truncate,file_write,safepath,volume_close}`（12 个） |

**剩下 2 条（有硬理由，不是没做）**：

| 符号 | 为什么不能机械搬 | 处置 |
| :--- | :--- | :--- |
| `stfs_meta_volume_flush`（2 处：`StfsWinFlush`、`StfsWinPnP`） | 表成员 `volume_flush(volume, sync)` **不带出参**；`ea_volume_flush`（`assembly.c:70-74`）把 `stfs_st_flush_result_t` **按值接收即弃**。而驱动用它的 `shards_written` / `device_barrier` 落 `FlushShards`/`FlushBarrier` 两个 diag 键 —— 那是 R-16「先数据、后提交点」在**现场唯一可读的证据**（`stfs_win.c` 的 barrier 接线注释）。接了就等于**为了形式统一而删掉证据** | **保持直连**；报 **R15**：API 增一个带出参的 flush 形态（或让出参可选），落地后再搬 |
| `stfs_meta_dir_remove_subject`（1 处：`StfsWinCleanup`） | 表里**没有**这个成员（只有按名字的 `dir_remove`）。改按名字删 = 退回 task-26 的缺陷（`stfs_win.c:9007-9010` 原文记载） | 等 **R13**（Lead 已批，v1.10.0 落 `dir_remove_subject` 成员） |

### 6.18 新增需求 R15

| ID | 需求 | 证据 |
| :--- | :--- | :--- |
| **R15** ✅**已批（Lead 2026-11-11，v1.10.0）** | `volume_flush` 需要**带出参**的形态（`stfs_st_flush_result_t` 或等价字段：`shards_written` / `device_barrier`），否则驱动搬过去会丢掉 `FlushShards`/`FlushBarrier` 两个现场判据。**Lead 落 `flush_ex(volume, sync, stfs_flush_result_t *out)`（表尾追加）；老 `volume_flush` 保留不动；`ea_volume_flush` 改调带结果形态并回填。** 驱动搬完的判据 = `FlushShards`/`FlushBarrier` 与搬之前**逐值相同** | `assembly.c:70-74`（按值接收即弃）；驱动 `StfsWinFlush` 用这两个字段落 diag |

### 6.19 一个会毁掉 review 的坑：**多行编辑后必须核 EOL**（本块踩到并修好）

现象：`windows-driver/README.md` 在 HEAD 里是 **LF-only**（714 LF / 0 CRLF），我改完之后变成 **CRLF**（767 CRLF），
`git diff --stat` 从「58 增 5 删」变成 **「767 增 714 删」** —— 整个文件都算改了，**真实改动被淹没**。

判据（外部事实，两条命令就能核）：
- `git cat-file blob HEAD:<path> | ...` 数 CRLF ⇒ HEAD 是 0；
- `git diff --ignore-cr-at-eol --stat` ⇒ 只剩真实改动（本例 58/5）。

修法（本块用的）：读全文 → `split("\r\n").join("\n")` → 用 write 工具写回（write 工具**逐字**保留我给的字节，
实测 `a\nb\nc\n` 写进去就是 0 个 CRLF）。**不要用 git 恢复**：本工作树的 `.git` 在
`F:/Workspace/nxfs-impl/.git/worktrees/...`，沙箱下 `git checkout` 会因 `index.lock` 权限失败。

**给所有人的提醒**：本仓 HEAD 全是 LF。改文档前后各核一次 EOL，否则你的 5 行改动会显示成 700 行。

---

## 7. 方法与未做（诚实交代）

**做过**：`stfs_win.c` 10825 行全量符号普查（`stfs_*` 调用点按包分组计数）；214 个函数定义清单；分派表/FSCTL/IOCTL/PnP 逐分支行号；A0 四个 .c + 头文件逐行读；全仓 12 个 A0 符号 + 11 个关键库符号的非测试消费者扫描（`.c/.h/.py`，排除 `/test/`）；`drvbuild.py` 构建闭包；`05/assembly.c` 表成员与 `ea_*` 适配器签名；`fs-api-design/stfs.h` 的 `volume_open_options`/`host_alloc_fns`。

**未做（不冒充）**：
- **未编译**：沙箱禁止子进程建目录 ⇒ zig 的 `tmp/<hash>` 建不出来（三条实证见 §6.0）；`drvbuild.py` 的 `mkdir`（`:216`）同样被拒。⇒ 第二轮 7 条改动**没有过编译器**，替代判据只有 `ast.parse` + 全文件括号平衡 + 分段自平衡。
- **未上机**：本轮所有"影响"均为静态代码路径推断；D-34（POWER）与 E6（SMART）明确标"未验证"。
- **未验证** `RtlUnicodeToUTF8N` 对未配对代理的行为（D-05/D-06 的前置）。
- 未逐条核对 40 层 `dir_remove` 在 RECYCLE 配置下的簇回收路径（引 AUDIT-WIRING #6 的结论，未独立复算）。
- 未审计 `cement/`（旧流在推）与 `windows-format/`（范围外）。
- 行号以本机 2026-11-11 21:1x–21:4x 的工作树为准；他人未提交改动会让行号漂移（§0 已记 3 处历史漂移）。
- 本轮改动后 `stfs_win.c` 行数变化（+约 190 行），**所有旧行号（含本报告 ① 的入口表）已按改后工作树重新取过**；但 `AUDIT-WIRING`/`T19-CORRECTION` 里引的旧行号仍会继续漂移 —— 引用时以本报告为准。


---

## 附录 A · 44 个包内符号逐条表（Lead 要的 API 设计主输入）

口径：`定义` = 包根头里的声明行；`驱动调用点` = `stfs_win.c` 现行号（本轮改动后）。
判定三档：**可进 API**（有真实产品消费者、且语义是"权威"而非"实现细节"）/ **只该留在包内**（实现细节，进公开 ABI 会泄漏策略）/ **驱动自己该删**（本表结论：**0 条**）。
分组按你要求的三类，不合并。

### A.1 句柄槽（slot）—— 4 符号 / 24 站点

| 符号 | 定义 | 驱动调用点 | 用途一句话 | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| `stfs_meta_slots_attach` | `meta.h:1707` | `:3365` | 挂载前把**驱动自有的**槽数组装进上下文（dir/file 面见到 NULL 就明确失败） | **只该留在包内**（槽数组是驱动给的内存策略）⇒ 但驱动**必须**能调 ⇒ 走"内核生命周期面"而非 `stfs.h` |
| `stfs_meta_slot_alloc` | `meta.h:1710` | `:3506`, `:3776` | 从槽数组取一个对象句柄（目录/文件） | 同上 |
| `stfs_meta_slot_of` | `meta.h:1709` | `:3919`, `:3943`, `:4031`, `:4036`, `:8362`, `:8405`, `:8415`, `:8472`, `:8891`, `:9931` | 句柄 → 槽记录（归还/取 volume 前必用） | 同上 |
| `stfs_meta_slot_free` | `meta.h:1713` | `:3920`, `:3945`, `:4032`, `:4037`, `:8363`, `:8407`, `:8417`, `:8473`, `:8892`, `:9932` | 归还槽（每条失败路径都要还，否则漏槽） | 同上 |

**小结**：4 个符号 24 个站点，是**数量最大的一类**，且全部围绕"调用方提供槽数组"这一条策略。塞进 `stfs_api_v1_t` 会把"库怎么分配句柄"变成公开契约 ⇒ 建议 **新开 `stfs_kernel_v1_t`**（只含内核卷生命周期：slots + journal + blk_alloc + st 宿主面），公开 `stfs.h` 不收。

### A.2 日志桥（journal）—— 7 符号 / 8 站点

| 符号 | 定义 | 驱动调用点 | 用途一句话 | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| `stfs_journal_open` | `journal.h:494` | `:2823` | RW 挂载时打开日志区（提交点 WAL） | **可进 API**（RW 挂载的必要一步，任何宿主都要） |
| `stfs_journal_close` | `journal.h:498` | `:2611` | 关日志（卸载/失败回滚） | **可进 API** |
| `stfs_journal_head_read` | `journal.h:294` | `:2830` | 读日志头（当前代/校验） | **可进 API** |
| `stfs_journal_head_init` | `journal.h:270` | `:2851` | 全新卷初始化日志头 | **可进 API**（格式化/首挂） |
| `stfs_journal_head_write` | `journal.h:300` | `:2854` | 写日志头 | **可进 API** |
| `stfs_meta_journal_bind` | `meta.h:1647` | `:2606`, `:2869`, `:2877` | 把日志绑进 40 层卷上下文（RW 真值源 = bound≠0） | **可进 API** |
| `stfs_meta_journal_set_commit_hook` | `meta.h:1650` | `:2605`, `:2875` | 提交点回调（每次提交点前落日志） | **可进 API** |

### A.3 分配器宿主面 + 存储宿主面 —— 14 符号 / 18 站点

| 符号 | 定义 | 驱动调用点 | 用途一句话 | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| `stfs_blk_alloc_ctx_bytes` | `stfs_block_alloc.h:1023` | `:2661` | 分配器上下文要多少内存（驱动按此分配池块） | **可进 API**（否则驱动只能硬编码尺寸） |
| `stfs_blk_alloc_init` | `:1024` | `:2718` | 用 walk_used 播种后初始化分配器 | **可进 API** |
| `stfs_blk_alloc_note_extent` | `:1026` | `:2563`, `:2569` | 重建期把已用区间登记进分配器 | **可进 API** |
| `stfs_blk_alloc_seal` | `:1029` | `:2735` | 播种完成后封盘（此后只接受 reserve/release） | **可进 API** |
| `stfs_blk_alloc_reserve` | `:1045` | `:2453` | 分配 N 个连续簇（`alloc_clusters` 宿主回调的实现体） | **可进 API** |
| `stfs_blk_alloc_release` | `:1049` | `:2473` | 归还簇（`free_clusters` 的实现体） | **可进 API** |
| `stfs_blk_alloc_states` | `:1052` | `:2507`, `:2770` | 查簇状态（`query_states` 的实现体） | **可进 API** |
| `stfs_blk_alloc_space` | `:1056` | `:2527` | 已用/总量（`space_used` 的实现体） | **可进 API** |
| `stfs_blk_alloc_hold` | `:1125` | `:2477`, `:2773` | 保留区授权通道（`NOT_HELD` 时"标回空闲"的唯一合法路径） | **可进 API** |
| `stfs_blk_alloc_unhold` | `:1129` | `:2482` | 撤销 hold | **可进 API** |
| `stfs_blk_alloc_diag` | `:1059` | `:2742` | 分配器自述诊断（重建结果落 diag） | **可进 API**（否则"重建失败"在产品上不可见） |
| `stfs_st_flush` | `storage.h:784` | `:2124`（barrier 回调内）, `:3339` | 30 层刷盘（屏障语义的下发点） | **可进 API** |
| `stfs_st_cluster_is_bad` | `storage.h:823` | `:2429` | 坏道查询（`bad_query` 宿主回调的实现体） | **可进 API** |
| `stfs_st_geometry_default` | `storage.h:186` | `:2669` | 无总账时的引导几何（首次格式化/无账本） | **可进 API** |

### A.4 已在 API 表里的（驱动应"改走表"，不是"加成员"）—— 19 符号 / 约 40 站点

| 符号 | 定义 | 驱动调用点 | 表成员 | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| `stfs_meta_volume_open` | `meta.h:1622` | `:3376`（另 `:3470` RW 重开） | `volume_open`（`ea_volume_open`，`assembly.c:151`） | **已在 API**，但缺 per-volume 缓冲字段（R1）⇒ 驱动今天必须自己填 `stfs_meta_context_t` |
| `stfs_meta_volume_close` | `meta.h:1626` | `:2620`, `:3456` | `volume_close`（直接别名） | **已在 API** ⇒ 可直接换 |
| `stfs_meta_volume_flush` | `meta.h:1630` | `:9045`, `:10681` | `volume_flush`（`ea_volume_flush`） | **已在 API** ⇒ 可直接换 |
| `stfs_meta_file_open` | `meta.h:1120` | `:8328`, `:8461` | `file_open`（直接别名） | **已在 API** ⇒ 可直接换 |
| `stfs_meta_file_read` | `meta.h:718` | `:9205` | `file_read`（`ea_file_read`） | **已在 API** |
| `stfs_meta_file_write` | `meta.h:1117` | `:9303` | `file_write` | **已在 API** |
| `stfs_meta_file_truncate` | `meta.h:721` | `:8470`, `:8586`, `:9670` | `file_truncate` | **已在 API** |
| `stfs_meta_file_get_attr` | `meta.h:692` | `:9085`, `:9295` | `file_get_attr` | **已在 API** |
| `stfs_meta_file_set_attr` | `meta.h:694` | `:9712` | `file_set_attr` | **已在 API** |
| `stfs_meta_dir_create` | `meta.h:1174` | `:8315` | `dir_create` | **已在 API**（并会顺带接上 `program_folder` 参数 ⇒ 与 D-09 同一条线） |
| `stfs_meta_dir_enum` | `meta.h:1171` | `:3825`, `:10251` | `dir_enum` | **已在 API** |
| `stfs_meta_dir_remove` | `meta.h:1140` | `:8401` | `dir_remove` | **已在 API** |
| `stfs_meta_dir_remove_subject` | `meta.h:1151` | `:8984` | `dir_remove`（同义，按主体） | **已在 API**（驱动用主体形态，表里只有名字形态 ⇒ 可能需补一个成员） |
| `stfs_meta_dir_rename` | `meta.h:1154` | `:9911` | `dir_rename` | **已在 API** |
| `stfs_meta_path_resolve` | `meta.h:1206` | `:4007` | — | **可进 API**（路径分类的唯一权威，纯查询） |
| `stfs_meta_name_fold_eq` | `meta.h:1384` | `:3834` | — | **可进 API**（大小写折叠是盘上真相，驱动不许自写） |
| `stfs_meta_alloc_walk_used` | `meta.h:1688` | `:2727` | — | **可进 API**（分配器播种的唯一枚举面） |
| `stfs_sp_get_safepath_v1` | `safepath.h:301` | `:3204` | `safepath`（直接别名） | **已在 API** ⇒ 可直接换 |
| `stfs_sp_crc32c` | `safepath.h:318` | `:3739`, `:3751` | — | **可进 API**（驱动已用它算 VolumeSerialNumber；不许自造哈希） |

### A.5 三类之外的结论（一句话）

- **驱动自己该删 = 0 条**：44 个符号全部有真实用途，没有一条是"顺手 include 了包根头"。
- **可进 API ≈ 30 条**（A.2 全 7 + A.3 全 14 + A.4 里 6 条无表成员的 + R1 的缓冲字段）。
- **只该留在包内 = 4 条**（`slot_*`）⇒ 建议走 `stfs_kernel_v1_t`，不进公开 `stfs.h`。
- **已在 API、驱动该改走表 = 15 条**（A.4 有表成员的那些）：这是"驱动绕过公开 ABI"收口的**第一段**，也是最便宜的一段（表成员已存在，只差驱动改调用 + R1 补齐缓冲字段）。


