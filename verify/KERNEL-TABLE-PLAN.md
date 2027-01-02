# stfs_kernel_v1_t 生产者 · 执行清单（verify 线，2026-11-12 01:0x）

> 用途：`05-API装配层/assembly.c` 加 `ea_kernel_table()` 的**逐成员清单**。
> 纪律（Lead 2026-11-12）：**每个成员的签名必须现读包根头**，不许凭印象；逐字一致 ⇒ 直接别名；
> 不一致 ⇒ `static` 薄适配器 + 注释写清差什么。
> 本文件只登记**契约侧事实**（`fs-api-design/stfs.h` §13b，时刻 2026-11-12 01:0x）；
> 右列"实现符号候选"**尚未逐个核对签名**，标记为 ⬜ 的必须现读包根头再填。

## 契约侧（26 个成员，sizeof == 224，`STFS_STATIC_ASSERT` 在 §13b 末尾）

| # | 成员 | 契约签名（逐字） | 实现符号候选 | 核对状态 |
| :-: | :--- | :--- | :--- | :-: |
| — | `struct_size` / `abi_major` / `abi_minor` / `reserved0` | 适配器自己填（`sizeof(stfs_kernel_v1_t)` / `STFS_ABI_*`） | — | ✅ 定 |
| 1 | `slots_attach` | `void *(*)(void *ctx, void *slots, uint32_t capacity)` | `stfs_meta_slots_attach`（`40-元数据引擎/meta.h`） | ⚠️ **返回类型疑不一致**（Lead 报 meta.h 侧返回 `void`）⇒ 先核实再二选一：写适配器（返回 NULL 并注明"返回值无意义"）或报告 Lead 改表 |
| 2 | `slot_of` | `void *(*)(stfs_handle_t handle, stfs_handle_t volume)` | 待读 40 头 | ⬜ |
| 3 | `slot_alloc` | `void *(*)(stfs_handle_t volume, uint32_t kind, const stfs_subject_t *subject, stfs_cluster_t cluster)` | 待读 40 头 | ⬜ |
| 4 | `slot_free` | `void (*)(void *slot)` | 待读 40 头 | ⬜ |
| 5 | `name_fold_eq` | `uint32_t (*)(const char *a, const char *b)` | 待读 40 头（名字折叠唯一实现点） | ⬜ |
| 6 | `cluster_is_bad` | `stfs_status_t (*)(stfs_handle_t handle, stfs_cluster_t cluster, uint32_t *out_bad)` | `30-存储抽象层/storage.h` 的 `st_cluster_is_bad` | ⬜ |
| 7-17 | `blk_alloc_ctx_bytes` / `_init` / `_note_extent` / `_seal` / `_reserve` / `_release` / `_states` / `_space` / `_diag` / `_hold` / `_unhold`（11 个） | 见 §13b：返回 `stfs_kernel_blk_status_t`（18 值，**不做映射**）；`ctx` 不透明 `void*` | `70-文件块与分配/stfs_block_alloc.h` 的 `stfs_blk_alloc_*`（11 个） | ⬜ **逐个核**：返回类型是 `stfs_blk_status_t`，内核侧是 `stfs_kernel_blk_status_t` ⇒ 需要判"是否同一枚举的不同拼写"（`stfs_kernel_types.h` 抄写自各包根头，很可能 typedef 等价 ⇒ 可直接别名；但**必须读**） |
| 18 | `geometry_default` | `stfs_status_t (*)(uint64_t partition_sectors, uint32_t cluster_size, stfs_kernel_st_geometry_t *out)` | `30/storage.h` 的 `stfs_st_geometry_default` | ⬜ |
| 19 | `path_resolve` | `stfs_status_t (*)(stfs_handle_t volume, stfs_handle_t base, const char *path, stfs_kernel_path_resolve_result_t *out)` | `40/meta.h` 的路径解析入口 | ⬜ |
| 20 | `journal_head_init` | `stfs_status_t (*)(uint8_t *head, uint32_t head_bytes, const stfs_kernel_journal_head_init_options_t *init)` | `50/journal.h` | ⬜ |
| 21 | `journal_ctx_bytes` | `uint32_t (*)(uint32_t cluster_size)` | `50/journal.h` | ⬜ |
| 22 | `journal_open_ex` | `stfs_status_t (*)(void *jctx_mem, uint32_t jctx_bytes, const stfs_kernel_journal_open_options_t *opts, stfs_cluster_t *out_root_cluster, uint32_t *out_payload_bytes)` | `50/journal.h` | ⬜ |
| 23 | `journal_close_ex` | `void (*)(void *jctx_mem)` | `50/journal.h` | ⬜ |
| 24 | `journal_head_write_ex` | `stfs_status_t (*)(void *jctx_mem, stfs_cluster_t log_cluster, const uint8_t *head, uint32_t head_bytes)` | `50/journal.h` | ⬜ |
| 25 | `journal_head_read_ex` | `stfs_status_t (*)(void *jctx_mem, stfs_cluster_t log_cluster, uint8_t *head_out, uint32_t head_bytes, stfs_kernel_journal_head_prefix_t *out_prefix)` | `50/journal.h` | ⬜ |
| 26 | `journal_attach_storage_ex` | `stfs_status_t (*)(void *jctx_mem, uint32_t jctx_bytes, const stfs_kernel_st_config_t *st_cfg)` | **唯一需要真展开的**：`50` 的实现吃 `const stfs_st_context_t *` ⇒ 写 `static` 适配器 | ⬜ 见下 |

## 两个已知的"非直连"点（写代码前先解决）

1. **#1 `slots_attach`**：契约返回 `void *`，`40` 的实现（Lead 报）返回 `void`。
   ⇒ 二选一：① 写适配器（返回 NULL + 注释"返回值无意义"）；② 报 Lead 改表（改表要抬 MINOR，Lead 决定）。
2. **#26 `journal_attach_storage_ex`**：按 Lead 给的方案写 —— 校验 `cfg->struct_size`、
   栈上组 `stfs_st_context_t`、逐字段按 `05-API装配层/test/test_kernel_types.c` 的
   `stfs_kernel_config_map_compat()` 抄（**唯一权威**）、三个 `struct_size` 自己填、
   `host.smart_read` **显式 cast**（唯一安全性来源 = `SAME_SIZE`/`SAME_OFF`/`SAME_FIELD_SIZE` 断言，
   注释必须写清），其余形参是整数 + 公开类型 ⇒ 直接赋值。

## 执行顺序（一次只动一个变量）

1. 别名批：把 ✅/等价签名的成员先接上（`g_api.kernel = ea_kernel_table` 同时落地，否则表还是 NULL）；
2. 适配器批：`slots_attach`（若走适配器）+ 任何签名不一致的成员；
3. `journal_attach_storage_ex`（唯一真展开）；
4. 判据：`test_assembly.c` 加 `kernel(&tbl)` 返回 OK + `struct_size` 相符 + **26 个成员逐个非 NULL**，
   负对照：把任一成员改回 NULL ⇒ 必红（真跑一次）；
5. `05-API装配层/verify/api-coverage.md` 内核子表逐条"未装配 → 已装配" + `文件:行号`。

## 现状（诚实）

## 执行结果（2026-11-12 收口，与上面"现状（诚实）"那节对照）

| 项 | 结果 |
| :--- | :--- |
| 26 个成员 | ✅ **全部接线**（5 条真别名 + 21 条薄适配器），`g_api.kernel = ea_kernel_table` |
| `slots_attach` | ✅ 走适配器（**API v1.20.0 已把契约返回值改成 `void`**，不再需要"返回 NULL + 注明无意义"） |
| `journal_attach_storage_ex` | ✅ 唯一真展开（`struct_size` 严格校验 + 清零 + 逐字段按 `stfs_kernel_config_map_compat()` + 三个 `struct_size` 自填 + `host.smart_read` 显式 cast） |
| 判据 | ✅ `test/test_assembly.c` E6 块：`kernel(&tbl)` 返回 OK + `struct_size == 232` + **27 个成员逐个非 NULL** + 5 条同一性 + 6 组行为取证 |
| 负对照 | ✅ 真跑 3 条，各自一行 `FAIL` 且 `RUN_EXIT=1`（置 NULL 成员 / 置 NULL 适配器 / 回退 minor 规则） |
| 逐成员表 | `05-API装配层/verify/kernel-coverage.md`（27 行：契约形态 / 实现符号 / 形态 / 差在哪） |

### v1.21.0 追加第 27 个成员 `smart_poll`

`stfs_status_t (*smart_poll)(stfs_handle_t handle, stfs_device_health_t *out);`
`sizeof(stfs_kernel_v1_t)` **224 → 232**（`stfs.h` §13b 的静态断言已同步）。

- **没有 policy 参数**：驱动永远传 NULL，而 30 的 `stfs_st_smart_policy_t` 不能进 ABI
  ⇒ 适配器里给 30 的 `stfs_st_smart_poll(handle, NULL, out)` 传 NULL，**零 cast**。
- 行为取证**只能用坏句柄**：无 S.M.A.R.T. 的宿主返回 **OK + `smart_available == 0`**
  ⇒ 用"没有传感器"取证等于**恒绿**（"用能力不存在的场景去验能力存在的路径"）。

### 一条方法论（本轮踩到的）

**判据必须能被"注入后仍绿"证明有牙**。本轮两次差点写出无牙判据：
① 行为取证段先调用再断言 ⇒ 成员置 NULL 时**崩在 printf 之前**（exit 139），失败原因读不出来
⇒ 改成**先断言、后调用**（每段 `if (member != NULL)` 包住）；
② 只断言 `bytes_flushed == shards_written * 1024` 而不先钉 `shards_written > 0` ⇒ "恒 0"也能过
⇒ 先把**非平凡性**钉住。


## 当时（本轮之前）的现状（保留为历史）

**本轮没有改 ~05-API装配层/assembly.c~** —— 26 个成员的签名核对需要逐个读包根头，
在剩余预算内无法既核对完又保证编译通过；**留半成品会让 drv-win 拿到一张半空的表，比 NULL 更坏**。
本文件把契约侧事实钉死（成员名 + 逐字签名 + 已知两处非直连），下一轮按表执行即可。
