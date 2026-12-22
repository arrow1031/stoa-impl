# VERIFY-50-40 —— F.50.01 日志重放 / F.40.03 快照·子卷：生产接线核对

> 2026-11-11 14:32 | **只读核对**（本文件是唯一写入）。
> 树：`F:\Workspace\nxfs-impl-wt-rename`（HEAD `35aaea5` ＋ 未提交改动 `windows-driver/stfs_win.c (M)`，14:32 现场复核）。
> 口径（按任务书）：**生产调用者只认 `windows-driver/` 与 `tools/`**；`*/test/`、bench、探针一律不计。
> 效力顺序：原始设计语言 > 设计总纲 > FREEZE > README > fs-api-design > T19。

## 0. 判定汇总

| ID | 能力 | 实现 | 生产调用者 | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| **F.50.01** | 日志重放 | 齐（含"生产面"`replay_wired`） | **驱动 0 处；工具只有"计数面"且只读** | **⚠️ 做了但没接上** |
| **F.40.03** | 快照 / 子卷 | 齐 | 快照面：`tools/stfs_use snapshot` 全接（实测通）；子卷建/销：**0 处**；驱动：**0 入口** | **⚠️**（快照 ✅ / 子卷建销 ⚠️ / 驱动面 ⚠️） |
| 附 | `50/README:598-599` 的「REPAIR 与载荷面仍未做」 | —— | —— | **这句仍然成立**（代码 + 实测双证，见 §3） |

一句话因果：
**日志写进了盘，但没有任何生产路径去读它、解释它**（`40/cow.c:1158-1167` 提交点真调日志桥，而驱动挂载路径一次重放都不做）；
**快照/子卷在元数据层与工具面是真跑通的**，只是 Windows 驱动面一行入口都没有，子卷的建/销在实现与 API 之间**没有生产消费者**。

---

## 1. F.50.01 日志重放

### 1.1 设计原文（逐字）

| 出处 | 引文 |
| :--- | :--- |
| `原始设计语言.txt:16` | 「……并在操作前分簇复制到缓存区（**我要意外断电恢复后直接按簇无感知修复**）。而一般文件操作过正常的文件系统机制，……**恢复机制按扇区来**。」 |
| `原始设计语言.txt:19` | 「动哪个文件就动哪个日志，那就按文件夹分日志区，**每在缓存记录够一个日志块就将该日志块下放日志**。」 |
| `原始设计语言.txt:25` | 「……同时**也不至于出现过大量重放**。」 |

> `原始设计语言.txt:16` 是最高效力来源：它把"断电后按日志/按簇修复"定为定调要求；`:19` 规定日志必须真下放到盘（不是只留内存）。

设计层的落地口径：

| 出处 | 引文 |
| :--- | :--- |
| `50-日志体系与恢复/README.md:451-453` | 「❌ **不执行检查点、不做恢复重放/分片扫描、不做移交窗口**：属后续批次（`checkpoint.c` 与 `recover.c` 的重放那半）；……**不假装验过**。」 |
| `50-日志体系与恢复/README.md:561-573` | §11.1「日志重放：从**计数**升级为**解释的接线**」；三条硬口径：①**未接线 ≠ 绿**（`NOT_SUPPORTED`）②**未知语义必上报** ③**懒解码也是红** |
| `50-日志体系与恢复/journal.h:807-809` | 「断电后重放（`AC-50.10`）：遍历日志树、逐条读取并校验父日志条目，**回报计数**。……**不许为了快而跳过校验**。」 |
| `50-日志体系与恢复/journal.h:824-826` | 「**未接线 ≠ 绿**。生产面 `stfs_journal_replay_wired()` 在接线表缺失、或某数据层没有解码器时，把该条计入 `entries_unwired` 并以 `STFS_ERR_NOT_SUPPORTED` 收场——**绝不假装重放已完成**。」 |
| `50-日志体系与恢复/journal.h:832-833` | 「计时面 `stfs_journal_replay_timed()` 的 ABI 与行为一字不动：它**只尽**「遍历 ＋ 校验 ＋ 计数」的义务（旧面），**不承担**载荷解释义务；需要解释的场合用接线面。」 |

### 1.2 实现（file:line + 函数名）

| 面 | 位置 | 事实 |
| :--- | :--- | :--- |
| 计数面（旧） | `50-日志体系与恢复/checkpoint.c:755-762` `stfs_journal_replay_timed()` | 注释「**只尽遍历 ＋ 校验 ＋ 计数的义务**」，实参 `ck_replay_core(ctx, NULL, out, NULL)` |
| 接线面（生产面） | `50-日志体系与恢复/checkpoint.c:770-805` `stfs_journal_replay_wired()` | 逐条把量表事实交归属层解码器（`ck_replay_decide()`，`:623-684`）；`applied == 0` ⇒ 计 `entries_unknown` 并 `NOT_SUPPORTED`（`:673-680`） |
| 遍历核心 | `50-日志体系与恢复/checkpoint.c:686-748` `ck_replay_core()` | 两面共用同一段遍历（`report == NULL` ⇒ 计数面，`:637-639`） |
| 检查点执行 | `50-日志体系与恢复/checkpoint.c:282/303/324` | `checkpoint_begin/_set_interrupt/_step` |
| 分片扫描 / 抢救 | `50-日志体系与恢复/recover_shard.c:314` / `:568` | `stfs_journal_recover_region()` / `stfs_journal_rescue()` |

**实现侧结论：代码齐，且作者自己把它标成"生产面"。**

### 1.3 生产调用者（穷举，非抽样）

| 位置 | 调用 | 说明 |
| :--- | :--- | :--- |
| `windows-driver/stfs_win.c:2549` | `stfs_journal_open()` | 打开日志上下文 |
| `windows-driver/stfs_win.c:2556-2583` | `head_read` / `head_init` / `head_write` | 探测根头；读不出就首建（`:2577-2582`） |
| `windows-driver/stfs_win.c:2591` | `StfsWinDiag(L"JrnRootSeen", hp.entry_count)` | **只把待重放条目数打进 diag**，不处理 |
| `windows-driver/stfs_win.c:2595` | `stfs_meta_journal_bind()` | 绑定 |
| `windows-driver/stfs_win.c:2601` | `stfs_meta_journal_set_commit_hook(stfs_journal_wire_meta_commit)` | 提交点写日志（**写侧真跑**） |
| **驱动全文件** | `stfs_journal_replay_*` / `recover_region` / `rescue` / `checkpoint_*` | **0 处**（14:32 复核，`grep -c` = 0） |
| `tools/stfs_use.c:4227` | `stfs_journal_replay_timed(&jctx, &tim)` | **只有计数面**；`jctx` 来自 `:4189` 的 `use_journal_open(..., read_only = 1)` |
| `tools/stfs_use.c:4289-4346` | `stfs_journal_rescue()` | `cmd_rescue()` 头注释「**只读**就是只读」（`:4276-4278`） |
| `tools/stfs_use.c` 全文件 | `stfs_journal_replay_wired` | **0 处** |
| 全仓（非 test） | `stfs_journal_replay_wired(` | **仅 1 处注释**（`50-日志体系与恢复/recover.c:26`），无调用点 |

写侧确认真的在跑（否则"没重放"没意义）：

| 位置 | 事实 |
| :--- | :--- |
| `40-元数据引擎/cow.c:1158` | `if (edit->ledger_dirty != 0u && ctx->journal_ready != 0u && ctx->journal_hook != NULL)` |
| `40-元数据引擎/cow.c:1167` | `rc = ctx->journal_hook(...)`；`:1155-1157` 注释：「桥返回非 OK ⇒ **不落提交点**……（那就是**恢复空转**的根源）」 |

**即：日志写了，没人重放。而 `cow.c:1155-1157` 的注释自己点出了这个结果的名称——"恢复空转"。**

### 1.4 实测（生产工具 `stfs_use.exe`，不是包内测试）

见 §5 的命令与原始输出。要点：

| 观测 | 实测值 |
| :--- | :--- |
| 日志桥真写条目 | `--journal-wire put /a.txt` ⇒ `entries_before=0 entries_after=2 appended=2`；第二次 ⇒ `2 → 4` |
| 计数面报"重放" | `recover` ⇒ `replay: entries_seen=4 replayed=4 rejected=0 nodes=1 tree_ok=1`；`recover_result: OK ... replayed=4` |
| **它到底写了没有** | `recover` 前后镜像 **sha256 逐字节相同**：`a4bee9c566939cedf6c791a3f6599c76d0edeaeba57e5dd45500139ef8b65d65`（`checkpoint`、`rescue` 亦然） |
| 抢救入口交出元数据账 | `rescue` ⇒ `metadata_done=1 payload_done=0 regions_scanned=3 kept=1 lost=0 covered=1` |
| 写意图被如实拒 | `rescue --repair` ⇒ `rc=-61 refusal=READ_ONLY` |

> `replayed=4` 是**计数器**，不是**应用**。`journal.h:832-833` 与 `README:571-573` 的文档口径是对的；但屏幕上的 `replayed=` 字样对现场读者有歧义（观察项 §4.3）。

### 1.5 判据（含反向自检）

**判据 R-50.01**
1. 写入被中断（日志已下盘、提交点未落）后，**生产挂载路径**（`windows-driver/` 或 `tools/` 的**写**路径）必须把日志条目**应用到盘上**，重挂后读回与"提交前/提交后"某一确定状态一致；
2. 且该次应用必须留下可核的"解释账"（`entries_explained > 0`、`entries_unwired == 0`）。

**反向自检（去掉实现 ⇒ 必须 FAIL）**
- 去掉 `stfs_journal_replay_wired()` 的全部调用点 ⇒ 判据必红。
- **现状就是这个反向自检的极端情形：生产调用点是 0 个**，所以判据 R-50.01 **今天直接红**。
- 第二重反向自检（防"用计数面冒充重放"）：`recover` 打印 `replayed=4` 而镜像 sha256 不变 ⇒ 即使把"计数面有输出"当作通过，判据仍然红。**两重反向自检今天都实测成立**。

### 1.6 判定：**⚠️ 做了但没接上**

- 实现齐（`checkpoint.c:755/770`、`recover_shard.c:314/568`），并被作者显式登记为"生产面"（`journal.h:824`）。
- 生产调用者：**驱动 0 处；工具只有只读计数面**。`replay_wired` 全仓非 test 调用点 **0**。
- 后果链：`40/cow.c:1167` 写日志 → `stfs_win.c:2591` 把 `entry_count` 打进 diag 却**不处理** → 卷照常挂载。
- 不是 ⛔ 假绿：`50/README:571`「未接线 ≠ 绿」与 `journal.h:824-826` 的口径一直没被改写，50 层没有站出来声称"已接"。
- 不能判 ✅：设计定调（`原始设计语言.txt:16`）要的是"断电后按簇无感知修复"；今天**生产上没有任何路径会应用一条日志**。
- **静默降级（红线 2）**：驱动在 `stfs_win.c:2591` 明知有待重放条目，却既不重放也不告警；对上层表现为"挂载成功"。只在一个 diag 计数器里留了痕，没有拒绝、没有降级状态、没有用户可见提示。

---

## 2. F.40.03 快照 / 子卷

### 2.1 设计原文（逐字）

| 出处 | 引文 |
| :--- | :--- |
| `原始设计语言.txt:71` | 「设计规范时就做了个神奇的规定：**API到实现必须对齐，API不能指空实现**（API指啥就得开发时做出来啥），实现需要啥API必须提供啥（倒逼机制）。」 |
| `原始设计语言.txt:73` | 「**不做检测：落设计规范铁则。**」 |
| `fs-api-design/stfs.h:913-914` | `stfs_snapshot_id_t snapshot;      /* 0 = 当前活动层 */` / `stfs_subvol_id_t   subvol;        /* 0 = 默认子卷 */` |
| `40-元数据引擎/meta.h:1910-1931` | `stfs_meta_snapshot_create/_destroy/_list/_info/_clone` ＋ `stfs_meta_subvol_create/_destroy/_list`，共 8 个入口 |
| `40-元数据引擎/FREEZE.md:64` | 冻结范围含 `snapshot.c` / `subvol.c` |
| `40-元数据引擎/README.md:315-324` | R-7「快照是 CoW：不复制数据；引用计数归包 70」；`:319`「`parent` 构成快照树：**有子节点不允许销毁**」 |
| `40-元数据引擎/README.md:536` | `AC-40.8`「快照创建不复制数据｜`copied_bytes == 0`；空间增量 == 元数据簇数（≤ 3）；快照根指向**原**元数据根；数据对象位置不变；旧根簇未被擦除；快照树父子销毁纪律；`COW` 克隆 0 数据簇 / `FULL` 克隆真拷贝且分配量可核验；子卷归属纪律」 |

> **诚实边界**：`原始设计语言.txt` 全文对 `快照|子卷|克隆|snapshot|subvol|版本|回滚` **零命中**（grep 0）。即该能力**不是**从最高效力原文推出来的口径，它的效力来自 `:71` 那条铁则（`fs-api-design/stfs.h:913-914` 既然把 `snapshot`/`subvol` 写进冻结的挂载选项，实现就不得指空）＋ 冻结范围（`40/FREEZE.md:64`）。按原样登记，不美化。

### 2.2 实现（file:line + 函数名）

| 面 | 位置 |
| :--- | :--- |
| 快照表装载 | `40-元数据引擎/snapshot.c:61` `stfs_meta_snapshot_table_stage()` |
| 建 / 销 / 列 / 详 / 克隆 | `40-元数据引擎/snapshot.c:97 / 204 / 264 / 292 / 313` |
| 子卷 | `40-元数据引擎/subvol.c:54 / 90 / 183 / 247`（`_table_stage / _create / _destroy / _list`） |
| **读面切换**（关键） | `40-元数据引擎/ledger.c:1512-1570` `stfs_meta_mount_view_route()`；宽度闸门 `:1567-1568`（u32 装不下 ⇒ 如实拒，不静默截断） |
| **挂载消费 opts** | `40-元数据引擎/ledger.c:2014-2032`：`opts->snapshot` / `opts->subvol` 真被消费；视图挂载 `read_only = 1`（`:2030-2031`）；两者同时给 ⇒ `INVALID_ARG`（`:2015-2020`） |
| 上下文留痕 | `40-元数据引擎/meta.h:1473-1474` `view_snapshot` / `view_subvol`（"挂的是谁"成为可观察事实） |

### 2.3 生产调用者

| 入口 | 位置 | 状态 |
| :--- | :--- | :--- |
| CLI 子命令分派 | `tools/stfs_use.c:7436-7437` → `cmd_snapshot()` | ✅ |
| `snapshot list/create/info/destroy/clone/subvols` | `tools/stfs_use.c:6185-6271` | ✅ 6 个动作全接 |
| 挂载视图 `--snapshot <id>` / `--subvol <id>` | 解析 `tools/stfs_use.c:7138-7142` → 填参 `:2128-2129` | ✅ |
| 生效只读位 | `tools/stfs_use.c:2141`（`mounted_ro` 取**生效值**）＋ 视图回显 `:2160-2166` | ✅ |
| **`stfs_meta_subvol_create`** | `windows-driver/` ＋ `tools/` | **0 处** |
| **`stfs_meta_subvol_destroy`** | `windows-driver/` ＋ `tools/` | **0 处** |
| 其余 6 个入口 | `tools/stfs_use.c` | 各 1-2 处 |
| **驱动面** | `windows-driver/stfs_win.c`：`stfs_meta_snapshot_*` / `stfs_meta_subvol_*` | **0 处**；全文只有两处无关字样（`:7262` 注释里的 "before-snapshot"、`:9152` 的 `ro.allow_cross_subvol = 0u`——那是 rename 的**禁止跨子卷**护栏，不是子卷功能入口） |

### 2.4 实测（生产工具，端到端；160 MiB 镜像）

| 步骤 | 实测 |
| :--- | :--- |
| `put /a.txt` = V1，`get` | sha `7a0bde5d…c44a9` 与源文件一致 |
| `snapshot create snap1` | `id=1 root_cluster=24 root_clusters=1 copied_bytes=0 clusters_allocated=3 rc=0 (OK)` ⇒ **`AC-40.8` 的 `copied_bytes == 0`、元数据簇 3 条同时成立** |
| `rm` + `put` = V2，`get` | sha `97f995a2…1452e`（与 V1 **不同**） |
| **`get /a.txt --snapshot 1`** | `get_result: OK`，落盘 sha = `7a0bde5d…c44a9` **== V1** ⇒ 读面真的切到快照根 |
| `get /a.txt --snapshot 99` | `rc=1`（**不回落活动层**；工具未打印原因，见 §4.4） |
| `get /a.txt --snapshot 1 --subvol 1` | `rc=1`（互斥，不猜调用方意图） |
| `put /b.txt --snapshot 1` | `mount(rw): ... read_only=1`；`put ... rc=-61 (READ_ONLY)` |
| `snapshot clone 1 sub1` | `mode=1(COW) subvol=1 copied_clusters=0 shared_clusters=1 rc=0` |
| `get /a.txt --subvol 1` | sha = `7a0bde5d…c44a9` ⇒ COW 共享的旧簇读得回来 |
| `snapshot info 1` | `root_cluster=24 root_clusters=1 writable=0 active=1` |

### 2.5 判据（含反向自检）

**判据 R-40.03-A（快照读面）**
1. 建快照 ⇒ 改写/删除文件 ⇒ `get --snapshot <id>` 必须返回**快照时刻的字节**（sha 与快照前一致）；
2. `copied_bytes == 0` 且元数据簇增量 ≤ 3；
3. 未知 id ⇒ **非零退出**（不许静默回落活动层）；
4. 视图写 ⇒ `READ_ONLY(-61)`。
→ **实测 4 条全过。**

**反向自检**：把 `ledger.c:2022` 的 `stfs_meta_mount_view_route()` 调用去掉，`--snapshot 1` 就落回活动层 ⇒ 读回 sha 必等于 V2（`97f995a2…`）而不是 V1（`7a0bde5d…`）。实测两者**确实不同**，所以这条判据对"路由是否存在"敏感（不是恒真的空判据）。第 3 条同理：路由被删 ⇒ `--snapshot 99` 会静默读活动层而不是 `rc=1`。→ **判据 A 通过，反向自检成立。**

**判据 R-40.03-B（子卷建/销生产可达）**
1. 存在一个生产入口（驱动或工具）能建出一个**非克隆来源**的子卷，并能销毁它。
→ **今天 FAIL**：`stfs_meta_subvol_create` / `_destroy` 在 `windows-driver/` 与 `tools/` **各 0 处调用**（`subvol.c:90/183` 实现齐、`meta.h:1925/1929` 声明齐，但无生产消费者）。唯一能产出子卷的路径是 `snapshot clone`（`tools/stfs_use.c:6251`）。
**反向自检**：再把 `snapshot clone` 去掉，则卷上一个子卷都造不出来，`subvols` 永远 0 ⇒ 判据必红。今天判据 B 本来就红，反向自检不改变结论。

**判据 R-40.03-C（驱动面可达）**
- Windows 侧能否建/挂快照与子卷 → **FAIL**：`windows-driver/stfs_win.c` 0 入口；`opts.snapshot`/`opts.subvol` 从未赋值（`:3074-3077` 只设 flags/cluster_size，`:3166-3170` 的 RW 重开同样不设）。

### 2.6 判定：**⚠️**（拆开看）

- **快照：✅ 全通**——实现齐、工具面 6 个动作全接、端到端实测通过、负对照（未知 id / 视图写 / 互斥）全部按契约红。
- **子卷读面：✅**（`--subvol` 视图、`subvols` 列表、`clone` 建子卷均实测通）。
- **子卷建/销：⚠️ 做了但没接上**——API 与实现都在，生产零调用（判据 B 红）。
- **驱动面：⚠️ 未接**——0 入口（判据 C 红）。
- 不是 ⛔：`40/README:536` 的 `AC-40.8` 与 `tools/stfs_use.c:6161-6167` 都如实登记了边界（"子卷根的回写本批未实现"，`ledger.c:2009-2011`），没有把"只读视图"说成"可写子卷"。

---

## 3. 复核 `50/README:598-599` 那句「REPAIR 与载荷面仍未做」

原文（`50-日志体系与恢复/README.md:598-599`）：

> 「- **仍未做**：`REPAIR`（⇒ `NOT_SUPPORTED` ＋ `refusal = REPAIR`）与载荷面（⇒ `refusal = PAYLOAD`）
>   ——本入口只做勘察，**不假装修好了**。」

**结论：这句仍然成立。** 三路证据：

1. **代码**：`50-日志体系与恢复/recover_shard.c:698-707`——`intent == REPAIR` ⇒ 只读卷返回 `READ_ONLY`（`:701-702`），读写卷返回 `NOT_SUPPORTED` ＋ `refusal = REPAIR`（`:705-706`）；`:708-712`——请求载荷面 ⇒ `NOT_SUPPORTED` ＋ `refusal = PAYLOAD`。
2. **恒零字段**：`recover_shard.c:691-692` `out->metadata_done = 1u; out->payload_done = 0u;`——`payload_done` 在整个包里**没有任何写 1 的地方**（`journal.h:1085` 注释即「本入口不做 ⇒ 恒 0」）。
3. **实测**（生产工具）：
   - `rescue` ⇒ `metadata_done=1 payload_done=0 refusal=NONE`；
   - `rescue --payload` ⇒ `rc=-4 (NOT_SUPPORTED)`、`refusal=PAYLOAD`、`payload_done=0`、`rescue_result: PROBLEM`（非 0 退出）；
   - `rescue --repair` ⇒ `rc=-61 (READ_ONLY)`、`refusal=READ_ONLY`。

> **口径校正（必须写明，否则会读成"REPAIR 已实测"）**：生产 CLI 的 `rescue` **只读挂载**（`stfs_use.c:4306` `vol_mount(v, 1, 1, ...)`），所以 `--repair` 先撞 `READ_ONLY`，**走不到** `recover_shard.c:705-706` 的 `REPAIR/NOT_SUPPORTED` 分支。即 REPAIR 的"未实现"今天只能由**代码**证明（分支存在且只返回拒绝），不能由工具实测证明。

---

## 4. 顺带发现（不改上面的判定，按红线 2 登记）

### 4.1 驱动挂载对"待重放条目"零反应（静默）
`windows-driver/stfs_win.c:2591` 打印 `JrnRootSeen(entry_count)` 之后直接继续（`:2595` 绑定、`:2601` 装钩子）。`entry_count > 0` 时**没有**拒绝挂载、没有降级、没有用户可见告警。按 `原始设计语言.txt:16` 的承诺，这里应是"先修好再交卷"；今天是"看得见、不处理、照常交卷"。

### 4.2 50 层的"另一半"（解码器）在全仓为零
`stfs_journal_record_decode_fn` / `stfs_journal_decode_verdict_t` 在 `50/` 之外**零命中**（40/70/90/A0 都没有解码器实现，也没有接线表构造函数）。所以 F.50.01 不只是"少一个调用点"：**即使今天有人在驱动里调 `replay_wired`，也只能拿到 `entries_unwired` ＋ `NOT_SUPPORTED`**（`checkpoint.c:640-644`）。要接上，必须先让 40/70/90 交出解码器。

### 4.3 `replayed=N` 字样与实际零写（观测面歧义）
`tools/stfs_use.c:4237-4239` 打印 `recover_result: ... replayed=%u`，值为 `tim.entries_replayed`（计数）。实测该命令**零写**（镜像 sha256 不变）。文档口径没错，但屏幕上"replayed"读起来像"已重放"。建议字样改为 `replay_probe` / `entries_would_replay`（**本文件不改代码**，只登记）。

### 4.4 工具挂载失败不打印原因
`tools/stfs_use.c:7364-7367`：

```
rc = vol_mount(&v, 1u, 1u, &robase);
if (rc != STFS_OK) { return use_exit(&v, 1); }

```

实测 `get /a.txt --snapshot 99` 只输出 `medium/view/geometry` 三行然后 `rc=1`，**没有 `rc=` 也没有 `rc_name()`**。对照 `cmd_recover` 用的 `rc_print("mount(read-only)", rc)`（`:4307`），这里少了同一份留痕。读者无法区分"快照不存在"与"设备读失败"。

### 4.5 50 的层/窗口入口零生产调用
`stfs_journal_layer_apply`（`layer.c:135`）、`stfs_journal_window_begin/_commit`（`layer.c:181/225`）在 `windows-driver/` 与 `tools/` **0 调用**。与 `50/README:605` 自述的「移交窗口边界（`AC-50.13` 仍登记未具备）」一致——不是新问题，只是把"确实没接"钉到 file:line。

---

## 5. 复现（命令 + 关键原始输出）

环境：Windows + Git Bash；镜像文件（非物理盘）；`stfs_use.exe` 为 **2026-11-10 22:46** 构建（`md5 16260cf02308a9e4549287227af9282c`）。
**二进制与源码的绑定**：本次引用的每条输出格式串都在当前树里逐条命中——`50 恢复探测 + 树自洽 + 重放计时`、`replay: entries_seen=`、`recover_result:`、`snapshot clone: snap=`、`view: snapshot=`、`rescue（50 抢救勘察`（`tools/stfs_use.c` 各 grep 命中 1-2 次）。
被核的 40/50/tools 源文件 mtime 均**早于**该二进制（`snapshot.c` 11-10 01:01、`subvol.c` 10-26、`ledger.c` 11-10 01:01、`checkpoint.c` 10-24、`recover_shard.c` 10-24、`stfs_use.c` 11-10 06:50）；**驱动结论只用文本证据**（`stfs_win.c` mtime 11-11 12:41，晚于二进制，未跑驱动）。

```bash
export MSYS2_ARG_CONV_EXCL='*'      # 关键：否则 /a.txt 会被 Git Bash 改写成 Windows 路径
cd /m/stfs-build/vf40
dd if=/dev/zero of=v40.img bs=1M count=160 status=none
../d0_mkfs.exe --whole-disk --image v40.img --table mbr --count-sectors 0 --cluster 4096
# → format: D0 rc=0 40 rc=0 / journal_init: root_area_cluster=2 clusters=2 ok / result: D0_MKFS_OK

U=../stfs_use.exe
M="--image v40.img --start-lba 2048 --count-sectors 325632 --recycle off"

# ---- F.40.03 快照 ----
$U $M put /a.txt v1.bin                 # 45 B
$U $M get /a.txt --out r_v1.bin         # sha == v1.bin (7a0bde5d…)
$U $M snapshot create snap1             # id=1 root_cluster=24 copied_bytes=0 clusters_allocated=3
$U $M rm /a.txt                         # --recycle off ⇒ 真删
$U $M put /a.txt v2.bin
$U $M get /a.txt --out r_v2.bin         # sha == v2.bin (97f995a2…)
$U $M get /a.txt --snapshot 1 --out r_snap.bin   # sha == v1.bin  ★ 判据 A
$U $M get /a.txt --snapshot 99          # rc=1（不回落活动层；无原因打印）
$U $M get /a.txt --snapshot 1 --subvol 1         # rc=1（互斥）
$U $M put /b.txt v1.bin --snapshot 1    # rc=-61 READ_ONLY
$U $M snapshot clone 1 sub1             # mode=COW subvol=1 copied_clusters=0 shared_clusters=1
$U $M get /a.txt --subvol 1 --out r_sub.bin      # sha == v1.bin
$U $M snapshot info 1                   # root_cluster=24 writable=0 active=1

# ---- F.50.01 日志重放 ----
../d0_mkfs.exe --whole-disk --image v40.img --table mbr --count-sectors 0 --cluster 4096
$U $M --journal-wire put /a.txt p1.bin  # journal_wire_result: entries_before=0 entries_after=2 appended=2
$U $M --journal-wire put /b.txt p2.bin  # entries_before=2 entries_after=4
$U $M recover                           # replay: entries_seen=4 replayed=4 ; recover_result: OK ... replayed=4
sha256sum v40.img                       # a4bee9c5…（recover 前后完全相同 ⇒ 零写）
$U $M rescue                            # metadata_done=1 payload_done=0 refused=0
$U $M rescue --repair                   # rc=-61 READ_ONLY / refusal=READ_ONLY
$U $M rescue --payload                  # rc=-4 NOT_SUPPORTED / refusal=PAYLOAD / payload_done=0
$U $M checkpoint                        # checkpoint_result: OK finished=1 entries_total=4

```

关键原始输出（原样摘录）：

```
########## get /a.txt --snapshot 1 ##########
  disk_layout          : 载荷内单块（first_blk=0, block_count=1, 块头 used=45）
  disk_read            : OK（独立按块头走链，45 B）
  两条路径互相一致     : MATCH
  落盘                 : r_snap.bin (45 B, 来源=file_read)
get_result: OK
io-count: writes=0 write_bytes=0 reads=25 read_bytes=98816（只读命令应为 0 写）
    7a0bde5d6fcc3910ab0052e1543d55237620e35379440be1123021e03a7c44a9 *v1.bin
    7a0bde5d6fcc3910ab0052e1543d55237620e35379440be1123021e03a7c44a9 *r_snap.bin

########## snapshot create snap1 ##########
snapshot create: name="snap1" id=1 root_cluster=24 root_clusters=1 copied_bytes=0 clusters_allocated=3 rc=0 (OK)

########## put /b.txt --snapshot 1 ##########
view: snapshot=1 subvol=0 read_only=1  （读面已切到快照视图）
mount(rw): label="StFS-VOL" cluster=4096 tables_present=0 tables_created=0 read_only=1
put /b.txt                        src=v1.bin bytes=45 -> rc=-61 (READ_ONLY) written=0 crc32c=0x00000000

########## recover ##########
  recovery: valid=1 source=PRIMARY reason=0 degraded=0 copies_differ=0 root_log_cluster=2 checkpoint_cluster=1 txn_id=6
  root_head: present（layer=0 folder_id=1 generation=1 entries=4）
  tree: consistent=1 nodes=1 links=0 dangling=0 cycles=0 gen_regress=0 entries=4 bad_cluster=4294967295
  replay: entries_seen=4 replayed=4 rejected=0 nodes=1 tree_ok=1 generation=1
recover_result: OK tree=PRESENT consistent=1 replayed=4
before:        a4bee9c566939cedf6c791a3f6599c76d0edeaeba57e5dd45500139ef8b65d65
after recover: a4bee9c566939cedf6c791a3f6599c76d0edeaeba57e5dd45500139ef8b65d65   ← 零写
after rescue : a4bee9c566939cedf6c791a3f6599c76d0edeaeba57e5dd45500139ef8b65d65
after checkpoint: a4bee9c566939cedf6c791a3f6599c76d0edeaeba57e5dd45500139ef8b65d65

########## rescue --payload ##########
  journal_rescue         rc=-4 (NOT_SUPPORTED)  [FAILED]
  report: refused=1 refusal=PAYLOAD read_only=1 metadata_done=1 payload_done=0 regions_scanned=3 region_count=3
  accounts: nodes_total(kept)=1 nodes_lost=0 nodes_covered=1 kept+lost=1 entries_kept=4 links_lost=0
rescue_result: PROBLEM refused=1 refusal=PAYLOAD metadata_done=1 regions=3 kept=1 lost=0 covered=1

```

---

## 6. 本次**未核**（诚实边界）

1. **真机/真物理盘没跑**：F.40.03 与 F.50.01 的运行证据全部来自 `--image`（文件镜像），不是物理盘；`--disk` 路径未使用。
2. **驱动没实跑**：`windows-driver/` 零重放/零快照入口是**文本穷举**（`grep -c` ＋ 逐个调用点读代码），没有在 VM 上抓 `JrnRootSeen` 现场。要变成"实测"，需在 `qemu-stfs-lab` 里跑一次掉电注入。
3. **`REPAIR` 的 `NOT_SUPPORTED` 分支没被工具走到**（工具只读挂载），只由 `recover_shard.c:705-706` 的代码证明。
4. `AC-40.8` 的"旧根簇未被擦除""数据对象位置不变"只做了间接核对（快照读回 sha 命中即证明旧根可用），**未**逐簇读盘比对。
5. **`F.50.02`（载荷链接）、`F.70.01/02` 不在本次范围**，未核。
