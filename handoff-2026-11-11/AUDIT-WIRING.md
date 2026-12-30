# 审计：设计/文档声称存在、代码有读侧、但没有写侧（wiring missing）

> 2026-11-11 10:55 | 审计员（只读，未改任何代码）
> 仓库：`F:\Workspace\nxfs-impl-wt-rename`，代码基线 = `windows-driver/stfs_win.c` mtime 2026-11-11 10:16。
> 起因：`host.barrier` 被读取却从未被赋值，导致 R-16「先数据、后提交点」在生产路径上不生效。
> **见一只蟑螂，必有一窝。** 本文件按同一方法（声称 → 读侧 → 写侧 → 判性质）系统排查。

## 零、判读口径与本次基线（避免误伤）

| 性质 | 含义 | 处理 |
| --- | --- | --- |
| **真缺失** | 应该生效但没接线/没消费者 | 缺陷，要修 |
| **故意跳过** | 源码写死状态 + 标记/注释 | 设计如此，登记防误追 |
| **如实降级** | 设备/宿主不支持时的 no-op，且**有可见出口** | 已知降级；再查"是否有人看这个出口" |
| **文档过期** | 实现已变、文档仍写旧行为 | 不是代码缺陷，但会误导运维与判据 |

**重要前提（与上一版草稿 `handoff-2026-11-11/AUDIT-WIRING.md` 不同）：**
`host.barrier` **已经接线**。`windows-driver/stfs_win.c:3029` 有
`d->mctx.storage.host.barrier = WinFlushBarrier;`（`WinFlushBarrier` 实现于 `stfs_win.c:2013-2076`，
真发 `IRP_MJ_FLUSH_BUFFERS` 并有界等待）。上一版草稿写"写侧无"已过期。
⇒ 但**工具链仍无屏障**（见主表 #1），所以 R-16 的"判据面"依然没有被行使过。

---

## 一、主表

| # | 声称(doc:line) | 读侧(code:line) | 写侧(code:line 或「无」) | 性质 | 影响 | 修法 |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | `40-元数据引擎/README.md:460-472` R-16「先数据、后提交点」默认开（B9）；`50-日志体系与恢复/FREEZE.md:621` | `30-存储抽象层/storage.c:808-813`（`if (ctx->host.barrier != NULL)` ⇒ 发 FLUSH、置 `device_barrier=1`）；`50-日志体系与恢复/journal_layout.c:513-516` | **驱动：有** `windows-driver/stfs_win.c:3029`（+ 形参校验 3027-3028）；**工具链：无**——`tools/stfs_use.c:2067-2075` 只装 40 层 host，没有任何地方给 `storage.host.barrier` 赋值 | 驱动侧：**已修复**；工具链：**真缺失** | 驱动 RW 挂载现在真有一次提交点前设备 flush（`FlushCount/FlushMs*/FlushRc` 记账于 2054-2073）。但 `image_e2e`/`use_e2e`/`verify/joint` 全部跑在 barrier=NULL 上 ⇒ **R-16 的保证在任何自动判据里都未被行使**，只能看到 `device_barrier_missing+1` | 给 `tools/stfs_use.c` 的 `storage.host` 接 barrier（文件介质用 `FlushFileBuffers`，物理盘用 `IOCTL_DISK_FLUSH_CACHE`）；否则在门禁台账里明确写"R-16 未验证" |
| 2 | `30-存储抽象层/README.md:345` AC-30.7「S.M.A.R.T. 归一化」；`30-存储抽象层/storage.h:249`（`smart_read`）；`storage.h:101-102`（"宿主驱动调用 `stfs_st_smart_poll`"） | `30-存储抽象层/storage_smart.c:188`（`if (ctx->host.smart_read == NULL)` ⇒ 走不可用分支）、`:203`（回调调用点） | **无**。全仓只有测试夹具赋值：`30-存储抽象层/test/test_main.c:103`、`:877`、`:1706`。驱动 `stfs_win.c:3027-3029` 只设 `struct_size/cookie/barrier`，**没有 `smart_read`**；工具 `stfs_use.c` 也没设 | **真缺失** | 产品上 `smart_available` 恒 0、`health_percent` 恒 0；`stfs_st_smart_poll` / `stfs_st_smart_normalize` 产品侧**零调用者**（见 §三.1 普查）。AC-30.7 的全部证据来自测试夹具 | 驱动用 `IOCTL_ATA_PASS_THROUGH`/`SMART_RCV` 实现 `smart_read` 并周期调 `stfs_st_smart_poll`；若产品不做，则把 AC-30.7 降级为"包内能力（宿主自备）"并在驱动 README 写明 |
| 3 | `30-存储抽象层/README.md:215-217` R-2「低优先事件交宿主回调」；`storage.h:239`「未提供回调时回报 `event_notified=0`」 | `30-存储抽象层/storage.c:240-242`（NULL ⇒ `STFS_ERR_NOT_SUPPORTED`）；调用方 `storage_badsector.c:794-801`、`storage_smart.c:235-244` | **无**。只有 `30-存储抽象层/test/test_main.c:104`、`:1707` 赋值 | **如实降级，但产品侧无人记录**（API 可见、运维不可见） | `STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING` 永不登记；`stats.events_notified` 恒 0（`storage.c:246`）；驱动没有任何 diag 键记录"丢了多少条低优先事件" | 驱动装 `event_notify`，至少累加一个 `EvDropped` diag 键；否则"可见降级"只停留在库内返回值，没人读 |
| 4 | `30-存储抽象层/storage.h:284-285`「可观测统计（只读；**测试与运维的断言面**）」 | `30-存储抽象层/storage.c:2447` `stfs_st_stats()` | **无消费者**。调用者只有 `30-存储抽象层/test/test_main.c:821/1459/1470`；驱动与工具零调用（普查见 §三.1） | **真缺失**（"运维断言面"不存在） | 15 个计数器（`read_errors/write_errors/crc_failures/repairs_*/bad_reports/bitmap_rebuilds/bitmap_evict_unpersisted/...`）在产品上不可见；驱动另起一套 `IoReads/IoWrites`（`stfs_win.c:2927`），与库内统计不互校 | 驱动把 `stfs_st_stats()` 的若干项落进 StFSDiag，或提供 IOCTL；否则删掉"运维断言面"这句话 |
| 5 | `verify/T19-生产消费者普查.md:193-196`「S2（discard/TRIM）的实施是接上的」；`30-存储抽象层/storage.h:663-767`（S2 契约）；`20-兼容层与安全路径/safepath.h:159-161` | `30-存储抽象层/storage.c:2118` `stfs_st_discard_capable`、`:2134` `stfs_st_discard_range`、`:2174` `stfs_st_discard_clusters`、`:2243` `stfs_st_batch_run_and_discard` | **跨包：无**（普查：四个入口的跨包调用者 = 0，只有 30 包内 + 测试）。驱动 `stfs_win.c:2878-2880` 明确 `caps = 0u; discard_sectors = NULL;` | **真缺失**（产品路径）；T19 的判定是**假绿** | 运行期 TRIM/UNMAP 在驱动上不存在；删除/截断不丢弃。只有**格式化期**经包 20 的 `stfs_phys_enable_discard`/`stfs_phys_discard_range` 生效（`tools/d0_mkfs.c:2017-2025`，能力来自 `tools/stfs_physdisk.c:1688` 读 `TrimEnabled`）。T19 把"包内生产引用"计为"已接线"，与它自己 §人类裁定（T19:176-182）冲突 | 驱动实现 `discard_sectors`（`IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES`）并在删除/截断提交后调用 `stfs_st_discard_clusters`；或把 T19:193-196 改判为"未接线" |
| 6 | `40-元数据引擎/dir.c:1060-1069`（人类裁定「回收站默认开启、30 天宽限」+ 落地口径）；`meta.h:1297-1302`（`struct_size==0` ⇒ 默认开）；驱动文档 `windows-driver/README.md:140`「CLEANUP：`stfs_meta_dir_remove`（**完整墓碑 + 属性槽清零**）」 | `40-元数据引擎/dir.c:968-992`：`rec_en!=0 && rec_grace!=0` ⇒ 走 **RECYCLE 标记**（保留名字/主体/属性槽，`mark_only=1`），不释放簇 | **驱动：无**。`grep recycle windows-driver/stfs_win.c` = **0 命中**：从不 `stfs_meta_recycle_configure`、从不 `sweep`、无恢复入口 | **真缺失**（默认开启的能力无产品消费者） | 驱动上的删除 = "对活查询隐藏 + 簇不归还"：`dir_remove_entry` 全程不调 `stfs_meta_object_free`（`dir.c:895-1053`），主体行也不置 DEAD ⇒ 下次挂载重建分配器时 `stfs_meta_alloc_walk_used` 仍把该行的对象链算作已用（`ledger.c:2492`）⇒ **空间不会因删除而回收**。只有 `sweep`（置 DEAD + 归还，`dir.c:1677-1699`）才回收，而产品上**没有 sweep 调用者**（只有 `tools/stfs_use.c:6308` 手工子命令），30 天宽限**永不执行**。驱动 README:140 的"完整墓碑 + 属性槽清零"在默认配置下**不成立**（`dir.c:957-963` 明确改成保留名字/属性的 RECYCLE 标记） | 两条路选一：① 驱动 RW 挂载前显式 `stfs_meta_recycle_configure(enabled=0, grace=0)`（退回 TOMB，与 README 一致）；② 接 `sweep`（挂载时/定时）+ 提供恢复入口。无论哪条，先改 README:140 |
| 7 | `05-API装配层/README.md:3-4`（"把各核心包接成 `stfs.h` 的对外 ABI"）；`05-API装配层/README.md:41`（"info 为**唯一**已装配成员"）；`fs-api-design/stfs.h:1814` | `05-API装配层/assembly.c:696-770` 装配表（46 个成员，`05-API装配层/test/test_assembly.c:382` 自证"已装配成员 46 个"）；`assembly.c:814` `stfs_query_interface` | **产品取表者：无**。唯二非测试调用点：`A0-Windows集成层/ipc_client.c:28-34`（A0 本身不在驱动路径）、`tools/api_write_probe.c:998`（探针）。驱动 `stfs_win.c` 零命中（直接用 `stfs_meta_*`） | **真缺失**（公开 ABI 无产品消费者）+ **文档过期**（README:41 说 1 个成员，实际 46） | 冻结的交付面 `stfs_api_v1_t` 与出货路径无关；任何"46 个成员已装配"的绿灯都不约束驱动。A0 的注释早已自承"表挂满了，没有人取"（`A0-Windows集成层/ipc_client.c:7`），但"修法"落在一个同样未接产品的层里 | 明确裁定：驱动是否必须经 05 取表；若继续直连 `stfs_meta_*`，就在 `fs-api-design/README.md` 与驱动 README 写明"驱动绕过公开 ABI"，并把 05 的验收口径改成"有产品取表者才算" |
| 8 | `60-跨文件区/README.md:4`（批 60-D 交付）；`:48`（`AC-60.10/.11/.12` 移交原子/区满/回收顺序） | `60-跨文件区/stfs_crossfile.h:394` `stfs_xf_window_run`、`:475` `stfs_xf_handover_replay`、`:550` `stfs_xf_reclaim_reclaim` | **无产品调用者**：`verify/wired-baseline.txt:58-74` 登记 17 个 `stfs_xf_*`；普查跨包消费者只有 `tools` 4 处（镜像工具）与测试 | **真缺失**（按 T19:176-182 人类裁定："凡未接线的实现面一律按必须修"） | 跨文件移交/回收/窗口在盘上永不发生；AC-60.5~.7 的"即刻生效"只发生在纯函数测试里 | 接上层（40/50 的移交窗口）或由人类显式列入"明确排除"档；不能继续靠 baseline 棘轮当绿 |
| 9 | `80-翻译层与热缓存/README.md:4-6`（三批均已落地）；`:65-88`（AC-80.1~.13 判据） | `80-翻译层与热缓存/stfs_translate.h:198` `stfs_tl_cache_init`、`:190` `stfs_tl_subject_invalidate`、`:398` `stfs_tl_hot_read` | **无产品调用者**：`verify/wired-baseline.txt:41-51` 登记 10 个 `stfs_tl_*`；跨包仅 40 包 1 处常量级引用 | **真缺失**（同上） | 热缓存/失效/数据面 ring 对产品零效果；AC-80 的"命中 100 ns""并发半未具备"都只在包内自证 | 接 40 的读路径与驱动，或人类显式排除。包自述"跨包依赖为零"只证明可独立构建，**不证明接线** |
| 10 | `90-程序文件夹优化/README.md:48-52`（AC-90.1/.5 已关闭）；`:146-150`（落盘侧已关闭） | `40-元数据引擎/dir.c:2462` `stfs_meta_dir_set_program_folder`；`90-程序文件夹优化/stfs_progdetect.h:86` `stfs_prog_detect`、`:167` `stfs_prog_mark_set` | **无**。驱动 CREATE 只传 `STFS_PROGRAM_FOLDER_INHERIT`（`stfs_win.c:7397`），从不调 `stfs_prog_*` 或 `set_program_folder`（`grep prog_ stfs_win.c` = 0）；`wired-baseline.txt:35-38` 登记 4 个 `stfs_prog_*` | **真缺失**（驱动从不产生"程序标记"） | 程序文件夹优化（程序区放置、内核区稳定区）在产品上永不激活；AC-90 只剩测试。`AC-90.12` 自己也承认父日志落盘接线未具备（README:103） | 驱动在 CREATE 后按目录/扩展名策略置标记（或由上层服务扫描），或明确"本特性不在 Windows 驱动范围" |
| 11 | `windows-driver/README.md:117-118`「REG_DWORD，**DriverEntry 一次性读取**」；`verify/driver_write_e2e.py:17-18`「只读一次 `Parameters\\RwMount`（stfs_win.c:4270-4272, 1448-1495）」 | `windows-driver/stfs_win.c:2652-2745`（读注册表）、`:2776` `StfsWinRefreshRwOptin()`、`:2842`（**每次挂载**调用） | 实现已改为"每次挂载重读"（B6-102，`stfs_win.c:9823-9825` 注释明说"旧注释'只能在 DriverEntry 读一次'正是本次要消掉的前提"） | **文档过期**（非缺陷） | 运维/测试仍被要求"写 RwMount → 重启"；实际同启动内可切换。两处文档与代码相反，且 `driver_write_e2e.py` 的注释也过期 | 改 README:118 与 `driver_write_e2e.py:17-18`；保留"挂载时读取"这一事实 |
| 12 | `windows-driver/README.md:264` 诊断键清单含 `AttachRc` | 无（没有任何代码读它） | **无**。全仓只有 `ReportedAttachRc`（`stfs_win.c:5707`），没有 `AttachRc` | **文档键不存在** | 按 README §6"一查即知"去查 `AttachRc` 会得到"键缺失"（不是 0），与 `ReportedAttachRc` 混淆 | 文档改名（`ReportedAttachRc`）或补写该键 |
| 13 | `windows-driver/README.md:112-114`「**不设** `STFS_META_OPEN_INIT_TABLES`（那是给全新卷建表用的）」；`stfs_win.c:2989-2990` 同句注释 | `40-元数据引擎/ledger.c:1985-2001`：`tables_present==0 && read_only==0 && INIT_TABLES` ⇒ **建空表**并置 `status.tables_created=1` | 写侧确实存在且**与声明相反**：`stfs_win.c:3136` 对 `d->mctx.flags` 按位或上 `STFS_META_OPEN_INIT_TABLES`（RW 重开无条件置位）。驱动**从不读** `info.tables_present`/`status.tables_created`（`stfs_win.c` 内 4 处命中全是注释/置位） | **声明与实现相反 + 缺校验**（中低风险；未证实数据丢失） | ① 驱动 README 的承诺不成立（它确实置了 `INIT_TABLES`）。② 驱动从不读 `tables_present`/`tables_created`，也没有 diag 键 ⇒ 无法区分"设计内的空卷首次建表"（`ledger.c:1621-1626` 返回 OK + `tables_present=0`）与"表本该在却不在"。③ 若账本扩展缺失（`ext_valid==0`，`ledger.c:1622-1624`）而卷上仍有对象，RW 挂载会建空表并表现为空卷——这是**可能**路径，本轮**未证实** | 读 `d->mctx.status.tables_present`/`tables_created` 落 diag；若要更严，RW 重开前要求 `tables_present==1` 或显式 `Parameters\InitTables=1`。同时改 README:112-114 与 `stfs_win.c:2989-2990` 的注释 |
| 14 | `40-元数据引擎/meta.h:238-244`（pack 死包归还的唯一通道 `release_cooled`）；`40-元数据引擎/file.c:6061-6076` | `40-元数据引擎/file.c:6073`（`if (ctx->host.release_cooled == NULL) return STFS_ERR_NOT_SUPPORTED;`） | 驱动 `stfs_win.c:3086` = `NULL`，注释"冷却位图回调：核心已提供冷却机制，本层不接线"；工具 `tools/stfs_use.c:2075` 仅在 `--pack-on` 时接 | **故意跳过**（有源码注释） | B2 步骤 5-γ 的"pack 死包整段归还"在驱动上恒为 `NOT_SUPPORTED` ⇒ 小文件合并后的旧包不归还。**且没有任何 diag 键记录这个降级** | 保持不接线（设计如此），但落一个 `PackReleaseOff=1` 之类的 diag，避免看起来像已支持 |
| 15 | `verify/wired-baseline.txt:1-4`（"只减不增"棘轮）；`verify/T19-生产消费者普查.md:199-203` | `verify/wired_consumer.py` 读取该基线（64 条） | 基线把 64 个"公开但库内无生产者"的符号**固定为绿**；本文件逐条列出（第 5-74 行） | **判据口径缺陷**（系统性，不是单点代码） | 门禁全绿 ≠ 产品接线。T19 自己在 `:176-182` 引人类裁定"未接线的实现面一律按必须修处理"，但基线继续豁免这 64 条 | 按 T19 裁定逐条处理：接上层，或进"明确排除"档（需要人签字）；只减不增的棘轮不能替代判定 |
| 16 | `windows-driver/README.md:232`（§4「下一步 1：RW 正向端到端进门禁」）；`:126`（"RW 正向 E2E 待见证"） | `verify/gate_all.py:563`：门禁只跑 `driver_e2e.py`（`grep RwMount verify/driver_e2e.py` = **0 命中**，即纯 RO）；`:379`：`driver_write_e2e.py` 只跑 `--selftest-judge`（离线判据） | 真正的 RW 写路径 E2E 没有进 `gate_all.py` | **如实标注但易误读**（README:285"驱动 E2E 已进门禁"未区分 RO/RW） | 所有驱动绿灯都在 RO 路径：写/创建/截断/改名/删除/FLUSH/屏障的端到端都没有门禁见证 | 把 `verify/driver_write_e2e.py`（真跑）接入 `gate_all.py`，或把 §7 改成"门禁只覆盖 RO 路径；RW 仅离线判据" |

---

## 二、附加节 1：假绿诊断键清单

> 判据：它**永远输出默认值/恒定值**，或它**根本没有消费者**，却让"判据/文档"看起来绿。

| # | 键 / 字段 | 输出什么 | 为什么是假绿 | 谁在看 | 判定 |
| --- | --- | --- | --- | --- | --- |
| A-1 | `30-存储抽象层/storage.h:313` `stats.events_notified` | 恒 **0** | 只在 `storage.c:246`（回调返回 OK 之后）自增；而 `host.event_notify` 全仓无赋值 ⇒ 永不到达 | **无人**（`stfs_st_stats` 只测试调用） | 真·假绿 |
| A-2 | `stfs_device_health_t.smart_available` / `health_percent`（`fs-api-design/stfs.h:1583-1584`） | 恒 **0** | `host.smart_read == NULL` ⇒ `storage_smart.c:193-205` 走"不可用"分支 | 产品上无消费者（`stfs_meta_device_health` 只经 05 表暴露，而 05 无产品取表者） | 真·假绿（"健康面"整体不存在） |
| A-3 | `stfs_st_stats_t` 全 15 项（`storage.h:287-315`） | 有生产（各计数器都自增），但**无人读** | 访问器 `storage.c:2447` 只被自己的测试调用 | 无人 | 死观测面 |
| A-4 | `50-日志体系与恢复/journal.h:129` `stats.device_barrier_missing` | 工具链每个提交 **+1**（`journal_layout.c:513-516`）；驱动上恒 0（有屏障） | 驱动**从不读** `journal.jctx.stats`（`grep jctx\\.stats windows-driver/stfs_win.c` = 0 命中）⇒ 产品侧看不到"降级了多少次" | 无人 | 库内可见、运维不可见 |
| A-5 | `FlushBarrier`（`stfs_win.c:8104`） | 0/1 | **在 2026-11-11 10:16 之前恒 0**（源码 2004-2005 自承"从未给 host 赋过 barrier"）。现已接上 = 刚由假绿转真 | 门禁/现场判读 | 已修复，留档防回归 |
| A-6 | `AttachRc`（`windows-driver/README.md:264`） | **键不存在**（不是 0） | 只有 `ReportedAttachRc`（`stfs_win.c:5707`） | 现场按文档查键的人 | 文档假键 |
| A-7 | `RwMounted`（`stfs_win.c:6900/3156`） | 门禁里恒 0 | 门禁从不写 `Parameters\RwMount`（README:115 已明说）⇒ 该键的 0 不代表"RW 失败"，只代表"从没试过" | `driver_e2e` 判据 | 已如实标注，但易误读 |
| A-8 | `40-元数据引擎/ledger.c:1999` `status.tables_created` | 建表时 =1 | 驱动从不读（见主表 #13）⇒ 建表（含空卷首次建表）在产品上没有任何痕迹，无法与"表本该在却不在"区分 | 无人 | 静默路径 |
| A-9 | `stfs_st_report_result_t.event_notified`（`storage.h:836`） | 恒 0 | 同 A-1 | 40 层 `ledger.c` 调 `bad_sector_report` 但不看该字段 | 可见字段、无读者 |
| A-10 | `stfs_meta_recycle_result_t`（`meta.h:1319-1327`）的 `considered/purged/expired/clusters_released` | 只有手工工具会填 | 驱动无 sweep 调用者 ⇒ 产品上永不产生 | `tools/stfs_use.c:6341` 手工子命令 | 能力存在、产品无路径 |

**判据建议（防再犯）**：任何"降级/不支持"分支，必须同时满足三条才算出厂：
① 有明确的返回值位（现有做法已满足）；② **有产品侧消费者**（diag 键 / IOCTL / 日志）；③ 有自动化判据读 ②。
本仓当前只做到 ①。

---

## 三、附加节 2：设计如此清单（防止下次又当缺陷追）

| # | 项 | 源码证据 | 为什么不是缺陷 |
| --- | --- | --- | --- |
| P-1 | `ProvStaticSkip=1` / `ProvIfRc=0xC00000BB` | `windows-driver/stfs_win.c:4707-4708`（`StfsWinProvMark(L"ProvStaticSkip", 1u); StfsWinProvMark(L"ProvIfRc", (ULONG)ist);`），路径里 `ist = STATUS_NOT_SUPPORTED`；现场证据 `handoff-2026-11-11/evidence/2026-11-11_0354_VOLUME_PUBLISHED.txt:84,94`；裁定见 `handoff-2026-11-11/B6-HANDOFF.md:240-252` | 静态 provider 路径**按设计跳过**；卷身份由 bus 下枚举的 PDO 提供。不是"注册失败" |
| P-2 | `host.release_cooled = NULL`（40 层） | `windows-driver/stfs_win.c:3086` + 注释；`40-元数据引擎/file.c:6073-6076` 如实返回 `NOT_SUPPORTED` | 显式"不接线"，且错误码可见（唯一缺的是 diag 记录，见主表 #14） |
| P-3 | `spdev.caps = 0` / `discard_sectors = NULL`（20 层设备） | `windows-driver/stfs_win.c:2878-2880`，注释"discard 由核心降级为空操作" | 驱动不做运行期 discard，是显式选择；**但** T19 声称"S2 已接线"，见主表 #5 |
| P-4 | `STFS_META_OPEN_NO_COMMIT_BARRIER` / `STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER` 两个"关"开关 | `40-元数据引擎/meta.h:78`、`50-日志体系与恢复/journal.h:86`，读侧 `cow.c:1199`、`journal_layout.c:502`；驱动与工具都不设 ⇒ 默认开 | 这是**唯一的合法关法**，默认开，符合 R-16 文档（不是"声明了但没人用"） |
| P-5 | 诊断键在 `DriverEntry` 用 0 预占（`Um*`/`Ren*`/`FsdBuild`） | `stfs_win.c:9849-9874`；说明 `stfs_win.c:9790-9792`、`windows-driver/README.md:680-682` | 目的是区分"从没到达本层"与"真的 0"（`CreSt` 预占 `0xFFFFFFFF`，9845-9860）。**已逐键核对：每个键都有后续真值写入点**（如 `RenReplace` `stfs_win.c:8823`、`RenBase` `:8861`、`FsdBuild` `:6805`） |
| P-6 | `AC-50.12` / `AC-50.13`（移交窗口）"未具备" | `50-日志体系与恢复/FREEZE.md:212-217`、`:272` | 文档如实写"未具备"。**但** T19:176-182 裁定"没有下一批" ⇒ 仍是待修项，不算"设计如此"的永久豁免 |
| P-7 | `AC-90.12` 父日志落盘接线"未具备" | `90-程序文件夹优化/README.md:103` | 如实标注（策略与稳定性判据已完成，落盘接线等 50 的父日志布局） |
| P-8 | A0 层"不做驱动、不装驱动、不真实挂载" | `A0-Windows集成层/README.md:16`、`:102`、`:121`；`AC-A0.8` 整条留人工（`:90`） | 范围声明；因此 A0 的 `AC-A0.12` 等"已完成"只是**适配层半**，不构成产品接线（但它也不该被当作出货能力的证据） |
| P-9 | `stfs_meta_event_*` 无生产者 | `windows-driver/README.md:309`（F12 已登记）；`verify/wired-baseline.txt:31` `stfs_meta_event_push`；驱动对变更通知回 `STATUS_NOT_SUPPORTED`（README:202-203） | 已登记缺陷，驱动如实拒绝而不是挂起 IRP |

---

## 四、附加节 3：系统性发现（比单点更值得改）

1. **"包内测试通过"与"产品接线"是两个世界。**
   本仓的 AC 证据几乎全部由 `<pkg>/test/*` 提供，而测试直接给宿主回调/上下文赋值（例：`40-元数据引擎/test/test_main.c:6413` 给 `storage.host.barrier` 赋值）。这类证据**无法**证明产品路径接上了。本次找到的 #2/#3/#5/#6/#8/#9/#10 全部属于此类。
   **建议**：在 `verify/` 增加一条机械判据——"该符号/字段在 `windows-driver/` 或 `tools/` 中是否有赋值/调用"，并把它变成 AC 的必填列；否则 AC 只能证明库正确，不能证明产品正确。

2. **`wired_consumer` 棘轮把 64 个未接线符号冻结成绿。**
   `verify/wired-baseline.txt:5-74` 与 `verify/T19-生产消费者普查.md:176-182` 的人类裁定直接冲突（裁定："未接线一律必须修"）。当前机制下，新增未接线会红，**历史 64 条永远绿**——这正是"文档/判据反复保证、实际是空"的温床。

3. **门禁的驱动步是 RO-only。**
   `verify/gate_all.py:563` 跑 `driver_e2e.py`（无 RwMount），`:379` 只跑写路径的离线 judge。B6 S3/S4 的整条写路径（含本次 R-16 修复）没有任何门禁见证。文档在 `windows-driver/README.md:126,232` 已如实写"待见证"，但 `:285` 的"驱动 E2E 已进门禁"容易被读成覆盖了 RW。

4. **"默认开启"的库能力必须有人负责执行/关闭。**
   回收站（主表 #6）是典型：库侧默认 on、删除语义因此改变，但驱动既没关也没 sweep。**默认值属于接口契约**，产品侧必须显式表态（开或关），不能靠"不填就走默认"。

---

## 五、方法与覆盖（诚实交代）

**做过**：
- 7 类候选定向排查：`host.barrier`/`STFS_ST_OP_FLUSH`/`TrimEnabled`/`RwMount`/AC 关键断言/公开 API 调用者普查/诊断键。
- 全仓 `stfs_*` 公开符号普查（493 个声明；跨包调用者矩阵；`stfs_st_*` 54 个逐个数外部调用者）。
- 驱动 281 处 `StfsWinDiag*` 调用点全量提取，并按"只写 0/只写常量/无消费者"筛查。
- 关键路径逐行核对：`storage.c:780-816`、`storage_smart.c:180-270`、`dir.c:895-1120/1600-1760`、`ledger.c:1976-2002`、`stfs_win.c:1990-2080/2368-2500/2500-2610/2980-3170/8060-8110/8800-8900`、`assembly.c:696-820`、`gate_all.py:370-390/550-700`。

**未做（不冒充）**：
- 未逐条核对全部约 150 个 AC 编号（只核对了与"上报/可区分/接线"直接相关的 AC-30.7、AC-30.10、AC-40.11、AC-50.12/.13、AC-60.10~.12、AC-80.*、AC-90.1/.5/.12、AC-A0.12，以及 T19 的 S2 判定）。
- 未在真机/VM 上跑任何判据（本审计纯静态；所有"影响"均为代码路径推断，除非引用了现场证据文件）。
- 未审计 `B0-EFI` 的固件路径（其自身 FREEZE 已登记 `ConnectController` 未走通）。
- 行号以 2026-11-11 10:16 的 `stfs_win.c` 与工作区当前文件为准；若后续改动，行号需重核。

---

## 六、按严重度排序的修复建议

| 序 | 动作 | 依据 |
| --- | --- | --- |
| 1 | **回收站：显式关掉或接 sweep/恢复**（当前删除不回收空间、宽限永不执行） | 主表 #6（唯一的"默认行为与文档相反 + 空间只进不出"） |
| 2 | **给工具链接 barrier**，让 R-16 的判据真的跑一次 | 主表 #1 |
| 3 | **修 T19 的 S2 判定**（把"包内引用"改判"未接线"）或接驱动 discard | 主表 #5 |
| 4 | 驱动接 `smart_read` + `event_notify`（或把 AC-30.7 降级为包内能力） | 主表 #2/#3 |
| 5 | 把 `stfs_st_stats` 或等价观测面接到 diag | 主表 #4 |
| 6 | 逐条处理 `wired-baseline.txt` 的 64 条（60/80 整体未接线） | 主表 #8/#9、§四.2 |
| 7 | `tables_present` 落 diag + 修正"不设 INIT_TABLES"的文档/注释 | 主表 #13 |
| 8 | 修正 5 处文档过期：RwMount 读取时机、05 装配成员数、AttachRc、驱动"完整墓碑"、驱动 E2E 的 RO/RW 口径 | 主表 #7/#11/#12/#6/#16 |
