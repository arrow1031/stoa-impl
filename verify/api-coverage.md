# API ↔ 实现 覆盖登记表（铁则 §17 的机器判据输入）

> **本表由 `verify/api_coverage.py` 判定**（`gate_all.py` 每次门禁调用）。
> 状态词汇只允许四种：`已具备` / `未具备` / `未装配` / `未对齐`；
> 除 `已具备` 外都算缺口，进 `api-coverage-baseline.txt` 的棘轮计数。
> **新增对外面必须在此登记**，否则门禁判红（§17.3 判据①）。

> **2026-12-09（issue #15）· 函数表的表位不会再是 `NULL`**：`05-API装配层/assembly.c` 里
> 20 个**未实现**成员（2026-12-09 当时的口径）已全部指向**如实返回 `STFS_ERR_NOT_SUPPORTED`(-4)
> 的桩**。此前它们是 `NULL` —— 持表调用就是 `0xC0000005`（实测 `quota_get` 进程当场没了，
> 而同一程序调已装配的 `volume_query` 返回 0）。
> **"表里非 NULL" 不算转绿**：转 `已具备` 必须同时给出行为级判据（见各行"取证"列）。
> 装配自检：`stfs_ea_table_gaps()` —— 表内有 `NULL` 时 `stfs_ea_table()` 返回 `NULL`、
> `stfs_query_interface()` 返回 `STFS_ERR_NOT_READY`。
>
> **同日后续（票 #21 §3.1-1）**：`txn_commit`/`txn_abort` **已从桩转成真实现** —— 桩的前提
> （"40 侧没有由 txn 反查卷的面"）是**过期注释**：HEAD 上 `40/txn.c:87 stfs_meta_txn_volume()`
> 就是该面（`g_txn_reg` 定长登记表，只解析**进行中**事务）。
>
> **2026-12-15 台账同步（本节是上面「其余 18 条不受影响」的过期更正）**：今晚把 **8 条**桩变成
> 真实现/适配器 —— `window_begin`/`window_commit`/`window_status`（`dc1c51a`，05 薄适配器
> → 50 的 `stfs_journal_window_*`）、`boot_table_read`（`8ed3574`，05 适配器 → 40 的
> `stfs_meta_boot_probe`）、`file_lock`/`file_unlock`（`c4f279a`，40 的 `lock.c`，05 直接别名）、
> `quota_get`/`quota_set`（`8b70909`，40 的 `quota.c`，05 直接别名）。
> **现余 10 个桩**（与 `verify/matrix_metrics.py` 的 `stub=10` 同口径）：`boot_handover`
> `boot_stage` `batch_open` `stream_enum` `stream_remove` `send_begin` `send_read` `send_end`
> `recv_stream` `place_hint`。
> **实现 ≠ 产品路径可用（今晚反复抓的形态，逐行写死消费者数）**：`file_lock`/`file_unlock`
> 驱动消费者 **0**（`windows-driver` 无 `IRP_MJ_LOCK_CONTROL` 分支）、`quota_get`/`quota_set`
> 驱动 **0**（无 `FSCTL_QUERY_QUOTA`）、`boot_table_read` 驱动 **0**（挂载期由 40 内部
> `stfs_meta_boot_probe` 覆盖，表成员只被 05 的测试消费）、`window_*` 驱动 **0**；
> `volume_identify` 是今晚唯一非 0 的（驱动 4 处 `->volume_identify`，`0c5db89` 卷身份下沉）。
> **锁的两行为什么不写裸 `已具备`**：判据②b 要求取证落在**归属包** `40-元数据引擎/test/`，
> 而锁的 18 条行为判据在 `05-API装配层/test/test_assembly.c`（走 API 表）；40 侧暂无锁用例
> ⇒ 状态写「已具备（驱动未接 IRP）」并留在具名缺口（A 类）—— 缺口换的是**原因**，不是被藏起来。

## A. 对外面登记（上 → 下）

| 面 | 类别 | 归属包 | 实现符号 | 状态 | 取证/批次 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `STFS_OP_BAD_SECTOR_REPORT` | 操作码 | 40-元数据引擎 | （bad_sector_report） | 已具备 | E2-A：归**卷作用域包装** `stfs_meta_bad_sector_report`（审计 §5.7 裁定一；下层实现面为 30 的 `stfs_st_bad_sector_report`） |
| `STFS_OP_BOOT_HANDOVER` | 操作码 | B0-EFI只读驱动 | （boot_handover） | 明确排除 | **明确排除**：实机 EFI 引导已由上级移出一期验收（2026-09-28）；B0 只读驱动不在一期 HDD 范围内，故本面一期不做、也不假装已具备 |
| `STFS_OP_BOOT_STAGE` | 操作码 | B0-EFI只读驱动 | （boot_stage） | 明确排除 | **明确排除**：实机 EFI 引导已由上级移出一期验收（2026-09-28）；B0 只读驱动不在一期 HDD 范围内，故本面一期不做、也不假装已具备 |
| `STFS_OP_BOOT_TABLE_READ` | 操作码 | 20-兼容层与安全路径 | （read） | 明确排除 | **明确排除**：实机 EFI 引导已由上级移出一期验收（2026-09-28）；B0 只读驱动不在一期 HDD 范围内，故本面一期不做、也不假装已具备 · **2026-12-14 23:15（`8ed3574`）追记 + 2026-12-15 行号复核：函数表成员已接、操作码行仍桩** —— 成员 `boot_table_read` 已接成 05 的薄适配器（见本表成员行），但 `05-API装配层/assembly.c:3064` 的 `EA_OP_STUB(STFS_OP_BOOT_TABLE_READ, …)` 仍是如实 `NOT_SUPPORTED` 桩；两个平面不是同一件事，别拿成员行当「操作码已通」。**归属列 20 未改**（本列记实现面归属，不是适配器位置）：适配器在 05（`assembly.c:2377`，表绑定 `assembly.c:2617`），落点 40 的 `stfs_meta_boot_probe`（`40-元数据引擎/ledger.c:1393`）；归属是否改判交 owner |
| `STFS_OP_CHECKPOINT` | 操作码 | 50-日志体系与恢复 | （checkpoint*） | 已具备 | **E4 接线（本轮实测）**：本面由 `05` 的适配器驱动 **50 的检查点引擎**（`stfs_journal_checkpoint_begin` + 反复 `stfs_journal_checkpoint_step` 至 `report.finished`，格数上限 `STFS_JOURNAL_CHECKPOINT_STEP_MAX = 32`）；日志上下文按审计 **§5.15.1** 由调用方经 `stfs_meta_journal_bind(volume, journal, bytes)` 交给 40 的卷上下文（**指针**而非内嵌：50 的上下文是「调用方提供内存」，journal.h:153；依赖方向 50 -> 40，journal.h:173 的 `meta_handle`）。诚实边界：未绑定 ⇒ `STFS_ERR_NOT_SUPPORTED`；`wait == 0`（要求不阻塞）⇒ 同码（本档同步推进，不发明异步引擎）；进度口径照抄 40 的 `fs_check`（ledger.c:1784-1799：`cancellable = 0` = 当前档次的事实）。 |
| `STFS_OP_COMPACT` | 操作码 | 70-文件块与分配 | （compact_tail_gap） | 已具备 | **E4 接线（本轮实测）**：走 **「簇状态通道」**——40 宿主回调虚表尾部新增可选 `query_states`（值域 0=FREE/1=DELAYED/2=USED，与包 70 的 `stfs_cluster_state_t` 同值，装配层有编译期对拍），并新增 `stfs_meta_alloc_query_states()` / `stfs_meta_alloc_capacity_clusters()`；两个集成层分配器（`tools/stfs_image.c`、`tools/d0_mkfs.c`）按 **bump 语义精确推导**状态。`05` 适配器扫描卷状态（窗口 1024、栈上、无动态分配），用 70 的纯逻辑判定（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。**诚实边界**：通道未装 ⇒ 原样 `NOT_SUPPORTED`；**无事可做 ⇒ OK + 10000 基点**（真回答、幂等）；**有事可做 ⇒ `NOT_SUPPORTED`** 且进度按事实回填——执行侧还需 per-subject 元数据（extent 归属 / 释放条件），那是数据面的**下一步插入点**（与 `file_read` 的「尺寸 > 0 分支」同型，不假装能做）。 |
| `STFS_OP_DEFRAG` | 操作码 | 70-文件块与分配 | （defrag*） | 已具备 | **E4 接线（本轮实测）**：走 **「簇状态通道」**——40 宿主回调虚表尾部新增可选 `query_states`（值域 0=FREE/1=DELAYED/2=USED，与包 70 的 `stfs_cluster_state_t` 同值，装配层有编译期对拍），并新增 `stfs_meta_alloc_query_states()` / `stfs_meta_alloc_capacity_clusters()`；两个集成层分配器（`tools/stfs_image.c`、`tools/d0_mkfs.c`）按 **bump 语义精确推导**状态。`05` 适配器扫描卷状态（窗口 1024、栈上、无动态分配），用 70 的纯逻辑判定（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。**诚实边界**：通道未装 ⇒ 原样 `NOT_SUPPORTED`；**无事可做 ⇒ OK + 10000 基点**（真回答、幂等）；**有事可做 ⇒ `NOT_SUPPORTED`** 且进度按事实回填——执行侧还需 per-subject 元数据（extent 归属 / 释放条件），那是数据面的**下一步插入点**（与 `file_read` 的「尺寸 > 0 分支」同型，不假装能做）。 |
| `STFS_OP_DEVICE_HEALTH` | 操作码 | 40-元数据引擎 | （device_health） | 已具备 | E2-A：归**卷作用域包装** `stfs_meta_device_health`（审计 §5.7 裁定一；下层实现面为 30 的 `stfs_st_device_health`） |
| `STFS_OP_DIR_CREATE` | 操作码 | 40-元数据引擎 | （create） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_DIR_ENUM` | 操作码 | 40-元数据引擎 | （dir_enum） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_dir_enum`（`assembly.c:212`）+ 表绑定 `assembly.c:736` |
| `STFS_OP_DIR_LINK` | 操作码 | 40-元数据引擎 | （dir_link） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 表绑定 `assembly.c:740`（签名逐字一致 ⇒ 直接别名） |
| `STFS_OP_DIR_REMOVE` | 操作码 | 40-元数据引擎 | （dir_remove） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_dir_remove`（`assembly.c:231`）+ 表绑定 `assembly.c:737` |
| `STFS_OP_DIR_RENAME` | 操作码 | 40-元数据引擎 | （dir_rename） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_dir_rename`（`assembly.c:253`）+ 表绑定 `assembly.c:738` |
| `STFS_OP_DIR_SET_PROGRAM_FOLDER` | 操作码 | 40-元数据引擎 | （dir_set_program_folder） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_EVENT_ACK` | 操作码 | 40-元数据引擎 | （event_ack） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 表绑定 `assembly.c:766` |
| `STFS_OP_EVENT_DRAIN` | 操作码 | 40-元数据引擎 | （event_drain） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 表绑定 `assembly.c:765` |
| `STFS_OP_FILE_CLOSE` | 操作码 | 40-元数据引擎 | （close） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_FILE_GET_ATTR` | 操作码 | 40-元数据引擎 | （file_get_attr） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_get_attr`（`assembly.c:281`）+ 表绑定 `assembly.c:744` |
| `STFS_OP_FILE_IOCTL` | 操作码 | 40-元数据引擎 | （file_ioctl） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_ioctl`（`assembly.c:335`）+ 表绑定 `assembly.c:747` |
| `STFS_OP_FILE_OPEN` | 操作码 | 40-元数据引擎 | （open） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_FILE_READ` | 操作码 | 40-元数据引擎 | （read） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_FILE_SEEK` | 操作码 | 40-元数据引擎 | （file_seek） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_seek`（`assembly.c:303`）+ 表绑定 `assembly.c:746` |
| `STFS_OP_FILE_SET_ATTR` | 操作码 | 40-元数据引擎 | （file_set_attr） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_set_attr`（`assembly.c:291`）+ 表绑定 `assembly.c:745` |
| `STFS_OP_FILE_TRUNCATE` | 操作码 | 40-元数据引擎 | （file_truncate） | 已具备 | E2：随函数表成员一并落地（同一实现面）；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_truncate`（`assembly.c:360`）+ 表绑定 `assembly.c:749` |
| `STFS_OP_FILE_WRITE` | 操作码 | 40-元数据引擎 | （write） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_FS_CHECK` | 操作码 | 40-元数据引擎 | （check） | 已具备 | E2：随函数表成员一并落地（同一实现面 `stfs_meta_fs_check`） |
| `STFS_OP_NONE` | 操作码 | — | — | 已具备 | — |
| `STFS_OP_PROGRESS_QUERY` | 操作码 | 40-元数据引擎 | （query） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_RECLAIM` | 操作码 | 70-文件块与分配 | （reclaim*） | 已具备 | **E4 接线（本轮实测）**：走 **「簇状态通道」**——40 宿主回调虚表尾部新增可选 `query_states`（值域 0=FREE/1=DELAYED/2=USED，与包 70 的 `stfs_cluster_state_t` 同值，装配层有编译期对拍），并新增 `stfs_meta_alloc_query_states()` / `stfs_meta_alloc_capacity_clusters()`；两个集成层分配器（`tools/stfs_image.c`、`tools/d0_mkfs.c`）按 **bump 语义精确推导**状态。`05` 适配器扫描卷状态（窗口 1024、栈上、无动态分配），用 70 的纯逻辑判定（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。**诚实边界**：通道未装 ⇒ 原样 `NOT_SUPPORTED`；**无事可做 ⇒ OK + 10000 基点**（真回答、幂等）；**有事可做 ⇒ `NOT_SUPPORTED`** 且进度按事实回填——执行侧还需 per-subject 元数据（extent 归属 / 释放条件），那是数据面的**下一步插入点**（与 `file_read` 的「尺寸 > 0 分支」同型，不假装能做）。 |
| `STFS_OP_SAFE_BOOT_TABLE_PARSE` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `boot_table_parse` 一并落地（同一实现面 `stfs_sp_op_boot_table_parse`） |
| `STFS_OP_SAFE_EVENT_APPEND` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `event_append` 一并落地（同一实现面 `stfs_sp_event_append`） |
| `STFS_OP_SAFE_KERNEL_READ` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `kernel_read` 一并落地（同一实现面 `stfs_sp_op_kernel_read`） |
| `STFS_OP_SAFE_LEDGER_PARSE` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `ledger_parse` 一并落地（同一实现面 `stfs_sp_op_ledger_parse`） |
| `STFS_OP_SAFE_SECTOR_READ` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `sector_read` 一并落地（同一实现面 `stfs_sp_op_sector_read`） |
| `STFS_OP_SAFE_SECTOR_WRITE` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `sector_write` 一并落地（同一实现面 `stfs_sp_op_sector_write`） |
| `STFS_OP_SAFE_VERIFY` | 操作码 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 随子表成员 `verify_crc32c` 一并落地（同一实现面 `stfs_sp_op_verify_crc32c`） |
| `STFS_OP_SNAPSHOT_CLONE` | 操作码 | 40-元数据引擎 | （snapshot_clone） | 已具备 | E2：随函数表成员一并落地（同一实现面） |
| `STFS_OP_SNAPSHOT_CREATE` | 操作码 | 40-元数据引擎 | （snapshot_create） | 已具备 | 随函数表成员 `snapshot_create` 一并落地（同一实现面） |
| `STFS_OP_SNAPSHOT_DESTROY` | 操作码 | 40-元数据引擎 | （snapshot_destroy） | 已具备 | 随函数表成员 `snapshot_destroy` 一并落地（同一实现面） |
| `STFS_OP_SNAPSHOT_LIST` | 操作码 | 40-元数据引擎 | （snapshot_list） | 已具备 | 随函数表成员 `snapshot_list` 一并落地（同一实现面） |
| `STFS_OP_SUBJECT_FREEZE` | 操作码 | 40-元数据引擎 | （subject_freeze） | 已具备 | E2-B'：随函数表成员一并落地（薄适配器 → `stfs_meta_subject_freeze`） |
| `STFS_OP_SUBJECT_GEN_MAP` | 操作码 | 40-元数据引擎 | （subject_gen_map） | 已具备 | E2-B'：**归属改正**同函数表成员（40 唯一所有者）；随成员一并落地 |
| `STFS_OP_SUBJECT_HANDOVER` | 操作码 | 40-元数据引擎 | （subject_handover） | 已具备 | E2 补取证解锁：随函数表成员一并落地 |
| `STFS_OP_SUBJECT_INVALIDATE` | 操作码 | 80-翻译层与热缓存 | （subject_invalidate） | 延后 | **延后（E3）**：随 `subject_invalidate` 一并落地 |
| `STFS_OP_SUBJECT_QUERY` | 操作码 | 40-元数据引擎 | （subject_query） | 已具备 | E2-B'：随函数表成员一并落地（同一实现面 `stfs_meta_subject_query`） |
| `STFS_OP_SUBVOL_CREATE` | 操作码 | 40-元数据引擎 | （subvol_create） | 已具备 | 随函数表成员 `subvol_create` 一并落地（同一实现面） |
| `STFS_OP_SUBVOL_DESTROY` | 操作码 | 40-元数据引擎 | （subvol_destroy） | 已具备 | 随函数表成员 `subvol_destroy` 一并落地（同一实现面） |
| `STFS_OP_SUBVOL_LIST` | 操作码 | 40-元数据引擎 | （subvol_list） | 已具备 | 随函数表成员 `subvol_list` 一并落地（同一实现面） |
| `STFS_OP_TXN_ABORT` | 操作码 | 40-元数据引擎 | （txn_abort） | 延后 | **延后（2026-12-09 更正理由）**：函数表成员 `txn_abort` 已接线（见该行），但**操作码平面**还停在 O1：`stfs_ea_op_request_t` 的信封字段语义要到 O3（与契约 §6 一并定）才有权威解释 ⇒ `0x0403` 仍是如实 `NOT_SUPPORTED` 的桩。**不是**"成员没接"。 |
| `STFS_OP_TXN_BEGIN` | 操作码 | 40-元数据引擎 | （txn_begin） | 已具备 | E2：随 `txn_begin` 成员一并接线（同一实现面）。**理由更正**：原写「与成员同状态 ⇒ 延后」基于「旧形态不匹配」的判断，但 `txn_begin` 的 API 形态**自带 volume** ⇒ 该判断不成立。**2026-12-09 再更正**：`txn_commit`/`txn_abort` 两个**无 volume** 的成员也已接线（40 的反查面 `txn.c:87` 早已存在，原判"仍为延后"基于过期注释）。 |
| `STFS_OP_TXN_COMMIT` | 操作码 | 40-元数据引擎 | （txn_commit） | 延后 | **延后（2026-12-09 更正理由）**：函数表成员 `txn_commit` 已接线（见该行），但**操作码平面**还停在 O1（信封无实参语义，O3 才定）⇒ `0x0402` 仍是如实 `NOT_SUPPORTED` 的桩。**不是**"成员没接"。 |
| `STFS_OP_VOLUME_CLOSE` | 操作码 | 40-元数据引擎 | （volume_close） | 已具备 | 随函数表成员 `volume_close` 一并落地（同一实现面） |
| `STFS_OP_VOLUME_FLUSH` | 操作码 | 40-元数据引擎 | （volume_flush） | 已具备 | E2 补取证解锁：随函数表成员一并落地 |
| `STFS_OP_VOLUME_FORMAT` | 操作码 | D0-卷与分区管理 | （volume_format） | 已具备 | **E4 接线（本轮实测）**：`D0` 的 `d0_volume_format()` 与 API 成员**签名逐字一致** ⇒ 05 表内**直接别名**（同 `txn_abort` 之例），不写薄适配器。实现走 API **v1.4.0** 的**双通道**：`device_desc`（调用方构造的 `stfs_sp_device_t`）+ `ctx_storage`（40 上下文 + cluster_scratch + cache 的整块内存）——因为实现侧 freestanding**不做设备发现**，且 `d0_format_volume()` 需要带 scratch 的上下文（scratch 按簇大小可达数十 KB，不能放栈上）。实现链：`d0_format_layout()`（放不下 ⇒ `NO_SPACE`，不静默截断）→ 在调用方内存里装配 40 上下文 → `d0_format_volume()` → 回填结果；`ctx_size` 不足 ⇒ `NO_SPACE`；`uuid` **无随机源** ⇒ 由 (label, volume_sectors) **确定性派生**（代码内注明非密码学随机）。 |
| `STFS_OP_VOLUME_OPEN` | 操作码 | 40-元数据引擎 | （volume_open） | 已具备 | 随函数表成员一并落地（同一实现面；v1.3.0 补齐上下文存储位置后可达） |
| `STFS_OP_VOLUME_QUERY` | 操作码 | 40-元数据引擎 | （volume_query） | 已具备 | E2 补取证解锁：随函数表成员一并落地 |
| `STFS_OP_WINDOW_BEGIN` | 操作码 | 50-日志体系与恢复 | （window_begin） | 已具备 | **2026-12-15 同步（`dc1c51a`）**：随成员 `window_begin` 装配，派发表 `assembly.c:3314` 是 `EA_OP_WIRED`（落点 `stfs_journal_window_begin`，O3_ENVELOPE）。**驱动 0 消费者**（`windows-driver` 无窗口语义入口）；旧状态「延后」的前提已被 task-63 解掉。**D4 公开面已落地（2026-12-15，契约 v1.29.0）**：公开表 `window_*` 三接口经 `stfs_query_interface` + `kernel().journal_open_ex` 绑定可调用（`test/test_window_public.c`） |
| `STFS_OP_WINDOW_COMMIT` | 操作码 | 50-日志体系与恢复 | （window_commit） | 已具备 | **2026-12-15 同步（`dc1c51a`）**：派发表 `assembly.c:3062` `EA_OP_WIRED`（落点 `stfs_journal_window_commit`）。**驱动 0 消费者** |
| `STFS_OP_WINDOW_STATUS` | 操作码 | 50-日志体系与恢复 | （window_status） | 已具备 | **2026-12-15 同步（`dc1c51a`）**：派发表 `assembly.c:3063` `EA_OP_WIRED`（落点 `stfs_journal_window_status`）。**驱动 0 消费者** |
| `alloc_clusters` | 函数表成员 | 05-API装配层 | （alloc_clusters） | 已具备 | C5（API v1.6.0）：写路径宿主分配回调通道。`05-API装配层/assembly.c` 的 `ea_ha_alloc` 转发到 API 回调；装载入口 `stfs_ea_host_alloc_install`（fail-closed：尺寸不足/缺回调 ⇒ INVALID_ARG，绝不静默降级；`host_alloc==NULL` ⇒ 只读挂载，合法）。判据：`05-API装配层/test/test_host.c::test_host_alloc_channel`（8 条牙，含"被拒即一字节不写"） |
| `free_clusters` | 函数表成员 | 05-API装配层 | （free_clusters） | 已具备 | 同上通道（`ea_ha_free` 转发）；装载与判据同上 |
| `now_ns` | 函数表成员 | 05-API装配层 | （now_ns） | 已具备 | 同上通道（`ea_ha_now_ns`）。API 侧允许为 NULL ⇒ 时间字段记 0（**不猜**系统时间） |
| `bad_sector_report` | 函数表成员 | 40-元数据引擎 | （bad_sector_report） | 已具备 | E2-A：`05` 表内**直接别名** `stfs_meta_bad_sector_report`（同上） |
| `batch_open` | 函数表成员 | 80-翻译层与热缓存 | （待接线） | 延后 | **延后（E3 数据面装配）**：ring 需要 per-volume 句柄与 80 侧数据面实现；属数据面批次，现在没有可复用引擎，不在本批硬凑  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `boot_handover` | 函数表成员 | B0-EFI只读驱动 | （boot_handover） | 明确排除 | **明确排除**：实机 EFI 引导已由上级移出一期验收（2026-09-28）；B0 只读驱动不在一期 HDD 范围内，故本面一期不做、也不假装已具备  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `boot_stage` | 函数表成员 | B0-EFI只读驱动 | （boot_stage） | 明确排除 | **明确排除**：实机 EFI 引导已由上级移出一期验收（2026-09-28）；B0 只读驱动不在一期 HDD 范围内，故本面一期不做、也不假装已具备  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `boot_table_parse` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_op_boot_table_parse`（子表成员，随 `safepath` 接线即可达） |
| `boot_table_read` | 函数表成员 | 20-兼容层与安全路径 | （read） | 已具备 | **已接（2026-12-14 23:15，`8ed3574`）**：`05` 的薄适配器 `ea_boot_table_read`（`05-API装配层/assembly.c:2377`，表绑定 `assembly.c:2617`）→ 40 的 `stfs_meta_boot_probe`（唯一实现点，`40-元数据引擎/ledger.c:1393`）。只搬字段（7 字段探测结果 → 6 字段 API 结果）；`struct_size` 闸门加性；坏句柄/未挂载/已关闭 ⇒ `INVALID_HANDLE`（不拿别人的上下文读盘）。**照实写边界**：消费者只有 `05-API装配层/test/test_assembly.c` —— `windows-driver` 里 `boot_table_read` **0 命中**，别当「驱动已用上启动表」。**归属列 20 未改**：本列记实现面归属、不是适配器位置（适配器在 05、落点 40），是否改判交 owner。**操作码平面不动**：`STFS_OP_BOOT_TABLE_READ` 行仍是如实桩 |
| `checkpoint` | 函数表成员 | 50-日志体系与恢复 | （checkpoint*） | 已具备 | **E4 接线（本轮实测）**：本面由 `05` 的适配器驱动 **50 的检查点引擎**（`stfs_journal_checkpoint_begin` + 反复 `stfs_journal_checkpoint_step` 至 `report.finished`，格数上限 `STFS_JOURNAL_CHECKPOINT_STEP_MAX = 32`）；日志上下文按审计 **§5.15.1** 由调用方经 `stfs_meta_journal_bind(volume, journal, bytes)` 交给 40 的卷上下文（**指针**而非内嵌：50 的上下文是「调用方提供内存」，journal.h:153；依赖方向 50 -> 40，journal.h:173 的 `meta_handle`）。诚实边界：未绑定 ⇒ `STFS_ERR_NOT_SUPPORTED`；`wait == 0`（要求不阻塞）⇒ 同码（本档同步推进，不发明异步引擎）；进度口径照抄 40 的 `fs_check`（ledger.c:1784-1799：`cancellable = 0` = 当前档次的事实）。 |
| `compact` | 函数表成员 | 70-文件块与分配 | （compact_tail_gap） | 已具备 | **E4 接线（本轮实测）**：走 **「簇状态通道」**——40 宿主回调虚表尾部新增可选 `query_states`（值域 0=FREE/1=DELAYED/2=USED，与包 70 的 `stfs_cluster_state_t` 同值，装配层有编译期对拍），并新增 `stfs_meta_alloc_query_states()` / `stfs_meta_alloc_capacity_clusters()`；两个集成层分配器（`tools/stfs_image.c`、`tools/d0_mkfs.c`）按 **bump 语义精确推导**状态。`05` 适配器扫描卷状态（窗口 1024、栈上、无动态分配），用 70 的纯逻辑判定（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。**诚实边界**：通道未装 ⇒ 原样 `NOT_SUPPORTED`；**无事可做 ⇒ OK + 10000 基点**（真回答、幂等）；**有事可做 ⇒ `NOT_SUPPORTED`** 且进度按事实回填——执行侧还需 per-subject 元数据（extent 归属 / 释放条件），那是数据面的**下一步插入点**（与 `file_read` 的「尺寸 > 0 分支」同型，不假装能做）。 |
| `defrag` | 函数表成员 | 70-文件块与分配 | （defrag*） | 已具备 | **E4 接线（本轮实测）**：走 **「簇状态通道」**——40 宿主回调虚表尾部新增可选 `query_states`（值域 0=FREE/1=DELAYED/2=USED，与包 70 的 `stfs_cluster_state_t` 同值，装配层有编译期对拍），并新增 `stfs_meta_alloc_query_states()` / `stfs_meta_alloc_capacity_clusters()`；两个集成层分配器（`tools/stfs_image.c`、`tools/d0_mkfs.c`）按 **bump 语义精确推导**状态。`05` 适配器扫描卷状态（窗口 1024、栈上、无动态分配），用 70 的纯逻辑判定（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。**诚实边界**：通道未装 ⇒ 原样 `NOT_SUPPORTED`；**无事可做 ⇒ OK + 10000 基点**（真回答、幂等）；**有事可做 ⇒ `NOT_SUPPORTED`** 且进度按事实回填——执行侧还需 per-subject 元数据（extent 归属 / 释放条件），那是数据面的**下一步插入点**（与 `file_read` 的「尺寸 > 0 分支」同型，不假装能做）。 |
| `device_health` | 函数表成员 | 40-元数据引擎 | （device_health） | 已具备 | E2-A：`05` 表内**直接别名** `stfs_meta_device_health`（40 新增卷作用域包装，签名与 API 成员逐字一致） |
| `dir_close` | 函数表成员 | 40-元数据引擎 | （dir_close） | 已具备 | API v1.14.0：对称 `file_close`，只释放目录槽、**不改盘**；40 的实现面 `stfs_meta_dir_close(volume, dir)` 与 API 成员**签名逐字一致** ⇒ `05` 表内**直接别名**。取证：40 的 `test/test_main.c` B8（含「对文件槽调 `dir_close` ⇒ `INVALID_HANDLE`」与「重复关闭 ⇒ `INVALID_HANDLE`」）；`05` 侧同一性断言 + 坏句柄转发断言（`test/test_assembly.c`） |
| `dir_create` | 函数表成员 | 40-元数据引擎 | （create） | 已具备 | E2：40 侧对象层实现 `stfs_meta_dir_create`（父/子主体同一事务提交；载荷用格式四层）；`05` 表内**适配器**从父句柄恢复卷句柄（API 该成员不带 volume） |
| `dir_enum` | 函数表成员 | 40-元数据引擎 | （dir_enum） | 已具备 | E2：40 侧 `stfs_meta_dir_enum`（只读；线性扫描条目区、跳过墓碑；含**分页游标**；`filter` 按保留处理——API 未定义过滤位；`affected_count` 如实为 0）；`05` 表内**适配器**从 `opts->handle` 恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_dir_enum`（`assembly.c:212`）+ 表绑定 `assembly.c:736` |
| `dir_link` | 函数表成员 | 40-元数据引擎 | （dir_link） | 已具备 | E2：40 侧 `stfs_meta_dir_link`（硬链接：在父目录插入指向**既有主体**的条目、对象不复制；属性记录复制到本目录属性区；`symbolic != 0` 如实报 `NOT_SUPPORTED`——符号链接载荷格式未定；同名 ⇒ `ALREADY_EXISTS(-41)`）。**已知限制**：没有跨目录反向指针 ⇒ 目标目录的 `link_count` 本版不递增（待后续批次）。`05` 表内**直接别名**（签名逐字一致）；执行侧实证：`05-API装配层/assembly.c` 表绑定 `assembly.c:740`（签名逐字一致 ⇒ 直接别名） |
| `dir_remove` | 函数表成员 | 40-元数据引擎 | （dir_remove） | 已具备 | E2：40 侧 `stfs_meta_dir_remove`（打墓碑 + 提交；`recursive=0` 且目录非空 ⇒ `DIR_NOT_EMPTY(-44)`；`recursive!=0` 却非目录 ⇒ `NOT_DIR(-42)`；**正常删除同时释放属性槽**，`mark_only!=0` 则保留；**空间回收归 reclaim**，本面不假装已回收）；`05` 表内**适配器**从父句柄恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_dir_remove`（`assembly.c:231`）+ 表绑定 `assembly.c:737` |
| `dir_rename` | 函数表成员 | 40-元数据引擎 | （dir_rename） | 已具备 | E2：40 侧 `stfs_meta_dir_rename`（**同父**：一次载荷内插新名 + 打旧墓碑；**跨父**：先读目的（局部缓冲，避开 `obj_scratch` 冲销）再读源，**一个事务写两个主体**；`on_conflict`/`allow_cross_subvol` 非 0 如实报 `NOT_SUPPORTED`；目标同名 ⇒ `ALREADY_EXISTS(-41)`）；`05` 表内**适配器**从 src/dst 父句柄恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_dir_rename`（`assembly.c:253`）+ 表绑定 `assembly.c:738` |
| `dir_set_program_folder` | 函数表成员 | 40-元数据引擎 | （dir_set_program_folder） | 已具备 | E2：40 侧 `stfs_meta_dir_set_program_folder` —— 用槽里的 `parent`/`attrs_slot`（§5.14 的结构性决定）**按主体匹配**定位父目录里的 dirent（游标即条目末尾，无需反向指针/名字），**同时**更新 dirent 的 `PROG` 标志与属性记录的 `in_program_folder`（两处一致），走父目录新版本 + 提交（CoW）；v1 **如实不支持** `propagate != 0`（子树传播留后续批次）；文件句柄 ⇒ `INVALID_ARG`（只对目录设）。`05` 表内**适配器**从槽里的 volume 恢复卷句柄 |
| `event_ack` | 函数表成员 | 40-元数据引擎 | （event_ack） | 已具备 | E2（§5.15）：40 侧 `stfs_meta_event_ack` —— 按 `seq` **全有或全无**移除（先全部校验存在，否则 `NOT_FOUND`；不回绕、不部分删除）；重复 ack ⇒ `NOT_FOUND`（用例有牙核对「整批拒绝后有效那条还在」）。`05` 表内**直接别名**；执行侧实证：`05-API装配层/assembly.c` 表绑定 `assembly.c:766` |
| `event_append` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_event_append`（子表成员，随 `safepath` 接线即可达） |
| `event_drain` | 函数表成员 | 40-元数据引擎 | （event_drain） | 已具备 | E2（§5.15）：40 侧 `stfs_meta_event_drain` —— 卷内事件队列（放卷上下文，加性）；**拷贝不删除**（删除归 `event_ack`）；`high_priority_only` 支持，且**明确定义**`STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING` 为高优先（满足 API 的「高优先必须可被验证」可观察性要求，不报 0 蒙过去）；非 0/1 值 ⇒ `INVALID_ARG`；`total_backlog` = 本次未返回条数。`05` 表内**直接别名**（签名逐字一致）；执行侧实证：`05-API装配层/assembly.c` 表绑定 `assembly.c:765` |
| `file_close` | 函数表成员 | 40-元数据引擎 | （close） | 已具备 | E2：40 侧 `stfs_meta_file_close`（释放文件句柄槽；**只接受文件句柄** —— 卷句柄/目录句柄一律 `INVALID_HANDLE`，不静默接受）。`05` 表内**直接别名** |
| `file_get_attr` | 函数表成员 | 40-元数据引擎 | （file_get_attr） | 已具备 | E2（§5.14 第②步）：40 侧 `stfs_meta_file_get_attr` —— 按**句柄槽里记的父目录主体 + 属性槽号**重读父目录载荷取属性记录（解决 dirent 无反向指针的问题）；`bypass_cache` 在 v1 天然成立（每次都重读，**不假装有缓存**）。`05` 表内**适配器**从槽里的 volume 恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_get_attr`（`assembly.c:281`）+ 表绑定 `assembly.c:744` |
| `file_ioctl` | 函数表成员 | 40-元数据引擎 | （file_ioctl） | 已具备 | E2：40 侧 `stfs_meta_file_ioctl` —— API 把它定义为「**设备私有控制通道**」⇒ 由实现定义 code 是设计意图，不是权宜。本实现只定义**一个包内 code** `STFS_META_IOCTL_FILE_HEAD`（0x4D460001，取 32 B 文件头；不接受输入；缓冲不足 ⇒ `BUFFER_TOO_SMALL`）；**其余 code 一律如实 `NOT_SUPPORTED`**（不发明）。`05` 表内**适配器**从槽里的 volume 恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_ioctl`（`assembly.c:335`）+ 表绑定 `assembly.c:747` |
| `file_open` | 函数表成员 | 40-元数据引擎 | （open） | 已具备 | E2（§5.14 第①步）：40 侧 `stfs_meta_file_open`（按 `dir`+`component` 或**单分量** `path` 解析；`CREATE` 时在同一事务里建**父目录条目 + 文件对象**（32 B 文件头，§5.14）；返回文件句柄与属性记录）；v1 **如实不支持**：`file_id` 索引 / `DIRECTORY` / `TRUNCATE` / `NO_FOLLOW` / `DELETE_ON_CLOSE` / `BYPASS_CACHE`（`access`/`share` 忽略）。`05` 表内**直接别名**（签名逐字一致） |
| `file_read` | 函数表成员 | 40-元数据引擎 | （read） | 已具备 | E2（§5.14 第③步）：40 侧 `stfs_meta_file_read` —— 按 API 的**分段语义**（`base` + `segments[]={offset,length}`）实现；文件尺寸以**属性记录**为权威。诚实 v1：**尺寸为 0 ⇒ 读 0 字节且不触碰调用方缓冲**（POSIX 语义，用例有牙核对缓冲未被写）；**尺寸 > 0 ⇒ 真读**（B6 文件块已落：载荷内布局 `first_blk==0` / v2 位置映射，`40-元数据引擎/file.c:4492-4540`；尺寸以属性记录为权威）；唯一 `NOT_SUPPORTED` 是 **`opts->verify != STFS_VERIFY_NONE`**（无校验/修复实现，`file.c:4451-4454`）；`CRC32C`/`CRC32C_AND_REPAIR` ⇒ 如实不支持。取证：`40-元数据引擎/test/test_main.c:2704/2707/2709`（"改前：size>0 ⇒ NOT_SUPPORTED"那条断言已随之更新），本轮重编译实跑 2723 项检查 0 失败（lib-40 2026-11-11 报）。`05` 表内**适配器**（从 `opts->handle` 的槽取 volume） |
| `file_seek` | 函数表成员 | 40-元数据引擎 | （file_seek） | 已具备 | E2（§5.14 第③步）：40 侧 `stfs_meta_file_seek` —— **无状态纯计算**（当前位置由调用方保持），成功返回新的绝对偏移、失败返回 `STFS_ERR_*` 负值；v1 支持 `SET` 与 `END`（`END` 的尺寸取**属性记录**，符合 §5.14'属性为 size 权威'）；`CURRENT`（本面无位置状态）与 `DATA_CLUSTER`（数据块链未落地）**如实报不支持**。`05` 表内**适配器**从槽里的 volume 恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_seek`（`assembly.c:303`）+ 表绑定 `assembly.c:746` |
| `file_set_attr` | 函数表成员 | 40-元数据引擎 | （file_set_attr） | 已具备 | E2：40 侧 `stfs_meta_file_set_attr` —— 按 `mask` 逐位应用，改完走**父目录新版本 + 提交**（CoW），`affected` 报告父目录主体；**支持** 7 个纯元数据位（压缩/加密/三时间/ntfs/class）；`SIZE_BYTES` **如实报不支持**（需数据路径），未定义位 ⇒ `INVALID_ARG`（不猜）。`05` 表内**适配器**；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_set_attr`（`assembly.c:291`）+ 表绑定 `assembly.c:745` |
| `file_truncate` | 函数表成员 | 40-元数据引擎 | （file_truncate） | 已具备 | E2（§5.14 第④步）：40 侧 `stfs_meta_file_truncate` —— 诚实最小版：`size == 当前 size_bytes` ⇒ **真 no-op**（不提交，`affected_count = 0` 如实）；`size == 0` 且原非 0 ⇒ **真写回**（`size_bytes`/`alloc_bytes`/`reserved_bytes` 归零 + `modified_ns`，走属性改写 + 父目录新版本 + 提交）；`size > 0` ⇒ 需**分配数据块**（数据链未落地）⇒ 如实 `NOT_SUPPORTED`；坏/目录句柄 ⇒ `INVALID_HANDLE`。`05` 表内**适配器**从槽里的 volume 恢复卷句柄；执行侧实证：`05-API装配层/assembly.c` 适配器 `ea_file_truncate`（`assembly.c:360`）+ 表绑定 `assembly.c:749` |
| `file_write` | 函数表成员 | 40-元数据引擎 | （write） | 已具备 | E2（§5.14 第④步，按 §5.14.1 定稿）：40 侧 `stfs_meta_file_write` —— 数据放**对象载荷内**（`[32 B 头][16 B 块头][数据…]`，单块 v1；`first_blk = 0` 表示载荷内布局）；属性 `size_bytes`/`alloc_bytes`(整载荷)/`reserved_bytes`(块内预留) 同步更新，**一个事务**提交父目录与文件对象；`offset > 原尺寸` 的空洞**补 0**。**如实不支持**：多段/段内偏移非 0（**分段语义未经 API 作者确认，不发明**）、`preallocate_bytes`、未知 `mode`、超载荷上限（大文件/独立簇后续批次）。`05` 表内**适配器**（从 `opts->handle` 的槽取 volume） |
| `fs_check` | 函数表成员 | 40-元数据引擎 | （check） | 已具备 | E2：40 侧卷作用域实现 `stfs_meta_fs_check`（引擎复用 `stfs_meta_ledger_verify`；进度如实：一次性判定 done == total == 1、`cancellable = 0`），`05` 表内直接别名 |
| `info` | 函数表成员 | 05-API装配层 | （library_info） | 已具备 | E1 切片 1 已实现（`stfs_library_info`，测试有 `t->info == stfs_library_info` 同一性断言）；**归属由 `A0-Windows集成层` 改正为 `05-API装配层`** —— 装配层才是库信息入口的所有者（A0 的纪律不允许它持表） |
| `kernel` | 函数表成员 | 05-API装配层 | （kernel） | 已具备 | **E6 接线（本轮实测）**：`05-API装配层/assembly.c` 的 `ea_kernel_table()` 往**调用方的表**里填 **27** 个成员（**5 条真别名** `name_fold_eq` / `cluster_is_bad` / `journal_ctx_bytes` / `journal_close_ex` / `journal_head_write_ex` + **22 条薄适配器**；v1.21.0 追加 `smart_poll`），`g_api.kernel` 直接别名、零新增全局。取证：`test/test_assembly.c`（`kernel(&tbl)` 返回 OK + `struct_size == sizeof(stfs_kernel_v1_t) == 232` + **27 个成员逐个非 NULL** + 5 条**同一性**断言 + 6 组行为取证 + 3 条负对照**真红**：置 NULL ⇒ `FAIL` 且 `RUN_EXIT=1`）。逐成员对照表见 `05-API装配层/verify/kernel-coverage.md` |
| `kernel_read` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_op_kernel_read`（子表成员，随 `safepath` 接线即可达） |
| `ledger_parse` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_op_ledger_parse`（子表成员，随 `safepath` 接线即可达） |
| `progress_query` | 函数表成员 | 40-元数据引擎 | （query） | 已具备 | E2：40 侧 `stfs_meta_progress_query` —— v1 **无异步引擎**，故不假装有：`fs_check` 成功时把该次进度记进 ctx（加性 `last_progress`/`has_last_progress`），查询时**命中同 opcode 则返回该记录**，否则**如实 `NOT_FOUND`**（不编造 idle 数据）；opcode = 0 / 空出参 / 坏卷 各自如实拒。`05` 表内**直接别名**（签名逐字一致） |
| `reclaim` | 函数表成员 | 70-文件块与分配 | （reclaim*） | 已具备 | **E4 接线（本轮实测）**：走 **「簇状态通道」**——40 宿主回调虚表尾部新增可选 `query_states`（值域 0=FREE/1=DELAYED/2=USED，与包 70 的 `stfs_cluster_state_t` 同值，装配层有编译期对拍），并新增 `stfs_meta_alloc_query_states()` / `stfs_meta_alloc_capacity_clusters()`；两个集成层分配器（`tools/stfs_image.c`、`tools/d0_mkfs.c`）按 **bump 语义精确推导**状态。`05` 适配器扫描卷状态（窗口 1024、栈上、无动态分配），用 70 的纯逻辑判定（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。**诚实边界**：通道未装 ⇒ 原样 `NOT_SUPPORTED`；**无事可做 ⇒ OK + 10000 基点**（真回答、幂等）；**有事可做 ⇒ `NOT_SUPPORTED`** 且进度按事实回填——执行侧还需 per-subject 元数据（extent 归属 / 释放条件），那是数据面的**下一步插入点**（与 `file_read` 的「尺寸 > 0 分支」同型，不假装能做）。 |
| `safepath` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | E1-2a：`05-API装配层` 表内**直接别名** `stfs_sp_get_safepath_v1`（签名逐字一致、零适配） |
| `sector_read` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_op_sector_read`（子表成员，随 `safepath` 接线即可达） |
| `sector_write` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_op_sector_write`（子表成员，随 `safepath` 接线即可达） |
| `snapshot_clone` | 函数表成员 | 40-元数据引擎 | （snapshot_clone） | 已具备 | E2：40 侧实现面 `stfs_meta_snapshot_clone` 已具备（快照克隆：FULL/COW），API 成员比它少一个结果结构 ⇒ `05` 表内**薄适配器**（结果结构按值接收即弃）。**task-51（2026-12-15）**：驱动产品消费者接上——`windows-driver/stfs_win.c:18432` FSCTL `0x92288` → `StfsWinSnapshotClone`（`:18451`）→ `d->api->snapshot_clone`（`:18479`，05 主表 `assembly.c:2689` → 40）；FULL 复制簇、COW 由 40 如实拒 `-4`（驱动原样上浮 `STATUS_NOT_SUPPORTED` + `out->api_status=-4`）。05 公开面用例 `test/test_snapshot_clone_public.c`（18 项）；未 VM 实测 |
| `snapshot_create` | 函数表成员 | 40-元数据引擎 | （snapshot_create） | 已具备 | E1-2c：**薄适配器**（同上，`out` 按值接收即弃） |
| `snapshot_destroy` | 函数表成员 | 40-元数据引擎 | （snapshot_destroy） | 已具备 | E1-2b：别名 `stfs_meta_snapshot_destroy`（逐字一致、零适配） |
| `snapshot_list` | 函数表成员 | 40-元数据引擎 | （snapshot_list） | 已具备 | E1-2b：别名 `stfs_meta_snapshot_list`（逐字一致、零适配） |
| `subject_freeze` | 函数表成员 | 40-元数据引擎 | （subject_freeze） | 已具备 | E2-B'：薄适配器 —— 40 的实现**明确接受 `target == NULL`**，API 三参形态传 NULL |
| `subject_gen_map` | 函数表成员 | 40-元数据引擎 | （subject_gen_map） | 已具备 | E2-B'：**归属改正**（原登记 80/`gen_map_current`）：40 的 `stfs_meta_subject_gen_map` 与 API 成员注释**逐字同义**（「冻结主体的 old → next 映射（含断点），供缓存按映射转换或丢弃」）⇒ 40 是唯一所有者，80 只是消费方；`05` 表内直接别名 |
| `subject_handover` | 函数表成员 | 40-元数据引擎 | （subject_handover） | 已具备 | E2 补取证解锁：薄适配器（40 多一个 `out` 结果结构） |
| `subject_invalidate` | 函数表成员 | 80-翻译层与热缓存 | （subject_invalidate） | 延后 | **延后（E3）**：需 80 侧热缓存的 per-volume 句柄（与 `window_*` 同类的作用域问题：API 给卷、下级吃缓存句柄） |
| `subject_query` | 函数表成员 | 40-元数据引擎 | （subject_query） | 已具备 | E2-B'：`05` 表内**直接别名** `stfs_meta_subject_query`（签名逐字一致） |
| `subvol_create` | 函数表成员 | 40-元数据引擎 | （subvol_create） | 已具备 | E1-2c：**薄适配器**（同上，`out` 按值接收即弃） |
| `subvol_destroy` | 函数表成员 | 40-元数据引擎 | （subvol_destroy） | 已具备 | E1-2b：别名 `stfs_meta_subvol_destroy`（逐字一致、零适配） |
| `subvol_list` | 函数表成员 | 40-元数据引擎 | （subvol_list） | 已具备 | E1-2b：别名 `stfs_meta_subvol_list`（逐字一致、零适配） |
| `txn_abort` | 函数表成员 | 40-元数据引擎 | （txn_abort） | 已具备 | **2026-12-09 接线（票 #21 §3.1-1）**：v1.8.0 已把旧形态语义定死为「**卷由 txn 隐含**」，而 40 的反查面**早已存在**（`txn.c:87 stfs_meta_txn_volume`，`g_txn_reg` 登记表、只解析**进行中**事务）——原「延后」的理由（"需 API MINOR 追加带 volume 的形态"）基于一条**过期注释**。05 侧薄适配器：反查到卷 ⇒ `stfs_meta_txn_abort(volume, txn)`；反查不到 ⇒ `STFS_ERR_INVALID_HANDLE`(-23)（契约 `stfs.h:2668-2670`「反查失败 ⇒ INVALID_HANDLE，不得猜成当前唯一打开卷」）。取证：`05-API装配层/test/test_assembly.c`「事务旧形态」段，**真挂载卷**实跑：进行中事务 `rc=0`、同一 id 再 abort `rc=-23`。 |
| `txn_begin` | 函数表成员 | 40-元数据引擎 | （txn_begin） | 已具备 | E2：40 侧实现面 `stfs_meta_txn_begin(volume, scope, max_bytes, out_txn, info)` **早已具备**（API 的 `txn_begin` **自带 volume**、与实现面同构，只差一个可选 info 出参）⇒ `05` 表内**薄适配器**（info 传 NULL）。**更正**：此前该行与其操作码行被记为「延后/未装配」并称「旧形态不匹配」，实测对 `txn_begin` 是**误判**（真正不匹配的是无 volume 的 `txn_commit`/`txn_abort`）。 |
| `txn_commit` | 函数表成员 | 40-元数据引擎 | （txn_commit） | 已具备 | **2026-12-09 接线（票 #21 §3.1-1）**：v1.8.0 已把旧形态语义定死为「**卷由 txn 隐含**」，而 40 的反查面**早已存在**（`txn.c:87 stfs_meta_txn_volume`，`g_txn_reg` 登记表、只解析**进行中**事务）——原「延后」的理由（"API 需 MINOR 追加 `_ex` 形态"）基于一条**过期注释**（40 侧反查面后来落地了，桩没跟着改）。05 侧薄适配器：反查到卷 ⇒ `stfs_meta_txn_commit(volume, txn, …)`（40 的 `out` 按值接收即弃）；反查不到 ⇒ `STFS_ERR_INVALID_HANDLE`(-23)（契约 `stfs.h:2668-2670`）。取证：`05-API装配层/test/test_assembly.c`「事务旧形态」段，**真挂载卷**实跑：进行中事务 `rc=0`、同一 id 再提交 `rc=-23`（有牙：证明真推进了状态，不是"无条件 OK"）、`txn=0`/陌生 id `rc=-23`。**已知行为差异**：旧形态**没有** `_ex` 的幂等重提交——已提交过的事务在旧形态下回 -23（`_ex` 回 OK，`txn.c:422-433`），这是「只解析进行中事务」那条纪律的直接后果。 |
| `verify_crc32c` | 函数表成员 | 20-兼容层与安全路径 | （get_safepath_v1） | 已具备 | 由 L4 安全路径表提供：包 20 `stfs_sp_get_safepath_v1()` 填表，实现在 `stfs_sp_op_verify_crc32c`（子表成员，随 `safepath` 接线即可达） |
| `volume_close` | 函数表成员 | 40-元数据引擎 | （volume_close） | 已具备 | E1-2b：别名 `stfs_meta_volume_close`（逐字一致、零适配） |
| `volume_flush` | 函数表成员 | 40-元数据引擎 | （volume_flush） | 已具备 | E2 补取证解锁：薄适配器（40 多一个 `out` 结果结构） |
| `volume_format` | 函数表成员 | D0-卷与分区管理 | （volume_format） | 已具备 | **E4 接线（本轮实测）**：`D0` 的 `d0_volume_format()` 与 API 成员**签名逐字一致** ⇒ 05 表内**直接别名**（同 `txn_abort` 之例），不写薄适配器。实现走 API **v1.4.0** 的**双通道**：`device_desc`（调用方构造的 `stfs_sp_device_t`）+ `ctx_storage`（40 上下文 + cluster_scratch + cache 的整块内存）——因为实现侧 freestanding**不做设备发现**，且 `d0_format_volume()` 需要带 scratch 的上下文（scratch 按簇大小可达数十 KB，不能放栈上）。实现链：`d0_format_layout()`（放不下 ⇒ `NO_SPACE`，不静默截断）→ 在调用方内存里装配 40 上下文 → `d0_format_volume()` → 回填结果；`ctx_size` 不足 ⇒ `NO_SPACE`；`uuid` **无随机源** ⇒ 由 (label, volume_sectors) **确定性派生**（代码内注明非密码学随机）。 |
| `txn_commit_ex` | 函数表成员 | 40-元数据引擎 | （txn_commit） | 已具备 | v1.3.0 表尾追加的**带卷**形态（旧形态不带卷、实现侧无法定位事务）；`05` 表内薄适配器（40 多一个 `out` 结果结构） |
| `txn_abort_ex` | 函数表成员 | 40-元数据引擎 | （txn_abort） | 已具备 | v1.3.0 表尾追加；`05` 表内**直接别名** `stfs_meta_txn_abort`（签名逐字一致） |
| `volume_open` | 函数表成员 | 40-元数据引擎 | （volume_open） | 已具备 | v1.3.0 补齐 per-volume 上下文存储位置后接线：`05` 侧适配器把**调用方提供**的上下文存储交给 40 的 `stfs_meta_volume_open`（本层零全局、零分配；存储缺失或过小即拒） |
| `volume_query` | 函数表成员 | 40-元数据引擎 | （volume_query） | 已具备 | E2 补取证解锁：判据②b 取证已补（40 test/ 新增有效卷正面 + 坏句柄负对照），`05` 表内**直接别名** `stfs_meta_volume_query` |
| `window_begin` | 函数表成员 | 50-日志体系与恢复 | （window_begin） | 已具备 | **2026-12-15 同步（`dc1c51a` + D4 公开面 v1.29.0）**：05 的薄适配器 `ea_window_begin`（`assembly.c:2445`）→ 50 的 `stfs_journal_window_begin`（`50-日志体系与恢复/layer.c:208`）；`ea_window_commit/status`（`:2474` / `:2500`）经 `ea_window_project_result` 外传 `empty_window` / `crossed_half_count`（契约 v1.29.0 尾追）并按 `mutated_capacity` 判容量（不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`，不截断）。**task-165（2026-12-15）起支持非空主体集窗口**：集合由 40 圈定（`stfs_meta_subject_window_set`，选待移交的 FROZEN/CONVERTING 主体 + 目标），`ea_window_begin` 作为执行输入交给 50；集合为空仍走空窗口。判据：50 的 `test_checkpoint.c:2042` 起的窗口段（AC-50.12/A1）＋ 05 的 `test/test_window_public.c`（公开表三接口调用 + 与 50 同脚本 10 步对拍）＋ 40 的 `test_window_subject_set` / 50 的 `test_window_nonempty_set` / 05 `test_assembly` 窗口段非空路径。**产品路径消费者 0**（驱动无窗口语义入口） |
| `window_commit` | 函数表成员 | 50-日志体系与恢复 | （window_commit） | 已具备 | **2026-12-15 同步（`dc1c51a`）**：`ea_window_commit`（`assembly.c:2287`）→ `stfs_journal_window_commit`（`layer.c:268`）。**产品路径消费者 0**（同上） |
| `window_status` | 函数表成员 | 50-日志体系与恢复 | （window_status） | 已具备 | **2026-12-15 同步（`dc1c51a`）**：`ea_window_status`（`assembly.c:2325`）→ `stfs_journal_window_status`（`layer.c:368`）。**产品路径消费者 0**（同上） |
| `STFS_FORMAT_VERSION_DISK` | 格式版本常量 | 20/30/40/50 各一份 | （待别名对齐，批 2） | 延后 | **延后（批 2 别名对齐）**：两侧（API 与各包）都有该常量但名字未对齐；按 §14.3 的加性纪律，随批 2 统一别名 + 编译期断言，不在本批混入 |
| `STFS_FORMAT_VERSION_JOURNAL` | 格式版本常量 | 20/30/40/50 各一份 | （待别名对齐，批 2） | 延后 | **延后（批 2 别名对齐）**：两侧（API 与各包）都有该常量但名字未对齐；按 §14.3 的加性纪律，随批 2 统一别名 + 编译期断言，不在本批混入 |
| `STFS_FORMAT_VERSION_META` | 格式版本常量 | 20/30/40/50 各一份 | （待别名对齐，批 2） | 延后 | **延后（批 2 别名对齐）**：两侧（API 与各包）都有该常量但名字未对齐；按 §14.3 的加性纪律，随批 2 统一别名 + 编译期断言，不在本批混入 |
| `STFS_FORMAT_VERSION_STORAGE` | 格式版本常量 | 20/30/40/50 各一份 | （待别名对齐，批 2） | 延后 | **延后（批 2 别名对齐）**：两侧（API 与各包）都有该常量但名字未对齐；按 §14.3 的加性纪律，随批 2 统一别名 + 编译期断言，不在本批混入 |
| `STFS_CAP_*` | 能力位（族） | 05-API装配层 | （cap_report） | 已具备 | E1-3：装配层 `stfs_ea_cap_report` **聚合核心申报**（包 40 `stfs_meta_impl_caps`），经 `stfs_library_info.impl_caps` 如实上报（取不到则报 0，宁少不多） |
| `STFS_VOLATTR_*` | 卷属性位（族） | （家族，见判据①计数） | — | 延后 | **延后（随 D0/E4）**：卷属性位的语义由格式化/挂载选项承载；随 `volume_format` 批次落地，避免现在凭空造一个「解释器」 |
| `STFS_FEATURE_*` | 特性位（族） | （家族，见判据①计数） | — | 延后 | **延后（随 D0/E4）**：特性位同理 —— 由挂载选项的接受/忽略语义承载 |
| `STFS_FORMAT_*` | 格式化标志位（族） | （家族，见判据①计数） | — | 延后 | **延后（随 D0/E4）**：格式化标志位同理，随 `volume_format` 落地 |


### 2026-11-12 追平：v1.20.0 / v1.21.0 新增对外面（A 类 / B 类 / 操作码 三分）

> 分类口径由 Lead 2026-11-12 裁定：**A 类** = 引擎已有、只差装配（`未装配`）；
> **B 类** = 引擎真缺（`未具备`）；**操作码** = **不是新能力**，是「已有能力对应的操作码」⇒ 随该成员装配。
> 三者**不混成一个数**：缺口基线里按 `类=A/B/OP` 分开记，判定输出必须打印三类计数。

| 面 | 类别 | 归属包 | 实现符号 | 状态 | 取证/批次 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `alloc_walk` | 函数表成员 | 05-API装配层 | （alloc_walk） | 已具备 | **2026-11-12 已接线**：`05/assembly.c` 的 `ea_alloc_walk`。**旧台账两处更正**：① 原记「40 不提供 owner 字段 ⇒ 只能恒 0」**已不成立**（40 早有 `stfs_meta_alloc_walk_ex` + `stfs_meta_used_extent_owner_t`，owner 来源是主体行 `{kind,a,b,gen}`）；② 原记「阻塞」**降级为已解**，剩下的只是 `kind` 语义差，本层逐值映射：40 的**对象角色** `RESERVED` ⇒ API `STFS_ALLOC_KIND_RESERVED`（★ 绝不能落到 `FREE`，本面是 P0 闸的数据源），其余 8 个角色 ⇒ `USED`，**未知角色 ⇒ `STFS_ERR_ABI_MISMATCH`**（不降级、不猜）。分页：API 的 max_entries 限条目数、40 的 max_extents 限项数 ⇒ 本层不用 max_extents（传 0），由**回调按 cap 拒绝**，40 的 led_walk_paged_core 据此把续扫点记成「本项内已发条数」（w.seen）⇒ 重来不重不漏（用 40 的既有契约，**不自己编游标**）。**2026-12-20（task-226）**：改调 `stfs_meta_alloc_walk_ex_fast`——该卷的已用簇位图快照全量校验通过（头/位图 CRC、几何、与当前总账同 txn_id 同 epoch、自含自身簇）时按位图发合并连续区间（令牌相位 6 = **续扫位置**：inline 全局位偏移 c / chunked 分块号+块内位；第 1 页全量校验，续页轻校验只读根对象、分块块体按需懒装并逐块核 payload 长+块位图 CRC；225 MiB chunked 卷 max_extents=1 分页 26 页 1256→456 扇区、均 48.3→17.5/页，task-248），任一条不符内部回退慢路径 `_ex`（占用集逐簇等价）；**快路径的 owner 恒 0、无 NOT_MOVABLE/PACK_SHARED 标志**（本适配器唯一产品消费者是驱动 `StfsWinAllocRebuild`：只看 first/count 标已用段；归属探针直调 `_ex`）。写开关 `stfs_meta_used_bitmap_set` 默认 0（零行为零 I/O）。**★ 2026-11-12 更正**：此前这里写「照抄 max_extents 会从一项中间截断 ⇒ 永久漏报」——**机理写错了**。变异体实测（把传 0 改成 opts->max_entries）显示：条目数不变、页数 7→8 ⇒ 40 是**超出** max_extents（最多一项的 extent 数）而**不是**截断。⇒ 照抄的真实风险是**越界写调用方数组**，不是漏报。守卫（回调按 cap 拒绝）本来就对，错的只是我写的理由；牙 = tools/api_write_probe.c 的「③ 分页等价性」。`aggregates_valid` **全 0** 且四个计数全 0：40 的 `stats.clusters` 头注释明确「含重叠、不是去重后的已用簇数」故 `used` 不可算，`free`/`delayed` 是 70 的状态，`total` 虽可算但 bit0 同时覆盖 total/used ⇒ 半个有效不能置位。flags：`PACK` ⇒ `PACK_SHARED`；表根/快照根/子卷根 ⇒ `NOT_MOVABLE`；可引导卷上**全条** `NOT_MOVABLE`（与 40 的 INV-6 同向），`KERNEL_FILE`/`BOOTABLE_OBJECT` 保持 0 并注明「0 = 本层未判定，不等于已确认非内核文件」。取证：`05/test/test_assembly.c` ⑨（8 条 fail-closed 负对照 + 1 条「守卫之后真到 40」的 `INVALID_HANDLE`） |
| `dir_remove_subject` | 函数表成员 | 40-元数据引擎 | （dir_remove_subject） | 已具备 | **2026-11-12 已接线**：`05/assembly.c` 的 `ea_dir_remove_subject`（API 3 参 / 40 6 参 ⇒ 薄适配器；`flags != 0` ⇒ INVALID_ARG，`flags == 0` ⇒ `recursive=0, mark_only=0`，两个出参 NULL） |
| `discard` | 函数表成员 | 05-API装配层 | （discard） | 已具备 | **2026-11-12 已接线**：`05/assembly.c` 的 `ea_discard` —— 逐段调 `stfs_st_discard_range()` 并累计；**两处必须换算**：`skipped`（30 报**簇数**）× `cluster_sectors` = `sectors_skipped`；`supported`(1=支持) **取反** = `unsupported`(1=不支持)。`cluster_sectors` 取自 `stfs_meta_ctx_of(volume)->storage.cluster_sectors`（簇↔扇区只有 30 一个实现点） |
| `flush_ex` | 函数表成员 | 05-API装配层 | （flush_ex） | 已具备 | **2026-11-12 已接线**：`05/assembly.c` 的 `ea_flush_ex` —— **逐字段**搬（两个结构同为 24 B 但 `device_barrier` u32 vs u64 ⇒ 不许按位直传）；`bytes_flushed` 由 30 真报（AC-30.19 三段）；`out->struct_size` 不符 ⇒ INVALID_ARG（fail-closed） |
| `volume_identify` | 函数表成员 | 05-API装配层 | （volume_identify） | 已具备 | **2026-11-12 已接线**：`05/assembly.c` 的 `ea_volume_identify`（现值：定义 `assembly.c:128`、表绑定 `:2547`）—— 从 `device_desc`（`stfs_sp_device_t`）建一个**只填两项**的 30 上下文（`safe.device` + `partition_sectors`）交给 `stfs_meta_identify_probe()`；它**不碰** geometry/scratch（内部用 `sec[512]` 栈缓冲）⇒ 零动态分配、**无需改 API 签名**。三态语义由 40 保证：不是我的卷 ⇒ OK+`is_stfs=0`；是我的但坏 ⇒ CORRUPT · **产品路径消费者：驱动 4 处 `->volume_identify`**（`windows-driver/stfs_win.c:5475`/`:5512`/`:5519`/`:5524`；其中 2 处真实调用、2 处 NULL 判据，全文 7 处出现；`0c5db89` 卷身份下沉）—— 今晚唯一非 0 的成员。判据：`40-元数据引擎/test/test_main.c:13676` 的 `test_volume_identify_three_states` |
| `extent_query` | 函数表成员 | 40-元数据引擎 | （extent_query） | 已具备 | **2026-11-12 已实现并装配**：40 侧 `stfs_meta_file_extent_query` 与 API 成员**逐字一致** ⇒ 05 直接别名。分页游标是**字节偏移**（`start_offset`/`next_offset`，只由 40 解释，消费方只能原样回传）；页边界**不切段**（粒度是段）。`entry_count` **只有一个来源**（实际写入数），故「自报值与实际不符」在本实现里不可表达；真正会少给的情形是段表链装不下（> 256 段）⇒ `BUFFER_TOO_SMALL` 且 `entry_count = 0`、`next_offset = start_offset`（不给半份、不假装走完）。取证：`40-元数据引擎/test/test_main.c:12715` 的 E1 用例（交错写两个文件造非连续段表，再独立读一遍段表逐段比 `first_cluster`/`cluster_count`，**不信适配器自报的 entry_count**） |
| `file_lock` | 函数表成员 | 40-元数据引擎 | （file_lock） | 已具备（驱动未接 IRP） | **2026-12-14 23:58（`c4f279a`）从桩变真实现**：40 的 `lock.c` 是唯一实现（`stfs_meta_file_lock`，`40-元数据引擎/lock.c:184`；卷级**内存**锁表 `STFS_META_LOCK_SLOTS`=64，零动态分配、不落盘）；05 `assembly.c:2654` **直接别名**（签名与 API 逐字一致 ⇒ 零适配），派发表 `assembly.c:3013` STUB→WIRED。语义按契约：`length==0`=无界、同 `owner_id` 不与自己冲突、冲突=`STFS_ERR_TXN_CONFLICT`(-81)、`STFS_LOCK_WAIT` 如实 -4（无等待通道）、`flags` 保留位 -20、unlock 精确范围。**产品路径消费者 0**：驱动无 `IRP_MJ_LOCK_CONTROL` 分支（`windows-driver` 0 命中）⇒ `LockFile`/`LockFileEx` 今天拿不到它，接线要驱动侧设计 + VM 复验。**不写裸「已具备」的原因**：②b 要求取证在归属包 `40-元数据引擎/test/`，锁的 18 条判据在 `05-API装配层/test/test_assembly.c:1632` 起（走 API 表）⇒ 行留在具名缺口（A 类），等 40 侧补用例或 owner 改判归属。**#15 止血已过期**：表内不再是桩 |
| `recycle_sweep` | 函数表成员 | 05-API装配层 | （recycle_sweep） | 已具备 | **2026-12-14 WP3 接线（v1.27.0）**：`05/assembly.c` 的 `ea_recycle_sweep` 薄适配 —— 40 的 `stfs_meta_recycle_sweep(volume, force, stfs_meta_recycle_result_t*)` 结果结构是**40 私有类型** ⇒ 逐字段搬进 API 的 `stfs_recycle_result_t`；`out->struct_size` 必须等于 `sizeof(*out)`（fail-closed，同 `ea_flush_ex`），`out == NULL` 合法。**结果在任何返回值下都有效**（40 的既有契约：如实回报扫了几条/回收几条/放了几簇）⇒ 先拷贝字段再返回 rc。语义零改动：`force==0` 只回收已过期项、`force!=0` = 用户显式清空，判词只在 40（`dir_sweep_impl`），本层不复制第二份。为什么进表：驱动不许直连包根符号（`abi_baseline.py --expect-max 1`，那 1 处是认盘闸门 crc32c 的时序特例），而清扫发生在挂载成功之后、表就在手边。取证：`tools/api_write_probe.c` 齿④（**经表**调用 `force=1` ⇒ `purged=1 clusters_released=19`、全卷簇 39→20）+ 齿⑥（`force=0` 未过宽限时 `considered=1 purged=0 released=0`，且**先于** force=1 跑，避免同义反复） |
| `attr_blob_get` | 函数表成员 | 05-API装配层 | （attr_blob_get） | 已具备 | **2026-12-21（属性并集 v2 B 段，v1.32.0）**：40 的唯一实现 `stfs_meta_attr_blob_get`（`40-元数据引擎/file.c`，SD/xattr blob 对象读取 + 对象头/载荷 CRC 校验）；05 `ea_attr_blob_get` 只做槽句柄→volume 转发；表绑定见 `05-API装配层/assembly.c`。取证：`40-元数据引擎/test/test_main.c` 的 `test_attr_blob_channel`（读写/长度查询/损坏 CORRUPT/清除/重挂载）+ `05-API装配层/test/test_assembly.c` 的「属性并集 v2 公开面」块（经表取 SD 与长度查询） |
| `attr_blob_set` | 函数表成员 | 05-API装配层 | （attr_blob_set） | 已具备 | **2026-12-21（属性并集 v2 B 段，v1.32.0）**：40 的 `stfs_meta_attr_blob_set`（blob 对象先落盘、属性记录同事务提交、提交后回收旧 blob；32 KiB 上限 NO_SPACE；父目录块 v1 惰性升 v2；提交失败回滚不残留）；05 `ea_attr_blob_set` 槽→volume 转发 + `ea_tl_authoritative_bump`（与 `file_set_attr` 同口径）。取证同上（`test_attr_blob_channel` + `test_assembly.c` 公开面块） |
| `create_profile_set` | 函数表成员 | 05-API装配层 | （create_profile_set） | 已具备 | **2026-12-21（属性并集 v2 ②，v1.33.0）**：40 的 `stfs_meta_create_profile_set`（每卷内存态 create profile：umask/uid/gid/special_bits；flags=0 清除回默认；越界/尺寸不符 INVALID_ARG）；05 `ea_create_profile_set` 只做公开结构→40 结构同形拷贝（静态断言常量同值）。取证：`40-元数据引擎/test/test_main.c` 的 `test_create_inherit_profile` + `05-API装配层/test/test_create_profile.c`（默认/越界/回读） |
| `create_profile_get` | 函数表成员 | 05-API装配层 | （create_profile_get） | 已具备 | **2026-12-21（属性并集 v2 ②，v1.33.0）**：40 的 `stfs_meta_create_profile_get`（未显式设置时回默认 0022/0/0/0/flags=0）；05 `ea_create_profile_get` 回填 struct_size 与逐字段。取证同上（`test_create_inherit_profile` + `test_create_profile.c`） |
| `dir_create_ex` | 函数表成员 | 05-API装配层 | （dir_create_ex） | 已具备 | **2026-12-21（属性并集 v2 ②，v1.33.0）**：40 的 `stfs_meta_dir_create_special`→`dir_create_impl`（新目录按 profile/父继承写 v2 记录并并入 CREATE 请求特殊位；父块 v1 惰性升 v2；旧 `dir_create` 等价特殊位 0）；05 `ea_dir_create_ex` 父句柄→volume 恢复（同 `ea_dir_create`）。取证：`test_create_inherit_profile`（目录 mode 0750/special）+ `test_create_profile.c`（dir_create_ex 经公开表） |
| `attr_sd_assign` | 函数表成员 | 05-API装配层 | （attr_sd_assign） | 已具备 | **2026-12-21（F+ 路，v1.34.0）**：40 的 `stfs_meta_attr_sd_assign`（显式 self-relative SD 结构校验后原样存 SD blob；无显式则按父 SD 继承/默认模板生成并落盘；父无 SD/无 DACL ⇒ Owner/SYSTEM/Administrators Full + Users RX 模板）+ `stfs_meta_sd_validate`/`stfs_meta_sd_default_build` 纯函数（`40-元数据引擎/attrs_sd.c`）；05 `ea_attr_sd_assign` 只做槽句柄→volume 与 options 尺寸校验。取证：`40-元数据引擎/test/test_main.c` 的 `test_create_sd_2026_12_21` + `05-API装配层/test/test_create_profile.c`（经公开表显式/生成/负对照） |
| `file_query` | 函数表成员 | 40-元数据引擎 | （file_query） | 已具备 | **2026-11-14 起就已接（`f8de130` 一带），本行晚了一个月才跟上**：40 的唯一入口是 `stfs_meta_file_query_by_id`（`40-元数据引擎/file.c:3098` 段，声明 `meta.h:1654`；R9 反向指针是权威），05 的 `ea_file_query`（`assembly.c:866`）只做形态适配（比 40 多两个出参），`g_api.file_query` 见 `assembly.c:2567`。判据：`40-元数据引擎/test/test_main.c:14626` 的 `test_r9_file_query_by_id`（N=8 + 两条负例 + 删后重建同名）。**产品路径消费者 0**：驱动 `iget` 仍走 `file_get_attr`（按句柄槽），没接按 `file_id` 取属性 ⇒ 别当「驱动已用上」；这一事实在 `verify/api-consumer-baseline.txt` 的同名 a 行 |
| `file_unlock` | 函数表成员 | 40-元数据引擎 | （file_unlock） | 已具备（驱动未接 IRP） | **2026-12-14 23:58（`c4f279a`）从桩变真实现**：40 的 `stfs_meta_file_unlock`（`lock.c:248`）；05 `assembly.c:2655` 直接别名，派发表 `assembly.c:3014` STUB→WIRED。unlock 是**精确范围**匹配（契约 `STFS_CAP_CIFS_SEMANTICS` 的字面 = Windows `UnlockFile` 口径），无该范围 ⇒ `STFS_ERR_NOT_FOUND`(-40)（契约未给 `NOT_LOCKED` 码，缺口已登记在 `lock.c` 头注释）。**产品路径消费者 0**：驱动无 `IRP_MJ_LOCK_CONTROL`（同上）。**不写裸「已具备」同 `file_lock`**：②b 取证在 05 的测试段，40 侧无锁用例 ⇒ 具名缺口 A 类。**#15 止血已过期** |
| `place_hint` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `quota_get` | 函数表成员 | 40-元数据引擎 | （quota_get） | 已具备 | **2026-12-15（`8b70909`）从桩变真实现**（W3-7）：40 的 `quota.c` 是唯一实现（`stfs_meta_quota_get`，`40-元数据引擎/quota.c:177`；上限表在卷上下文，用量按主体表 `obj_clusters` 现场派生，不落盘、不动格式）。05 `assembly.c:2636` 直接别名；派发表 `assembly.c:3050` STUB→WIRED。判据：`40-元数据引擎/test/test_main.c` 的 `test_quota_get_set`（空表/派生用量/软限制不拦/硬限制 -71/不动用量）+ `05-API装配层/test/test_assembly.c` 的配额段。**产品路径消费者 0**：驱动侧无 `FSCTL_QUERY_QUOTA` 分支（`windows-driver/` 0 命中）⇒ 状态写 `已具备` 但**驱动 0** 写在这里，别当「Windows 配额已可用」 |
| `quota_set` | 函数表成员 | 40-元数据引擎 | （quota_set） | 已具备 | **2026-12-15（`8b70909`）从桩变真实现**：`stfs_meta_quota_set`（`quota.c:218`）；05 `assembly.c:2637` 直接别名，派发表 `assembly.c:3051` STUB→WIRED。只存上限（`limit_*`/`flags`），**不落盘**（持久化要动格式 ⇒ 未做，见 `quota.c` 头注释缺口②/④）；`flags` 只认 bit0（硬限制），未知位拒。判据：`test_main.c` 的 `test_quota_get_set` + 05 的配额段。**产品路径消费者 0**（同上，驱动无 `FSCTL_SET_QUOTA`） |
| `recv_stream` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `send_begin` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `send_end` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `send_read` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `stream_enum` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `stream_remove` | 函数表成员 | 40-元数据引擎 | （待实现） | 未具备 | **B 类（真缺）**：40 侧无实现入口（本批只登记、不假装有）⇒ 裁定 1 之后做  · **#15 止血**：表内已装如实 `STFS_ERR_NOT_SUPPORTED` 的桩（不再是 `NULL`；**状态不变**） |
| `STFS_OP_ALLOC_WALK` | 操作码 | 05-API装配层 | （alloc_walk） | 已具备 | 操作码不是新能力：随成员 `alloc_walk` 一并落地（同一实现面 `ea_alloc_walk`，**不单独排期**） |
| `STFS_OP_DISCARD` | 操作码 | 20-兼容层与安全路径 | （待接线） | 未装配 | 操作码不是新能力：随成员 `discard` 装配（**不单独排期**） |
| `STFS_OP_FILE_EXTENT_QUERY` | 操作码 | 40-元数据引擎 | （extent_query） | 已具备 | 操作码不是新能力：随成员 `extent_query` 一并落地（同一实现面，**不单独排期**） |
| `STFS_OP_FILE_LOCK` | 操作码 | 40-元数据引擎 | （file_lock） | 已具备（派发表 WIRED） | **2026-12-15 同步（`c4f279a`）**：派发表 `assembly.c:3013` 由 STUB 改 `EA_OP_WIRED`（落点 `stfs_meta_file_lock`，O3_DIRECT）。**驱动 0 消费者**（无 `IRP_MJ_LOCK_CONTROL`）—— 与成员行同一事实的两个观测点 |
| `STFS_OP_FILE_STREAM_ENUM` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `stream_enum` 装配（**不单独排期**） |
| `STFS_OP_FILE_STREAM_REMOVE` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `stream_remove` 装配（**不单独排期**） |
| `STFS_OP_FILE_UNLOCK` | 操作码 | 40-元数据引擎 | （file_unlock） | 已具备（派发表 WIRED） | **2026-12-15 同步（`c4f279a`）**：派发表 `assembly.c:3014` `EA_OP_WIRED`（落点 `stfs_meta_file_unlock`）。**驱动 0 消费者** |
| `STFS_OP_PLACE_HINT` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `place_hint` 装配（**不单独排期**） |
| `STFS_OP_QUOTA_GET` | 操作码 | 40-元数据引擎 | （quota_get） | 已具备 | **2026-12-15（`8b70909`）**：派发表 `assembly.c:3050` `EA_OP_WIRED`（落点 `stfs_meta_quota_get`，O3_DIRECT）；派发体是 `ea_op_wired`（信封语义归 O3）。**驱动 0 消费者** |
| `STFS_OP_QUOTA_SET` | 操作码 | 40-元数据引擎 | （quota_set） | 已具备 | **2026-12-15（`8b70909`）**：派发表 `assembly.c:3051` `EA_OP_WIRED`（落点 `stfs_meta_quota_set`）。**驱动 0 消费者** |
| `STFS_OP_RECV_STREAM` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `recv_stream` 装配（**不单独排期**） |
| `STFS_OP_SEND_BEGIN` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `send_begin` 装配（**不单独排期**） |
| `STFS_OP_SEND_END` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `send_end` 装配（**不单独排期**） |
| `STFS_OP_SEND_READ` | 操作码 | 40-元数据引擎 | （待实现） | 未具备 | 操作码不是新能力：随成员 `send_read` 装配（**不单独排期**） |
| `STFS_OP_VOLUME_IDENTIFY` | 操作码 | 40-元数据引擎 | （volume_identify） | 已具备 | **2026-12-15 同步**：派发表 `assembly.c:2997` 是 `EA_OP_WIRED`（落点 `ea_volume_identify`，O3_DIRECT）—— 旧行写「未装配」是**失真**（`docs/OPCODE-OWNERSHIP-2026-12-09.md` §5.2 已裁定）。**驱动 4 处 `->volume_identify`**（`0c5db89`） |

## B. 跨包面（下 → 上）

> 每个跨包边必须分类：`API 提供`（走 `stfs.h` 的对外面）或 `就近内部面`（规则归属唯一，调用方只调用不重写）。**未分类的跨包边 ⇒ 门禁判红**（§17.3 判据③）。

| 消费者包 | 提供者包 | 分类 | 所有者/依据 |
| :--- | :--- | :--- | :--- |
| 05-API装配层 | 80-翻译层与热缓存 | 就近内部面 | 包 80 stfs_translate.h（per-volume 实例：热缓存 / 世代映射 / 数据面 ring）。05 在 volume_open 里把 80 的实例绑到调用方存储的 aux 段（紧邻主段，见 assembly.c 的 EA_MAIN_BYTES / EA_AUX_BYTES），供 subject_invalidate 转调。2026-11-12 接 subject_invalidate 时新增该边；80 的 5 个源因此进 05 sources 与内核 libsrc.manifest（批次 8） |
| 30-存储抽象层 | 20-兼容层与安全路径 | 就近内部面 | 包 20 `safepath.h` / `stfs_disk_layout.h`（L0/L1 原语唯一所有者） |
| 40-元数据引擎 | 20-兼容层与安全路径 | 就近内部面 | 包 20（L1 原语与 `stfs_safe_*` 结构） |
| 40-元数据引擎 | 30-存储抽象层 | 就近内部面 | 包 30 `stfs_storage_layout.h`（簇头 / 几何 / 位图） |
| 50-日志体系与恢复 | 20-兼容层与安全路径 | 就近内部面 | 包 20（L1 原语） |
| 50-日志体系与恢复 | 30-存储抽象层 | 就近内部面 | 包 30（几何 / 区域划分 `stfs_st_zone_plan`，`W2` 裁定归 30） |
| 50-日志体系与恢复 | 40-元数据引擎 | 就近内部面 | 包 40 `meta.h` / `stfs_meta_layout.h`（元数据对象与表） |
| 50-日志体系与恢复 | 70-文件块与分配 | 就近内部面 | 包 70 `stfs_block_alloc.h`（块分配与回收） |
| 05-API装配层 | 50-日志体系与恢复 | API 提供 | 包 50 `journal.h` 的 `stfs_journal_checkpoint_*`（`checkpoint` 面的实现归属 50；`05` 只做装配/驱动，`link_only` 照抄 50 的 `SPEC.sources`） |
| 05-API装配层 | 70-文件块与分配 | API 提供 | 包 70 `stfs_block_alloc.h`（`reclaim`/`compact`/`defrag` 的纯逻辑归 70：`stfs_reclaim_extents` / `stfs_compact_tail_gap` / `stfs_block_frag_permille`；`05` 只做装配/驱动，`link_only` 照抄 70 的 `SPEC.sources`） |
| 05-API装配层 | D0-卷与分区管理 | API 提供 | 包 D0 `d0_format.h` 的 `d0_volume_format()`（`volume_format` 面的实现归属 D0；05 表内直接别名，`link_only` 照抄 D0 的 `SPEC.sources`） |
| 90-程序文件夹优化 | 70-文件块与分配 | 就近内部面 | 包 70（跨包方向 `90 → 70`；`COORDINATION.md` §7 #106 已裁定） |
| 80-翻译层与热缓存 | 50-日志体系与恢复 | 就近内部面 | 包 50 `stfs_journal_layout.h`（父日志条目布局唯一所有者：`child_cluster`(+0) 与类型标记 `type`(+11) 同簇，`AC-80.12` 判据来源）。80 只 `#include` 公开头、**不复制布局数字、不链接 50 实现**（单一真源）。**登记来由**：W3 接线（2026-10-06）引入时漏登记，闸门判据③判红，由 Lead 按就近原则补登记。 |
| 80-翻译层与热缓存 | 20-兼容层与安全路径 | 就近内部面 | 包 20（L0/L1 原语与盘上布局头 `stfs_disk_layout.h`：固定宽度/对齐口径） |
| 80-翻译层与热缓存 | 30-存储抽象层 | 就近内部面 | 包 30 `stfs_storage_layout.h`（簇头与几何：簇载荷字节数是「同簇容量」推导的输入，三档 4/16/64 KiB 复算据此） |
| 90-程序文件夹优化 | 50-日志体系与恢复 | 就近内部面 | 包 50 `stfs_journal_layout.h`（父日志条目 `type` 三值域 + 起始簇/簇数：`AC-90.1~.5` 落盘侧与 `AC-90.12` 长期稳定区落盘均按 50 布局；只 `#include`、不复制、不链接实现） |
| 90-程序文件夹优化 | 20-兼容层与安全路径 | 就近内部面 | 包 20（L1 原语与盘上布局口径；落盘读回需同一份固定宽度） |
| 90-程序文件夹优化 | 30-存储抽象层 | 就近内部面 | 包 30（几何 / 扇区与簇单位：稳定区簇数与字节换算） |
| A0-Windows集成层 | 05-API装配层 | API 提供 | 包 05 的装配面是 `stfs.h` 对外面的**唯一装配者**；A0 只经装配面取表（`stfs_query_interface` / `stfs_library_info`）并按闭包链接，不重写任何实现。**登记来由**：该边由 `c40eb0f`（T14 `C-44`）引入时**漏登记**，铁则 §17 判据③ 自那时起判红；2026-10-01 由 Lead 按**就近原则**补登记（依据 `A0-Windows集成层/build.py:69-71` 照抄包 05 的 `SPEC`）|
| B0-EFI只读驱动 | 20-兼容层与安全路径 | 就近内部面 | 包 20（L4 安全路径面 `stfs_safepath_v1_t`） |
| B0-EFI只读驱动 | 70-文件块与分配 | 就近内部面 | 包 70（`AC-B0.12` 用真 `defrag` 作器具，不进交付面） |
| D0-卷与分区管理 | 20-兼容层与安全路径 | 就近内部面 | 包 20（卷定位 / 引导表） |
| D0-卷与分区管理 | 30-存储抽象层 | 就近内部面 | 包 30（几何 / 扇区单位 `STFS_ST_SECTOR_BYTES`） |
| D0-卷与分区管理 | 40-元数据引擎 | 就近内部面 | 包 40（`stfs_meta_ledger_format` 格式化入口） |
| D0-卷与分区管理 | 50-日志体系与恢复 | 就近内部面 | 包 50（日志区布局与初始化：格式化**必须**按 50 的布局写日志区头，不得自建第二份；D0 的 `stale_tokens` 已把 `journal.h` / `stfs_journal_layout.h` 列为禁区，见 `AC-D0.23`） |

| 05-API装配层 | 20-兼容层与安全路径 | 就近内部面 | 包 20 的 L4 安全路径面（`stfs_sp_get_safepath_v1`）为**唯一所有者**；装配层只转发不重写（§14.2） |
| 05-API装配层 | 40-元数据引擎 | 就近内部面 | 包 40 的卷/快照/子卷实现面（`stfs_meta_volume_*` / `snapshot_*` / `subvol_*`）为**唯一所有者**；装配层只转发不重写（§14.2） |
| 05-API装配层 | 30-存储抽象层 | 就近内部面 | 为链接包 40 而间接链入 `30/storage*.c` —— 簇头/几何/位图仍**只有包 30 一份实现**（§14.2） |

## C. 缺口棘轮

基线见 `verify/api-coverage-baseline.txt`；缺口数只减不增（§17.3 判据④）。
