# 包 70（文件块与分配）· README

> 状态一句话：包 70 是 StFS 一期机械盘侧的**文件块与分配**模块；`AC-70.1` ~ `AC-70.16`
> 全部落地（批 70-A 预留分档/增长三档 → 70-B 删除即时回报/批量回收/延迟释放 →
> 70-C/70-D 分配与封块 → 70-E 整理与预留回收 → **70-F 有状态空闲空间分配器**）。
> 批 70-F 起本包从"纯判定层"升级为**空闲空间的唯一权威**（有状态，但**状态不落盘**：
> 零格式改动、零迁移成本；几何 / 总容量 / 状态表内存全部由**调用方**给）。

## 1. 本批（70-F）范围：**有状态空闲空间分配器**

- 规格：`决策-有状态分配器.md`（`AC-70.15` / `AC-70.16`）。
- 机制：
  - **调用方给值**：`stfs_blk_alloc_options_t` 里给 `total_clusters` / `first_cluster` /
    `cluster_size` / `scratch`（状态码表，**每簇 2 bit**，容量公式
    `STFS_BLK_ALLOC_SCRATCH_BYTES(n)`）/ 坏道判据回调；上下文大小由
    `stfs_blk_alloc_ctx_bytes()` 回答 —— 本包**不定义**几何/容量常量，也不做兜底默认值。
  - **重建严格受限**：`init` → `note_extent`（区间越界/重叠 ⇒ 报错且**无部分效果**）→
    `seal`（**独立重数**守恒自查 + 坏道**逐簇**先验否决）；**未 `seal` 一律 `NOT_READY`**，
    绝不发未重建的簇。坏道判据"查不到"时**不得当"好"**：未授权即 `BAD_CLUSTER` 且一字不改；
    显式授权（`STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD`）才降级，且降级在 `diag.degraded_no_bad`
    里**可见**（可读留痕，不静默）。
  - **三态语义**：`reserve` ⇒ 已发出（可 `release`）；`hold` ⇒ **保留**（占用但**不发出**，
    `states` 一律报"已用"）；重建登记的既有占用 ⇒ 既不发也不可 `release`，回收走
    `hold`+`unhold` **授权通道**（§8.3"标回已用"的宿主侧形态）。
  - **零依赖**：`includes=[]`、`link_only=[]`；新代码不 include 其它包头、不调 OS/磁盘。
- **同批落点（工具侧真实消费者）**：`tools/stfs_use.c` 的**位图替身已删除**，宿主五件套
  （`alloc_clusters`/`free_clusters`/`query_states`/`space_used`/`now_ns`）全部改接到本包；
  新增操作面 `alloc <info|states|check>` 与 `defrag <path>`，`reclaim [path]` 改走授权通道。

## 1.1 前序批次（已在库内，逐条 `[x]`）

- 70-A（`AC-70.1` ~ `AC-70.5`）：**预留分档 + 增长三档决策** —— 小文件预留取**绝对值**
  （≥ 64 KiB，不按比例）；增长三档：预留内就地 / 占用间隔 / 按调用方 `WriteMode`（不自升级）；
  迁移时正确回报 `migrated` / `new_subject`。**写模式词汇不自造**（`stfs_blk_write_mode_t`
  与冻结 API 逐值等同，由 `STFS_BLK_LOCK` 双向钉住）。
- 70-B（`AC-70.6` ~ `AC-70.8`）：删除**即时只标记**（不遍历子树）+ **按 extent 批量**回收 +
  延迟释放状态机；分配**只从"空闲"取**（绝不用延迟释放簇）。
- 70-C/70-D（`AC-70.9` / `AC-70.14`）：常规写入不越**紧急保留**线（95% 即 `NO_SPACE`）；
  **封块**两条触发路径（日志区阈值 / 子文件夹数超限）正常返回成功。
- 70-E（`AC-70.10` ~ `AC-70.13`）：迁入路径**写序 = 源顺序**且不调用整理（天然紧凑）；
  整理的两动作**先更新偏移、后释放旧块**（+ 逐点中断自洽）；**可引导卷上内核文件不迁移**
  （闸门不可被调用方关闭）；预留回收需**时间 ∧ 使用率**两条同时满足。

## 2. 文件清单

| 文件 | 职责 |
| :--- | :--- |
| `stfs_block_alloc.h` | 公开头（本包唯一对外面）：状态码、写入模式、预留/增长判定结构、整理与紧凑化、预留回收双条件，以及**批 70-F 的有状态分配器**（`init`/`note_extent`/`seal`/`reserve`/`release`/`states`/`space`/`diag`/`hold`/`unhold` + 容量公式 + 编译期锁定 `STFS_BLK_LOCK`）。 |
| `alloc_internal.h` | 分配器的**内部**头（不对外）：上下文布局、每簇 2 bit 的状态码（FREE/USED/RESERVED/HELD）、内部区间校验。 |
| `reserve.c` / `grow.c` | 预留查询（小文件绝对值档，不按比例）与增长三档判定；失败不写结果区（无迁移副作用）。 |
| `free.c` / `alloc.c` | 删除即时标记 + 按 extent 批量回收 + 延迟释放状态机；分配只取"空闲"。 |
| `block.c` | 封块判定（日志区阈值 / 子文件夹数超限）与紧凑化度量 `stfs_compact_tail_gap`。 |
| `defrag.c` / `reclaim.c` | 块级整理的顺序闸门 + 逐点中断自洽；预留回收的**时间 ∧ 使用率**双条件。 |
| `alloc_state.c` | **批 70-F**：上下文尺寸/初始化/记账/`seal`（守恒复算 + 坏道先验否决）/`states`/`space`/`diag`。 |
| `alloc_run.c` | **批 70-F**：候选段判定与 next-fit 扫描（坏簇整段跳过并记账）、`reserve`/`release`/`hold`/`unhold`。 |
| `test/test_reserve_grow.c` | 70-A/70-B 用例（`case_ac_70_1` ~ `case_ac_70_9`，各带负对照/边界）。 |
| `test/test_block.c` | 70-D 用例（`test_ac70_10` / `test_ac70_14`）。 |
| `test/test_defrag_reclaim.c` | 70-E 用例（`test_ac70_11` ~ `test_ac70_13`）。 |
| `test/test_allocator.c` | **70-F 用例**（`test_ac70_15` / `test_ac70_16`）；逐条打印 `AC-70.<n> PASS/FAIL` 与汇总行 `checks=<n> fails=<n>`，失败返回非零。 |
| `build.py` | 构建适配器：只声明 `SPEC`（sources / headers / tests / uefi_sources / AC 区间 1~16 等），六阶段构建与静态检查在共享库 `verify/stfs_pkg.py`。另含本包**阶段 0**（同机相对口径机器化，见 §7）。 |
| `verify_freeze.py` | 冻结前机械核验：复用 `build.py` 的同一份 `SPEC`，核对 `FREEZE.md` 要点与开发包「实现状态」`[x]` 区间。 |

## 3. AC 覆盖表（本批 70-F）

| AC | 用例函数 | 它为什么会红（负对照 / 边界） |
| :--- | :--- | :--- |
| `AC-70.15` | `test/test_allocator.c::test_ac70_15` | `seal` 之前 `reserve` 必须 `NOT_READY`（少这道闸门 ⇒ 实测红）；记账区间越界 / 重叠必须报错且**无部分效果**（0x5A 哨兵）；`seal` 的守恒必须**独立重数**（拿实现自报的数 ⇒ 不成立）；坏道"查不到"未授权必须 `BAD_CLUSTER` 且一字不改；坏簇整段跳过并记账；next-fit 顺序优先 + 回绕。 |
| `AC-70.16` | `test/test_allocator.c::test_ac70_16` | `hold` 后该区间 `states` **必须**报"已用"、`reserve` **必须**跳过它（报空闲 / 发到保留区 ⇒ 实测红）；对已保留区间 `release` ⇒ `NOT_HELD`；`unhold` 后必须**真的可复用**；重建登记的区间回收必须走 `hold`+`unhold` 授权通道，且 `STATE` 之后计数不得变化（不部分生效）。 |

## 4. 复现命令

```
python 70-文件块与分配/build.py                # 六阶段 + 逐条 AC 标记（本包 114 项检查 / 0 失败）
python 70-文件块与分配/verify_freeze.py        # 冻结前机械核验（含 meta 仓实现状态 [x] 区间）
```

整包门禁另含：

```
python verify/check_deps.py
python verify/quality_scan.py
python tools/build_stfs_use.py        # 工具侧接线（宿主五件套 → 本包分配器）
python tools/use_e2e.py               # 设备承载模式端到端（含 alloc/defrag/reclaim 触发面）
```

## 5. 未具备清单

| 项 | 状态 | 未具备原因 / 依赖 |
| :--- | :--- | :--- |
| `AC-70.1` ~ `AC-70.16` | 已具备 | 逐条 `[x]`（本包 `build.py` 阶段 3 核对逐条标记；开发包「实现状态」同表）。 |
| 跨会话**精确**重建 | **卡点已消除，实现待做** | 原卡点 = 拿不到"文件数据链的簇区间"（40 的 `STFS_META_IOCTL_FILE_EXTENTS` 只回 8 B `[runs][block_count]`）。**批 R1-v1退役**把内嵌 `next_blk` 的旧数据链从格式里退役 ⇒ 块序的唯一真相是**位置映射**，而映射本来就有公开读面（`stfs_meta_file_map_load`）⇒ **不再需要新增 40 公开面**。工具侧**当前仍是保守重建**（`[0, 水印)` 一律记为已用）——换成精确重建是紧随其后的一件，**本批不宣称已换**。 |
| 只读挂载下的**整卷**坏道判据 | ✅ **已闭合** | 30 层收口（`30-存储抽象层/FREEZE.md` §7、`README.md` R-9）：淘汰脏片时"落盘被拒且原因为**只读/写保护**"⇒ **照样淘汰 + 可见计数**（`stats.bitmap_evict_unpersisted` + `bitmap_needs_rescan`）⇒ **仍用 8 槽**达成 `查不到 0 簇` / `degraded=0` 常态。负对照（可写挂载 + 介质写超时，**非**写权限类错误）仍原样抛错、计数不增长。工具侧的 `ALLOW_UNKNOWN_BAD` 仍**照常存在**（只在判据真的查不到时才出现；本批之后常态下不再触发）。 |
| `AC-70.11` 的真实接线 | ✅ **已闭合** | 新增实测入口 `stfs_defrag_block_wired()` + 两个可见结论码（`NOT_WIRED=15` / `OFFSET_MISMATCH=16`，fail-closed：实测未成立一律不释放旧块）；工具侧 `defrag-journal` **真用 50 的公开读面**（`stfs_journal_head_read` + `stfs_journal_entry_read`）读父条目 `child_cluster` 作实测值。旧面 `stfs_defrag_block()` ABI 一字不动，但结果里带 `offset_self_reported` 标签。见 `FREEZE.md` §7.4。 |

## 6. 边界（权属）

- **簇几何 / 块几何 / 容量换算 / LBN 换算归包 30**；本包**不定义**任何几何常量，
  只在入参里接收 `cluster_size` 与容量类参数，并仅用它做对齐。
- 批 70-F 起：**已分配/空闲的唯一权威在本包**（40 只记"对象 = 首簇 + 簇数"；
  30 的位图只答"坏道"）；本包仍**不落盘**，状态由调用方每次按盘上真相重建。
- 落位动作经包 40 公开头（`storage.h` / `meta.h`）调用；日志可见性经包 50（`journal.h`）。
- 本包不复制 20/30/40/50 的推导公式、结构体或几何常量。
- 实机红线：不打开 / 不写入物理盘或真实卷；写入面仅限工程目录下的镜像、内存夹具与 QEMU 客户机内部。

## 7. 同机相对口径（`AC-70.6` / `AC-70.10`）—— **不可跨机比较**

> 裁定与留痕见 `FREEZE.md` §7.2（`W4`）。本节是**口径的对外表述**，防止它将来被当成绝对阈值。

| AC | 判据形态 | 口径 |
| :--- | :--- | :--- |
| `AC-70.6` 删除即时回报 | **比值 + 规模无关性** | `T_del * 10 <= T_trav`（同一次运行内的两个量），且 `T_del` 在 5000 / 50000 两规模下增长 ≤ 2 倍。打印出的 `T_del=0.015us …` 是该次运行的**实测值**，不是判据上界。 |
| `AC-70.10` 迁入路径紧凑 | **相对基线的比值 + 上界** | `mig_frag <= base_frag / 5`，`base_frag` 取**同一次运行内**的对照路径碎片率。打印出的 `mig_frag=0, base_frag=1133` 是实测值，不是判据上界。 |

**两处被比较的量必须在同一次运行内取得；跨机器 / 跨负载 / 跨构建的绝对时间或绝对碎片率比较不构成本包判据。**

机器防线（**将来新增绝对阈值会红**）：

```
python 70-文件块与分配/build.py --self-test        # 合成违规 8 例，检测器必须全过（有牙）
python 70-文件块与分配/build.py                    # 常规构建时自动跑阶段 0
```

---

## 8. B10 追加：搬动脚印（生产面 ＋ 内存面）与冷却闸门（**只追加**）

> 阅读口径：§1~§7 **逐字保留**（含 §4 那行历史记录里的检查项数，见 §8.1 的对照）；
> 本节只登记 B10 的增量。与 §2 文件清单的对照：**不新增文件**——改动落在
> `stfs_block_alloc.h` / `defrag.c` / `free.c` / `test/test_defrag_reclaim.c`（＋ `test/test_reserve_grow.c` 4 行）。

| 新增面 | 语义 |
| :--- | :--- |
| `stfs_defrag_block_footprinted()` | 整理的**脚印版**：偏移仍须**实测**成立；硬顺序「**先登记脚印 → 后释放旧块**」；未接线 ⇒ `NOT_WIRED` ＋ `footprint_unwired = 1`，落地面拒绝 ⇒ **原样透传该码** ＋ `footprint_failed = 1`，**两种都一个簇都不放** |
| `stfs_defrag_footprint_t` / `_sink_fn` / `_wiring_t` | 落地面契约（`{旧块, 新块, 序号}` ＋ 身份 ＋ 卷属性 ＋ 簇数）；宿主典型实现 = 调包 50 的 `stfs_journal_payload_link_append_chain()` 把这条链落盘 |
| `stfs_defrag_footprint_count/total/at/latest_for/reset` | 本包**内存面**：定长环 **16** 槽（无动态分配）；环满覆盖最旧，但 `total`（累计成功登记次数）仍看得见；按身份查最新，`file_id == 0` ⇒ `BADARG`（身份未知**不能**按身份查） |
| `stfs_cooling_gate_t` ＋ `stfs_cooling_gate_eval()` | 冷却闸门（**唯一实现点**，头内 `static inline`）：时间 `idle_ms >= idle_threshold_ms` ∧ 水位 `usage_ratio_permille < usage_threshold_permille`；阈值 0 ⇒ `BADARG`（**不**把"没给阈值"当"冷透了"） |
| `stfs_delayed_release_cooled()` / `stfs_defrag_block_cooled()` | 两条释放路径调**同一个判词**；没冷透 ⇒ 进 `DELAYED`（不可复用）、整理侧 trace **不落** `FREE_OLD`；闸门在 `release_safe` **之前**，故 `release_safe == 1` 也绕不过 |

旧入口（`stfs_delayed_release()` / `stfs_defrag_block()` / `stfs_defrag_block_wired()`）的签名、行为与既有结果字段**一字不动**；
trace 序由 `OFFSET_UPDATE(1) < FREE_OLD(2)` 变为 `OFFSET_UPDATE(1) < FOOTPRINT(2) < FREE_OLD(3)`（**只在**脚印入口这条路径上）。详见 `FREEZE.md` §7.5。

### 8.1 复跑证据（本批实测）

```
python 70-文件块与分配/build.py     # 六阶段全过；checks=282 fails=0
```

含 `B10 PASS (… 85 checks …)`（脚印）与 `B10-S4 PASS (… 168 checks …)`（冷却）；
既有 `AC-70.1` ~ `AC-70.16` 逐条 PASS。**对照**：§4 的 "本包 114 项检查 / 0 失败" 是
批 70-F 当时的记录（原文保留），本批之后的实测总数以本节为准（**282**）。

## 9.5 WP2.2 追加：**到期驱动器**（cooling sweeper）

> 阅读口径：§1~§9 **逐字保留**；本节只登记 WP2.2 的增量（**只新增**，旧面一字不动）。
> 缺口背景：§8 的冷却闸门只解决「什么时候**不**放」（没冷透 ⇒ 钉住），而**没有任何东西把钉住的簇
> 变回 FREE** —— 没有线程、没有扫描器、没有到期时刻。于是「延迟释放」在生产上等于**永久泄漏**，
> 直落旁路（`object_free` → `free_clusters`）之所以还在，就是因为缺这一环。

| 新增面 | 语义 |
| :--- | :--- |
| `stfs_cooling_pending_init/pin/diag` | **到期表**：16 个**环形到期桶**（每槽 `stamp_idx` = 槽内最大到期桶号）+ 每槽单链表 + 空闲链表；`pin` 相邻同到期**自动合并**、重复登记**幂等**；表满 ⇒ `NO_SCRATCH`（宿主据此**当场直落**，不永久钉住） |
| `stfs_cooling_sweep()` | 到期释放：**只进已到期的桶**（不是全扫簇状态表），每条再各自比一次 `due_ms`（桶只是索引，环形别名时这条比较保证**绝不早放**）；单轮预算 `scan_max`（默认 128）+ 轮转起点；释放走**既有的** `stfs_blk_alloc_release()`（不新增簇状态码、不新开释放路径） |
| `stfs_cooling_trim_state_t` | trim 四态：`PENDING` / `TIMEOUT` ⇒ **不翻回 FREE**（宁可泄漏也不放脏簇）；`DISABLED`（设备不支持 / `NOT_SUPPORTED` 后永久关闭）与 `DONE` ⇒ 条件满足 |
| `stfs_cooling_sweep_diag_t` | 读数：`runs` / `scanned` / `freed_clusters` / `freed_intervals` / `defer_trim` / `dropped` / `sink_fail` / `pin_full` / `pinned` / `pinned_clusters` / `oldest_ms`（全部累计值，前后相减即本轮净效果） |

**并发**：本面**不内置锁**（与有状态分配器同一条纪律：锁归宿主）。`stfs_blk_code_set/get` 是裸内存读写
⇒ 调用方必须让 `pin` / `sweep` / `stfs_blk_alloc_release` 三者互斥；Windows 驱动用的是卷级 `lib_lock`。

**失败铁律**：释放动作失败（非 `NOT_HELD`）⇒ 本轮收手、条目留表、只记 `sink_fail`，**不把错误码写进卷状态**
（`stfs_cooling_sweep()` 的返回值只表达「能不能扫」）；`NOT_HELD` ⇒ 条目移出表并记 `dropped`。

**复跑证据（本批实测）**：

```
python 70-文件块与分配/build.py     # 六阶段全过；checks=649 fails=0
```

含新增 `WP2.2 ① 到期桶扫描 / ② 增量不重不漏 / ③ trim 四态 / ④ 合并·幂等·表满 / ⑤ 失败路径与读数`
五组判据（各自带会红的负对照：到期前必放 ⇒ ① 红；预算不生效 ⇒ ② 红；把「没完成」当「完成」⇒ ③ 红；
包含判据少一条（下溢回绕）⇒ ④ 红——**这一条是离线单测抓出来的真 bug**，已修）。

## 9. B10-R 追加：**回收面**（删除 / 回收 / 压力抢占 的脚印与冷却）

> 阅读口径：§1~§8 **逐字保留**；本节只登记 B10-R 的增量（**只新增**，旧面一字不动）。
> 缺口背景：B10 的脚印面回答"**搬动**了哪一块"；回收（删除后归还簇）走的是
> `40-元数据引擎/dir.c` 的清扫 → `stfs_meta_object_free()` → 直落 `host.free_clusters`，
> **没有脚印、没有冷却**——正是 `40-元数据引擎/小文件合并-设计说明.md` §12 点名的
> "绕过 B10 的旁路"。本批给出**能留痕的释放入口**，让回收不必再二选一。

| 新增面 | 语义 |
| :--- | :--- |
| `stfs_free_footprinted()` | 回收面的**唯一留痕通道**：硬顺序「**先登记脚印 → 再改状态表**」；闸门在释放**之前**说话；未接线 / 落地面拒绝 ⇒ **一个簇都不动** |
| `stfs_footprint_kind_t` | 脚印原因：`0/1` 与卷属性**同值**（搬动面原样）；`4 = RELEASE`（归还，`new_lba == 0`）、`5 = PREEMPT`（压力取舍，**仍旧留痕**） |
| `stfs_free_footprint_request_t` / `_result_t` | 请求带簇状态表（可空 = 通道面）；结果把判词与动作**分开报**：`cooling_reusable` / `preempted` / `released_clusters` / `delayed_clusters` / `state_written` |
| 共用登记点 | `defrag.c` 的 `fp_commit()`：搬动面（`fp_register`）与回收面**同一个**登记点、**同一条** `seq` 序列、**同一个** sink 契约；内存面环与落地面同进同退 |

判据（工具能核，不靠自述）：

1. 归还一条区间 ⇒ 脚印序列里出现 `{seq, old_lba, file_id, kind=RELEASE, clusters}`，`latest_for(file_id)` 能走回去；
2. 闸门没冷透 ⇒ 状态只进 `DELAYED`，`stfs_alloc_pick()` **扫不到它**（AC-70.8 的既有规则，不是本函数自觉）；
3. 冷透后同一判词放行 ⇒ 分配器立刻又能选中它；
4. 压力（`preempt = 1`）⇒ 允许收回可用池，**但脚印照记**，`kind = PREEMPT`（"这是取舍"不是"可以不记"）；
5. **反向自检**：把登记去掉 ⇒ 判据 1 **必须 FAIL**（实测 12 条检查变红，见 §9.1）。

### 9.1 复跑证据（本批实测）

```
python 70-文件块与分配/build.py     # 六阶段全过；checks=328 fails=0
```

含 `B10-R PASS (reclaim carries a footprint too: 214 checks …)`（新增），
以及 `B10 PASS (85 checks)` / `B10-S4 PASS (168 checks)` / `AC-70.1`~`AC-70.16` 全过
（旧断言一行未改）。**反向自检实测**：把 `stfs_free_footprinted()` 里的 `fp_commit()` 换成
`rc = STFS_BLK_OK` 后复跑 ⇒ `B10-R FAIL`，12 条检查变红（含判据 1 本身）——
判据有牙，且"没登记"不会被当成"登记过了"。

### 9.2 边界（未做，逐条登记，不粉饰）

- **本包不落盘**：脚印的持久化仍由注入的 sink 承担。库内的落地面实现在
  `05-API装配层/footprint_sink.c`（把脚印翻译成 50 的载荷链接链）。
- **生产调用方仍未接**：`40-元数据引擎/dir.c` 的清扫站点、`tools/stfs_use.c` 的
  `release_cooled`、`90-程序文件夹优化/layout.c` 的整理站点都还走旧面
  （逐条见 `handoff-2026-11-11/B10-R-接入报告.md`）。本批交付的是**入口 + 判据 + 落地面**，
  不是"整条链已在产品上跑通"。
## 10. 裁定 2026-11-12 §1 追加：**整块蒸发**（文件夹整树回收）的留痕通道

> 原文（四、删除与回收）：「把每个文件夹和里头的所有文件都视为统一的一个文件『蒸发』掉，
> 这样回收也能很快」。§9 的回收面只覆盖**一条连续区间**；整树蒸发是**一批**区间，
> 循环调 §9 的入口会让恢复侧看到 N 条互不相干的脚印，而且**不是原子的**。

| 新增面 | 语义 |
| :--- | :--- |
| `stfs_evaporate_footprinted()` | 整块蒸发的**唯一留痕通道**：整批预校验 → 整批登记脚印 → 整批写状态；任一步失败 ⇒ **一个簇都不动**、脚印环**回滚到调用前** |
| `stfs_evaporate_extent_t` | 一段区间（`cluster` / `clusters`）。**簇号 0 是合法簇号**；"无对象"的哨兵仍是 `STFS_CLUSTER_NONE` |
| `stfs_evaporate_request_t` / `_result_t` | 请求带区间数组（≤ `STFS_EVAPORATE_EXTENT_MAX` = 环槽数）；结果把 `footprint_first_seq`/`footprint_last_seq`/`extents_registered`/`footprint_range_complete` 一起报出 |
| `STFS_BLK_ERR_FP_FULL`（18） | 环装不下**整批** ⇒ **整批拒绝**（区间不完整的历史比没有历史更坏）。新码尾追加，`NO_FOOTPRINT = 17` 未改号 |

**一次蒸发 = 一个连续的 `seq` 区间**。单条脚印只有一对 `{old_lba, clusters}`，装不下 N 段，
所以"统一的一个文件"落在**同一区间 + 同一 `file_id`** 上；区间不完整
（`footprint_range_complete == 0`）⇒ 恢复侧**整段丢弃**，不许拿半份历史去修。

判据（工具能核，不靠自述）：

1. **正向面**：3 段（含簇号 0）正常蒸发 ⇒ 区间 `[1..3]` 连续、`extents_registered == 3`、
   6 个簇真 FREE、区间外一个簇都没动、落地面收到的 3 条与内存环逐字段相同；
2. **去向可知**：按 `[first..last]` 逐段读回 `{old_lba, clusters, new_lba = 哨兵}` ⇒ 全部命中；
3. **负对照 A（判据有牙）**：绕过入口直接把簇写成 FREE（"无痕蒸发"）⇒ `alloc_walk` **同样**
   看不到这批簇，但区间读不回来 ⇒ 判据必须红。
   ⚠️ `alloc_walk 看不到` 在**好坏两种实现上都是真的**（蒸发成功，簇当然不在"已用"里），
   所以它**不能单独当判据** —— 真正的判据是"区间能不能说出这批簇去了哪"；
4. **负对照 B/C/D/E/F/G**：未接线 ⇒ `NOT_WIRED`；第 2 段落地面拒绝 ⇒ 整批作废 + 环回滚（下次序号仍从 1 起）；
   段间重叠 ⇒ `OVERLAP`；段里有空闲簇 ⇒ `STATE`；环满 ⇒ `FP_FULL`；没冷透 + 抢占 ⇒ 放行但**照样留痕**（`kind = PREEMPT`）。

### 10.1 复跑证据（本批实测）

```
zig cc -std=c11 -Wall -Wextra -Werror -I . -I ../fs-api-design -I ../30-存储抽象层 \
  -o t70.exe test/test_reserve_grow.c test/test_block.c test/test_defrag_reclaim.c \
  test/test_allocator.c reserve.c grow.c free.c alloc.c block.c defrag.c reclaim.c \
  alloc_state.c alloc_run.c
```

⇒ `checks=531 fails=0`（原 485 + 蒸发 46），`EVAP PASS`。

**变异（5 个，各自编译通过、各自只红自己那几条）**：

| 变异 | 改法 | 实测 |
| :--- | :--- | :--- |
| E1 | 不登记脚印，只把 `seq` 编得像记过 | 红 7 项（readback + 3×replay + 落地面调用数 + 登记时序 + -C） |
| E2 | 失败时不回滚脚印环 | **恰 1 项**（`-C` 的"环回到调用前"） |
| E3 | 删掉环容量预检 | **恰 2 项**（`-F` 的 `FP_FULL` + 不动） |
| E4 | 删掉段间重叠检查 | **恰 2 项**（`-D` 的 `OVERLAP` + 不动） |
| E5 | `new_lba` 用 `0` 而不是哨兵 | 5 项（readback + 3×replay + `-G` 可追溯） |

### 10.2 边界（未做，逐条登记，不粉饰）

- **本包不落盘**：蒸发的持久化仍由注入的 sink 承担；"区间"语义要求宿主按
  `[first..last]` **整段**采信或整段丢弃，不许逐条采信。
- **生产调用方仍未接**：`40-元数据引擎/dir.c` 的整树回收、`tools/stfs_use.c` 的删除路径
  都还走旧面。本批交付的是**入口 + 判据**，不是"整条链已在产品上跑通"。
- **"空闲向下渗透"的日志留痕归 40 + 50**（裁定 §1 的另半句），不在本包。

## 消费面声明（2026-12-14）

下列导出为**包内内部面**（预留 / 增长三档 / 删除标记 / 回收 / 冷却闸门），有包内或跨包（90）调用点；
驱动/tools 不直接消费：

stfs_reserve_query、stfs_grow_eval、stfs_alloc_cluster_usable、stfs_alloc_pick、stfs_delete_mark、
stfs_reclaim_extents、stfs_delayed_release、stfs_block_seal_check、stfs_delayed_release_cooled、
stfs_defrag_block_cooled、stfs_reserve_reclaim_eval、stfs_blk_alloc_set_cooling_probe、
stfs_blk_alloc_cooling_diag、stfs_cooling_pending_entries。

注：冷却闸门族的中间态（1+0）会永久钉住簇（矩阵 U-9），默认开关下走不到这条路。
分类与每条依据：docs/API-CONSUMER-CLASSIFICATION-2026-12-14.md §4。
+
## 11. 放置偏好（`place_hint` 在分配器侧的落点，2026-12-16）

> 阅读口径：§1~§10 **逐字保留**；本节只登记增量。与 §2 文件清单的对照：**不新增文件**
> （改动落在 `stfs_block_alloc.h` / `alloc_run.c` / `test/test_allocator.c`）。

| 新增面 | 语义 |
| :--- | :--- |
| `stfs_blk_alloc_reserve_place()` | **同一个 reserve 加一条可选偏好**（旧面 `stfs_blk_alloc_reserve` 签名/行为/记账一字不动）：在所有**能通过既有裁决**的候选里取「段起点到参照簇的环形距离」最小的那段；距离 ≤ 上界（0 = 不限）⇒ 采纳（`adopted = 1`），否则**不失败**，退回旧路径照常发一段并报 `adopted = 0` + 分类 `why` |
| `stfs_blk_place_pref_t` | 偏好 = 参照簇 `near_cluster`（**可以是已用簇** —— 参照不必空闲）+ 采纳上界 `max_distance` + `set`（0 = 无偏好）+ 保留位 |
| `stfs_blk_place_result_t` | `{ first_cluster, distance, adopted, why }`；`why` 四类：`NO_PREF` / `RANGE`（参照越界）/ `DISTANCE`（有候选但超上界）/ `NO_CANDIDATE`（两签不一致的红旗） |

**为什么偏好不落进上下文**（要做成"粘性偏好"就得加状态）：粘性是调用方的语义（哪个对象此刻
想要什么），分配器只回答"这一枪能不能往那儿打"。状态留在调用方（40 的主体偏好表 / 宿主），
分配器保持"每次调用自足" —— 也才有"同一初态两跑可对数"这条判据。

**判据（实测，`python 70-文件块与分配/build.py`：`checks=833 fails=0`）**：

| 层 | 判据 | 实测 |
| :--- | :--- | :--- |
| ① 采纳证据 | 同一初态两跑：无偏好 vs 带偏好（参照簇 idx 0） | 无偏好落 idx 24（距离 **24**）；带偏好落 idx 2（距离 **2**）⇒ `adopted=1 why=NONE` |
| ② 未采纳可区分 | 上界 1 < 最近距离 2 | `rc=0 first=124 adopted=0 why=DISTANCE distance=24`（**照样发得出去**） |
| ②' | 参照簇越界 | `rc=0 first=124 adopted=0 why=RANGE` |
| ②'' | 放不下 / 未 seal / `set` 超域 | `NO_FREE` / `NOT_READY` / `BADARG`（与旧面同码域） |
| ③ 默认行为不改 | `pref == NULL` / `set == 0` vs 旧面 | 簇号 + `used_clusters` / `reserved_total` / `bad_skip_clusters` / `reject_unknown_bad` **逐项相同** |
| 变异自证 | 把近邻搜索删掉（`has_pref = 0`，偏好走旧路径） | `①带偏好 first=124 distance=0` ⇒ `PLACE①② FAIL`（`checks=833 fails=7`） |

**记账口径**：近邻搜索的**探测**不改写 `bad_skip_clusters` / `cooling_skip_clusters` /
`reject_unknown_bad`（那三个数记的是"这一枪的旧路径跳过了什么"）；未采纳的成因由 `why` 表达。
采纳成功时与旧路径**同一套**状态迁移与计数（含 `cursor` 与 `degraded_no_bad` 可见性）。

**边界（本包不解决的）**：分配器只回答"能不能就近发"；**谁在什么时候给出偏好**是调用方的事 ——
40 的宿主通道 `stfs_host_alloc_fns_t` 今天没有偏好参数（见 `meta.h` 的 `alloc_clusters`），
所以 §11 之后"place_hint 到分配器"之间仍缺一段透传，逐条见 `docs/PLACE-HINT-2026-12-16.md`。
