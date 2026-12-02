# windows-driver — StFS 的 Windows 内核兼容层

这是 StFS 在 Windows 上的**内核侧入口**：一个文件系统驱动（`.sys`），把 Windows 的
FSD/IRP 语义转译成 StFS 的公开核心 API。它与仓库里 `A0-Windows集成层`（用户态
Win32→核心的进程边界）是**两件事**，不要合并理解。

## 0. 立场（协调口径，改代码前先读）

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


## 0b. ⚠️ **驱动绕过公开 ABI**（2026-11-11 裁定；改这一层之前必须读）

**一句话**：本驱动**不经过** `stfs.h` 的公开 ABI 表（`stfs_api_v1_t` / `stfs_query_interface`），
而是直接 `#include` **6 个包根头**、直接调 **44 个包内符号**。这是当前事实，不是设计。

| 事实 | 证据（`windows-driver/stfs_win.c`） |
| :--- | :--- |
| include 的是包根头，不是公开 ABI 表 | `:116-125`：`stfs.h`、`safepath.h`、`storage.h`、`meta.h`、`stfs_block_alloc.h`、`journal.h`（+ 自 2026-11-11 起 `stfs_winmap.h`，那是 A0 的公开头，见 §0c） |
| 公开取表入口在驱动里 **0 命中** | `grep stfs_query_interface windows-driver/stfs_win.c` = 0 |
| 包内符号 44 个 / 约 100 个调用点 | 逐条表见 `handoff-2026-11-11/blocks/drv-win.md` **附录 A**（分 3 组：句柄槽 4 / 日志桥 7 / 分配器宿主面 14 / 已在表 19） |

**还差哪几类才可能全量走表**（三类，全部已在 `drv-win.md` §5 作为 API 需求上报）：

1. **per-volume 缓冲供给**（`stage_memory` / `obj_scratch` / `cluster_scratch` / `cache_memory` / `slots`）
   —— `stfs_volume_open_options_t`（`stfs.h:905-927`）只有 `ctx_storage/ctx_size/host_alloc`，
   驱动只能把 40 层的 `stfs_meta_context_t` 结构**自己填**（`stfs_win.c:3350-3365` 一带）。
2. **句柄槽面**（`stfs_meta_slots_attach/slot_alloc/slot_of/slot_free`，24 个站点）—— 表里没有任何成员。
3. **日志桥 + 分配器宿主面**（`stfs_journal_*` 5 个、`stfs_meta_journal_*` 2 个、`stfs_blk_alloc_*` 11 个、
   `stfs_st_flush/cluster_is_bad/geometry_default`）—— 表里只暴露了 `host_alloc` 三函数，不够。

**收口路径（三段，只增不减）**

| 段 | 做什么 | 前置 |
| :--- | :--- | :--- |
| ① | 表里**已有**的成员（`volume_*/file_*/dir_*/safepath`，15 条）改走 `stfs_query_interface` | 需求 R1（缓冲供给字段）先落地 |
| ② | 缺的三类进表或进新的 `stfs_kernel_v1_t` | 设计裁定：槽/日志/分配器宿主面属**内核生命周期**，塞进公开 `stfs.h` 会把库的内部策略变成对外契约 |
| ③ | 驱动 `#include` 收敛到 `stfs.h` + 平台头 | ①② 完成 |

**纪律（现在就要守）**：在 ①②③ 完成之前，**禁止**在本层新增对包根头的使用；需要新能力 ⇒
报 API 需求（让库做），不许"先 include 再说"。这一条就是 CEMENT-FLOW 铁律 1/2 的落地形式。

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
* **卷身份的单一判据是总账魔数** `STFS_LEDGER_MAGIC`（`"STFSLDG1"`，
  `stfs_disk_layout.h` 静态断言 `0x3147444C53465453`），位于**分区相对
  LBA 65536**（`STFS_LAYOUT_LEDGER_PRIMARY_LBA`）。它由包 20 的 `ledger_parse`
  读取 → 本层**只调用它**，不自己读扇区判魔数。


## 1b. 并发与跨进程契约（裁定 8-L1，维护者 2026-11-11）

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

`REPO` 由脚本自身位置推导（`windows-driver/` 的上一级），所以**任意工作树/克隆都能直接跑**，
不需要改路径。构建产物落在仓库之外（默认 `F:\Workspace\.tools\drv-out\stfs.sys`，
可用 `STFS_TOOLS` / `STFS_DRV_OUTDIR` 覆盖），避免把构建垃圾混进版本管理。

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
> 「只能读一次」的注释同样是旧的（属 verify 写入域，已报 维护者）。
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
  walk 的 `leaf` 而非 path 首段；父槽所有权移交 FCB）；`FileDispositionInformation[Ex]` →
  **只置 FCB `pending_delete` 标记**（Windows 语义：墓碑在 CLEANUP 打）。前两类闸 `can_write`；
  后两类是元数据操作，只闸 `journal.bound`。
* `IRP_MJ_CREATE` 的 `FILE_DELETE_ON_CLOSE`：与删除标记**同一语义、同一 CLEANUP 出口**；
  卷根/相对目录打开没有名字（`name_len==0`）⇒ FCB 分配前如实 `STATUS_INVALID_PARAMETER`。
* `IRP_MJ_CLEANUP`：`pending_delete` 置位 ⇒ `stfs_meta_dir_remove_subject`（按**主体**删，不是按名字 ——
  按名字删会在「别人改名 + 同名重建」时删错对象，那是 task-26 的**已修**缺陷）。
  ⚠️ **更正（2026-11-11）**：本句此前写「完整墓碑 + 属性槽清零」，**在默认配置下不成立**：
  40 层回收站**默认开启** ⇒ 实际走 RECYCLE 标记（保留名字/主体/属性槽、**不释放簇**），
  只有显式关闭回收站才走 TOMB。而驱动**既没关也没接 sweep** ⇒ 30 天宽限永不执行、删除不归还簇
  （已登记：`handoff-2026-11-11/blocks/drv-win.md` D-26 / `AUDIT-WIRING` #6）。
  目录非空 ⇒ `STATUS_DIRECTORY_NOT_EMPTY`、已删 ⇒ `STATUS_OBJECT_NAME_NOT_FOUND`，
  **如实回给 `CloseHandle` 调用方**，不吞。
* `IRP_MJ_FLUSH_BUFFERS` / `IRP_MJ_SHUTDOWN` → `stfs_meta_volume_flush(vol, 1, &fr)`
  （→ 30 层 `stfs_st_flush`）；出参**必须非 NULL**（库把 NULL 当 `INVALID_ARG`）。
  只读挂载如实成功且**不碰库**。

**如实登记的库侧限制（写路径，见 §8 F17/F20）**：`stfs_meta_dir_remove` 成功即释放该主体
**全部**句柄槽 ⇒ 同一文件的其他打开句柄在删除后由库单方面失效（本层清自己的 `owns_slot`/`handle`
防双还，但**不假装** Windows"最后一句柄关闭才见墓碑"）；`stfs_meta_dir_rename` 的 `on_conflict`
只支持 FAIL、跨子卷未落地 ⇒ `ReplaceIfExists`/未知 Ex 标志如实 `STATUS_NOT_SUPPORTED`。

**本版新接线的面（全部调共享核心，本层只做 Windows 侧适配）**：

* `IRP_MJ_CREATE`：**真解析路径** —— 逐级 `dir_enum`（**经公开 ABI 表**）定位中间目录（各取一个
  DIR 槽句柄，`stfs_meta_slot_alloc` —— 槽面**尚未进表**，见 §0b），末分量交 `file_open`（**经公开 ABI 表**）。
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
  （只读卷上脏位物理上写不下去）；`FSCTL_IS_VOLUME_DIRTY` **如实**回盘上 `vol_attrs` 里的
  `STFS_VOLATTR_DIRTY_FROM_CRASH` 位（`stfs.h:394`），不是"永远干净"。

**内核内存记账（必须如实计入，别写成"零成本"）**：每挂载一个卷，本层用
`NonPagedPool` 分配五块（都用池标签 `'StFS'`）：

| 缓冲 | 大小 | 4 KiB 簇 | 64 KiB 簇 |
| --- | --- | --- | --- |
| `stage_mem` | `STFS_META_STAGE_BYTES(payload)` = 640 × payload | 2,616,320 B ≈ **2.5 MiB** | 41,937,920 B ≈ **40 MB** |
| `obj_scratch` | `STFS_META_OBJ_SCRATCH_BYTES(payload)` = 128 × payload | 523,264 B ≈ 0.5 MiB | 8,387,584 B ≈ **8.4 MB** |
| `cluster_scratch` | `cluster_size` | 4 KiB | 64 KiB |
| `cache_mem` | `STFS_ST_BITMAP_CACHE_SLOTS` × 1024 = 8 KiB | 8 KiB | 8 KiB |
| `slots` | `STFS_WIN_SLOT_CAP` × `sizeof(stfs_meta_handle_slot_t)` | 1024 × **128 B** ≈ **0.125 MiB** | 同左（与簇大小无关） |

即 4 KiB 簇约 **3 MiB/卷**，64 KiB 簇约 **48 MiB/卷**（`payload = cluster_size − 8`，
`STFS_STORAGE_CLUSTER_HEAD_BYTES = 8`）。分配失败 ⇒ `STATUS_INSUFFICIENT_RESOURCES`
（诊断 `PoolAllocFail`），**不静默降级到一半缓冲**。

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
各自升级都行，只要接口不变。以下是本轮**实证**发现的、需要**设计裁定归属**的问题：

| # | 发现 | 证据 | 本层的处置 |
| --- | --- | --- | --- |
| F7 | `stfs_dir_entry_t::class_` 的**值域与头文件声明冲突** | 实现写 `dir.c:704`：目录 = `1u`、文件 = `0u`（`dir.c:512`/`dir.c:1325` 同）；`tools/stfs_use.c` 全篇 9 处按 `class_ == 1u` 判目录。而头文件把它声明为 `stfs_file_class_t`，那里 `REGULAR = 1`、`DIRECTORY = 5`；`STFS_FILECLASS_*` 实际只被 90 包检测用到 | 按**实现约定**（0=文件/1=目录）判，并在代码里写明冲突；不自行改库 |
| F8 | 暂存区是**每卷一份的共享缓冲**，条目名是**借用指针** | `meta.h:729`（"下一次同卷调用会覆盖名字"）；`stfs_use.c:1255-1258` 也是调用方提供 | 库调用一律在 `lib_lock` 下**串行**；借用指针在释放锁前拷走 |
| F9 | 库**没有**"打开已存在目录"的公开 API | 只有 `stfs_meta_file_open`（文件） | 用公开的 `stfs_meta_slot_alloc(vol, STFS_META_SLOT_DIR, …)`（`stfs_use.c:1546` 范式）；`attrs_slot`/`has_parent` 填不了；RW 挂载下目录对象的基本属性写如实 `STATUS_INVALID_HANDLE`（S4-C2：库无目录 attr 记录，与 D37 同口径） |
| F10 | **无逐段 extent 查询** ⇒ Windows 的 `FSCTL_GET_RETRIEVAL_POINTERS` 无法如实实现 | `stfs_meta_file_ioctl` 只给 `FILE_EXTENTS` 的 `[runs][block_count]` 一对 | 该 FSCTL 暂不实现（不编映射表） |
| F11 | `stfs_meta_ledger_commit_t` **没有 `vol_attrs` 通道** | 提交结构字段清单 | `FSCTL_MARK_VOLUME_DIRTY` 只能如实拒绝（只读卷本就写不下） |
| F12 | 50 包是**恢复日志**、不是 USN 日志；`stfs_meta_event_*` **无生产者** | `meta.h:1000-1005` | 变更通知只能由本层自己记账（未开始） |
| F13 | `drvbuild.py` 的 `PKGS` 缺 **A0**（`stfs_winmap.h` 属 A0） | `drvbuild.py:34-35` = 20/30/40/50/70 | 要调 A0 的映射函数就得先补进 `PKGS`（待裁定：镜像语义 or 加包） |
| F14 | `stfs_dir_entry_t` **只有 `modified_ns`**，没有 created/accessed，也没有 `alloc_bytes` | 结构字段清单（8 处字段） | 枚举里创建时间/访问时间/分配大小**如实置 0**（不编造）；写侧 `stfs_meta_file_set_attr` 已有 created/accessed 通道（S4-C2），**枚举读侧仍缺** ⇒ 本判维持 |
| F15 | **没有按名直接查找的公开 API** ⇒ 按名查找只能逐页扫 | `meta.h:730`（一页只读一个块、`max_entries`>0）；`stfs_meta_dirview_find` 是**内存视图**的查找，不是盘上查找 | `Create` 每次扫页（目录大时是 O(n) 次页读）；如实记账，不假装有索引 |
| F16 | `patch_pe` **清掉了 `LoadConfig` 表却留着 `GUARD_CF`（`DllCharacteristics & 0x4000`）** ⇒ 名义上 CFG 保护开启、实际没有加载配置表 | `windows-driver/drvbuild.py` 的 `patch_pe`（清 `IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG`，因为链接出的 LoadConfig 目录在签名后会指向越界的旧偏移）；`verify/drv_image.py` 判据集**不含**该条，只打一条「非计数提示」 | **不动补丁**（本层是窄只读路径，CFG 表存否不改变行为）；登记待设计裁定 |
| F17 | `stfs_meta_dir_remove` 成功即释放该**主体**的**全部**句柄槽（不只是调用方那一只） | `dir.c:899-911`；S4-C4 实证：删除成功后 FCB 必须清 `owns_slot`/`handle` 防双还 | 本层如实照办并登记：同一文件的**其他**打开句柄在删除后由库单方面失效 ⇒ **不假装** Windows"最后一句柄关闭才见墓碑"的语义；墓碑由 CLEANUP 执行，`CloseHandle` 拿得到失败码 |
| F20 | `stfs_meta_dir_rename` 的 `on_conflict` **只支持 FAIL**，跨子卷重命名未落地 | `dir.c:1052`；S4-C3 实证 | `ReplaceIfExists`/未知 Ex 标志 ⇒ 如实 `STATUS_NOT_SUPPORTED`（不假装能覆盖）；目标已存在 ⇒ `OBJECT_NAME_COLLISION`；本工具链 WDK 头早于 RS1 ⇒ 按 MS 布局镜像 `FILE_RENAME_INFORMATION_EX_WIN` + 三个 `FILE_RENAME_*` 常量（`#ifndef` 守护，值取公开定义） |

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
| `MountPtSymFirst4` / `MountPtDevFirst4` | 两段名字前 4 字节（WCHAR 原样）⇒ 一眼看出是不是 `\??\` 与 `\Dev` |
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
但卷名没真正发布，属于"挂载管理器不对外发布"；若 `MatchSym0=0x003F005C`（`\??\`）且 `MatchLnkRc=0`，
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

**可数判据**（别用印象）：`python windows-driver/abi_baseline.py --expect-max 0 --explain`
⇒ 起点 58 站点 / 现在 **8 站点 / 4 个符号**，**全部是设计允许的**（A0 的 `stfs_win_*` + 公开入口
`stfs_query_interface`）⇒ **绕过公开 ABI 的直连 = 0**（2026-11-13 实测，不是估的）。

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

### B5（"驱动零包内头"）：**已归零**（2026-11-13）；下面三条是清零之前的"别误会"

> 归零只证明**依赖消失**，不证明"搬对了"——后者靠 §0d 的真机证据，那部分仍然缺。

**① 直连已到 0**（`python windows-driver/abi_baseline.py --expect-max 0 --explain` 可复核：
8 个 `stfs_*` 直连**全部**是设计允许的 —— A0 的 `stfs_win_*` + 公开入口 `stfs_query_interface`；
曾经的债务 `stfs_journal_replay_timed` 与 `stfs_sp_crc32c` **都已进表**：
前者走 v1.24.0 的 `journal_replay`，后者走 v1.22.0 的 `crc32c` 成员）。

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

**判据来源**：两种状态码与语义都是公开的（`ntstatus.h` / MS Learn）——只读走 `STATUS_MEDIA_WRITE_PROTECTED`、
卷脏走 `STATUS_FILE_INVALID`；我们按"只读 ≠ 坏盘"分成两个出口。

**为何不合并成一个码**：在只读卷上报“文件坏了”会把排查方向带偏（去查盘/查 chkdsk，而不是查只读状态）。

### 2. `read_only` 只有一个真源、两条出口，不加第三出口

- 真源：`g_rw_writable_open`；
- 出口①：`FileFsAttributeInformation.FileSystemAttributes` 里的 `FILE_READ_ONLY_VOLUME`；
- 出口②：写路径的 `STATUS_MEDIA_WRITE_PROTECTED`；
- **`FSCTL_IS_VOLUME_DIRTY` 里不体现 read_only** —— 那个 FSCTL 只回答“要不要检查”。

### 3. `needs_replay` 不另立“脏”位

OS 只认“这卷要不要检查”一个概念，不认“坏了”与“需重放”的区别。二者合成
`FSCTL_IS_VOLUME_DIRTY` 的一个布尔；新位 OS 不读，等于自造只有我们看得见的字段。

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

### G-1 不支持内存映射（无节对象）—— **已知用户症状，不是理论缺口**

- **症状（用户级，2026-12-01 实测）**：
  - `certutil -hashfile D:\t2.bin SHA256` → **0x800700C1**
  - `findstr /c:x D:\t2.bin` → **「不能创建文件映射」**
  - 影响面：杀毒扫描、安装器校验、索引/备份工具（普遍先 `CreateFileMapping` 再读）。
    用户看到的是"这块盘坏了"，而不是"这个功能没做"。
- **根因**：本层**不提供节对象** —— 文件对象上没有 `SectionObjectPointer`。
  这是**刻意的决定**（`CreateBody` 内，注释原文）：

  > 本层不做缓存 / 不支持内存映射（如实标注）：无 FCB 头 ⇒ 不设 SectionObjectPointer，
  > 并在 README 的"未实现"里列明。**不给 MM 一条会踩空的路径。**

- **为什么当年不提供**：只设一半比不设更糟 —— MM 一旦看到 `SectionObjectPointer` 就会走节对象 +
  paging 读；若关闭/删除/截断路径没有配套清理，就会留下"映射还活着、文件已删"的悬挂。这个理由今天仍成立。
- **纠正一个曾经的错误理解**：不能靠"加两个 IRP major"来修。
  `IRP_MJ_ACQUIRE_FOR_SECTION_SYNCHRONIZATION` 的值是 `(UCHAR)-1`（0xFF），
  而 `IRP_MJ_MAXIMUM_FUNCTION = 0x1b`（28 槽）⇒ **物理上放不进 `MajorFunction[]`**；
  它属于 **FastIoDispatch** / **FS_FILTER**（`ntifs.h:19932 FS_FILTER_ACQUIRE_FOR_SECTION_SYNCHRONIZATION`），
  与 minifilter 的 `fltKernel.h:205` 同名不同物。

#### 要修需要什么（独立任务，不在常规提交里做）

| # | 改哪 | 为什么 | 代价 / 风险 |
|---|---|---|---|
| 1 | `STFS_WIN_FCB` 加 `SECTION_OBJECT_POINTERS Sector;` | MM/Cc 需要稳定的节对象指针容器 | 结构体变大 ⇒ **切片夹具的手抄镜像要同步** |
| 2 | `CreateBody` 成功后 `fo->SectionObjectPointer = &f->Sector;` | "能不能建节"的唯一开关 | 小；但所有失败路径必须清回 NULL |
| 3 | paging 读安全化（MDL 分支不碰用户缓冲、EOF 补零、短读语义） | paging 读由 MM 驱动 | 中等：要逐条过 READ 出口（含 `allow_partial`） |
| 4 | 关闭 / 删除 / 截断时清空并作废节（必要时 `MmFlushImageSection` / `CcPurgeCacheSection`） | 否则映射活着时删文件 ⇒ 悬挂 | 中等，且碰"读/删/截断"语义 |
| 5 | （可选）`FastIoDispatch` 填 `AcquireFileForNtCreateSection` / `ReleaseFileForNtCreateSection` | 并发建节的串行化 | 小 |

- **成本判断**：1+2 是 10 行量级；**3+4 才是真成本**，合计半天到两天，且会碰读/删路径。
- **硬纪律（写在这里防止以后有人只做一半）**：**1+2 不许单独落地**。只设 `SectionObjectPointer`
  而不做 3/4，等于把"安全的不支持"变成"**不安全的部分支持**"，比现在糟。
  1+2+3+4 必须同一提交（或按 3/4 先行的顺序分两个提交），同一轮判据。
- **判据（B 立项）**：① `certutil` 哈希 = `0776105B…`；② `findstr` 不报映射错；
  ③ `type` / `copy` / `.NET` 三方不回归；④ 门禁全绿；⑤ **映射活着时删文件不崩**（专门验 4）。
- **排查戒律**：看到 `certutil` 失败，**不要**去查文件系统、不要改读路径 —— 先确认是不是这条（不支持 mmap）。
