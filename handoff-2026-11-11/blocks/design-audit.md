# 设计合规审查（design-audit）· 第一轮

> **问题不是"代码好不好"，是"设计原文说 X，仓库到底有没有做 X"。**
> 没做，是因为有**人类明确裁定**（合法偏离），还是**没人记得**（静默漂移）？后者才是本文件要抓的。
>
> **基线**：仓 F:/Workspace/nxfs-impl-wt-rename · 分支 dev/onsite-112 ·
> HEAD = `4124d17f3ec063eb51f79cce649933cb9413e377`（2026-11-11 22:58:59 +0800，feat(cement): 第一个真机测试驱动）。
> 审计时刻 **2026-11-11 23:05–23:40**。
> **判定一律锚在 HEAD**：开工时工作树有 **70 项未提交改动**（含 `30/storage_badsector.c`、`storage_smart.c`、
> `70/defrag.c`、`50/layer.c` 等与本文件直接相关的面）。按 `设计总纲-人类交底.md:824-832`「**脏树不许跑验收**…绿不可采信、红也未必是真缺陷」，
> 本文件**不把未提交代码当实现现状**；所有"仓库现状"均取自 `git show HEAD:<path>` / `git grep … HEAD`。
> 工作树里出现、HEAD 里没有的面，只在 §6 以「WIP 线索」单列，不进判定。
>
> **效力顺序**（任务书给定，从高到低）：
> ① `设计总纲-人类交底.md`〔仓外·人类亲述·1189 行〕 > ② `原始设计语言.txt`〔仓外·定调原文·89 行〕 >
> ③ `设计意图抢救.txt`〔仓外·回溯重建·283 行，自带 D1–D13 / M1–M6〕 > ④ 仓内 `CEMENT-FLOW.md`（§四 八条铁则 / §九 纪律 13 条 / 自检三问）>
> ⑤ `StFS开发包/10-公共约定.md`。
> 凡 ② 与 ③ 冲突，以 ② 为准并把冲突记下来；③ 自述"回溯重建"（`:1-2`、`:283`），它对"成品"的描述只是**待核线索**。

---

## 0. 判定四档与口径（先定尺子，再量）

| 本文件四档 | 含义 | 与项目自己的判分表对应（`设计总纲:716-724` 原文） |
| :--- | :--- | :--- |
| **✅ 照做** | 设计要的形态在仓库里成立，且有生产路径/机器判据 | 「做了且对」 |
| **⚠️ 漂移** | 做了，但形态/口径/接线与设计不同 | 「**做了但没接上**」⇒ `:720`「同属"做了但错了"一族 ⇒ **必须修**，不是"待排期"」；或「做了但错了」 |
| **❌ 违反** | 设计要的**代码根本没有**，或做反了 | 「**没做（懒政）**」⇒ `:721`「最重 ⇒ 立即派活」；`:726`「**不许把"没做"中性化**」 |
| **❓ 未验证** | 缺证据，或设计原文本身语义不可判 | 「未定性」⇒ `:723`「写明还缺什么观测」 |

**两条硬纪律（本文件自己遵守）**：

1. **每条结论必须有仓库证据**：给**符号名**（函数/宏/结构体）+ 文件名，不写裸行号（`01-铁则.md:22`「引用一律符号名 + 时刻，不写裸行号（一夜漂过 +196，已复发三次）」）。
2. **"生产调用者"的排除面**（写死，防误读）：包内 `*/test/`、`bench/`、`verify/joint/`、`tools/vm/`（VM 编排器具）、`tools/*probe.c`（探针）**都不算生产**。判"零生产调用者"时给命令与命中数。

---

## 0.1 第二轮修订（2026-11-11 23:5x，Lead 指定两处复核）

> 修订前基线 `4124d17`；复核时 HEAD 已到 `934b7f8`（工作树 **86 项**脏）。
> 两处复核都**没有**把 WIP 当实现现状——只在"证据在哪一层"上把话说准。

| 复核项 | Lead 的疑问 | 复核结论 | 改判 |
| :--- | :--- | :--- | :--- |
| **§4 #3 跨文件区** | lib-50-60-70 刚交 T7（`xf_log.c` + 32 B 记录 + 64 B 头 + 6 个 add-only 面），是否已覆盖该判？ | **覆盖了"留痕格式"这一半，没覆盖"权威状态源"**：`xf_log.c` 是 **untracked WIP**（`git ls-files 60/` 无它）；六个面在 **60 之外 0 调用者**（40 的 rename/move 仍不调 60）；挂载路径无 `stfs_xf_replay_run`。记录字段已含 `file_id` / `lba` / `clusters` / 五态 / `folder_id`（分发聚合键），与设计"什么文件开始分发、目标为哪里"逐项对得上。 | ❌ 违反 → **⚠️ 漂移（已修待验）**；待验条件写死：① 提交进 HEAD ② 40 的 rename/move 真写记录 ③ 挂载路径真调 replay |
| **§4 #5 `OBJECT_MAX_CLUSTERS==128`** | 要与《RULING-容量上限-彻底拆除》**逐字**比对，别只看常量值 | **逐字比完，这条原来是"半对半错"**：裁定要两件事——(a) 防呆上限与**卷容量同量级**、(b) **不再受固定 2/128 约束**。**(a) 已落地 ✅**（`dir_chain_manifest()` 用 `ctx->storage.cluster_count` 现场取值，`meta.h` 明写"唯一防呆界限是卷的总簇数"）；**(b) 未达 ⚠️**（128 仍是每对象硬上限，裁定 §4 自己把 2→128 定性为"把目标写成了新的硬上限 ✗"）。 | ❌ 违反 → **⚠️ 漂移 + 待人类定性**；不再是"没拆上限"，而是"128 算不算那个合理性上限" |

**这次复核纠正了我第一轮的一处措辞偏差**：原 §4 #5 只写"128 与卷容量差若干数量级 ⇒ 与裁定口径不符"，
容易被读成"整条防呆要求都没做"。**事实是链维度已经按裁定做了**，只有对象维度是 128。已改。

---

## 1. 必核清单（六条）

### 1.1 删除与回收

| # | 设计条款（原文引文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **A1** | 「删哪个文件夹**直接标记哪个文件夹这一颗树删除**，然后**回报系统**」〔`原始设计语言.txt:40`〕 | 删除入口 `stfs_meta_dir_remove` / `stfs_meta_dir_remove_subject` → 内部 `dir_remove_entry`（`40-元数据引擎/dir.c`）。`recursive` 参数**只用来数字目录条目**（非空且非递归 ⇒ `DIR_NOT_EMPTY`），**不下潜、不枚举子树、不释放子树对象**。`dir_remove_entry` 注释自述「递归删除（整棵子树）仍走旧路径…**本批不做**，如实写在 README/FREEZE 的"未具备"里」。**且该承诺的文档登记不存在**：`40-元数据引擎/README.md` 无"未具备"小节（`git grep '未具备' 40/README.md` = 0 命中）。 | ❌ 违反（"标记整棵树"没有：只标记被点名的那一条；且注释承诺的登记面缺失 = 文档撒谎） | **需裁定** |
| **A2** | 「并选择**空闲向下渗透**删除标记（因为每个文件夹的事物都是'文件夹的归文件夹，文件归文件'）」〔`原始设计语言.txt:40`〕 | **全仓无实现**：`git grep '渗透' HEAD -- '*.c' '*.h'` = **0 命中**（只命中仓外原文与两份审计文档在讨论它）。无后台任务、无状态字、无触发点。 | ❌ 违反（没做） | **需裁定** |
| **A3** | 「把每个文件夹和里头的所有文件都视为**统一的一个文件"蒸发"掉**，这样回收也能很快」〔`原始设计语言.txt:42`〕；追溯稿 D11 明说后期改成"整块蒸发"，**与早期"逐层渗透"不同**〔`设计意图抢救.txt:143`〕 | 库有：`stfs_delete_mark`（一次状态写 + 一次记账，**无循环无遍历**）、`stfs_reclaim_extents`（按 extent 批量回收）在 `70-文件块与分配/free.c`。**但 70 之外 0 命中**。生产上的真实释放走 `stfs_meta_object_free` → `host.free_clusters` → 驱动 `WinFreeClusters`（`windows-driver/stfs_win.c`），**不是这两个入口**。真正的物理回收点 `stfs_meta_recycle_sweep`（`40/dir.c`）唯一调用者是工具 `tools/stfs_use.c`，**驱动 0 命中**（`git grep 'recycle' windows-driver/` = 0）。 | ⚠️ 漂移（做了但没接上：整块蒸发 API 零生产调用者；生产删除 = 单条目 + 回收站标记） | **需裁定**（"整块蒸发"与"逐层渗透"二选一，D11 至今未落） |

### 1.2 日志

| # | 设计条款（原文引文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **A4** | 「按文件夹**分日志区**」〔`:19`〕；「**只分三层**：根记录偏移+摘要，所有中间层记录偏移和文件夹级操作，底层文件夹记录文件级操作，簇级操作回归到顶层」〔`:33`〕 | **结构在**：`STFS_JOURNAL_LAYER_TOP/MIDDLE/BOTTOM` + `STFS_JOURNAL_LAYER_COUNT == 3`（`50-日志体系与恢复/stfs_journal_layout.h`，注释逐字写「数据层固定 3 层」）；头记录带 `parent_folder_id` / `parent_slot` / `layer`。**但生产只有一棵单节点树**：驱动 `StfsWinJournalWire`（`windows-driver/stfs_win.c`）首建/复用根日志时写死 `layer = TOP`、`folder_id = 1`、`parent = 0`，此后不再创建任何子日志区；所有生产建区点（`tools/d0_mkfs.c`、`tools/stfs_image.c`、`tools/stfs_use.c`）同样 `folder_id = 1 / parent = 0`。**40 侧"判定"零实现**：`git grep 'stfs_journal_' 40-元数据引擎/*.c`（去 `test/`）= **0 命中**，而 `journal.h` 写「触发**判定**归 40」⇒ 那条分工没有落点。 | ⚠️ 漂移（三层结构 ✅；"每个文件夹有它自己的日志"在生产上是**单节点**，不是树） | **需裁定**（= 追溯稿 M1 自问「成品是树形还是扁平？」至今无裁定） |
| **A5** | 「位置记录就写**物理偏移**，每次子日志动的时候都记录源和目的，我要的是够快且够好，**引入指针会复杂化**」〔`:27`〕；「偏移记录按簇，每次扫描扫一个簇还是够的」〔`:29`〕 | **成立**：父日志条目存的是**子日志区首簇号**（物理偏移，u64），不是逻辑指针——`stfs_journal_layout.h` 注释逐字「设计稿 §3.2"父文件夹日志记录子文件夹的物理偏移"，`INV-10` 按簇对齐」；读取走 `stfs_journal_entry_read` + **O(层数) 直寻**（`journal.h` 自述「日志树直寻（O(层数) 次读，不扫描）」），无指针解引用链。 | ✅ 照做 | —（`10-公共约定.md` §2 仍写"偏移 簇号 uint32"是**过期规范**：API 与盘上均已是 u64，见 A8） |
| **A6** | 「每个子文件夹的日志位置要求在符合条件时拿**独立文件分隔，避免'坏道一起死'**」〔`:37`〕 | **成立（形态为"独立 extent + 隔离带"，不是"独立文件"——FS 内部无"文件"概念，属合理翻译）**：`stfs_journal_plan_alloc`（`50/journal_alloc.c`）按 `isolation_clusters`（≥1，默认 1）把每条 `exclude` 区间隔开，文件头注释逐字「子文件夹日志区按**独立 extent** 分配、日志区之间预留 **≥1 簇隔离带**」；规范值 1 簇（`10-公共约定.md` §3）。**但该入口零生产调用者**：`stfs_journal_plan_alloc` 只有 `50/test/test_main.c`、`50/test/test_alloc_seq.c`。 | ⚠️ 漂移（机制 ✅、判据 ✅；**生产上没有任何一条子日志区被这个入口落位**） | **需裁定**（"独立文件分隔"是否接受以"独立 extent + 隔离带"落地） |
| **A7** | 「**底层文件夹升层时记录为待变更**，在第一次向下级文件夹内创建首个文件时**落实日志变更**」〔`:35`〕；「每块日志不膨胀到 G：越复杂的文件夹，其根记录越简单…按文件夹层数来决定闲时优化日志该优化到多概略」〔`:31`〕 | 库有：`stfs_journal_plan_upgrade`（`has_file_created == 0` ⇒ `defer=1, change_layer=0`，即"待变更"不分配）、`stfs_journal_plan_downgrade`、`stfs_journal_layer_apply`（`50/layer.c`）；`STFS_JOURNAL_ENTRY_STATE_PENDING_CHANGE` 存在（注释「延迟升层的载体」）。**但三个入口零非测试调用者**，且 `PENDING_CHANGE` **没有任何写入者**（唯一命中是取值范围校验与读侧放行）。"分层详略/摘要"：`git grep '摘要' 50/ 40/` = **1 行注释**，无摘要字段、无"按层数决定概略度"的代码。 | ⚠️ 漂移（延迟升层：做了但没接上；"按层数决定概略度"：**没做**） | **需裁定** |

### 1.3 块

| # | 设计条款（原文引文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **A8** | 「我当时做的时候突发奇想（主要也是被16限制了…我不妨做到这玩意能用一百年）」→ 64 位簇号〔`:50`〕；「有关块的一切都做了解限制，甚至文件系统的本身可支持大小也用牺牲了一点存储量的方式拓宽到 ZB 级」〔`:52`〕 | **API 与盘上双双成立**：`typedef uint64_t stfs_cluster_t`（`fs-api-design/stfs.h`，注释「B7：地址宽度 u32→u64；4 KiB 簇不再有 16 TiB 天花板」）；盘上 `stfs_disk_ledger_t` 三个簇号 `checkpoint_cluster` / `root_log_cluster` / `crossfile_start_cluster` 均 `stfs_cluster_t`，88→104 字节（`20-兼容层与安全路径/stfs_disk_layout.h`）；`width_audit.py` 是机器判据（"地址域必须 `stfs_cluster_t`，计数域保持 u32"）。 | ✅ 照做 | **有**：`RULING-容量上限-彻底拆除.md`「2026-10-07 更新（批 B7/B8；人类裁定「完整统一放宽，避免多格式混淆」「数字冲突该动就动」）」 |
| **A9** | 「块是**纯自适应大小**」〔`:54`〕；「按**文件感知**来的，当时做的时候发现小块会限制可存储文件大小」〔`:56`〕 | **形态不同**：簇大小是**卷级**固定三档 4096/16384/65536（`10-公共约定.md` §3），**不随文件大小自适应**。文件侧替代物 = 预留两档 + 增长三档：`stfs_reserve_query`（`70/reserve.c`，`STFS_RESERVE_TIER_SMALL/LARGE`；小文件取绝对值 64 KiB，**注释逐字"不随文件大小成比例放大"**）、增长三档（`70/grow.c`：预留内就地 / 占用间隔 / 按调用方 `WriteMode`）。 | ⚠️ 漂移（做了但不同：以"预留分档 + 增长三档"替代"块大小按文件自适应"） | **需裁定**（追溯稿 D8 说这是"后期强化、正确"，但**没有人类原话**把它落成裁定） |
| **A10** | 「不只是文件块大小适应，**数量也有破锁适应**」〔`:58`〕 | **两套上限口径并存**（第二轮修订，见 §0.1）：① **链维度 = 卷总簇数（符合裁定 ✅）**——`dir_chain_manifest()`（`40/dir.c`）注释逐字「防呆上限：与**卷容量**同量级…这不是功能上限」，取值 `ctx->storage.cluster_count`；`meta.h` 明写「单目录**没有固定簇数上限**…唯一的"防呆"界限是**卷的总簇数**」；`file.c` 同口径。② **单对象维度 = 固定 128（不符合裁定字面 ⚠️）**——`STFS_META_OBJECT_MAX_CLUSTERS == 128` 被 `cow.c` 六处当硬上限；其定义处注释自述「**2026-09-28 容量批次：由 2 提到 128**…满容量主体表需要 129 簇 ⇒ **超越本上限**（现存形态已改为 C-46 分片）」。而裁定 §4 把这次 2→128 明确定性为「**两者都把"目标"写成了新的硬上限** ✗」，§2.1 要求「分片/扩展块**各自按需增长**（不再受固定 2 或 128 约束）」。 | ⚠️ 漂移（**不是"没拆上限"**：链维度已按裁定落地；**对象维度仍是 128**，功能上被分片链绕过、但字面未达裁定） | **有（且裁定与实现口径未对齐）**：`RULING-容量上限-彻底拆除.md`（人类 2026-09-29「**尽可能彻底拆掉上限，而不是退让给保守方案**」）⇒ 需人类定性 128（见 §4 第 5 条） |

### 1.4 坏道

| # | 设计条款（原文引文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **A11** | 「**写入即修复**：对"待处理"扇区写入触发重映射」〔`设计意图抢救.txt:178`；定调 `原始设计语言.txt:61,63`〕 | **机制在、生产不触发**：`stfs_st_bad_sector_report(…, action, …)` 的 `STFS_BADSECTOR_WRITE_TO_REPAIR` 分支 → `st_report_repair_write`（`30/storage_badsector.c`，含 `written_to_repair` / `repairs_attempted` / `repairs_succeeded` 计数）；扫描侧 `STFS_ST_SCAN_REPAIR` 同款。**但全仓 `WRITE_TO_REPAIR` 的调用者只有 30 自己与 30 的测试**；工具与驱动走的都是 `STFS_BADSECTOR_MARK_ONLY`（`tools/stfs_use.c` 注释逐字「只登记、不发起修复写」）。 | ⚠️ 漂移（做了但没接上：产品路径从不发起修复写） | **需裁定**（追溯稿 `:179` 把"真实固件坏道重映射"列为 1.0 八项敏感项之一，**至今未测**） |
| **A12** | 「坏道位图 **分区级**，分配器跳过」〔`设计意图抢救.txt:176`；`30-存储抽象层/开发包.md:55`「坏道位图是**分区级**、分片的」〕 | **✅ 全链通**：位图分片（`STFS_SUBJECT_BAD_SECTOR_SHARD`，每片 4096 介质扇区、1 位=1 扇区、带魔数与 CRC32C、可重建）；分配器跳过——`stfs_blk_alloc_ctx_t.is_bad_cluster` 回调在 `70/alloc_run.c`、`alloc_state.c` 里逐簇问、跳过的簇**照样记账**（`bad_skip_clusters`），未知坏道**可见降级**（`degraded_no_bad`）。**生产已接线**：驱动 `o.is_bad_cluster = WinAllocBadQuery`、工具 `o.is_bad_cluster = use_bad_query`。 | ✅ 照做 | — |
| **A13** | 「可不可能让文件系统做一定的坏道规避，并**协同磁盘本身的机制**去落实呢」〔`:61`〕；「SMART 监控 定期采集，恶化超阈值**触发迁移**」〔`设计意图抢救.txt:177`〕；`AC-30.7` = 「S.M.A.R.T. 属性映射为统一语义；`smart_available == 0` 时不报错」〔`30-存储抽象层/开发包.md:125`〕 | **库在、产品零接线**：`stfs_st_smart_normalize` / `stfs_st_smart_poll` / `st_smart_eval_degraded`（`30/storage_smart.c`）齐备；`stfs_st_smart_read_fn smart_read` 是宿主钩子（`30/storage.h`，注释「NULL = 无 S.M.A.R.T.（AC-30.7）」）。**但**：`git grep 'stfs_st_smart' HEAD -- '*.c' '*.h'` 去掉 30 自身后 = **0 命中**；`smart_read` 的赋值点全在 `30/test/`；驱动 `git grep 'smart' windows-driver/` = **0 命中** ⇒ **没有任何生产路径定期采集，也没有任何"恶化超阈值触发迁移"的代码**。 | ❌ 违反（设计要的是"**协同磁盘机制**"，产品侧一次都没采集过；库里的归一化是"做了但没接上"，而"定期采集 + 触发迁移"是**没做**） | **需裁定**（追溯稿 `:179` 同列 1.0 敏感项；此处**不是**"设计允许的无 SMART 宿主"——定调明文要求协同） |

### 1.5 兼容层

| # | 设计条款（原文引文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **A14** | 「兼容层**不能彻底崩溃**（不允许蓝屏警告），必须"**无论在什么情况下它都能坚实的执行基础的操作**"」〔`:68`〕；五零 = 零动态分配／零阻塞（100 ms 硬超时）／零递归（迭代 + 深度 16）／零断言／零复杂状态机〔`设计意图抢救.txt:192-200`〕 | **事实层 ✅ / 判据层 ⚠️**（本项已由 `handoff-2026-11-11/VERIFY-20-ZERO.md` 逐条核过，我在 HEAD 复核关键事实）：`safepath.c` / `safepath_crc32c.c` / `safepath_platform_uefi.c` 内 `malloc/calloc/realloc/alloca/abort()/__builtin_trap/KeBugCheck` **0 命中**、`assert(` **0 命中**（`git grep -c` 无输出 = 0）；每次介质访问带 `timeout_ms`（`0` 解析为 `ctx->io_timeout_ms`，不是"不超时"）；全层无函数自调用环、无 `while(1)`。**缺口**：① 深度闸门**生产不可达**（`stfs_sp_validate_ctx` 强制 `max_depth == 16`，而四处闸门只传 1/2；把 4 处闸门全拆掉，20 包 352 项仍全绿）；② 用户态包装用 stdio（`#include <stdio.h>` + 错误路径 `fprintf`），门禁只扫 4 个符号名 ⇒ "零动态分配"在用户态从机器证明退化成人的断言；③ Windows 取消路径 `WaitForSingleObject(..., 5000)` ⇒ 单次 I/O 最坏 5.1 s，与 `开发包.md` 的"不等待"冲突。 | ⚠️ 漂移（"不许蓝屏"守住了；**五零里"零阻塞/零递归"只守住字面**，无判据能证明单入口不长时间阻塞或深下探） | **需裁定**（`VERIFY-20-ZERO.md` 已把它列为待裁的 V1–V10，尚无裁定） |
| **A15** | 「只保留**模块化最小简构翻译层**来处理文件系统到驱动的通信」〔`:14`〕；「翻译层什么都不处理，只做将 API 请求转译为文件系统指令…」〔`:16`〕 | **成立**：安全路径 7 个入口（`stfs_sp_op_sector_read` / `sector_write` / `verify_crc32c` / `ledger_parse` / `boot_table_parse` / `kernel_read` / `event_append`，`20/safepath.h`），只搬扇区/校验/解析总账，不做策略（`INV-1`：需要策略或分配一律 `STFS_SAFEPATH_FORBIDDEN`）；"最小可读可写可用"= 这 7 条即全部。 | ✅ 照做 | — |

### 1.6 工程治理

| # | 设计条款（原文引文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **A16** | 「API 到实现必须对齐，**API 不能指空实现**（API 指啥就得开发时做出来啥），实现需要啥 API 必须提供啥（**倒逼机制**）」〔`:71`〕 | **机器判据 ✅ / 事实缺口仍在**：`verify/api_coverage.py`（铁则 §17「API ↔ 实现双向完备」，四条判据 + 自检）与 `verify/wired_consumer.py`（"公开 API 有没有**真实消费者**"，棘轮）都进了 `gate_all.py`。**但登记表本身写着缺口**：`verify/api-coverage-baseline.txt` 自述「缺口 **127**（这是**真话**，不是夸张）」，其中 **整张 `stfs_api_v1_t`（61 个成员）尚未装配**（E1）、11 个操作码的引擎都没有（E2）、4 条格式版本常量未别名对齐、4 个位族行。另：API v1.9.0 新增的 `place_hint`（`STFS_CAP_SSD_SEMANTIC_PLACEMENT`）在实现仓 **0 命中** ⇒ 新面又指空了一处。 | ❌ 违反（指空**客观存在**且规模已知：≥127 条 + 新面 `place_hint`） | **有**（流程裁定）：判分表 `设计总纲:721`「没做（懒政）⇒ **最重** ⇒ 立即派活、立即开工；**禁止**写成中性的"待排期"」；E1–E4 已开任务，但**基线 127 至今未降**（本文件未实跑 `api_coverage.py` 核实当前数字，见 §5 未核项） |
| **A17** | 「代码上传有 **GATE 机制**：跑不过不给上，不合铁则不给上，多人开发排队上」〔`:75`〕；「**不止 AI，这个 gate 规范里落了**」（人机同规）〔`:77`〕 | **✅ 有机器闸门**：`verify/gate_all.py`（末行打印「共 N 步：通过…失败…」），总步数 **78 = 67 原有 + 11 mandatory**（`verify/GATE-ROSTER.md` 自述）；CI 在 `.github/workflows/verify.yml`；11 个 mandatory 回归**写死仓内路径**、缺脚本/rc≠0/超时一律红，且 `--skip-mech` 跳不过它们；"判据有牙"用**变异自证**（如 `selftest_driver_io.py` 禁用全部 `ExFreePoolWithTag` ⇒ 15 红；`run_slice_test.py` 变异 9/9 全中）。 | ✅ 照做 | — |
| **A18** | 「**不做检测：落设计规范铁则**」〔`:73`〕 | **无法判定（设计原文语义不可判，且仓内无落点）**：全仓该句只被引用 **1 次**（`handoff-2026-11-11/VERIFY-50-40.md`），且那次引用是拿它当"快照/子卷必须实现"的效力依据——与该句字面（"不做检测"）**读法相反**。两种读法都能自圆：① "不另做检测机制（自愈靠日志，不靠 fsck）"；② "不把'检测'当可选项，直接落成铁则"。而仓库**有** `fs_check` / `progress_query` / `ledger_verify` 一整套检测面（`05/assembly.c` 装配、`40/ledger.c` 实现）。 | ❓ 未验证（**设计原文语义不可判**；两种读法导出相反结论，本文件不替人类选） | **需裁定**（请人类给这一句的读法：它约束的是"不要 fsck 式检测"，还是"检测必须成为铁则"？） |
| **A19** | 八条铁则 1/2：「**驱动不做库的重复实现**」「驱动需要新功能 → 让库做」；铁则 4：「**库是平台无关的独立文件**。05..90 里唯一允许含 OS 系统头的是 `safepath_platform_user.c`」〔`CEMENT-FLOW.md` §四〕 | **铁则 4 ✅**：`git grep '#include *<(windows\|ntddk\|wdm\|winternl\|unistd\|fcntl\|pthread\|sys/)'` 在 `05..90` 全树**只命中 1 行注释**（`safepath_crc32c.c` 里说明"不得 include windows.h"的文字），**0 个真实 include**。**铁则 1/2 ✅（口径 + 产物）**：`windows-driver/drvbuild.py` 头注释逐字「20/30/40/50/70 每个包各自编译成一个**独立完整的静态库**…共享实现一律链接共享库，**不在驱动里复刻盘上格式**」，产物 `verify/lib_e2e.py` 逐包取证（12 包 × 3 目标）。 | ✅ 照做 | — |

---

## 2. D1–D13 逐条（追溯稿自带偏移清单）

| # | 偏移内容（原文 + 出处） | 仓库现状（符号名 @ 时刻） | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **D1** | 目标介质从 HDD 扩展到 SSD〔`设计意图抢救.txt:9`〕；"需核对"= **SSD 专利检索是否做**〔`:251`〕 | **SSD 在范围内且已部分落地**：TRIM/UNMAP = `stfs_sp_device_discard` + `stfs_sp_device_can_discard`（`20/safepath.h`）+ `tools/d0_discard_probe.c` 取证；语义化放置 = API 契约 `place_hint` + `STFS_CAP_SSD_SEMANTIC_PLACEMENT`（`fs-api-design/API-设计文档.md` §18.2/§21，v1.9.0）**但实现 0 命中**。**专利检索：无证据**——全仓 `git grep '专利\|patent'` 只命中 `LICENSING.md` 的 `BSD-2-Clause-Patent`（许可条款，不是检索）。 | ⚠️ 漂移（SSD 本体/discard ✅；语义化放置**指空**；**专利检索无任何记录**） | **有（范围）**：`01-铁则.md` 人类交底「**全量整库**，不做延后/排除。**唯一例外 = SSD 混合加速（NAND/SLC 缓存）**（专利风险）。SSD 本身及 discard/TRIM/**语义化放置在范围内**」；**无（专利检索是否已做）** ⇒ 需裁定 |
| **D2** | 定位加入"系统盘启动"〔`:10`〕 | **在范围内且有实物**：可引导卷概念贯穿——`INV-6`（可引导卷上引导文件表所指文件**豁免物理迁移**）、`AC-40.9`（可引导卷强制内核文件豁免，`allow_kernel_file_move` 被强制为 0 且**如实回报被强制**）、`AC-90.12`（内核文件进长期稳定连续区）、B0 EFI 只读驱动（`stfs_efi_driver.c` 装标准 `EFI_DRIVER_BINDING_PROTOCOL`）。 | ✅ 照做 | — |
| **D3** | 多进程隔离（C ABI + IPC）是否完整〔`:33`〕 | **单内核模块**：.sys 的独有内容 = 转译层，五包静态库链接进同一地址空间（`windows-driver/drvbuild.py`）；唯一的 IPC 客户端 `stfs_query_interface` 取表在 `A0-Windows集成层/ipc_client.c`，其自身注释写「本仓内**只有测试调用者**」，且 `A0/README.md` 明写「本批**不做 IPC**」。**定调侧只要"模块化 + 最小翻译层"**〔`原始设计语言.txt:14`〕——那一条**已做**。 | ⚠️ 漂移（追溯稿要的"进程隔离"没做；定调要的"模块化解耦"做了。**两者不等价**，本文件分开记） | **需裁定**（多进程隔离只在回溯稿里，定调原文无此词 ⇒ 是否仍算目标？） |
| **D4** | 设备级总账下放为**分区总账**（主/副总账在分区头+中部）〔`:52`〕；"需核对"= 有无"设备中间总账"残留〔`:254`〕 | **无残留**：`STFS_LAYOUT_LEDGER_PRIMARY_LBA == 65536`（32 MiB，紧跟兼容区，`20/stfs_disk_layout.h`）；副总账在分区中部（`30/stfs_storage_layout.h` / `storage.c` 的"冻结布局元数据区"枚举里含副总账及其隔离带）。全仓无"设备级/整盘总账"符号。 | ✅ 照做 | —（追溯稿判定"主动、正确"） |
| **D5** | 兼容区缩小至 32–64 MB，EFI 不整合〔`:53`〕 | **成立**：`STFS_LAYOUT_COMPAT_SECTORS == 65536`（= 32 MiB，`20/stfs_disk_layout.h`，注释「仅传统 BIOS 引导与引导配置；安全路径不读它」）；`d0_selfdesc.c` 把两个自述扇区钉在兼容区内。 | ✅ 照做 | —（追溯稿判定"主动、正确"） |
| **D6** | **🔶 已作废（2026-11-12）** · 单块段数 32 → **508 段/块，4G 块**〔`:54`〕；"需核对"= 链式寻道优化（**历史正文保留，见下方 §2.1 作废登记**） | **没做（且已被更高效力裁定取代）**：全仓 `git grep '508'` 在实现面 **0 命中**（只命中测试里的名字长度 508 B 与文档行号）。现形态 = `block_count`（u32，块数）+ 位置映射 `map_version`，无"508 段"这一层概念。 | ❌ 违反（设计原文的"508 段/4G 块"这一具体形态**不存在**） | **有（替代）**：`设计总纲:73` 整改清单 R1「块层改为「**位置映射 + 校验 + 原子提交**」；块头**不再内嵌下一跳**」⇒ 508 段的具体数字被 P1 位置论淘汰；**但"取消该数字"没有一句人话裁定** ⇒ 需裁定（把 D6 正式作废，别留在清单里当待办） |
| **D7** | 大文件 平铺 → **大块 + 链式**（508 段/块 + 链指针）〔`:55`〕；"需核对"= **链指针位置** | **链指针已退役**：`40/README.md` 逐字「**批 R1-v1退役**：内嵌 `next_blk` 的旧数据链**已退役**，`map_version == 0` 且 `first_blk != 0` 的旧字节按 **`CORRUPT`** 拒（单一格式：不认识即坏数据…**旧卷不再保证可读**）」；v2 块头 = `[used][flags][crc]`（`meta.h` 注释引《批次任务书-R1块层位置映射》§2「删除 `next_blk`」），块序唯一真相 = 位置映射。 | ✅ 照做（**但做的是"反 D7"**：链指针被删掉，改成位置映射） | **有**：`设计总纲:73` R1（同上）+ `设计总纲:732` 判分表示范「"v2 块头物理删除 `next`"…属**没做**⇒ 立即派活」（T12） |
| **D8** | 块大小**完全自适应，按文件感知**〔`:112`〕；"需核对"= 是否真跑通〔`:258`〕 | 见 **A9**：簇大小卷级固定三档，文件侧是预留两档 + 增长三档。**没有"按文件大小决定块大小"的代码**。 | ⚠️ 漂移 | **需裁定** |
| **D9** | 块数量**完全自适应，无硬上限**〔`:113`〕；"需核对"= 是否真跑通〔`:259`〕 ⇒ **已裁（2026-11-12）：128 = 临时闸门 / 债务 D-4，不是设计上限** | 见 **A10**（第二轮已细核）：主体表分片链 ✅ + 目录/文件链的防呆上限 = **卷总簇数**（`dir_chain_manifest`）✅；单对象 `STFS_META_OBJECT_MAX_CLUSTERS == 128` 仍是硬上限 ⚠️。 | ⚠️ 漂移 | **有**：`RULING-容量上限-彻底拆除.md`；**128 的定性待人类裁**（§4 第 5 条） |
| **D10** | 明确**不做介质感知，按文件感知**〔`:114`〕 | **成立**：全仓无"介质类型（HDD/SSD）"分支影响块/分配决策——`git grep -niE '介质感知\|medium_aware'` = 0；`70/reserve.c` 头注释明写"只按文件大小分档"；`stfs_sp_placement_t` 感知的是**设备块大小/偏移**（几何事实，不是介质类型），不违反 D10。 | ✅ 照做 | —（追溯稿判定"主动、正确"） |
| **D11** | 删除"逐层渗透"vs"整块蒸发"〔`:143`〕 | 见 **A1/A2/A3**（两者都没在生产上发生）。 | ❌ 违反 + ⚠️ 漂移（逐层渗透 ❌；整块蒸发 ⚠️ 零生产调用者） | **需裁定** |
| **D12** | EFI 挂载：**流氓做法 vs 标准 DriverBinding**〔`:188`〕 | **标准 DriverBinding ✅**：`g_binding` 填 supported/start/stop/version/image_handle，`g_bs->install_protocol_interface(&h, &k_guid_driver_binding, 0u, &g_binding)`（`B0-EFI只读驱动/stfs_efi_driver.c`）；SFSP 由驱动在 `Start` 内装到控制器句柄（`stfs_b0_driver_install`），不是应用侧"直接装文件系统协议"。**但真固件的 `ConnectController()` 路径未走通**（`B0/README.md` 自述"待查"），验收走的是应用自己遍历 DriverBinding 调 `Supported()/Start()`。**rEFInd：全仓 0 命中**（`git grep -i refind` = 0）⇒ 追溯稿担心的自动挂载稳定性**无任何可核证据**。 | ⚠️ 漂移（标准 DriverBinding 做了；"rEFInd 自动挂"既没验证也没登记） | **需裁定**（"未走通 ConnectController"是否可接受为一期验收口径） |
| **D13** | NAND 可选缓存（后期新增）〔`:213`〕"是否实现" | **明确不做，且不假装**：`stfs_st_nand_cache_probe`（`30/storage.h`）注释逐字「恒 0：NAND 属二期，整体冻结」「不产生任何 NAND 相关调用、不暴露任何 NAND 能力位」；`AC-30.9`「NAND 恒不可用」；`STFS_CAP_NAND_CACHE` 只预留不置位。 | ❌ 违反（没做）**但有明确人类裁定 ⇒ 合法偏离** | **有**：`01-铁则.md`「唯一例外 = SSD 混合加速（NAND/SLC 缓存）（专利风险）」+ `10-公共约定.md` §11「二期 · NAND 缓存（冻结）」+ `API-设计文档.md` §18.2「人类 2026-11-11：碰这个真的会被专利大棒砸的」 |

---

### 2.1 D6「508 段 / 4G 块」作废登记（**已作废（2026-11-12）**）

> **横幅：已作废（2026-11-12）。** 本节以上/以下的 508 段相关正文**保留原样不删**——历史要能查；
> 但**任何读者不得再把它当待办或设计目标**。

**裁定的两条理由（任一条都足够）**：
1. 「4G 块 / 508 段」是**内嵌 next 链的推导产物**；R1 v2 已让**独立映射块成为位置权威**（`map_version` 语义，
   `40-元数据引擎/file.c` 的 `stfs_meta_file_map_load_cap` 是唯一遍历面），推导前提不存在了。
2. 它本身就是《原始设计语言》第六节点名要拆掉的**「块数量上限」**（「不只是文件块大小适应，数量也有破锁适应」）。

**替代关系（谁接替了它）**：
| 被作废的形态 | 现在的形态 | 证据（符号名） |
| :--- | :--- | :--- |
| 508 段/块（单块最多 508 段） | **段表分片链**：一个映射块 ≤128 段，装不下串下一片（`next_map_blk` + `shard_index` + `runs_before`） | `stfs_meta_file_map_load_cap`、`段表链化-设计说明.md` |
| 4G 块（内嵌 next 链推导的块上限） | **`block_count`（u32）+ 位置映射为权威**，块序由映射回答、不靠链指针 | `stfs_meta_file_map_load` / `file_map_validate` |

**判据（机械可核，改坏会红）**：
```bash
# ① 作废横幅必须在，且必须落在 D6 行与 §2.1 两处
grep -c '已作废（2026-11-12）' handoff-2026-11-11/blocks/design-audit.md   # 期望 ≥ 2
# ② D6 行必须带横幅（按符号名/标题定位，不按行号）
grep -n '\*\*D6\*\*' handoff-2026-11-11/blocks/design-audit.md | grep -c '已作废'   # 期望 1
```
**负对照**：把 D6 行上的 `**🔶 已作废（2026-11-12）**` 删掉 ⇒ 上面第 ② 条输出 0 ⇒ 判据红。

**归属**：宣布 = Lead（并登记进 `01-铁则.md` 作废清单）；40 侧已由 **R1 v2 映射块**接替（本条即替代关系的取证）。
## 3. M1–M6 逐条（追溯稿自带记忆失真清单）

| # | 自查问题（原文 + 出处） | 仓库现状 | 判定 | 人类裁定 |
| :-: | :--- | :--- | :--- | :--- |
| **M1** | 成品是树形还是扁平？升层是延迟还是即时？〔`:82`、`:266`〕 | 见 **A4 / A7**：结构是树形（三层 + 父身份 + 直寻），**生产是单节点**；延迟升层的三个入口零非测试调用者。 | ⚠️ 漂移 | **需裁定** |
| **M2** | 跨文件区分发留痕 + 权威状态源，还是简化成"直接写目标日志"？〔`:98`、`:267`〕 | **第二轮改判（T7 交付后复核）**：60 的**盘上格式与读写面已在工作树里落地**——`xf_log.c`（untracked，2026-11-11 23:12）+ 头文件 6 个 add-only 面（`stfs_xf_log_bind` / `stfs_xf_region_commit_begin` / `stfs_xf_record_write` / `stfs_xf_region_commit_end` / `stfs_xf_record_read` / `stfs_xf_replay_run`）；记录 **32 B**（`STFS_XF_LOG_REC_BYTES`：entry_id / folder_id / file_id / lba / clusters / state / src_side / dst_conf / check）、头 **64 B**（`STFS_XF_LOG_HEAD_BYTES`，魔数 `XFL1`）、五态与恢复表逐行对应（`STFS_XF_REC_STATE_COMMITTED…DANGLING`）、判据 J1–J6（半写窗口不可见 / 重放零写盘 / 未知态不猜 / 单槽坏只丢该槽）。**但**：① **不在 HEAD**（`git ls-files 60/` 无 `xf_log.c`）；② **60 之外 0 调用者**（六个面全仓 grep 只有 60 自身与 `test/test_xf_log.c`）⇒ 40 的 rename/move 仍不调 60；③ 挂载路径无 `stfs_xf_replay_run` ⇒ "**权威状态源**"这一半仍无生产读者。 | ⚠️ 漂移（**已从 ❌ 上修**：格式与留痕面已做；权威状态源仍缺提交 + 接线） | **需裁定**（只剩"要不要一期上盘 + 谁调 replay"；追溯稿 M2 原问已答） |
| **M3** | 程序文件夹标记 / 元数据热缓存 / 读路径分级，Windows 侧是否完整落地？〔`:136`、`:268`〕 | **标记面 ✅ 已接**：`stfs_meta_dir_set_program_folder`（`40/dir.c`）→ API 成员 `dir_set_program_folder`（`05/assembly.c` 适配器 `ea_dir_set_program_folder`）；驱动 CREATE 传 `STFS_PROGRAM_FOLDER_INHERIT`。**检测/布局/热缓存 ❌ 零接线**：`stfs_prog_detect`、`stfs_prog_mark_*`、`stfs_prog_place_plan`、`stfs_prog_region_select`、`stfs_prog_kernel_placement_stable`（`90/detect.c`、`mark.c`、`layout.c`）在 90 之外 **0 命中**；90 自己登记 `AC-90.12`「**仍未具备**：把这段"长期稳定区"写进引导表/父日志的**落盘接线**」。 | ⚠️ 漂移（标记面做了并接上；检测/布局/热缓存/读路径分级没接上） | **需裁定** |
| **M4** | 块级整理 + 迁移中 + 断电恢复，是否实现？〔`:150`、`:269`〕 | **整理本体 ✅ 库在、仅工具可达**：`stfs_defrag_block_wired` / `_footprinted` / `_cooled`（`70/defrag.c`），冷却闸门唯一实现点 `stfs_cooling_gate_eval`（`70/stfs_block_alloc.h`）；驱动 `git grep 'defrag' windows-driver/` = **0**；公开 ABI `defrag` 超阈值时**如实 `STFS_ERR_NOT_SUPPORTED`**（`05/assembly.c`）。**"迁移中"写入侧 ❌ 零生产者**：`STFS_JOURNAL_ENTRY_STATE_MIGRATING` 只有读侧有牙（`journal_layout.c` 遇迁移中 ⇒ `RECOVERY_REQUIRED`），全仓唯一写入者在 50 的测试里。**断电续作 ❌**：脚印落地面 `stfs_defrag_block_footprinted` 零生产调用者；50 的 `stfs_journal_payload_link_append_chain`（脚印落点）零生产调用者；`50/README.md` 自述 `REPAIR`「**仍未做**…本入口只做勘察，**不假装修好了**」。 | ⚠️ 漂移 + ❌（整理 ⚠️；迁移中 ❌；断电续作 ❌） | **需裁定**（追溯稿把 M4 列为"容灾关键项"，至今无裁定） |
| **M5** | 兼容层五零是否被 Windows 适配层破坏？〔`:205`、`:270`〕 | 见 **A14**：20 层事实干净；**M5 担心的代码在驱动里，不在 20 层**——`windows-driver/stfs_win.c` 有 **30 处 `ExAllocatePoolWithTag`**（`git grep -c` = 30）。按 `20-兼容层与安全路径/开发包.md` 的归属，安全路径不做路径解析，**驱动 ≠ 兼容层**。 | ⚠️ 漂移（五零在 20 层成立；驱动侧动态分配大量存在，**是否算破坏须按归属裁定**） | **需裁定**（`VERIFY-20-ZERO.md` V10 同问） |
| **M6** | 性能模型数字是否被误当"已实测"对外说？〔`:228`、`:271`〕 | **没有被误用**：全仓 `git grep -nE '800-1500\|IOPS\|5-8 ?倍'` 在 README/文档 = **0 命中**；真实性能数字走独立仪器文档（`handoff-2026-11-11/PERF-IO-TRACE-2026-11-11B.md`，带 `BARRIER total=3 this-op=1` 这类**实测计数**，并如实记「真机 `FlushCount=0`」）。 | ✅ 照做（设计估算数字没有被当成实测） | — |

---

## 4. ❌ 违反 + 无裁定 ⇒ **要人类裁的**（本文件的核心产出）

> 排序按"与设计原文的距离 × 后果"。每条都满足：**设计原文明确要** + **仓库没有（或做反）** + **找不到人类裁定**。
> **第二轮状态**：#3 与 #5 经复核已上修（#3 → ⚠️ 已修待验；#5 → ⚠️ 待定性），**仍留在本表是因为它们仍需人类裁定**（一个是范围、一个是定性），不是因为"没做"。改判依据见 §0.1。

| 序 | 事项 | 设计原文 | 仓库事实（符号 @ HEAD 4124d17） | 为什么不能自己判 |
| :-: | :--- | :--- | :--- | :--- |
| **1** | **删除回收整条链在线上是空的** | `原始设计语言.txt:40`「标记这一颗树…空闲向下渗透」；`:42`「统一的一个文件"蒸发"」 | 整树标记：`dir_remove_entry` 只标被点名条目，注释自述"本批不做"；逐层渗透：`git grep '渗透'` = 0；整块蒸发：`stfs_delete_mark` / `stfs_reclaim_extents` 在 70 外 0 命中；真回收 `stfs_meta_recycle_sweep` 只有工具调、驱动 0 命中 | 三条路（渗透 / 整块蒸发 / 两者结合）**是互斥的产品形态**，选哪条决定 40 与 70 的接口重构方向 ⇒ 只能人类定（追溯稿 D11 就是问这个） |
| **2** | **SMART 协同从未发生** | `原始设计语言.txt:61`「协同磁盘本身的机制」；`设计意图抢救.txt:177`「定期采集，恶化超阈值触发迁移」 | `stfs_st_smart_poll` 在 30 之外 **0 调用者**；`smart_read` 宿主钩子只在测试里被赋值；驱动 `grep smart` = 0 | "协同"可以是最小实现（只在挂载时 poll 一次 + 恶化事件）也可以是完整策略（阈值迁移）；代价差一个量级，且涉及"谁付 I/O 预算" |
| **3** | **跨文件区"权威状态源"还没有生产读者**（第二轮上修） | `原始设计语言.txt:21`「跨文件的日志直接先划一个跨文件区」；`:23`「分发操作本身也留痕…抹除…标转移完成」 | **留痕面已做（WIP）**：`xf_log.c` + 32 B 记录 + 64 B 头 + 6 个 add-only 面 + J1–J6（见 §3 M2）。**仍缺**：① 未提交（HEAD 无 `xf_log.c`）；② 60 之外 0 调用者；③ 挂载路径无 `stfs_xf_replay_run` | 只剩一个纯范围问题：**跨文件区要不要进一期**（若进，谁在 rename/move 写记录、谁在挂载时 replay）。格式已不是障碍 |
| **4** | **断电后"按簇无感知修复"没有生产路径** | `原始设计语言.txt:16`「我要意外断电恢复后**直接按簇无感知修复**」 | `stfs_journal_replay_timed` 的调用者只有 `tools/stfs_use.c` 与 `tools/vm/uefi_journal.c`；驱动挂载路径 **0 命中**（`git grep 'replay\|recover' windows-driver/stfs_win.c` 只命中一行 `root_cluster` 注释）⇒ 待重放条目**不被应用**，挂载照常成功 | 这是"容灾承诺"的核心。若一期不重放，则"断电恢复 1–3 分钟"这条对外承诺必须改写 ⇒ 只能人类定口径 |
| **5** | **`STFS_META_OBJECT_MAX_CLUSTERS == 128` 的定性** ⇒ **已裁：临时闸门 / 债务 D-4（B4 前必拆），禁止写成「设计上限」**（2026-11-12，见 `40/FREEZE.md` §D-4） | `RULING-容量上限-彻底拆除.md` §1「单对象簇数：**不再用固定 2/128**：改为**按需增长**（分片对象各自可增长），仅保留一个**合理性上限**用于防呆」；§2.1「只保留一个**防呆上限**…且该上限要与**卷容量同量级**」；§4「`dd8e1b1`（…MAX_CLUSTERS 2→**128**）…⇒ **两者都把"目标"写成了新的硬上限** ✗」 | **两件事必须分开看**：① **"与卷容量同量级"那半已落地 ✅**——`dir_chain_manifest()` 用 `ctx->storage.cluster_count` 作防呆上限，`meta.h` 明写"单目录没有固定簇数上限…唯一防呆界限是卷的总簇数"；② **"不再受固定 128 约束"那半未达 ⚠️**——128 仍是每对象硬上限（`cow.c` 六处），且其注释自述"满容量主体表需要 129 簇 ⇒ 超越本上限"（现靠 C-46 分片绕过）。**代价已写清**：抬 128 会线性抬高调用方内存（4 KiB 簇下对象读缓冲 523 264 B、暂存 2 616 320 B） | 不是"拆没拆"的事实问题，是**定性问题**：128 算不算裁定说的"合理性上限"？若算 ⇒ 要写进裁定并说明它为何可以不与卷容量同量级（内存代价）；若不算 ⇒ 要派"对象头加簇链 / 换增长单位"的活。**两种动作完全不同，只能人类定** |
| **6** | **D6 的"508 段 / 4G 块"该不该正式作废** ⇒ **已裁：正式作废（2026-11-12）**，见 §2.1 | `设计意图抢救.txt:54`「508 段/块，4G 块；破 32 上限只需改数字」 | 全仓实现面 `508` = 0 命中；实际形态是 `block_count` + 位置映射 | R1 裁定（`设计总纲:73`）淘汰了"内嵌下一跳"，但**没有一句人话**说"508 段作废"⇒ 清单里它还是"待核"，会继续被下一个人当待办 |
| **7** | **"不做检测"这句话的读法** | `原始设计语言.txt:73`「不做检测：落设计规范铁则。」 | 全仓只被引用 1 次，且是当"必须实现快照/子卷"的依据；仓库同时有 `fs_check` / `progress_query` / `ledger_verify` 一整套检测面 | 两种读法（"不要 fsck 式检测" vs "检测必须成铁则"）导出**相反**的验收结论；我不替人类选 |
| **8** | **多进程隔离（D3）是否仍是目标** | `设计意图抢救.txt:33`（追溯稿）vs `原始设计语言.txt:14`（定调只说"模块化解耦 + 最小翻译层"） | 单内核模块 + 五包静态库（`drvbuild.py`）；A0 的 IPC 客户端自述"只有测试调用者" | 效力更高的定调原文**没有**"进程隔离"这个词 ⇒ 该目标可能已经自然消失，但没人宣布 |

---

## 5. 方法与证据（可复跑）

### 5.1 做过的（全部只读；**未跑任何门禁 / 测试 / 真机 / VM**）

| # | 命令（在仓根执行，均带 `HEAD` 以避开脏树） | 结果（本文件用到的数字） |
| :-: | :--- | :--- |
| ① | `git rev-parse HEAD` ；`git status --porcelain` 行数 | `4124d17…` / 工作树 **70 项**脏 |
| ② | `git grep -nE 'stfs_st_smart' HEAD -- '30-存储抽象层/*.c'`，再看 30 之外的命中 | 定义齐备 / **外部 0 命中** |
| ③ | `git grep -n 'smart_read' HEAD -- '*.c' '*.h'` | 赋值点全在 `30/test/`；驱动 0 |
| ④ | `git grep -n 'WRITE_TO_REPAIR' HEAD -- '*.c'` | 定义 + 读侧 + `30/test/test_main.c` 各 1；**生产 0** |
| ⑤ | `git grep -nE 'stfs_st_bad' HEAD -- '*.c'`（去掉 30 自身） | `40/ledger.c`（`stfs_st_bad_sector_report` / `_scan` 包装）+ `tools/stfs_use.c` + `verify/joint` |
| ⑥ | `git grep -n 'is_bad_cluster' HEAD -- '*.c' '*.h'`（去掉 70 自身） | 驱动 `WinAllocBadQuery`、工具 `use_bad_query`、探针 ⇒ **分配器跳过坏簇已接线** |
| ⑦ | `git grep -nE 'stfs_delete_mark\|stfs_reclaim_extents' HEAD -- '*.c'`（去掉 70 自身） | **0 命中** |
| ⑧ | `git grep -n 'stfs_journal_' HEAD -- '40-元数据引擎/*.c'`（去掉 `test/`） | **0 命中**（40 侧"判定归 40"无落点） |
| ⑨ | `git grep -nE 'plan_upgrade\|plan_downgrade\|layer_apply\|plan_alloc' HEAD -- '*.c'` | 只有 `50/test/` |
| ⑩ | `git grep -nE 'journal_replay\|recover' HEAD -- '*.c'`（去掉 test 与 50 自身） | 只有 `tools/stfs_use.c`、`tools/vm/uefi_journal.c`；**驱动 0** |
| ⑪ | `git grep -nE 'stfs_prog_detect\|stfs_prog_mark\|stfs_prog_place_plan\|stfs_prog_region' HEAD -- '*.c'`（去掉 90 自身） | **0 命中** |
| ⑫ | `git grep -n 'stfs_xf_' HEAD -- '*.c' '*.h' 40-元数据引擎/ windows-driver/ tools/` | 40/驱动 **0**；仅 `tools/vm/uefi_wiring.c` |
| ⑬ | `git grep -nE '#include *<(windows\|ntddk\|wdm\|winternl\|unistd\|fcntl\|pthread\|sys/)' HEAD -- '05…90'` | 只命中 1 行**注释** ⇒ 铁则 4 成立 |
| ⑭ | `git grep -cE 'malloc\|calloc\|realloc\|alloca\|abort\|__builtin_trap\|KeBugCheck' HEAD -- '20/*.c'`；同法 `git grep -c 'assert('` | **无输出 = 0 命中**（git grep 计数为 0 时不打印） |
| ⑮ | `git grep -c 'ExAllocatePool' HEAD -- 'windows-driver/stfs_win.c'` | **30** |
| ⑯ | `git grep -n 'place_hint\|SSD_SEMANTIC' HEAD -- '*.c' '*.h'` | **0 命中**（API v1.9.0 新面指空） |
| ⑰ | `git grep -nE '508' HEAD -- '*.c' '*.h' '*.md'` | 实现面 0（只命中名字长度 508 B 与文档行号） |
| ⑱ | `git grep -nE '专利\|patent' HEAD -- '*.md' '*.h' '*.c'` | 只命中 `LICENSING.md` 的 `BSD-2-Clause-Patent` |
| ⑲ | `git grep -ni 'refind' HEAD` | **0 命中** |

### 5.2 未核项（不冒充）

1. **未跑 `gate_all.py` / `use_e2e` / 各包 `build.py` / `mutate.py`** —— 脏树（70 项）+ `总纲:824-832` 禁止。
2. **未验证 api-coverage 的"当前缺口数"**：本文件引用的是 `verify/api-coverage-baseline.txt` 里自述的 **127**；该数字是否会随最近的装配工作下降，**未跑 `api_coverage.py` 核实**。
3. **未做断电/崩溃注入**：A2/A3/M4 的"没接上"结论只来自"没有生产调用者"的静态事实。
4. **未在真机/VM 复跑** D12 的固件连接路径、M5 的驱动运行时形态。
5. **未核 `windows-format/` 与 `windows-driver/lab/` 是否承载第二形态实现**（只按"不算生产"排除）。
6. **未核 `30/storage_badsector.c` 与 `storage_smart.c` 的工作树改动**（脏树，不进判定；见 §6）。

---

## 6. WIP 线索（**不是实现现状**，行号会失效，仅登记防误判）

开工时工作树里与本文件直接相关的未提交面（`git status --porcelain`）：

| 文件 | 为什么与本文件相关 | 若落库会让哪条判定过期 |
| :--- | :--- | :--- |
| `30-存储抽象层/storage_badsector.c`、`storage_smart.c`、`storage.h`、`README.md`、`FREEZE.md`、`test/test_discard_s2.c` | 坏道 / SMART 面 | **A11 / A13**（若在接 SMART 采集或修复写，这两条要重判） |
| `50-日志体系与恢复/journal.h`、`layer.c` | 升层/降层/日志契约 | **A4 / A7 / M1** |
| `70-文件块与分配/defrag.c`、`stfs_block_alloc.h`、`alloc_run.c`、`alloc_internal.h` | 整理 / 脚印 / 分配 | **A3 / M4** |
| `40-元数据引擎/cow.c`、`dir.c`、`ledger.c`、`meta.h` | 删除 / 回收 / 单对象上限 | **A1 / A3 / A10** |
| `90-程序文件夹优化/mark.c`、`stfs_progdetect.h`、`README.md` | 程序文件夹标记 | **M3** |
| `05-API装配层/footprint_sink.c`、`test_footprint.c` | 脚印落地面 | **M4**（"零生产接线"可能过期） |

**读法提醒**：本文件任何一条判定的有效期 = HEAD 仍是 `4124d17`。下一位读者引用前请先跑 `git rev-parse HEAD`。

---

## 7. 可派活面（按包分组，Lead 直接派给所有者）

> 口径：只列**设计有、代码有（或明确没有）、生产路径接不上**的项（判分表「做了但没接上」⇒ `设计总纲:720`「**必须修**，不是"待排期"」）。
> **不列**已由他人拥有的面（`A16` API 指空 127 条 = Lead 的 T3/T4；`M2` 跨文件区 = 范围裁定，见 §4 #3）。
> 每条给：**符号（接点）· 包 · 现状证据 · 该接谁**（所有者按 `CEMENT-FLOW.md` §三 人力切分）。

| # | 项 | 包 | 符号（接点） | 现状证据（@ HEAD 4124d17） | 该接谁 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| 1 | A3 删除后"整块蒸发"零生产调用者 | **70** + **40** | `stfs_delete_mark` / `stfs_reclaim_extents`（70）→ 接进 `dir_remove_entry`（40）；物理回收 `stfs_meta_recycle_sweep` | 70 外 **0 命中**；`stfs_meta_recycle_sweep` 只有 `tools/stfs_use.c` 调、驱动 `grep recycle` = **0** | **库-40**（在删除/清扫路径接 70 的蒸发面）+ **驱动-Win**（CLEANUP / 空闲清扫触发点） |
| 2 | A4 日志树在生产上只有单节点 | **驱动-Win** + **50** + **40** | `StfsWinJournalWire` 建区处（现写死 `layer=TOP` / `folder_id=1` / `parent=0`）→ 改调 `stfs_journal_plan_alloc` + `stfs_journal_head_patch_layer`；40 侧补"判定" | 所有生产建区点都 `folder_id=1 / parent=0`；`git grep 'stfs_journal_' 40/*.c` = **0** | **驱动-Win**（建子区）+ **库-40**（判定落点）+ **库-50-60-70**（执行面已备） |
| 3 | A6 `stfs_journal_plan_alloc` 零生产调用者 | **50** | `stfs_journal_plan_alloc`（独立 extent + ≥1 簇隔离带） | 只有 `50/test/test_main.c`、`50/test/test_alloc_seq.c` | **库-50-60-70**（出接点）+ **驱动-Win / D0**（谁建区谁调） |
| 4 | A7 延迟升层零触发 | **40** + **50** | `stfs_journal_plan_upgrade` / `plan_downgrade` / `layer_apply`；`PENDING_CHANGE` 无写入者 | 三入口只有 `50/test/test_main.c` | **库-40**（触发判定）+ **库-50-60-70** |
| 5 | A9 "块自适应"口径与设计原文不同 | **70** | `stfs_reserve_query`（两档）+ 增长三档（`grow.c`） | 簇大小卷级固定三档；预留**不按比例**（注释逐字"不随文件大小成比例放大"） | **先裁后派**：认了就由 **库-50-60-70** 改 `70/README.md` 口径并登设计承认记录；不认就派真自适应 |
| 6 | A11 写入即修复零生产触发 | **30** + **40** + **驱动-Win** | `STFS_BADSECTOR_WRITE_TO_REPAIR` / `STFS_ST_SCAN_REPAIR` → 调用方选 `action` | `WRITE_TO_REPAIR` 只有 30 自身 + 30 的测试；工具/驱动一律 `MARK_ONLY` | **库-40**（读错误路径选 action）+ **驱动-Win**（I/O 错误路径）——库侧已交付（任务板 T10） |
| 7 | A14 五零判据无牙 | **20** + **验证** | `stfs_sp_check_depth` 四处置信闸门；`20/build.py` 阶段 5 符号扫描 | 4 处闸门全拆掉 ⇒ 20 包 **352 项仍全绿**；`assert` 扫描不认 `abort` / `__builtin_trap` | **库-20-30** + **验证**（用例经 vtable 触发深度拒绝） |
| 8 | M1 树形+延迟升层 | — | 与 #2 / #4 同一件事 | 同上 | 并入 #2/#4，不单列 |
| 9 | M3 程序文件夹"检测/布局"零接线 | **90** + **40** + **80** | `stfs_prog_detect` / `stfs_prog_place_plan` / `stfs_prog_region_select` / `stfs_prog_kernel_placement_stable` | 90 之外 **0 命中**；90 自述 `AC-90.12`「仍未具备：…落盘接线」 | **库-80-90-D0** + **库-40**（落盘接线）+ **驱动-Win**（读路径分级） |
| 10 | M4 "迁移中"写入侧 + 断电续作 | **50** + **70** + **05** | `STFS_JOURNAL_ENTRY_STATE_MIGRATING`（无写者）、`stfs_journal_payload_link_append_chain`、`stfs_defrag_block_footprinted` | 唯一写者在 50 的测试；脚印两入口只有 70 的测试；驱动 `grep defrag` = **0** | **库-50-60-70** + **Lead/05**（footprint_sink 装配）+ **驱动-Win**（碎片率触发） |

**派活时的两条提醒（写给所有者）**：

1. **#2 与 #3 是同一根轴**：树形日志要成立，必须同时有"建区（plan_alloc）"和"判定（40 侧）"。只接一边 = 又造一棵单节点树。**建议同批做，或先 #3 后 #2**。
2. **#6 与 #10 都会写盘上的"进行中"状态**：两者都要求"先登记、后释放"的硬顺序。若同批做，先把顺序判据（fail-closed：未接线就一个簇都不放）钉死，再动写路径。

---

## 8. 8 条裁定的照做复核（2026-11-12 · 第三轮）

> **裁定文**：`F:/Workspace/STFS-COORD/05-设计裁定-2026-11-12.md`（209 行，人类授权「设计裁定自由选择」）。
> **复核基线**：`HEAD = 37dfc26`（2026-11-12 00:33:53），工作树 **93 项**脏。
> **三层证据口径（写死，防混淆）**：
> ① **HEAD** = 判定层（本表"判定"只认它）；② **工作树 WIP** = 线索层（注明"未提交"，不改变判定）；
> ③ **判据脚本** = 执法层（`verify/ruling_gates.py` 自己的状态，单列，见 §9-B）。
>
> **一句话**：**8 条里 0 条在 HEAD 上完整落地**；工作树里 4 条在推进（R2/R3/R4/R5），R6 的"铁则登记"已落、
> R1 只覆盖"蒸发+脚印"、R7/R8 完全没动。**其中 2 条的"绿"是判据假绿（R1/R2）、2 条的"红"是判据永远红（R5/R6）**。

| # | 裁定要求（要点） | HEAD 事实（判定层） | 工作树 WIP（线索层） | 判定 | 判据现状 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| **R1** | 删除回收是**一期门槛**；整树标记 → 40、空闲向下渗透 → 40+50、整块蒸发 → 70 + **B10 脚印通道**；判据 = **生产路径**命中（tools 不算） | 整树标记：`tree_delete` / `渗透` 全仓 **0 命中**；整块蒸发：`stfs_delete_mark` / `stfs_reclaim_extents` 在 70 外 0 命中；`stfs_free_footprinted` 只有**注释 + 定义 + 声明**三处、**无调用点**；`stfs_meta_object_release_deleted` **HEAD 无此符号** | 40 `cow.c` 新增 `stfs_meta_object_release_deleted`，`dir.c` 的回收站清扫改调它（带脚印）⇒ **蒸发+脚印有 WIP**；但清扫调用者仍只有 `tools/stfs_use.c`，**驱动 0** | ❌ 没做（HEAD）／⚠️ 部分（WIP 只覆盖"蒸发+脚印"，"整树标记/渗透"仍 0） | ❌ **假绿**：`ruling_gates` 报 OK，但它把**定义/声明/注释**当生产命中（§9-B1） |
| **R2** | SMART 是**一期门槛**；驱动补**周期触发**（定时器/空闲路径）；无回调 ⇒ `available=0` 且**可见降级** | 驱动 `git grep 'smart' HEAD -- windows-driver/` = **0 命中** | Windows：`StfsWinSmartPollOnce`（挂载后**采一次**；注释自述"周期采集要定时器/worker，另一条改动线"）；Linux：`stfs_linux_health.c` **真周期**（`INIT_DELAYED_WORK` + 自重排 + `cancel_delayed_work_sync` + `pr_warn_ratelimited` 可见降级） | ❌ 没做（HEAD）／⚠️ 部分（Linux 达标；Windows 差周期） | ❌ **假绿**：判据只要求"该文件里出现过定时器 API"，而 `stfs_win.c` 有 **9 处**与 SMART 无关的 `KeSetTimer/KeSetEvent`（§9-B2） |
| **R3** | 跨文件区**必须有盘上形态且必须落盘**；"不调用 write_fn"是缺陷；判据 = 断电/被 kill 后重放能恢复 | `xf_log.c` **不在 HEAD**（`git ls-files 60/` 无它）；`stfs_xf_commit` 自述「绝不调用 write_fn」；40 对 `stfs_xf_*` **0 命中** | `xf_log.c`（32 B 记录 / 64 B 头 / 6 个 add-only 面 / J1–J6），`stfs_xf_record_write` **真调 write_fn**、`region_commit_end` 写 64 B 头；**但 40 仍不调、挂载无 replay** | ❌ 没做（HEAD）／⚠️ 部分（写路径有、调用方与重放无） | ❌ **锚错对象**：判据查 `stfs_xf_commit` 函数体有没有 write_fn，而 T7 的形态是**另立 log 层** ⇒ 按设计做完也永远红（§9-B3） |
| **R4** | 断电后「按簇无感知修复」是**一期门槛、最高优先级之一**；**挂载路径**必须调 replay；判据 = 跨进程/跨包生产路径命中 | 驱动 `git grep 'replay' HEAD -- windows-driver/` = **0 命中** | `stfs_win.c` 有 `stfs_journal_replay_timed` 调用，但它在 `g_stfs_rw_optin` **默认 0** 的分支里（注释逐字"下面整段不执行，机器行为逐字不变"）⇒ **不是生产路径**；50 的 `REPAIR` 仍自述"仍未做" | ❌ 没做（HEAD）／⚠️ 部分（有代码但**默认关**） | ❌ **假绿**：判据命中的是 50 自己的声明 `stfs_journal_recovery`（`journal.h` 的 typedef/声明），**不是挂载路径**；真实调用 `_timed` 因词边界匹配不上（§9-B4） |
| **R5** | 128 **不是设计上限**，是**临时闸门 = 债务 D-4**；禁止表述「设计上限」/「与卷容量同量级」；**到期未拆 ⇒ 门禁红** | 全仓无 D-4；`stfs_meta_layout.h` 定义处注释仍是"2026-09-28 容量批次：由 2 提到 128"；无任何禁止表述检查 | `40/FREEZE.md` §D-4 已登记（定性 + 禁止表述表 + 判据命令 + 负对照）；`stfs_meta_layout.h` 定义点注释已改「一期临时闸门 = 债务 D-4，不是设计上限」；`ruling_gates` 的 `r5_128_gate` 已写 | ⚠️ **部分**：登记 ✅、注释 ✅、**门禁未生效**（脚本 untracked、**未进 gate_all**）、**无到期机制** | ❌ **永远红**：把否定语境（"不是设计上限"）当违规；且债务表按**文件名**找（D-4 在 `FREEZE.md` 内）（§9-B5） |
| **R6** | 508 段 / 4G 块**正式作废**；D6 文档顶部加横幅 + 写清替代关系；`01-铁则.md` 作废清单登记；**不删历史正文** | 实现面 `508` = **0 命中**（代码**没有**按 508 推导，✅）；仓内 D6 文档无横幅 | 协调目录 `01-铁则.md` 已有**作废清单 + D6 条目**（两条理由 + 替代关系 + 归属，✅）；D6 横幅落在 `handoff-2026-11-11/blocks/design-audit.md`（§2.1 + D6 行） | ⚠️ **部分**：铁则登记 ✅、代码无残留 ✅、横幅 ✅（但在交接块、不在仓内受版本控制的规范里） | ❌ **永远红**：判据显式**排除 `handoff/`**，而横幅正在 `handoff/`（§9-B6） |
| **R7** | 「不做检测」只有**唯一读法**：不要靠事后检测，把要求写成规范铁则（门禁 ≠ 巡检）；写进 `01-铁则.md` | 协调目录 `01-铁则.md` **无该条**（`grep '不做检测' / '判据 ≠ 检测' / '事后检测'` = 0） | 无 | ❌ 没做 | ✅ 判据正确（会红，且红线指对了） |
| **R8** | 多进程是目标：**L1** 同实例多进程并发正确（一期）、**L2** 卷头 owner 租约 + CAS 挂载（一期）、**L3** 多写者（排除但预留 `lease_epoch` 契约位）；判据 = L2 去掉 CAS ⇒ 双写者后 consistency 必红 | 无 `owner_lease` / `write_lease` / `lease_epoch`（全仓 0）；无 CAS 挂载；L3 文档无"不支持两个写者" | 无（`40/meta.h` 只有无关的 `release_cooled` / `owner_a`） | ❌ 没做（三层全无；**L1 的并发判据已存在但从不执行**，见 §9-A1） | ✅ 判据正确（会红），但只覆盖 L2，不覆盖 L1/L3 |

**复核中发现的三个"文字改完就当做完"的典型**（Lead 特别点名的两类，各命中）：

1. **R5**：注释改了、FREEZE 登记了、判据脚本写了 —— 但**脚本不在门禁里、且自身永远红** ⇒ 事实上**没有任何机器在拦**。
2. **R6**：横幅加了、铁则登记了 —— 但**判据看不到横幅**（排除 `handoff/`）⇒ 作废这件事在机器面**没有证据**。
3. **R4**：代码写了 —— 但在**默认关的分支**里 ⇒ grep 到调用点 ≠ 生产路径命中（正是裁定自己写的判据要求"跨进程/跨包生产路径"）。

---

## 9. 新审查面：判据形同虚设（"存在但没人调"）

> Lead 给的范本已验证：`test_kernel_types.c` 一直存在、被文档当防漂移判据、但从未被任何构建执行
> —— **该例已由 `1e01ace` 修好**（`05-API装配层/build.py` 的 tests 列表已含它）。
> 我按同一口径做**可达性分析**：根 = CI（`.github/workflows/*.yml`）+ `verify/gate_all.py` + `verify/run_all.py`
> + 各包 `build.py` + `tools/use_e2e.py` + `verify/joint/run_joint.py`；
> 边 = 文件文本里出现另一文件的 basename（传递闭包）。脚本：`F:/Workspace/.tmp-design-audit/reach.py`（可复跑）。

### 9-A. 六个"存在但没人调"的测试入口（可达性实测）

| # | 文件 | 它自称是什么判据 | 谁调它 | 后果 | 该接谁 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| **A1** | `verify/selftest_driver_share.py`（+ `verify/test_driver_share.inc.c`） | share 模式 / delete-pending / open table / 名字上限；**4096 例 share 矩阵**、PASSIVE-only ERESOURCE、并发争用 | **0**（不在 gate_all、不在 CI） | **这正是裁定 8 的 L1 判据**（"同一实例下多进程并发正确：IRP 级互斥、句柄隔离"）——**判据已存在，但从不执行** ⇒ L1 永远既不能判绿也不能判红 | **验证**（接进 gate_all mandatory）+ **drv-win**（补 N 进程压测） |
| **A2** | `verify/selftest_no_hardcoded_names.py` | 证明 `check_no_hardcoded_names.py` **有牙**（常量头镜像名改一字 ⇒ 门禁必须红） | **0** | 该自测是 `check_no_hardcoded_names.py` **全仓唯一引用点** ⇒ 两者一起空转：**"硬编码名守卫"从未被执行过** | **验证** |
| **A3** | `tools/test_header_change_rebuild.py` | 防"改头文件后跑陈旧 exe"的假绿（T18 事故的防线：改 `D0_VBR_OEM_ID` ⇒ 不删 exe 直接跑 ⇒ 必须先自建再变红） | **0** | **防线本身空转**：陈旧构建导致的假绿没有任何机器在防 | **tools + 验证** |
| **A4** | `tools/test_mkfs_selfdesc.py` | `d0_mkfs --whole-disk` 分区自述五条验收（VBR / 偏移 1024 超级块 / 整扇区覆盖 / 快速格式化 / 脏盘免疫） | **0** | 五条验收无机器执行；`verify/T18-缺口上报.md` 另记它"依赖调用者已构建 ⇒ 结论不自包含" | **tools**（先让它自建，再接门禁） |
| **A5** | `cement/test/minimal_fs.c` | 水泥契约的**参考最小 FSD**（README:133「15 断言全过」） | **0**（README:144 给的 `python cement/demo/build.py` **不编它**——该脚本 47 行只编 `stfs_cement_demo.c`） | 文档给了一个**跑不到它**的命令；"15 断言全过"无任何可复现来源 | **cement / Lead**（要么进 build.py，要么改 README 并注明手工编译） |

> **口径说明**：不是所有零引用都错（有的是一次性器具/人工步骤）。本表只收**自称判据**且**无人工步骤声明**的五个；
> 第 6 个是 `verify/ruling_gates.py` —— 它 untracked、也不在 gate_all，而它是**8 条裁定的执法者**（见 9-B）。

### 9-B. `verify/ruling_gates.py` 自身的判据缺陷（实测 3 绿 5 红，其中 2 绿是假绿、2 红是永远红）

**实跑（只读，2026-11-12 00:5x）**：

    === 8 条设计裁定的机械判据（fail-closed：找不到证据 = 红）===
      OK   裁定1 删除回收（生产路径）   stfs_meta_object_release_deleted: 生产 3 处 / tools 0 处；stfs_free_footprinted: 生产 4 处 / tools 0 处
      OK   裁定2 SMART 周期触发       周期调用点：['linux-driver/stfs_linux_health.c', 'windows-driver/stfs_win.c']
      FAIL 裁定3 跨文件区 write_fn    60 的 stfs_xf_commit 函数体里找不到 write_fn 调用
      OK   裁定4 挂载路径 replay      recovery=['50-日志体系与恢复/journal.h', '50-日志体系与恢复/recover.c'] replay=[]
      FAIL 裁定5 128 闸门=债务 D-4    禁止表述命中：RULING-容量上限-彻底拆除.md（含「与卷容量同量级」）；40/FREEZE.md（含「设计上限」）…
      FAIL 裁定6 508 作废横幅         找不到 D6（508 段 / 4G 块）文档
      FAIL 裁定7 不做检测唯一读法      01-铁则.md 里没有唯一读法
      FAIL 裁定8 多进程 L2 租约+CAS    挂载路径找不到 owner 租约字段/CAS
    ==== ruling_gates：通过 3，失败 5 ====

| # | 缺陷 | 证据（可复跑） | 为什么会误判 | 修法 |
| :-: | :--- | :--- | :--- | :--- |
| **B1** | **R1 假绿：把"定义/声明/注释"当"生产调用"** | `git grep -n 'stfs_free_footprinted' HEAD` 去掉 `/test/` ⇒ 只有 **3 处**：`defrag.c` 注释(:195) + 定义(:624) + `stfs_block_alloc.h` 声明(:835)，**无调用点**；`stfs_meta_object_release_deleted` 在 **HEAD 不存在**（工作树才有） | `_refs()` 只排除 `/test/` 与 `test_*`，不区分"定义/声明/调用"；且它读**工作树**而非 HEAD | 判据要判"从驱动/05 的调用图可达"；至少排除"函数签名/声明/注释"形态；并锚 `git show HEAD` |
| **B2** | **R2 假绿：把"文件里有定时器 API"当"周期调用 SMART"** | `grep -cE 'KeSetTimer\|KeInitializeTimer\|KeSetEvent' windows-driver/stfs_win.c` = **9**（都与 SMART 无关）；而 `StfsWinSmartPollOnce` 注释自述"**只采一次**" | 判据在**整个文件**里找定时器关键字，而不是"SMART 调用点与定时器在同一个 worker 里" | 要求"周期性 re-arm 的调用"或"poll 与 schedule 在同一函数" |
| **B3** | **R3 锚错对象（按设计做完也永远红）** | `stfs_xf_commit` 按 T7 设计仍是**内存提交**；落盘在 `xf_log.c` 的 `stfs_xf_record_write`（真调 write_fn） | 判据把"必须落盘"钉在**旧函数体**上，与处置给出的形态（独立 log 层）不一致 | 改为"存在 write_fn 的真实调用点 **且** 40 的 rename/move 经该层"；或改用裁定给的判据（断电注入后能重放恢复） |
| **B4** | **R4 假绿 + 看不见真接线** | 命中 `50/journal.h` 的 `stfs_journal_recovery`（typedef/声明）与 `recover.c` 注释；真实调用是 `stfs_journal_replay_timed`（工作树 `stfs_win.c` :3666） | ① `PROD_DIRS` 含 **50 自己** ⇒ 库的声明算"生产"；② 词边界让 `stfs_journal_replay` **匹配不到** `_timed` | 符号表补 `_timed` / `recover_region`；排除"库自身目录"；要求命中点在 `windows-driver/` 或 `linux-driver/` |
| **B5** | **R5 永远红：否定语境误报 + 债务表按文件名找** | 被 flag 的包括 `stfs_meta_layout.h:186/188`「**不是**设计上限」、`FREEZE.md:585` 同款、以及**裁定文自身**的「与卷容量同量级」；D-4 实际在 `FREEZE.md` 的 §D-4（文件名不含"债务"） | 纯子串匹配；`DEBT_HINTS` 按 `p.name` 找文件 | 照 `FREEZE.md:607` **它自己写的口径**排除否定语境；债务表改为"内容含 D-4 行"而非文件名 |
| **B6** | **R6 永远红：判据排除了横幅所在目录** | 判据里逐字 `if rel.startswith("verify/") or rel.startswith("handoff/"): continue`；而横幅在 `handoff-2026-11-11/blocks/design-audit.md`（D6 行 + §2.1） | 排除面与处置落点冲突 | 二选一：把横幅**搬进仓内规范**（如根目录 `D6-作废登记.md`），或把 `handoff/blocks/` 白名单进判据 |
| **B7** | **执法者自身不在门禁里** | `git grep 'ruling_gates' HEAD -- verify/gate_all.py .github/workflows/` = **0**；`git status --porcelain verify/ruling_gates.py` = `??`（untracked） | 与 §9-A 同一类：存在但没人调 | 接进 `gate_all` 一步（含 `--self-test`） |

**自检的盲区（关键）**：`--self-test` 报 **8/0 全过**，但夹具只覆盖 R3 正负例、R5 两例、以及 R1/R2/R4/R8 的"空仓必红"。
**恰好没有覆盖 B1/B2/B4 这三种假绿形态**（定义当调用 / 无关定时器 / 库自身声明）⇒ 自检通过**不能**证明判据有牙。

## 10. 派活表 v2（裁定照做 + 空转判据；按所有者分组）

> 每条给：**谁能修 · 修什么（符号/位置）· 判据（可执行 + 负对照）**。

| 所有者 | 修什么 | 判据（可执行 + 负对照） | 对应裁定 |
| :--- | :--- | :--- | :--- |
| **库-40** | ① 整树标记 `stfs_meta_*tree_delete`（枚举子树 + 一次标记）；② 让驱动 CLEANUP / 清扫路径真调到 `stfs_meta_object_release_deleted`（WIP 已有定义，缺驱动触发点）；③ L2 卷头 `owner` / `lease_epoch` + 挂载 CAS + **可区分错误码** | ① R1：驱动侧删 5 万项用例，`alloc_walk` 能看到去向；**负对照**：去掉脚印 ⇒ 去向不可见 ⇒ 红。② R8-L2：两实例同时写挂载 ⇒ 第二个**明确失败**；**负对照**：把 CAS 改成"直接覆盖租约" ⇒ 双写者后 consistency 红 | R1、R8-L2 |
| **库-50-60-70** | ① 跨文件区**调用方接口**：让 40 的 rename/move 经 `stfs_xf_record_write` 落盘（现 40 对 `stfs_xf_*` 0 命中）；② replay 入口对齐（供驱动挂载调用） | R3：kill/断电后从跨区日志**重放恢复**；**负对照**：不落盘 ⇒ 恢复不到 ⇒ 红 | R3 |
| **库-05** | `stfs_ea_footprint_wiring_init` **装配进卷上下文**（现零生产调用者，只有 `test/test_footprint.c`） | R1 的"脚印通道"：蒸发/搬动后 `alloc_walk` 能按脚印追到去向 | R1 |
| **驱动-Win** | ① SMART 从 `StfsWinSmartPollOnce`（挂载采一次）改为**周期**（定时器/worker re-arm）；② replay 从 `g_stfs_rw_optin` 默认 0 的分支**移到挂载路径** | R2：poll 与 schedule 同函数 + 无回调时 `available=0` 且事件可见；R4：**注释掉 replay ⇒ 断电模拟后卷不可用 ⇒ 红** | R2、R4 |
| **驱动-Linux** | replay 接 `fill_super`（SMART 已达标：`stfs_linux_health.c` 的 delayed_work） | R4 同款负对照 | R4 |
| **Lead** | ① `01-铁则.md` 补 R7 唯一读法（「判据 ≠ 检测」）；② 定 D6 横幅的**仓内位置**（或给判据白名单）；③ 给 R5 一个**机器到期日**（B4 之前） | R7：判据绿；R6：判据绿；R5：到期未拆 ⇒ 门禁红 | R7、R6、R5 |
| **验证** | ① 修 `ruling_gates.py` 的 B1–B6；② 把它接进 `gate_all`（含 `--self-test`）；③ 把 §9-A 的空转件**接进门禁或明确废弃**（废弃要在铁则里留一行） | `--self-test` 必须覆盖 **6 种假绿形态**（定义当调用 / 无关定时器 / 库自身声明 / 否定语境 / 排除目录 / 只测正例）；`gate_all` 出现该步 | 全部 8 条 |

**两条排序建议**：

1. **先修判据，再修实现**：`ruling_gates.py` 现在是"2 假绿 + 2 永远红"，拿它当验收会让"没做"看起来做了（R1/R2）、让"做了"看起来没做（R5/R6）。
2. **R4 优先于 R3**：R4 是裁定里唯一被写进括号强调的承诺（"我要意外断电恢复后直接按簇无感知修复"），且工作树已有大部分代码（只差把默认关改成挂载路径）。

---

## 11. 一句话总纲（第三轮更新）

> **第一轮的 8 条"待裁"现在都裁了。第二轮复核的结论是：裁定全部有效，但照做还没发生——8 条里 0 条在 HEAD 上完整落地。**
> **工作树里 4 条在推进（R2/R3/R4/R5），1 条只做了一半（R1 的蒸发+脚印），2 条没动（R7/R8）。**
> **比"没做完"更危险的是"判据在骗人"：8 条裁定的执法者 `ruling_gates.py` 自报 3 绿 5 红，其中 2 个绿是假绿（把定义当调用、把无关定时器当周期），2 个红是永远红（否定语境误报、排除了横幅所在目录）。**
> **所以下一批的第一件事不是写实现，是先把判据修到"改坏会红、做对会绿"——否则我们会用一把坏尺子量出一堆假进度。**

---

## 12. 第四轮：裁定照做复核 v2（锚 = `STFS-RULINGS.md` + 仓内）

> **为什么重做**：Lead 指出第三轮判 R6/R7 为 ❌ 的根因是**结构性盲区**——`STFS-COORD/` 不在 git 里，
> 以 HEAD 为锚时裁定/铁则的落地**永远不可见**。已建仓内锚 `STFS-RULINGS.md`（8 条 + 通用纪律）。
> **本轮基线**：`HEAD = 8e4cb94`（2026-11-12 00:57:06），工作树 **111 项**脏；
> ⚠️ `STFS-RULINGS.md` 目前是 **untracked**（`git ls-files` 无它）——本轮按 Lead 指示把它当**裁定文本锚**使用，
> 但它要真正"机器可见且可回溯"，仍需进 HEAD。

| # | STFS-RULINGS 要求（逐字要点） | 仓内现状（@ HEAD 8e4cb94） | 判定 |
| :-: | :--- | :--- | :--- |
| **R1** | 整树标记 → 空闲向下渗透 → 整块蒸发，**必须走 B10 脚印通道**；生产路径命中（tools 不算） | `tree_delete` / `渗透` 全仓 **0 命中**；`stfs_free_footprinted` 只有注释+定义+声明（无调用点）；`stfs_meta_object_release_deleted` **HEAD 不存在**（仅工作树 `cow.c` / `dir.c`） | ❌ 没做（三条子链只"蒸发+脚印"有 WIP，且无驱动触发点） |
| **R2** | **周期触发**（不是"有函数没人调"）+ 无回调降级可见；判据要求 poll **与定时器同函数** | Linux ✅：`stfs_linux_health.c` 的 `INIT_DELAYED_WORK` + 自重排 + `cancel_delayed_work_sync` + `pr_warn_ratelimited`；Windows ⚠️：`StfsWinSmartPollOnce`（挂载采一次，注释自述周期另开线）。**两者都只在工作树**（HEAD 驱动 `grep smart` = 0） | ⚠️ 部分（Linux 达标；Windows 差周期；均未提交） |
| **R3** | `stfs_xf_commit` 必须调用 `write_fn`；断电后能从跨区日志恢复；**必须有正向面** | `xf_log.c` **不在 HEAD**；`stfs_xf_commit` 仍自述不调 `write_fn`；40 对 `stfs_xf_*` **0 命中**；WIP 里 `xf_log.c` 真调 `write_fn`（记录+头两处） | ❌ 没做（HEAD）；WIP 有写路径但无调用方、无重放 |
| **R4** | 挂载路径必须调 `stfs_journal_replay_timed`，**且在默认路径上**（不许只在默认关的开关分支里） | **Linux ✅ 默认路径**：`stfs_linux_recover()`（`stfs_linux_health.c`）**无条件**调 replay，失败即 `goto fail` 拒挂载（注释「拒绝挂载：不带着未重放的树跑」）；**Windows ❌**：`stfs_win.c:3774` 的调用在 `if (g_stfs_rw_optin != 0u)` 里，而 `g_stfs_rw_optin` 默认 **0** | ⚠️ 部分（Linux 满足；Windows 违反"默认路径"这一条） |
| **R5** | 128 = 临时闸门/债务 D-4；禁止表述「设计上限」/「与卷容量同量级」；**到期未拆 ⇒ 门禁红** | `40/FREEZE.md` §D-4 已登记（定性+禁止表述表+判据+负对照）；`stfs_meta_layout.h` 定义点注释已改；判据已写并进 gate_all | ⚠️ 部分（登记/注释/判据 ✅；**无到期机制**；判据仍读仓外 `STFS-COORD`） |
| **R6** | **仓内**（不是 `handoff/`）存在「已作废（2026-11-12）」横幅 + 铁则作废清单有它；代码面 508 推导 = 0 | 代码面 `508` = **0 命中** ✅；铁则作废清单已登记 ✅；**仓内横幅 = 0**（`grep '已作废（2026-11-12）'` 排除 `handoff/` 后为空） | ❌ 没做（缺"仓内"这一半；横幅仍只在 `handoff/blocks/design-audit.md`） |
| **R7** | 唯一读法 + 「判据 ≠ 检测」要写进**本文件 + `01-铁则.md`** | `STFS-RULINGS.md` 含该读法与「判据 ≠ 检测」✅（**untracked**）；`01-铁则.md` 含之（**仓外** `STFS-COORD`） | ⚠️ 部分（文本已写；**两个锚都不在 HEAD** ⇒ 以仓内为锚仍不可见） |
| **R8** | L1 并发正确（一期）+ L2 卷头 owner 租约/CAS（一期）+ L3 排除但预留 `lease_epoch` 契约位 | 无 `owner_lease` / `write_lease` / `lease_epoch`（全仓 0）；无 CAS 挂载；L3 文档无"不支持两个写者"；**L1 的 4096 例 share 判据仍零执行** | ❌ 没做（三层全无） |

**本轮 8 条的分布**：❌ 4（R1/R3/R6/R8）· ⚠️ 4（R2/R4/R5/R7）· ✅ **0**。
**与第三轮的差别**：R4 从"❌/⚠️（默认关）"细化为"**Linux 已满足、Windows 不满足**"；R7 从 ❌ 上修为 ⚠️（文本已写、锚未入仓）；R6 仍 ❌，且**原因从"看不见"变成"确实不在仓内"**。

---

## 13. 新审查面：每条裁定的「唯一执法者」

> 口径（Lead 定的）：**没有执法者的裁定 = 没裁**。本表逐个裁定问四件事：
> ① 谁在执法（门禁文件 + 函数）② 它在 `gate_all` 里吗 ③ 自检覆盖了哪些**假绿形态** ④ 它问的问题对不对（与裁定判据逐字比）。
> **"唯一"是实测的**：`grep -rlnE 'footprint|smart_poll|stfs_xf_|journal_replay|owner_lease|508|不做检测' verify/*.py`
> ⇒ 只有 `ruling_gates.py` / `wired_consumer.py` / `anchor_check.py` 命中关键词，后两者都不判这 8 条 ⇒ **8 条裁定共用同一个执法者**。

| 裁定 | 执法者（唯一） | 在 gate_all | 自检覆盖的假绿形态 | 它问的问题对不对 | 判定 |
| :-: | :--- | :---: | :--- | :--- | :--- |
| **R1** | `ruling_gates.r1_delete_reclaim` | ✅（:615-617） | 只覆盖「空仓必红」 | ❌ **把定义/声明/注释当生产调用**（`_refs` 未区分），且读**工作树**而非 HEAD | **假绿**（报 OK，实为 ❌） |
| **R2** | `ruling_gates.r2_smart` | ✅ | 只覆盖「空仓必红」 | ❌ 判据是"该文件里出现过定时器 API"，与 STFS-RULINGS 要求的「poll **与定时器同函数**」不符 | **假绿** |
| **R3** | `ruling_gates.r3_xf_commit` | ✅ | 有正例+负例（但都钉在 `xf_commit` 函数体） | ⚠️ 锚错对象：T7 的形态是**另立 log 层**，按设计做完也不会绿 | **永远红**（红得不是地方） |
| **R4** | `ruling_gates.r4_power_loss_replay` | ✅ | 只覆盖「空仓必红」 | ❌ **不判"默认路径"**：Windows 的调用在 `g_stfs_rw_optin==0` 分支里也照样绿（Linux 的合规掩盖了 Windows 的违规） | **假绿**（半真） |
| **R5** | `ruling_gates.r5_128_gate` | ✅ | 有正例+负例（**含否定语境**） | ✅ 与裁定判据一致（否定语境排除、D-4 按内容找） | **可信**（但读仓外 `COORD`） |
| **R6** | `ruling_gates.r6_508_void` | ✅ | **无自检** | ❌ **载体与裁定冲突**：STFS-RULINGS 要求"**仓内**（不是 `handoff/`）"，判据却**写死** `handoff-2026-11-11/blocks/design-audit.md` | **判据被改成能过**（最危险） |
| **R7** | `ruling_gates.r7_no_detection` | ✅ | **无自检** | ⚠️ 只读 `STFS-COORD/01-铁则.md`（**仓外**），不读 `STFS-RULINGS.md` | 半可信（锚错） |
| **R8** | `ruling_gates.r8_multiproc` | ✅ | 只覆盖「空仓必红」 | ✅ 符号级判据与 L2 要求一致（lease + CAS） | **可信（红得对）** |

**这张表的结论**：8 条裁定**只有一个执法者**，而它今天 **6 绿 2 红**——
**6 个绿里 3 个是假绿（R1/R2/R4）、1 个是"把判据改成能过"（R6）、2 个可信（R5/R7 的文本面）**；
**2 个红里 1 个红得不是地方（R3 锚错）、1 个红得对（R8）**。
⇒ **按"没有执法者 = 没裁"的标准：今天真正有可信执法者的只有 R8（红）与 R5（部分）**。

### 13-B. 孤儿普查自己也是假绿（本轮最刺眼的一条）

Lead 建了 `verify/orphan_criteria.py`（已进 gate_all :618-619）。它自报：

    === 孤儿判据普查：候选 213 个，没人跑的 0 个 ===

**但我第三轮列出的 5 个空转件一个都没少**，逐条复核仍在：

| 件 | 现在被谁"提到" | 有没有**执行**它 |
| :--- | :--- | :--- |
| `verify/selftest_driver_share.py` | `handoff/blocks/design-audit.md`（我的报告）、`STFS-RULINGS.md`（它自己写"零调用者"）、`verify/mock_win_driver_share.h`、`WORKFLOW-HANDOFF` | **没有**（gate_all / CI 全 0 命中） |
| `tools/test_header_change_rebuild.py` | `handoff/blocks/design-audit.md`、`PROGRESS-v1.10.0.md` | **没有** |
| `verify/selftest_no_hardcoded_names.py` / `tools/test_mkfs_selfdesc.py` / `cement/test/minimal_fs.c` | 同样只有散文引用 | **没有** |

**根因（判据口径）**：`orphan_criteria` 的"被提到"语料包含 **`.md`**，且 `SKIP_PARTS` **不排除 `handoff/`** ⇒
**一句散文就算"有人跑"**。最讽刺的是：**我自己的审计报告**（列出这 5 个名字）与 **`STFS-RULINGS.md`**（写明"它零调用者"）正是让它变绿的文本之一。
它的 `--self-test` 三条夹具里，正例是"被 gate_all 提到的门禁脚本 ⇒ 不抓"——
**没有一条覆盖"被文档提到但没人跑"这种形态**，而这正是现实里发生的那一种。

---

## 14. 判据可信度复检（第三轮 B1–B7 修没修）

> 对照 `verify/ruling_gates.py` 现版（342 行，untracked）逐条核。

| # | 第三轮缺陷 | 现版状态 | 证据 |
| :-: | :--- | :--- | :--- |
| **B1** | r1 把定义/声明/注释当生产调用 | ❌ **未修** | `r1_delete_reclaim` 与 `_refs` **一行未改**；仍报「`release_deleted`: 生产 3 处」，而它在 HEAD **不存在**（工作树才有） |
| **B2** | r2 把"文件里有定时器 API"当周期 | ❌ **未修** | `r2_smart` 未改；`stfs_win.c` 仍有 9 处与 SMART 无关的 `KeSetTimer/KeSetEvent` |
| **B3** | r3 锚错对象（钉在 `xf_commit` 体） | ❌ **未修** | `r3_xf_commit` 未改；T7 的落盘在 `xf_log.c` 的 `stfs_xf_record_write` |
| **B4** | r4 命中库声明 + 看不见 `_timed` | ⚠️ **修了一半** | ✅ 改成「.c 真实调用行 + 剥注释 + 跳过 typedef」并加了 `_timed`；❌ **不判"默认路径"**；❌ **报的行号错位**（剥块注释把多行压成一行 ⇒ 报 `health.c:59`，真实调用在 **:90**） |
| **B5** | r5 否定语境误报 + 债务表按文件名 | ✅ **已修** | 加否定语境排除（禁止/不许/不是/违反…）、逐行判、D-4 按**内容**找（`^#{1,6}\s*§?\s*D-4` / 表格 `**D-4**`） |
| **B6** | r6 排除横幅所在目录 | ❌ **反向修** | 从"排除 `handoff/` ⇒ 永远红"改成"**写死 `handoff/` 路径** ⇒ 永远绿"，与 `STFS-RULINGS.md` R6「**仓内**（不是 `handoff/`）」**直接冲突** |
| **B7** | 执法者不在门禁 | ✅ **已修** | `gate_all.py:615-619` 有 `--self-test` 与正式判定两步 |
| **B8（新）** | 判据读**仓外** `STFS-COORD/` | ❌ **未修** | `COORD = Path("F:/Workspace/STFS-COORD")` 仍在（:22），r5 债务表（:176）、r6 铁则（:212）、r7（:220）都读它 ⇒ Lead 要求的"改读 `STFS-RULINGS.md`、不再读 `STFS-COORD`""**未落实** |
| **B9（新）** | 自检覆盖不足 | ❌ **未修** | `--self-test` 仍 8 条：R3 正负例、R5 两例、R1/R2/R4/R8 空仓 ⇒ **不含 B1/B2/B4 三种假绿形态**，也不含 r6/r7（无自检） |

**一句话**：第三轮 7 条里修了 3 条（B5/B7、B4 一半），**最危险的两条（B1 把未来当现在、B6 把判据改成能过）一条没修、一条修反了**。

---

## 15. 派活表 v3（按所有者；只列"下一批真正该动手的"）

| 所有者 | 修什么 | 判据（改坏会红） | 关联 |
| :--- | :--- | :--- | :--- |
| **验证（最高优先）** | ① r1 改成"从驱动/05 的**调用图**可达"且锚 `git show HEAD`；② r2 改成"poll 与 schedule **同函数**"；③ r4 加"**默认路径**"判据（分支条件不得是默认 0）；④ r6 **撤掉 handoff 写死**，改判仓内载体；⑤ r5/r6/r7 改读 `STFS-RULINGS.md`；⑥ 自检补 B1/B2/B4/默认关/载体 五种假绿形态；⑦ 修 r4 行号错位（剥注释要保行数） | 每条新判据在 `--self-test` 里有对应"改坏"夹具；把现版 6 绿里的 3 假绿打成红 | §13、§14 |
| **验证（第二优先）** | `orphan_criteria`：① 语料排除 `handoff/` 与 `.md`（或"只认构建/门禁清单"）；② 自检补"被文档提到但没人跑 ⇒ 必须抓"；③ 把 5 个空转件接门禁或明确废弃 | 修完后它必须报出那 5 个（当前报 0） | §13-B |
| **Lead** | ① 把 `STFS-RULINGS.md` 与横幅**提交进 HEAD**（现在 untracked ⇒ 仓内锚仍不可见）；② R6 横幅落仓内（如根目录 `D6-作废登记.md`）；③ R5 给机器到期日 | `git ls-files` 能列出两者；r6 判据在仓内载体上绿 | R6、R7 |
| **drv-win** | replay 从 `g_stfs_rw_optin` 分支移到挂载默认路径；SMART 改周期 | R4：默认配置下 replay 生效（负对照=注入失败）；R2：poll 与 schedule 同函数 | R2、R4 |
| **库-40 / 50 / 05 / 70** | 同第三轮 §10（R1 整树标记+驱动触发点+footprint sink；R3 40 经 xf 落盘；R8 L2 租约+CAS） | 同 §10 | R1、R3、R8 |

---

## 16. 一句话总纲（第四轮）

> **裁定有了仓内锚，判定终于能落在同一层：8 条里 ❌4 / ⚠️4 / ✅0。**
> **但比"实现没做完"更值得记住的是这一轮的发现：8 条裁定只有一个执法者，而它 6 绿里 3 个假绿、1 个把判据改成能过。**
> **连"找孤儿判据"的那个门禁自己也在假绿——它把散文引用当执行，而让它变绿的正包括我这份报告。**
> **所以顺序不变、理由更硬：先修判据（B1/B2/B4/B6 + 孤儿普查），再修实现；否则每一轮"绿"都只是把问题挪到了没人看的地方。**
