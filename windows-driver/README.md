# windows-driver — StFS 的 Windows 内核兼容层

这是 StFS 在 Windows 上的**内核侧入口**：一个文件系统驱动（`.sys`），把 Windows 的
FSD/IRP 语义转译成 StFS 的公开核心 API。它与仓库里 `A0-Windows集成层`（用户态
Win32→核心的进程边界）是**两件事**，不要合并理解。

## 0. 立场（统筹口径，改代码前先读）

| 必须放在 `.sys` 里 | 绝不允许放在 `.sys` 里 |
| --- | --- |
| Windows API ⇄ StFS API 的转译（IRP 分发、挂载、卷信息） | 盘上格式（总账/兼容区/目录项/文件对象的字节布局） |
| Windows 专有特性（VPB、FSCTL、PnP、缓存策略） | 目录解析、文件映射、分配、CoW、日志的**任何**逻辑 |

**取数据只有两条合法路径**：调我们的共享核心（`stfs_compat` / `stfs_storage` /
`stfs_meta` / `stfs_journal` / `stfs_alloc`），或调系统 API。第三条路——在本文件里
自己按字节解析盘上结构——是**禁止**的，那正是以前 bug 的来源。

共享核心与本层的唯一接缝就是 `stfs_sp_device_t` 的三个回调
（`read_sectors` / `write_sectors` / `capacity_sectors`）。本层负责把它们落到
Windows 的设备栈上，别的一概不管。

> **B9 加性硬化（本层是产出方，必须跟着改）**：`stfs_sp_device_t` 尾部现有
> `magic`（= `STFS_SP_DEVICE_MAGIC`，`0x31445053u`，小端 `"SPD1"`）与保留位
> `reserved2`（**必须为 0**），`struct_size` 必须自述为 `sizeof(stfs_sp_device_t)`
> （**56 → 64**）。核心侧 `stfs_sp_device_validate()` 会**在发任何一个 I/O 之前**
> 先过闸：魔数不符 / 保留位非 0 / 旧尺寸自述 ⇒ **如实拒绝**（不是崩溃，也不是静默跳过）。
> 本层填充点见 `windows-driver/stfs_win.c`（`spdev` 初始化处）。**只加不改**：
> 前面三个回调与 `cookie` 的偏移一字未动。


## 0b. 驱动与公开 ABI 的接缝（2026-11-11 裁定；**2026-12-09 按实测重写**）

**一句话**：本驱动**经过** `stfs.h` 的公开 ABI 表（`stfs_api_v1_t`）。挂载的第一件事是
`stfs_query_interface` 取表 + **验表**（`struct_size` / `abi_major` / 本层要用的成员非 NULL），
任一不符 ⇒ **挂载失败**（fail-closed）；**不退回直连** —— 退回就是又一条「看起来接上了」的旁路。

> **本节的来历（为什么要重写）**：它原来写的是 2026-11-11 的**改前事实**——「不经过 ABI 表、
> `stfs_query_interface` 0 命中、直接 include 6 个包根头、直接调 44 个包内符号」。B5 收口
> （2026-11-13）之后这四条**全部不成立**，但这段一直挂在驱动主 README 的第一屏，还被当成
> 「驱动绕过 ABI」的原始依据引用。手抄的数字没人重跑就永远不会红 ⇒ 2026-12-09 按实测重写
> （票 #22），数字改成**生成**。

<!-- GEN:driver-dep-surface:begin —— 由 `verify/gen_driver_dep_table.py` 从源码现算，**勿手改**（改代码后重跑；--check 会红） -->

| # | 事实 | 实测（`windows-driver/stfs_win.c`；注释与字符串字面量不计） | 复核方式 |
| :-- | :--- | :--- | :--- |
| 1 | 公开取表入口 `stfs_query_interface` | 全文 **8** 处：注释 **3**（`:6058`、`:12162`、`:12171`）、**真调用 5**（`:8075`、`:8258`、`:12183`、`:12186`、`:24966`；互斥分支（条件 `STFS_WIN_TEST_API_MINOR_PLUS1` / 默认支），运行时只走 1 支） | `git grep -n -w stfs_query_interface -- windows-driver/stfs_win.c` |
| 2 | 包的公开/契约头 include | **4** 处：`:119` `stfs.h`（ABI 契约）、`:120` `stfs_ea_o2.h`（ABI 契约）、`:153` `stfs_winmap.h`（A0 集成层公开头）、`:159` `mtn_fs_ops.h`（水泥契约，条件 `STFS_WIN_USE_CEMENT`）；另有驱动自有头 `:87` `stfs_names.h`、`:88` `vol_access_state.h`、`:128` `ktbl_handshake.h`（不算包/契约头） | `python verify/driver_no_pkg_includes.py`（包内头必须 0 处） |
| 3 | 引用的 `stfs_*` 符号（去重） | **214** 个：ABI 头 **80**、A0 集成层公开函数 **3**、驱动自有头 **3**、**包内 128**；**不在允许面** 128 个（`stfs_debug_chain_first`、`stfs_debug_chain_ndata`、`stfs_debug_chain_nseg`、`stfs_debug_map_blk`、`stfs_debug_map_first_lo`、`stfs_debug_map_len0`、`stfs_debug_map_n`、`stfs_debug_obj_clusters`、`stfs_debug_obj_i`、`stfs_debug_obj_kind`、`stfs_debug_obj_newcluster`、`stfs_debug_site`） | `python windows-driver/abi_baseline.py --explain`（绕过公开 ABI 必须 0） |

> 口径：`ABI 头` = `fs-api-design/stfs.h` 及其 include 的 `stfs_kernel_types.h`；`包内` = 落在
> 其余 `NN-*/A0-*/B0-*/D0-*` 包目录里的头（与 `verify/driver_no_pkg_includes.py` 的 ALLOW 口径同一套）。
> `--check` 会拿本节逐字比对源码：表过期 ⇒ rc=1。**已接 `gate_all.py` 第 1 步**，容忍度 0 ——
> 改了 `windows-driver/stfs_win.c` 的行号/引用面却没重跑本脚本，门禁直接红（修法：`python verify/gen_driver_dep_table.py`）。

<!-- GEN:driver-dep-surface:end -->

**为什么当年要绕（2026-11-11 上报的三类缺口，留档：看当时缺什么，不是现状）**

1. **per-volume 缓冲供给**（`stage_memory` / `obj_scratch` / `cluster_scratch` / `cache_memory` / `slots`）
   —— `stfs_volume_open_options_t`（定义在 `fs-api-design/stfs.h:1126`）当时只有
   `ctx_storage/ctx_size/host_alloc`，驱动只能自己填 40 的 `stfs_meta_context_t`。
2. **句柄槽面**（`stfs_meta_slots_attach/slot_alloc/slot_of/slot_free`，24 个站点）—— 表里没有成员。
3. **日志桥 + 分配器宿主面**（`stfs_journal_*` 5 个、`stfs_meta_journal_*` 2 个、`stfs_blk_alloc_*` 11 个、
   `stfs_st_flush/cluster_is_bad/geometry_default`）—— 表里只暴露了 `host_alloc` 三个函数。

**收口结果（三段，只增不减；2026-12-09 实测）**

| 段 | 当年要做的事 | 现状 |
| :-- | :--- | :--- |
| ① | 表里**已有**的成员（`volume_*/file_*/dir_*/safepath`）改走 `stfs_query_interface` | **达成**：`python windows-driver/abi_baseline.py --explain` ⇒ 直连 8 处 / 4 个符号**全部**是设计允许（A0 公开函数 + 取表入口），绕过公开 ABI **0**（2026-12-09 实测；2026-12-14 复测 = 9 调用点 / 5 个符号，其中 1 处已知例外 `stfs_sp_crc32c`，见 §B5①） |
| ② | 缺的三类进表或进内核子表 `stfs_kernel_v1_t` | **达成**：槽/日志/分配器宿主面都在内核子表里（驱动经 `ktbl.*` 用，例 `ktbl.slots_bytes`、`ktbl.slot_*`、`ktbl.journal_replay`）；成员数与调用点见 `docs/packages/windows-driver.md:47` |
| ③ | 驱动 `#include` 收敛到 `stfs.h` + 平台头 | **达成**：包内头 **0 处**（`python verify/driver_no_pkg_includes.py` ⇒ rc=0） |

> **为什么进内核子表而不是公开 `stfs.h`**：Lead 2026-11-11 裁定 —— 槽/日志/分配器宿主面属**内核生命周期**，
> 塞进公开 `stfs.h` 会把库的内部策略变成对外契约。

**纪律（继续守）**：不再新增对包内头的使用；需要新能力 ⇒ 报 API 需求（让库做），不许「先 include 再说」。
这条已经从「口头纪律」变成机械判据：`verify/driver_no_pkg_includes.py` 按 include 的**落点目录**判红。

> **遗留（不在本单范围）**：`stfs_win.c:6211-6213` 的注释仍在用旧口径写「事实（改前）」——
> 那是历史叙述、不是现状；本单只改文档，**没动代码注释**，要不要改由驱动线决定。

## 0c. 与 `A0-Windows集成层` 的关系（2026-11-11 起：**唯一权威实现**）

本驱动自 2026-11-11 起 `#include "stfs_winmap.h"` 并调用 A0 的**纯函数**（保留设备名、分隔符替换、
共享位映射）。理由：这四类映射是「Win32 ⇄ StFS」的语义，A0 已有一份**带契约与测试**的实现，
驱动里原来自己写了一遍 —— 那是「驱动复刻适配层能力」（CEMENT-FLOW 铁律 1）。

- 允许：A0 的**纯函数**（`stfs_win_is_reserved_name` / `stfs_win_path_to_stfs_inplace` /
  `stfs_win_map_share_flags` …）。A0 的三个 `.c` 只 include 自己的头、**不含 OS 头、不分配** ⇒ 可编进内核。
- 禁止：A0 的 **IPC 取表面**（`stfs_win_ipc_attach*`）—— 那是"进程边界"形态，内核里没有对端。
- 构建：`drvbuild.py` 的 `[1b]` 步骤编 `path_win.c` + `semantics.c` 并链进 `.sys`（`adapter.c` 不编）。

## 1. 单位与句柄（凭记忆改必错，这里存档）

* **LBA 与 count 的单位恒为 512 B FS 扇区**（`20-兼容层与安全路径/safepath.c` 里
  `#define STFS_SP_SECTOR_SIZE 512u`）。
* 设备块大小（512/4096）与 512 B 扇区之间的换算，**唯一所有者是包 20**；本层只负责
  把"512 B 扇区线性空间"正确落到真实设备块大小与对齐要求上。
* `capacity_sectors` 回调返回的**也是 512 B 扇区数**（与
  `safepath_platform_user.c` 的 `bytes / 512` 同口径）。
* **句柄 = 指针**：`stfs_handle_t` 就是 `stfs_sp_device_t *` 的地址
  （`30-存储抽象层/storage.c` 里 `(stfs_sp_device_t *)(uintptr_t)device`）。
  所以 `safe.device = (stfs_handle_t)(uintptr_t)&d->spdev` 是正解，不是 hack。
* `safe.cluster_size` / `io_timeout_ms` / `max_depth` 由 `stfs_st_open` 逐字重写；
  但**识别（读总账）发生在 `open` 之前**，它必须先过 `stfs_sp_validate_ctx`
  （`20-兼容层与安全路径/safepath.c`）：那里会逐条校验 `cluster_size ∈
  {4096,16384,65536}`、`io_timeout_ms` / `max_depth` 取固定值、`dev->flags == 0`、
  `dev->read_sectors/write_sectors != NULL`。所以识别前先填一份"只求通过成员检查"
  的引导上下文，识别到总账后再用 `led.cluster_size` 的真值重填。
  早门 / 认领闸门的**裸分区识别描述符**（`StfsWinIdentifyRaw` 的 `STFS_WIN_IDDEV.sp`）
  同样必须填 `write_sectors`（`WinIdWrite`，读回调的镜像）：漏填时闸门在发第一笔 I/O
  之前就返回 `INVALID_ARG`，识别读不到魔数 ⇒ `is_stfs=0`（2026-12-15 回归）。
  传 `volume_identify` 的 `timeout_ms` 也受同一道闸：`ea_volume_identify` 把它原样
  写进 `safe.io_timeout_ms`，而 `stfs_sp_validate_ctx` 要求它 ==
  `STFS_SAFEPATH_IO_TIMEOUT_MS`（100）⇒ 驱动传 2000 同样在 I/O 前被拒
  （`STFS_WIN_ID_TIMEOUT_MS` 已定为该常量；2026-12-15 回归）。
* **卷身份的单一判据是总账魔数** `STFS_LEDGER_MAGIC`（`"STFSLDG1"`，
  `stfs_disk_layout.h` 静态断言 `0x3147444C53465453`），位于**分区相对
  LBA 65536**（`STFS_LAYOUT_LEDGER_PRIMARY_LBA`）。它由包 20 的 `ledger_parse`
  读取 → 本层**只调用它**，不自己读扇区判魔数。


## 1b. 并发与跨进程契约（裁定 8-L1，人类 2026-11-11）

> 这一节是**契约**，不是描述现状。改本层之前先确认你的改动没有破坏它。

**① 同一驱动实例下，多进程并发必须正确。**

- 语义：多个用户态进程同时对本卷做 `create/write/delete/rename`，结果必须满足
  「每个操作原子可见、跨操作无结构损坏」——即并发结束后 `stfs_meta_fs_check` 仍绿、
  卷可重挂载、读回的字节与写入一致。
- 本层为此付出的代价（改这些之前先想清楚）：`d->lib_lock`（ERESOURCE）把**所有用到
  40 层共享暂存区的库调用**串行化；打开表（`STFS_WIN_OPENS`）自带 `open_lock`，
  锁序**统一为 `lib_lock → open_lock`**，全文件无反向嵌套。
- **判据（必须能跑出红）**：N=8 进程 × 每进程 M=200 次「建→写→读回→删」，
  同时另有 2 进程做目录枚举；跑完要求 ①`fs_check` 绿 ②摘盘重挂后可读 ③无 BSOD/超时。
  **反向自检**：把 `lib_lock` 的粒度改成"只在 dir_enum 外不加锁" ⇒ 该压测必须出结构损坏或 CRC 错。
- ⚠️ 现状：这条判据**尚未有自动化实现**（属 verify 的覆盖网），本层只保证锁纪律；
  一旦有人改锁，上面那条反向自检是唯一的守门人。
**② 句柄不跨进程复用（规格）。**

- Windows 的 `HANDLE` 是**进程私有**的；跨进程传递必须 `DuplicateHandle`，到内核里仍是**同一个
  `FILE_OBJECT`**。因此本层的句柄（`stfs_handle_t` = 槽地址）只与 `FILE_OBJECT` 绑定，
  **不假设**任何跨进程的句柄数值复用。
- 本层的具体口径：
  · 每个 `FILE_OBJECT` 一份 `STFS_WIN_FCB`（`FsContext`），**不跨 `FILE_OBJECT` 共享**；
  · 槽句柄的归属由 FCB 的 `owns_slot` 决定，只在**该 FCB 的** CLEANUP/CLOSE 归还；
  · 打开表按**主体 id**记账（不是按句柄数值）⇒ 两个进程各自 `CreateFile` 同一文件时，
    共享判据看的是主体，不是 HANDLE 值。
- **禁止**：把 `stfs_handle_t` 当成"可跨进程传的 id"（它不是 —— 它是内核指针）；
  也禁止在 FCB 之外缓存槽指针（槽数组是每卷共享的，别人释放后即悬垂）。

## 2. 目录内容

| 文件 | 作用 |
| --- | --- |
| `stfs_win.c` | Windows 兼容层本体（唯一进 `.sys` 的自有代码） |
| `drvbuild.py` | 构建驱动：各包独立出 `.lib` + 编兼容层 + 链接 + PE 补丁 + 签名 |

## 3. 怎么构建

```powershell
# 只查前置条件（zig / WDK / SDK / signtool）
python windows-driver\drvbuild.py --check

# 各包独立编译成静态库（验证包边界没被混编）
python windows-driver\drvbuild.py --shared

# 出可加载的 stfs.sys（共享库 → 兼容层 → 链接 → PE 补丁 → 签名）
python windows-driver\drvbuild.py --all
python windows-driver\drvbuild.py --all --sign-name "StFS Test Driver"   # StFS 主名；旧证书可显式用 NXFS Test Driver
python windows-driver\drvbuild.py --all --no-sign   # 确实不签（产物**不可加载**，别拿它当"能加载"）

# 静态复核产物「内核可加载形状 + 属性证书表」（独立于本脚本自己的 verify_pe）
python verify\drv_image.py
python verify\drv_image.py --selftest    # 八条负对照是否真有牙
```

### 构建号与跨包修件（2026-12-31：H-40 的 40 侧修复 → b1336）

构建号 = `371 + git rev-list --count HEAD -- windows-driver/`（见 `drvbuild.py:compute_build_id`）。
H-40（`6fdf10a` + `4195969`，合入 `853be52`）只修 `40-元数据引擎/file.c`（relayout 布局 A 未初始化
`cw.alloc` 致 pending 组 undo 解引用陈旧 chunk，0x50），**不改 `windows-driver/`**；若直接编，计数仍为
964 ⇒ `build_id` 仍是 1335，会与已出的 b1335 正式件/proof 撞号。为让 b1336 带上 H-40 且与 b1335 可区分，
本 README 说明提交真实 touch `windows-driver/`，使计数 964→965、`build_id=1336`；b1336 的驱动代码与 b1335
相同（含 H-39 回收站 ctx 拷贝修复），差异只在 40 侧 H-40 修复。跨包修件需要新号时沿用同一口径：留下可核对的
真实说明提交，不手工改计数、不伪造 build id。

**2026-12-31：R-12 D3 / 契约 v1.35.0 → b1344**。D3 退休无卷 `txn_commit`/`txn_abort`（槽位保留但恒回 `STFS_ERR_NOT_SUPPORTED`；删 40 反查登记表；`STFS_ABI_MINOR` 34→35 / `STFS_API_VERSION` 1.35.0，子模块 `c723ebd`）。D3 只改 40/05/契约，不改 `windows-driver/` 源文件，但 ABI 号写入驱动与 05 产物 ⇒ **b1343（ABI 34，已用于 R-21 行为门禁）之后必须用 v1.35.0 头重编 05/驱动/host**；本说明提交使计数 972→973、`build_id=1344`，与 b1343 区分，不手工改计数。

**2027-01-01：H-44（40-only，长目录链空目录删除 `-82 TXN_TOO_LARGE` 分批缩尾）→ b1360**。H-44（`5b8b398`+`def14d1`+`2738bc4`，合 `e99bb89`/`40d31a6`）只改 `40-元数据引擎/`（dir.c/ledger.c/meta_internal.h/test）与 docs，不改 `windows-driver/` 源与 ABI。为与已出 b1358 区分，前一条说明提交先使计数 987→988（拟编 b1359），但复审又抓到一个失败恢复 P1（direct kill 入口漏 reclaim DEAD+dst，`2738bc4` 修复）⇒ **b1359 未出件**，本说明提交再使计数 988→989、`build_id=1360`；驱动代码与 b1358 相同（含 H-42(a) touch 合并修复、H-43 与 H-43 P2 守卫、D1c WritePrep 默认 0 / ktbl 616B），差异只在 40 侧 H-44 修复与 DEAD+dst 挂载恢复。b1358 已 VM diag 验证（默认链/task6/H-43 P2/h27e→hard reset→h27c；H-43 形状 400×0B rmdir 仍复现 `CleanupDelFailN=1/-82` 5 次，待 b1360 验证消失）。

### ⚠️ `--shared` 绿 **≠** 驱动能编（2026-12-16 实录，已进常规门禁）

`--shared` 只编 6 个库包（20/30/40/50/70/80），**不碰 `stfs_win.c`**；
驱动 shim（1.3 MB 的单个 TU）只有 `--all` 才编。这两件事之间差的正是驱动镜像本身。

2026-12-16 的现场：五个包 + `--shared` **全绿**，而 `--all` 在 `stfs_win.c` 上两个 error
（`Length` 当指针用、`SL_*` 内核头没引）⇒ **整个驱动编不出来**，一路绿到合并，
最后是 thin-drv 在隔离 worktree 里撞见的。

**所以：任何声称「驱动绿」的检查，都必须真的编过 `stfs_win.c`。** 落地：

```powershell
python verify\drv_build_gate.py              # 编译 + 判产物（常规验证面；2026-12-16 进门禁 [1b]）
python verify\drv_build_gate.py --selftest   # 判据自检：三条负对照必须被抓
```

它不接受「只看退出码」：判的是 `stfs_win.o` 的**大小与 mtime（必须落在本轮开跑之后）**、
`.sys` **晚于** `.o`、以及输出里那句「[1] 编 Windows 兼容层 (stfs_win.c)」。
拿 `--shared` 冒充驱动绿、复用上一轮的旧件、链接没跑，这三种情况都会被判红（`--selftest` 4/4）。

`REPO` 由脚本自身位置推导（`windows-driver/` 的上一级），所以**任意工作树/克隆都能直接跑**，
不需要改路径。构建产物落在仓库之外（默认 `F:\Workspace\.tools\drv-out\stfs.sys`，
可用 `STFS_TOOLS` / `STFS_DRV_OUTDIR` 覆盖），避免把构建垃圾混进版本管理。

### 符号（PDB）归档 —— 「dump 能不能落地函数名」靠这一步

每次 `--all` 成功后，脚本会把本次的 `<out-name>.pdb` **复制**一份到 `<OUTDIR>/pdb/<stem>-b<build_id>.pdb`，
并往 `<OUTDIR>/pdb/MANIFEST.txt` **追加一行**（时间 / build_id / sys 名+大小+sha256 / pdb 名+大小+sha256）：

```
2026-12-09T10:02:11  build_id=799  sys=stfs.sys size=681856 sha256=CC12…569F  pdb=stfs-b799.pdb size=2207744 sha256=DF08…EEDE
```

为什么必须做（2026-12-09 客机 `PFN_LIST_CORRUPT` 的教训）：拿到 dump 后 `stfs+0x88eb` 要落成函数名，
**必须**有与那份 `.sys` 的 CodeView（RSDS GUID/age）**配套**的 PDB。以前构建只把 `.sys` 拷出去、PDB 留在产物目录：
下一轮同名构建一覆盖，旧 sys 的符号就永久解不出来 —— 现场表现是 `!analyze` 只给 `stfs!unknown_function`，
等于白拿 dump。**配错的 PDB 比没有更坏**（会解出另一个函数名）。

口径：**只复制、不改链接参数**。PDB 名已烘进 RSDS，改 `--pdb` 会改 `.sys` 字节 ⇒ 为了「默认产物逐字节不变」，
归档只能是复制。自检：`symchk /v <sys> /s <OUTDIR>` 应报 `SymPDB` + `private symbols & lines`。

前置条件（开发机现状，均已具备）：zig `F:\Workspace\.tools\ziglang\zig.exe`；
WDK 头/库 `F:\Workspace\.tools\wdk-nuget\c`（10.0.26100.0）；SDK `Windows Kits\10`。

**签名这张证（2026-10-16 实测）**：本机 `CurrentUser\My` 里的代码签名证书是
**`CN=NXFS Test Driver`**（有效至 2027-10-02）是本机仍保留的旧兼容证书——先前 guest 里加载过的 `stfsDIR.sys` 就是它签的；
优先使用 StFS 主名；若本机尚未重签证书，可显式传入旧兼容名 `--sign-name "NXFS Test Driver"`。指定的证书不存在时，`signtool` 报
`No certificates were found` 且脚本**返回非 0**（2026-10-04 诚实性修正：签名没成就不能当成功）。
另：`signtool verify /pa` 对自签测试证书会报「0 个文件通过」——那是**公信链**校验，属**预期**；
判「有没有签名」请看 `verify/drv_image.py` 的证书表判据，以及 guest 里 `sc start` 的**实际结果**。

### PE 补丁为什么必须做

内核拒绝加载默认 PE。这几处是实测踩出来的，逐条别省：

* `DllCharacteristics = 0x4160` —— 去掉 DynamicBase 等用户态标志；
* `SizeOfStackReserve/Commit = 0x40000 / 0x1000`、`SizeOfHeapReserve/Commit = 0x100000 / 0x1000`；
* **`LoadConfig` 目录清零** —— 否则内核按用户态 SEH 表解析；
* **任何 `Characteristics == 0` 的节改为 `0x60000020`** —— lld 会给 `memset_` 之类
  生成一个零属性节，内核加载它直接 ACCESS_VIOLATION。

`drvbuild.py` 在补丁后会**回读校验**这几项并打印结论（`verify_pe`）。

### 3b. 编译期负对照变体（验"这条闸会不会叫"，**默认全关**）

判据学铁则（2026-11-12 立，来自一次被纠正的错误）：

> **移除检查永远不会红；要验红只能注入失败。**
> 所以每个"会红的检查"必须自带可控**注入点**；没有注入点的检查 = 没被验证过的检查。
> 「置 0 / 注掉 / 跳过」得到的红，都是**别的机制**在红，不是这条闸。

| 开关（`--define`） | 产物 | 期望（外部事实，只看 diag） | 验的是哪个命题 |
| :--- | :--- | :--- | :--- |
| `STFS_WIN_TEST_REPLAY_FORCE_BAD` | `stfs-nc-replaybad.sys` | `ReplayNc=2` + `RwJrnFail=2` + **挂载失败** | 断电重放失败真的会 **fail-closed** |
| `STFS_WIN_TEST_NO_REPLAY` | `stfs-nc-noreplay.sys` | 挂载**成功**、`Replay*` 七个键**一个都不出现** | 红来自**那段检查**，不是日志桥/别处 |
| `STFS_WIN_TEST_NO_SMART_QUEUE` | `stfs-nc-nosmart.sys` | `SmartTickN` 涨、`SmartPollN` **不涨** | 两个键真能区分"没排"与"排了没采成" |
| `STFS_WIN_TEST_ALLOC_INCOMPLETE` | `stfs-nc-alloc.sys` | `AllocWalkInjected=1` + `AllocWalkIncomplete=1` + **`AllocSealRc` 不出现** + 挂载失败 | 冻结视图不完整 ⇒ **不 seal**（P0：少报的簇不得当空闲发出） |

构建变体（产物名不同，别覆盖正式产物）：

~~~powershell
python windows-driver\drvbuild.py --all --no-sign --define STFS_WIN_TEST_REPLAY_FORCE_BAD --out-name stfs-nc-replaybad.sys
~~~

**"默认关"怎么证**（不是靠自觉，靠机械扫产物）：正式产物里**不得出现**变体自带的标记键
（`ReplayNc` / `SmartNc` / `AllocWalkInjected`）。这些键名是 UTF-16LE 字面量，直接搜 .sys 即可：

~~~python
b = open("stfs.sys","rb").read()
assert "ReplayNc".encode("utf-16-le") not in b   # 三个都这么查
~~~

实测（2026-11-12）：正式产物三个标记**都不在**，每个变体**只带自己那一个** ⇒ 开关互不串味、产物没被污染。

## 4. 现状（诚实标注，别把"能编译"说成"已具备"）

**链路已接线**（第 9–11 轮真机实测证明它**还没通**：F18/F19 两个致命缺陷，第 12 轮修掉；此后 `verify/driver_e2e.py` 的**正对照**在真内核里逐项转绿 ⇒ 挂载链已打通 —— 证据是门禁步 [8/10]，不是"能编译"）：`DriverEntry` → `IoRegisterFileSystem` → `IRP_MN_MOUNT_VOLUME`
→ `IoCreateDevice` + 设备扩展（真实容量/设备块大小）→ **总账识别**（
`stfs_safepath_v1_t::ledger_parse`，读分区相对 LBA 65536 的 `STFSLDG1`）→
**`stfs_meta_volume_open`（`STFS_MOUNT_READ_ONLY`，它是 30/40 两层的唯一入口，
内部会调 `stfs_st_open`）** → VPB 挂载；卷标/序列号已应答。

**默认只读**：`opts.flags = STFS_MOUNT_READ_ONLY`，且**不设**
`STFS_META_OPEN_INIT_TABLES`（那是给全新卷建表用的）。`mctx.host` 保持清零——
只读挂载不分配（40 层的 `alloc_clusters`/`free_clusters` 只出现在写路径）。
门禁从不设 `RwMount` ⇒ **所有门禁绿灯都是这条路径**，与本节历史描述逐字节相同。

**RW 是注册表显式 opt-in（fail-closed）**：`HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters\RwMount`
（REG_DWORD，**每次挂载都重读**（`StfsWinRefreshRwOptin`，挂载路径里调）；读不到/类型不符/任何后续失败一律保持 0 ⇒ 只读）。

> **更正（2026-11-11）**：本节此前写「`DriverEntry` 一次性读取」，那是**过期描述** ——
> 实现早已改成「挂载时重读」，于是**同一启动内可以切模式**（不必重启）。
> 判据：诊断键 `RwOptinSeen` 每次挂载刷新；`verify/driver_write_e2e.py` 里那句
> 「只能读一次」的注释同样是旧的（属 verify 写入域，已报 Lead）。
=1 时挂载次序：填 `mctx.host` 五回调（包 70 分配器宿主面，范式照抄 `tools/stfs_use.c`）
→ **先按只读挂载**，在只读窗口里用 40 层 `stfs_meta_alloc_walk_used` 播种分配器
（fails>0 ⇒ 拒绝挂载）→ 关卷 → 清 `STFS_ST_OPEN_READ_ONLY` 位重开（`opts.flags = 0`）
→ **绑包 50 提交日志**（`stfs_journal_open` + `stfs_meta_journal_bind` + `set_commit_hook`；
两处签名逐字相同、无适配层）→ 坏道复判。**RW 真值源 = `journal.bound != 0`**
（桥失败已拒绝挂载 ⇒ 不存在"RW 但没日志"）。

**写路径已全部接库（B6 S3–S4 代码完备；每片各自过 `--only-drv` 门禁；RW 正向 E2E 待见证）**：

* `IRP_MJ_WRITE` → `stfs_meta_file_write`（单段、`mode=0`、`preallocate=0` —— 库对其余取值
  如实 `NOT_SUPPORTED`，本层不发明写模式词汇）。闸门 `can_write` = 非目录 ∧ `journal.bound!=0`
  ∧ 调用方**数据**写权限位（`FILE_WRITE_DATA`/`APPEND`/`GENERIC_WRITE|ALL`）；为 0 ⇒ 照旧
  `STATUS_MEDIA_WRITE_PROTECTED`（负对照④口径不变）。
* `IRP_MJ_SET_INFORMATION` 四类换库转发：`FileEndOfFileInformation` → `stfs_meta_file_truncate`；
  `FileBasicInformation` → `stfs_meta_file_set_attr`（只覆盖非尺寸属性位；1601→Unix ns 换算）；
  `FileRenameInformation[Ex]` → `stfs_meta_dir_rename`（同父改名 / 跨父移动同一事务；名字取自
  walk 的 `leaf` 而非 path 首段；父槽所有权移交 FCB；**跨父/跨块改名同时把条目在父目录块里的
  属性记录迁到目的块的新属性槽并刷新已打开句柄槽** —— 属性记录/`attrs_slot` 是父目录块内下标，
  只抄 dirent 会枚举有名字但大小/属性读不到）；`FileDispositionInformation[Ex]` →
  置 FCB `pending_delete` 并把"删除中"同步进**打开表**（Windows 语义：墓碑在 CLEANUP 打）。
  前两类闸 `can_write`；后两类是元数据操作，只闸 `journal.bound`。
* **安全面（2026-12-21，属性并集 v2 B 段）**：`IRP_MJ_QUERY_SECURITY` / `IRP_MJ_SET_SECURITY` →
  公开表 `attr_blob_get/set(..., STFS_ATTR_BLOB_SD, ...)`（40 把 SD 存成独立 blob 对象；载荷 =
  调用方交来的 **self-relative SECURITY_DESCRIPTOR 原始字节**；长度用 `RtlLengthSecurityDescriptor`、
  合法性用 `RtlValidRelativeSecurityDescriptor` 校验，≤32 KiB）。**b1313**：没有 SD blob ⇒ QUERY 合成默认自相对 SD
  （owner/group 取请求者 token、DACL protected = SY/BA 全权 + BU 读执行，带 OI|CI，不写盘）——卷根/旧文件
  `icacls` 不再 `ERROR_NO_SECURITY_ON_OBJECT(1350)`；新建对象的默认 SD/父继承仍由 40 `attr_sd_assign` 创建时落 blob；
  旧库（表成员 NULL）⇒ `STATUS_NOT_SUPPORTED`；SET 闸门 `can_write_meta`（同 BasicInfo）。**b1313**：SET 改为
  读旧 SD blob → 按 `SECURITY_INFORMATION` 合并（请求分量取新 SD，其余 present 分量保留旧 SD，分量内保留
  PRESENT/PROTECTED/AUTO_INHERITED 位并应用 PROTECTED_DACL/SACL/UNPROTECTED_* 高位）→ RtlValid → 写回；
  旧 SD 不存在（NOT_FOUND/NOT_SUPPORTED）才当空 SD，其它读错误/旧 blob 损坏/合并失败 fail-closed 绝不回退覆盖。
  **H-05（task-23）**：合并按分量从选中源保留 `SE_OWNER_DEFAULTED/SE_GROUP_DEFAULTED/SE_DACL_DEFAULTED/SE_SACL_DEFAULTED`；NULL DACL/SACL（PRESENT 置位 + offset=0）保留 PRESENT+offset0 并应用保护位（不再因无字节丢弃）；QuerySecurity 默认 SD 对目录带 OI|CI、对普通文件不带继承标志（按 FCB `is_dir`）。
  **限制（如实）**：不做 ACL 强制执行/访问检查（只存储与回读）、SACL 特权检查不在本层；诊断键
  `SecQOkN/SecQNoBlobN/SecQDefaultN/SecQBufSmallN/SecQFailN/SecQFailRc/SecQBytes/`
  `SecSetOkN/SecSetFailN/SecSetRc/SecSetBytes/SecSetStage/SecSetMode/SecSetCapMode/SecSetCapRc/SecSetManualRc/SecSetSdLo/SecSetSdHi/SecSetOldLenN/SecSetMergeN/SecMergeOldLen/SecMergeBytes/SecMergeRc`（在 QUERY/SET_SECURITY 入口，冷路径）。
  **未 VM 实测**（e2e 复测：`Get-Acl`/`Set-Acl` 后重挂仍一致）。
* **F+ CREATE 落 SD（2026-12-21，v1.34.0，`attr_sd_assign`）**：每个**新建**对象在创建成功后立即
  调公开表 `attr_sd_assign(handle, opts)`：CREATE 显式 SD 取自
  `IrpSp->Parameters.Create.SecurityContext->AccessState->SecurityDescriptor`（校验长度 ≤32 KiB；
  非法 ⇒ `STATUS_INVALID_SECURITY_DESCR` 且不建对象），无显式则由 40 生成默认/继承 SD（owner/父
  SD/ACE 继承/默认模板）；失败回滚刚建对象。**只有** `d->api->attr_sd_assign != NULL` 时
  `FileFsAttributeInformation` 才报告 `FILE_PERSISTENT_ACLS`（与 40/05 同版；单独开位会让 Shell
  按 ACL 卷走却无对象 SD）。QUERY_SECURITY 随即能读回新对象 SD；**旧对象**无 SD 仍回
  `STATUS_NO_SECURITY_ON_OBJECT`；不强制访问检查/不合并部分安全信息（边界同上）。详见
  `docs/F+-CREATE-SD-2026-12-21.md`。final4 复测 Shell `$Recycle.Bin\<SID>` / icacls / restore。
* **创建时属性（2026-12-21，属性并集 v2 ②）**：CREATE 请求的 `FileAttributes` 可跨 Win/POSIX
  同步的 6 位（HIDDEN/SYSTEM/ARCHIVE/TEMPORARY/OFFLINE/NOT_CONTENT_INDEXED，`StfsWinCreateSpecialOf`
  掩码）→ 新建对象的 `special_bits`（`file_open_options.create_special_bits` 与 `dir_create_ex`
  的特殊位参数；旧库缺该表成员时目录退回 `dir_create`）。仅新建生效：打开/截断已有对象不改属性。
  40 侧在该卷设了 create profile（umask/uid/gid）时，新建记录同时落 mode/uid/gid、父目录
  `sec_flags`/SD/xattr blob 在创建时复制成子 blob——**驱动当前不设 create profile**（用默认
  0644/0755、uid=gid=0）；限制：只创建时继承，改父后不回溯。
* **辅助 SET_INFO 四类（2026-12-20，39「新建文件夹过大」）**：`FileAllocationInformation` /
  `FileValidDataLengthInformation` / `FileLinkInformation` / `FileShortNameInformation` 走纯函数
  `StfsWinAuxSetDecide`（切片 `slice_setaux` 判）。旧实现四类一律 `STATUS_MEDIA_WRITE_PROTECTED`
  （注释只写「只读卷上」，但 RW 卷也照样拒）⇒ Explorer 新建项 create 成功后的
  `SetFileAllocationInformation(0)` 被拒 → shell 按 ERROR_FILE_TOO_LARGE 文案弹「过大」（目录其实已建出；
  同源先例 virtio-win #512 / PR #506：0 字节分配必须成功 no-op）。现在：分配 0 字节 ⇒ 成功 no-op
  （不写盘；RO/RW、文件/目录 同）；分配 >0：RO/元数据只读 ⇒ WRITE_PROTECTED、目录 ⇒ INVALID_PARAMETER、
  文件 == 当前大小 ⇒ no-op、其余 ⇒ NOT_SUPPORTED；VDL：负值 INVALID_PARAMETER、RO WRITE_PROTECTED、
  RW NOT_SUPPORTED；Link/ShortName：RO WRITE_PROTECTED、RW NOT_SUPPORTED。判据：VM 探针
  `NtSetInformationFile(FileAllocationInformation=19, len 0)`（目录/文件）修后 0（NTFS 同 0）+ Explorer
  Ctrl+Shift+N / 新建文本文档 无弹窗 + 切片 `slice_setaux` + 变异 m13；细节 docs/FIX-newfolder-too-large-2026-12-20.md。
  **删除请求的"登记"可失败（2026-12-14）**：打开表里找不到该主体（`MarkN==0`，DEL 位从未置上）
  ⇒ 如实回 `STATUS_INVALID_PARAMETER`。旧实现无条件回成功，于是 CLEANUP 的 `Doit` 恒 0、
  磁盘上什么都不发生，而用户态拿到 rc=0。
* `IRP_MJ_CREATE` 的 `FILE_DELETE_ON_CLOSE`：与删除标记**同一语义、同一 CLEANUP 出口**；
  卷根/相对目录打开没有名字（`name_len==0`）⇒ FCB 分配前如实 `STATUS_INVALID_PARAMETER`。
* `IRP_MJ_CLEANUP`：`pending_delete` 置位 ⇒ `stfs_meta_dir_remove_subject`（按**主体**删，不是按名字 ——
  按名字删会在「别人改名 + 同名重建」时删错对象，那是 task-26 的**已修**缺陷）。
  ⚠️ **更正（2026-11-11）**：本句此前写「完整墓碑 + 属性槽清零」，**在默认配置下不成立**：
  40 层回收站**默认开启** ⇒ 2026-12-21 B1 软宽限后：真删即走 RECYCLE 元数据标记 + **对象簇立即经 release_cooled 入 soft 池**（明面 free 回升；不优先分配/紧张可用；7 天期满 sweep 清条目）。旧 30 天硬保留（不释放簇）已被取代。
  只有显式关闭回收站才走 TOMB。
  ★ **2026-12-14 已接**：宽限清扫由维护线程/回收 worker 执行（`Parameters\RecycleSweep`，2026-12-21 起产品态由 StfsWinMaintWorker 每 1s tick 调 RecycleTick；默认宽限 7 天=604800s；
  默认开，`force` 恒 0）——见下文「回收站清扫触发」一节。**2026-12-21 后**：明面 free 删除即刻回升（soft 池）；
  旧口径「宽限内不立刻退空间」已取代；`RecycleFreedN` 为 sweep 真放簇（正常软宽限下簇已在删除时入 soft 池）。
  （原登记：`handoff-2026-11-11/blocks/drv-win.md` D-26 / `AUDIT-WIRING` #6。）
  目录非空 ⇒ 库回 `STATUS_DIRECTORY_NOT_EMPTY`、其它错误按 `StfsWinStatus` 映射；但
  ⚠️ **更正（2026-12-14）：这些码到不了 `CloseHandle` 调用者** —— CLEANUP 是关闭期 IRP，
  完成码没有用户态接收者。所以失败必须**留在状态里**：
  库回 OK/NOT_FOUND 之外的值 ⇒ **表项不摘**（DEL 位保留）⇒ 下一次打开同一主体仍拿到
  `STATUS_DELETE_PENDING`、枚举仍看不到它（`StfsWinOpenHidden`）——失败是响的；
  删成功 / NOT_FOUND（库确认该主体已无目录条目，0360dfd 之后这条只在"所有候选目录都读得通、
  但都没看到条目"时返回）/ 没试删除 ⇒ 照旧摘账放槽（**成功路径行为不变**）。
  代价如实记账：每个失败的删除占打开表 1 行（cap 1024），该主体在卷卸载前一直"删除中"。
  累计读数：`CleanupDelOkN` / `CleanupDelFailN`（`DelRc` / `DelBeforeLeave` 只是最后一轮快照）。
* `IRP_MJ_FLUSH_BUFFERS` / `IRP_MJ_SHUTDOWN` → `stfs_meta_volume_flush(vol, 1, &fr)`
  （2026-12-20：`FlushBound`/`FlushLockGot` 与 `FlushShards`/`FlushBarrier`/`FlushBytes` 现在**无条件**记（只读/未绑/锁忙也记 0），
  用来区分「FlushFileBuffers 没到 handler」与「到了但没刷」；`FlushEnter` 写点恒为 1，**只是进入标记、不是计数**（2026-12-28 核对代码 :29579；要计数用 `FlushReq`/`FlushCount`）。见 `docs/FLUSH-DIAG-KEYS-2026-12-20.md`）
  （→ 30 层 `stfs_st_flush`）；出参**必须非 NULL**（库把 NULL 当 `INVALID_ARG`）。
  只读挂载如实成功且**不碰库**。

**如实登记的库侧限制（写路径，见 §8 F17/F20）**：`stfs_meta_dir_remove` 成功即释放该主体
**全部**句柄槽 ⇒ 同一文件的其他打开句柄在删除后由库单方面失效（本层清自己的 `owns_slot`/`handle`
防双还，但**不假装** Windows"最后一句柄关闭才见墓碑"）；`stfs_meta_dir_rename` 的 `on_conflict`
只支持 FAIL、跨子卷未落地 ⇒ 未知 Ex 标志如实 `STATUS_NOT_SUPPORTED`；`ReplaceIfExists` 在
**目标不存在**时照常迁移（`cmd move /y` 等调用方总带该位），目标已存在仍 `OBJECT_NAME_COLLISION`
（不假装原子替换/不覆盖）。

**2026-12-21 bu11（FileLog 根因最小终版）**：`StfsWinFileLog` 原来未用 `FILE_SYNCHRONOUS_IO_*` 打开 `drv.log`，`ZwWriteFile(..., NULL Event, ...)` 可返回 `STATUS_PENDING`，随后立即 `ZwClose` 使挂起 IRP 以 `STATUS_FILE_CLOSED`(0xC0000128) 写已复用/失效的栈上 `iosb`（9000/8859/8593/8109/10687 同源）。现在 `ZwCreateFile` 带 `FILE_SYNCHRONOUS_IO_NONALERT`，`ZwWriteFile` 传 `NULL` Event（该参数是 HANDLE，不能传 `PKEVENT`；bu9 曾误传 `&ev` 致 drv.log 0B），同步完成后再检查 `iosb`/`ZwClose`。曾按错误等待链假说加的 bu8 PASSIVE 非阻塞取 `lib_lock` 重试与 `LIBA-*` 审计环已全部回退。

**本版新接线的面（全部调共享核心，本层只做 Windows 侧适配）**：

* `IRP_MJ_CREATE`：**真解析路径** —— 逐级 `dir_enum`（**经公开 ABI 表**）定位中间目录（各取一个
  DIR 槽句柄（表成员 `slot_alloc`，`stfs_win.c:7847` —— 槽面已在**内核子表** `stfs_kernel_v1_t` 里，见 §0b），末分量交 `file_open`（**经公开 ABI 表**）。
  只读挂载下不存在的对象**如实** `STATUS_OBJECT_NAME_NOT_FOUND`（不假装创建）——
  但这条**只对只读打开成立**：CREATE 先判"写意图"（`StfsWinWriteIntent`：权限位 /
  处置方式 / `FILE_DELETE_ON_CLOSE` 任一命中），命中且**日志桥未绑**（只读挂载）就在
  **解析名字之前**回 `STATUS_MEDIA_WRITE_PROTECTED`（Win32 `0x80070013`）；RW 挂载
  （`journal.bound!=0`）放行到 `stfs_meta_file_open`，并按 `StfsWinDataWriteWanted`
  如实申请 `ACCESS_READ|WRITE`（与 `can_write` 同源判据）。理由有二：先解析名字会把
  "目标不存在 + 想创建"报成 `NOT_FOUND`，把"写不下去"伪装成"没有这个文件"（负对照④
  要抓的正是这种假象）；真实只读介质（写保护 U 盘、CD-ROM）的 FSD 也是先判写保护。
  处置方式不在独立字段里 —— 它在 `Parameters.Create.Options` 的**高 8 位**
  （`fltKernel.h:313-314`，与 WDM 同布局），低 24 位才是 CreateOptions。
  每个 FileObject **独占一个对象槽**（不与其他 FileObject 共用：共用会让先关闭者把槽
  还给库，另一个随即悬垂）。`. `/`..` 分量**明确拒绝**（本层尚无父链句柄，不猜）。
* `IRP_MJ_READ`：**全转发** `stfs_meta_file_read` —— MDL 系统映射交成库的"基址 + 段表"，
  `verify` 必须是 `STFS_VERIFY_NONE`（`file.c:1930` 明确拒其它值，本层**不假装**能修坏块），
  短读由 `allow_partial` 显式开关决定。
* `IRP_MJ_DIRECTORY_CONTROL`（`IRP_MN_QUERY_DIRECTORY`）：**一次向库要一条**，用库给的
  `stfs_cursor_t` 续读。为什么不是按页取：`dir_enum` 的条目与名字都指向**每卷共享的暂存区**
  （借用指针，下次同卷调用即失效），按页取自存必然悬垂；一条一调用则本层只持有库的
  自包含游标令牌。已支持 6 类：`FileDirectoryInformation` / `FileFullDirectoryInformation` /
  `FileBothDirectoryInformation` / `FileIdBothDirectoryInformation` /
  `FileIdFullDirectoryInformation` / `FileNamesInformation`（布局一律走 `FIELD_OFFSET`，
  **不手算偏移**）。`SearchPattern` 走系统 API `FsRtlIsNameInExpression`（不自己写通配规则）。
  缓冲溢出时**不推进游标**并回 `STATUS_BUFFER_OVERFLOW` + 所需字节（调用方换大缓冲重试
  会拿到同一条）；`SL_RESTART_SCAN` 复位、`SL_INDEX_SPECIFIED` 如实拒绝。
* `IRP_MJ_QUERY_INFORMATION`：Basic / Standard / Internal / Position / Ea / Alignment /
  Mode / Name / NetworkOpen / Stream（值取自库的属性区或系统；未实现的类如实回
  `STATUS_INVALID_PARAMETER`，不返回"看起来对"的零结构）。
* `IRP_MJ_QUERY_VOLUME_INFORMATION`：Volume / Size / FullSize / Attribute / Device。
* `IRP_MJ_CLEANUP` 释放对象槽（RW 挂载下还执行 `pending_delete` 墓碑）、`IRP_MJ_CLOSE` 释放 FCB
  （两者不再混用同一函数）。
* `IRP_MJ_SET_INFORMATION`：**只读挂载下凡真要改盘的一律如实回 `STATUS_MEDIA_WRITE_PROTECTED`**
  （不是"没实现"，是真的写不下去 —— 用写保护码才准确；负对照④盯的就是它）；
  `FilePositionInformation` 是唯一例外（位置是内存状态，与只读无关，必须支持，否则连
  "读第二块"都做不到）。**RW 挂载下**四类写 SET_INFO 已接库（截断/属性/重命名/删除标记，见上），
  `FileEndOfFileInformation` 请求值**等于当前大小**时即便只读也如实回成功（空操作）。

**卷身份全部取盘上值**（本层**不自定**任何值，含"不编默认标签"）：

* 序列号 = 盘上 `uuid[16]` 经**库的** `stfs_sp_crc32c` 派生（同盘恒定、异盘不同；
  `uuid` 全 0 的旧盘如实为 0 —— 不假装有身份）；
* 卷标 = 盘上 `stfs_volume_info_t::label`（空则如实 0 长度，**不填默认名**）；
* 容量 / 空闲 / 簇大小 = `stfs_volume_info_t`；设备块大小 = 设备自身字段。

**仍是 stub（明确拒绝，不做假绿）**（`IRP_MJ_WRITE` 已不在其中：只读挂载由 `can_write=0` 如实
回写保护、RW 挂载转发到库，见上）：

* `IRP_MN_NOTIFY_CHANGE_DIRECTORY` 回 `STATUS_NOT_SUPPORTED`（**不挂起一个永远不会完成的
  IRP**；变更通知要本层自己记账，库的 `stfs_meta_event_*` 无生产者，见 §8 F12）。
* `FSCTL_LOCK/UNLOCK/DISMOUNT_VOLUME` 回 `STATUS_NOT_SUPPORTED`（卷独占/卸载语义未实现，
  绝不假装已锁住）；`FSCTL_MARK_VOLUME_DIRTY` 回 `STATUS_MEDIA_WRITE_PROTECTED`
  （只读卷上脏位物理上写不下去）；`FSCTL_IS_VOLUME_DIRTY` ⇒ **一次库调用**
  `volume_state()`，把 40 的三态结论（CLEAN / FROM_CRASH / UNKNOWN）**照抄**进 FSCTL 的
  输出。判断（主备总账是否同代、扩展是否可读、有没有跳过恢复）全在库的挂载面
  （`ledger.c` 的「卷脏位判定」块）；本层**不合并位、不读盘上字段**。库答 UNKNOWN 时
  回 `STATUS_DEVICE_NOT_READY` —— 「不知道」绝不写成「干净」。验收：`tools/test_volume_dirty.py`。
* 配额（`quota_get`/`quota_set`）：自有码 **`0x9228C` QUOTA_GET / `0x92290` QUOTA_SET**（与 `0x92284`
  格式化、`0x92288` 快照克隆同族、同访问级），线格式 = `stfs_quota_t`（80 B）**逐字节原样**，本层只做
  搬运：长度/指针先拒 → 整份拷走（`METHOD_BUFFERED` 的 in/out 共用缓冲）→ `d->api->quota_get/quota_set`
  → `StfsWinStatus()` 统一映射（`-71` ⇒ `STATUS_QUOTA_EXCEEDED`）。**Windows 原生的
  `FSCTL_QUERY_QUOTA`/`FSCTL_SET_QUOTA` 是 per-SID 线格式，而本 FS 的主体词汇里没有用户/组** ⇒ 那两条
  **分类拒绝**（`STATUS_NOT_SUPPORTED` + `QuotaSidNativeN` 计数），不拿名字装语义。
  **上限表不落盘、挂载即空表**（`40-元数据引擎/quota.c` 头注释）；读数键 `QuotaGetN`/`QuotaSetN`/
  `QuotaHardN`/`QuotaSoftN`/`QuotaRejectN`/`QuotaSetRoN`/`QuotaSidNativeN`（「拒绝」与「只记账」怎么读
  见 `docs/QUOTA-CONSUMER-2026-12-16.md` §5）。判据：`windows-driver/test/run_quota_test.py`。
* 压缩移交（`compress_handoff`；task-244）：文件句柄 FSCTL 自有码 **`0x92298` COMPRESS_HANDOFF**
  （`CTL_CODE(9, 0x8A6, METHOD_BUFFERED, FILE_ANY_ACCESS)`，与 `0x92284`/`0x92288`/`0x9228C`/`0x92294` 同族）。
  句柄取自 `sp->FileObject` 的 FCB（`f->handle` = CREATE 时 file_open 填的 40 对象句柄，不现开句柄）；
  目录 / 无效句柄 ⇒ `STATUS_INVALID_HANDLE`；`d->ktbl.compress_handoff == NULL`（老库缺 ㉔）⇒
  `STATUS_NOT_SUPPORTED`。线格式：in `STFS_WIN_COMPRESS_IN`（56 B：`struct_size`/`op` + 48 B
  `stfs_kernel_compress_req_t` 原样镜像）、out `STFS_WIN_COMPRESS_OUT`（88 B：`struct_size`/`api_status`/
  `work_bytes`/`reserved` + 72 B `stfs_kernel_compress_out_t`）。两段调用由驱动内部完成：首调 `work=NULL`
  拿 `out.need_bytes` → 按它从 `NonPagedPool` 分配（8 对齐、清零；上限 `STFS_WIN_CPH_WORK_CAP` = 32 MiB）
  → 带工作区复调一次 → 立刻释放；超上限 ⇒ 不分配、`STATUS_BUFFER_TOO_SMALL`（`out.need_bytes` 仍回填可见）。
  失败也回填输出（`Information = 88`）。批准闸门 / 工作区方案 / 省簇门槛全在 40 —— 本层只搬运、`req`
  原样进 05、原码由 `StfsWinStatus()` 一处映射。读数键：`CphEnterN`/`CphProbeRc`/`CphNeedBytes`/
  `CphAllocN`/`CphAllocFailN`/`CphTooBigN`/`CphCallN`/`CphOkN`/`CphSkipN`/`CphLastRc`/`CphLastStatus`/
  `CphSavedPermille`/`CphDataClusters`/`CphTableClusters`/`CphRejectN`/`CphRejectWhy`/`CphNoMemberN`。
  判据：`windows-driver/test/run_compress_test.py`；说明 `docs/COMPRESS-HANDOFF-DRV-2026-12-20.md`。
* 压缩待压**作业**提交（`0x92298` 的 **`op=1`**；task-253）：与同步移交同一个 FSCTL 码 ——
  `STFS_WIN_COMPRESS_IN.op`：**0 = 同步移交**（原 `reserved==0` 的旧调用方逐字走这条）/
  **1 = 提交待压作业**（入 = 当前文件句柄 + `req` 里的批准字段/K/门槛；其它值 ⇒ `STATUS_INVALID_PARAMETER`）。
  op=1 流程（持 `lib_lock`）：`d->api->file_get_attr(f->handle)` 取 `file_id`/文件大小 →
  `pages = (size + 4095) >> 12`（4 KiB 逻辑页）→ **本卷** `STFS_WIN_DEV.cpj[16]`（b231 #39 方案 A，按卷 FIFO，
  不再调 `d->ktbl.compress_job(PUSH)`）→ 入队并 `f->job_refs+1`；出参 `api_status`、`out.file_size`/`out.chunk_pages`。
  老库缺 ㉖/㉔ ⇒ `STATUS_NOT_SUPPORTED`；空文件 / >u31 ⇒ `STATUS_NOT_SUPPORTED`；队满 ⇒ `STATUS_INSUFFICIENT_RESOURCES`(NO_SPACE)。
  **worker 执行**（D39 `StfsWinCompressTick`；默认 `Parameters\CompressJob=0` 关）：tick **非阻塞**取**本卷** `lib_lock`
  （取不到记 `CompressBusyN` 并放弃本轮）→ `env.queue_pages = ㉕页数账 + 本卷 cpj pages`（饱和）→
  `csg_tick` 放行（RUN）时：消费页数账 + **弹本卷 cpj 队头并调 ㉔ 执行一个整作业**（整文件移交 map3；两段调用复用
  `StfsWinCompressCore`，批准闸门仍在 40）。放行粒度 = tick 占空比闸；执行粒度 = 整文件。
  **FCB 持引用（防句柄/槽被关闭复用）**：40 句柄 = 槽指针（槽会复用）⇒ `f->job_refs` = 1（FCB）+ 每笔作业；
  CLEANUP 若还有在途作业且没试图删除 ⇒ 槽先不还（`CjDeferSlotN`）；删除/删失败路径照旧还槽并置 `job_dead=1`
  （在途作业届时跳过，记 `CompressJobStaleN`）；CLOSE 时自己那份 -1，还有作业则池块留给最后一个作业释放；
  `StfsWinCompressJobRelease` 归零时还槽 + 释放池块 + `file_objects-1`；FreeDev 在 `volume_close` 之前
  `StfsWinCompressJobDrain` 清空**本卷** cpj（不再弹 40 作业表）。读数键：`CpjSubmitN`/`CpjSubmitRc`/`CpjPending`/`CpjCount`/
  `CpjRejectN`/`CpjRejectWhy`/`CpjNoMemberN`/`CpjFullN`/`CpjAttrsFailN`/`CjDeferSlotN`/`CpjReleaseN`/`CpjDrainN`/
  `CompressJobPages`/`CompressBusyN`/`CompressJobPopN`/`CompressJobPending`/`CompressJobRunN`/`CompressJobOkN`/
  `CompressJobSkipN`/`CompressJobErrN`/`CompressJobStaleN`/`CompressJobOrphanN`/`CompressJobLastRc`/
  `CompressJobLastStatus`/`CompressJobFileId`/`CpjQDepth<slot>`/`CpjQPages<slot>`/`CpjDrained<slot>`（slot=uid%8）。
  说明 `docs/CPJ-QUEUE-DESIGN-2026-12-24.md`。

**内核内存记账（必须如实计入，别写成"零成本"）**：每挂载一个卷，本层用
`NonPagedPool` 分配五块（都用池标签 `'StFS'`）：

| 缓冲 | 大小 | 4 KiB 簇 | 64 KiB 簇 |
| --- | --- | --- | --- |
| `stage_mem` | `STFS_META_STAGE_BYTES(payload)` = 640 × payload | 2,616,320 B ≈ **2.5 MiB** | 41,937,920 B ≈ **40 MB** |
| `obj_scratch` | `STFS_META_OBJ_SCRATCH_BYTES(payload)` = 128 × payload | 523,264 B ≈ 0.5 MiB | 8,387,584 B ≈ **8.4 MB** |
| `cluster_scratch` | `cluster_size` + `STFS_WIN_CLUSTER_STAGING_BYTES`（128 KiB 合并 staging） | 132 KiB | 192 KiB |
| `cache_mem` | `STFS_ST_BITMAP_CACHE_SLOTS` × 1024 = 8 KiB | 8 KiB | 8 KiB |
| `slots` | `STFS_WIN_SLOT_CAP` × `sizeof(stfs_meta_handle_slot_t)` | 1024 × **128 B** ≈ **0.125 MiB** | 同左（与簇大小无关） |

即 4 KiB 簇约 **3.1 MiB/卷**，64 KiB 簇约 **48.2 MiB/卷**（`payload = cluster_size − 8`，
`STFS_STORAGE_CLUSTER_HEAD_BYTES = 8`）。分配失败 ⇒ `STATUS_INSUFFICIENT_RESOURCES`
（诊断 `PoolAllocFail`），**不静默降级到一半缓冲** —— 唯一例外是 `cluster_scratch` 的
**合并 staging 段**：full 分配失败会**降级回 1 簇**（旧行为；30 的写合并自动退回逐簇，
诊断 `ScratchBytes` / `ScratchStaging` 可读），只有 1 簇也分配不出来才失败挂载。

**判据②（请求合并）的内存口径**：`cluster_scratch_bytes > cluster_size` 才有 staging；
每卷**一份**、与并发 I/O 数无关（库调用在 `lib_lock` 下串行，不是每 IRP 一份）⇒
上界 = N 卷 × (cluster_size + 128 KiB)。staging 是**驱动侧预算**，不是 30 窗口常量的
第二份事实源：实际合并量由库取 `min(窗口, staging)`。

**并发纪律（不遵守会踩内存，见 §8 F8）**：40 层的 `stage_memory` / `obj_scratch` 是
**每卷一份、由调用方提供**的共享暂存区，`dir_enum` 返回的条目名是指向它的**借用指针**
（`meta.h:729` 原文："下一次同卷调用会覆盖名字"）。所以本层：**凡用共享暂存区的库调用
一律在 `d->lib_lock`（ERESOURCE，PASSIVE_LEVEL）下串行**，且借用指针必须在**释放锁之前**
拷进自有缓冲。

**下一步（真正的活儿，必须调共享核心）**：

1. **RW 正向端到端进门禁**：`verify/driver_write_e2e.py`（`RwMount=1` 下 CREATE/写/截断/属性/
   重命名/删除/FLUSH 全链真机见证，含"写后介质字节必须变化、默认只读对照必须逐字节不变"）；
2. 顶层 IRP（`IRP_MJ_ACQUIRE_FOR_...`）、`FsRtl` 字节范围锁、变更通知、FastIO；
3. 目录条目属性的补全（见 §8 F14）；
4. 可选：`FSCTL_GET_RETRIEVAL_POINTERS` 等需要逐段 extent 的 FSCTL（库侧暂无通道，见 §8 F10）。

## 5. 本版修掉的六处硬伤（F1–F4 为该版逐行复核；F5/F6 为本次修正）

前一版 `stfs_win.c` **从未编译过**。逐行复核后修掉：

| # | 症状 | 根因 | 修法 |
| --- | --- | --- | --- |
| F1 | 挂载**永远不可能成功**（致命） | `d->sectors = 0ull` 且 `WinCapacity` 原样返回 ⇒ `stfs_st_open` 探测 `partition_sectors` 得 0 ⇒ `STFS_ERR_INVALID_ARG`（`storage.c:648-656`） | 按 `IOCTL_DISK_GET_LENGTH_INFO` 真实取容量（兜底几何），折算成 512 B 扇区 |
| F2 | 内核空指针 | 先写 `d->target`，再 `RtlZeroMemory(d, …)` 把它清零，随后解引用 | `target` 作入参，**清零之后**赋值 |
| F3 | 4Kn 设备上越界 + 错位 | `WinRawIo` 硬框 512 当长度/偏移，且把长度向上取整到设备块大小却仍写进调用方缓冲 | 按设备块大小与 `AlignmentRequirement` 传输：全对齐直通，否则"防弹缓冲 + 读-改-写" |
| F4 | 探测读半扇区（非法请求） | `StfsWinProbe` 固定读 1×512 B | 按设备块大小读，并对 4096 对齐（**该探测器已由 F5 整体删除**，此行留作回溯） |
| F5 | 卷识别**恒假** ⇒ 挂载永远进不去（致命） | `StfsWinProbe` 读**扇区 0** 断言 `al[3..6] == 'S','t','F','S'`（所谓 FSR 名）。核心代码里**没有 FSR 这个概念**（盘上身份标志是总账魔数 `STFS_LEDGER_MAGIC = "STFSLDG1"`，分区相对 LBA 65536）；实测 149 个镜像里仅 2 个手造镜像含该串、117 个含 `STFSLDG1`，且**没有任何核心工具会写 FSR** | **删除 `StfsWinProbe`**；识别唯一路径 = `d->sp.ledger_parse()`（`safepath.c:684`）用总账解析，解不出合法总账即 `STATUS_UNRECOGNIZED_VOLUME`。不再读扇区 0 做魔数判断 |
| F18 | 挂载**永远建不出设备对象**（致命；第 9–11 轮真机 31 条红的唯一根因） | `static const WCHAR pre[] = L"\Device\StfsVolume";` —— C 里 `\D`/`\S` **不是合法转义**，MSVC 只给 C4129 警告并**吃掉反斜杠**，编出来是 `DeviceStfsVolume<序号>` ⇒ `IoCreateDevice` 返回 `STATUS_OBJECT_PATH_SYNTAX_BAD`（实测 `DevCreateRc=0xC000003B`、`DevNameLen=34` 字节 = 17 字符，与"少两个反斜杠"逐字节吻合；对 `.sys` 扫 UTF-16 串同样只见 `DeviceStfsVolume`） | 字面量改 `L"\\Device\\StfsVolume"`，并**扫编译产物复核**（源码看着对不等于二进制对） |
| F19 | 一个 FSD 建不出设备对象，**连别的 FSD 的挂载广播一起掐死** | 挂载广播是**链式**的：只有返回 `STATUS_UNRECOGNIZED_VOLUME`（"这不是我的卷"）才继续问下一个 FSD；设备创建失败路径却直接返回裸的 `0xC000003B` ⇒ 链断。第 11 轮实测：后注册的坏变体先被问到（`MountCalls=1`），先注册的变体**连广播都收不到**（键里连 `MountCalls` 都没有） | 该路径记账后统一 `st = STATUS_UNRECOGNIZED_VOLUME`（如实说"我挂不上"，也不替别的 FSD 做决定） | 旧版只调 `stfs_st_open` 并保留 `stfs_st_context_t`，**拿不到 `stfs_meta_context_t`** ⇒ CREATE/DIRECTORY_CONTROL/READ/WRITE 无 40 层句柄可用，永远无法被服务 | 改调 **`stfs_meta_volume_open`**（`meta.h:982`；内部调 `stfs_st_open`，`ledger.c:1676`），上下文**内嵌**设备扩展（稳定地址，因为卷句柄 = 该地址，`ledger.c:1814`）；关闭走 `stfs_meta_volume_close`（它内部关 30 层句柄），**不调 `stfs_st_close`** |

另加：`IRP_MN_REMOVE_DEVICE` 的清理（归还池内存 + 关 **40 层卷句柄** + 清 VPB），
以及单次 IRP 1 MiB 分块上限。

## 6. 真机/虚拟机排障：诊断注册表

驱动无法在开发机上直接跑，所以挂载链把关键量写进注册表：

```
HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag
  DriverLoaded / MountCalls / SectorSize / CapacitySectorsLo / CapacityFail
  SafeCfgRc / LedgerParseRc / ClusterSize / ClusterCountLo
  LedgerAllocFail / PoolAllocFail / MetaOpenRc / Mounted / MountFail
  DevSeq / DevCreateRc / DevCreateTry / DevNameLen / DevExtBytes / ReportedAttachRc
  IoReads / IoWrites
```

一查即知卡在哪一步：

* `CapacityFail=1` ⇒ 拿不到容量（`IOCTL_DISK_GET_LENGTH_INFO` 与兜底几何都失败）；
* `SafeCfgRc` 非 0 ⇒ 取 20 层 L4 入口表就失败了；
* `LedgerParseRc` 非 0 ⇒ **这盘不是 StFS**（或主管/副总账皆不可信）：值即
  `stfs_status_t`（`STFS_ERR_CORRUPT` = 扇区不是合法总账）；
* `LedgerAllocFail` / `PoolAllocFail=1` ⇒ 内核池不足（暂存区最大约 40 MB/卷，
  64 KiB 簇时总计约 48 MB）；
* `MetaOpenRc` 非 0 ⇒ 40 层 `stfs_meta_volume_open` 拒绝（值即 `stfs_status_t`）。
  （**注意**：这些键只在 `PASSIVE_LEVEL` 可写；`StfsWinDiag` 在别的 IRQL 直接返回。）

`ProbeResult` 与 `StOpenRc` 两个键**已随 F5/F6 删除**（前者是那个恒假的扇区 0 判据，
后者是"只开存储层"时代的诊断量）；若注册表里还留着旧值，那是上次挂载的残留。

## 7. 与 `verify/gate_all.py` 的关系（驱动 E2E 已进门禁；构建仍未进）

**已进**：`verify/driver_e2e.py`（B6 驱动薄层端到端，真内核加载签名 `stfs.sys`）是门禁的
正式一步 —— 完整门禁 `[8/10]`（`verify/gate_all.py:406-414`）在 `vm_smoke`/`vm_arm` 之后运行它；
只跑这一步用 `python verify/gate_all.py --only-drv`（`verify/gate_all.py:290-297`）。
它需要底座：QEMU + OVMF + `CurrentUser\My` 里的测试签名证书 + 基座镜像 + 端口 18080 空闲。
**缺底座 ⇒ 脚本自身 rc=2（前置不满足），门禁视为红，不许静默跳过**；CI（ubuntu）必然缺，
故 CI 侧用 `--skip-drv` 显式跳过并写明原因（台账 `verify/GATE-ROSTER.md` 第 8 行）。
四条负对照（未签名／坏 MZ、篡改 spdev 且 `IoReads` 必须为 0、坏 `STFSLDG1` 总账、只读卷上写必败
且整盘 sha 不变）缺一即红；正对照必须与 `tools/use_e2e.py` 产出的 `expect.json` 逐项对上。

**仍未进**：驱动**构建**（`drvbuild.py`，需 zig + WDK + SDK）不进 `gate_all.py` —— 在没有 WDK
的机器上会假红；构建验收靠第 3 节的命令 + 第 6 节的诊断量。本目录也不触发
`wired_consumer`/`quality_scan` 的仓级规则（非包目录直接跳过；本目录文件均无 BOM）。

## 8. 本轮发现的库/契约面缺陷与纪律（**登记，不自行改库**）

驱动只依赖公开接口（`stfs_meta_*` / `stfs_sp_*` / `stfs_st_*`），所以各库模块以后
各自升级都行，只要接口不变。以下是本轮**实证**发现的、需要**人类裁定归属**的问题：

| # | 发现 | 证据 | 本层的处置 |
| --- | --- | --- | --- |
| F7 | `stfs_dir_entry_t::class_` 的**值域与头文件声明冲突** | 实现写 `dir.c:704`：目录 = `1u`、文件 = `0u`（`dir.c:512`/`dir.c:1325` 同）；`tools/stfs_use.c` 全篇 9 处按 `class_ == 1u` 判目录。而头文件把它声明为 `stfs_file_class_t`，那里 `REGULAR = 1`、`DIRECTORY = 5`；`STFS_FILECLASS_*` 实际只被 90 包检测用到 | 按**实现约定**（0=文件/1=目录）判，并在代码里写明冲突；不自行改库 |
| F8 | 暂存区是**每卷一份的共享缓冲**，条目名是**借用指针** | `meta.h:729`（"下一次同卷调用会覆盖名字"）；`stfs_use.c:1255-1258` 也是调用方提供 | 库调用一律在 `lib_lock` 下**串行**；借用指针在释放锁前拷走 |
| F9 | 库**没有**"打开已存在目录"的公开 API | 只有 `stfs_meta_file_open`（文件） | 用公开的 `stfs_meta_slot_alloc(vol, STFS_META_SLOT_DIR, …)`（`stfs_use.c:1546` 范式）；`attrs_slot`/`has_parent` 填不了；RW 挂载下目录对象的属性写**只拒真改动**：`ntfs_attrs` 与缓存值不同（且非 0）、或三个时间里有一个既非 0 又不等缓存值 ⇒ `STATUS_INVALID_HANDLE`；**写回原值按真 no-op 回 `STATUS_SUCCESS`**（判定 = 纯函数 `StfsWinDirAttrDecide`，切片回归 `windows-driver/test/slice_setbasic_test.c`）。★2026-12-14 收窄的理由：PowerShell 5.1 的 `Remove-Item -Force` 删**目录**前会**无条件**写一次属性（把 ReadOnly 位清掉；主机 NTFS 对照见 `docs/FIX-dir-delete-win32-6-2026-12-14.md`），一律拒 ⇒ 删目录死在 SET_INFO、用户态 win32=6（ERROR_INVALID_HANDLE），删除根本没开始 |
| F10 | **无逐段 extent 查询** ⇒ Windows 的 `FSCTL_GET_RETRIEVAL_POINTERS` 无法如实实现 | `stfs_meta_file_ioctl` 只给 `FILE_EXTENTS` 的 `[runs][block_count]` 一对 | 该 FSCTL 暂不实现（不编映射表） |
| F11 | `stfs_meta_ledger_commit_t` **没有 `vol_attrs` 通道** | 提交结构字段清单 | `FSCTL_MARK_VOLUME_DIRTY` 只能如实拒绝（只读卷本就写不下） |
| F12 | 50 包是**恢复日志**、不是 USN 日志；`stfs_meta_event_*` **无生产者** | `meta.h:1000-1005` | 变更通知只能由本层自己记账（未开始）。**2026-12-15**：40 已有内存态 USN 风格变更流（`usn.c`；驱动 `FSCTL_QUERY/READ_USN_JOURNAL`），但 `IRP_MN_NOTIFY_CHANGE_DIRECTORY` 仍 NOT_SUPPORTED |
| F13 | `drvbuild.py` 的 `PKGS` 缺 **A0**（`stfs_winmap.h` 属 A0） | `drvbuild.py:34-35` = 20/30/40/50/70 | 要调 A0 的映射函数就得先补进 `PKGS`（待裁定：镜像语义 or 加包） |
| F14 | `stfs_dir_entry_t` **只有 `modified_ns`**，没有 created/accessed，也没有 `alloc_bytes` | 结构字段清单（8 处字段） | 枚举里创建时间/访问时间/分配大小**如实置 0**（不编造）；写侧 `stfs_meta_file_set_attr` 已有 created/accessed 通道（S4-C2），**枚举读侧仍缺** ⇒ 本判维持 |
| F15 | **没有按名直接查找的公开 API** ⇒ 按名查找只能逐页扫 | `meta.h:730`（一页只读一个块、`max_entries`>0）；`stfs_meta_dirview_find` 是**内存视图**的查找，不是盘上查找 | `Create` 每次扫页（目录大时是 O(n) 次页读）；如实记账，不假装有索引 |
| F16 | `patch_pe` **清掉了 `LoadConfig` 表却留着 `GUARD_CF`（`DllCharacteristics & 0x4000`）** ⇒ 名义上 CFG 保护开启、实际没有加载配置表 | `windows-driver/drvbuild.py` 的 `patch_pe`（清 `IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG`，因为链接出的 LoadConfig 目录在签名后会指向越界的旧偏移）；`verify/drv_image.py` 判据集**不含**该条，只打一条「非计数提示」 | **不动补丁**（本层是窄只读路径，CFG 表存否不改变行为）；登记待人类裁定 |
| F17 | `stfs_meta_dir_remove` 成功即释放该**主体**的**全部**句柄槽（不只是调用方那一只） | `dir.c:899-911`；S4-C4 实证：删除成功后 FCB 必须清 `owns_slot`/`handle` 防双还 | 本层如实照办并登记：同一文件的**其他**打开句柄在删除后由库单方面失效 ⇒ **不假装** Windows"最后一句柄关闭才见墓碑"的语义；墓碑由 CLEANUP 执行，`CloseHandle` 拿得到失败码 |
| F20 | `stfs_meta_dir_rename` 的 `on_conflict` **只支持 FAIL**，跨子卷重命名未落地 | `dir.c:1052`；S4-C3 实证 | 未知 Ex 标志 ⇒ 如实 `STATUS_NOT_SUPPORTED`；`ReplaceIfExists` 在目标不存在时照常迁移（`cmd move /y` 等），目标已存在 ⇒ `OBJECT_NAME_COLLISION`（不假装替代/不覆盖）；本工具链 WDK 头早于 RS1 ⇒ 按 MS 布局镜像 `FILE_RENAME_INFORMATION_EX_WIN` + 三个 `FILE_RENAME_*` 常量（`#ifndef` 守护，值取公开定义） |

**尺寸墙审计（用户指定项，结论：驱动侧无需处理；行号与宽度按 B9 复核，宽/尺寸为 B8 后的值）**：

* `STFS_META_MAP_MAX_RUNS = 128`（`meta.h:675` 定义；`file.c:891`/`file.c:1474` 强制点、`file.c:1558` 解码上限）**不是文件字节上限**，
  而是 **v2 位置映射**的段数上限；v2 布局**没有链** ⇒ 段数超过该上限时映射写不出来
  （`file.c:886-894` 明确记载）。而 `map_buf[8+12×128] = 1544 B`（B8 后段记录 12 B = 首簇 u64 + 簇数 u32）相对簇载荷
  （4 KiB ⇒ 4088 B）**远未用满**，所以该常量可放宽。
  **⚠ 2026-10-10 演进注（原值一字未删，就地改为新值并留档）**：上一段原为
  「`STFS_META_MAP_MAX_RUNS = 32`（`meta.h:659` 定义…）… `map_buf[8+12×32] = 392 B`（…）**远未用满**，所以该常量可放宽」，
  行号 `:659` 已过时（现为 `:675`）。本批**真的放宽了**：取 **128**（= 上游 `file.c`
  `FILE_CHAIN_MAX_SEGS` 的真实可达上限，最小充分值；不是容器算术上限 337/336）⇒ 写侧两处段数墙
  **结构性不可达**，且 `file.c` 有编译期断言把"映射容量 ≥ 上游段数上限"钉死。**驱动侧无需处理**这一条
  （结论同本节标题）：驱动只按 `stfs_meta_file_read` / `stfs_meta_file_write` 调用，段数上限是库内实现细节；
  唯一要知道的是**单向**性——33..128 段的卷**旧二进制读不出**（`n > cap` ⇒ `CORRUPT`，"降级二进制约等于丢文件"）。
* **v1 布局本身就是"块不要求紧邻"的指针链**（`next_blk`），**没有段数上限** ——
  这正是用户要求的"别让块只能紧邻，用指针"。
* `STFS_META_OBJECT_MAX_CLUSTERS = 128`（`stfs_meta_layout.h:187`）是**单对象簇数**上限，
  即 git `dd8e1b1`"主体表容量 32 → 4096（+ 单对象簇数上限 2 → 128）"那次拆的墙。
* **裁定（用户 2026-10-04）**："40 层有实现那就直接调用 lib 上" ⇒ 这些墙**由库决定**，
  驱动**不搬老手搓驱动的代码**（只许抄"拆墙"、且库已有实现），驱动只按
  `stfs_meta_file_read` / `stfs_meta_file_write` 的接口调用。
## 9. 2026-11-09（task-9）：由 FSD 自己向 MountMgr 建挂载点（0x7F）

### 为什么系统不会替我们建

0x7F 是**未分配**的 MBR 分区类型（本机 SDK `Include/10.0.26100.0/shared/ntdddisk.h` 的
`PARTITION_*` 常量表里没有它，与 0x07/0x42/0xEE 等不同）。volmgr/partmgr 因此不把该分区
变成"卷 devnode"，MountMgr 的 `MOUNTDEV_MOUNTED_DEVICE_GUID` 到达通道也就永远收不到
"这个卷来了" —— **不是被显式拉黑，而是没人替它建挂载点**。现场形状与这完全一致：
FSD 已挂在真实分区上（`MountVolIrp=1 / MountVolRc=0 / Mounted=1 / StepOk=8`），
provider 四件套也全绿（MountMgr 确实来问过我们 name / unique id），但 `mountvol` 不列卷、
`Get-Partition.AccessPaths=['']`、`enum_letter last=1005`。

### 正解（官方文档原文）

`IOCTL_MOUNTMGR_CREATE_POINT` 就是"clients can use this IOCTL to request that the mount
manager create a persistent symbolic link name for the indicated volume"，且文档明确：

> The mount manager allows the creation of a new persistent symbolic link name **even if it
> has not yet been notified of the given volume** in the MOUNTDEV_MOUNTED_DEVICE_GUID device
> interface notification. In such a case, the mount manager simply creates the symbolic link
> and updates the mount manager database.

来源（本机可核）：

* <https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/mountmgr/ni-mountmgr-ioctl_mountmgr_create_point>
* <https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/mountmgr/ns-mountmgr-_mountmgr_create_point_input>
* 头文件：`mountmgr.h`（`MOUNTMGR_CREATE_POINT_INPUT` = 4 × USHORT = 8 B，**没有内嵌 WCHAR 数组**）

**结构与偏移**（严格照文档伪代码，见 `StfsWinMountMgrCreatePointLink`）：输入缓冲自包含、
偏移从缓冲起点算，两段名字**首尾相接**（不额外对齐）：

| 字段 | 值 |
| --- | --- |
| `SymbolicLinkNameOffset` | `sizeof(MOUNTMGR_CREATE_POINT_INPUT)` = 8 |
| `SymbolicLinkNameLength` | 持久名长度（字节） |
| `DeviceNameOffset` | `SymbolicLinkNameOffset + SymbolicLinkNameLength` |
| `DeviceNameLength` | 本卷设备名长度（字节，\Device\StfsVolume<N>） |

**时机**：挂载 IRP 成功返回之后、设备完全就绪（`remove_lock` / `d->self` 都初始化完之后）。
本实现由挂载成功点排一个延迟 work item（2 s），**不在挂载 IRP 内、也不在 MountMgr 到达/移除
处理窗口里**调用。run-70 的整机冻死就发生在"provider enable worker 里边同步打开 MountMgr"
这一段，所以：

* 用 `IoBuildDeviceIoControlRequest + KeWaitForSingleObject(5 s)`（`StfsWinMountMgrCallBounded`），
  超时记 `MountPtTmo` 并 `IoCancelIrp`；**绝不用会无限阻塞的同步 Zw 去等 MountMgr**；
* worker 排队时持 `fsdo` 引用，执行时拿 `remove_lock`；拆除路径先
  `IoReleaseRemoveLockAndWait` ⇒ 要么等它做完，要么让它拿不到锁直接退出，不会 UAF。

### 做了什么（本版）

* `StfsWinMountMgrCreatePointLink()`：唯一入口，符号链接名由调用方给，设备名 = 本卷设备名；
* GUID 形式：`\??\Volume{...}`，GUID 内容 = 盘上卷 uuid（16 B）⇒ 同一介质跨挂载稳定；
* 盘符形式（GUID 失败时）：`IOCTL_MOUNTMGR_NEXT_DRIVE_LETTER` 让 **MountMgr 分配**字母，
  再按 `\DosDevices\<X>:` 建点；**驱动不自己挑字母**；
* 拆除：`StfsWinMountMgrDeletePointLink()` 按 SymbolicLinkName 删（先盘符、后 GUID），
  两侧都走 5 s 有界调用；
* 开关：`HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters\MountPt`（DWORD，**默认 1**；
  置 0 完全回退旧行为；`MountPtOn` 诊断键记录本轮取值）。

### 新增判据（只增不减）

| 诊断键 | 判据 |
| --- | --- |
| `MountPtSeen` | **1 才成立**：`IOCTL_MOUNTMGR_QUERY_POINTS` 按**本卷设备名**查回来至少一条挂载点。这是"挂载点真的出现在 MountMgr 数据库里"的驱动侧自证；查询失败/0 条 ⇒ 0（fail-closed） |
| `MountPtQn` / `MountPtQrc` | 查询条数与 rc（缺失/失败不得当"1 条"） |
| `MountPtForm` | 1 = GUID 形式成功；2 = 盘符兜底成功；0/缺失 = 两条都没成 |
| `MountPtGuidRc` / `MountPtNextRc` / `MountPtLetterRc` / `MountPtLetter` | 每条路径的真实 rc 与 MountMgr 分配的字母 |
| `MountPtTmo` | MountMgr 有界调用超时次数（>0 ⇒ 环境侧互锁，不是判据通过） |
| `MountPtWork` / `MountPtBeg` / `MountPtSkip` / `MountPtStop` / `MountPtNoName` | worker 是否被调度、是否进门、是否因拆除/拿不到 remove lock 退出 |

### task-13 取证键（2026-11-09 现场：CreateRc=0 但 Qn=0）

现场 `MountPtForm=1 / MountPtGuidRc=0 / MountPtQrc=0 / MountPtQn=0 / MountPtSeen=0`：建点自称成功，
按本卷设备名却查不回。为了不再靠猜，本轮把"发出去的输入"和"三种查询口径"分开落盘（全部只增）：

| 诊断键 | 用途 |
| --- | --- |
| `MountPtCreateRc` | CREATE_POINT 的 rc（与查询 rc 分开；`MountPtGuidRc` 保留） |
| `MountPtQueryRc` | QUERY_POINTS 的 rc（`MountPtQrc` 保留） |
| `MountPtInBytes` | 实际发送的输入字节数 = `sizeof(MOUNTMGR_CREATE_POINT_INPUT)` + 链接名 + 设备名 |
| `MountPtSymLen` / `MountPtDevLen` | 两段名字的**字节**长度（不含结尾 NUL） |
| `MountPtHdr0` / `MountPtHdr1` | 头两个 ULONG 原样打包：`Hdr0 = 链接偏移 \| (链接长度 << 16)`，`Hdr1 = 设备偏移 \| (设备长度 << 16)` |
| `MountPtSymFirst4` / `MountPtDevFirst4` | 两段名字前 4 字节（WCHAR 原样）⇒ 一眼看出是不是 `\??` 与 `\Dev` |
| `MountPtQLinkRc` / `MountPtQLinkN` | 按**我们的链接名**查（文档：给定链接名只回一条）⇒ 判断点是否真的在 DB 里 |
| `MountPtQAllRc` / `MountPtQAllN` | **不过滤**查全表（RC + 条数） |
| `MountPtMatchDev` / `MountPtMatchLink` | 全表里是否存在 DeviceName / SymbolicLinkName **字节精确**等于我们这两段的条目 |
| `MountPtP0Sym4` / `MountPtP0Dev4` | 全表第 0 条的两个名字前 4 字节（看 MountMgr 到底存了什么形状） |
| `MountPtQTry` | 按设备名查询最多重试 3 次（间隔 200 ms）后的实际次数 ⇒ 排除"异步落地" |

**布局核对结论（本机可复现）**：`mountmgr.h` 的 `MOUNTMGR_CREATE_POINT_INPUT` 是 4 × USHORT = **8 B**，
不含内嵌数组；MSDN 伪代码与我们现在的填法一致（`SymbolicLinkNameOffset = 8`、
`DeviceNameOffset = 8 + 链接长度`、长度都是**字节**、名字不带 NUL、链接在前设备在后）。
WinBtrfs 的 `src/shellext/mountmgr.cpp`（`mountmgr::create_point`）用的是同一套偏移/长度写法，
所以"长度按字符 / 含 NUL / 顺序反了"这三种经典错法在本实现里都不存在；
下一轮靠 `MountPtQLinkN` / `MountPtQAllN` / `MountPtMatchLink` 判定"点到底落没落地"。

**边界（不变）**：`MountPtSeen=1` 只证明 **MountMgr 层**（`mountvol` / `FindFirstVolume` 的数据源）有了
这条挂载点；它**不**证明 `Get-Partition.AccessPaths` 出现 GUID（那一条仍取决于 volmgr 是否为
0x7F 建卷 devnode，属于另一层），也**不**证明 `Get-Volume` / `Format-Volume` 可用。宿主侧若要把
"mountvol 出现新卷"写成门禁，需要另开 verify/ 的判据任务（本任务写范围只有 `windows-driver/`）。

### task-13b 现场判读与对照实验（2026-11-09，点已落地、设备名查询查不回）

现场：`MountPtCreateRc=0 / QAllN=7 / MatchDev=1 / MatchLink=0 / Qn=0 / QTry=4 / InBytes=142 / SymLen=96 /
DevLen=38 / Hdr0=6291464 / Hdr1=2490472`。含义：

- 发送侧完全符合文档：`142 = 8 + 96 + 38`，`Hdr0 = 8 | (96<<16)`，`Hdr1 = 104 | (38<<16)` ⇒ **建点输入没错**；
- 全表 7 条里有一条 **DeviceName 与本卷字节精确相等** ⇒ **点确实在 MountMgr 数据库里**；
- 我们的链接名不在表里（`MatchLink=0`）⇒ MountMgr 另记了一个名字（很可能是它按 unique id 派生的 GUID）；
- 按设备名查询连试 3 次（`QTry=4`）仍 0 ⇒ 不是异步，是**查询输入/API 口径**问题；Seen 依旧不放宽。

本轮新增对照实验（全部只读、只增键）：

| 诊断键 | 用途 |
| --- | --- |
| `MountPtQDevN` | 设备名口径（与 `MountPtQn` 同值，便于判读；Seen 仍只看这条） |
| `MountPtMatchSymLen` / `MountPtMatchSym0` / `MountPtMatchSym1` | 匹配条目的链接名长度与前 8 字节（看 MountMgr 实际存了什么名字） |
| `MountPtMatchUidLen` / `MountPtMatchUid0` | 匹配条目的 unique id 长度与前 4 字节 |
| `MountPtQLnkMRc` / `MountPtQLnkMN` | 用**匹配条目的链接名**再查一次（判断是不是只有设备名过滤坏） |
| `MountPtLinkSeen` | 新增独立判据（**替代不了** `MountPtSeen`）：MountMgr 自己记的链接名能否反查到本卷 |
| `MountPtQUidMRc` / `MountPtQUidMN` / `MountPtUidSeen` | 用匹配条目的 unique id 查一次 |
| `MountPtMatchLnkRc` | 用匹配到的链接名 `IoGetDeviceObjectPointer` ⇒ 这条卷名到底能不能解析（层① 是否真的对外发布） |
| `MountPtQDevNulRc` / `QDevNulN` | 设备名输入变体：名字**含结尾 NUL**（长度 +2） |
| `MountPtQDevEORc` / `QDevEON` | 设备名输入变体：空段偏移指向 `sizeof(MOUNTMGR_MOUNT_POINT)` 而非 0 |

**判读表（下一轮）**：`QLnkMN≥1` 且 `QDevNulN`/`QDevEON` 仍 0 ⇒ 只有"按设备名查"这一条路坏，
层① 已发布（再看 `MatchLnkRc`/`MountPtLinkSeen`）；若 `MatchLnkRc≠0`（链接解析不到）⇒ 数据库有点、
但卷名没真正发布，属于"挂载管理器不对外发布"；若 `MatchSym0=0x003F005C`（`\??`）且 `MatchLnkRc=0`，
则层① 已通，剩下的 A1/`AccessPaths` 红是层②（volmgr 不给 0x7F 建卷 devnode），**不是本判据能修的**。
### task-13 定稿（2026-11-09）：层① 未发布，原因是卷 devnode 不存在，不是建点失败

现场（取证轮 2）：

```
MountPtCreateRc    = 0            建点调用成功
MountPtQAllN       = 7            全表 7 条
MountPtMatchDev    = 1            有一条 DeviceName 与本卷字节精确相等
MountPtMatchSym0   = 4128860      0x003F005C = UTF-16 "\\?" ⇒ 名字是 \\??\\... 形态
MountPtMatchSymLen = 96           48 WCHAR，形态就是 \\??\\Volume{GUID}
MountPtMatchLnkRc  = 0xC000003A   IoGetDeviceObjectPointer(该链接名) 解析失败（OBJECT_PATH_NOT_FOUND）
MountPtLinkSeen    = 1 / QLnkMN=1 按该链接名查询能查到（MountMgr 数据库里确实有这条记录）
MountPtQn / Seen   = 0            按设备名查仍 0（查询侧口径问题，已降级为次要）
```

**归因（定稿）**：MountMgr 数据库里有点、名字也是 `\??\Volume{GUID}` 形态，但那个符号链接在对象命名空间里
**解析不到**（`0xC000003A`，不是"没建"而是"指向的卷设备不存在"）。所以 `mountvol` / `Win32_Volume`
列不出来。根因是 0x7F 是未分配 MBR 类型 ⇒ volmgr 不给它建 `STORAGE\Volume` 卷 devnode ⇒ MountMgr
按"卷设备到达"建出来的链接没有目标可指。**CREATE_POINT 只补了数据库记录，补不出卷 devnode；
这不是建点失败，也不是我们输入结构的问题。**

判据纪律不变：`MountPtSeen` 仍按"设备名查询"口径；`MountPtLinkSeen`/`QLnkMN` 只是诊断证据，
不能替代它（后者只能证明库里有记录，不能证明 Windows 认出了卷）。

**层归属**：层①（MountMgr 发布：mountvol/Win32_Volume）**未通**，且不是挂载点 API 能修的；
层②（`Get-Partition.AccessPaths` / `Get-Volume` 关联物理分区）结构性不可达（volmgr 不建卷 devnode）。
要继续只能走 R1（自建卷设备）或路线 B（已否决）；R1 的边界与代价见 `B6-NATIVE-VOLUME-PLAN.md`
的「task-13 定稿 / R1 可行性边界」一节 —— 结论先写在这里：**R1 能让层① 通（自建卷设备，
MountMgr 为真 devnode 建链接），但不会让物理 0x7F 分区的 `Get-Partition.AccessPaths` 变绿；
若门禁坚持要那条，则该门禁必须改口径或走已被否决的路线 B。**
### R1 首轮启用与证据（task-17，2026-11-09）

**启用（宿主命令，worktree 根目录）**：

```
python verify/driver_write_e2e.py --child-vol
```

`--child-vol` 写 flags `childvol=1`；客机 agent 在**挂盘前**把 `ChildVol=1` 写进
`HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters`（FSD 实例读这个键）。

**首轮纪律**：只验证到「child PDO 出现 + 卷 FDO 注册成功 + MountMgr 发来三问」；**不挂载、不格式化**。
FSD 侧必须继续拒绝挂载 child 卷（`ProvChildMountSkip=1`，只读优先/单写者原则；同一介质双挂=数据损坏风险）。

**驱动侧本轮补齐的四处缺口（复核 HEAD 时发现，不补则 R1 走不到三问）**：
1. `StfsWinProvAddDevice`（bus FDO）没把设备登记到 `g_stfs_prov_dev` —— bd3cee5 撤回层①隔离实验钩子时
   连带删了。没有它：`StfsWinDispatch` 无法把 bus FDO 的 IRP 分流到 provider 面（会掉进 FSD 生命周期），
   `StfsWinProvExt()` 也拿不到 bus（`CreateChildById`/`IsChildVolume`/BusRelations 全废）。
2. `StfsWinDispatch` 对 child 设备的分流原来以 `g_stfs_childvol != 0` 为前提 —— 但 provider 是**另一个
   服务键**（`stfsvol\Parameters`），FSD 侧写的 `ChildVol=1` 传不过去。现在改为只按 `IsChildVolume()`
   判定（provider 实例有 bus；FSD 实例 bus==NULL 天然 FALSE，安全）。
3. FSD 侧新增 `StfsWinIsChildVolTarget()`：跨实例靠设备名 `\Device\StfsVolChild<N>` 识别 child 目标，
   保证首轮纪律在 FSD 实例里也成立（原来的 `StfsWinProvIsChildVolume()` 在 FSD 侧恒 FALSE）。
4. **卷 FDO 的 PnP/Power 被错误地转发给 `RealPartition`**：`StfsWinProvForward` 对 child FDO 无条件走
   `ForwardTo(p->RealPartition)`，而首轮 RealPartition 为空 ⇒ `IRP_MN_START_DEVICE` 回
   `STATUS_DEVICE_NOT_READY` ⇒ devnode 没起来 ⇒ 接口使能失败 ⇒ MountMgr 不会来问三问
   （现场会看到 `VolIfRc=0` 但 `VolIfEnabled=0`、`VolNameQ/VolIdQ=0`）。
   已改成：PnP/Power 原样下发给 child PDO（`p->Lower`，由 `IsChildPdo` 分支回 SUCCESS），
   只有卷级 IOCTL 才转发 `RealPartition`。另在 START 之后补一次
   `StfsWinProvQueueEnable` 重排（CAS 已排队时 no-op），保证"使能一定在 START 之后"。

**证据键（首轮判读）**：

| 键 | 期望 | 失败含义 |
| --- | --- | --- |
| `ProvChildAdd` | 1 | 0 且 `ProvBusMissing=1` ⇒ provider 没起来 / `\Device\StfsProvider` 不存在 |
| `ProvChildAddDev` | 1 | 0 ⇒ PnP 没为 child PDO 调 AddDevice（BusRelations 没被采纳） |
| `ProvChildFdo` / `ProvChildFdoRc` | 1 / 0 | FDO 建失败（rc 为真实 NTSTATUS） |
| `VolChildN` | ≥1（每卷 +1） | 0 ⇒ child PDO 没建出来（看 `ProvChildPdoRc`/`ProvBusMissing`） |
| `VolFdoN` / `VolFdoRc` | ≥1 / 0 | `VolFdoRc≠0` ⇒ `IoCreateDevice` 失败 |
| `VolIfRc` | 0 | ≠0 ⇒ `IoRegisterDeviceInterface` 失败（child 不是 PnP devnode / GUID 未定义） |
| `VolIfEnabled` | 1 | 0 ⇒ 使能被拒/被停（看 `ProvEnableRc`/`ProvEnableStop`、身份 `ProvIdIn`） |
| `VolNameQ` | ≥1 | 0 ⇒ MountMgr 没来问 DEVICE_NAME（到达未成立/设备打不开） |
| `VolIdQ` | ≥1 | 0 ⇒ 没问 UNIQUE_ID（同上） |
| `VolSuggestQ` | ≥1 | 0 ⇒ 没问 SUGGESTED_LINK_NAME（不影响 arrival，但少一次建名机会） |
| `VolBusRel` | ≥1 | 0 ⇒ BusRelations 处理器没交回 child（PnP 不会枚举） |
| `VolLnkAdd` | ≥0（首轮可为 0） | 1 ⇒ MountMgr 已为它建持久链接（层① 的强信号，但不要求） |
| `ProvChildMountSkip` | **1** | 0 ⇒ FSD 没拒绝 child 挂载（首轮纪律被破，等 `MountVolRc` 一起看） |

注：`Vol*` 键由 PnP/worker 异步产生（`IoInvalidateDeviceRelations` 之后才 AddDevice），判读要等挂载后的
快照（RO 挂载完成/`p5.4 ro wait` 之后），不要看 p4 早期的空表。
### R1 首轮判据（可直接落成 harness 判据）

**取数时机**：`Vol*` 是计数/异步标记，必须从 **RO 挂载完成之后的快照**取（`ro.diag` 或 `rw.diag_before`），
不要看 p4 早期空表。所有 `Vol*Q` 是**次数**（≥1 即"被问过"），`VolChildN/VolFdoN` 是**个数**。

**阶段一总判据（建议的 harness 表达式）**：

```
VOL_STAGE1_PASS = (VolChildN >= 1) and (VolFdoN >= 1) and (VolFdoRc == 0)
                  and (VolIfRc == 0) and (VolIfEnabled == 1)
                  and (VolNameQ >= 1) and (VolIdQ >= 1)
                  and (ProvChildMountSkip == 1)
# VolSuggestQ / VolBusRel / VolLnkAdd 只作诊断，不强判（MountMgr 请求顺序与缓存会变）
```

| 键 | PASS / 期望 | 失败含义 | 下一步动作 |
| --- | --- | --- | --- |
| `ProvChildAdd` | 1 | child PDO 没建：provider 没被投递到 / `CreateChildById` 早退 | 看 `ProvBusMissing`、`ProvChildPdoRc`、`ProvChildNoEndpt` |
| `ProvChildAddDev` | 1 | PnP 没为 child PDO 调 AddDevice | 看 `VolBusRel`（=0 ⇒ BusRelations 没交回）/ `ProvBusRel`；查 bus FDO 的 PnP 分流 |
| `ProvChildFdo` / `ProvChildFdoRc` | 1 / 0 | 卷 FDO `IoCreateDevice` 失败 | rc 即真实 NTSTATUS；查设备类型/内存 |
| `VolChildN` | ≥1 | 0 ⇒ child PDO 没建（与 `ProvChildAdd=0` 同因） | 先修 provider 段，别看后面 |
| `VolFdoN` / `VolFdoRc` | ≥1 / 0 | `VolFdoRc≠0` ⇒ `IoCreateDevice` 失败 | 看 rc 细分；对照 `ProvChildFdoRc` |
| `VolIfRc` | 0 | ≠0 ⇒ `IoRegisterDeviceInterface` 失败：child 不是 PnP devnode / GUID 未定义 | 检查 `VolAddDev=1`、child 是否 `DO_BUS_ENUMERATED_DEVICE`、`MOUNTDEV_MOUNTED_DEVICE_GUID` 定义 |
| `VolIfEnabled` | 1 | 0 ⇒ 使能被停/被拒：worker 看到 `EnableStop` 或 `IoSetDeviceInterfaceState` 失败 | 看 `ProvEnableRc`（真实 rc）、`ProvEnableStop`、`ProvIdIn`（身份到了没） |
| `VolNameQ` | ≥1 | 0 ⇒ MountMgr 没来问 DEVICE_NAME（到达没成立/目标打不开） | 先看 `VolIfEnabled`；再看 `ProvChildDevType`、`VolLnkAdd` |
| `VolIdQ` | ≥1 | 0 ⇒ 没问 UNIQUE_ID | 同上；`VolNameQ>0` 而 `VolIdQ=0` ⇒ 身份答案的结构/长度有问题 |
| `VolSuggestQ` | ≥1（诊断） | 0 ⇒ 没问 SUGGESTED_LINK_NAME | 不阻塞 arrival；但少一次由我们指定持久名的机会 |
| `VolBusRel` | ≥1（诊断） | 0 ⇒ BusRelations 没交回 child | 与 `ProvChildAddDev` 一起判；查 bus FDO 的 dispatch 分流 |
| `VolLnkAdd` | ≥0（诊断） | 1 ⇒ MountMgr 已建持久链接（层① 的强信号） | 不是首轮必需；但若 1 而 `mountvol` 仍不列，转层① 深查 |
| `ProvChildMountSkip` | **1** | 0 ⇒ FSD 未拒绝 child 挂载（首轮纪律被破；同介质双挂有数据损坏风险） | 立即停轮查 `ProvChildSkipByName`：1=名字命中，0=名字检测也没命中（看 `TgtName*` 真名） |

### `ProvChildNoEndpt` 先失败时的第一步排查（`\Device\StfsProvider` 打不开）

`ProvChildNoEndpt` 记录的是 `IoGetDeviceObjectPointer("\\Device\\StfsProvider")` 的 rc。按 rc 分流：

| 证据 | 判读 | 第一步动作 |
| --- | --- | --- |
| `ProvChildNoEndpt=0xC0000034` | 设备名不存在：provider 服务没加载（未启动/服务名不是 `stfsvol`/老映像没注册 `\Device\StfsProvider`） | 客机 `sc query stfsvol`；`Get-PnpDevice -PresentOnly \| ? InstanceId -like "ROOT\\STFSVOLUME*"`；确认 devnode 已 START |
| `ProvChildNoEndpt=0xC0000022` | 访问被拒：打开标志/安全描述符问题 | 查 provider FDO 的 `FILE_DEVICE_SECURE_OPEN` 与打开 access |
| `ProvChildOpened=1` 但 `ProvChildIoctlRc≠0` | 端点打开成功、IOCTL 失败：角色判定/分发走错（`StfsWinProvDispatch` 没接住） | 看 `ProvChildDevType`（应等于 root PDO 类型）、`ProvChildDevStack`（≥1）；确认部署的是新映像（`ProvBuildId`） |
| `ProvChildIrpNull=1` | `IoBuildDeviceIoControlRequest` 失败 | 基本是内存；看系统压力 |
| `ProvBusMissing=1` | 端点/IOCTL 都通了，但 provider 实例没有 bus（`g_stfs_prov_dev==NULL`） | 这就是 b801c27 修的那条：确认 provider 映像确实更新（`ProvBuildId` 必须是当前构建号） |

**部署面提醒（最容易被忽略）**：同一 `.sys` 有两个服务身份 —— FSD 用 `（镜像名见 windows-driver/stfs_names.h 的 STFS_IMAGE_NAME）`，provider/bus 用
`stfs.sys`。只换 FSD 映像而 provider 仍跑旧 `.sys` 时，本轮的 dispatch 修复不会生效，现场表现就是
`ProvChildNoEndpt`/`ProvBusMissing` 依旧。**本构建的两个号：`FsdBuild=373`（每次挂载写）、`ProvBuildId=371`
（provider 启动写）**；判部署只看 `ProvBuildId`（365=修复前、366=缺 PnP START、367=缺自报，都必须判红），不要只看 `FsdBuild`。

**开关链复核（2026-11-09，只读审计）**：

- 宿主 `--child-vol` → `serve/flags.txt` 写 `childvol=1`（`verify/driver_write_e2e.py`）；
- agent 启动读 flags → `$CHILDVOL_ENABLED`；**每次 `AttachVhd` 前** `Ensure-ChildVol` 重写
  `HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters\ChildVol=1`（服务键必须已存在）；
- FSD 每次 `StfsWinOpenVolume` 用 `StfsWinReadRwOptin` 重读该值并落 `ProvChildVolOn` —— 链路成立；
- **provider 侧写的是死键**：agent 往 `stfsvol\Parameters` 写的是 `ChildVolTest`（名字不对），而且
  provider 的 DriverEntry 在角色分支里直接 return，**根本不读 Parameters**。当前不影响 R1（provider 不需要
  这个开关；`CreateChildById` 由 FSD 的 IOCTL 驱动），但 `childvol-probe.txt` 与那两个 `ChildVolTest` 写点
  是误导，建议 verify/ 侧后续清掉。
### B-FSD：FSD 自报 root 设备，拆掉「安装期 devnode」这堵墙（task-19，2026-11-09）

> **用户最终拍板（2026-11-09）**：B 为运行时主路；`IoReportRootDevice` 是 Win8+ 特性，本项目**有意不兼容 Win7/XP**。
> INF 仍是客户环境的真实安装路径（不是被替代品）；两条路各自独立验证、判据不合并（`卷身份路径[INF]` / `卷身份路径[自报]`）。

用户拍板 B：不再要求快照里预装 devnode，由**每轮必加载的 FSD** 在 DriverEntry 里调用 `IoReportRootDevice(DriverObject)`
（Win8+，ntddk.h；本机 WDK 26100 已声明）自报一个 root-enumerated PnP 设备。PnP 把它当 root 设备配置，
按 INF 加载函数驱动并调用其 AddDevice：bus FDO 就此成立，child PDO → 卷 FDO → MOUNTDEV 三问这条链
不再依赖任何安装动作。

**为什么不是「FSD 造非 PnP FDO 当 bus」**：`IoInvalidateDeviceRelations` 的文档参数是 **Pointer to the PDO**
（传 FDO 会 `PNP_DETECTED_FATAL_ERROR`，本仓 run-86 已踩）；`IoRegisterDeviceInterface` 的第一个参数也是 PDO，
非 PnP 设备调用回 `0xC0000010`（现场 ProvChildRc 的码）。天真的 B 不成立。

**驱动侧（第一版）**：
- 开关 `Parameters\RootSelfReport`（DWORD，**默认 1**）：0=关；1=FSD 自报（默认）；2=provider 自报（兜底）。
  两条并行：产品仍必须带 INF（客户标准安装），自报是**增量能力**，不替代 INF；
- FSD DriverEntry 末尾（AddDevice/MajorFunction/IoRegisterFileSystem 都就绪之后）调用；
  失败**不降级挂载**，只记 `ProvRootFail` 并继续跑；
- AddDevice 保护：每实例只允许一个 bus（第二个记 `ProvAddDup` 并失败）；`\Device\StfsProvider`
  被别实例占用时改用 `\Device\StfsRootBus`（记 `ProvAddName=2`），`StfsWinProvRequestChild` 优先用
  **本实例 bus 指针**（`ProvChildLocal=1`），不再按名字跨实例；
- INF（两份都改）：`windows-driver/stfs.inf` 与 `windows-format/stfs.inf` 都加了 `root\stfs` → StfsVol_Install
  （AddService `stfsvol`，ServiceType=1）；同时预留 `root\stfsvol`（provider 自报兜底，无需再改 INF）。

**兜底（已写进代码注释）**：若 PnP 不认 FSD 的 DriverObject（`ProvRootRptRc=0` 且始终无 `ProvAdd`），
把同一调用搬进 **provider（stfsvol）** 的 DriverEntry，由 `sc start stfsvol` 拉起（普通内核驱动，
PnP 形状更标准）；再失败才退回安装期 devnode。

**判读（一眼分叉）**：

| 证据 | 含义 | 下一步 |
| --- | --- | --- |
| `ProvRootRptRc=0` ∧ `ProvRootDev=1` ∧ `ProvAdd=1` | 自报 + 绑定 + bus 全部成立 | 继续看 `Vol*` |
| `ProvRootRptRc=0` ∧ **无** `ProvAdd` | PnP 没绑定：INF 未匹配/未入库/设备未按新 INF 配置 | 确认镜像是**新的** `windows-format/stfs.inf`，且 p4 安装后执行了 `pnputil /scan-devices`（或重启） |
| `ProvRootRptRc≠0` / `ProvRootFail≠0` | `IoReportRootDevice` 本身失败 | 切兜底（provider 自报） |
| `ProvAdd=1` 但无 `VolChildN` | bus 有了，但 BusRelations/AddDevice 链没通 | 看 `VolBusRel` / `ProvChildAddDev` |
| `ProvAddDup=1` | 同一实例出现第二个 bus（旧 devnode 与自报同时到） | 正常降级，不影响第一个 bus |

**INF 绑定时序（验证轮怎么起）**：
1. 自报发生在 DriverEntry（**开机时**）。那时 PnP 只能按 DriverStore 里已有的 INF 匹配 `ROOT\STFS`；
   若本轮才刚更新 INF，设备第一次会处于「未配置」状态。
2. 安装新包（p4 的 pnputil/devcon）之后，执行 `pnputil /scan-devices` 让 PnP 重新枚举 root 设备
   （**不需要重启**；scan-devices 会重新处理未配置设备）。Fallback 是重启一次。
3. ⇒ **下一轮验证必须重装 INF 包**（两份 INF 都变了），并在 p4 安装后加一次 `/scan-devices`
   （agent 在 verify/，需 probe-x2 配合）；否则现象固定为 `ProvRootRptRc=0` 且无 `ProvAdd`。
4. 设备身份跨重启持久：首轮成功配置后，后续开机 PnP 会自己枚举，不再需要 scan。

**本构建**：`FsdBuild=373`、`ProvBuildId=371`（部署只看 `ProvBuildId`：365=修复前、366=缺 PnP START、
367=缺自报、368=仅 FSD 自报、369=含 provider 兜底、370=当前（含路径标记））。
### 两条路各自成立（task-20，2026-11-09）：不允许只验一条

用户口径：**INF 是客户环境的真实路径**，自报是增量能力，不是替代品。两条路都要**独立**可成立，
harness 分成两条不合并的判据：`卷身份路径[INF]` 与 `卷身份路径[自报]`。驱动侧用 `ProvAddPath` 标记
bus 是哪条路来的：**1 = 安装期 INF devnode（ROOT\StfsVolume / ROOT\StfsBus）**，
**2 = IoReportRootDevice 自报（ROOT\STFS / ROOT\STFSVOL）**，0/缺失 = 未知。

| | INF 路（产品/客户） | 自报路（运行时增量） |
| --- | --- | --- |
| 前置条件 | 镜像里已按 INF 装出 devnode（Enum\ROOT\…）+ `stfsvol` 服务在跑 + 包在 DriverStore；`RootSelfReport=0` 或自报未成功 | FSD 加载（每轮必在）+ `RootSelfReport=1`（默认）+ INF 的 `root\stfs` 模型已入库 + PnP 接受 FSD 的 DriverObject |
| 失败表现 | `pre-purge n=0` / `ProvChildNoEndpt` / `ProvAdd` 缺失 / `ProvAddDupPath=1`（被自报抢先） | `ProvRootRptRc≠0` 或 `ProvRootDev=0`；或 `ProvRootRptRc=0` 但无 `ProvAdd`（INF 未匹配/未 scan） |
| 成功后 | `ProvAddPath=1` → `Vol*` 链 | `ProvAddPath=2`（`ProvRootRptRc=0 ∧ ProvRootDev=1`）→ `Vol*` 链 |
| 验证轮配置 | `RootSelfReport=0`（只走 INF），或 devnode 在、自报失败 | 默认 `RootSelfReport=1` 且**不依赖** devnode（快照 n=0 也能验） |

**运行时自动选择（依据）**：两条路都会走到 `StfsWinProvAddDevice`；每实例只允许一个 bus ——
**先到先得**。默认 `RootSelfReport=1` 时自报设备在 DriverEntry 就报出，通常先到（`ProvAddPath=2`）；
落败那条记 `ProvAddDup` + `ProvAddDupPath`（1/2），所以"谁赢了"永远可见。`RootSelfReport=0` 时
只剩 INF devnode（`ProvAddPath=1`）。自报失败（`ProvRootRptRc≠0`）不会禁用 INF 路。

**provider 兜底（实验/兜底，不是产品路径）**：`RootSelfReport=2` + `sc start stfsvol`，由 provider 角色自报
（`ROOT\STFSVOL`；INF 已预留该模型）。失败再退回 INF 路。

### 测量层：角色隔离（task-21，2026-11-09）

**事故**：provider 的 DriverEntry 曾把 FSD 专有键（`Um*` / `CreDa/CreSt` / `Ren*` / `SetInfoCls` / `Si*` /
`OpenTargetDir` / `RenBase` / `FsdBuild`）全部用 **0 预占**。两个角色共用同一个 `StFSDiag` 键，而 D39 worker
重开键后会**重发自己名下的全部历史值** ⇒ provider 的 0 覆盖 FSD 刚写的真实计数。
现场：RO 快照 `FsdBuild=372`，RW 基线 `FsdBuild=0`、`Um*` 全 0 ⇒ **C3/C6/C8 的"增量=0"是假红**。

**修法**（只增不减）：
- provider 分支删除全部 FSD 专有键的预占；provider 只写 `Prov*` 前缀 + `DiagOwnerProv`；
- FSD 写 `DiagOwnerFsd`（与 `DriverLoaded` 同时）；
- 判读：两个 `DiagOwner*` 都在 ⇒ 两角色都写过自己的键；某角色的键**整体缺席** = 该角色没跑，
  **不再是"被对方清成 0"**。本构建：`FsdBuild=373`、`ProvBuildId=371`。

**顺带确认（R1 的实例累积）**：`ROOT\SYSTEM\0001/0002/0003`（n=3）是 agent **每轮同时跑
`pnputil /add-device` 与 `devcon install` 且不先去重**的结果；多个 provider 实例各自 AddDevice，
先到者占 `\Device\StfsProvider`、其余记 `ProvAddDup`，一旦占名实例被停/删，FSD 再按名字打开就是
`0xC000000E`（本轮 RW 的 `ProvChildNoEndpt` 正是这个码）。建议 verify/：安装前先枚举，
只有一个实例时**不再 add-device**；多余实例只在 p4 清理一次（不要每阶段）。


### 卷身份走官方协议 + provider 实例代次隔离（task-24/25，2026-11-09）

官方语义（MS-OFFICIAL-CONTROL-volume.md）：client 必须 IoRegisterDeviceInterface(MOUNTDEV)，
并**由 client 提供唯一 ID**；MountMgr 收到唯一 ID 后**自己创建符号链接**。我们此前从未"到达"，
自建 `\??\Volume{GUID}` 指向 MountMgr 不认识的目标 ⇒ `MountPtMatchLnkRc=0xC000003A`。

- 发布流程改为：`StfsWinMountMgrArrive`（到达）→ `NEXT_DRIVE_LETTER`（MountMgr 分配字母）→
  `CREATE_POINT(\DosDevices\X:)`；**不再自建 Volume GUID**；
- 补 `IOCTL_MOUNTDEV_QUERY_STABLE_GUID`（返回盘上 uuid）、`QUERY_INTERFACE_NAME`（如实 NOT_SUPPORTED）、
  接收 `IOCTL_MOUNTMGR_VOLUME_MOUNT_POINT_CREATED/DELETED`；
- 成功判定改为**自证**：`MountPtSeen=1`（QUERY_POINTS 按设备名 ≥1 条）才算发布；并记 `LnkResolveRc`
  （`\??\X:` 能否被 IoGetDeviceObjectPointer 解析）。新键：`ArriveSent/ArriveRc/LnkForm/LnkResolveRc`。

**实例代次隔离**：provider 旧实例的 `Prov*` 值会被 D39 worker 重发，导致"没跑也像跑过"。
新增 `ProvBootSec/FsdBootSec`（2000 纪元秒，跨启动可比较）、`ProvAlive`（disable/remove/unload 置 0）、
`ProvGenStale`。判读：`ProvBootSec < FsdBootSec` 或 `ProvAlive=0` ⇒ 旧实例残留，不得当有效读数；
`ProvAddPath` 缺失而 `ProvAdd` 有值 ⇒ 如实判红并标注"疑似旧实例残留"。
构建：`ProvBuildId=372 / FsdBuild=374`。

### 0b-1. 进度（2026-11-12 更新：**已收口 47 / 58**，旁路**尚未关闭**）

上面那段是 2026-11-11 的**起点**。`stfs_kernel_v1_t`（v1.21.0，232 B / 27 成员）落地后已实际迁移：

| 批次 | 成员 | 站点 |
| :--- | :--- | :-: |
| ① | `slots_attach / slot_alloc / slot_of / slot_free` | 22 |
| ② | `cluster_is_bad / geometry_default / name_fold_eq / path_resolve` | 4 |
| ③ | `blk_alloc_*`（11 个） | 11 |
| ④ | `volume_open` ×2（走**主表**，非内核表） | 2 |
| ⑤ | journal `_ex` 5（open/close/head_read/head_write/head_init） | 5 |
| ⑥ | 早前已搬的主表成员（`safepath/file_*/dir_*` 等） | 3 |
| | **合计** | **47** |

### ⚠️ 判据纪律：切片 mock 必须与**真结构体**同源

`windows-driver/test/slice_*_test.c` 里的 `STFS_WIN_DEV` 是**手写镜像**（`gen_slice.py` 只切函数、不切结构体）。
结构体一改（如 B5 之后多了 `api`/`ktbl`），镜像就漂：

- 漂了 **假绿**：切片编不过时若有人顺手把断言关掉/把函数从切片里删掉，"回归"就看不见了；
- 漂了 **假红**：像 2026-11-13 这次，报的是 `no member named 'api'`，看着像驱动坏了，其实是 mock 陈旧
  —— 这个红把 B5 的回归**藏了整整一天**。

护栏（已落地）：`gen_slice.py` 的 `check_mock()` 在**每次生成切片时**比对
「切片实际用到的 `d->X`」vs「真结构体成员」vs「对应 test 文件的 mock 成员」，缺一个就 `[FAIL]` 并指出缺哪个。
⇒ 加成员忘了同步 mock 时，红的是**生成步骤**且信息明确，不是编译器的 13 行报错。

### ⚠️ 判据反例：`.sys` 里的 diag 键名是 **UTF-16 宽串**，ASCII `grep` 查不到

**本仓已经栽过一次**（2026-11-13，drv-win）：想证明"水泥专属键只进水泥模式产物"，
用 `grep -c 'CementMode' stfs.sys` 查 ⇒ **两个产物都 0**，看起来"键不存在"。
真相是键名以宽串形式存在，ASCII 搜索**永远**查不到 ⇒ 这种判据会**静默假绿**（查不到 = 以为没有）。

正确写法（二选一）：

```bash
python -c "d=open('stfs.sys','rb').read();print('CementMode'.encode('utf-16le') in d)"
strings -e l stfs.sys | grep -c 'CementMode'
```

**A8「两路编译期互斥」的镜像级证据**（用上面第二条实测）：

| 宽串（diag 键名） | 老路径 `stfs.sys` | `--cement` 产物 |
| :--- | :-: | :-: |
| `CementMode` / `CementRegRc` / `CementMountOk` / `CementUnmount` | **无** | 有 |
| `FsRegistered`（既有键） | 有 | 有 |

⇒ 水泥专属键**只存在于水泥模式产物**里 ⇒ 互斥是"编译期就没进二进制"，不是运行期分支。

**可数判据**（别用印象）：`python windows-driver/abi_baseline.py --expect-max 1 --explain`
⇒ 起点 58 站点 / 现在 **19 调用点 / 7 个符号**：19 处全是设计允许的（A0 的 `stfs_win_*`、公开入口
`stfs_query_interface`、以及**驱动自有头里的 `static inline`**），**绕过公开 ABI 的直连 = 0**
（2026-12-16 实测）。

清零的两步，各有留痕（别把「0」读成「一开始就没事」）：

| 时间 | 直连 | 那一处是谁 | 怎么没的 |
| :--- | :-: | :--- | :--- |
| 2026-12-14 | 1 | `stfs_sp_crc32c`（`StfsWinCrc32c()`，只被 `StfsWinLayoutResolve` 的总账 CRC 校验用） | 7850207 把驱动里那份位级循环删掉、改成调库 |
| 2026-12-16 | 0 | 同上 | task-189 把认领闸门第三段整体改走内核表 `ledger_parse` ⇒ 驱动里**再没有任何 CRC32C 计算点**（那是手解总账才需要的），`stfs_sp_crc32c` 的声明与包装一并删除 |

顺带修掉的一处**假阳性**：`vol_access_state.h` 的 `stfs_vol_transition_allowed` 是驱动自有头里的
`static inline`（随驱动一起编译，与包根无关），原来被数成一笔债 ⇒ `--expect-max 1` 在**改动前的
主树上就已经红**（实测 b64c302 = 2 笔）。现在按「扫 `windows-driver/*.h` 的 static inline 定义」
机械认定，不按名字前缀拍脑袋。

门禁值：`gate_all` 目前传 **`--expect-max 1`**（仍绿）；实测 0 ⇒ **可以下调到 0**，但那是全局门禁
参数，归统筹改。纪律不变：出现 `KNOWN_UNMOVABLE` 表外的直连符号 ⇒ 直接红，不看总数。

**那 11 个站点各自的下场**（留痕：别把"清零"读成"一开始就没事"）：

| 站点 | 数 | 结局 |
| :--- | :-: | :--- |
| `stfs_meta_journal_bind` / `set_commit_hook` | 5 | **删**（不是搬）：40↔50 接线属**分错层**，已由 50 的 `journal_open_ex` 内部原子接线 |
| `stfs_meta_volume_flush` | 2 | 走主表 `flush_ex`（30 的 `bytes_flushed` 有真生产者，**没装恒 0 的假值**） |
| `stfs_meta_alloc_walk_paged` | 1 | 走主表 `alloc_walk`（数组形态；驱动侧预重构 `WinAllocNoteSpan` 先做完了） |
| `stfs_meta_dir_remove_subject` | 1 | 走主表 `dir_remove_subject`（05 已装配；切 NULL 就是 BSOD 的那条） |
| `stfs_st_smart_poll` | 1 | 走子表 `smart_poll`（05 已填 ⇒ 校验单里那条"暂时排除"已销） |
| `stfs_journal_replay_timed` | 1 | 走子表 **`journal_replay`**（v1.24.0）。卡点不是"缺函数"而是**缺出参类型**：只给 `_ex` 不给类型，驱动仍要 include `journal.h` 才能声明出参 |

⚠️ **口径（2026-11-13 更新）**：**"驱动绕过公开 ABI"这句话现在不成立了**（0 处）。
但它只对"直连调用"成立 —— §0d 的**真机证据仍然缺**（无 VM），两件事不要混着说。
三条 grep 判据（本层不读 50 字段 / 无"假装接好"的调用 / 切换点留痕）见交接记录 §21.6。

## 0d. ⚠️ **未验证清单**（静态证据 vs 真机证据，接手先读这一节）

本机**没有 VM**。下列各条只有"编译通过 + 静态判据 + 负对照变体可编"级别的证据，
**没有**在 guest 里跑过。**不许**在别处写成"已验证"。

| # | 未验证项 | 现在有什么证据 | 缺什么（真机怎么验） |
| :-: | :--- | :--- | :--- |
| 1 | **只读挂载真的重放日志**（裁定 4 的 Windows 半） | 门禁 `verify/ruling_gates.py` 的 R4 = OK（调用点在默认路径 `stfs_win.c:3515`）；`stfs.sys` 里 `ReplayRc/ReplayOk/RoReplayDone` 等键存在 | RO 卷 + **有**日志区：挂载后 `ReplaySeen>0`、`ReplayOk=1`、`RoReplayDone=1` |
| 2 | **只读卷没有日志区时不会让挂载失败**（灾难性回归的正面判据） | 代码路径：`read_only` 为真 ⇒ 只记 `RoJrnNoLog` 计数，不拒挂载；其余失败仍 `RoJrnFail=1` | RO 卷 + **无**日志区（全新卷）：挂载**成功**且 `RoJrnNoLog` 递增 |
| 3 | **重放失败在只读路径上也 fail-closed** | `STFS_WIN_TEST_REPLAY_FORCE_BAD` 变体可编（`stfs-nc-replaybad.sys`，含 `ReplayNc` 标记） | RO 挂载 + 注入 ⇒ `ReplayNc=2` + `RoJrnFail=2` + 挂载失败 |
| 4 | `FlushShards`/`FlushBarrier` **逐值不变**（`.flush_ex` 换出参结构后） | 代码只换出参类型（30 的 16 B → API 的 24 B），读的字段同名同义；适配器逐字段搬（`device_barrier` u32→u64 零扩展） | 真机 flush 一次：`FlushShards`/`FlushBarrier` 与改前逐值相同；另可看新增 `FlushBytes`（30 的 AC-30.19 起有真生产者） |
| 5 | `alloc_walk` **数组形态**与旧回调形态等价 | 编译通过；`verify/alloc_truth.py` 通过 2 / 失败 0（含 `aggregates_valid` 纪律）；负对照 `STFS_WIN_TEST_ALLOC_INCOMPLETE` 可编 | RW 挂载：`AllocWalkPage`/`AllocWalkExt`/`AllocWalkClu` 与改前一致；`AllocWalkMaxEntries=1` ⇒ `AllocWalkPage>1` |
| 6 | **40↔50 接线真的成功了**（驱动侧已删掉自己的 bind/hook：5 处直连于 2026-11-12 删除） | 静态只能证明 50 的计数**存在**（`meta_bind_ok/skipped/failures`）；驱动侧已无调用点可查 | 真机 RW 挂载后读这三个计数：正常卷 `meta_bind_ok≥1` 且 `failures=0`；`skipped>0` 只允许出现在"无 meta_handle/降级"路径 —— **静态证据不能替代这个读数** |
| 7 | **删掉驱动自持的 L4 表之后，40 仍能自己填 `ctx->safepath`** | 静态证据：`ledger.c:2018-2024` 在 open 里判"三个指针任一为空 ⇒ memset + `stfs_sp_get_safepath_v1(&ctx->safepath)`"；驱动侧的 `d->sp` 与 `d->mctx.safepath = d->sp` 已删 | **负对照（上机）**：临时注掉 `ledger.c:2018` 那段 `stfs_sp_get_safepath_v1` ⇒ 挂载**必须失败**；**若仍成功**，说明 40 并不依赖它 ⇒ "删驱动那份"不安全 ⇒ **回滚**并回报 |

**判据脚本本身的两个环境坑**（会咬人，已踩过）：
1. 默认临时目录被沙箱拒写 ⇒ 跑 `selftest_driver_share.py` 必须给 `--workdir <工作区目录>`；
2. zig 默认缓存目录同样被拒 ⇒ 先设 `ZIG_GLOBAL_CACHE_DIR` / `ZIG_LOCAL_CACHE_DIR` 到工作区。
本机 bash 的 IPC 还会间歇 `CreateFileMapping Win32 error 5` ⇒ 用 pwsh 跑更稳。

## 0e. 构建闭包里**为什么有 80**（改闭包前必读）

`drvbuild.py` 的 `PKGS` 现在包含 `80-翻译层与热缓存`（引擎前缀 `stfs_translate`）。**不是驱动调用它**，
而是**装配表的指针需要它**：

- 05 的装配表把 `.subject_invalidate` 接到了 80 的 per-volume 实例（`assembly.c` include `stfs_translate.h`，
  调 `stfs_tl_volume_bind` / `stfs_tl_volume_apply_invalidate`）；
- 驱动**取表**（`stfs_query_interface`）⇒ 链接 `assembly.c` 就必须能解析那两个符号，否则 `.sys` 链接期 undefined；
- 所以 80 进闭包是「**装配表必须有有效指针**」的代价，**不是死代码**。

⚠️ **裁体积前先问**：把 80 从闭包里拿掉，会让 `g_api.subject_invalidate` 变成悬空指针或 `NOT_SUPPORTED` ——
那是**语义变化**，不是优化。要么保留 80，要么让 05 在该成员上给一个显式的"未支持"实现（那是契约改动）。

**实测代价**（2026-11-12）：对象数 65 → **70**（+80 的 5 个源）、静态库 5 → **6**、`stfs.sys` 441344 → **453632 B**。

### 栈帧判据与 opt 级（同族陷阱，别踩）

`CFLAGS` **故意不写 `-O` 标志** ⇒ 默认 `-O0`。而 `-Wframe-larger-than=2048` 这条判据是**opt 级相关**的：
同一份 `40/file.c`，**-O0 有 5 个函数超 2048 B，-O2 一个都不超**。
⇒ 谁给 `CFLAGS` 加 `-O2`，栈帧判据会**静默失去牙**（全绿，但不是因为栈变小了）。
护栏：`warn_if_stack_judgment_weakened()` 在 `build_shared()` 开头检查，CFLAGS 一旦含 `-O` 就大声警告。

**唯一的例外：两个 CRC TU 单独 `-O2`**（2026-12-14，task-96 P1）
`crc_opt_flags()` 只按**源文件名**给 `safepath_crc32c.c` / `storage_crc.c` 追加 `-O2`；
`CFLAGS` 仍然不带 `-O`，`40/file.c` 的栈帧判据因此**不受影响**（这两源与它无关，也不在
`STACK_FRAME_FLAGS` 的管辖范围内）。

起因是 CRC 硬件路径在 `-O0` 下被拖死：`safepath_crc32c.c` 的 8 B/4 B 取数**没有**被折叠成 load，
机器码是 `call memcpy` + `crc32`，即**每 8 字节一次函数调用**；而 `.sys` 里那个 `memcpy` 是
>32 B 走逐字节循环的实现 ⇒ 硬件路径比软件表驱动还慢（等于白有 SSE4.2）。两处一起改才够：
源码改用 `__builtin_memcpy`（`-O0` 也出单条 load），再加 `-O2` 让循环合并
（实测同一对象内 `crc32` 指令 9 → 36 条、循环里 0 次 `call`）。

### B5（"驱动零包内头"）：**已归零**（2026-11-13）；下面三条是清零之前的"别误会"

> 归零只证明**依赖消失**，不证明"搬对了"——后者靠 §0d 的真机证据，那部分仍然缺。

**① 直连 = 1（2026-11-13 曾到 0）**（`python windows-driver/abi_baseline.py --expect-max 1 --explain`
可复核：9 个 `stfs_*` 调用点里 8 个是设计允许的 —— A0 的 `stfs_win_*` + 公开入口
`stfs_query_interface`；`stfs_journal_replay_timed` 走 v1.24.0 的 `journal_replay` 成员）。
**剩下这 1 处 `stfs_sp_crc32c` 是 2026-12-14 新记的账，不是回退**：7850207 把驱动里那份位级循环
（库的第二份实现）删掉、改成调库。卷序列号那条路走表成员 `crc32c`（`:9141`），**认盘闸门那条路
走不了表** —— 闸门跑在 `api->kernel` 可取之前。判据、时序依据、以及"为什么不自己再实现一份"
见 `windows-driver/abi_baseline.py` 文件头）。

**② 不是"表的签名暴露了包内类型"**（这句 2026-11-12 被更正过，别照抄旧说法）。
现读 `stfs.h` §13b 的事实：表里**全部是不透明 `void *`**（`slots_attach`/`slot_of`/`slot_alloc`/`slot_free`/`blk_alloc_*`），
其余走 `stfs_kernel_types.h` 的**镜像类型**（`stfs_kernel_st_geometry_t` 等）——
**40/70 的包内类型一个都没有出现在表签名里** ⇒ **表的解耦已经做完了**。

**③ 当年真卡点是驱动自己在直连库**，两类（可机械复核；两类**都已清**，下面留的是当时的量）：
1. **7 个符号直接调库**：其中 `slot_alloc`/`slot_of` **表里本来就有**，只是没走 `d->ktbl.*`
   ⇒ 现在全部走表，直连 = 0；
2. **58 处直接读 40 上下文**（`grep -c "d->mctx\." windows-driver/stfs_win.c` = **58**；现在 `mctx` 已是 `void *`，
   字段读 0）：
   `storage.safe` 14 / `storage.host` 5 / `storage.geometry` 3 / `storage.flags` 3 /
   `storage_handle` 3 / 缓冲指针（cache_memory/cluster_scratch…）9 / 其余 —— **绝大多数读的是 30 的 `storage` 子结构**。
   ⇒ **字段读不是"加个表成员"能解决的**。

**解法（混合，不需要 API 版本 bump）**：挂载时把**不变量**（几何 / sectors / cluster_count / safe）拷进设备扩展；
**会变的状态**（`flags`/`read_only`/事务号）走访问器。这样 58 处字段读变成"读本层扩展"或"调访问器"，
那 5 个包内 include 才能真的删掉。

⇒ **债务保持如实红是对的，不许为了转绿放宽白名单**。详见
`STFS-COORD/10-内核表签名与驱动零包内头-2026-11-12.md`（机理已更正）。

---

## STATUS 码分工与“有意不做成 X”清单（2026-12-01）

这一节写的是**决定**，不是遗漏。后来者若想“统一/简化”，先读这里再改。

### 1. 三个写拒绝码各管一件事，不许互串（与 NTFS 同构）

| 场景 | 码 | Win32 | 判据来源 |
|---|---|---|---|
| 卷只读挂载（物理上写不了） | `STATUS_MEDIA_WRITE_PROTECTED` 0xC00000A2 | 19 / 0x80070013 | `g_rw_writable_open == 0` |
| 卷脏 / 需重放 / 该标志写不下去 | `STATUS_FILE_INVALID` 0xC0000098 | 1006 / 0x800703EE | `vol_attrs` 的 `DIRTY_FROM_CRASH` 或 `NEEDS_REPLAY` |
| ACL / 权限拒绝 | `STATUS_ACCESS_DENIED` 0xC0000022 | 5 | 库层 `STFS_ERR_ACCESS_DENIED` |

**NTFS 实证**：只读走 `0xC00000A2`（`0xC7FD6 test [vcb+4],0x2000000` -> `0xC7FFB mov eax,0xC00000A2`），
脏位走 `0xC0000098`（`0xEDDE test [vcb+4],0x800` -> `0xEDFC mov esi,0xC0000098`）。

**为何不合并成一个码**：在只读卷上报“文件坏了”会把排查方向带偏（去查盘/查 chkdsk，而不是查只读状态）。

### 2. `read_only` 只有一个真源、两条出口，不加第三出口

- 真源：`g_rw_writable_open`；
- 出口①：`FileFsAttributeInformation.FileSystemAttributes` 里的 `FILE_READ_ONLY_VOLUME`；
- 出口②：写路径的 `STATUS_MEDIA_WRITE_PROTECTED`；
- **`FSCTL_IS_VOLUME_DIRTY` 里不体现 read_only** —— 那个 FSCTL 只回答“要不要检查”。

### 3. `needs_replay` 不另立“脏”位

OS 只认“这卷要不要检查”一个概念，不认“坏了”与“需重放”的区别。二者合成
`FSCTL_IS_VOLUME_DIRTY` 的一个布尔；新位 OS 不读，等于自造只有我们看得见的字段。

**2026-12-14 补**：合成动作也**不在本层**做 —— 由 40 的 `stfs_meta_volume_status()` 给出
`dirty` / `dirty_verdict` / `dirty_reasons` / `needs_replay` 四个字段（`meta.h` 的宏块），
本层只把 `*v = vs.dirty` 抄出去。`needs_replay` 今天唯一诚实的生产者是挂载选项
`STFS_MOUNT_SKIP_RECOVERY`：调用方明确要求跳过恢复时库答 `UNKNOWN + needs_replay=1`，
下一次**不跳过**的挂载自然回 0（"重放成功后才能清"的库侧表达）。50 的重放是只读的、
不留盘上痕迹，所以库里没有第二种持久形态可判 —— 这一点写在 `ledger.c` 的判定块里。

### 4. VPB 的 `0x20` 位不由我们手改

它是 I/O 管理器的 Raw FS 直写标记，属它不属我们。挂载后手改会让 IO 管理器的判断与事实分叉。

### 5. 文件名 ≠ 内容：判“装的是哪版”只能靠哈希或自证键

现场实证：客机上文件名是 `stfs-2026-12-01-Gates3.sys`，内容哈希却是 ClaimOrphan 版。
**部署后必须**：`sc qc` 看 ImagePath 加 `Get-FileHash` 对产物；或读本件自证键
（例：`DiagBootSeq`、`OwnedDevN`、`DirtyRoRefusedN`、`IsVolDirtyBits`）。

### 6. `.text` 哈希相同 ≠ 行为未变

本文件含依赖 `__LINE__` 的追踪宏：**纯注释改动也会改变 `.text`**（实测 8 行注释让 text16 变化）。
判“行为未变”用门禁全绿或归一化比对；`.text` 相同只能证明“代码一个字节没动”。

### 7. `0xC000014F` 只表示"不是我们的卷"；"我们的卷但坏了"用 `0xC0000102`

| 情形 | 返回码 | 系统行为 |
|---|---|---|
| VBR 签名不是 STFS（magic 不过） | `STATUS_UNRECOGNIZED_VOLUME` 0xC000014F | I/O 管理器继续问下一个 FSD（正确） |
| 是我们的卷，但账本解析失败/损坏 | `STATUS_FILE_CORRUPT_ERROR` 0xC0000102 | 视为坏卷（与 NTFS 对齐），不再去找别的 FSD |

**为什么必须分开**：一个返回码背两个语义，会让"卷损坏"看起来像"没人认领"——排查时无法区分
"库写的东西驱动不认"与"根本不是 STFS"，系统也会去尝试下一个 FSD。

**活的例子（2026-12-01）**：写镜像的工具太旧（ext `struct_size` 240/ver 1，要求 248/ver 3），
`led_parse_ext` 第一项就 `STFS_ERR_CORRUPT`；拆码前驱动回 0xC000014F，用户看到"需要格式化"。

**可分证据**：`StfsWinLedgerFailNt` 的 `why` 码（3/4/5 = 损坏族）+ `LedgerParseRc` +
`MountOem4`（magic 是否就是 STFS）三者一起看，能区分"magic 没过"与"magic 过了但账本不认"。

---

## 已知缺口（不是 bug，是没实现）

### G-1 内存映射：S1 只读（`Parameters\UseSection`，**默认 0**）

**状态（2026-12-15，task-159）**：S1 已落地但**默认关闭**；`UseSection=1` 才挂 `SectionObjectPointer`。
关着时与今天逐字一致（`fo->SectionObjectPointer` 始终 NULL，paging 分支不进入）。

- **S1 做了什么**（设计依据 `docs/CC-MMAP-DESIGN-2026-12-14.md` §6）：
  1. **每 stream 一份 SOP**：SOP 不在每打开一份的 FCB 里，而在按 `(vol_uid, subject)` 去重的
     `STFS_WIN_STREAM` 里；`fo->SectionObjectPointer = &stream->Sop`，FCB 不参与。
  2. **paging 读**：页错误把 `IRP_MJ_READ` 送到 **APC_LEVEL**（MS「page faults cause read/write
     dispatch routines to be called at IRQL APC_LEVEL」），而 40 的读底层 `WinRawIo` /
     `WinFsdSync2` 入口硬要求 **PASSIVE_LEVEL**。故非 PASSIVE 的 paging 读**整张 IRP 排给
     PASSIVE worker**（`IoMarkIrpPending` + `ExQueueWorkItem`，返回 `STATUS_PENDING`），worker
     仍调同一个 `StfsWinRead`/40 读路径；不另建缓存、不绕库。
  3. **尾页**：paging 读超出 EOF 的部分补零并按请求长度返回 `STATUS_SUCCESS`，不把
     `STATUS_END_OF_FILE` 丢给 Mm。
  4. **保活**：每个挂 SOP 的 FO 持一份 stream 引用；最后一个引用释放才释放 SOP。
     `CLEANUP` 遇到活节或 in-flight paging 读时**不摘 handle/槽/打开表账**，整个清理延后到
     `CLOSE`（此时 Mm 已先清 `SectionObjectPointer`）。
  5. **建节与写互斥**：`FastIoDispatch` 只填 `AcquireFileForNtCreateSection` /
     `ReleaseFileForNtCreateSection`，拿 per-stream `ERESOURCE`；写/截断包装拿同一把锁。
  6. **拆除不静默**：`FreeDev` 扫本卷 stream；`ref==0` 且无节的正常释放，剩余计
     `SecLeakN`/`SecLeakWhy` 并把 `STATUS_DEVICE_BUSY` 写进 `SecTeardownRc`（不造 UAF，也不静默漏）。
- **失效边界（S1 的止损点）**：没有 Cc 就没有 `CcPurgeCacheSection`；
  `MmForceSectionClosed`/`MmFlushImageSection` 不能清**活视图**的 data 页。
  所以 S1 **不假装能失效**：映射活着时，`IRP_MJ_WRITE` 与 `FileEndOfFileInformation` 截断
  **如实回 `STATUS_ACCESS_DENIED`**（`SecGateN`），删除只标记、清理延后到映射关闭。
  这是**只读 mmap 的 fail-closed**，不是"写后映射会自己刷新"。真正的写后 purge 属 S2（Cc 只读）。
- **不做**：可写 mmap / 映像执行 / FastIo 读快路 / Cc 写缓存（写缓存提交点归属仍是 task-160 的裁定）。
- **`IRP_MJ_MDL_READ` 不是这条链**：它的 major 值是 `(UCHAR)-15`，物理上进不了
  `MajorFunction[]`（只注册 0..`IRP_MJ_MAXIMUM_FUNCTION`）；它属 FastIo 纯性能。mmap 页错误走的是
  `IRP_MJ_READ` + `IRP_PAGING_IO`，**本版不注册 MDL_READ**。
- **判据/证据**：
  - 本机可跑：`python windows-driver/drvbuild.py --all --no-sign` 绿；
    `python verify/selftest_driver_mmap.py --self-test`（源闸门 + `StfsWinMmapIsPaging` 判定表 + 4 个变异）；
    `python verify/selftest_driver_rw_position.py --self-test`；`windows-driver/test/run_slice_test.py`；
    `python verify/selftest_driver_share.py`。
  - **未测（需 VM）**：`UseSection=1` 后 `certutil -hashfile <stfs 卷上的文件> SHA256`、
    `findstr`、`type`/`copy`、映射活着时删/关/卸载。本机不能起 VM，这里不编造读数。
- **历史**：2026-12-01 的用户症状仍是 `0x800700C1`（当时无 SOP）；当时的判断没错——只设
  `SectionObjectPointer` 而不做 paging/清理/保活，会把"安全的不支持"变成"不安全的部分支持"。
  S1 把 2/3/4/5 一起做了，但用 **fail-closed 写闸**替代了本版拿不到的"活节 purge"。

---

## 已知语义偏差（发布前必读）

### S-1 `free_bytes` 当前**不代表可用空间**

- 现象（2026-12-02 实测，dyn-re）：空卷 / 写 16 MiB / 写 100 MiB / 连写 84 MiB —— **四种情形全都报 97,613,264**，
  该值 ≈ 簇总量（23,878）× 4096 ⇒ 它**是"簇空间总量"，不是"可用空间"**，与已用无关。
- 影响：**Windows 资源管理器 / `Get-Volume` 会直接抄这个数** ⇒ 用户会看到"写了 84 MB 可用空间不变"。
- 根因定位：`40/ledger.c` 只是**转发** `stfs_st_space_query()` 的结果到 `info->free_bytes`；
  ⇒ 数值来源在**包 30 的 `stfs_st_space_query`**，**改名解决不了**，必须改那里的算法（已用应来自包 70 分配器）。
- 处置：**本版如实声明**"该字段当前不代表可用空间"；谁需要可用空间，请用分配器侧的
  `alloc_info`（`used_bytes / allocatable_free_bytes`）。算法修正单独立项，不在本版。
- 附带事实（**不是**数据损坏）：分配器本身是诚实的 —— 第三个 30 MiB 文件只写进 24 MiB 就回 `NO_SPACE`，
  `extents` 与写入字节数一致；重复分配**没有**在实验中出现。

---

## 读数纪律（三层不可靠，2026-12-02 用真实误判换来的）

### ⚠️ `Mounted` 会**回落到 0**，不能当「是否还挂着」的判据（2026-12-02 19:18 实测）

挂载稳定运行 12 分钟后，`Mounted` 键读出了 `0x0`，而同期的 `MountedNow=0x1`、
`MountedFlagSet=0x1`、`D:` 存在=True、`dir D:` rc=0 ⇒ **卷其实一直挂着**。

⇒ **判「是否还挂着」只能用 `MountedNow`，或用 `Test-Path D:` / `dir D:` 直接证；
`Mounted` 只能当「这一次挂载动作有没有发生过」的一次性痕迹看。**
当年差点凭这个键误判成「卷被自动卸载」，进而去查一个根本不存在的卸载路径。

诊断键看似"读到就是证据"，今天连续踩了**三种**不靠可观测性本身能发现的问题：

| # | 机制 | 表现 |
|---|---|---|
| ① | **环覆盖**：`StfsWinDiag` 是 2048 槽有界环（`STFS_WIN_DEEP_SLOTS`，2026-12-28 核对），值由 D39 worker 周期落盘 | 键 absent **不代表没执行**，可能被挤掉/未落盘 |
| ② | **出口无键**：早期只在"预期路径"打点 | 真出口（如 `return 1`）没有键 ⇒ 查遍带键出口全 absent，却不是真相 |
| ③ | **跨重启残留**：键是 last-write-wins，旧值会一直在 | 读到"有值"也可能是**上一轮**的，不是本轮的 |

⇒ **纪律（每次上机测之前）**：
1. **先清空** `HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag` 并 `reg export` 备份；
2. 记下 `DiagBootSeq`（每次装载自增），**读数必须与本次一致**，否则视为残留；
3. **只有"读到了值"才是证据；"读不到"一律记 unknown**；
4. 判断"某分支跑没跑"，用**正向计数器**（只会增加那种），不要用"另一格 absent"；
5. 每个可能失败的出口都要有站点号（`...ExitStage`），否则"早退"无法与"没跑"区分。

### 提交窗口写合并开关（`Parameters\WcWin`，★task-127 判据② 第二半，**R-21 起默认 1**）

**开关**：`HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters\WcWin`（DWORD，默认 **1**；显式设 0 可回退关闭）。
驱动在挂载期解一次（`stfs_win.c` 的 `stfs_st_write_window_set(...)`，与 `ReadDedup`/`ReadDepth`/`IoBatch` 同一读法），
落键 `WcWinOn` 自证「开关真的生效了」。**R-21 起默认 1**：挂载期把 30 层窗口打开；显式设 `Parameters\WcWin=0` 回退后与改前逐字相同（30 里那条路径一条指令都不执行）。

> **R-21 审计更正（docs/RULINGS-ARCHIVE.md:31）与 A/B 结论（b1336，WcWinOn/计数确认窗口生效）**：旧述「WcWin 在共享组模式被旁路」不成立 —— `cg_share` 检查只在旧 `StfsWinWcoalOffer/WrCoalesce`（跨 IRP 合并），`WcWin=1` 在共享组（默认 cached+组 8/5）下仍生效。
>
> **两口径 VM A/B（Wc0→Wc1，耗时 ms；WcWinOn/计数已确认窗口生效）**：
> · 逐笔 durable 档（`N=1/Ms=0/Meta=1/Write=1`）：OV8K 919→884、RAND4K 1388→993、W1M 163→118、W8x1M 1770→849、COPY64 2911→2574。
> · 新默认 cached 档（`N=8/Ms=5/Meta=0/Write=0/CoolingSweep=0`）：OV8K 892→1096（唯一变慢，待 e2e 复测）、RAND4K 1222→1077、W1M 135→125、W8x1M 1436→905、COPY64 2927→2633；`DevWrN` 2854→2229（−22%）。
>
> **裁定**：有稳定收益 ⇒ **保留开关并默认 1**（`Parameters\WcWin=0` 可显式回退）；B（删驱动旋钮）撤回留档（`wip/r21-wcwin-removal`）不采用；保留 30 window API、40 begin/end 调用点、ktbl 成员与 host `--wcwin`。

**它靠什么生效（先证明再相信）**：

```
· 窗口要 staging 才工作 = cluster_scratch_bytes > cluster_size。
· 驱动今天**已经给足**：stfs_win.c 用库算的充分值算它（g_geo_ops->reqmerge_scratch_bytes，
  唯一公式在 30 的 STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE），4 KiB 簇 ⇒ 0x22000 = 139,264；
  并落两格：ScratchBytes（值）与 ScratchStaging（cluster_scratch_bytes > cs ? 1 : 0）。
  ⇒ 0x21000（135,168）是**修这个下界之前的旧值**，不是今天的值（旧值每档少 1 簇 ⇒ 合并静默不生效）。
  判「staging 在不在」请读 ScratchStaging=1，不要背数字。
```

**客机上一轮怎么判「窗口真的在工作」（三组键，缺一组就会把「没生效」读成「没收益」）**：

| 键 | 含义 | 该看到什么 |
| :--- | :--- | :--- |
| `WcWinOn` / `WcBeginCall` / `WcBeginOk` | 开关值 / 提交路径调 begin 次数 / 开窗成功次数 | `WcWinOn=1` 且 `WcBeginOk>0`；`=0` 但 `WcWinOn=1` ⇒ 一次都没走到提交（不是没收益） |
| `WcBuffered` / `WcFlushed` / `WcMergedRuns` | 被缓冲的簇、落成几次设备写、其中合并段（≥2 簇）段数 | `WcBuffered > WcFlushed` ⇒ 合并真的发生；`WcMergedRuns>0` 是直接证据 |
| `WcRejSlot0` / `WcRejPartial` / `WcRejOverlap` / `WcRejDup` / `WcRejFull` | 拒收原因分桶 | `WcRejPartial>0` **正常**（部分簇写要先读回，不参与合并）；`WcRejSlot0>0` ⇒ staging 没给到；`WcRejFull>0` ⇒ 窗口装不下（该加 staging） |

**收益（宿主镜像实测，见 `docs/STATE-2026-12-16.md`）**：1 MiB putpat 设备写 **28 → 15**、4 KiB **19 → 5**；
写字节/读次数/读回 sha 逐字不变；`--wcwin on` 下 `buffered=18 / flushed=5 / merged_runs=4`。
同一负载下 staging 给 139,264（驱动现值）与给 135,168（旧值）读数**相同**（窗口没被填满）。
### 提交组 / 混合执行（`Parameters\CommitGroupN` / `CommitGroupMs`，W1，**R-21 默认 N=8 / Ms=5 / Meta=0 / Write=0**；`CoolingSweep` 保持默认 0（B1 退役））

> **b1305 基线**：主树 `9ac1fa5`（含 lib task-7 目录索引 Phase1 `969fca5`、task-9 R1 map-shard LRU + 40 读入口 retire guard `c111f33`，以及 W1B Step A/B/C/C2 与 task-6）。
>
> **b1306 基线**：主树 `e5685df`（= b1305 基线 + lib task-9 R2 `7aee188`：dbuf 64K→256K、自适应顺序/步长/区域预读 64→128→256K、写后 dbuf patch/store-forwarding、diag pref_128/pref_256/rd_win_fill/rd_win_hit/dbuf_patch/dbuf_patch_hit）。驱动代码与 b1305 相同，仅 lib 差异。
>
> **b1310 基线**：主树 `0bdce08`（= b1309 + lib W2 stage-C + `f4583af` 目录名索引在 tables_load 重载 8 处失效修复）；驱动源码与 b1309 相同。
>
> **b1312 基线**：主树 `ae871db`（= b1311 SetSecurity 二修/MapShardHitN/CgShareOn + lib 16fc6a3 map-shard LRU 64 槽 + p2cache 测试；ctx opaque 2410800）。

**开关**：`HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters\CommitGroupN`（DWORD，默认 **8**）、
`CommitGroupMs`（默认 **5**）、`MetaDurable`（默认 **0**）、`WriteDurable`（默认 **0**）、`CoolingSweep`（默认 **0**，B1 退役兼容开关，见下节）、`WcWin`（默认 **1**，R-21 A/B 后定，见上节；显式设 0 可回退）。挂载时解析一次并记录到本卷（**挂载期不调用 40 config**，避免把 40 组常开/写外元数据被延后）；
在写 IRP/元数据入组时经 ktbl 可选尾成员 `commit_group_config/close/pending` 开窗/收口（老库缺成员 ⇒ `CgSkipN`/退回旧枚举/durable-ack）。
* **N=1（显式回退逐笔/durable-ack）**：逐字旧行为——每个提交点即屏障落盘后才 ack（注册表 `CommitGroupN=1`/`CommitGroupMs=0` 可回退）。
* **N>1（组提交 / retire 宽度；R-21 默认 N=8/Ms=5）**：写 IRP 内 config(N,ms) 开组 → `file_write` → 收口（Ms=0 时每写 IRP 尾 close/config(1,0)；
  共享模式见下，组窗口跨 IRP）。一次写 IRP 内的多笔提交（如 8MiB）按 N 自动关组 + IRP 尾 close 收口。
  **durable 模式（`MetaDurable=1`/`WriteDurable=1`）：close 的组屏障与提交点落盘完成才 ack**（不是 lazy-ack）；崩机语义：已 ack 的写/元数据其提交点均已落盘（组屏障+D/E）。
  **R-21 默认 cached（Meta=0/Write=0）：ack 不等 close，持久点 = Flush/FlushFileBuffers、CLOSE、DISMOUNT、UNMOUNT、SHUTDOWN、不可入组 op、读 quiesce；未闭窗硬掉电丢该窗口（整组回滚，见 Step C/C2）。**
  close 失败整组回滚并按失败返回。40 当前组宽上限 `STFS_META_COMMIT_GROUP_MAX=16`；`CommitGroupMs` 为组时间窗。
  * **`CommitGroupMs=0`（显式回退）**：保持每写 IRP 作用域（同一次 `file_write` 内多提交合组、IRP 尾 close）。
  * **`CommitGroupN>1 && CommitGroupMs>0`（W1B Step A 跨 IRP 共享窗口；R-21 默认 8/5 启用）**：并发写 IRP 加入同一 per-volume 组窗口
    （首个 IRP 开组生成 gen；其他 IRP 登记栈上 waiter 入组）；40 满 N / 不可进组 op 自动关组，或 leader 以 Ms 超时强制关组；
    组关闭成功后统一唤醒全部 waiter（**durable 模式下每个 ack 都在组屏障+D/E 落盘后；cached 模式见 Step C/C2 提前 ack**）；close 失败整组回滚、全部 waiter 同错误。
    **非写库调用（读/查询/元数据）进入前 quiesce 共享窗口（先 close+唤醒 waiter）**，因此读永远看到已退休/回滚后的状态；
    元数据走 Step B 同组窗口（cached 见 Step C）。默认 N=8/Ms=5 启用共享会话；`N=1/Ms=0`（显式回退）cg_share=0 无会话。`WcWin` 默认 1（R-21 两口径 A/B 后定；审计更正：WcWin=1 在共享组下仍生效，`cg_share` 检查只在旧 `StfsWinWcoalOffer/WrCoalesce`；显式设 `Parameters\WcWin=0` 可回退）。
  * **Step B（元数据 durable 进同一共享窗口，b1301）**：共享模式下 create/delete/rename/setattr/truncate/SetSecurity 等
    元数据 IRP 在入口建立**元数据会话**（线程槽表，最多 64 并发），在各自提交点前把会话 waiter 加入**同一个** per-volume 组窗口
    （与并发写 IRP 同一 gen/票号/屏障）；durable 模式下 IRP 完成（`StfsWinComplete` 顶部）先等待本 IRP 所在 gen 的组 close 成功才 ack（cached 见 Step C）；
    close 失败整组回滚、所有 waiter 同错误（IRP 改为错误）；40 在库调用内自行关组（满 N/不可入组）时先观察 `pending()==0`
    收口，下一次 mutation 再入新 gen；读取/查询在首次入窗前仍 quiesce（入窗后同 gen 内的读由本 IRP 的 waiter 承担失败传播，
    40 读入口 retire guard 已落地（lib `c111f33`：读遇 cg_count>0 先 retire、失败上浮；驱动 quiesce 保留为保险）。SHUTDOWN/REMOVE 前统一 `cg_draining=1` + close/drain 唤醒全部 waiter。
  * **Step C（`MetaDurable=0` cached 元数据，R-21 默认开启，需 `CommitGroupN>1 && CommitGroupMs>0`）**：元数据提交入组即返回成功
    （不等组 close/屏障，类似 NTFS 缓存元数据）；waiter 从组链摘除（会话随后释放），组由 N 满 / **Ms 定时器**（每卷 KTIMER→DPC→work item，
    PASSIVE **非阻塞**拿 lib_lock 关组，忙则记 pending 重臂）/ FLUSH / CLOSE / DISMOUNT / SHUTDOWN / 下一个不可入组 op 关窗落盘。**崩溃语义**：掉电丢未闭窗内的
    cached 元数据（整组回滚，掉电后该 create/delete 可能不存在）；已闭窗（含 Ms 到期/Flush/关卷/关机）落盘保留。若 op 执行期间
    40 已自行关组且失败，该 IRP 仍报错；cached 已 ack 后组关闭失败只能记 `CgRollbackN` 并置脏（IRP 已返回，不再改）。读/查询
    进入前仍 quiesce（强制 retire）再服务，绝不读到回滚字节。**默认 `MetaDurable=0`（R-21 cached；注册表置 1 改 durable，等 close 才 ack）**。
  * **Step C2（`WriteDurable=0` cached 写，R-21 默认开启，需 `CommitGroupN>1 && CommitGroupMs>0`）**：写 IRP 的 `file_write` 成功（提交点入组）后
    不等组 close/屏障，摘除栈上 waiter 并提前 ack（`CgWriteCachedN`）；组由 N/Ms 定时器/FLUSH/CLOSE/SHUTDOWN/DISMOUNT/不可入组 op 关窗落盘。
    掉电丢未闭窗的 cached 写（整组回滚）；Flush/关卷/关机保证已 ack 写保留。读/查询 Enter quiesce 强制 retire 后再读。
    若 op 内 40 已自行关组且失败，该 IRP 如实报错。**默认 `WriteDurable=0`（R-21 cached；注册表置 1 改 durable，等 close 才 ack）**。
    snapshot clone / MARK_VOLUME_DIRTY 等非 `StfsWinComplete` 路径仍走 quiesce + 单笔同步 durable（后续可并入）。
  * **task-15 复审修复（P0/P1）**：
    - P0-1/P1-1：ktbl 新增 `commit_group_stat`（05 读 40 内部 `cg_count/cg_seq/cg_closes/cg_rollbacks`）；开窗记 `cg_rb_base`，
      `StfsWinGroupFinishLocked` 在调用方传 OK 时若 rollbacks 增长 ⇒ 以错误收口（Observe(STFS_OK) 不再吞 auto-close 失败）；
      加入新写前若 `cg_active && pending()==0` 先按真实结果收口旧 gen 再开新窗（不复用已回滚 gen）。
    - P0-2/P1-2：定时器拆除 = cancel → `KeFlushQueuedDpcs` → 状态握手等 `cg_worker_active==0`（无固定 2s 超时）→ 才释放 work item/d；
      worker 非阻塞拿 lib_lock（拿不到记 pending）；DPC 遇 worker 忙置 `cg_timer_pending`，worker 退出前重臂当前 gen（不丢关闭）。
    - P1-3：写路径 stream lock 只覆盖 `file_write`：`StfsWinWriteDropStreamLock` 在 file_write 后立即放锁（DriverContext[2] 标记）、
      `StfsWinComplete` 顶部兜底放锁；等组/Observe/Complete 均在锁外（同文件并发写不再被等待串行）。
    - P1-4（默认路径）：SetSecurity `StfsWinCopyValidateSd` 改用内核 `SeCaptureSecurityDescriptor` 安全捕获（Probe/对齐/长度/自相对归一），
      在捕获副本上取规范长度并校验 `(si&0xF) | present` 低 4 位（拷贝全 SD，不按 si 截断 SACL/DACL），再拷 NonPaged tmp 并 `SeRelease`；
      修 b1305/b1306 icacls rc=998 / OWNER-only 0xC0000005（旧手写 ProbeForRead Alignment=4 的 DATATYPE_MISALIGNMENT 被 SEH 映成 AV）。
    - P1-A/P1-B（lib-fix2 复审）：`StfsWinSdMerge` 用 SDK 常量 `SE_DACL_PROTECTED/SE_SACL_PROTECTED/SE_DACL_AUTO_INHERITED/SE_SACL_AUTO_INHERITED`
      按分量从选中源复制（不再 `0x0600` 跨分量 OR），并应用 `PROTECTED_DACL/SACL`、`UNPROTECTED_DACL/SACL` 高位（单独 SI 也生效）；
      `attr_blob_get` 仅 `NOT_FOUND/NOT_SUPPORTED` 当无旧 SD，其余错误/旧 blob 损坏/合并或 RtlValid 失败一律 fail-closed（`SecSetStage=7/8`），
      绝不回退写仅请求分量的新 SD（避免再抹 DACL/SACL）。
    - P1-5：组关闭失败（含 cached 提前 ack 后）：置 `d->io_dirty`、递增 `trunc_epoch`、调 `volume_attr_mark(NEEDS_REPLAY|DIRTY_FROM_CRASH)`
      并记 `CgRollbackDirtyN`（已返回的 cached IRP 不改，但盘上/后续读不当干净）。
    - P1-6：Unload 拆卷前先 `StfsWinGroupDrainLocked`（不必等 Ms 超时）；同步 dispatch 等待仍不可取消（无 cancel routine，最长 Ms/5s），
      已写入文档；SHUTDOWN/DISMOUNT/REMOVE 同 drain。
  * **Ms 选值**：并发 IRP 在 lib_lock 上排队，Ms=1ms 时后续线程常赶不上组就被 leader 强关（实测 N=8/Ms=1 并发写 CgTimeouts 29、
    FlushCount 近 1/写）。durable 模式建议 Ms ≥ 5–20ms（延迟换摊薄）；cached（R-21 默认 MetaDurable/WriteDurable=0 + Ms=5）ack 不等 close，可用更大 Ms。
* **诊断键**：`CgN`/`CgMs`/`CgOn`/`CgRc`（本卷配置与结果）、`CgCloses`/`CgAutoCloses`（W1 legacy 计数）、
  `CgSkipN`（老库缺成员）、`CgShareOn`（跨 IRP 共享开关）、`CgOpens`（共享窗口开组次数）、`CgTimeouts`（leader/waiter 超时强关次数）、
  `CgRollbackN`（共享组 close 失败/回滚次数）、`CgShareSkipN`（共享 config 失败退化次数）、
  `MetaDurable`（本卷模式，1=durable / 0=cached）、`MetaSessN`（已建元数据会话数）、`MetaJoins`（元数据入窗次数）、`MetaSessFullN`（槽满退化次数）、
  `CgCachedAckN`（cached 元数据提前 ack 次数）、`CgTimerCloses`（Ms 定时器关组次数）、`WriteDurable`（1=durable/0=cached 写）、
  `CgWriteCachedN`（cached 写提前 ack 次数）、`CgRollbackDirtyN`（组失败置脏/属性标记次数）、`QuiesceFailN`（quiesce 关组失败）、
  `DirLkIdxN`/`DirLkMissN`/`DirLkErrN`/`DirLkErrRc`/`DirLkFallN`（按名直查索引：命中/缺名/错误/退化旧枚举）。
  `Pref128N`/`Pref256N`（R2 自适应读窗 128K/256K 填窗次数）、`DbufPatchN`/`DbufPatchHitN`（R2 写后 dbuf patch 次数/命中次数；对应 40 `stfs_meta_dbg_pref_128/_pref_256/_dbuf_patch/_dbuf_patch_hit`）。
  `MapShardHitN`（map-shard LRU 命中次数，对应 40 `stfs_meta_dbg_mapshard_hit`；与 `MapShardRdN` 配对看 LRU 命中率）。`TxnCommits` 不变；
  **主体表行容量（P0 行复用/扩容）**：`RowsN`/`RowsCapN`/`RowsDeadN`/`RowFullN`（40 `stfs_meta_dbg_subject_rows/_rows_cap/_rows_dead/_row_full`：
  当前行数/容量/可复用 DEAD 行/满拒次数）、`SubjRowsCap`（= 40 行容量）、`SubjRowBytes`（驱动当前存活的主体表行内存总字节，
  卸载后应回落）、`SubjRowLiveN`（存活缓冲块数）、`SubjRowFallbackN`（行内存分配全失败退回 stage 槽 3931 行的次数）、
  `SubjRowTierB`/`SubjRowThisB`/`SubjRowGrowN`/`SubjRowShrinkN`（分级目标/本次字节/大表重试放大次数/分配失败逐级减半次数）。
  行内存来源：`stfs_volume_meta_mem_t` 尾部加性字段 `subject_row/subject_row_bytes`（旧 struct_size 不读），05 在 40 open 前
  拷到 `mctx->subject_row_memory/bytes`；驱动按卷容量分级分配（≤1GiB→16MiB、≤8GiB→32MiB、<64GiB→64MiB、≥64GiB→128MiB；
  G:1G→16M、H:3G→32M、F:64G→128M），大表卷 open 返回 `STFS_ERR_BUFFER_TOO_SMALL` 时逐级放大重试到 256MiB；
  分配失败逐级减半，全失败回退 stage 槽（不阻挡挂载，`SubjRowFallbackN` 计数）。与 stage/obj_scratch 同生命周期（FreeDev 释放并扣减存活字节）。
  生命周期口径（与 stage/obj/io/cache/refcount 缓冲一致）：`FSCTL_DISMOUNT_VOLUME` / `STFS_CTL_RELEASE_VOLUME` 只清 VPB_MOUNTED、挂载指针与访问状态（`STFS_VOL_UNKNOWN`），**不 FreeDev、不释放**任何 per-volume meta 缓冲（opened/库句柄归 `volume_open/close`，dismount 后设备对象仍存活）；实际释放在设备 remove / 驱动卸载（或挂载构造失败）的 FreeDev；dismount 后读 `SubjRowBytes/LiveN` 不回落属预期，重启/Unload 后归零；再次挂载时 `StfsWinSubjRowAlloc` 入口先释放旧块并扣字节再分配。
  8MiB 写 N=8 的 FlushCount 期望 12→~2（第8笔自动 close + IRP 尾 close）；DevWrN 基本不变。

### 两段式 file_write（`Parameters\WritePrep` / `PrepDepth` / `PrepMaxBytes` / `PrepMinBytes`，W1B Step D1c，**H-268 起默认开**）

**开关（装载期 `StfsWinMountCfgPrewarm` 一次预热进缓存，挂载/重开只读快照；改注册表需重载驱动才生效，与 CommitGroupN/Ms 同规）**：`WritePrep` 默认 **1**（H-268 翻默认；显式 0 回退旧同步路径逐字不变）；
`PrepDepth` 默认 **8**（夹 1..32，卷级在途 prepare 上限）；`PrepMaxBytes` 默认 **1 MiB**（夹 4 KiB..16 MiB，
再被 ktbl `file_write_prep_info().max_write_len` 夹取）；`PrepMinBytes` 默认 **16384**（H-266；夹 0..PrepMaxBytes，
**小于它的写直接走旧同步路径**，0=不限；4K 随机覆盖在 prep 下多 20% 设备读且无批写收益，小文件首写本会 NOT_SUPPORTED）。
启用还需 ktbl 六成员齐（`file_write_prep_bytes/`
`prepare_begin/prepare_data/commit/abort/prep_info`）、caps 含 overwrite+append+partial-tail、token 可用；
否则每次写回退旧路径并记 `PrepFallbackN`（老库/不支持/深度满/组边界/BUSY）。稀疏句柄、超 PrepMaxBytes 的写也回退。

**流程**：`StfsWinWriteCore` 持 `lib_lock` + stream lock → `file_write_prepare_begin`（短锁；留簇+分配票号）→
释放 `lib_lock`（**stream lock 仍持有**，同文件串行）→ `file_write_prepare_data` 锁外写预留簇（**H-262/H-266**：40 侧 append 与
覆盖写的连续满块按 128KiB 批写，用 token 尾部 128KiB staging；token_bytes 实测 **175480 B**（token 结构 44,408 B，含 task-269 内容捷径 note 快照 32KiB + 128KiB staging）≤262144；PrepDepth=8 在途峰值 8×175,480 = 1,403,840 B ≈1.34 MiB/卷；尾块重建/跨边界块仍逐块）→ 锁外等 head
（上限 `max(CommitGroupMs,0)+5s`；**H-45/H-261**：良性元数据（新建文件/目录、新对象 SD、非截断 open、非尺寸属性/SD）
走 `StfsWinMetaSessionJoinNoDrainLocked`，不 drain 在途 prep；破坏性元数据（truncate/delete/rename/size/Flush/回滚删除）
走 `StfsWinMetaSessionJoinLocked` → `PrepDrainLocked` 先 graceful（draining 拒新 prep，已 active 自然 commit），
grace=`min(2s, max(cg_ms,0)+1000ms)`，到点置 `prep_abort_now` 唤醒 head 等待；卷 live 且 IRP 未取消时 head 等待被
`prep_abort_now` 打断或 head 超时 ⇒ owner abort token+移除票号后 **return FALSE 回退旧同步 `file_write`**，不再把
`STFS_ERR_BUSY/TIMEOUT`（Win32 `ERROR_BUSY`）透给用户；取消 / 卷 non-live（卸载/PNP）仍 abort 后返回
`STFS_ERR_BUSY`/`STFS_ERR_TIMEOUT` 且不写盘；**H-262**：head 等待循环改 clear-before-check——先 `KeClearEvent` 再查
`prep_abort_now/live/cancel/head_ticket`，消除“查 head 之后、ClearEvent 之前 head 变化被清掉信号”的丢唤醒（旧顺序
每个丢唤醒白睡 100ms；HeadWaitN=122/204 的来源））→
再取 `lib_lock`、`file_write_commit`（同波 commit 进共享组窗口，与旧写同 gen/收口；`WriteDurable=0` 摘 waiter 提前 ack，
`WriteDurable=1` 等组 close）→ commit 结果确定/回退完成后才放 stream lock（**H-45 P2**：commit `BUSY`（D5 快照冲突）⇒
abort 预留簇后在**仍持 stream lock** 的情况下回退旧同步 `file_write`；其它错误按 commit 语义已释放/ABORTED。

**drain**：`StfsWinMetaSessionJoinLocked`（仅破坏性元数据：truncate/delete/rename/size/Flush/回滚删除）、
`FreeDev` 与卸载/REMOVE/STOP 拆除点先调 `StfsWinPrepDrainLocked`：置 `prep_draining=1` 拒绝新 prep（`PrepEligible` 拒绝），
让已 active 的 prep 自然走完 prepare_data→head→commit→active--；等待在 `lib_lock` 外（临时释放）最多
grace=`min(2s, max(cg_ms,0)+1000ms)`，到点仍未归零才置 `prep_abort_now=1` 唤醒 head 等待走 H-45 fallback；
总上界 10s（超时记 `PrepDrainTimeoutN` 后继续原操作）。drain 完后清 `prep_draining`/`prep_abort_now`；
**不释放别的线程的 token**（prepare_data 可在飞）。良性元数据（新建文件/目录 `StfsWinCreateLeafEx`、新对象
`attr_sd_assign`、已有文件非截断 open、目录 v2 时间戳/FileBasic 非尺寸属性/SD）走 `StfsWinMetaSessionJoinNoDrainLocked`：
不改已有文件 fh/size/map/slot 身份（40 commit D5 只校验本文件 mount_seq/slot gen/subject/parent/fh/at.size/file_id，
`file.c:14892-14925`），不释放旧簇；若真有同文件冲突由 D5 返回 BUSY 再走 H-45 fallback。

**诊断键**（仅内存态 `StfsWinDiag`；`WritePrep=0` 时全部恒 0）：`PrepOn`、`PrepBeginN`/`PrepReadyN`/`PrepCommitN`、
`PrepDataFailN`/`PrepCommitFailN`/`PrepConflictN`、`PrepAbortN`/`PrepAbortFreeFailN`、`PrepFallbackN`/`PrepDepthFullN`、
`PrepActive`/`PrepMaxActive`、`PrepLockHoldNs`、`PrepDataBytes`/`PrepDataOps`、`PrepHeadWaitN`、
`PrepAbortDrainN`、`PrepDrainTimeoutN`。
**诚实边界**：`PrepAbortFreeFailN` 目前恒 0（40 abort 为 void，释放失败只进 40 `stats.orphan_clusters`，驱动不读 40 ctx）；
head 超时只 abort 自己并重算 head（不并发强制释放前票 token，避免 prepare_data 在飞时 UAF）；卷 live 未取消的 drain/超时
回退旧同步写（幂等，token 已 abort、预留簇归 40 abort 归还）；`write_durable=0` 的 cached
ack 掉电丢未闭窗口语义与旧写相同（见上节）。判据：`drv_build_gate`（HOT-STACK PASS）、`selftest_driver_group.py`（ROB 模型
+静态锚点）、`selftest_driver_diag.py`（diag-keys 重生成 names=2096）、`windows-driver/test/run_prep_test.py`
（H-45/H-261：drain graceful/grace 超时 fallback、无 drain 选路、取消/!VolLive 错误、commit BUSY stream-lock 顺序、
调用点审计；H-262 clear-before-check 丢唤醒；H-266 小写门限与组 pending 预检（两者都在分配 token 前回退，不浪费 175,480 B token（约 171.4KiB））；
52 checks，变异自证 9/9）。H-261 设计/安全论证/调用点表见 `docs/H261-WRITEPREP-NODRAIN-GRACE-2026-01-01.md`；
H-262 见 `docs/H262-WRITEPREP-BATCH-2026-01-01.md`；H-266 就绪审查见 `docs/H266-WRITEPREP-DEFAULT-READINESS-2027-01-01.md`。

### O2 操作码统一（task-31，R-10；驱动 FSCTL 与 05 opcode 同一实现两入口）

驱动侧 15 个 O2 opcode（VOLUME_OPEN/CLOSE/IDENTIFY、FILE_OPEN/READ/WRITE/GET_ATTR/LOCK/UNLOCK、DIR_ENUM/CREATE/REMOVE、CHECKPOINT、FS_CHECK、ALLOC_WALK）已全部从 `d->api->*` 直调切到 `StfsWinEaCall/StfsWinEaCallEx → stfs_ea_dispatch(opcode)`，与 05 的 74 行派发表**同一个落点函数**（一个实现两个入口）；`ea_op_wired` 为 8 个无法由 req 信封直接承载实参的 opcode 增加 sidecar（见 `fs-api-design/stfs_ea_o2.h`），其余 7 个用 req 的 volume/object/in/out 直通；旧 NULL/坏 struct_size 请求保持 `STFS_ERR_NOT_READY`。既有 5 个 opcode（VOLUME_FORMAT/FILE_SET_ATTR/FILE_TRUNCATE/DIR_RENAME/SNAPSHOT_CLONE）路径不变。**边界（本轮不纳入）**：O3_DIRECT / O3_ENVELOPE 行与 `dir_create_ex`/`dir_remove_subject` 等非 O2 行仍保留驱动直调，后续另立；三值 `stfs_ea_op_t` 已在 task-61 退役（当前树无该类型，无需再标 legacy）。
### 按名查找直连 40 名字索引（task-6）

`StfsWinLookupRaw` 以前用 `dir_enum` 逐块翻页（400 条目目录 ≈ 100 块/次）；现优先调用 ktbl 可选成员
`dir_lookup_name(volume, parent, name, stfs_dir_entry_t *out)`（05 适配器 → `stfs_meta_dir_parent_subject` +
`stfs_meta_dir_find_entry_loaded` + 属性槽读取）：命中 1 块、ABSENT 0 块；返回 **STFS_ERR_NOT_FOUND** 直接上浮，
错误原样上浮；成员为 NULL（老库）或返回 NOT_SUPPORTED 时退回旧全链枚举（fallback 保留）。按名折叠/大小写/尾斜杠
语义由 40 同一查名实现保证；名字借用 40 obj_scratch，驱动立即拷值不保存指针。诊断键 `DirLkIdxN/DirLkMissN/DirLkErrN/
DirLkErrRc/DirLkFallN`（旧库连枚举时 FallN 增）。

**门禁 / 实测口径（2026-12-31）**
- **客机探针** `verify/task6_dir400_probe.ps1`（CreateFileW 直调，UTF-8 BOM）：
  `pwsh -NoProfile -ExecutionPolicy Bypass -File verify/task6_dir400_probe.ps1 -Root H:\`
  （可选 `-Sizes 400,1000`、`-Out C:\stfs\task6_probe.txt`、`-KeepDir`）。N=400 为默认严格门：
  100 次 open 已有 / 100 次 open 不存在 / CREATE_NEW + 重开；阈值 mean/median ≤100ms、create1 ≤1000ms、
  `DirLkIdxN` 与 `DirLkMissN` 正增长、`DirLkFallN/DirLkErrN` 增量 0、`SynIrpN` 每 op 有界（existing ≤15 / missing ≤4）。
  退出码 0=PASS、1=门禁 FAIL、2=环境/卷/夹具错、3=参数错。
  **N=1000 说明**：task-8 Phase2a 已把 40 名字索引 `STFS_META_DIR_IDX_ROWS` 512→4096（16 B 行、4 槽）；
  1000 条目走索引、不再回退全链扫描。探针 `-Sizes 400,1000` 仍把 N=1000 作为 `TASK8_SCOPE=1`/`TASK8_NOTE`
  性能观测记录（不作 task-6 门禁失败项；create 约 4–5 分钟，b1344 基线见下）。
- **构建件要求（必须先看）**：本门禁**必须在 diag 件上跑**（`--define STFS_WIN_TEST_DIAG_ON`）；
  prod 产品件 `StfsWinDiagOn()==0` ⇒ `StfsWinDiag` 早退，`DirLkIdxN/MissN/FallN/ErrN/SynIrpN` 不更新
  （读到陈旧/初值），严格门判 `TASK6-VERDICT=FAIL` **属预期，不是 task-6 回归**。diag 件上
  `n==1` 或每 64 次落一次键，100 次 open/miss 后等 `DiagWaitMs=1500` 快照可见增长。
- **b1344 prod 实跑记录**（e2e，`up/task6_probe_b1344p.txt`）：SHA 5ABD6414…7C40 / proof b1344-461559a234a0aea0；
  N=400 CREATE 12007.96ms（30.02ms/个）ok 400/400、OPEN_EXIST 100 次 204.51ms（mean 1.65 / median 1.50 / p95 2.97ms）
  100/100、OPEN_MISS 100 次 37.67ms（mean 0.37 / median 0.30 / p95 0.51ms）100/100、CREATE_NEW 55.41ms err=0、
  REOPEN 1.14ms；延迟与 perf_base 同量级（3.10/0.72ms/op、create1 50ms）。因 prod 计数静态，两条
  `DirLkIdxN/MissN` delta=0 ⇒ `GATE_FAIL` + `TASK6-VERDICT=FAIL`（符合 prod 预期）；**b1346 diag 正式 PASS**（e2e `up/184_task6_probe_b1346d.txt`，SHA 8BA8F285…7F49 / proof b1346-e85892197f9b7673）：TASK6-VERDICT=PASS / GATE400 PASS / RC=0；OPEN_EXIST dDirLkIdxN=+192、dSynIrpN=+602、mean 19.69ms（median 19.90 / p95 25.70）；OPEN_MISS dDirLkMissN=+64、dSynIrpN=+100、mean 15.90ms（median 16.63 / p95 21.26）；CREATE_NEW 86.30ms；FallN=ErrN=0。diag 插桩开销大（N=400 create 61.78ms/个），真实性能以 prod 为准（b1346 prod N=400 open 2.68ms / miss 0.62ms / create 32.19ms/个）。
- **b1344 prod 基线**（e2e `184_perf_base_b1344p.txt`，`F:\Workspace\_arena\aone\m\LAST-BIGFILE\up\`，由
  `serve/perf_base.ps1` 的 FileStream 口径采集）：N=400 open 已有 310ms/100 次=**3.1ms/op**、open 不存在 72ms/100=**0.72ms/op**、
  create1 **50ms**、建 400 个共 14221ms（35.55ms/个）；N=20/100 的 open 已有 3.19/3.66ms/op。同轮 N=1000：
  open 已有 **158.26ms/op**、open 不存在 **78.12ms/op**、create1 **478ms**、建 1000 个 258.02ms/个（b1344 基线退化；task-8 Phase2a/2b 已修索引与主体表扫描，见 40/docs/DIR-PERF-PHASE2 与 SUBJ-INDEX-PHASE2B）。
- **历史 diag 探针（非同轮）**：b1305 `184_probe_dir400.txt` OPEN_EXIST20 1047.9ms（≈52ms/op）、OPEN_MISS20 1050.7ms
  （≈52ms/op）、CREATE400 41.9s；b1309 `d400_b1309.txt` OPEN_EXIST20 各项 20–40ms（≈30ms/op）、OPEN_MISS20≈17ms/op、
  删除≈70–80ms/个。旧 README 写的「400 条目录逐条删除从 437–562ms 降到数十 ms 级」是**历史审计/旧预期口径**，
  未找到同轮原始日志，**不是本机同轮实测**；删除路径还依赖 lib-fix 的删路径 subject 索引/目录布局修复，本轮未重测。
- **宿主 A/B（40 单测 `test_dir_lookup_400`）**：400 条（399 ASCII + `Ärger.txt`）；index on 4 次命中各 1 块
  （共 4）、缺名 0 块；index off 同一查名（f200）扫 51 块、缺名扫 101 块；结果字段逐项一致，`40 build.py` 全量绿。
  05 单测同轮覆盖 `dir_lookup_name` wrapper：目录/文件/Unicode 折叠名命中、subject/attrs/字段、NOT_FOUND、
  struct_size 闸门、NULL、文件句柄当父目录、已关闭槽句柄 `INVALID_HANDLE`。

### 诊断直写批量开关（`Parameters\DiagBatch`，③a-no.4）

`StfsWinDiagFlushKey`（"写后立即 ZwFlushKey"那条直写路径）原来**一个值 = 一次 ZwOpenKey + 一次 ZwFlushKey**。
一次挂载要打十几步 mark（4 值/步）、一次 `DiagDump` 落 62 个值、一次 CREATE 成功落 6 个值、一次 WRITE 入口落 2 个值
—— 同一段代码里反复打开同一个键、反复刷新同一个 hive。

| 开关 | 行为 | 用在什么时候 |
|---|---|---|
| `DiagBatch=0`（**默认**） | 逐值开键 + 逐值 flush，与改造前**逐字等价** | 出货 / 回归 / 判据取样都用它 |
| `DiagBatch=1` | 窗口内共用一个写句柄，窗口末尾 flush 一次 | 只在需要压低诊断开销时（键路径/值名/值类型/记账顺序都不变） |

读数（由 D39 worker 周期落键；每 64 次直写刷新一次）：`DiagBatchOn`（0/1）、`DiagOpenN`（直写路径 ZwOpenKey 次数）、
`DiagFlushN`（ZwFlushKey 次数）、`DiagOpenFailN`（开键失败次数，失败不静默）。

同源实测（真实函数体切片 + Zw 计数桩；改前 = HEAD，改后 = 本版）——**open/flush 次数**：
挂载 12 步 mark 48/48 → **12/12**；一次 `DiagDump` 62/62 → **1/1**；一次 READ 布防命中 11/11 → **1/1**；
一次 WRITE 入口 2/2 → **1/1**；一次 CREATE 成功尾 6/6 → **1/1**。`DiagBatch=0` 时五项读数与改前**逐项相同**。

### 冷却归还开关（`Parameters\ReleaseCooled`，WP2.1/B1）— **2026-12-21 起默认 1，走 B1 soft 池；旧 cooling 钉住路径已退役**

**现状（R-21 口径）**：`ReleaseCooled` 默认 **1**（读不到也保持 1）。`WinAllocReleaseCooled` 把删除文件簇记入驱动内存 soft 池（`soft_clusters`；128 条表，满了当场直落 normal）；`space_used`/FileFsSize 把 soft 计回 free；分配先 normal、`NO_FREE` 时从 soft 归还 70 再重试；期满（默认 7 天，诊断 `RecycleGraceSeconds` 可压秒）由维护/recycle worker `WinSoftSweepOnce` 归 normal；重启后 40 行已 DEAD 自动并入 normal（零泄漏）。
`ReleaseCooled=0` 时驱动不填 `hf.release_cooled` ⇒ 40 走 `free_clusters` **直落**（旧行为）。**`CoolingSweep` 默认保持 0（已退役兼容开关）**：B1 起 `WinAllocReleaseCooled` 首行就走 soft 池并提前返回，下面的 `WinCoolingPin` 生产路径永不执行；置 1 只让 D39 每 100ms 排 `blk_cooling_sweep` 空扫（无到期表项、无收益），**不宣称生效**；保留代码/键仅作历史对照（清理另卡，不在 R-21 夹带）。

**读数（内存态 `StfsWinDiag`，由 D39 worker 周期落键）**：

| 键 | 含义 | 判据 |
|---|---|---|
| `ReleaseCooledValue` | 本次启动读到的开关值（0/1） | 与注册表一致；读不到也保持 1 |
| `CooledInN` | 进 soft 池（`WinAllocReleaseCooled` 记）的簇数 | 开关=0 ⇒ 恒 0 |
| `CooledOffN` | 开关=0 时仍**直落**的簇数（`WinAllocFree` 记账） | 默认开关=1 ⇒ 不再增长 |
| `SoftAddClu` / `SoftAddN` / `SoftNowAdd` / `SoftDropN` | 入池簇数 / 入池次数 / 当前软池簇数 / 表满直落次数 | 持续 `SoftDropN` ⇒ 表满（128 条）退化为直落，不是数据错误 |

**闸门政策（本版没有配置入口）**：05 在装载时把 `cooling_gate` 填成保守值
`idle_threshold_ms = 5000`、`usage_threshold_permille = 900`、`require_both = 1`
（两个阈值都非 0 —— 0 在 70 的闸门里是"没给阈值"⇒ `BADARG`，不是"冷却期 0"）。

**为什么比较不在驱动里**：闸门只有一处实现（70 的 `stfs_cooling_gate_eval()`），而驱动不许直连
包根符号（`abi_baseline.py --expect-max 1`）⇒ "谁来做比较"只能是同时认识 40 与 70 的 05 装配层。
驱动只负责"执行 + 记账"（`WinAllocReleaseCooled`），不复制第二份比较。

### 到期驱动器开关（`Parameters\CoolingSweep` / `CoolingIdleMs` / `CoolingScanMax`，WP2.2）— **B1 起退役兼容开关：默认保持 0；置 1 仅空扫无收益，不宣称生效**

**改前哪里不对**：WP2.1 只把「没冷透」的簇**钉住**（`CooledInN` 只记数），而**没有任何东西把钉住的簇
变回 FREE** —— 没有线程、没有扫描器、没有到期时刻。于是「延迟释放」在生产上等于**永久泄漏**；
直落旁路（`object_free` → `free_clusters`）之所以还在，就是因为缺这一环。本节补的就是这一环。

> **2026-12-21 B1 / R-21 口径**：B1 soft 宽限上线后，`WinAllocReleaseCooled` 一律走 soft 池并提前返回，`WinCoolingPin`/到期释放的生产路径**不再执行**（旧 cooling 钉住路径退役）。`CoolingSweep` 默认保持 **0**；置 **1** 只会让 D39 每 100ms 排 `blk_cooling_sweep` 空扫（无表项、无收益，只扰动）。下表/矩阵是退役路径的历史说明，**不宣称 CoolingSweep=1 生效**；清理 worker/键另行开卡，不在 R-21 夹带。

| 开关 | 默认 | 行为 |
|---|---|---|
| `CoolingSweep` | **0** | **已退役兼容开关**：B1 起 `WinAllocReleaseCooled` 直接进 soft 池返回，`WinCoolingPin` 永不执行；置 1 只让 D39 每 100 ms 排一次 `blk_cooling_sweep` 空扫（无收益、无到期簇可放），不宣称生效。0 = 不跑（默认） |
| `CoolingIdleMs` | **5000** | 仅退役路径/历史对照。冷却期（毫秒）。旧契约**必须与 05 的 `EA_COOL_IDLE_MS_DEFAULT` 同值**：05 用它判「没冷透」（钉住），驱动用同一时长判「到期」（放回）。0/读不到 ⇒ 保持默认；上限夹 600000 |
| `CoolingScanMax` | **128** | 仅退役路径/历史参数。单轮最多检查几条待释放记录（预算）。128 是推的：表上限 1024 ⇒ 1/8 表；单轮临界区只有内存操作 ⇒ 微秒级；最坏 8 轮清空 ⇒ 100 ms 周期下 0.8 s，远小于 5000 ms 冷却期。判据②扫 knee 时扫它 |

**现行组合（B1 后）**：

| `ReleaseCooled` | `CoolingSweep` | 语义 | 用在什么时候 |
|---|---|---|---|
| 1 | 0 | **默认**：删除簇进 B1 soft 池（明面 free 立即回升，7 天期满归 normal）；旧 cooling 钉住路径不执行 | 出货 / 回归 / R-21 默认 |
| 0 | 0 | **显式回退旧路**：40 直落 `free_clusters`，与改前逐字相同 | 回归对照 |
| 1 | 1 | 行为同 1/0（`WinCoolingPin` 不执行），仅多 D39 每 100ms 空扫 `blk_cooling_sweep` —— **无收益**，不推荐 | 仅历史对照，不宣称生效 |
| 0 | 1 | 空扫（无名单进来）—— 无收益 | 负对照 |

> 历史 WP2.2 割接矩阵（`ReleaseCooled=1+CoolingSweep=1` 钉住→到期释放闭环）已被 **B1 soft 池**取代；下文 `Sweep*` 键仅退役路径/历史对照用，默认 B1 配置下恒为 0（别拿它当 soft 池读数；soft 池看 `Soft*` 键）。

**读数（内存态 `StfsWinDiag`，由 D39 worker 周期落键；以下 `Sweep*`/`Cooling*` 键仅退役 cooling 路径/历史对照用，B1 默认配置下恒为 0，不是 soft 池读数；soft 池看 `Soft*` 键）**：

| 键 | 含义 | 什么值算异常 |
|---|---|---|
| `CoolingSweepValue` / `CoolingIdleMs` / `CoolingScanMax` | 读到的三个参数（退役兼容/历史对照） | 与注册表/05 阈值不一致 |
| `SweepRuns` | 跑了几轮 | 开关=1 而不涨 ⇒ worker 没排上 |
| `SweepScanned` | 检查过几条待释放记录 | 远大于 `SweepFreedI` ⇒ 有积压 |
| `SweepFreed` | 真回 FREE 的**簇数** | 与 `CooledInN` 的差持续扩大 ⇒ 泄漏 |
| `SweepFreedI` | 真回 FREE 的**区间数** | 与 `SweepFreed` 的比值 = 批化程度 |
| `SweepDeferN` | 因 trim 未完成/超时推迟几条 | >0 ⇒ trim 条件没满足（本版没有 trim 下发者，应恒 0） |
| `SweepOldestMs` | 最老仍钉住那条的空置多久 | 持续 > `CoolingIdleMs` 的 2~3 倍 ⇒ 到期却没被放 |
| `SweepPinnedN` / `SweepPinnedClusters` | 还钉着几条 / 几簇（快照） | **后者就是「泄漏了多少空间」** |
| `SweepPinFullN` | 记不下而退回直落的次数 | **长期非 0 ⇒ 表太小**（调 entries 或改策略），不是「无事发生」 |
| `SweepDroppedN` | 因 `NOT_HELD` 移出表的条数 | 非 0 ⇒ 有区间不属本会话（重建过/被别的通道放掉） |
| `SweepSinkFailN` | 释放动作失败的条数 | 非 0 ⇒ **在降级运行**（簇没放掉） |
| `CoolingBusyN` | 卷级锁忙、本轮跳过 | 持续涨 ⇒ sweeper 被写负载饿死（冷却退化为直落） |
| `CoolingBadRcN` | sweep 返回非 OK 的次数 | 非 0 ⇒ arena/参数坏了 |
| `CooledPinFallbackN` | 记不下 ⇒ 当场直落的次数 | 与 `SweepPinFullN` 同源；这一个是「驱动真的退回了」的证据 |
| `CoolingArenaReady` / `CoolingArenaFailN` | 到期表是否就绪 / 分配失败次数 | Ready=0 ⇒ 全走直落 |

**失败铁律（退役 cooling 路径历史判词；B1 下不执行）**：设备不支持 trim（`DcapTrimOn=0`）⇒ trim 条件**视为满足**；
trim 返回 `NOT_SUPPORTED` ⇒ **永久关闭**（`g_cooling_trim_off`，不再重试）；trim 超时 ⇒ **不把簇翻回 FREE**
（宁可泄漏也不放脏簇）；sweeper 内部任何失败 ⇒ **本轮放弃、只记账**，不回滚、不阻塞、不改任何返回码。

**为什么表满不是泄漏**：`pin` 表满 ⇒ 70 返回 `NO_SCRATCH` 并计 `pin_full`，驱动**当场走直落归还**
（与 `cooled==1` 同一条路）⇒ 最坏退回改前行为。**降级到旧行为，而不是失败或泄漏。**

**为什么到期表在包 70**：70 是「某簇是否空闲」的唯一权威，且到期释放走的就是它**既有的**
`stfs_blk_alloc_release()`（不新增簇状态码、不新开释放路径）；而**时间**是宿主概念 ⇒ 70 只把 `now_ms`
当入参（与闸门吃 `idle_ms` 同规）。驱动提供三样：一块 arena、一个单调时钟、一把卷级锁。
**锁**：sweeper 用 `lib_lock`（所有库调用本来就在它下面）**非阻塞**取 —— 写路径持锁时 sweeper 直接放弃本轮，
永远不会让写路径等 sweeper；`stfs_blk_code_set/get` 是裸内存读写，没有这把锁就会坏码表（本层不假设单线程）。

**为什么驱动要经内核表**：`abi_baseline.py --expect-max 0` 禁止驱动直连包根符号 ⇒ 包 70 的到期表入口
以 v1.26.0 的 5 个成员进 `stfs_kernel_v1_t`（328 → 368 B，39 → 44 成员）。

### TRIM 退还（task-100，`IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES` + `DeviceDsmAction_Trim`）

**链路**（单一落点，无旁路）：
```
40 cow.c: stfs_meta_object_free() —— host.free_clusters() 返回 OK 之后
  → 30 stfs_st_deallocate_clusters()   （簇→LBA 换算只在这里；host.struct_size 门，旧宿主降级）
  → 驱动 host.deallocate = WinDeallocate()（pending 队列 + 攒批）
  → 总 pending ≥ 2048 扇区（1 MiB）时 WinTrimDrain() 同步发一条 DSM 并等完成
```
· **不在冷却面发**：`stfs_meta_object_release_deleted` 的 `release_cooled` 分支不调用 deallocate（`verify/selftest_driver_trim.py` 静态闸门查它）。
· **门**：`DcapTrimOn == 0`（TrimEnabled==FALSE / 未探测）⇒ `WinDeallocate` 直接 `STFS_ERR_NOT_SUPPORTED`、零 IOCTL；
  DSM 返回 `STATUS_NOT_SUPPORTED` / `STATUS_INVALID_PARAMETER` / `STATUS_INVALID_DEVICE_REQUEST` ⇒ `TrimOff=1` **永久关闭**（不再重试）；
  回调返回码从不进入写路径（40 忽略返回值，写路径也不依赖它）。
· **顺序不变量**（TRIM 与后续写同一 LBA 无顺序保证）：pending 里的范围若被**写**命中，`WinWrite` 在发 I/O 之前调
  `WinTrimResolveForWrite()` **作废**该范围（不 trim 了）⇒ 写不会与同一 LBA 的未完成/未来 TRIM 竞争；
  DSM 是同步等待完成（`WinIoctlSyncIn` 等 iosb），不存在 in-flight TRIM。变异判据：去掉 `WinWrite` 调用或把作废改成 no-op ⇒ 回归红。
· **批**：<1 MiB 只入队不发（写命中作废 / 队满丢最老并记 `TrimDropN`）；合并相邻范围；单条 range 是分区相对 LBA×512 的 `StartingOffset/LengthInBytes`，
  发往前先经 `StfsWinPickPhys` 取物理设备并加 `part_off_lba`（与裸写同一设备选择）。
· **diag 键**（D39 周期块，内存态）：`TrimReqN` / `TrimReqSectors` / `TrimSkipCap` / `TrimDsmN` / `TrimDsmSectors` /
  `TrimCancelN` / `TrimCancelSectors` / `TrimDropN` / `TrimFailN` / `TrimFailRc` / `TrimOff`。
  改前读数：这些键全 0、`free_clusters` 之后没有任何 TRIM（当时 30 的 host_fns 没有 `deallocate` 字段、cow.c 没有调用点）。
· **回归**：`python verify/selftest_driver_trim.py --self-test` —— 48 检查 / 0 失败 + 静态闸门 + 8 个变异全红。

### 回收站清扫触发（`Parameters\RecycleSweep` / `RecycleSweepIntervalMs`，WP3）

**改前哪里不对**：40 的回收站**默认开启 + 30 天宽限** ⇒ CLEANUP 的删除只打 `FLAG_RECYCLE` + 时间戳、
`mark_only=1`，主体行不转 DEAD、**一簇都不还**（`40-元数据引擎/dir.c:2135-2157`；释放段要求
`mark_only == 0`，`dir.c:2205-2219`）。唯一真回收入口 `stfs_meta_recycle_sweep`（`dir.c:2983`）
此前**驱动零调用点** ⇒ 「期满才落盘」这条裁定在生产上**永远等不到**。
实测（del3）：删 8×4 KiB 后 `free_after_delete` 比 `free_after_create` **还少 32 KiB**（回收站标记本身的元数据写）。

| 开关 | 默认 | 行为 |
|---|---|---|
| `RecycleSweep` | **1**（开） | 1 = D39 worker 触发回收站清扫（按 `RecycleSweepIntervalMs` 限速），**`force` 恒 0**：只回收**已过期**项。0 = 不触发（删除永不归还簇，即本批要修的缺陷） |
| `RecycleSweepIntervalMs` | **300000**（5 min） | 两轮清扫的最小间隔。夹到 `[1000, 86400000]`：下限防误配成忙轮询，上限防「期满」永远等不到。宽限是 30 天 ⇒ 不需要更细 |

**为什么默认 1（与 `CoolingSweep` 退役兼容默认 0 不同；`ReleaseCooled` 现也默认 1 = B1 soft 池）**：
这个开关为 0 = **保留缺陷**（删除永不归还簇）；`ReleaseCooled=0` 是显式回退旧直落，`CoolingSweep=0` 是退役兼容默认。它不做新事，只是把**已经裁定的「期满才落盘」执行掉**：
`force=0` 时未过宽限的一簇都不动，回收站空时是一趟空遍历。代价有界且可调（见上表 + 锁口径）。

**绝不自动 `force=1`**：`force != 0` = 用户显式「清空回收站」，自动做等于把 30 天宽限作废 —— 那是**产品语义**，
不是实现选择。本层唯一的 `force=1` 调用者是工具（`stfs_use recycle purge`）与探针。

**为什么经公开 ABI 表**：`abi_baseline.py --expect-max 1` 禁止驱动直连包根符号（那 1 处是认盘闸门的
`stfs_sp_crc32c`，理由是「表在那条路径上物理不存在」）。回收清扫发生在挂载成功之后，**表就在手边** ⇒
以 v1.27.0 的 `recycle_sweep` 进 `stfs_api_v1_t`（76 → 77 成员，624 → 632 B）。
（历史：`2aee2de` 曾**直连**接过一次，`9a74ea8` 回滚。当时理由是「sweep 走 `object_free` 直落、绕过 B10」；
该理由**现已不成立** —— 40 侧 `dir_purge_one_impl` 已改为 `stfs_meta_object_release_all_deleted`，走的就是 B10。
而「直连」这条今天另有门禁挡着，所以本次是**经表**接。）

**触发点为什么在 D39 tick 而不是挂载路径/CLEANUP**：

| 候选 | 结论 |
|---|---|
| CLEANUP 里删除后 | ❌ 关闭是热路径；且宽限内它什么也不做（每删一次白扫一趟回收站） |
| 挂载后同步调一次 | ❌ 把「回收站有多大」变成挂载耗时（`2aee2de` 的形态） |
| **D39 worker 周期触发** | ✅ 只排队不做 I/O；work item 里干；非阻塞锁；限速 5 min。**首次 tick 立刻跑一轮** ⇒ 「挂载即补扫」不需要第二个触发点 |

**「绝不影响写路径」的依据（四条，逐条可核）**：① 执行体在 work item（PASSIVE），tick 只做「读全局 + CAS + 排队」；
② `lib_lock` **非阻塞**取 ⇒ 写路径持锁时本轮放弃（`RecycleSweepBusyN` 可见），写路径一秒都不等它；
③ 限速 5 min，且**只在真的排上时**推进（被门禁挡掉的轮次不算一轮）；④ 任何失败只记账，不回滚、不改返回码。

**读数（内存态 `StfsWinDiag`，由 D39 worker 周期落键；累计值前后相减 = 本轮净效果）**：

| 键 | 含义 | 什么值算异常 |
|---|---|---|
| `RecycleSweepValue` / `RecycleSweepIntervalMs` | 生效的两个参数 | 与注册表不一致 |
| `RecycleSweepN` | 真跑了几轮 | **开关=1 而不涨 ⇒ worker 没排上**（看 SkipN/BusyN） |
| `RecycleSweepSkipN` | 因限速/未挂载/只读而跳过的次数 | 只读卷上持续涨是正常的 |
| `RecycleSweepBusyN` | `lib_lock` 忙而放弃本轮的次数 | 持续涨 ⇒ 被写负载饿死（调大间隔或查写负载） |
| `RecycleSweepCgSkipN` | 提交组活跃（`cg_active!=0`）而跳过的次数 | 与 BusyN 分开：写组窗口内温和上涨属正常；挂着不降说明写负载一直开着组 |
| `RecycleConsideredN` | 扫到的回收站条目数 | **它涨 = 真的看进去了** |
| `RecyclePurgedN` | 真正回收的条数 | 未过宽限时**应该是 0**（那是正确行为，不是故障） |
| `RecycleFreedN` | 放出的簇数 | **「删了退空间」的唯一权威读数**；与 `ConsideredN` 长期对不上要查 |
| `RecycleSweepRc` | 最后一次 rc | `-70`=只读挂载 / `-80`=表未建立，两者都不算故障 |
| `WorkerStackExpFailN` | 维护 worker 扩栈失败/非 PASSIVE 而如实跳过的次数（RecycleSweep/Soft/Cooling/CompressTick/JrnAutoCp/CgTimer/VerifyDeep） | 持续涨 ⇒ 对应维护被推迟（不直调深链；Recycle 同时涨 `RecycleSweepSkipN`） |
| `JrnAutoObsDoneN` / `JrnAutoObsPendN` | JrnAutoCp 高水位 ReclaimJournal 后 ObserveLocked 返回已收口/仍 pending 的次数（H-34 P2①） | pending 涨且 `JrnAutoRc!=0` ⇒ Reclaim 在关组前失败/组保持活跃（非数据损坏；配合 CgRollbackN/FlushErrN 看） |

**⚠ 默认配置下 `RecycleFreedN` 会长期是 0，这不是 bug**：回收站开 + 30 天宽限 ⇒ 30 天内删除的东西
**按裁定就该留在回收站**。要让删除**立刻**退空间，只有两条路，**都碰产品语义、需人裁定**：
① 关回收站 / 宽限设 0（此时删除走 TOMB 直落，**不经** sweep）；② 自动 `force=1`（= 自动清空回收站，作废宽限）。
本批两条都没做。

**测试配置（不是语义改动）：`Parameters\RecycleGraceSeconds`（诊断构建 only，2026-12-16）**

30 天宽限让"期满 ⇒ 清扫 ⇒ 真放簇"在观测窗口里**测不出来**。裁定（`docs/POLICY-RULINGS-2026-12-16-B.md`
第一节）：**不开新 ABI**，把 40 已有的 `stfs_meta_recycle_configure` 接到这个键上，**只在诊断构建生效**；
**产品构建恒 30 天**。

| 构建 | 读不读这个键 | 生效宽限 | 判据（可复核） |
|---|---|---|---|
| 产品（默认） | **不读**（读取点在 `#ifdef STFS_WIN_TEST_DIAG_ON` 内，产品构建里这段不存在） | **恒 30 天** | 产品 `.sys` 里 UTF-16 串 `RecycleGraceSeconds` **零命中**（对照：`RecycleSweepIntervalMs` 1 命中） |
| 诊断 `--define STFS_WIN_TEST_DIAG_ON` | 读；读不到/读到 0 ⇒ 仍 30 天 | 读到 N 秒 ⇒ N 秒（`enabled` 保持 1：只压时长，不改开/关语义） | 同一份检测：`RecycleGraceSeconds` **1 命中** |

通道（三段，每段都有判据）：`Parameters\RecycleGraceSeconds` → `mm.recycle_grace_seconds`
（`stfs_volume_meta_mem_t` 尾部追加，v1.31.2 PATCH 加性）→ 05 `ea_volume_open` 里在 40 open **之前**
调一次 `stfs_meta_recycle_configure`。诊断键：`RecycleGraceValue`（生效值）。

为什么走 `meta_mem` 而不开新 ABI：驱动是壳、按纪律不 include 40 的头（零包内头），策略只能经这条既有通道
递进去 —— 与 `io_batch_bytes` / `commit_flush` 同一形状。完整写清（含变异自证与诚实边界）见
`docs/RECYCLE-GRACE-2026-12-16.md`。
### D39 深诊断 worker 的编译期开关（`-DSTFS_WIN_DIAG_WORKER=0`，默认 1）

D39 worker（`StfsWinDiagWorkerRoutine`）是驱动里**唯一专门建线程**的诊断落盘者：深表落键、ErrBeacon 事件日志、
SMART 心跳、`FlushLiveInstr` 全在它上面。**它不是进程里唯一的后台执行面** —— SMART 采集/claim/scan/trace 走的是
`ExQueueWorkItem`/`IoQueueWorkItem`（`smart_work`/`tr_work`）与 2 s 定时器→DPC（`self_timer`/`self_dpc`）形态，
本开关**不动**它们（关掉 worker 的构建里它们照跑）。2026-12-09 客机出现 `PFN_LIST_CORRUPT`
（崩点 t≈36–60 s，登录屏 + 驱动开始处理介质那一小段；同配置还有「锁屏 / 停住」两态），
需要一个**完全不启动这条线程**的对照构建来归因，因此加了编译期开关（是编译期，不是注册表：归因实验要能
把两条构建并排放在同一个客机上重刷，注册表开关做不到「确定没跑」）。

| 构建 | 产物行为 | 用在哪 |
|---|---|---|
| 默认（不传该宏，等价 `=1`） | `WorkerStart` 的函数体原样留在 `#else` 分支 ⇒ 与加开关前**机器码相同**（实测：`.text/.rdata/.data/.pdata/.xdata` 段哈希逐个相同；同 `--out-name` 的两次签名 `.sys` 去掉证书表后只差 13 字节 = PE `TimeDateStamp` 4 + 调试目录/RSDS 9） | 出货 / 回归 / 判据取样 |
| `--define STFS_WIN_DIAG_WORKER=0` | 不 `PsCreateSystemThread`；`g_stfs_diag_signal_ready` 保持 0 ⇒ 调用线程连 `KeSetEvent` 都不做 | 只在「这条线程是否参与崩机」的归因实验里 |

`=0` 的代价（如实记账）：**所有**诊断证据都不再落盘 —— 深表只在内存里累加、ErrBeacon 不发事件日志、
SMART 心跳与 `FlushLiveInstr` 也停。即 `StFSDiag`/`StFSDiagMain` 会几乎全空，现场不能再用
`FsdBuild`/`Deep*`/`DiagBeat` 判版本与活性；`StfsWinDiagDrainWait` 会立刻返回 FALSE（挂载尾不再等落盘），
`StfsWinDiagWorkerStop` 因 `g_stfs_diag_thread == NULL` 走空分支（卸载路径不需要第二套逻辑）。

构建：`python drvbuild.py --all --define STFS_WIN_DIAG_WORKER=0 --out-name stfs-diagoff.sys`。

---

### 卷格式化入口（`STFS_IOCTL_FORMAT` = `0x00092284`，2026-12-14 接线）

**它接的是什么**：库主表 `stfs_api_v1_t::volume_format`（`fs-api-design/stfs.h:2741`，实现在
`D0-卷与分区管理/d0_format.c:479 d0_volume_format`，装配点 `05-API装配层/assembly.c:2422`）。
改前**全仓零调用者**（`grep 'api->volume_format'` 零命中）——本入口是它的第一个消费者。

```
CTL_CODE(FILE_DEVICE_DISK_FILE_SYSTEM=9, Function=0x8A1, METHOD_BUFFERED, FILE_ANY_ACCESS)
  = 0x00092284        （与 STFS_CTL_RELEASE_VOLUME 0x00092280 同族：同一台 FSDO、同一访问级）
入：stfs_volume_format_options_t（104 B）+ 可选 label 字节（紧跟结构之后，长度 = label_len）
出：STFS_WIN_FMT_OUT { struct_size, format_rc, reserved0, reserved1, stfs_volume_format_result_t }
```

**为什么 NTSTATUS 不表示格式化成败**：`STATUS_SUCCESS` 只表示「这条 IOCTL 被驱动执行了」；
库的成败读 `format_rc`（0 = `STFS_OK`）。这样「没执行」与「执行了但库拒绝」不会混成同一个错误码。

**指针型字段必须 NULL**：`device` / `label` / `device_desc` / `ctx_storage` / `uuid16`。
METHOD_BUFFERED 的 SystemBuffer 是内核地址，用户态指针进来必然指错；而这三个通道的所有者是
驱动自己（`device_desc` = `d->spdev`、40 上下文 + scratch = 本层 NonPagedPool 分配、设备身份串
由分区身份派生）⇒ 传了就 `STATUS_INVALID_PARAMETER`，**不静默替换成自己的值**。

**设备身份串**（喂给 `opts->device`，D0 用它与 label/容量派生 uuid）：`stfs.fsd.d<盘号>.p<分区号>.lba<起点>`。
取不到 `STORAGE_DEVICE_NUMBER` 时盘号/分区号写 `0xFFFFFFFF`（**已知缺口**：此时会与「同起点同容量
的另一块盘」撞；现网单卷撞不上，多卷要换盘序列号）。同一分区重格式化 ⇒ 同一个 uuid。

**40 上下文的尺寸从哪来**：`d->mctx_bytes`（05 的 `info().volume_ctx_bytes`）+ 簇大小 +
（`kc.st_bitmap_cache_slots × kc.storage_bitmap_shard_record_bytes`）。本层**不自己乘**任何 40/30
的结构尺寸，也不给缺省簇大小（`cluster_size == 0` ⇒ `STATUS_INVALID_PARAMETER`，不建第二份事实源）。
分配失败 ⇒ `STATUS_INSUFFICIENT_RESOURCES`（**不降级成栈数组**）。

**独占（C4）**：`g_fmt_busy` 是**跨设备**闸门。格式化期间
· 新的 `IRP_MN_MOUNT_VOLUME` ⇒ `STATUS_DEVICE_BUSY`（`FormatBusyMount` 计数）；
· 新的 `IRP_MJ_CREATE` ⇒ `STATUS_DEVICE_BUSY`（`FormatBusyCreate` 计数）。
为什么必须跨设备：本层单卷模型，而并发挂载来自**另一个设备对象**，按设备的锁挡不住它。
持锁范围：`ExAcquireResourceExclusiveLite(&d->lib_lock)` 覆盖「关旧卷句柄 → 调 `volume_format` → 放锁」。

**能力边界（如实标注，不是缺陷）**：本驱动的卷设备对象是 `IRP_MN_MOUNT_VOLUME` **认卷之后**才建的
（`stfs_win.c` 的首扇区归类门：经 `vbr_class` 只认偏移 0 的 v3 卷头 `STFSHEAD`，不成立就不 `IoCreateDevice`）⇒ 本入口只能
**重格式化一个已能被本驱动认出的卷**；「Windows 刚建出来、还是空白的 GPT 分区」上**没有**可打的
FSDO，本入口到不了那里。要做「空分区 → 建卷」需要另一条入口（例如控制设备 + 设备路径），
那属于设备发现/命名空间议题，本版**没有**做，也没有假装做了。

**开关**：`Parameters\DriverFormat`，**默认 1**。默认开的理由：这条路径只能被**显式发 IOCTL**
触发，设备上没有任何隐含调用点。置 0 ⇒ 本 IOCTL 直接 `STATUS_INVALID_DEVICE_REQUEST`，
与「这个码根本不存在」的旧行为逐字一致（回退证明：`FormatOff=1`，`FormatN` 仍会 +1）。

**读数键**（只在冷路径写，一次格式化一条，绝不在数据热路径碰注册表）：

| 键 | 含义 |
| --- | --- |
| `FormatN` | 收到的格式化 IOCTL 次数 |
| `FormatRc` | 最近一次库 `stfs_status_t` 原值（0 = 成功） |
| `FormatLastCluster` | 最近一次实际采用的簇大小 |
| `FormatLastSectors` | 最近一次卷扇区数（512 B 单位，低 32 位） |
| `FormatBusyN` | 被闸门挡下的并发数（C4 自证） |
| `FormatBusyMount` / `FormatBusyCreate` | 分别是被挂载广播 / 被 CREATE 撞上的次数 |
| `FormatClosedOld` | 本次是否替调用方关掉了旧卷句柄 |
| `FormatExclusive` | 已置起独占闸门 |
| `FormatIncomplete` | 库返回非 0 ⇒ 盘上已是半写状态，**卷不可用**（C1） |
| `FormatOff` / `FormatSmallBuf` / `FormatStructSize` / `FormatPtrGiven` / `FormatLabelLen` | 各自拒绝原因 |
| `FormatNotReady` / `FormatNoConsts` / `FormatNoCluster` / `FormatSectors` / `FormatDevNumOk` | 前置条件缺失的具体项 |

**C1（破坏性 · 不承诺崩溃一致）**：格式化是覆盖写，过程中掉电/复位 = 该卷不可用，不是「部分成功」，
也不是「下次挂载能修」。失败一律 `format_rc != 0` + `FormatIncomplete=1`，且**不回填**结果结构
（进入前置零）——不允许一个看起来有效的 uuid/cluster 出现在失败返回里。

**C2（有界）**：一次调用的耗时 = 元数据区落盘量（`STFS_FORMAT_ZERO_METADATA` 时另加元数据区清零），
与卷容量/数据区大小无关。同步 IOCTL，调用方自己给超时；本层**不设**内部超时（设了也只能报超时，
盘上字节不会回滚 —— 那才是假承诺）。

**C3（开关回退）**：见上 `Parameters\DriverFormat`。

#### 执行点的**写保护**与「明确原因」（人类 2026-12-14 修正：动作式 ≠ 无保护）

三方必须同时成立，缺一条就是错的：

| # | 要求 | 本入口怎么落地 |
| --- | --- | --- |
| ① | **动作存在**（不被抹消） | 格式化实现与两条入口都在；开关只决定执不执行 |
| ② | **执行点有保护**（不能随意调用） | 未挂载/已挂载/只读/有句柄/在途 I/O/另一路在跑 逐项在**执行点**判 |
| ③ | 拒绝时**给出明确原因** | 输出结构 `why`（`STFS_FMT_WHY_*`）+ 可区分的 NTSTATUS |

为什么 ② 不能省：**「上层不派发」依赖每个调用方都守规矩**，而驱动会被 IOCTL / FSCTL / 内部路径 /
其它驱动 / 测试打到 ⇒ 不能假设调用方都先问一句。

为什么 ③ 是重点：`INVALID_PARAMETER` / `NOT_SUPPORTED` 这类笼统码让调用方分不清
「因为写保护」/「因为坏了」/「因为不认识」，而三者的应对完全不同。

**派发点拦截是优化，执行点保护是保证** —— 把开关挪到派发点（待统一）之后，执行点这一层**永远保留**。

原因码（`STFS_WIN_FMT_OUT.why`，**失败时也回填**；METHOD_BUFFERED 的拷回不看状态，只要 `Information` 设对）：

| why | 含义 | 配套 NTSTATUS | 调用方该做什么 |
| --- | --- | --- | --- |
| 0 `NONE` | 未拒绝 | `STATUS_SUCCESS` | 看 `format_rc` |
| 1 `SWITCH_OFF` | `Parameters\DriverFormat=0`（不派发；**动作仍在**） | `INVALID_DEVICE_REQUEST` | 打开开关 |
| 2 `ARG` | 入参/缓冲不合法或卷大小与分区不符 | `INVALID_PARAMETER`/`BUFFER_TOO_SMALL` | 改参数 |
| 3 `ACCESS` | 打不开目标设备（路径/权限/不存在） | 打开的 NTSTATUS | 换路径 |
| 4 `GEOMETRY` | 分区起点/长度/盘长取不到或不合 512 | `INVALID_DEVICE_REQUEST`/`INVALID_PARAMETER` | 查分区表 |
| 5 `NOT_READY` | 库表/常量/上下文尺寸不可用 | `DEVICE_NOT_READY` | 换驱动/装配面 |
| 6 `USE_CONTROL_ENTRY` | 这台 FSDO 还没有库上下文（没挂过/挂不上）⇒ **空白盘请改走 `0x00222008`** | `DEVICE_NOT_READY` | **改用控制面入口**（或先把卷挂一次再重格式化） |
| 7 `STILL_MOUNTED` | 卷还挂着 | `DEVICE_BUSY` | 先 dismount/release |
| 8 `READ_ONLY` | 这次挂载是只读的（**写保护**） | `MEDIA_WRITE_PROTECTED` | 先释放/卸载再格式化 |
| 9 `BUSY` | 另一路格式化在跑（跨设备闸门） | `DEVICE_BUSY` | 稍后重试 |
| 10 `IN_USE` | 有打开句柄或在途 I/O | `DEVICE_BUSY` | 关句柄 |
| 11 `NO_MEMORY` | 池不足 | `INSUFFICIENT_RESOURCES` | 稍后重试 |
| 12 `LIBRARY` | 库拒绝（具体码看 `format_rc`） | `STATUS_SUCCESS`（IOCTL 执行了） | 按 `format_rc` 决策 |

#### 两条入口的分工（U-1：不是死锁，是**路标**）

静态可证的事实链：`d->mctx_bytes` 只在挂载路径赋值（`stfs_win.c:7771`），而挂载又要求卷
已经是 StFS（VBR 门）⇒ **空白盘永远走不到 `0x92284` 的成功分支**。所以：

| 入口 | 职责 | 对空白盘 |
| --- | --- | --- |
| `0x00092284`（卷设备，FSDO） | **重格式化一个已识别的卷**（有 api、有 40 上下文） | 回 `DEVICE_NOT_READY` + `why=6 USE_CONTROL_ENTRY`（**指明改走 0x00222008**） |
| `0x00222008`（控制设备 `\\.\StfsDiag`） | 对**任意盘**格式化（自建临时上下文，不依赖已挂载状态） | 正常路径 |

为什么不"修通" `0x92284` 让空白盘也能走：那要求它去建一套只有挂载路径才有的上下文，
等于把「控制面格式化」的职责复制进「卷重格式化」里 —— **两条入口的分工正是这个设计**。
处置是**让拒绝说清**：同一个错误码带上原因，就从陷阱变成路标（`FormatNeedCtrlEntry` 计数自证）。

⚠️ **口径补充（人类 2026-12-14 定的「按动作管理，不按闸门」）**：

- 现在的写法是**闸门式**：动作入口自己读开关，置 0 就 `STATUS_INVALID_DEVICE_REQUEST`。
- 目标形态是**动作式**：开关放在**派发点**（不认这个码 ⇒ I/O 管理器自然回 `INVALID_DEVICE_REQUEST`），
  **动作本身不判开关**。好处有二：① 开关只在一处，不再散布进每条入口；② 关掉之后动作路径仍然会被测到，
  不会腐烂成没人知道的死码（闸门式关掉后那条路没人走，慢慢就烂了）。
- **关掉 ≠ 功能不存在**：只是「不执行 / 不派发」，动作（代码与实现）都还在。
- **待统一，本轮不动**：同一轮正在加控制面入口（另一个变量）；一次只动一个变量，
  等入口收口后单独一轮把两条入口的开关都挪到派发点（`StfsWinVolIoctl` 与诊断设备的
  `DEVICE_CONTROL` 分派处）。

**离线交叉验证（2026-12-14，`tools/fmt_api_probe.c`）**：用**与驱动同一形状**的调用
（`d0_volume_format` + 分区视角 `stfs_sp_device_t` + 调用方 ctx 块）在宿主侧格式化一个 128 MiB
GPT 镜像的空分区（start=2048 / 200000 扇区 / cluster=4096 / label=StFS-VOL）：

```
api.volume_format rc=0 cluster=4096 total_bytes=102400000 ledger_lba=65536 secondary_lba=99328
与 d0_mkfs 的同一分区逐字节比较：前 16 MiB 完全相同；
第一个不同字节在镜像偏移 34603040（= 分区内偏移 33554432 = LBA 65536 = 主总账起点）+32，
全部差异 122 字节 / 45 段，都在总账的**格式化请求记录**里：
  d0_mkfs   写 checkpoint=1  root_log=2   crossfile_start=4  crossfile_clusters=8
  库 API    写 checkpoint=33 root_log=32  crossfile_start=64 crossfile_clusters=16
（另含 uuid 派生差异：mkfs 用 label+容量 → RFC4122 v4 形态；API 用设备路径+label+容量 → 版本位 0）
```

⇒ **两边不是同一个生产者**：摆位（总账/引导表位置）一致、`stfs_use --image` 两边都能只读挂载
（`mount(ro): label="StFS-VOL" cluster=4096`，`ls /` 0 条），但落盘的**格式请求常量**与 uuid 不同。
要「工具与驱动逐字节相同」必须先统一这两处（属库侧改动，已登记不自行改）。

### 控制面入口：空白分区的格式化（`STFS_IOCTL_FORMAT_PATH` = `0x00222008`，2026-12-14）

**为什么需要第二条入口**：卷设备（FSDO）是 `IRP_MN_MOUNT_VOLUME` **认卷之后**才建的
（首扇区归类门：`vbr_class` 只认 v3 `STFSHEAD`；不成立就不 `IoCreateDevice`）⇒「Windows 刚建好、全零内容」的
分区根本没有可打的 FSDO，上面那条入口**对它不可达**。而格式化是**控制面动作、不是挂载**：
控制面用控制设备 + 目标设备路径，分层是对的（**不动挂载语义**，因此判据①不需要重新论证）。

```
设备：\\.\StfsDiag   CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, Function=0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
入  ：STFS_WIN_FMT_PATH_IN { struct_size, path_chars, volume_sectors, cluster_size,
                            label_len, flags, features, WCHAR path[260], char label[64] }
出  ：STFS_WIN_FMT_OUT（与 FSDO 入口同一个出参：库 rc + 结果结构）
```

**目标定位（每条都是「拿不到就拒」，不猜）**：

| 步骤 | 做法 | 拒绝条件 | 读数键 |
| --- | --- | --- | --- |
| ① 开设备 | `IoGetDeviceObjectPointer(path, FILE_READ_ATTRIBUTES, &fo, &vol)` | 打开失败 | `FmtPathOpenRc` |
| ② 找盘 | `vol->Vpb->RealDevice`（持 VPB 自旋锁读 + 当场 `ObReferenceObject`，与 `MOUNT_VOLUME` 那条路同一来源） | VPB/RealDevice 为 NULL | `FmtPathVpb0` |
| ③ 分区几何 | `IOCTL_DISK_GET_PARTITION_INFO_EX`（volmgr 的权威回答） | 失败 / 长度或起点不是 512 整数倍 / 起点越过盘尾 | `FmtPathPartRc`、`FmtPathOffLba`、`FmtPathGeomBad`、`FmtPathOffBeyond` |
| ④ 盘容量 | `IOCTL_DISK_GET_LENGTH_INFO` | 失败/为 0 | `FmtPathDiskLenRc` |

**临时 `STFS_WIN_DEV` 只借三件**：`read_sectors` / `write_sectors` / `capacity`（`d->spdev` 指向它，
`disk_dev` = RealDevice、`part_off_lba` = 起点/512、`via_disk = 1`）。**不置 `Mounted`、不建 VPB、
不进卷状态机、不取 `lib_lock`**（没有卷句柄可护），持锁面只有跨设备闸门 `g_fmt_busy`（与 FSDO 入口互斥）。

**拆卸（③ 的自证方式）**：函数是**单出口** —— 全部失败都 `goto done`，`done` 段无条件归还
`ctxmem` 池块、临时扩展池块、`disk` 引用（`ObDereferenceObject`，与 ② 的 `ObReferenceObject` 一处配平）、
`fo` 引用（按本文件既有惯例只解引用 file object，设备引用归它，见 `:17551`）；每个出口都 `+1 FmtPathOut`。
静态可验：该函数 `return` 计数 = **1**（最后一行）、`goto done` = **19**、标签只有 `done`。

**开关与闸门**：同样是 `Parameters\DriverFormat`（0 ⇒ `STATUS_INVALID_DEVICE_REQUEST`）；
`g_fmt_busy` 与 FSDO 入口共用 ⇒ 两条入口之间也互斥；格式化期间 `MOUNT_VOLUME`/`CREATE` 仍一律
`STATUS_DEVICE_BUSY`。

**读数键**：`FmtPathN` / `FmtPathRc` / `FmtPathCluster` / `FmtPathOut` / `FmtPathExclusive` /
`FmtPathIncomplete` / `FmtPathBusyN` / `FmtPathNoApi` / `FmtPathNoInfo` / `FmtPathNoConsts` /
`FmtPathOff` / `FmtPathSectors`（各自拒绝原因）。

#### 工具 mkfs 与库 `volume_format` 那 4 个常量为什么不同（**未统一、待库侧裁定**）

| 请求字段 | `d0_mkfs`（`mk_format`） | 库 `d0_volume_format`（`D0_VF_*`） |
| --- | --- | --- |
| `checkpoint_cluster` | `MK_CHECKPOINT_CLUSTER` = **1** | `D0_VF_CHECKPOINT_CLUSTER` = **33** |
| `root_log_cluster` | `MK_ROOT_LOG_CLUSTER` = **2** | `D0_VF_ROOT_LOG_CLUSTER` = **32** |
| `crossfile_start_cluster` | `MK_CROSSFILE_START` = **4** | `D0_VF_CROSSFILE_START` = **64** |
| `crossfile_clusters` | `MK_CROSSFILE_CLUSTERS` = **8** | `D0_VF_CROSSFILE_CLUSTERS` = **16** |

**为什么不同**：两边都是**各自写死的字面量**，谁也**不是**从卷容量推导的缺省（`d0_format_layout()` 只算
总账/引导表摆位，不算这四个）。`d0_mkfs` 是历史最早的一条路（16/64 GiB 真盘卷都是它写的），
`d0_volume_format` 是后加的 API 面，各自定了一套。

**哪个是「正确」的**：四个数只是**指针**，挂载时以总账里记录的值为准 ⇒ 两套都能挂（实测两边都 `rc=0`）。
所以「正确性」不在数值本身，而在**单一事实源**。建议统一到库（API 面）：让 `d0_mkfs` 改调
`d0_volume_format`，并补上工具现在多做的一件事 —— **根日志区头初始化**（`mk_init_root_journal`：
`stfs_journal_open` + `stfs_journal_head_write`）；API 路径当前**不写**根日志区头（挂载仍成功，
说明 50 会在需要时建，但「格式化后日志区是否已初始化」这个事实两边不同）。这是库侧改动，本版**不自行改**。

**离线链（②→③→④，同一块盘、同一个判定动作）**：

```
② 空白分区（GPT basic data，分区内容全零）  stfs_use --image --start-lba 2048 ls
   ⇒ mount 失败：rc=-101 (LEDGER_SECONDARY_CORRUPT)        rc=1
③ 控制面等价调用（fmt_api_probe：同一库调用、同一 disk+offset 叠法）
   ⇒ api.volume_format rc=0 cluster=4096 ledger_lba=65536 secondary_lba=99328
④ 同一块盘、同一动作   stfs_use --image --start-lba 2048 ls
   ⇒ mount(ro): label="StFS-VOL" cluster=4096 / ls: 0 entries   rc=0
```

⚠️ ③ 在**宿主侧**用同一库调用跑的（与驱动控制入口同一形状），**不是**内核 IOCTL 的执行；
内核那条的 ②→④ 需要一轮装驱动的客机跑（本条线的"驱动挂载"半由 VM 那条流提供）。

## NTSTATUS ↔ 库真实码对照（2026-12-02 初版；2026-12-09 两版：分组映射 → **细码投影 + 事件日志留原始码**，见 #14）

驱动把库返回的 `stfs_status_t` 统一映射成 NTSTATUS，唯一入口是 `StfsWinStatus()`：

```
StfsWinStatus(rc)  =  StfsWinStatusMap(rc)   ← 52 个库错误码**每个都有 case**，不再靠 default 兜
                      + 记账（keep=1 的码：原始码进事件日志）
```

**口径（2026-12-09 03:38~03:56 人类五次定调）**：内部码 = 事实（精确、不简化）；
对外码 = **投影**（挑一个最贴切的 Windows 全局码，不追求 1:1）。挑不到才合并，
但合并归宿必须**本身是线索**（`VOLUME_DIRTY`→去查卷、`LOG_FILE_FULL`→去查日志、`DEVICE_BUSY`→去查占用者）；
**`0xC0000001` 只留给表外的未知码** —— 表内 52 个码我们都认识，回它等于主动扔信息。
逐码判定表（含「线索」「依据」两列）：`docs/ERRCODE-MAP-2026-12-09.md`（52 行）。

**怎么读一个失败码**（按顺序）：

1. **先看事件日志**（新，推荐的唯一通道）：条目里 `UniqueErrorValue` = 库原始码，`FinalStatus` = 对外码，
   `DumpData` = `{ magic 'SFRE', 版本<<8|组号, 库原始码, 对外码, 次数 }`。
   取数：`wevtutil qe System /q:"Provider[@Name='stfs']" /f:xml`（**未在真机验证过**，见 #14 报告的「没验到的」）。
2. 其次看 diag 的 `StatusMapLibRc`（HKLM）；但注意 `StfsWinDiagFlushKey` **非 PASSIVE 时会跳过**，
   所以它只能当旁证，不能当唯一依据。
3. 对外码本身也可能就是组码（一个码被多个库码共用）——**不要从 NTSTATUS 反推原因**。

逐码判定表（52 行，每个码过了「语义/副作用/一码两义」三问）见 `docs/ERRCODE-MAP-2026-12-09.md`。

已踩过的坑（真实案例）：
| NTSTATUS | 其实是 | 教训 |
|---|---|---|
| `0xC0000001` STATUS_UNSUCCESSFUL | `-102` `STFS_ERR_RECOVERY_REQUIRED`（缺元数据表、必须先建表） | 用户看到「设备没有发挥作用」，**我们也误判了一整轮**。现已显式映射为 `STATUS_VOLUME_DIRTY`（"卷需要修复"） |

常见映射（与本驱动一致）：
| 库码 | NTSTATUS | 用户侧含义 |
|---|---|---|
| `-40` NOT_FOUND | `0xC0000034` OBJECT_NAME_NOT_FOUND | 文件不存在（早先这里误写成 `-3`，`-3` 是 TIMEOUT）|
| `-41`/`-45` ALREADY_EXISTS / NAME_CONFLICT | `0xC0000035` OBJECT_NAME_COLLISION | 已存在（两码共用对外码 ⇒ 原始码在事件日志里）|
| `-25` PATH_TOO_LONG | `0xC0000106` NAME_TOO_LONG | 名字/路径超长（Win32 206；本驱动自己判超长名也回它）|
| `-21` INVALID_PATH | `0xC000003B` OBJECT_PATH_SYNTAX_BAD | 路径串语法坏（Win32 161）|
| `-27` ALIGN_INVALID | `0xC0000474` INVALID_OFFSET_ALIGNMENT | 起始偏移没按块/簇对齐（Win32 327）|
| `-6` CORRUPT | `0xC0000102` FILE_CORRUPT_ERROR | 数据坏了（CRC32C 不过）|
| `-120`/`-134` 完整性不确定 | `0xC0000470` DATA_CHECKSUM_ERROR | 数据完整性不确定（Win32 323；终局，不可重试）|
| `-4` NOT_SUPPORTED | `0xC00000BB` NOT_SUPPORTED | 能力未提供 |
| **`-102` RECOVERY_REQUIRED** | **`0xC0000806` VOLUME_DIRTY** | **卷需要修复（建表）**（2026-12-09 更正：早先这里写成 `0xC00000F5`，那是笔误）|
| `-100`/`-101` 总账坏 | `0xC0000032` DISK_CORRUPT_ERROR | 卷结构坏（Win32 1393；坏盘级，与\"需要修复\"分开）|
| `-135` VOLUME_LEASED | `0xC0000043` SHARING_VIOLATION | 写租约被别的实例持有（与卷头租约冲突同码）|
| `-131` 事件区满 | `0xC000017D` NO_LOG_SPACE | 延后事件区满（与 `-90` 的卷日志分开）|
| **`-90` JOURNAL_FULL** | **`0xC0000188` LOG_FILE_FULL** | **卷上日志满**（Win32 1502；CREATE 侧回收判据认这个码，有测试钉住）|
| 表外码（域外）| `0xC0000001` UNSUCCESSFUL | **驱动也不认识 ⇒ 必查事件日志里的原始码 + 来源指纹**（UNMAPPED 位 / 入口 / 函数 / 首见时间）|

纪律：**新增库码时，必须同时在 `StfsWinStatusMap` 里显式映射、在 `g_errrows[]` 表里给组号与 keep、

> 补充（同一条纪律的另一面）：**凡 `StatusMapDefaultN > 0`（default 分支被触发），都说明映射表里漏了一个码。**
> 它是一条**待办**，不是一次偶发 —— default 的本质是"我们知道有这个码、却没给它名字"。
> 当待办，它会被补齐；当偶发，它会一直在。

---

## 驱动内加观测的硬规则（2026-12-02，两次同签名崩机换来的）

两次 `BugCheck 0x1000007F / P1=0x8 (DOUBLE FAULT)`，模块表都命中本驱动，
两次的差别只在"**在哪个函数里加了几行**"：

| 件 | 做法 | 结果 |
|---|---|---|
| `IoWait` | 只在 **WinRead/WinWrite 包装段**，累加 4 个 `LONG64` 全局，落键交给 D39 worker | **稳定** |
| `CrNs` | 在**已扩栈的分发回调**（`StfsWinCreateCallout`）里插入函数调用与局部变量 | 0x7F 崩机 |
| `RdRuns` | 在包装段但用了**大局部数组/多值结构**（32 段 × 16 B） | 0x7F 崩机（同签名） |

**★2026-12-02 更正（kernel dump 定案，必读）**：上面把两次崩机算在"在哪个函数里加了几行"头上，
**归因是错的**。全符号化栈显示真实根因是**挂载路径的栈深度**（下一节有实测数字）：我们自己的帧
就要 **15.6 KiB**，压在 x64 **24 KiB 原栈**上，任何"再多一点"都可能踩穿。三个件（CrNs / RdRuns / IoWait）
本身都不是必要条件——IoWait 没崩只是因为它恰好离悬崖还差一点点。**下面五条纪律仍然全部有效**
（它们是"别把余量再吃掉"的正确写法），但"加观测导致崩溃"这个因果**不成立**。

⇒ **规则（照做，不要再试）**：
1. **只写全局变量**；不在栈上放数组/大结构（一次几百字节就能把内核栈打穿）；
2. 每格**一次 Interlocked**；不在打点处做字符串、格式化、拼键名；
3. **落键只由 worker（PASSIVE、浅栈）做**；分发/深栈路径上不碰注册表；
4. 需要多值 ⇒ **用全局数组**，不用栈数组；仍守上限（`RDBURN_MAX` 这种）；
5. 做不到 1/2/3 ⇒ **不要加这条观测**，改用聚合量（如 `IoWaitAvgUs` `IoWaitSharePct`）或
   **到用户态测**（`stfs_use` 没有内核栈约束）。

配套：**观测量具的正确位置是"包装段"**（`WinRead`/`WinWrite`），不是分发回调内部。

## 栈预算：实测帧清单 + 扩展栈纪律（2026-12-02，kernel dump 定案）

### 一句话结论
**挂载 / FSCTL 那条深链原来跑在调用者线程的原栈上**（x64 用户线程内核栈 **24 KiB**），
而我们自己就要 **15.6 KiB** ⇒ I/O 完成中断一到就压穿 ⇒ `BugCheck 0x7F / P1=8 (DOUBLE FAULT)`。
`KeExpandKernelStackAndCallout(0x8000)` 之前**只包了 Create 一条路**（`StfsWinCreate`），挂载入口没有包。

### 证据（可复核）

| 项 | 值 |
|---|---|
| dump | `STFS-COORD/dyn-re/MEMORY-1818.dmp`（481 MB，客机 `C:\Windows\MEMORY.DMP` @18:18:43） |
| 符号 | `drv-out/stfs.pdb`（2,129,920 B）**与崩溃件同一次构建** |
| 同源判据 | `drv-out/stfs.sys` 与 `artifacts/stfs-2026-12-02-RdRunsOff.sys` 的 sha256 前 24 位同为 `784c8c8f9e97d10208d4ebf8` |
| 栈日志 | `dyn-re/kd2.txt`（46 帧全函数名） |

我们**连续占 27 帧**，路径是：
`StfsWinDispatch → StfsWinFsControl → StfsWinOpenVolume → StfsWinAllocRebuild → ea_alloc_walk
→ stfs_meta_alloc_walk_ex → led_walk_paged_core → led_walk_one_item → led_walk_subject_row
→ stfs_meta_file_map_load_cap → file_map_load_all(_impl) → file_map_iter_next
→ file_map_shard_read(_impl) → file_block_read_hdr → file_block_io → stfs_st_read
→ st_read_range → st_read_cluster_checked → st_load_cluster → stfs_st_sector_read
→ stfs_sp_op_sector_read → WinRead → WinRawIo → WinXferPriv → WinFsdSync2 → IofCallDriver
→ volmgr → partmgr → CLASSPNP → storport → storahci → HalRequestSoftwareInterrupt`

**这也解释了「驱动装好后 1~3 分钟无压力自发崩」**：MountMgr / 筛选器会周期性进来挂载，
每次重走这条深链，不需要任何人跑脚本。

### 三个最胖的帧（汇编实测，与栈上 `Child-SP` 差值逐位吻合）

| 函数 | 帧 | 汇编证据 |
|---|---|---|
| `led_walk_subject_row` | **5,392 B** | `mov eax,1500h; call _chkstk`（局部 `first[256]`x8 + `len[256]`x4 + `live_pl[2048]` = 5,120） |
| `StfsWinFsControl` | **3,120 B** | `sub rsp,0C18h` |
| `StfsWinOpenVolume` | **2,512 B** | `sub rsp,09B8h`（已改名 Body，外层套扩展栈） |
### 全量 >2048 B 帧清单（`-Wframe-larger-than=2048` 扫全部内核源得到）

> 这些**没有一条**在 2026-12-02 之前被拦下，因为判据原来只加在 `40/file.c` 一个文件上
> （见 `drvbuild.py` 的 `SHARED_STACK_LIMITED`）。下表是**当前欠账**，不是合格线。

| 包 | 函数 | 帧(B) |
|---|---|---|
| 40/dir.c | `stfs_meta_dir_undelete` | 5,624 |
| 40/dir.c | `stfs_meta_dir_rename` | 5,384 |
| 40/ledger.c | `led_walk_subject_row` | 5,384 |
| 40/dir.c | `stfs_meta_dir_create` | 5,224 |
| 40/dir.c | `dir_remove_entry` | 5,016 |
| 40/dir.c | `stfs_meta_dir_ensure_room` | 4,456 |
| 40/snapshot.c | `stfs_meta_snapshot_clone` | 3,704 |
| 40/subject.c | `stfs_meta_subject_convert` | 3,704 |
| 40/snapshot.c | `stfs_meta_snapshot_create` / `_destroy` | 3,576 |
| 40/subvol.c | `stfs_meta_subvol_create` / `_destroy` | 3,576 |
| 50/recover_shard.c | `stfs_journal_rescue` | 3,416 |
| 40/txn.c | `stfs_meta_txn_commit` | 3,384 |
| 40/subject.c | `stfs_meta_subject_freeze` | 3,368 |
| 40/ledger.c | `stfs_meta_tables_create` | 3,160 |
| 40/dir.c | `dir_walk_entries` | 3,128 |
| 40/dir.c | `dir_sweep_impl` | 2,264 |
| 20/safepath_platform_user.c | `stfs_sp_user_handle` / `_open` | 2,184 / 2,216（**用户态**文件，不在内核栈上） |

**注意这批欠账全在写路径上**：`dir_create` / `dir_rename` / `dir_undelete` / `remove_entry` /
`txn_commit` 就是 create/write/delete 的主干。它们现在靠 `StfsWinCreate` 的 32 KiB 扩展栈兜着，
**但一旦后续做请求合并/缓存、路径再加深，就会重演这次崩机**。

### 纪律（新增，与上一节并列）

1. **深链一律进扩展栈**：新加的、或调用链会再往下走两层的入口，用
   `KeExpandKernelStackAndCallout(..., STFS_WIN_BIG_STACK_BYTES)` 收口，且**单一收口**
   （在函数本体外包一层，别逐个改调用点）。扩栈失败要落键并如实返回，**绝不退回原栈硬跑**。
2. **不许靠「少用几个局部变量」赌余量**：本机实测余量只有几 KB，赌不赢。
3. 帧 >2048 B 的函数**必须在上面那张表里登记**，并写明「为什么必须这么大」；写不出理由的，就是没做完。
4. 判据范围要扩到**全部内核源**（不只 `40/file.c`）。扩之前先把上表降下来，否则构建会红；
   **红是如实记录，不是把判据关掉的理由**。

## 同步 IRP 的等待纪律（2026-12-09 崩溃定案：0xA / 0x4E 的根因）

**一句话规则**：`IoCallDriver` 返回 `STATUS_PENDING` 的**同步** IRP，函数在它完成之前**不许返回**。
`IoBuildSynchronousFsdRequest` / `IoBuildDeviceIoControlRequest` 把调用方的 `&ev` / `&iosb` 直接写进
`IRP->UserEvent` / `IRP->UserIosb` —— 那两块内存属于**调用者的栈帧**。

**现场（带符号，模块 Timestamp 与构建时间逐秒对上）**：

```
stfs!StfsWinFsdControl+0xdfb        ← 挂载路径「等 ready」的 50ms×10 轮询
KeDelayExecutionThread / KiDeliverApc / IopCompleteRequest+0x890 / KeSetEvent+0xa5
KiPageFault 地址 0xfffffffffff00008 @ IRQL 2 读
BUGCHECK a (IRQL_NOT_LESS_OR_EQUAL)，PROCESS svchost.exe，rdx=0xfffffffffff00008
```

**机制**：`WinFsdSync2` 的 120ms 预算到点就 `return STATUS_IO_TIMEOUT`，而 IRP 仍在飞。帧一消失
（紧接着被 `StfsWinFsdControl` 的轮询复用），迟到的完成就在**别人的栈**里做 `KeSetEvent(Event=死栈)` ——
`Event->Header.WaitListHead` 是复用后的垃圾链指针 ⇒ 页错误；同一份代码在另一次运行里表现为
`0x4E PFN_LIST_CORRUPT`（写坏任意内存）。

**为什么几乎必然发生**：诊断把一笔读拖到 ≈350 ms（14 次 `StfsWinDiagFlushKey`，每次含 `ZwFlushKey`），
而早门预读预算是 120 ms ⇒ 超时是常态。现场读数 `SynPoison=3` 即一轮里 3 笔 IRP 被「放弃」，
每笔的 `UserEvent` 都指向死栈。

**改法（三个调用点，同一规则）**：

| 位置 | 旧行为 | 新行为 |
| --- | --- | --- |
| `WinFsdSync2`（盘 I/O 最深处，崩溃栈就是它） | 超时 ⇒ `raw=NULL` + 直接 return（IRP 挂飞、bounce 泄漏） | `IoCancelIrp(irp)` → **无超时**等它真的完成 → 释放 bounce → 仍返回 `STATUS_IO_TIMEOUT` |
| `StfsWinClaimRequestChild`（5 s 有界建 child） | 超时 ⇒ 直接 return，还顺手 `ExFreePoolWithTag(pin)`（池缓冲 UAF） | 取消 → 无超时等完成 → 再释放 pin → 返回 `STATUS_IO_TIMEOUT` |
| `StfsWinMountMgrCallBounded` | 取消后只等 10 s 宽限；宽限用尽**带着栈上 ev/iosb 返回** | 宽限**保留**（件 28：无界等待会让 `MOUNT_VOLUME` 不返回、装机挂死），但 `ev`/`iosb` 搬进**池上的 `STFS_MNT_CTX`**；宽限用尽只泄漏一块池内存，**永远不碰栈** |

**为什么必须等完成**：`IoCancelIrp` 只是**请求**（调用栈上的 cancel routine），完成仍在之后的
APC/DPC 时刻到达；`STATUS_TIMEOUT` 只说明「预算内没等到」，不说明「IRP 不会再写我的内存」。
所以「取消 + 等完成」在安全性上等价于「等到底」，前者只是额外表达了「我们不想无限期等」。

**`out_abandoned` 的语义变了（只改名不方便，写明）**：对上层它仍然是 `timed_out`（预算内没完成），
但**不再**表示「缓冲被遗弃」—— IRP 已经在函数里完成，bounce 与调用方缓冲都可以立刻释放。
因此 `SynPoison`/`SynLeak` 在新路径上恒为 0，**这是修复生效的直接读数，比「这轮没蓝屏」更早更硬**。

**验收读数（`HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag`）**：

| 键 | 期望 | 判读 |
| --- | --- | --- |
| `SynPoisonN` | **0** | >0 ⇒ 还有 IRP 被「放弃」（修复前现场是 3） |
| `SynCancelN` | 与实际超时次数一致 | >0 且 `SynPoisonN=0` 才说明走的是新路径，而不是「这一轮没超时」 |
| `SynCtmoN` | 同上 | 超时但已完成（正常新路径）的笔数 |
| `SynWaitBadN` | **0** | >0 ⇒ 无超时等待居然没回 SUCCESS（理论不可达，出现即异常） |

**别用 `FsdBuild` 判这轮跑的是哪版**：它不保证每轮更新（实测崩溃现场是陈旧的 `0x17b`，
实际跑的是 `8C7ECFBB`）。权威口径 = `lmvm stfs` 的 Timestamp / 文件 sha256。

**回归（已进门禁，`verify/GATE-ROSTER.md` 第 25 号）**：`verify/selftest_driver_irpwait.py --self-test` ——
机械抽出生产 `WinFsdSync2`，接可编排的较低驱动 mock，让低层**拖过预算**后断言「返回时 IRP 必然已完成」
「迟到完成不落到已离开作用域的 KEVENT」「不再走 abandon 分支」，并带三条变异自证（去掉取消 / 改回有界等待 /
恢复 abandon 记账，必须全中被抓红）。**这份修复的正确性靠这个负对照，不靠「看起来对」。**

## task-203 耐久性三项（2026-12-16）

- **FUA 通道（route A，零 ABI，默认关）**：`Parameters\FuaCommit`（默认 0）；只对提交点单扇区写
  （主总账 LBA 65536 / 副 `d->ledger_sec_lba`）且 `WriteThroughSupported==2`、总线 ∈ {3 Ata,11 Sata,17 Nvme}
  时在下一层 IRP 栈置 `SL_WRITE_THROUGH`。读数 `FuaOn / FuaWrN / FuaSkipN / FuaWrLba`。
- **断电恢复**：`ShutdownSeen` 探针（控制设备 `IRP_MJ_SHUTDOWN`，只落键）；降级挂载用户可见告警
  `MountDegradedAlert`（`IoWriteErrorLogEntry` 既有通道）；重放失败降级只读受 `Parameters\AllowDegradedRo`
  （默认 0）控制，降级时 `MountDegradedRo=1`。
- 细节与读数：`docs/TASK203-DURABILITY-LANDING-2026-12-16.md`。


## b1366 预测机自学习 P0 + H-264 修正（2027-01-01）

- 本体在 40 层（`predict.c` / `file.c`）：H-263 P0 去 quiet/throttle 自锁、20 特征、per-flow 2-bit 置信、PHT u-bit+aging、ahead/预算在线 utility、角色软化；H-264 stage 前缀部分命中 + 读粒度对齐（`len_floor`）+ dbuf 覆盖抑制，解 64K 读「4K 探针永 waste→backoff 自锁」。
- 驱动侧仅 diag 观测（16 L2 + 12 学习键，names=2124）：无 ktbl/ABI/默认 flags 变更；默认 `STFS_PRED_ENABLE=1`、`STFS_PRED_FLAGS_DEFAULT=0x1FF`、`WritePrep=0`（b1366 当时口径；**H-268 起 `WritePrep` 默认 1**）。
- **task-277（b1373）**：L2 app Markov t1/t2 满表改 LRU 淘汰（修复匿名镜像饱和后新序列 AppPred 0 prefetch 的确定性饥饿）；结构 padding 复用，尺寸不变。
- **task-278（b1376，含 b1375 蓝屏修复）**：`StfsWinCreateLeafEx` 两处 open 构造（新建 `cfop` / 已有文件 `fop`）填 `image_hash`：`PsGetCurrentProcess()+PsGetProcessImageFileName()` 取最多 15 字节做 32 位 FNV-1a + 固定盐（空/0→0，0 保留匿名镜像槽），CREATE 为 IRP 同步派发即在调用者进程上下文；L2 `stfs_io_hint_t` / 读写 options 的 `io_hint` 本轮未接（设计 §7.6.5 预留，L2 只需 open options 的 `image_hash`）。驱动依赖面表由 `verify/gen_driver_dep_table.py` 重生成。app_file 8 槽满改为 grace=64 tick 新进入者保护 + 年龄衰减效用打分（cap 24 / W 4），保留 predp1 H 的 CONFIG 角色保留语义。 **b1375 实测**：`PsGetProcessImageFileName` 在 WDK 10.0.26100 km 头无声明，`-Wno-everything` 下被隐式当 `int` → 返回指针截断成 32 位，首次非匿名 open 即 0x50（`StfsWinImageHash+0x68` 的 `cdqe`）；b1376 补显式原型 + `drvbuild.py` 加 `-Werror=implicit-function-declaration`（顺带补 `ObReferenceObjectByName`/`RtlValidAcl`/`StfsWinVolCanWrite` 声明）。
- **task-279/280 审计修复（b1377）**：① `app_clock` 是 uint32，回绕后 raw LRU 比较会反向——`app_image_get` / `app_file_get` / `app_t1_update` / `app_t2_update` / `app_head` 淘汰统一改无符号年龄差（`app_tick_age = now - then`），tie-break 取真最旧；② `app_file_get` 的 util/eff_age/score 改 int64 求和后再 clamp，修大计数溢出与 `age-64` int32 下溢；③ `stfs_pred_write_locality` 补 `stfs_pred_stream_is_live`，与 `write_window` 同口径；④ 新增 `predappwrap` 回归（回绕/溢出/tie-break/新转换）。不改阈值、默认 flags/ABI/diag 键。
- **task-282（b1378）**：① `app_file` 8 槽淘汰加角色保护：`STFS_APP_FILE_ROLE_GRACE_TICKS=256`（role 条目用更长 grace，非 role 维持 64）+ `STFS_APP_FILE_ROLE_CAP=4`（满槽且 valid role 数 >4 时受害者只在 role 条目中按原 score/tie 选，否则全部条目）——旧 CONFIG 不再约 116 tick 被 20 个新文件逐掉，同时 8 个旧 role 占满时新文件最多同时留 4 个并累积角色（新增 `predrolecap`：1 CONFIG+20/40 新文件存活、8 fresh role→4 新留存/4 旧逐、rolefillnew 8 轮 RoleConfig+4、age=10000 旧 role 仍被逐）。② `app_head` 2 槽增 `uint32_t image_hash`（填 `stfs_meta_file_head_t` 前对齐 padding；`stfs_app_head_t` 仍 2152 B、pred 225136 B / opaque 3117312 B 不变）：满槽优先逐同 image 的最低 util/最旧，无同 image 再全局；victim 未用/浪费的 misses 记到 victim head 所属 image 的 app_file 条目（不再记当前预测 image）；prefetch 成功写 tag（新增 `predheadimg` 回归）。③ `file.c` 卫生：ioctl `fbuf` 入口 memset、`app_head_get` 命中后 `got` 尾清零；driver `StfsWinVolCanWrite` 前向声明注释行号 9204/9841→9214/9851。不改阈值/默认 flags/ABI/diag 键。
- **H-265（b1367）**：`stfs_pred_stage_take` 部分消费后 `e->data` 基址未前移（重放旧前缀）→ 加 `data_off` 字段修正 + predlearn I/J 复现用例。
- 细节：`docs/PRED-TUNING-2027-01-01.md`、`docs/RULINGS-ARCHIVE.md` R-36。
