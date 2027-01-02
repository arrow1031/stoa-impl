# 内核子表 `stfs_kernel_v1_t` · 逐成员装配登记（包 05 · 切片 E6）

> **用途**：铁则 §17 的「上边有的下边就得对得上」在内核子表上的落点。
> 主表 `verify/api-coverage.md` 只登记**对外面**（`kernel` 这一行）；子表 27 个成员逐条登记在这里，
> 因为它们不是 `stfs.h` 的对外面，而是 `kernel()` 的**返回值内容**。
> **时刻**：2026-11-12（API **v1.21.0**；`slots_attach` 返回类型已由 `void *` 改为 `void`；
> 同日追加第 27 个成员 `smart_poll`，表 224 → 232 字节）。
>
> 判据（全部在 `05-API装配层/test/test_assembly.c` 的 E6 块里，真跑）：
> ① `kernel(&tbl)` 返回 `STFS_OK`；② `tbl.struct_size == sizeof(stfs_kernel_v1_t) == 224`；
> ③ **27 个成员逐个非 NULL**；④ 5 条真别名断言**同一性**；⑤ 5 组**行为**取证（坏入参打到包根实现必须返回该实现自己的码）。
> 负对照（真跑过）：把任一成员置 NULL ⇒ 一行 `FAIL` + `RUN_EXIT=1`。

## 形态说明

| 形态 | 含义 | 判据 |
| :--- | :--- | :--- |
| **别名** | 契约签名与包根实现**逐字一致** ⇒ 表里直接放实现符号，零适配、零重写 | 测试断言 `tbl.X == 实现符号`（同一性） |
| **适配器** | 只差「不透明指针 / 抄写结构 / 状态枚举拼写」之一 ⇒ `static` 薄包装，**不换语义** | 测试断言非 NULL + 行为取证（适配层函数不能用同一性断言） |
| **真展开** | 唯一一处需要把 A 结构**逐字段**展开成 B 结构 | 逐字段映射的唯一权威 = `test/test_kernel_types.c::stfs_kernel_config_map_compat()` |

> ⚠️ 适配器里的结构指针转换**不是**"看起来像"：每一处都对应 `test/test_kernel_types.c` 的
> `SAME_SIZE` / `SAME_OFF` / `SAME_FIELD_SIZE` 断言。**断言红 ⇒ 转换就是 UB**。

## 27 个成员

| # | 成员 | 契约形态 | 实现符号 | 形态 | 差在哪 / 依据 |
| :-: | :--- | :--- | :--- | :-: | :--- |
| 1 | `slots_attach` | `void (void *ctx, void *slots, uint32_t cap)` | `stfs_meta_slots_attach`（40 `meta.h`） | 适配器 | 槽在契约侧是**不透明 void \***，40 用 `stfs_meta_handle_slot_t *` ⇒ 只转指针。返回类型曾差（契约 `void *` vs 40 的 `void`），**API v1.20.0 已把契约侧改成 `void`**（"永远非 NULL"的返回值会让人写出恒真判断，且没有任何编译期判据会红） |
| 2 | `slot_of` | `void *(stfs_handle_t, stfs_handle_t)` | `stfs_meta_slot_of` | 适配器 | 返回值具体类型 → `void *` |
| 3 | `slot_alloc` | `void *(stfs_handle_t vol, uint32_t kind, const stfs_subject_t *, stfs_cluster_t)` | `stfs_meta_slot_alloc` | 适配器 | 同上；`stfs_subject_t` 是**公开类型**，不泄漏 40 的槽结构 |
| 4 | `slot_free` | `void (void *slot)` | `stfs_meta_slot_free` | 适配器 | 入参 `void *` → `stfs_meta_handle_slot_t *` |
| 5 | `name_fold_eq` | `uint32_t (const char *, const char *)` | `stfs_meta_name_fold_eq` | **别名** | 逐字一致。驱动用它做保留名/同名判定 ⇒ 自己实现一遍就是**第二套折叠规则**（NFKC/WTF-8 细节会漂） |
| 6 | `cluster_is_bad` | `stfs_status_t (stfs_handle_t, stfs_cluster_t, uint32_t *out_bad)` | `stfs_st_cluster_is_bad`（30 `storage.h`） | **别名** | 逐字一致。返回 1 只表示「**已知**坏」；0 **不等于**「这一簇是好的」（位图未启用/未扫完时"没有已知坏道"≠"不知道有没有坏道"） |
| 7 | `blk_alloc_ctx_bytes` | `uint64_t (const stfs_kernel_blk_alloc_options_t *)` | `stfs_blk_alloc_ctx_bytes`（70） | 适配器 | 选项结构布局镜像 ⇒ 转指针 |
| 8 | `blk_alloc_init` | `stfs_kernel_blk_status_t (void *ctx, const ..._options_t *)` | `stfs_blk_alloc_init` | 适配器 | `ctx` 不透明（70 的 `stfs_blk_alloc_ctx_t` 是**不完整类型**：转换合法且不可能被解引用）+ 状态枚举**值转换** |
| 9 | `blk_alloc_note_extent` | 同型 | `stfs_blk_alloc_note_extent` | 适配器 | 同上 |
| 10 | `blk_alloc_seal` | 同型 | `stfs_blk_alloc_seal` | 适配器 | 同上 |
| 11 | `blk_alloc_reserve` | 同型（含 `out_first_cluster`） | `stfs_blk_alloc_reserve` | 适配器 | 同上 |
| 12 | `blk_alloc_release` | 同型 | `stfs_blk_alloc_release` | 适配器 | 同上 |
| 13 | `blk_alloc_states` | 同型（出参 `stfs_kernel_cluster_state_t *`） | `stfs_blk_alloc_states` | 适配器 | 出参枚举布局镜像（`SAME_SIZE`）⇒ 转指针 |
| 14 | `blk_alloc_space` | 同型 | `stfs_blk_alloc_space` | 适配器 | 同上 |
| 15 | `blk_alloc_diag` | 同型（出参 `stfs_kernel_blk_alloc_diag_t *`） | `stfs_blk_alloc_diag` | 适配器 | 诊断结构布局镜像（`SAME_SIZE` + 逐字段 `SAME_OFF`） |
| 16 | `blk_alloc_hold` | 同型（含 `purpose`） | `stfs_blk_alloc_hold` | 适配器 | 同上 |
| 17 | `blk_alloc_unhold` | 同型 | `stfs_blk_alloc_unhold` | 适配器 | 同上 |
| 18 | `geometry_default` | `stfs_status_t (uint64_t, uint32_t, stfs_kernel_st_geometry_t *)` | `stfs_st_geometry_default`（30） | 适配器 | 出参结构布局镜像 ⇒ **把调用方指针直接交给实现侧写**（不中转、不拷贝；拷贝会掩盖"写越界"） |
| 19 | `path_resolve` | `stfs_status_t (stfs_handle_t, stfs_handle_t, const char *, stfs_kernel_path_resolve_result_t *)` | `stfs_meta_path_resolve`（40） | 适配器 | 同上。驱动**别自己分段**：分段规则（大小写折叠 / WTF-8 / 保留名）只有一份实现点 |
| 20 | `journal_head_init` | `stfs_status_t (uint8_t *, uint32_t, const stfs_kernel_journal_head_init_options_t *)` | `stfs_journal_head_init`（50） | 适配器 | 选项结构布局镜像 ⇒ 转指针。**全新卷首挂**那条路径就是它（不需要上下文） |
| 21 | `journal_ctx_bytes` | `uint32_t (uint32_t cluster_size)` | `stfs_journal_ctx_bytes` | **别名** | 逐字一致。返回 0 **不是**"够用"，是"这个簇大小没法算" |
| 22 | `journal_open_ex` | `stfs_status_t (void *, uint32_t, const stfs_kernel_journal_open_options_t *, stfs_cluster_t *, uint32_t *)` | `stfs_journal_open_ex` | 适配器 | 选项结构布局镜像 ⇒ 转指针 |
| 23 | `journal_close_ex` | `void (void *)` | `stfs_journal_close_ex` | **别名** | 逐字一致 |
| 24 | `journal_head_write_ex` | `stfs_status_t (void *, stfs_cluster_t, const uint8_t *, uint32_t)` | `stfs_journal_head_write_ex` | **别名** | 逐字一致 |
| 25 | `journal_head_read_ex` | `stfs_status_t (void *, stfs_cluster_t, uint8_t *, uint32_t, stfs_kernel_journal_head_prefix_t *)` | `stfs_journal_head_read_ex` | 适配器 | 出参前缀结构布局镜像（`SAME_SIZE` + 逐字段 `SAME_OFF`） |
| 26 | `journal_attach_storage_ex` | `stfs_status_t (void *, uint32_t, const stfs_kernel_st_config_t *)` | `stfs_journal_attach_storage_ex` | **真展开** | 契约吃「**可配子集**」`stfs_kernel_st_config_t`，50 吃完整 `stfs_st_context_t`（含 open 填充的运行时不变量）⇒ 本层展开：清零 + 逐字段按映射权威抄 + 三个 `struct_size` 自填 + `host.smart_read` **显式 cast**（唯一安全性来源 = `SAME_SIZE`/`SAME_OFF`/`SAME_FIELD_SIZE`） |
| 27 | `smart_poll` | `stfs_status_t (stfs_handle_t, stfs_device_health_t *)` | `stfs_st_smart_poll`（30） | 适配器 | **契约只有两参、没有 policy**（驱动永远传 NULL，而 30 的 `stfs_st_smart_policy_t` 不能进 ABI）⇒ 中间那参传 **NULL**；**零 cast**（`handle` 两边都是 `stfs_handle_t`，`out` 两边都是 **API 自己的** `stfs_device_health_t`）。语义：**无 S.M.A.R.T. 的宿主返回 OK 且 `smart_available == 0`**（"没有传感器"不是错误），故行为取证只能用**无效句柄**（⇒ `INVALID_HANDLE`） |

**计数**：5 条别名（#5 #6 #21 #23 #24）+ 22 条适配器（含 #26 真展开、#27 薄适配器）= **27**。

## 为什么 `host.smart_read` 必须 cast（而不是赋值）

`stfs_kernel_st_smart_attr_t` 与 `stfs_st_smart_attr_t` 是**两个不同的 struct 类型**，
C 里「指向不同 struct 的指针」**永不兼容**（哪怕逐字节同布局）⇒ 赋值判据在这里**恒红**、用不上。
故兼容性只剩「布局同一」一条，由 `test/test_kernel_types.c` 的三条断言钉死；
该文件里那段注释（"smart_read 不能用赋值判据"）说的是同一个结论，两处必须一起读。

`barrier` / `event_notify` 不用 cast：形参全是整数 + `stfs_subject_t`（公开面）⇒ 两侧**赋值兼容**，
由 `kt_barrier` / `kt_notify` 的赋值断言钉死。

## 未做的事（诚实边界）

- 表由**调用方给存储**（`ea_kernel_table(out)`），本层**不持有**任何内核子表全局 —— 与 `stfs_sp_get_safepath_v1()` 同源纪律。
- 27 个成员里**不含**窗口面（`window_begin/commit/status` 仍需 40 侧持有 per-volume 日志上下文，见主表 A 段）；
  §4.2 的清单收齐后新增成员须**先改清单再改代码**。
- 05 层**没有挂载夹具** ⇒ 需要真卷的行为取证（如"对文件槽调 `dir_close` ⇒ `INVALID_HANDLE`"）在 40 的 `test/` 里，本层不冒充。