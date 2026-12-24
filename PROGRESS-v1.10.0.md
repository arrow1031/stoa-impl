# 进度文件 · v1.10.0（全量收口）

> **规矩（人类 2026-11-11）**：**每有进展就落本文件，不接受任何新的历史损失。**
> 每次改动前后各写一次；状态只允许 `⬜ 未开始 / 🔄 进行中 / ✅ 完成 / ⛔ 阻塞 / ❌ 作废`。
> 每条必须带：**证据（命令 + 结果原文摘要）**、**归属**、**判据（改坏了怎么红）**。
> 更新本文件不需要等任何人批准；**不更新 = 未完成**。
>
> **写法要求（人类原话）**：每一步的记录都要写成「**不明白的读完也能清晰明白地继续做下去，且遵循设计和交底的基本铁则**」。
> 固定四段：**为什么做 / 怎么做的 / 怎么证明它对了 / 下一步给谁**。缺一段算没写。
>
> **协作目录（仓库外，持久）**：`F:/Workspace/STFS-COORD/`（协议 / 铁则 / 任务板 / 各块交接记录 / 当前状态）。
> 本文件管"批次进度"，协作目录管"跨人交接"；两边都要写，但**不要互相复制**。
>
> **总体目标**：`goal-5a0b2d97` —— StFS 全量收口（v1.10+）。

## 0. 口径

- 全量整库；**唯一排除 = SSD 混合加速（NAND/SLC 缓存）**。
- 契约只增不减；函数表成员**只能追加在表尾**。
- 引用一律**符号名 + 时刻**，不写裸行号（一夜漂过 +196）。

## 1. 批次表

| 批次 | 内容 | 状态 | 提交 | 证据 |
| :--- | :--- | :--- | :--- | :--- |
| **B1** | API 小件尾追加：`STFS_CLUSTER_NONE` / `flush_ex` / `dir_remove_subject` / `aux_ctx_storage` / `aggregates_valid` / `temperature_celsius` | ✅ | `d8662a0` | 见 §2 |
| **B2a** | 卷识别 / `dir_close` / `file_query`（API-only，已交付） | ✅ | `e320d59` | 见 §3 |
| **B2b** | `stfs_kernel_v1_t`（journal 桥 7 + slot 面 4 + blk_alloc 面 14 + 存储面 3 + meta 助手 2）+ 句柄槽 attach/detach | ✅ | `6d97d81` | 见 §8：**39 成员 / 328 B / ABI 1.25.0** |
| **B3** | 05 装配层：`ea_alloc_walk` / `ea_discard` / kernel 表装配 / INV-6 闸门 / B10 脚印通道 | ✅ | `593db38` `837eb53` `afa468a` | 见 §8：kernel 表生产者 39/39、脚印回读端、渗透桥 |
| **B4** | 驱动收口最后四类（journal/slot/blk_alloc/alloc_walk_paged）+ 各块端到端 | ✅ | `e0208be` `7c03adb` | 见 §8：journal 经内核表 + 几何登记接上两条挂载路 |
| **B5** | 门禁：42 条「公开但没接上」+ 180 条 C 档理由逐条处置；统一分组提交 | ✅ | `c23e9cb`→`c332f53` `ca77948` | 见 §8：**C 内部面债务 151 → 0**；零包内头机械判据 |

## 2. B1 明细（✅ 全部完成）

| # | 项 | 状态 | 证据 |
| :-: | :--- | :--- | :--- |
| 1 | `STFS_CLUSTER_NONE = UINT64_MAX`（簇 0 合法） | ✅ | 70 侧已落地（`G70-11 PASS`）；契约同源 |
| 2 | `flush_ex` + `stfs_flush_result_t`(24) | ✅ | R15；驱动搬后判据 = `FlushShards`/`FlushBarrier` 逐值相同 |
| 3 | `dir_remove_subject`（表尾） | ✅ | R13；判据 = 改名+同名重建不删错 |
| 4 | `volume_open_options.aux_ctx_storage/aux_ctx_size`（88→104） | ✅ | 80 的卷级实例通道；05 零可变全局状态 |
| 5 | `alloc_walk_result.aggregates_valid`（56→64） | ✅ | 40 只填得出 total/used |
| 6 | `device_health.temperature_celsius`（48→56） | ✅ | R12；30 有温度、API 取不到 |

**验证证据（原文摘要）**：
- MSVC 14.44：`cl /std:c11 /W4 /WX` 编过并运行 `verify_layout` + `verify_align` ⇒ `MSVC_OK` / `对齐与布局自洽性验证通过（C）`
- GCC 13.3（WSL）：同两条 + `g++ -std=c++17` ⇒ `GCC_ALL_OK`
- `tsc --strict`：`TSC_DONE`（零错误）
- `consistency_check.py`：**219 项全绿**
- 布局实测：`stfs_volume_open_options_t=104`、`stfs_api_v1_t=592`

## 3. B2 计划（下一步，尚未动）

1. `stfs_kernel_v1_t`：内核专用子表，**不含** `volume_format`（避免把 D0 闭包拖进 .sys）。
   - journal 桥 7 个符号（驱动实测 8 站点）
   - slot 面 4 个符号（24 站点）——驱动侧句柄槽策略
   - blk_alloc 面 14 个符号（18 站点）——含 `blk_alloc_ctx_bytes`（不给它驱动只能硬编码上下文尺寸）
2. 句柄槽 attach/detach：`volume_open_options` 尾追加 `handle_slots`/`handle_slot_cap`；
   `library_info` 尾追加 `handle_slot_bytes`（调用方算字节，不碰 40 私有类型）。
   **槽数组进 options 而不是 open 后 attach** —— 「挂载成功但打不开文件」是中间态，mount 是唯一能干净失败的地方。
3. `dir_close`（对称 `file_close`；判据含负对照：3 槽池遍历 10 个目录必须成功）。
4. 按 `file_id` 取属性（`file_open(file_id)` 现 NOT_SUPPORTED ⇒ VFS `iget/getattr` 只能填缓存值）。
5. `volume_identify` 三态（是我的 / 不是我的 / 是我的但坏）——同时解 D-39（验卷只比 4 字节 OEM）。

## 4. B2b 计划（下一步，符号清单已从驱动报告 §1.4 取，勿凭记忆）

**来源**：`handoff-2026-11-11/blocks/drv-win.md` §1.4「驱动打到库的 44 个符号」——**这是权威清单，设计前必须现读**。

| 组 | 符号 | 站点数 |
| :--- | :--- | --: |
| 70 `stfs_blk_*` | reserve / release / hold / unhold / states / space / note_extent / init / seal / diag / ctx_bytes | 14 |
| 50 `stfs_journal_*` | open / close / head_read / head_init / head_write | 5 |
| 40 句柄槽 | slots_attach / slot_alloc / slot_of / slot_free | 24 |
| 40 日志桥 | journal_bind / journal_set_commit_hook | 2 |
| 40 助手 | path_resolve / name_fold_eq | 2 |
| 30 存储面 | flush / cluster_is_bad / geometry_default | 4 |

**设计约束（已定，勿改）**：
1. `stfs_kernel_v1_t` **不含** `volume_format` —— 否则 D0 闭包被拖进 `.sys`（现在 [1c] 就在付这个代价）。
2. 表头与主表同构：`struct_size` + `abi_major` + `abi_minor` + `reserved0`；经主表新成员 `kernel()` 取（与 `safepath()` 同形）。
3. 槽数组进 `volume_open_options`（`handle_slots`/`handle_slot_cap`）+ `library_info.handle_slot_bytes` —— **不是** open 后 attach：「挂载成功但打不开文件」是中间态，mount 是唯一能干净失败的地方。
4. 每个成员的**签名必须现读包根头**（不许凭印象写）；写完用双工具链编译验证。

**判据**：驱动改走 kernel 表后，`stfs_win.c` 对这 27 个符号的直接调用 grep = 0；构建 `[1c]` 只剩 assembly.c（D0 闭包整段删）。

## 5. 变更日志（只追加，不删）

- 22:36 — 建立本文件；B1 开始。
- 22:44 — **B1 完成**，提交 `d8662a0`；双工具链 + tsc + 219 项自检全绿。
- 22:44 — 下一步 B2（大件），未动。
- 23:0x — **B2a 完成**，提交 `e320d59`（v1.11.0）：`volume_identify` + `dir_close` + `file_query`；api_v1_t 592→616；ABI 1.10→1.11。双工具链 + tsc + 219 项自检全绿。
- 23:0x — B2 拆成 B2a（已交付）/ **B2b（kernel 表，🔄）**；B2b 的符号清单与四条设计约束已写进 §4，**下一个人不必重新推导**。
### 4.1 B2b 设计裁定（2026-11-11 23:3x，依据 drv-win 交接记录 §11 的 27 符号签名表）

**结论：B2b 不是「写 27 个指针」，是「搬类型」。** 分类：

| 判定 | 条数 | 处置 |
| :--- | --: | :--- |
| 可直接进表 | 3 | journal_bind / name_fold_eq / st_cluster_is_bad |
| 已以新形态进表 | 1 | st_flush ⇒ flush_ex（B1 已落，含 shards_written/device_barrier） |
| 搬一个 POD 即可 | 2 | path_resolve（缺 4×u32 结果结构）/ geometry_default（缺 geometry+segment+MAX_SEGMENTS） |
| 缺 ctx 类型 | 16 | 70 的 11 个 blk_* + 50 的 5 个 journal_* |
| 缺槽类型 | 4 | slots_attach / slot_alloc / slot_of / slot_free |
| 缺回调类型 | 1 | journal_set_commit_hook |

**三条设计裁定（采纳 drv-win 建议）**：
1. **ctx 用 void* + 各自 ctx_bytes()**，不把 stfs_blk_alloc_ctx_t / stfs_journal_context_t / stfs_meta_context_t 搬进 stfs.h。
   理由：stfs_meta_context_t 含 stage_memory / obj_scratch 等**驱动提供的缓冲**，搬结构 = 把 40 层内存布局变成 ABI。
2. ~~状态码在表侧统一映射（BLK_OK→OK、NO_FREE→NO_SPACE、NOT_HELD→INVALID_ARG…）~~
   **❌ 作废（2026-11-11 23:1x，drv-win 当场更正）**。原建议会把 `NOT_HELD` 这条**信号**映射成 `INVALID_ARG`：
   `WinAllocFree` 里 `release` 返回 `NOT_HELD` **不是错误**，而是「走授权通道 hold→unhold」的**分支入口**；
   映射后该分支永远进不去 ⇒ 重建登记的区间再也无法归还，**而且失败得「很合理」（一个 INVALID_ARG 而已），没有任何判据会红**。
   **改为**：`stfs_kernel_v1_t` **原样暴露 `stfs_blk_status_t`**（18 值，12 个在 `stfs_status_t` 无对应），
   该枚举放进 kernel 表**自己的头**、**不进 `stfs.h`**；只在**驱动自己的回调出口**翻成 `stfs_status_t`
   （`WinAllocClusters`/`WinAllocFree`/`WinAllocQueryStates`/`WinAllocSpaceUsed` 本来就要返回它给 30 层）。
   ⇒ **表内无损、表外统一**。
   **负对照**：① 把 `WinAllocFree` 的 `NOT_HELD` 分支改成「一律失败」⇒「重建后释放已登记区间」用例应从绿变红；
   ② `grep -c STFS_BLK_ windows-driver/stfs_win.c` 迁移前后**逐值相同（18 处）**——变少说明有分支被映射吃掉了。
3. **槽用 void* + 尺寸**，不把 128 B 的 stfs_meta_handle_slot_t（分配策略结构）变成 ABI。

**三个易踩细节**：
- const 不能丢（states/space/diag/ctx_bytes 的 ctx/opt 是 const 指针，写成非 const 直接编不过）；
- stfs_meta_context_t **不是公开类型**（stfs.h 里只有注释提到，别被 grep 骗）；
- device_barrier 30 侧 u32、API 侧 u64，语义同为 0/1 ⇒ 按「非 0 即 1」填，判据仍可逐值比。
### 4.2 kernel 头「哪些类型必须可见」（2026-11-11 23:4x，drv-win 逐站点核实）

判「签名能不能进表」不够，真正决定 kernel 头内容的是**驱动到底读/写了哪些字段**。三类答案不同：

| 上下文 | 站点 | 结论 |
| :--- | --: | :--- |
| 句柄槽 | 22 | **可完全不透明**：22 站点全是同一三行模式（`slot_of` → 非 NULL → `slot_free`），**零处解引用槽字段** ⇒ `void *slot` |
| 分配器 | 14 | ctx 可不透明（只经 `STFS_WIN_ALLOC_CTX(d)` 取址），但 **3 个类型必须暴露**：`stfs_blk_alloc_options_t`（驱动逐字段填 13 项）、`stfs_blk_bad_query_fn`、`stfs_blk_alloc_diag_t`（读 6 字段）、`stfs_cluster_state_t`（比较） |
| 日志 | 5 | **不能直接不透明**：驱动写 5 字段（`struct_size`/`meta`/`storage`/`scratch`/`scratch_bytes`）、读 3 字段（`state`/`root_cluster`/`payload_bytes`）⇒ 原样搬等于把 50 布局 + 30 上下文 + 40 上下文指针一起变成内核契约 |

**裁定（采纳 drv-win §14.3 的 `_ex` 形态）**：50 增五个**加性**入口
`journal_ctx_bytes(cluster_size)` / `journal_open_ex(void *jctx_mem, uint32_t bytes, opts, *out_root_cluster, *out_payload_bytes)` /
`journal_close_ex(void *jctx_mem)` / `journal_head_read_ex` / `journal_head_write_ex`。
驱动侧配套两件小事：① `jctx.state` 的用途改由驱动自持 `d->journal.opened` 承担；② `.meta`/`.storage`/`.scratch` 赋值改成 `open_ex` 入参。
⇒ 换来**内核不必看见 50/30/40 三个上下文的布局**，且 50 的 5 条能一次进表。

**kernel 头最终清单**：
- 必须可见：`stfs_blk_status_t`(18 值) / `stfs_blk_alloc_options_t` / `stfs_blk_bad_query_fn` / `stfs_blk_alloc_diag_t` / `stfs_cluster_state_t` / `stfs_journal_open_options_t` / `stfs_journal_head_prefix_t` / `stfs_journal_head_init_options_t` / `stfs_path_resolve_result_t` / `stfs_st_geometry_t`+`stfs_st_segment_t`+`STFS_STORAGE_MAX_SEGMENTS`
- 只留 `void*`：`stfs_blk_alloc_ctx_t` / `stfs_journal_context_t`（需 `_ex`）/ `stfs_meta_handle_slot_t` / `stfs_meta_context_t`（受 R1 制约）
## 5. T20（内核态真编译）状态 · 2026-11-11 23:5x

- **预检已做**：WSL 有与运行内核同版头（`/usr/src/linux-headers-6.18.58.1-microsoft-standard-WSL2`），
  且 `/lib/modules/$(uname -r)/build` 存在；`safepath.h` 在 `-ffreestanding -D__KERNEL__` 下 `-fsyntax-only` **零错误**。
  ⇒ drv-linux 的预判（hosted 会撞 `<string.h>`）方向正确，`-ffreestanding` 是可行对策。
- **T20 本体未完成**：两段式脚本已写好并放在 `F:/Workspace/t20.sh`（A 段故意注释 `-ffreestanding` 预期红，B 段恢复），
  但我这次执行**撞了工具的 120 s 截止**（kbuild 比预期慢），没有拿到 `A_EXIT`/`B_EXIT`。
- **接手方式**：`wsl -e bash /mnt/f/Workspace/t20.sh`，给足 8–10 分钟；贴回 `A_EXIT`、A 末 10 行（确认真红在 string.h）、`B_EXIT`、B 末 20 行、有无 `.ko`。
- **不许把「预检绿」当「T20 绿」**：预检只是语法检查，kbuild 还要过内核自己的 `-Werror` 与内建差异。
### 4.3 B2b 进度（2026-11-12 00:0x）

| 组 | 成员 | 状态 | 提交 |
| :--- | :--- | :--- | :--- |
| 表壳 + `kernel()` | `stfs_kernel_v1_t` 表头 | ✅ | `48644c4` (v1.13.0) |
| 句柄槽 4 | `slots_attach`/`slot_of`/`slot_alloc`/`slot_free`（全 `void*`） | ✅ | `v1.14.0` |
| meta 助手 1/2 | `name_fold_eq` | ✅ | 同上 |
| 存储面 1/3 | `cluster_is_bad` | ✅ | 同上 |
| 存储面 2/3 | `geometry_default`（需 `stfs_st_geometry_t`/`stfs_st_segment_t`/`MAX_SEGMENTS`） | ⬜ | 需先落 kernel 类型头 |
| meta 助手 2/2 | `path_resolve`（需 `stfs_path_resolve_result_t`） | ⬜ | 同上 |
| 分配器 11 | `ctx_bytes`/`init`/`note_extent`/`seal`/`reserve`/`release`/`states`/`space`/`diag`/`hold`/`unhold` | ⬜ | 需 blk 类型（options/bad_query_fn/diag/cluster_state/status） |
| 日志 5 | `open_ex`/`close_ex`/`head_read_ex`/`head_write_ex`/`ctx_bytes` | ⬜ | 50 已落；需 journal 选项类型 |

**下一步（唯一阻塞）**：`stfs_kernel_types.h` —— 一个只被内核/薄层包含的伴生头，收 §4.2「必须可见」的类型。
配套判据：在 70/50 的测试里 include 两个头并静态断言 `sizeof`/`offsetof` 逐字段相同（防漂移）。
### 4.4 B2b 第二批（2026-11-12 00:2x，提交见下）

- **新增 `stfs_kernel_types.h`**：7 个类型（blk_status 18 值 / cluster_state / bad_query_fn / blk_alloc_options / blk_alloc_diag / journal_open_options / journal_head_init_options）。
  **类型名带 `stfs_kernel_` 前缀、枚举值带 `STFS_KB_`/`STFS_KCLUSTER_` 前缀** —— 不带前缀与包根头同名，
  同时包含两者立刻 `redeclaration`（实测踩过两次）。
- **防漂移**：`05-API装配层/test/test_kernel_types.c` 同时包含抄写头与包根头，逐字段 `sizeof`/`offsetof` + 逐值枚举断言。
  ⇒ **改了包根头而没改抄写头，它红**。这是「一个规则只有一个实现点」的机械保证。
- **分配器 11 个成员已进表**（`blk_alloc_*`，ctx 不透明，返回 `stfs_kernel_blk_status_t` 原值）。
- 布局：`stfs_kernel_v1_t` 64 → **152**；函数指针 92 → 103。
- 验证：MSVC + GCC 双工具链、C++17 双编、`tsc --strict`、`consistency_check.py`、`CONF_OK` 全绿。

**B2b 剩余**：日志 5（`open_ex`/`close_ex`/`head_read_ex`/`head_write_ex`/`ctx_bytes` —— 50 已落，需把 journal 选项类型补进 kernel 头，已收 2 个）
+ `path_resolve`（需 `stfs_path_resolve_result_t`）+ `geometry_default`（需 geometry/segment/MAX_SEGMENTS）。
### 4.5 跨包回归验证（2026-11-12 00:3x）—— **新 API 不挡下游**

lib-40 报过「上游阻塞」：我在飞 `stfs_kernel_types.h` 时它一度不可独立编译，导致 40 全红（他用 `pin_api()` 钉 HEAD 绕过）。
修好并提交（`c088011`）后，**在真树、不 pin、对当前 HEAD** 复跑：

```
$ STFS_TOOLS=... python 40-元数据引擎/build.py   ⇒ === 结果：2779 项检查，0 项失败 ===  全部通过
$ STFS_TOOLS=... python 05-API装配层/build.py    ⇒ 全部通过
```

⇒ **`pin_api()` 可以撤**；新 API（含 kernel 类型头）对 40/05 零回归。
**教训**：共享子模块上「半成品不可编译」会**挡住所有人**——改 API 头必须**一次改到能编**再离开，或先在自己的分支上做。
### 4.6 B2b 第三批（2026-11-12 00:4x，提交 `20bacbe`）

- **新增 2 个成员**：`geometry_default`（引导默认几何；盘上几何仍以总账为准）、`path_resolve`（驱动把 Win32 路径**原样**交给库，别自己分段）。
- 伴生头加 3 个类型 + `STFS_KERNEL_MAX_SEGMENTS`（=4）；一致性断言同步。
- 布局：`stfs_kernel_v1_t` 152 → **168**；函数指针 103 → 105。
- 验证：MSVC + GCC 双工具链、C++17、`tsc`、`consistency_check.py`、`CONF_OK` 全绿。

**B2b 只剩日志 5 条**（`ctx_bytes` / `attach_storage_ex` / `open_ex` / `close_ex` / `head_read_ex` / `head_write_ex` 中取 5）。
阻塞点：`attach_storage_ex` 要吃 30 的 `stfs_st_context_t`（大结构）⇒ 要么抄进 kernel 头，要么改用「先 attach 再 open」的其它形态。**下一轮先定这一条**。

### 4.7 本轮跨块事故与裁定（2026-11-12 00:4x）

**事故**：lib-40 的 46 条收窄把 `stfs_meta_txn_stage_write` 收进 `meta_internal.h`，而 **50 的测试有 3 处调用它** ⇒ 50 整套编不过、1170 项跑不了、门禁变红。
40 当时 2779/0 全绿——**没有任何判据能看见另一个包**。

**裁定**：① 重新公开该符号（它是「从包外构造事务内容」的唯一入口）；② **可见性变更的判据必须包含全仓编译**，已写进 `01-铁则.md`。

**教训**：本包测试全绿只证明「本包不依赖它」，不证明「别人不依赖它」。
### 4.8 B2b 第四批（2026-11-12 00:5x，提交 `4826850`）

- 日志 **4/5** 进表：`journal_ctx_bytes` / `journal_open_ex` / `journal_close_ex` / `journal_head_write_ex`。
- 布局：`stfs_kernel_v1_t` 168 → **200**。
- **仍未进表的 2 条，各有一个形态问题必须先定**：
  1. `journal_attach_storage_ex(void *jctx, u32 bytes, const stfs_st_context_t *storage)`
     —— `stfs_st_context_t` 内嵌 `stfs_safe_context_t`(20) + `stfs_st_geometry_t` + `stfs_st_host_fns_t` + 缓存指针，**整份抄进内核头等于把 20/30 的布局变成契约**。
     三条候选：(a) 抄一个 `stfs_kernel_st_context_t`（含 host fns 表）——大，但 host fns 驱动本来就要实现；
     (b) 表里加 `st_context_bytes()` + `st_context_init(void*, u32, 小 POD)`，把 30 的上下文也做成不透明；
     (c) 让 50 的 `_ex` 接受「存储已由调用方以不透明块传入」——但 `open_ex` 已经这么设计了，`attach` 只是补 `safe`/`geometry`/`host`。
     **倾向 (b)**：与 kernel 表「ctx 一律不透明」的既有形态一致，且不用抄 host fns 表之外的东西。
  2. `journal_head_read_ex(..., stfs_journal_head_prefix_t *out_prefix)`
     —— 只需抄一个小的 `stfs_kernel_journal_head_prefix_t`（POD），代价低。**下一批直接做**。

### 4.9 跨块事故的后续（2026-11-12 00:5x）

`stfs_meta_txn_stage_write` 已移回 `meta.h`；**50 整套回到绿：1194/0**（含 J6/J7 排空器 24 项，不再是单独链接跑的）。
lib-50-60-70 特意核了「**没有留双份声明**」——公开头有原型、原处只留一行「已移回」注释。
这条值得记：**双份声明是下一次「改一处忘另一处」的温床**。
### 5.1 T20 结论（2026-11-12 01:0x）—— WSL 不能编内核模块（环境不具备，exit 2）

两段式脚本跑完，两段都是 A_EXIT=2 / B_EXIT=2：
    make: *** No rule to make target 'modules'.  Stop.
    --- string.h hits: 0
    NO_KO

**根因（实测）**：WSL 的 linux-headers-* 包**只含 include/**，没有 Makefile、没有 scripts/、没有模块构建支持：
    $ ls /usr/src/linux-headers-6.18.58.1-microsoft-standard-WSL2  =>  include
    $ ls .../Makefile                                             =>  NO_MAKEFILE

=> **不是代码问题，是环境**。A_EXIT=2 与 drv-linux 的 build_check.py 设计的「2 = 环境不具备」语义一致。

**要继续 T20 只有三条路**：① 真 Linux 机器；② apt install linux-source + 配套 headers（要网络/sudo，且版本要匹配）；
③ 在 QEMU Alpine 客机里编（F:/Workspace/vm/iso/alpine-virt-3.24.2-*.iso 已有）——与「大虚拟环境」验收路径一致。

**不许把「预检绿」当「T20 绿」**：预检（-fsyntax-only）证明的是「三个内部头在 -ffreestanding -D__KERNEL__ 下语法可过」，
证明不了「kbuild 能编过」。
### 5.2 drv-linux `.h` 符号级升级：**工具修好了，但量过之后决定不发**（2026-11-12 01:1x）

- `type_at()` 修好（开闭区间包含判定 + 去注释 + 容忍 `} STFS_ALIGN8 name_t;`），真实行号 2/2 命中；
- 但**升级路径只有 9%–12% 能拿到强锚**（成员跨结构体重名、很多行只写 `（stfs.h）`），88–91% 是弱锚；
- 按「命中比例异常 = 判据失灵信号」**停在不发布**——硬升会再造一批假符号；
- 判据改为**让弱项一直可见**：`refs_check.py` 打印「弱锚（.h 仅文件级）= 143 处」+ `--strict-h`（将来要升级时变硬判据）。

**判断**：文件级在这些表格里**不算缺陷**——API 成员名本来就在同一格（例：`volume_open` `stfs.h`），引用只需回答「哪个文件」。
**给下一次的入口**：转换时**同时导出 ref→symbol 映射表并入库**，再用 `type_at()` 反查校验；不要先 flatten 再想反推——信息销毁了就回不来。

## 6. 2026-11-12 00:3x–01:2x：设计裁定 8 条落定 + T20 真编译打通 + 05 缺口机械化

### 6.1 人类两条指令（本段全部工作的授权来源）
1. **「T20 拿 apt 装全环境来测，设计裁定自由选择（你拿基础指导意见一个一个判定）」**
2. **「多进程我裁定能做：前提是成本不爆炸」**（改裁了第 8 条）

### 6.2 8 条设计裁定（全文 `STFS-COORD/05-设计裁定-2026-11-12.md`）
判定基准只有一份：《原始设计语言》九节原文 + 设计总纲 + 本仓铁则。**没有一条被裁成「不做」。**

| # | 裁定 | 定性 |
| :-: | :--- | :--- |
| 1 | 删除回收整条链 | **一期门槛**（整树标记 + 空闲渗透 + 整块蒸发走 B10 脚印） |
| 2 | SMART 协同 | **一期门槛**（周期触发 + 降级可见） |
| 3 | 跨文件区 | **必须落盘**（`xf_commit` 不调 write_fn 是实现缺陷） |
| 4 | 断电按簇修复 | **一期门槛（最高优先之一）**（挂载路径必须重放） |
| 5 | `OBJECT_MAX_CLUSTERS==128` | **临时闸门 / 债务 D-4**，禁止表述为「设计上限」 |
| 6 | D6「508 段/4G 块」 | **正式作废**（替代 = R1 v2 映射块 + 段表分片链） |
| 7 | 「不做检测」 | **唯一读法**：不靠事后巡检、把要求写成铁则让不合规进不来；**判据 ≠ 检测** |
| 8 | 多进程隔离 | **是目标**（人类改裁）：L1 同实例并发 / L2 盘上 owner 租约一写多读 = 一期；L3 多写者 = 排除但预留契约位 |

### 6.3 T20（内核态真编译）：**从"环境不具备"到"ABI 头零 error"**
旧结论「WSL 编不了内核模块」**作废** —— 是**没装包**。`wsl -u root apt install linux-headers-generic build-essential`
⇒ `/usr/src/linux-headers-6.8.0-149-generic`（有 Makefile + scripts）。

| 轮 | error | 根因 | 修在哪 |
| :-: | --: | :--- | :--- |
| 1 | 1 | `-nostdinc` 且 Ubuntu 头树不补 `-isystem` ⇒ `<stddef.h>` 找不到 | `linux-driver/Makefile` |
| 2 | 7 | 内核 `int64_t`=`s64` vs gcc `long` ⇒ 冲突 | `stfs.h`/`stfs_kernel_types.h` 的 `__KERNEL__` 分派 |
| 3 | 15 | 内核不给 `UINT64_C`（用 `U64_C`） | `stfs.h` 内核档补四个 `UINT*_C` |
| 4 | **ABI 头 0 错** | 字段名 `current` 被内核宏吃掉 | `push_macro/pop_macro` 只在该结构体区间撤掉 |
| 5 | 1 | 驱动 `stfs_sp_discard_fn` 多一个出参 | 驱动（drv-linux） |
| 6 | 9（同根因） | 驱动缺 `<linux/statfs.h>` ⇒ `struct kstatfs` 未定义 | 驱动（drv-linux） |

**方法论（已进铁则）**：预检绿 ≠ 真编绿；一条错误可能是另一条的级联；**签名/类型都要现读包根头**。

### 6.4 05 装配缺口：机械核对（`STFS-COORD/06-05装配缺口-2026-11-12.md`）
`stfs_api_v1_t` **76** 成员 / `g_api` 已装配 **50** / 未装配 **30**（含 `kernel`）：
- **A 类 12 条「有实现、只是没接上」**：`txn_commit/abort`、`alloc_walk`、`dir_remove_subject`、
  `window_begin/commit/status`、`subject_invalidate`、`boot_handover/boot_stage`、`flush_ex`、`discard`；
- **B 类 17 条「没有同名实现符号」**（`stream_*`/`send_*`/`quota_*`/`file_lock`/`place_hint`/`batch_open`…）待认领确认；
- **C 类 1 条 `kernel`**：契约已收齐（26 成员 / 224 B），**生产者正在写**（这是 drv-win 56 站点迁移的唯一前置）。

### 6.5 新发现的两个「判据形同虚设」（都已修）
1. `test_kernel_types.c` **从未被任何构建执行过**（05 的 `SPEC.tests` 没有它）——文档却一直拿它当防漂移判据。
2. 只比 `sizeof`/`offsetof` 会漏掉**被尾部填充吃掉**的漂移（`smart_attr.raw` u64→u32 时两条判据全绿，语义已截断）
   ⇒ 新增 `SAME_FIELD_SIZE`（逐字段比宽度）。
3. verify 普查：候选 213 个判据文件，**真孤儿 1 个** = `tools/test_header_change_rebuild.py`。

### 6.6 本轮 API 仓提交
`96fbc71` v1.19.0（日志 6/6 收齐 + 30 配置 POD）→ `903a2ab` v1.19.1（`stfs.h` `__KERNEL__` 分派，T20 逼出来的）。
`stfs_kernel_v1_t` 208 → **224**；接口函数指针 110 → **112**。


### 6.7 T20 后续轮次（01:2x–01:5x，全部真编实测）
| 轮 | error | 根因 | 结论 |
| :-: | --: | :--- | :--- |
| 7 | 3 | `iov_iter_iovec` 隐式声明 | 加 `<linux/uio.h>` **无效** |
| 8 | 3 | **`iov_iter_iovec` 在 6.8 里已被上游删除** | 改用 `copy_{to,from}_iter`（天然支持 5 种 iov_iter 类型） |
| 9 | **0（C 侧）** | —— | **`LD [M] stfs_linux.o` 成功**；只剩 `modpost: stfs_query_interface undefined` |

**里程碑**：T20 从"环境不具备"走到 **"编译绿 / 链接红"**。
这个中间态比"全绿"更有信息量：它把问题从"驱动写得对不对"推进到 **"库能不能进内核"**（modpost 要求把库源编进模块或另编导出模块）。
⇒ 下一段：`stfs_linux-y` 按符号闭包逐步加库源（从 `05/assembly.c` 开始），每加一批看新出现的 `undefined!`。

**drv-linux 的五类错法表**（同一族，逐轮暴露）：① 编造不存在的符号 ② 签名没读 ③ 类型没读
④ 符号存在但头不对 ⑤ **符号在这个内核版本里被删了**。已落成 `stfs_linux.h` 顶部的
「内核 API 声明位置表」——表里同时回答"声明在哪个头"与"这个内核里还在不在"。

**另外两条必须先修的警告**：`stfs_linux_dir_iterate` frame size 2144 > 1024（内核栈溢出风险）、
`read_folio` 两个未用参数。

### 6.8 裁定门禁（`verify/ruling_gates.py`，已入库 commit `7f063af`）
8 条各一个检查，fail-closed，接进 `gate_all`。**现状 6 绿 2 红，两条红的理由都指向正确的地方**：
- 裁定 3（跨文件区）→ lib-50-60-70 在做；
- 裁定 8（多进程 L2）→ **实现已由 lib-40 交付**（卷头租约 + CAS + 回读确认 + 只读不碰租约），
  门禁找错地方（去驱动找，实际在 40 的挂载路径）⇒ 已派 verify 改锚。
**并且**：design-audit 查出该门禁**自己**有 2 假绿（把定义/声明/注释当生产调用、把无关定时器当周期）+ 2 永远红
（否定语境当违规、排除横幅所在目录）⇒ 已按 B1–B6 逐条修；修不了的（B1/B2）**标 PARTIAL，不许标 OK**。


### 6.9 API v1.20.0（`f9a5451`）：两个「会骗人的接口」修掉
1. **`slots_attach` 返回 `void *` → `void`**：40 的实现本来就返回 `void`，表里写成 `void *` 只能让适配器 `return NULL` ——
   那是**没有语义的返回值**，而 `== NULL` 永远失败、`!= NULL` **永远成功**（更坏），且**没有编译期判据会红**。
   与 `bytes_flushed` 恒 0 同一族。改成 `void` 后误用变**编译错误**。`sizeof` 不变（224）。
2. **`STFS_ERR_VOLUME_LEASED (-135)`**：不复用 `ALREADY_MOUNTED`（后者=本实例已挂载，处置是幂等/报错；
   前者=**别人在写**，处置是提示或降级只读）—— 混用会让上层做出**相反的动作**。
3. `test_kernel_types.c` **补齐 10 条 `SAME_VAL`**（此前只对拍 8/18 个分配器状态码；
   70 中间插一个值就整体错位而 `SAME_SIZE` 仍全绿）——`e402025`。

### 6.10 design-audit 第四轮：**裁定门禁自己不可信**
8 条裁定**共用同一个执法者**（`ruling_gates.py`），而它：R1 把定义/声明/注释当生产调用且读工作树；
R2 只看"文件里有定时器 API"（`stfs_win.c` 有 9 处无关 `KeSetTimer`）；R4 不判"默认路径"（Linux 的合规**掩盖**了 Windows 的 opt-in 违规）；
**R6 把判据从"永远红"改成"写死 handoff ⇒ 永远绿"**（与裁定"仓内锚"直接冲突，已要求撤回）；
R3 锚错对象（钉 `xf_commit`，而 T7 另立 log 层 ⇒ 按设计做完也不绿）。
**最刺眼**：孤儿普查 `orphan_criteria.py` **自己假绿**（语料含 `.md`、不排除 `handoff/` ⇒ **散文引用算"有人跑"**；
让它变绿的文本里包括审计报告自己）。
⇒ 结论：**「没有执法者 = 没裁」**；今天真正可信的只有 R8（红得对）与 R5（部分）。

### 6.11 铁则又加两条（本轮实测）
- **变异体编译失败时旧二进制还在** ⇒ 会把上一条变异的结果当成这一条的。跑变异前必须 `rm -f` 产物，
  编不出来报 `NO-BINARY`；变异结果要能说清"红了几项、哪几项"（"恰红 2 项"证明命中面精确）。
- **移除检查永远不会红，要验红只能注入失败**（drv-win 纠正我，已详列）。


## 7. 2026-11-12 16:2x–16:4x：把 121 个未提交改动纳入版本控制（历史损失防护）

### 7.1 起因
回来时工作区有 **121 个未提交修改**，其中 **`PROGRESS-v1.10.0.md` 一直是 untracked** ——
而它正是人类明确要求「每有进展都要落到进度文件」的那个文件。一次误删/一次 checkout 就没了。
人类口径：**不能接受任何新的历史损失** ⇒ 先把历史固定下来，再谈新进展。

### 7.2 提交（按包分批，每批带判据出处）
| commit | 范围 | 说明 |
| :--- | :--- | :--- |
| `50fe035` | 20/30 | 内核档分派 + `bytes_flushed` + discard/坏道判据 |
| `0066ece` | 05 | 内核子表生产者 27 成员 + `dir_close`/`smart_poll` 接线 |
| `c5826d3` | 40 | owner 租约（R8-L2）+ txn→volume + `dir_close` + `volume_identify` + 稀疏洞规格 |
| `cca6680` | 50/60/70 | 重放截断可见 + `xf_commit_durable` + 内核档分派 |
| `81e9211` | 80/90/D0/B0 | D0 三态诊断 + bind 尺寸闸门 + 90 规范条款 + 参考适配器 |
| `2a69d6c` | A0/cement/tools/verify/linux-driver | 集成层与门禁多线并行 |
| `d24ef46` | PROGRESS + handoff | **把进度与报告纳入 git**（此前 untracked） |
| `c433b94` | API 仓 | v1.21.1 内核档补 C99 极限值宏 |
| `6154edf` | verify | R3 判据走一层调用图 |

### 7.3 顺手抓到的两个真缺陷（都不是"报告"来的，是我自己跑构建抓到的）
1. **40 的 `uefi-x86_64` 目标编译失败**：`ledger.c` 三处 `memcmp` —— freestanding 档（UEFI）没有 `memcmp`，
   而 `safepath.h` 只自声明 `memcpy`/`memset`。**hosted 目标全绿，只有 freestanding 暴露**。
   ⇒ 本文件自带 `led_bytes_eq`（零依赖），**不**在 20 的公开面加 `memcmp` 声明（那会扩 libc 依赖）。
2. **`R3` 判据锚错对象（第二次）**：我上一轮把锚从"旧 `stfs_xf_commit`"换成"`stfs_xf_commit_durable` 的函数体"，
   而它按设计调 `stfs_xf_region_commit_begin/end`，write_fn 在那两个函数里 ⇒ **按设计做完也红**。
   ⇒ 改走**一层调用图**，且输出明说"直接 -；一层 via [...]"（不写"直接"就不会让人误以为是直连）。
   **教训：换锚不等于改对；锚的深度也是判据的一部分。**

### 7.4 裁定门禁现状（`verify/ruling_gates.py`，依据仓内 `STFS-RULINGS.md`）
`通过 4 / PARTIAL 2 / 失败 2`：
- **PARTIAL**：R1（删除回收，静态只证必要条件）、R2（SMART，Linux 达标但运行期证据缺）；
- **FAIL**：R4（**Windows 的 replay 在 `g_stfs_rw_optin` 分支里，默认 opt-in ⇒ 默认路径不 replay**；Linux 已满足）、
  R8（40 侧租约已接线，**驱动侧没把 `ALREADY_MOUNTED` 透出** ⇒ 第二个写者会静默降级）。
⇒ 两条 FAIL 都是驱动侧动作，已派 drv-win / drv-linux。

### 7.5 T20 状态
- **"库能不能进内核"已证明能**：`lib_p05_assembly.o` 编出（196848 B）、C 侧 `error:` = 0；
- 当前卡在**脚本把库源弄丢**：`libsrc.mk` 有 2 行、`lib_p*.c` 一个都没有 ⇒
  `make: No rule to make target .../lib_p05_assembly.o`。归因：定向 `rsync --delete` 把刚拷进去的库源删了（顺序问题）。
- 已派 drv-linux：先 rsync 后拷库源 + 拷完立刻比对"清单有效行 vs `lib_p*.c` 个数"。


### 7.6 2026-11-12 17:0x：R4 的**第三次假绿**被我自己改判据时抓到

裁定 4 要求「replay 在**默认**挂载路径上」。Linux 侧 replay 整段在
`#ifdef STFS_LINUX_WITH_RULINGS`（**默认关**）里 —— 而 **design-audit、verify、我三方都判过"Linux 已满足"**，
因为判据只 grep "调用点在不在某个 `.c` 里"。

⇒ 判据改成**嵌套感知的条件编译扫描**（含 `#else` 处理）。结果：
**5 OK / 2 PARTIAL / 1 FAIL** —— R4 是唯一 FAIL，且**两个驱动都红**（Linux `#ifdef` / Windows `g_stfs_rw_optin`），
理由与行号准确。自检 5/5 仍绿。

**同时修好 R8**（转 OK）：在 `stfs_win.c` 的 `volume_open` 失败路径加租约冲突码映射
（`STFS_ERR_VOLUME_LEASED`/`ALREADY_MOUNTED` ⇒ `STATUS_SHARING_VIOLATION` + diag `VolLeased`）。
改前一律 `STATUS_UNRECOGNIZED_VOLUME` ⇒ 上层会当"盘不认识"去格式化。

**铁则新增**：判据必须看见条件编译；`#ifdef X ... #else ... #endif` 的 `#else` 段不在 X 守卫内。
**统一自问**：这段代码在**默认构建/默认配置**下真的会执行吗？


### 7.7 2026-11-12 17:1x：T20「库进内核」从"已证明"推进到"10 个源编过、只差链接"

**这一轮修的三处，全是"库源真进内核"才暴露的**（hosted 目标全绿，只有内核档暴露）：

| # | 位置 | 现象 | 根因与修法 |
| :-: | :--- | :--- | :--- |
| 1 | `30/storage.c:809` | `macro "barrier" passed 3 arguments, but takes just 0` | **`barrier` 是内核函数式宏**（内存屏障）；`ctx->host.barrier(...)` 里 `barrier` 紧跟 `(` ⇒ 被展开。改成 `(ctx->host.barrier)(...)` —— **不改字段名**（那是 30 的公开结构） |
| 2 | `70/stfs_block_alloc.h` | `UINT32_C undeclared` | 本头**不 include `stfs.h`**（只依赖 freestanding 类型）⇒ 拿不到 `stfs.h` 内核档的那组 shim，而 `alloc_internal.h` 用 `UINT32_C` 做魔数。内核档补同组 `#ifndef` shim |
| 3 | `linux-driver/verify/t20_build.sh` | `No rule to make target lib_p05_assembly.o` | 清单循环**只 echo 不拷**（注释写"从仓库取源"却没有 `cp`）⇒ 库源从未进过模块。补 `cp` + 通用闸「清单有效行 vs 实际 `lib_p*.c` 个数必须相等」 |

**结果**：**10 个库源全部编译通过（error = 0）** —— 05/20/30×2/70×3/40×3；
modpost 进入正常闭包（10 个可见 + suppressed 69），下一步按 `--add` 逐个补源。

**"脚本把产物弄没了"这一族已第四次**（`-include` 少 `$(src)/`、`$(src)` 被 bash 展开、`--delete` 删产物、
现在"只 echo 不拷"）。**共同特征：make 报的错永远指向别处**（没规则 / 缺头 / undefined），
而根因在脚本自己。⇒ 通用闸：**所有"应该存在的产物"在 make 之前统一断言一遍**。


### 7.8 2026-11-12 17:1x：T20 打通 —— stfs_linux.ko 4068048 B，kbuild 真编真链

```
make 退出码 = 0 ；error 数 = 0
stfs_linux.ko = 4068048 B
清单有效行 = 29 ；实际 lib_p*.c = 29
```

**「库能不能进内核」这个 T20 从第一轮就在问的问题，答案是「能」** —— 而且不是靠预检猜的：
薄层 + **整个库栈（20/30/40/50/70/D0 + 05 装配层，29 个源）** 一起编进模块并链接成 `.ko`。

收尾阶段修的（全是"库源真进内核"才暴露的）：

| 位置 | 现象 | 根因 |
| :--- | :--- | :--- |
| `30/storage.c` | `macro "barrier" passed 3 arguments` | `barrier` 是内核函数式宏（内存屏障）⇒ `(ctx->host.barrier)(...)` 加括号 |
| `70/stfs_block_alloc.h` | `UINT32_C undeclared` | 本头不 include `stfs.h` ⇒ 拿不到内核档 shim |
| `50/checkpoint.c` | `linux/types.h:113 conflicting types for uint64_t` | 它先 include 了 gcc 的 `<stdint.h>`（`uint64_t`=long），内核是 `u64`=long long ⇒ 删掉，类型由 `journal.h → stfs.h` 统一带入 |
| `t20_build.sh` | `No rule to make target lib_p*.o` | 清单循环只 echo 不拷（缺 `cp`） |

**⚠️ 一条负对照失效（如实记）**：原计划「注释 `-ffreestanding` ⇒ 必须红在 `safepath.h` 的 `<string.h>`」，
实测**注释掉照样出 .ko（4066616 B，0 error）** —— 因为 lib-20-30 给 `safepath.h` 加了 `__KERNEL__` 档，
`-ffreestanding` 的原始理由（逼 `__STDC_HOSTED__=0` 走自声明）**已被取代**。
⇒ 这条负对照**不再咬任何东西**，不能当 T20 验收的另一半。
**新的负对照要打"现在真正承重的那一环"**：把 `safepath.h` 的 `__KERNEL__` 档临时改回 `#include <string.h>` ⇒ 必须红。
（教训与铁则同族：**判据要打现在承重的那一环，不是当初承重的那一环**。）

### 7.9 2026-11-12 17:3x：R4 的 Linux 半转绿（`.ko` 4351304 B）

修的两条真错 —— `stfs_linux_health.c` 此前**从未被编译过**（整段在默认关的 `#ifdef` 里）：

| 位置 | 现象 | 根因 |
| :--- | :--- | :--- |
| `health.c:81` | `stfs_api_v1_t has no member meta_journal_bind` | 主表没这个成员；更根本的是 **50 的 `open_ex` 现在自己完成 40→50 绑定**（裁定 §9）⇒ 驱动不该再手动 bind，**已删** |
| `health.c:137` | `expected identifier before ( token` | `STFS_LIB(sbi, (stfs_st_smart_poll(...)))` 展开成 `sbi->api->(...)` —— 而它不是表成员 ⇒ 改直连 30 的公开函数（`policy` 传 NULL）+ `lib_lock` |

**Makefile 去掉 `ifeq`**：裁定 2/4 都是**一期门槛**，不许只活在默认关的开关里。
**D1 债务如实登记**：引入 50 的 `journal.h` ⇒ 驱动依赖从 3 包变 **4 包**。

**判据**：`make 退出码 = 0`、`error = 0`、`stfs_linux.ko = 4351304 B`；
`ruling_gates.py` 的 R4：**Linux 半转绿**（`replay 在默认路径 stfs_linux_health.c:92`）。

**Windows 半没有盲改**：它的正确修法不是"挪一行" —— 日志桥也只在 opt-in 分支里，
而 RO 挂载要 replay 就必须先开日志。设计已推出（RO: wire → replay → close；RW: 保持现有顺序，
**且必须在重开卷之后 wire**，否则 40 的钩子挂在已失效的卷上），但这是内核驱动的结构改动、
我无法运行期验证 ⇒ 按本仓纪律「**可见的未做 > 不可见的做错**」，留给 drv-win 上机验。

### 7.10 2026-11-12 18:0x：A 类清零（`alloc_walk` 接线，缺口 29 → 27）

**这一条最重要的事实是：我上一轮判的「`alloc_walk` 是真阻塞」也是错的 —— 第三次同型错判。**

原台账写了两条理由，现场核实后**第 ② 条根本不成立**：
40 早已有 `stfs_meta_alloc_walk_ex` + `stfs_meta_used_extent_owner_t`（`meta.h` 该结构
头注释**逐条列明** owner 来源是主体行 `{kind,a,b,gen}`），`owner_file/owner_folder/
owner_generation` 全都有真生产者。剩下唯一真实的差 = `kind` 的**两套语义**。

| 侧 | 语义 | 取值 |
| :--- | :--- | :--- |
| 40 `stfs_meta_used_extent_kind_t` | **对象角色** | RESERVED / TABLE_ROOT / TABLE_SHARD / SUBJECT_OBJECT / SNAPSHOT_ROOT / SUBVOL_ROOT / FILE_MAP / FILE_DATA / PACK |
| API `STFS_ALLOC_KIND_*` | **簇状态** | FREE / USED / RESERVED / DELAYED / HELD / BAD |

**直传会把「保留区」报成 FREE**，而本面正是 P0 闸（alloc-truth）的数据源 ⇒ 逐值映射：
`RESERVED` ⇒ `STFS_ALLOC_KIND_RESERVED`（★ 绝不能落到 FREE）；其余 8 个角色 ⇒ `USED`；
**未知角色 ⇒ `STFS_ERR_ABI_MISMATCH`**（不降级、不猜 —— 降级成 USED/FREE 是"看起来对"的谎）。

**分页口径（这一处如果按直觉写就是真 bug）**：API 的 `max_entries` 限**条目数**，
40 的 `max_extents` 限**项数**（一个主体行可带多段数据 ⇒ 一页会**超出** `max_extents`
最多一项的条数）。若照抄 `max_extents = max_entries`，页满时会**从一项中间截断**，
而续扫令牌是项粒度的 ⇒ **被截掉的那几段永久漏报**，漏报的簇会被分配器当空闲发出去。
正确做法是**不用** `max_extents`（传 0），由**回调自己**在数组满时返回
`STFS_ERR_BUFFER_TOO_SMALL`；40 的 `led_walk_paged_core` 在回调拒绝时把续扫点记成
「本项内已发条数」（`w.seen`）⇒ 重来**既不重复也不丢**。这是 40 的既有契约，本层只是用它，
**不自己编游标**。

**`aggregates_valid` 全 0、四个计数全 0**（不是懒，是三个各自独立的理由）：
40 的 `stats.clusters` 头注释明确「**含重叠，不是去重后的已用簇数**」⇒ `used` 不可算；
`free`/`delayed` 是包 70 的状态，40 不持有；`total` 虽可由
`stfs_meta_alloc_capacity_clusters` 取，但 bit0 同时覆盖 total/used ⇒ **半个有效不能置位**，
按契约「填不出的位必须置 0 且计数置 0」。

**flags**：`PACK` ⇒ `PACK_SHARED`（回收必须走 B10）；表根/快照根/子卷根 ⇒ `NOT_MOVABLE`；
**可引导卷上全条 `NOT_MOVABLE`**（与 40 的 INV-6 同向：`stfs_meta_defrag_gate` 在该卷上强制
`allow_kernel_file_move = 0`）—— 40 不逐对象暴露「内核文件」身份，本层取**安全侧**（不动任何
东西），并在头注释写明 `KERNEL_FILE`/`BOOTABLE_OBJECT` 的 0 = **「本层未判定」，不等于
「已确认非内核文件」**。

**判据（都跑了，不是推的）**：
- `STFS_TOOLS=... python 05-API装配层/build.py` ⇒ **全部测试通过**；新增 ⑨ 段 9 条负对照
  （opts/out 为 NULL、`out->struct_size` 差 1、`entry_size` = 32、`max_entries` = 0、
  `entries` = NULL、`flags` = 2 各自 ⇒ `INVALID_ARG`；参数全对 + 无效句柄 ⇒
  `INVALID_HANDLE`，证明守卫之后**真的**走到 40，不是本地 `return OK`）
- `python verify/api_coverage.py` ⇒ **8/8 绿**，缺口 **29 → 27**，**A 类 1 → 0**
- T20 重编（`assembly.c` 进了内核库）：`make 退出码 = 0`、`error = 0`、
  **`stfs_linux.ko = 4367872 B`**（较上一版 +16568 B，29 个库对象不变）
- `python verify/ruling_gates.py` ⇒ 仍是 **5 OK / 2 PARTIAL / 1 FAIL**（R4 的 Windows 半）

**顺手修掉一处「读起来很顺但没核过」的文案**：`test_assembly.c` 的收尾打印原写
「已装配成员 46 个 = <一长串名单>」—— 那串名单自 ⑧ 段接入 `flush_ex`/`discard`/
`volume_identify`/`dir_remove_subject` 后就**已经过期**（少列 4 条）。改为可复核口径：
`static const stfs_api_v1_t g_api` 的指定初始化器共 **57 条** `.<成员> = <非 NULL>`
⇒ **全表零 NULL**（无假装），并写清复核方法。

**留给我自己的错判账（第 3 次同型）**：「判阻塞之前先问缺的那个东西是不是别处已经有」这条
已经写进铁则，这次仍然先判了阻塞才发现 40 早就有。⇒ 新增一条自查动作：**凡要写「阻塞」，
先在本仓 grep 一遍 40/50/70 的公开头，把命中的符号名抄进结论**；抄不出来才许写阻塞。

### 7.11 2026-11-12 18:1x：**R1 端到端实测抓到一个 P0 泄漏**（回收只还对象头，数据簇从枚举里消失但没还）

这一节是**执行出来的结论**，不是推的。为了给 R1（删除回收，一期门槛）补"充分性"证据，我在
`tools/api_write_probe.c` 里加了一条完整生产链的用例（128 MiB 卷、64 KiB 文件）：

```
file_open(CREATE) → file_write(64 KiB) → flush → dir_remove → flush
  → stfs_meta_recycle_sweep(force=1) → flush → alloc_walk 全卷对比
```

**实测数字**（原文存 `verify/evidence/r1-reclaim-2026-11-12.txt`）：

| 观察点 | 数字 |
| :--- | :--- |
| 写入前 / 写入后（70 diag） | used 21 → 42；released 1 → 8 |
| 删除前 `alloc_walk` | 条目 10，全卷 **39 簇**（其中该文件 3 条） |
| 回收站清扫 | `considered=1 purged=1 expired=0 **clusters_released=1**` |
| 清扫后 `alloc_walk` | 条目 7，全卷 **20 簇**（该文件 0 条） |
| 清扫后（70 diag） | used **43**（没降反升）；released 15 |

⇒ **枚举里少了 19 簇，真正归还的只有 1 簇；70 那边这 18 簇仍然算"已用"。**

**这不是判据过严，是实现缺陷，两个代码锚点（都可复核）**：
1. `40-元数据引擎/cow.c` 的 `stfs_meta_object_release_deleted(ctx, cluster, clusters, file_id, …)`
   **只还入参给的那一段**，它**不走文件映射**（函数体只转交 `host.release_cooled` /
   `stfs_meta_object_free`，没有任何 map 遍历）。
2. `40-元数据引擎/dir.c` 的 `dir_recycle_purge_one` 先 `row->obj_cluster = 0; row->obj_clusters = 0;`
   **再**用 `obj_cluster/obj_clusters`（= 该行的**对象头**，1 簇）去 `object_release_deleted`。
   ⇒ 文件映射与数据簇在**置零之后**再也没有指针可达，于是**永远不会被还**。

**为什么这是 P0**：少报的簇会被分配器当**空闲**发出去 ⇒ 不可恢复的覆盖。而这正是本仓
`meta.h` 自己写着的最坏形态（"少报的簇会被分配器当空闲发出去"），且此处
`incomplete == 0`、`skipped_ranges == 0` ⇒ 消费侧**没有任何信号**能看出枚举少了 18 簇。
R1 之所以一直只是 PARTIAL，根因就在这里：回收链**在跑**（`purged=1`、主体行真死了），
但**只还了对象头**。

**判据写成了与实现无关的不变量**（不是"归还数 >= 16"这种拍脑袋阈值）：
> `alloc_walk` 里"消失"的簇数 **≤** 真正归还的簇数。
> 消失但不归还 = 少报；且这条不依赖 DELAYED 语义 —— DELAYED 只是"还没冷透"，它仍属已用，
> 若实现把 DELAYED 簇也从枚举摘掉，同样算少报，同样必须红。

**后果（必须写清楚）**：`verify/gate_all.py` 会跑这个探针 ⇒ **总门禁现在红**（`api_write_probe`
退出码 1，50 项里失败 1 项）。这是**真红**，不是回归：修好 `dir_recycle_purge_one`
（让它按文件映射把数据簇一并交还，或先交还再置零）之后这条会自己转绿。

**顺带纠正两处我自己的错判（写在这里防复发）**：
- 我先写的判据是"删除后 `used_clusters` 必须下降 ≥ 16" ⇒ **错的**：70 的 `used/released`
  只由 `stfs_blk_alloc_release()` 的**冷路径**改，而删除走 `stfs_free_footprinted()`
  （写调用方的 states 表、不动那两个计数器）⇒ 两者**本来就不可比**，那条判据会冤枉实现。
- 我接着写的判据是"删除后 `alloc_walk` 一条该文件的条目都不剩" ⇒ **也错**：`dir_remove`
  按设计**只打墓碑**（`STFS_META_DIRENT_FLAG_RECYCLE`），主体行与簇原样还在，
  回收是**另一步**（回收站清扫）。所以判据里必须先显式扫一次回收站，再比。
  ⇒ 教训：**"删除"与"回收"是两个动作**，任何"删完就该还"的判据都在偷换这一步。

### 7.12 2026-11-12 18:3x：**P0 泄漏已修**（R1 充分性转绿，门禁 6 通过 / 2 PARTIAL / 1 失败）

§7.11 抓到的问题当场修掉了。修法**只动 40 的两个文件 + 一个声明**，且判据是自己写的、先红后绿。

**改动**
| 位置 | 改动 |
| :--- | :--- |
| `40/file.c` | 新增 `stfs_meta_object_release_all_deleted(volume, obj_cluster, obj_clusters, file_id)`：对象头 → 文件头 → 映射分片链 → 各片数据游程，**全部经 B10 通道**（`stfs_meta_object_release_deleted`）；链遍历走**单一推导点** `file_map_iter_next`（不另写链遍历）。顺序：对象头**最后**还（它得活到它描述的簇都还完） |
| `40/meta.h` | 声明 + 为什么必须有它（只还对象头 ⇒ 置零后无指针可达 ⇒ 永久泄漏 + `alloc_walk` 少报） |
| `40/dir.c` | 回收站清扫的归还从「只还 `obj_cluster/obj_clusters`（对象头 1 簇）」改为「还整个对象」 |

**口径（宁可泄漏，绝不瞎猜 —— 与既有的 `file_map_chain_release` 逐条一致）**：文件头读不出/不是文件体裁 ⇒ 只还对象头；**PACK 档不在此还**（小文件合并的簇与别的成员共享，回收必须走 B10 的 pack 面，见 API 的 `STFS_ALLOC_FLAG_PACK_SHARED`）；某片读不出 ⇒ 到此为止，已读出的如实还；首片就读不出 ⇒ 只还链首。**目录主体不受影响**（`filehead_validate` 过不了 ⇒ 落回原行为）。

**先红后绿（同一个探针，同一台机）**
| 观察 | 修前 | 修后 |
| :--- | :--- | :--- |
| `clusters_released` | **1** | **19** |
| `alloc_walk` 全卷簇数 | 39 → **20**（少 19） | 39 → 20（少 19） |
| 70 diag `used` | 42 → **43**（没降反升） | 42 → **25** |
| 探针结论 | 50 项 **1 失败** | 50 项 **0 失败** |

⇒ 「消失 19 簇 / 归还 19 簇」这条不变量现在成立；70 的 `used` 也真的降了 17（16 数据 + 1 映射）。
修前证据存 `verify/evidence/r1-reclaim-2026-11-12.txt`，修后存 `r1-reclaim-fixed-2026-11-12.txt`。

**判据补强（加性，不改原有语义）**：`verify/ruling_gates.py` 新增一条
`R1s 删除回收·充分性（端到端）` —— 它**真的跑** `tools/build/api_write_probe.exe`，
rc != 0 就红，探针不存在也红（fail-closed，不许"没构建所以不算"）。原 `R1` 那条仍是 PARTIAL
（它只证必要条件），两条并存 = 必要 + 充分。

⇒ `ruling_gates.py` 现在 **6 通过 / 2 PARTIAL / 1 失败**（唯一 FAIL 仍是 R4 的 Windows 半）。

**回归面（都跑了）**
- 40 的套件：**2884 项 2 失败**，与改动前**逐项相同**（仍是那两条 A1「脚印通道收到归还」，
  实际 17 —— 那是 CoW 换簇路径，与本修无关，已派给 lib-40）。
- `api_coverage`：**8/8**，缺口 **27**（A 类 0）。
- T20 内核重编（file.c/dir.c 都在 libsrc）：`make 退出码 = 0`、`error = 0`、
  `stfs_linux.ko = 4374248 B`（29 个库对象不变）。
- 05 与探针构建：全绿。

**为什么我敢动 40**：队友全部唤不起（`send_message` 返回 sent 但后台 subagent 连续
`failed before it finished`），而这是 P0（少报的簇会被当空闲发出去 = 不可恢复覆盖）。
我按"最小面 + 复用既有原语 + 先红后绿 + 全套件回归比对"的方式改，并把口径与风险写进代码头注释。

### 7.13 2026-11-12 22:2x：**40 套件首次全绿**（2884 项 0 失败）—— A1 的根因是同一个缺陷的第二个实例

上一节修的是**回收站清扫**；这一节是同一个缺陷的**第二个实例**，它正是 A1 那两条红的根因。

**根因（一句话）**：整树删除的 `dir_tree_kill_entry()` 调 `stfs_meta_object_free()` ——
**绕过** B10 脚印/冷却通道，且只还对象头。A1 的判据「每个文件对象的簇都在 B10 脚印里」
缺的 **17** 个就是这批簇（无痕释放 ⇒ 恢复侧无法回答「这批簇是被哪一次蒸发放掉的」）。

**改动**：`40/dir.c` 的整树删除改为走与回收站清扫**同一个**入口
`stfs_meta_object_release_all_deleted()`（整对象 + B10 通道），身份用主体 id，同一口径。

**判据（先红后绿，同一台机）**
| 观察 | 改前 | 改后 |
| :--- | :--- | :--- |
| 40 套件 | 2884 项 **2 失败** | 2884 项 **0 失败** |
| A1「脚印通道确实收到了归还」 | FAIL | OK |
| A1「每个文件对象的簇都在 B10 脚印里」 | FAIL（缺 17） | OK |

**回归面（全跑了）**
- `api_write_probe`：**50 项 0 失败**（R1 端到端仍绿，`clusters_released = 19`、不变量成立）
- `api_coverage`：**8/8**，缺口 **27**（A 类 0）
- `ruling_gates`：**6 通过 / 2 PARTIAL / 1 失败**（唯一 FAIL 仍是 R4 的 Windows 半）
- T20 内核重编：`make 退出码 = 0`、`error = 0`、`stfs_linux.ko = 4374136 B`、29 个库对象

**这一段的教训（值得单列）**：同一个缺陷在**两条路径**上各长了一份
（回收站清扫 / 整树删除），而它们各自被不同的判据盯着 ——
一条被新写的端到端探针抓到，另一条被既有的 A1 抓到，**两条都不是靠读代码发现的**。
⇒ 「修一处」时必须问：**这个缺陷的形态在别处还有没有第二份？** 本次答案是"有，而且是既有红的根因"。

**队友状态（如实）**：`send_message` 全部返回 sent，但 `list_agents` 仍是 inactive，
后台 subagent 仍反复 `failed before it finished`。人类说盘已恢复，但唤醒仍不生效 ⇒
本段全部改动由 Lead 直接完成，并把口径/风险/回归比对写进代码头注释与本文件。

### 7.14 2026-11-12 22:5x：给 05 的分页加牙 —— 顺带**推翻我自己写的机理**

**新增牙**：`tools/api_write_probe.c` 加「③ alloc_walk 分页等价性」——
`max_entries = 1` 连续续扫拼起来的序列，必须与一次走完的序列**逐条逐字段**相同
（`first_cluster` / `cluster_count` / `kind` / `owner_file` / `owner_folder` / `owner_generation`）。
实测：一次走完 **7 条 / 1 页**，逐条续扫 **7 条 / 7 页**，序列完全相同；探针 **54 项 0 失败**。

**变异体实验推翻了我自己写下的机理（必须记）**：
我原来在 `05/assembly.c` 与 `verify/api-coverage.md` 里写的是
「照抄 `max_extents = max_entries` ⇒ 页满会**从一项中间截断**，续扫令牌是项粒度的 ⇒ **永久漏报**」。
于是我把那一行改成 `opts->max_entries` 做变异体，**结果条目数一条没少**（7 条还是 7 条），
只是页数 7 → 8。

⇒ 真机理是：40 的 `led_walk_paged_core` 在 `max_extents` 到了之后**不会截断一项**，
而是**超出** `max_extents` 最多一项的 extent 数才停（`meta.h` 该参数注释原文就写着
「一页可能**超出**该值最多一个项的 extent 数」——我当时读过却没把它和我自己的结论对上）。
⇒ 照抄 `max_extents` 的真实风险是**越界写调用方数组**，**不是**漏报。

**结论**：守卫（回调按 `cap` 拒绝）本来就对，**错的只是我写的理由**。
两处文字已改（`05/assembly.c` 头注释 + `verify/api-coverage.md` 的登记行），
并在注释里写明「这条更正就是靠变异体发现的」，免得下一个人照着我错的理由去推。

**教训（写进本文件，因为它是判据学的一条新形态）**：
> **理由错了、结论对了**，比「结论错了」更隐蔽 —— 因为判据是绿的，没人会去看理由。
> 只有做变异体、看**数字怎么变**，才会发现「机理」和「实现」不是一回事。
> ⇒ 凡在注释/台账里写「因为 X 所以 Y」，X 必须能被一次变异体验证。
### 7.15 2026-11-12 22:4x：**phase E 不该换成整对象入口**（Lead 的设计提议被一次变异体实验否掉）

**问题**（Lead 派工）：`cow.c` phase E（提交点之后还旧像）现在调
`stfs_meta_object_free(ctx, o->old_cluster, o->old_clusters)` —— 「无痕 + 只还对象头」。
该不该也换成 `stfs_meta_object_release_all_deleted()`（整对象 + B10 通道）？

**结论：不换。** 三条理由，每条都有代码锚点，且被实验证实（不是推理）：

1. **语义错位**：phase E 还的是「被 CoW 替换掉的**内部旧像**」，用户没有删任何东西。
   `meta.h` 对两个入口的分工是判据不是注释：`object_free` = 内部旧像/失败清理，
   `release_deleted` = **用户可见的删除**（回收站清扫 / 真删）。走后者等于往 B10 脚印通道
   注入**假删除事件**，70 的冷却闸门与 defrag 脚印会按「有人删了东西」处理。
2. **会重复归还（double free）**：整像退役**已由 file.c 自己做**了 ——
   `file.c:5633`（全量重写：`file_map_release` 还数据簇 + 全部片块）、
   `file.c:4123`（pack 收纳后还旧像）。phase E 再走整对象入口 = 同一批簇被还两次。
3. **会放掉活簇（数据丢失）**：追加路径 `file.c:5238` 明确 `free_runs = 0` 且注释写着
   「旧**数据链一个簇都不释放**：新头继续引用它（`first_blk` 不变、`block_count` 只增）」
   ⇒ 元数据/追加型 CoW 时**新旧像共享数据链**，整对象入口会把新像仍在引用的簇释放掉。

**实验（把假设变成可执行事实）**：把 phase E 换成整对象入口 ⇒ `2884 项，9 项失败`：
```
FAIL line 7010: ⑤ 清扫回收必须经 host.release_cooled（B10 脚印通道，不许旁路）（实际 393，期望 391）
FAIL line 11014: 整包重建：A 归还回调恰被调用一次（实际 8，期望 1）
FAIL line 11133: 整包重建：B 解散路径也恰好归还一次（实际 7，期望 1）
FAIL line 11326: 冷却归还：调用次数（实际 28，期望 1）×4
FAIL line 12520: A1：每个文件对象的簇都在 B10 脚印里（实际 12，期望 0）
```
三类红恰好一一对应上面三条理由：**多出 2 次假脚印**（393 vs 391）、
**重复归还 8/7/28 次**（期望 1）、**A1 缺 12**（活簇被放掉 ⇒ 渗透时已无处可还）。
回退后复跑：`2884 项，0 项失败`，`EXIT=0`。

**另外抓到一个真缺陷（未改，等裁定）**：phase E 在 `return rc` 时**提交点（阶段 D）已经过了**，
而 `txn.c` 的非 TIMEOUT / 非 UNCERTAIN 分支一律把错误记成 `ABORTED`（「确定未生效」）⇒
**已生效的提交被记成没生效**，调用方可能重试 ⇒ 同一改动提交两次。
可复现路径：`host.free_clusters` 在阶段 E 返回错误（分配器拒绝）。
建议修法：阶段 E 不上抛（继续，宁可泄漏旧像簇），或让 `txn.c` 先看 `cres.committed`；
两者都要定「泄漏如何可见」，可能要动公开 stats 字段 ⇒ 我不擅自改，等 Lead 定。

**教训**：§7.14 是「变异体推翻我自己的机理」，这条是「变异体**否掉一个设计提议**」。
两者共同的形态：**改一行、看数字怎么变**，比在注释里论证十行更有力 ——
尤其当提议听起来很合理（「删除路径都走 B10 通道，那 CoW 退役也该走」）时。

### 7.16 2026-11-12 22:5x：**R4 的 Windows 半转绿**（全仓最后一条裁定 FAIL）+ R8-L1 的牙接上

#### (1) R4：replay 移出 `g_stfs_rw_optin`（门禁转 **OK**）

**改前**：重放写在 `if (g_stfs_rw_optin != 0u && rc == STFS_OK)` 里，而该全局默认 0
⇒ **默认（只读）挂载从不重放**，裁定 4 只活在默认关的开关里。

**改法（结构改动，不是挪一行）**：抽两个 static helper，RO/RW/FreeDev 三处共用
- `StfsWinJournalTeardown()`：关 50 句柄（`close_ex` 会解绑 40）+ 释放本层分配的 jctx 块 + 清标志；
  顺带清掉 FreeDev 里**重复嵌套的 `if (opened)`**（Lead 报的那处）；
- `StfsWinReplayOnce()`：计时 + 7 个 diag 键 + fail-closed 判定，返回 0/1；
- 新增**只读路径**：`wire（开日志→绑40→挂钩子）→ replay → teardown`，放在 opt-in 分支**之前**。

**边界（Lead 点出的灾难性回归风险，已处理）**：RO 卷若还没有日志区，`wire` 会走"首挂建头记录"
分支 ⇒ 写盘失败。若照抄"wire 失败即拒挂载"，**每一个 RO 挂载都会挂**。现在的处理是：
`read_only` 为真 ⇒ **可观察降级**（`RoJrnNoLog` 计数 + diag），其余失败仍 fail-closed（`RoJrnFail=1`）；
重放本身失败 ⇒ `RoJrnFail=2` + 拒绝挂载（与 RW 一致）。

**判据（命令 + 输出）**
```
$ python verify/ruling_gates.py
  OK   R4 断电修复（两驱动分开）  Linux: replay 在默认路径 ['linux-driver/stfs_linux_health.c:92']；
                                Windows: replay 在默认路径 windows-driver/stfs_win.c:3479
==== ruling_gates：通过 6，PARTIAL 2，失败 1 ====
```
（剩下的 2 PARTIAL + 1 失败都**不是** R4：R1/R2 缺运行期证据、R1s 端到端泄漏，归库/verify。）

**构建**
```
$ python windows-driver/drvbuild.py --all --no-sign
  [verify] PE32+=True DllChar=0x4160 LoadConfig=0x0 零属性节=无 ⇒ PASS
  SYS = .../stfs.sys  440320 B   rc=0
```

**⚠️ 运行期证据缺（如实标 PARTIAL）**：本机**无 VM**，所以以下三条只有静态/编译证据：
1. RO 卷 + 有日志区 ⇒ 真的重放（`ReplaySeen>0`、`ReplayOk=1`、`RoReplayDone=1`）；
2. RO 卷 + 无日志区 ⇒ `RoJrnNoLog` 递增且**挂载成功**（这是上面那个灾难性回归的正面判据）；
3. `STFS_WIN_TEST_REPLAY_FORCE_BAD` 在 **RO 路径**上 ⇒ `RoJrnFail=2` + 挂载失败。
**缺什么**：一次 guest 内的挂载矩阵（RO/RW × 有/无日志区 × 正常/注入）。没跑过就不写"已验证"。

#### (2) R8-L1 的牙接上了（`selftest_driver_share.py` 从"编译不过"到"真跑 4096 例"）

**改前**：`open-core` 切片在 `stfs_win.c:1010` 调 A0 的 `stfs_win_map_share_flags` 并用
`STFS_SHARE_READ/WRITE/DELETE`，而 `verify/mock_win_driver_share.h` 里**没有**这三个常量与这个函数
⇒ 切片编译失败 ⇒ **R8-L1 的判据从未真正跑过**（牙是哑的）。

**改法**：mock 补上同语义替身（值对齐 `stfs.h` 的 `stfs_share_t`：READ=1<<0/WRITE=1<<1/DELETE=1<<2）；
另外修了 `selftest_driver_share.py` 里一条**假红**判据：它裸搜
`st = STATUS_OBJECT_NAME_INVALID; goto out;`，把**保留设备名**分支（`NUL`/`con.txt`，语义上**就该**回
OBJECT_NAME_INVALID）也算成红 ⇒ 现在只判"命中点附近不是保留名判定"的那些。

**判据（命令 + 输出，"现在是多少"）**
```
$ python verify/selftest_driver_share.py --workdir <dir>
  CHECK PASS t2.matrix_cases   | cases=4096 (need 4096)
  CHECK PASS t2.share_matrix   | mismatches vs oracle=0 (bidirectional share matrix)
  CHECK PASS t11.exactly_one_exclusive | successful opens=1 (must be 1)
  CHECK PASS t11.others_blocked        | violations=7 (must be 7)
  [wire] production paths use the split limits: OK
  [wire] D42 lock domain (lib_lock -> open_lock): OK
  [wire] D43 cleanup delete identity (resolve by subject): OK
  SUMMARY fails=0
  [result] checks=106 fails=0 static_fail=0 run_rc=0
```
⇒ **现在是多少**：106 项检查、**0 失败**、静态判据 0 失败、共享矩阵 **4096 例 / 0 例与独立 oracle 不符**。

**跑法注意（沙箱环境）**：本机 bash 的 IPC 会间歇 `CreateFileMapping Win32 error 5`，
脚本要 `--workdir` 指到工作区（默认临时目录被沙箱拒写），zig 缓存要设
`ZIG_GLOBAL_CACHE_DIR/ZIG_LOCAL_CACHE_DIR`；用 pwsh 跑更稳（见 §7.16 的命令）。

### 7.17 2026-11-12 22:5x：**公开 ABI 收口 10 → 6 站点**（4 处搬完，`alloc_walk` 回调改数组）

#### (1) 可数基线（判据不是印象）

~~~bash
$ python windows-driver/abi_baseline.py --explain
源文件   : F:/Workspace/nxfs-impl-wt-rename/windows-driver/stfs_win.c
符号数   : 3
调用点   : 6
  3  stfs_meta_journal_bind              <-- 等 50（open_ex 内部原子接线后**删**）
  2  stfs_meta_journal_set_commit_hook   <-- 同上
  1  stfs_journal_replay_timed           <-- 等 journal_replay_ex（v1.22.0）
~~~

起点 58 → 36 → 32 → 18 → 16 → 11 → 10 → **6**。
**剩下 6 条没有一条是"还没搬"**：5 条要**删**（分错层，归 50 的 `open_ex` 内部接线）、
1 条等 `replay_ex` 成员。

#### (2) 本轮搬的 4 处

| 站点 | 改成 | 要点 |
| :--- | :--- | :--- |
| `stfs_meta_dir_remove_subject` ×1 | `api->dir_remove_subject(vol, &subj, 0u)` | 40 的实现是 6 参（多 `affected`/`affected_count`），那两个出参在本层**只被清零、从未读过** ⇒ 3 参零行为差；`flags` 必须传 0（保留位，非 0 被拒 INVALID_ARG） |
| `stfs_meta_volume_flush` ×2 | `api->flush_ex(vol, 1u, &fr)` | 出参从 30 的 16 B 换成 API 的 24 B；**逐字段**读 `shards_written`/`device_barrier`（不是按位直传：`device_barrier` 一侧 u32 一侧 u64）；新增 `FlushBytes` 键（30 的 AC-30.19 起 `bytes_flushed` 有真生产者） |
| `stfs_meta_alloc_walk_paged` ×1 | `api->alloc_walk(vol, &opts, &out)` | **回调形态 → 数组形态**，见 (3)(4) |

#### (3) `alloc_walk` 回调改数组的**释放纪律**（本批最容易漏的地方）

条目 `stfs_alloc_entry_t` 是 **64 B/条**，数组**不能放内核栈**（撞 `-Werror=frame-larger-than` 2048 B）
⇒ `ExAllocatePoolWithTag(NonPagedPool)`。**所有出口都必须释放**，本实现有 **5 个**出口：

| # | 出口 | 释放 |
| :-: | :--- | :--- |
| 1 | 池分配失败 | 无需（没拿到） |
| 2 | `alloc_walk` 返回非 OK（真错误） | ✅ 释放后再 `return 1` |
| 3 | 单条登记失败（`WinAllocNoteSpan` 非 OK） | ✅ 释放后再 `return 1` |
| 4 | **`incomplete` 早退**（P0 闸：不 seal、挂载失败） | ✅ **先释放再判 incomplete** —— 顺序刻意如此，否则这条早退就漏一块 NonPagedPool |
| 5 | 正常走完 | ✅ 释放后继续 seal |

**为什么第 4 条要单独说**：早退路径漏 free 是最常见的泄漏形态，而它**只有反复挂载/卸载才暴露**，
单次挂载的判据永远绿。这里的写法是"**先 `ExFreePoolWithTag`，再判 `incomplete` 并 `return 1`**"。

另：`entries` 每页调用前 `RtlZeroMemory`（实现只填 `entry_count` 条，旧页残留会让下一轮读脏条目）。

#### (4) 为什么"只登记**非 FREE** 段"是保守做法（不是偷懒）

API 的 `alloc_walk` 返回的是**全类别**条目（FREE/USED/RESERVED/DELAYED/HELD/BAD），
而分配器要的是"盘上真相里的已用区间"。本层只跳过 `STFS_ALLOC_KIND_FREE`，
**其余一律当已用登记**（`note_extent`）—— 方向是**宁可多占、不可少占**：

> 少报的簇会被分配器当成空闲发出去 ⇒ **不可恢复覆盖**（P0）。
> 多报只是浪费几簇空间，且 `AllocWalkExt`/`AllocWalkClu` 的计数能看出来。

配套：`aggregates_valid` 的位为 0 时**不得**把对应计数当真值（40 只持枚举，free/delayed 是 70 的状态）
⇒ 本层不拿聚合值做任何决策，只把"哪些位可信"累积成 `AllocWalkAggValid` diag。
判据键同步改名：`AllocWalkMaxExtents`（粒度=主体行，**会超发**）→ `AllocWalkMaxEntries`（粒度=条目，不超发）——
**名字跟着语义改**，否则下一个人按旧语义读判据。

#### (5) 判据（命令 + 输出）

~~~bash
$ python windows-driver/abi_baseline.py --explain      # 6 站点 / 3 符号（见上）
$ python verify/ruling_gates.py                        # R4 OK（stfs_win.c:3515 在默认路径）
$ python verify/alloc_truth.py                         # 通过 2，失败 0
$ python windows-driver/drvbuild.py --all --no-sign    # rc=0
  [verify] PE32+=True DllChar=0x4160 LoadConfig=0x0 零属性节=无 ⇒ PASS
  SYS = .../stfs.sys  441344 B
~~~

`alloc_truth` 改前把驱动判 RED（`stfs_win.c:3012` 用了 `alloc_walk` 却同函数不读 `aggregates_valid`）；
补上该纪律后转 **通过 2 / 失败 0**。

#### (6) 一个中途事故（不是本包的，但会误导人）

一次构建 **link FAIL：`undefined symbol: printf`**。源头是 `stfs_meta/txn.o`、`cow.o` 引用了 `printf`
——当时 lib-40 工作区里 `txn.c`/`cow.c` 是**未提交的中间态**。
**编译阶段（`stfs_win.c` → obj 685179 B）一直是过的**，所以本包的改动没被掩盖。
⇒ 排查顺序：**先看是谁的对象在引用那个符号**（扫 `.tmp-*/obj/**/*.o` 里的符号名），别先怀疑自己刚改的 .c。
### 7.16 2026-11-12 22:5x：**「提交已生效却被记成没生效」修好了**（C1 级，Lead 裁定 ①②）

**缺陷**：`cow.c` 阶段 E（提交点之后还旧像）归还失败时 `return rc` ⇒ `txn.c` 把**已生效**的提交
记成 `ABORTED`（「确定未生效」）⇒ 调用方重试 ⇒ 同一改动提交两次。

**修法**：
- ① 阶段 E **不上抛**：失败按「有快照只登记孤儿」同一口径记 `orphan_clusters`（不许静默泄漏，
  也不为内部泄漏动公开的 `stfs_meta_stats_t`）。
- ② `txn.c` 失败分支**先判提交点事实**：成立 ⇒ 终局 `COMMITTED` + `txn_commits += 1`，
  且**不调** `edit_release_mirror_new()`（此刻镜像对象就是刚提交的活像，释放它 = 毁掉刚生效的元数据）。

**② 的第一版是失明的（这条必须记）**：我一开始只看 `cres.committed`，负对照跑出来仍记 ABORTED。
根因：阶段 E 的 `return rc` **没有 `*out = res`**，出参还是调用方 memset 的 0 ⇒「已提交」在出参里
根本看不见。改成 `cres.committed != 0 || ctx->ledger.txn_id != 提交前基值`（总账 txn_id 由提交点
自己推进，失败路径改不掉）。

**判据（注入定向 + 双向负对照）**：
- 注入只让「旧文件对象那一段簇」归还失败（先 `subject_visible_ref` 拿位置再注入；
  一律失败会先在提交点**之前**命中别的 free，那时确实该 ABORTED，验不到阶段 E）。
- 绿：`2899 项检查，0 项失败`，`EXIT=0`。
- M1（只回退①）⇒ 恰红 2 条（`C1① 实际 -20`、`C1③ orphan 未增`），**②仍绿** ⇒ ② 独立有牙；
- M2（①②都回退）⇒ 红 5 条，多出 `C1② 实际 1`、`终局 ABORTED（实际 3，期望 2）`。

**教训**：判据依赖的**出参可能根本没被填**。遇到「防御看起来对、负对照不红」，
先验**判据的输入是否真的存在**，再怀疑防御本身 —— 与 §7.14/§7.15 同族：**先取事实，再论机理**。

### 7.18 2026-11-12 23:2x：`selftest_driver_share` 由**如实红**转绿 —— 是**判据口径修正 + 驱动收口**，不是放宽

**改前状态**：`[wire] FAIL CLEANUP 缺 stfs_meta_dir_remove_subject` / `[wire] FAIL D43 cleanup delete identity`，
`static_fail=1`（verify 把它接进 `gate_all` 时就是"如实红"）。

**为什么红**：两条判据只认**字面量** `stfs_meta_dir_remove_subject(`。而驱动在公开 ABI 收口里已改成
`d->api->dir_remove_subject(d->vol, &f->subject, 0u)` —— 那是**同一个库函数的直接别名**（05 的 `.dir_remove_subject`
就是 `ea_dir_remove_subject` → `stfs_meta_dir_remove_subject`），语义完全等价。

**改法（两件，都不是放宽）**：
1. **判据口径修正**：两条 wire 判据改成"直连包根符号 **或** 公开 ABI 形态"都认，并在注释里写死判据的**被测命题** ——
   「测的是『删除身份必须由库按主体解析』，不是『从哪个名字调』」；
2. **驱动收口**：CLEANUP 确实走按主体删除（`&f->subject` + `flags=0`），`CleanupNameGone` 分支仍在。

**现在的数（"现在是多少"）**
~~~bash
$ python verify/selftest_driver_share.py --workdir <dir>
  CHECK PASS t2.matrix_cases | cases=4096 (need 4096)
  CHECK PASS t2.share_matrix | mismatches vs oracle=0
  [wire] production paths use the split limits: OK
  [wire] D42 lock domain (lib_lock -> open_lock): OK
  [wire] D43 cleanup delete identity (resolve by subject): OK
  [result] checks=106 fails=0 static_fail=0 run_rc=0
~~~

⇒ 106 项 / **0 失败** / 静态 0 失败 / 共享矩阵 4096 例 0 例与独立 oracle 不符。
**注意**：判据放宽会同时放松"必须按主体删"这条 —— 所以上面第 1 条只允许**两种等价形态**，
不允许"按名字删"（`stfs_meta_dir_remove(d->vol, f->dir_parent, f->name` 仍是硬红，见该函数第 213 行）。
### 7.19 2026-11-13 00:1x–00:5x：**v1.23.0 内核表 6 成员落地**（ABI 1.23.0 / 37 成员 / 312 B）+ 顺手抓到一个 **P0 挂载必失败**

#### 做了什么

驱动侧还差 5 笔包内 include（71 处引用）。这批给的是那 5 组各自的**替代入口**，
每组对应一组可数引用 —— 删不掉那组就等于没做：

| 成员 | 清哪组 | 处数 |
| :--- | :--- | :-: |
| `volume_attach_storage` | `storage.h`（驱动原先手写 24 处 `mctx.storage.x`） | 12 |
| `slots_bytes` | `meta.h` 的 `sizeof(stfs_meta_handle_slot_t)` | 15 |
| `meta_mem_plan` | `meta.h` 的 `STFS_META_*_BYTES`（**两个都是带参宏**） | 6 |
| `consts` | 5 个包的 15 个真值 | 15 |
| `blk_alloc_scratch_bytes` / `journal_scratch_bytes` | 70/50 的两个公式 | 4 |

类型：`stfs_kernel_device_t`（= 20 的 `stfs_sp_device_t` 的 64 B 布局镜像 + 4 个 sector-io 回调 + 魔数）、
`stfs_kernel_slot_t`（**不完整类型**）、`stfs_kernel_meta_mem_sizes_t`、`stfs_kernel_consts_t`（15×u32 + struct_size = 64 B）；
公开面尾部追加 `stfs_volume_open_options_t.meta_mem`。

#### 三条设计口径（drv-win 的分界预警 + 我的裁定）

1. **设备描述符必须逐字节同布局**：20 的句柄语义是"指针即句柄"（`(stfs_sp_device_t *)(uintptr_t)device`），
   驱动把自己的描述符地址当 `stfs_handle_t` 交上去，库按**它自己**的结构解引用那块内存。
   差 1 字节 = 库读到野指针，且崩在第一次 I/O、看不出是布局问题 ⇒ 判据是 `SAME_SIZE` + 逐字段 `SAME_OFF`。
2. **槽只给不透明句柄 + 尺寸访问器**：槽是 40 的分配策略（128 B），驱动实测**零处解引用**；
   不完整类型让误用变成**编译错误**，而不是"读到一个我们以为是契约的字段"。
3. **值走结构，公式走函数**：把公式塞进 `consts` = 在 ABI 里存一个**未求值的表达式**，
   调用方还得自己知道怎么求 —— 那就把 70/50/40 的推导规则抄第二遍。
   `consts` 的最大风险（05 顺手写字面量）已变成判据：`test_assembly.c` 逐字段对拍**包宏**。

#### ★ 顺手抓到的 P0：真机挂载现在**必失败**（源码可证，不是"未验证"）

| 位置 | 事实 |
| :--- | :--- |
| `05/assembly.c:429` | `EA_MAIN_BYTES = sizeof(stfs_meta_context_t) + sizeof(ea_host_alloc_ctx_t)` |
| `05/assembly.c:540` | `ctx_size < EA_MAIN_BYTES ⇒ INVALID_ARG` |
| `drv/stfs_win.c:3968`（改前） | `opts.ctx_size = sizeof(d->mctx)` ← **只有 40 上下文本身，恒小至少 16 B** |

⇒ `volume_open` 必返 `INVALID_ARG` ⇒ 驱动映射成 `STATUS_UNRECOGNIZED_VOLUME` ⇒
上层会当"盘不认识"去**格式化/换盘**。

**为什么一直没人发现**：70 项 slice 测试用 **mock 的 API 表**，根本不走 `ea_volume_open`；
Windows 真机运行期本来就在未验证清单里。这是"切片全绿 + 真机路径没跑"的典型盲区。

**修法不是调大数字**：`STFS_WIN_DEV.mctx` 后面紧跟别的字段，05 会在 40 上下文**之后**写宿主通道适配器
⇒ 内嵌缓冲就算尺寸够也会踩掉别的字段。drv-win 改成：查 `library_info.volume_ctx_bytes`（0 或 rc≠OK ⇒
挂载失败，不猜尺寸）→ 池分配 → `ctx_storage/ctx_size` 用它 → `d->vol` 存它 → `slots_attach` 首参也用它
→ **`volume_close` 之后**才释放（40 在 close 里还要用它）。

#### 判据（都跑过，可复核）

| 判据 | 结果 |
| :--- | :--- |
| `05-API装配层/build.py` | **全部通过**（C11 `-Werror` / UEFI freestanding / 三目标库 / C++17 头） |
| `20` / `40` 的 `build.py` | 全部通过（20 含 `-D__KERNEL__ -nostdinc` 正例 + poison 负例；40 容量批次 126/0） |
| 表尺寸 | `sizeof(stfs_kernel_v1_t) == 312`（05 与驱动两侧都钉） |
| `consts` 不是第二份常量 | 逐字段 vs 包宏；**负对照实测**：`sp_device_magic = 0` ⇒ `FAIL test_assembly.c:511`（已还原） |
| 各成员 fail-closed | `struct_size` 不符 ⇒ 拒且**一个字节都不写**（`memcmp`）；`NULL` ⇒ `INVALID_ARG` |
| 驱动 | `drvbuild --all --no-sign`：**OK=70 FAIL=0**、PE32+ **PASS**、`stfs.sys 456704 B`（我独立复跑过，不是转述） |
| 门禁 | `api_coverage` 8/8、缺口 25（A 类 0）；`ruling_gates` 7 通过 / 2 PARTIAL / 0 失败 |

#### 一条诚实边界（我自己写进用例注释了）

我本来想用"门槛拒绝时一个字节都不写"来**单独**判出 `ctx_size` 那道闸门，**实测不成立**：
把第一道门槛从 `EA_MAIN_BYTES` 改成 `sizeof(stfs_meta_context_t)`，用例**仍然全绿** ——
因为 `stfs_ea_host_alloc_install` 里有一道**同阈值**的检查，它在写任何字段之前就返回 `INVALID_ARG`。
两道门槛是**冗余**的（第一道只让错误码指向更准的位置）。所以那条用例现在只声称三件事：
① 需要的尺寸**大于** 40 上下文尺寸；② 给 `sizeof(mctx)` 这种尺寸 ⇒ **挂载失败**；③ 给够尺寸 ⇒ host 通道**真的装上**。
**不能**声称"判出了第一道门槛" —— 那就是假绿。

#### 交接

- 驱动侧**尚未迁移**（5 笔 include 仍在），清单见 `STFS-COORD/13-v1.23.0内核表增量-2026-11-13.md` §4（六组 + 每组验收）；
- `journal.h` 的 `stfs_journal_context_t`/`replay_timing_t` 等 `journal_replay_ex`（本批不做）；
- `stfs_kernel_io_result_t` **故意没做**：唯一那处引用是类型错配（`&vsd` 传给 `uint32_t *sectors_done`，MSVC 只报 C4133）⇒
  改成 `uint32_t sd` 即可，为它镜像 112 B = 为一个 bug 付 ABI 成本。

#### 提交

`26fbfed`（20 的 `format_minor`，R9 前置）/ `25ed8b2`（api 子模块契约）/ `ac3a7db`（05 六个适配器）/
`26135df`（驱动 P0）/ `39315aa`（40 的 R9 第 1-3 步）。

### 7.20 2026-11-13 01:0x–01:2x：**B5 达标（驱动包内 include 5 → 1）** + **R9 整条收口（门禁 8/2/0）**

#### 一、驱动零包内头：5 → 1

四组一起收口，每组都按"归零才删那笔 include"做，机械数逐个数过：

| 组 | 清掉什么 | 怎么清的 |
| :-: | :--- | :--- |
| 1 | `safepath.h` 17 → 2 | `stfs_sp_device_t` → `stfs_kernel_device_t`（64 B 布局镜像）+ 三个回调换类型 + 三个常量走 `consts` |
| 2 | `storage.h` 12 → 0 | `volume_attach_storage(ctx, &st_cfg)` 替掉 24 处手写；host 五项回调搬进 `st_cfg.host` |
| 3 | `meta.h` 9 写 + 6 公式 | `opts.meta_mem` + `ktbl.meta_mem_plan(cs, &sz)`（尺寸先问库，任一为 0 即 fail-closed） |
| 4 | `meta.h` 15 槽 + 1 常量 | `ktbl.slots_bytes()` + `stfs_kernel_slot_t`（**不透明**，一处都没解引用） |
| 5 | `journal.h` 7 常量 | 两个公式走表函数，五个真值走 `consts` |
| 6 | `stfs_block_alloc.h` 5 常量 | 同上 ⇒ **include 已删** |

收尾三件：`d->mctx` → `void *`（驱动不再读 40 上下文任何字段）、host 回调改走 `opts.host_alloc`、
`st_handle` 改从 `volume_state.storage_handle` 取（注释写死它只喂 `smart_poll`/`cluster_is_bad`）。

**结果**：`OK=70 FAIL=0 / PE32+ PASS / stfs.sys 460800 B / slice checks=106 fails=0`（4096 例矩阵）。
**剩 1 笔 = `journal.h`**（`stfs_journal_context_t` / `stfs_replay_timing_t`），前提是 `journal_replay_ex` —— 已登记债务。

#### 二、R9 整条收口（格式面 → 写侧 → 读侧 → 门禁）

- **格式面**：总账尾部保留位 `reserved1` → `format_minor`（偏移 96、结构仍 104 B、CRC 覆盖不变）；
  行结构 `reserved0/1` → `parent_folder_id/attrs_slot`（偏移与宽度未动）。旧卷读到 0 = LEGACY 是**确定答案**。
- **写侧**：`cow.c` 的 `stfs_meta_subject_reverse_ptr_set()` 是**唯一实现**，`cow.c` 建行处是**唯一填充点**（带 `kind == OBJ_FILE` 守卫）；
  `file.c` CREATE 与 `dir.c` **两条**改名路径都传/更新 `owner_a/owner_b`。
- **读侧**：`stfs_meta_file_query_by_id()`，门控 `format_minor < REVERSE_PTR ⇒ NOT_SUPPORTED` **先于一切查找**。
- **门禁**：`verify/ruling_gates.py` 的 R9 从"只活在文档里"转 **OK** ⇒ **通过 8 / PARTIAL 2 / 失败 0**（此前 7/2/1）。

**两条负对照都真咬**：N1（注掉行填充）⇒ 16 项失败；N2（注掉门控）⇒ 1 项失败（旧卷从 NOT_SUPPORTED 变 -40）。

#### 三、这一轮最值钱的三条"取证教训"（都不是代码）

1. **"只读第一块"会伪装成"写侧丢条目"**。R9-B 第一版对刚建的文件返 NOT_FOUND，取证显示"行在、名不在"，
   看起来像 create 丢条目。真相是**目录条目会链化**（`dir.c::ensure_room`），新条目在后面的块里，
   而取证用的 `subject_read` 与查询都只读了块 0。⇒ 修法是遍历整条块链 + 4096 硬上界；
   **create / 回收站语义一个字都没错**。
2. **"CPU 低 ⇒ 在等锁"是我给错的方向**。`pack_e2e --members 1000` 卡住，我用"36 s CPU"猜死锁；
   verify 用 `faulthandler` 抓到卡点在 `subprocess.run(stfs_use.exe)` —— 干活的是子进程。
   实测每成员 0.12→0.22 s（**超线性**）⇒ 1000 成员外推 8–15 min，而门禁 `timeout=600` ⇒ 必然超时。
   **更要紧：它 n≥100 就已经真红**（`压实触发 truncate，close 提交失败 rc=-6 = CORRUPT`）⇒ 放开时间也不会绿。
3. **判据自检的"正例"长期假绿**：`api_coverage --self-test` 的正例用了空基线（`base_text="0"`），
   等于"拿一个永远成立的输入证明判据能绿"—— 同义反复。它从基线第一次有具名缺口起就没绿过，混在一堆 OK 里没人当回事。

#### 四、契约增量（v1.23.0 又追加两项）

- `stfs_host_alloc_fns_t` 尾部追加 `space_used` / `query_states`（**加性**，旧 `struct_size` 照收；
  NULL = "不知道"，不是"零已用/全空闲"）。这条是 `meta.h` 能删的最后一笔 ——
  这两个事实只有分配器自己知道，而集成层正是持有它的那一层。
- `stfs_kernel_volume_state_t` 追加 `cluster_count`（u64，**不能**塞 u32：16 TiB/4 KiB = 4.3e9 簇）与
  `storage_handle`（30 句柄，喂 `smart_poll`/`cluster_is_bad`）。
- 顺带修一个真 bug：驱动把 `&vsd`（`stfs_st_io_result_t *`）传给 `uint32_t *sectors_done` 形参，
  MSVC 只报 C4133 警告所以一直绿 ⇒ 改成 `uint32_t sd`，**没有**为一个 bug 去镜像 112 B 的 io_result。

#### 五、裁定：冷却阈值从 **API** 进（v1.24.0）
`stfs_defrag_options_t` 尾部追加 `idle_threshold_ms` / `usage_threshold_permille`。
理由：70 的口径已定"阈值 0 ⇒ BADARG，不想冷却的调用方走不带闸门的入口"⇒ 阈值是**调用方意图**；
从宿主配置来会让同一句调用在不同机器上行为不同，而调用方看不见自己踩了哪档（"把策略当用户意图"，同 `INIT_TABLES` 那次）。
⇒ `stfs_defrag_block_cooled` 的接线**等 v1.24.0**；本批只接 `_footprinted`（05 的 `ea_defrag` 执行分支）。

#### 六、提交
`90285bd`（驱动 B5）/ `81a74e4`+`cf0b586`（storage_handle）/ `3c14494`+`e3a8fa2`（host 可选回报）/
`e092e7c`（R9 批 B）/ `f8d99cf`（60 接线 + 21 条缺口登记）/ `7461c26`（surface 台账）。
### 7.21 2026-11-13 01:5x–02:0x：**P1 定死根因并修好（端到端转绿）** + 「错误码当控制流」清掉

#### 一、P1：枚举把「目录块主体」当成了目录

**现象**：``pack_e2e --members 100`` 在"压实后关闭"报 ``close(提交) 失败 rc=-6``（CORRUPT），
且**同一镜像再跑一次 rc=0**、盘上成员全部可读 ⇒ 看起来像"活干完的误报"。

**定位过程（三轮，每轮都在缩小范围）**：
1. 给 40 的 7 个源加 ``STFS_RET_CORRUPT`` 宏（默认关）⇒ 第一次 trace 到 ``dir.c:313``；
2. 那处把 ``dir_chain_manifest()`` 的四种 −1 合成一个 CORRUPT ⇒ 先把错误码细分（**这本身是独立缺陷**），
   结果 trace 变成"一条都没有" —— 因为返回值变成了三元/强转形态，**宏没覆盖**；
3. 补齐三元/强转形态（``STFS_CORRUPT_CODE()`` 逗号表达式）⇒ trace 到 ``dir.c:162``，并打出 6 个值。

**根因（算术可证，不需要再插桩）**：
``dir_chunk_subject()`` 给块主体 ``a += 2^62``（``EXT_SUBJECT_BASE``），而"扫主体表找目录"的枚举
**只按 ``kind == FOLDER_LOG`` 过滤** ⇒ 块主体（kind 相同、只差 a 的高位与 b）被当成目录 ⇒
再算一次 2^62 得到 ``0x8000000000000001`` 这个**不存在的主体** ⇒ ``SUBJECT_UNKNOWN`` ⇒ 判"链中途断了"。
实测逐位对上：``start(a=0x4000000000000001 b=15)`` ⇒ ``cur(a=0x8000000000000001 b=16)``。

**为什么它解释了全部现象**：≥65 成员 ⇒ 目录链到第 2 块（**首次出现块主体**）⇒ 一被当目录就假 CORRUPT；
第二跑没有候选 ⇒ 不扫这些行 ⇒ rc=0；成员数据当然没坏（坏的是**枚举口径**）。

**修法**：``meta_internal.h`` 新增唯一谓词 ``stfs_meta_dir_row_is_directory()``
（``kind == FOLDER_LOG && obj_clusters != 0 && subject.a < EXT_SUBJECT_BASE``），
接线两处：``dir_walk_entries``（回收站/整树共用）与 ``file_close`` 的收纳枚举（P1 直接触发点）。
注释写清"为什么块主体能混进来"+ 那条算术 —— 否则下一个人会以为这条谓词是多余防御。

**判据（这次真能红）**：旧用例"边建边关"是**空转**的（每次 close 当场收纳 ⇒ 目录永远长不到第 2 块）；
改成"**先不装 pack_scratch 建满 65 个 → 再装缓冲建+关第 66 个**" ⇒
负对照（谓词不判 2^62 位）红在 ``FAIL line 13486``，实际 −6、期望 0 ⇒ **红的就是那个 −6**。
**"判据形状错了 ≠ 判据没牙"** —— 这条比修好 bug 更值得记。

**端到端**：``pack_e2e --members 100`` ⇒ **失败 0 项**（``space_used 372 → 236``、省 136 簇、
``④ 盘上 pack 2 == stat 互异 first_blk 2`` 也一起转绿）。40 套件 **3068 项 0 失败**。

#### 二、顺带清掉「错误码当控制流」

``ledger.c`` 的 ``led_ext_crosscheck`` 用 ``STFS_ERR_CORRUPT`` 表示"这个扩展槽属于别的代，换下一个"。
三层后果：CORRUPT 被当控制流 / 每轮提交吞两次假 CORRUPT / **诊断设施被噪音淹没**（这次定位差点被它盖掉真信号）。

改成 **int 三态**（不新增 API 错误码 —— 那不是对外语义）：``0 = 匹配`` / ``1 = 别的代（换槽）`` /
``<0 = 真错误``（扩展记录自相矛盾）；最后无槽匹配时上浮 ``real_err`` 而不是笼统码。
**判据**：带 ``-DSTFS_META_TRACE_CORRUPT`` 跑 n=65 ⇒ ``[CORRUPT]`` 行数 = **0**（原来每轮两条）；
``pack_e2e`` 仍 **0 项失败**。

#### 三、一条长期纪律（本轮产出）

> **任何"用错误码表达正常分支"的地方，都在给下一次定位埋噪音。**
> 三态返回是最便宜的解法；用 ``quiet`` 参数把码藏起来是盖问题，不是解决。

#### 四、提交
``28e0268``（P1 根因修复）/ ``a64e257``（三态改造）/ ``dbfd4dd``（ABI 1.23.0 -> 1.24.0）。




## 8. 2026-11-13 05:4x · B2b–B5 收口（四段式）

### 为什么做
B2b–B5 卡住的不是「写不出来」，是**能力造好了但门没开**：驱动侧还伸手进包内头（B5 面）、
内核子表还没成为唯一通道（B2b 面）、05 的适配器缺一半（B3 面）、门禁里 151 笔 C 内部面债务
没人认领（B5 面）。更硬的一条：**普查 145 个 NOT_SUPPORTED 站点后确认，真正属于「造好了没接线」
的只有 6 条（A 类）**，其余约 210 条是设计如此的诚实降级 —— 不把这个分清，就会去修不该修的东西。

### 怎么做的
- **B2b**：内核子表长到 **39 成员（328 B / ABI 1.25.0）**，本次新增第 39 个
  `journal_region_set_from_geometry_ex`（A1 按区降级的接线口，形态照 `journal_replay`：
  不透明 `jctx_mem + jctx_bytes`，尺寸由分配它的人给）。
- **B3**：05 补齐适配器 —— kernel 表生产者（39/39）、脚印回读端（`chain_read`/`pending_scan`/`gaps`）、
  渗透桥（`ea_pen_read`/`ea_pen_note`/`stfs_ea_penetrate_step`）。
- **B4**：驱动把自己的 journal 路径全部改走内核表；两处挂载（RW/RO）都接上**几何登记**
  （在 `StfsWinJournalWire()` 内部、`journal_open_ex` 之后、replay 之前 —— 一处覆盖两条路）。
- **B5**：C 内部面债务 **151 → 0**（判长期给实质理由 / 真收窄进内部头 / 真接线三条路），
  并新增两条机械判据：`driver_no_pkg_includes`（驱动零包内头，按 include **落点目录**判）、
  `ktbl_members`（39 成员三方相等 + 两个负对照）。

### 怎么证明它对了
- `header_surface` **7 项全绿、C 债务 0**；`wired_consumer` **94/94 棘轮**；`api_coverage` 8/8。
- `ktbl_members`：`stfs.h` 成员 / 驱动 NULL 单 / `EXPECTED=39` 三方相等；负对照两个都红。
- `driver_no_pkg_includes`：负对照（往驱动放一个引 `meta.h`+`journal.h` 的探针）**FAIL 2 处并点名包目录**，删掉回 OK。
- 驱动两种模式都编过：老路径 473088 B、水泥 489984 B，PE32+ PASS；ABI 变更后 05 全套通过。
- `adversarial_e2e` **66/0**、`d0_discard_probe` **25/0**、`pack_e2e --members 100` 0 失败、
  20/30/60 冻结核验通过、40 两档 3149/0。

### 下一步给谁
- **`chain_e2e` 的真缺陷（40 写路径「分配了没写」）→ lib-40**：判据不改，修好后 132 轮应得 `runs≈132`。
- **R1/R2 PARTIAL → 真机**：R2 已加 `smart_poll_ms` 模块参数，三步 `dmesg` 计数（0→1→1）是唯一判据。
- **`carrier_matrix` → 需 QEMU**；`pack_e2e --members 1000` 属超时（门禁自标非红）。
- **`width_audit` 1 处（`cement/…root_left`）→ 水泥侧**：改宽度或写明确理由（本仓不动 `cement/`）。
- **A1-Windows 真机验证**：等水泥的 presence（已有具名卷 FDO + MountMgr 建出 Volume GUID）落地后可踹门。

## 9. 2026-11-13 09:5x · 写放大/长链追查收口（四段式）

### 为什么做
`chain_e2e` 追一条「映射块不可读」，从「一簇被写 9 次」一路挖到**追加快路从未生效**。
最初以为只是性能问题，结果是**三层静默叠加**：校验自己写坏数据、快路把真失败当“不适用”、调用方只认 `applied` 不认 `rc`。

### 怎么做的（七个缺陷，逐个用数据定位）

| # | 缺陷 | 定位手段 | 状态 |
| :-: | :--- | :--- | :--- |
| ① | 30 批量写**跨数据段**（假设簇号线性）⇒ 写坏/读错 | 独立探针（`first=7830` 边界，写 rc=0 但读回 -6） | ✅ 按段切分 |
| ② | `file_block_fill` 分段写 ⇒ 每段整簇 RMW（**9× 写放大**） | 逐字节 diff（每版 +516 B，从 0 单向增长） | ✅ 整块合并写（9→2） |
| ③ | **§K-1b 读回 `dst/src` 传反** ⇒ 每轮把块头**清零**再判定 | `[FAST] bail site=write-count-mismatch` 12/12 稳定复现 | ✅ 一行参数 |
| ④ | `applied=0` 吞掉 `CORRUPT`/`INTEGRITY` | 读调用点 `if (applied) return rc;` | ✅ 三分法 + 白名单 |
| ⑤ | `cluster_reads/writes` 口径误导（**既不是簇数也不是调用数**） | 30 侧查实现 + 实测三组 | ✅ 加 `clusters_*_total` |
| ⑥ | **卷接近满时 `rm` 也 `NO_SPACE`**（删不掉 ⇒ 腾不出空间） | 对照：5.1% 全失败 / 6.9% 全成功 | ⬜ 修复中（EMERGENCY 旁路） |
| ⑦ | `MIN_WANT=32` 让**单簇映射块吃掉 32 簇** | 每轮吃两口洞的算术 | ⬜ 只记账（参数待议） |

### 怎么证明它对了

- **`chain_e2e` 转绿**：`144/144` 写完、**`runs=132`**、逐字节/CRC 全对、**两次连跑逐字相同**（CRC `74b7ae1f`）；
- `runs ≥ 128` 与 `DEFAULT_FLOOR=128` **一字未动**；改的只是输入规模（132→144，用例头写清了「保留线恒定吃 11 段」的算术）；
- 快路生效的间接证据：`runs ≈ 轮数`（走重排时 runs 会塌回 1~19）；
- 30 的判据**改前先红**（10 项有失败 → 修后 14 项全过），变异体 4 条真红；
- 40 自测两档 3239/0；新增判据全部带变异体（§K-1b 的牙、三分法上浮、守恒断言、边界簇选点）。

### 下一步给谁

- **`0xAA` 复验 → lib-40**：证明修好的 §K-1b **真能**抓到「写调用说 OK、盘上没有」（它在此之前从未真正验过盘）；
- **「卷满 rm」死锁 → lib-40**：四窗口 `enter/exit` + EMERGENCY 借用（≤32 簇、可见计数），判据 a/b/d；
- **`MIN_WANT` → 待议**：小对象在碎片卷上的放置代价，属参数评估，不与本条混；
- **门禁最终快照 → Lead**：两件做完后一次跑完，作为本批权威记录。

### 一条方法论（今天最值钱的产出）

> **三层静默叠加 = 看起来一切正常。** 校验自己写坏数据、失败被降级成“不适用”、调用方不看返回码 ——
> 任何一层单独存在都会被立刻发现；三层叠起来，表现只是“慢一点、占空间多一点”。

配套的三条观察纪律（已写进 `GATE-ROSTER §2.15/§2.16`）：
1. **不许对正在被用的东西动手**（截断 PROGRESS / 删运行中日志 / 门禁跑时改源码，今天各犯一次）；
2. **报结果前先报工具新鲜度 + `-D` 构建 rc + 两档自测**（两次栽在“被测物与结论不同源”）；
3. **测试脚本的摘要 ≠ 原始输出**（`chain_e2e` 只打印失败步骤的 stderr）。

## 10. 2026-11-13 11:3x · 本批收口状态与欠账清单（交接用）

### 已闭环（有证据）

| 项 | 证据 |
| :--- | :--- |
| B2b `stfs_kernel_v1_t` | `ktbl_members` 39 成员三方相等 |
| B3 05 适配器 | `api_coverage` 8/8；`array_out_contract` PASS（3 档位 + 哨兵） |
| B5 驱动零包内头 | `driver_no_pkg_includes` 包内头 0 处 |
| B5 驱动可构建 | `stfs.sys` 475,136 B / `stfs_cement.sys` 504,832 B，PE32+ 双 PASS |
| 长链 `chain_e2e` | 144/144、`runs=132`、逐字节/CRC 全对、两次连跑逐字相同 |
| 30 / 50 / 70 包 | 1242/0、1299/0、全通过 |
| 40 包 | 3259/0 + 1 PENDING（§K-1g） |

### 门禁权威快照（119 步：通过 112 / 失败 7）

七条红全部 triage（详见 `GATE-ROSTER §2.18`）：
- 环境 2 条：`ruling_gates` 2 PARTIAL（需真机）、`carrier_matrix`（需 QEMU）；
- 假红 2 条（已修）：mutate 刷新 mtime 导致工具新鲜度误报（`2379ba1` 恢复时间戳）；
- 瞬态 1 条：`驱动零包内头`（水泥侧并发提交，单跑 OK）；
- 存量欠账 2 条：`40 mutate` 3 条未抓到（§K-1h）；`50 mutate` 基线缺符号（已修 `4503ee8`，34/34 漏 0）。

### 未完成项（已写到「下一步动手即可」）

**① 卷满 rm 死锁的窗口接线（§15）**
```
现状：借用通道已就绪且惰性（344927f：depth + 三计数 + BORROW_MAX=32 + 闸门三元；enter/exit 零调用点）；
      另有 5acee7c 的 release_exit_underflow 留痕。
待做：四处窗口各包 enter/exit（单出口，出口断言 depth == mark）：
  dir.c:947 stfs_meta_dir_remove / dir.c:1729 dir_recycle_purge_one /
  dir.c:1844 stfs_meta_recycle_sweep / file.c:6868 stfs_meta_file_truncate
判据：a 卷填到 free<5% 时 rm 必须 rc=0（变异体 EMERGENCY→NORMAL 必红）；
      d① 普通写后 emergency_allocs_for_release==0 且 release_exit_underflow==0；
      d② rm 期间 emergency_allocs_for_release >= 1；
      c 只打印 freed/borrowed（复用现有计数 + alloc info 前后 used 差），不判红。
纪律：四窗口必须同一次落（部分窗口 = 分配行为随调用序不同 = 最危险中间态）。
```

**② 40 mutate 的 3 条存量覆盖缺口（§K-1h）**：不许为变绿补测试，先决定每条该有什么断言。

**③ MIN_WANT=32 让单簇映射块吃掉 32 簇（§16）**：参数评估单列。

**④ §K-1g 的 PENDING**：§K-1b 的牙（写入静默失败时必须判 CORRUPT 并被三分法上浮）尚未在夹具里证明；
CLI 侧已证「写成功时不误报」（plan==commit、applied=1、lastb 合理）。

### 10.1 更新（2026-11-13 16:0x）· ③ 已收口；剩余欠账清单

**③ 卷满 rm 死锁：已修并证明**
```
四处释放窗口（rm / purge_one / sweep / truncate）以「public 包装 + static impl」接上（函数体零改动）：
  mark = depth; enter(); impl(); exit(); 断言 depth == mark（不等 ⇒ CORRUPT，不把常驻窗口留在上下文里）
判据：a 满卷（free<5%）rm 必须成功 ✓（借用 4 簇，97% 时实测 rc=0）
      d① 满卷普通写必须 NO_SPACE ✓（不借，rc=-70）
      d② rm 期间 allocs>=1 ✓（allocs=3 / clusters=4）
      c  只打印 borrowed，不判红 ✓
变异体：EMERGENCY→NORMAL ⇒ a 红（line 15250）；拆掉 depth>0 ⇒ d① 红（line 15217/15218，allocs=34）
回归：30 全通过、70 全通过、40=3272/0+1P、chain_e2e 144/144 runs=145 逐字节+CRC(74b7ae1f) 一致
```
**注意**：`runs` 132→145 是**碎石化准备阶段**（大量 rm/purge）受窗口影响的**间接**结果；
已连跑两轮复核**两次逐字相同** ⇒ 确定性仍成立；数据面 CRC 与改动前同值。

**剩余欠账（都有 owner 与判据形状）**

| 欠账 | owner | 做法 |
| :--- | :--- | :--- |
| `§K-1h` 三条覆盖缺口（对象头 CRC / needs_rescan / v1 链闸门） | lib-40 | 按 `§2.21`：先问「什么输入下好实现与坏实现会给出不同结果」，再写断言；每条都要有变异体 |
| `§K-1g` K1B 的牙（注入未命中末块） | lib-40 | 同一卷快照+恢复两相；完成后删 PENDING |
| `MIN_WANT=32` 单簇映射块吃 32 簇 | 待议 | 参数评估，单列；动它要配「浪费簇数上界」判据 |
| `ruling_gates` 2 PARTIAL / `carrier_matrix` | 环境 | 需真机 / QEMU；按 PARTIAL 如实报 |

### 10.2 2026-11-13 17:2x · 目标达成的证据实物（四条硬判据，刚重跑）

| 判据 | 命令 | 结果 |
| :--- | :--- | :--- |
| B2b 内核表 | `verify/ktbl_members.py` | **OK**（单子与成员表一一对应，EXPECTED 三处相等；负对照通过） |
| B5 驱动零包内头 | `verify/driver_no_pkg_includes.py` | **OK**（包内头 0 处；只引 ABI 头/自己的头/水泥契约） |
| B3 05 适配器覆盖 | `verify/api_coverage.py` | **通过 8 / 失败 0**（④ 缺口棘轮无新增；④b 基线跟收口） |
| 公开面收窄 | `verify/header_surface.py` | **通过 7 / 失败 0**（B 登记簿/C 台账无死行） |

配套：
- 驱动双模式构建：`stfs.sys` 475,136 B / `stfs_cement.sys` 504,832 B，PE32+ 双 PASS；
- 权威门禁 v7：**117/119**（唯一红 `ruling_gates` 2 PARTIAL = 需真机；1 超时 `pack_e2e`）；
- 长链：`chain_e2e` 144/144、runs=145（两次同值）、CRC `74b7ae1f`；
- 包：30 全通过、40 3280/0+1P（mutate 15/15）、50 1299/0、70 全通过。

**仍然未完成（都在 §10.1 有 owner 与判据形状）**：
1. `§K-1g` K1B 的牙（现在我们只能证明“写成功时不误报”，还没证明“写失败时必报”）；
2. `pack_e2e` 1000 成员超时（`§2.23` 已量化：夹具每成员一次进程+一次挂载 ⇒ 超线性；修夹具不是压产品）；
3. `MIN_WANT=32` 的浪费（参数评估）；
4. 两条环境红（真机 / QEMU）。

### 10.3 2026-11-13 18:3x · **§K-1g 挖出的真缺陷：快路把 CORRUPT 静默吞掉**

「K1B 的牙」本意是证明「回读能开火」。取证到一半发现：**回读根本没机会执行**。

**实测链条**（决定性读数 `bail_rc=-6`、注入 LBA == L1 簇 LBA）：
```
快路进入 → 分配 → 段合并(nn=9) → 写末块 → 30 返回 STFS_ERR_CORRUPT(-6)
→ file.c:5706-5709  if (rc != STFS_OK) { release_segs(...); return STFS_OK; }
   ⇒ CORRUPT 被静默吞掉、按 OK 退让 → 调用点拿不到错 → 转整链重排 → 追加“成功”(rc=0)
```

**性质**：这正是三分法白名单要消灭的行为 ——
`CORRUPT` / `INTEGRITY_UNCERTAIN` / 未知 **必须上浮**，因为换路会**写出第二份真相**。
而当天的白名单只接到了**调用点**（6034），**没接到快路内部的这处退让** ⇒ 白名单漏了一个入口。

**修法**：同文件同形状的两处退让（写块 / 映射发射）都改成三分法：
```c
if (rc == STFS_ERR_NO_SPACE || rc == STFS_ERR_BUFFER_TOO_SMALL) return STFS_OK;  /* 良性退让 */
return rc;                                                                      /* 其余上浮 */
```

**修后实测**：`rc=-6`（不再 0）、`extents` 原封不动 8/258（不再 1/290 重排）⇒ 没有第二份真相。

**判据形态（已裁定）**：
```
① 响亮：rc == CORRUPT                        （改前 rc=0）
③ 不重排：extents 原封不动                    （改前 1/290）
② 检出点 ∈ {bail-write, write-count-mismatch} —— **集合封闭**，两条都是合法检出点
   为什么不做成“必须 §K-1b”：那会把实现细节钉死；要守的性质是“必须由某处响亮检出且不得重排”
```

**同时记一条欠账**（不许假装覆盖）：「**§K-1b 回读作为唯一检出点**」仍未被单独覆盖 ——
现夹具只能造出「30 的写校验先开火」的场景；要覆盖它需要装置层造出「写成功但盘上仍缺失且 30 不报」。

### 10.4 2026-11-13 20:3x · `pack_e2e` 批处理试验：**工具能力保留、夹具改动撤回**

**做了什么**：为消灭 `--members 1000` 超时，给 `stfs_use` 加 `batch`（一次挂载执行脚本里的多条操作，`63a1eb3`），
并把 `pack_e2e` 的写侧/stat/读回都改成批处理。

**实测收益**：`--members 1000` 从 **900s 超时 → 45s**；`--members 200` 从 63s → 38s 全绿。

**为什么还是撤回了夹具改动**（`git checkout -- verify/pack_e2e.py`）：
```
① 我的读回判据写松了：getfile 失败时输出文件不存在，而我读的是固定路径 back_XXXXX.bin
   （上一轮剩下的、从不清理）⇒ 内容相同 ⇒ 比对通过 ⇒ **假绿**。
② 把成员分到子目录后，1000 个里恰好 1 个（某目录的最后一个成员）稳定 stat NOT_FOUND，
   两次连跑同一下标 ⇒ 可能是打包/目录边界的真问题，但证据链还不干净。
```
**结论**：宁可没有这次优化，也不在树里留**半验证**的东西。

**附带挖到的产品问题**（记 `GATE-ROSTER §2.25`）：
```
单进程跑到第 64 个操作起全部 rc=1 —— 正好 USE_SLOT_CAP=64。
根因：path_resolve() 每解析一个路径就 dir_open_child() 一个目录句柄且不归还；
      40/meta.h 里 dir_close 的注释自述「长驻挂载慢性槽泄漏」。
老跑法「一次一进程」把它藏进进程退出；批处理照出来了。
影响面：长驻挂载（驱动/常驻服务）—— 正是 B5/B6 的运行形态。
```

**下一步（已定，未做）**：先修产品侧槽泄漏（中转目录句柄下降后归还 + 调用点用完 `stfs_meta_dir_close`），
再重做夹具批处理，并且**读回前必须删 `back_*.bin`**（或每轮新临时目录）。

### 10.5 2026-11-13 21:4x · **最终状态：门禁 118/119，零超时，唯一红是环境**

| 项 | 结果 |
| :--- | :--- |
| 门禁（权威 v9，HEAD 全程 3781b4e） | **通过 118 / 超时 0 / 失败 1** |
| 唯一红 | `ruling_gates` 2 PARTIAL —— 需真机（卷/驱动）证据 |
| 被跳过（无证据） | 4 类 `--skip-vm/arm/drv/physdisk` |
| B2b 内核表 | `ktbl_members` OK（三处相等 + 负对照） |
| B3 05 适配器 | `api_coverage` 8-0、`header_surface` 7-0 |
| B5 驱动 | 包内头 0 处；双模式 475,136 / 504,832 B，PE32+ 双 PASS |
| 长链 | `chain_e2e` 144/144、runs=145（两次同值）、CRC 74b7ae1f |
| 30 / 40 / 50 / 70 | 全通过 / **3283-0-0 PENDING** / 1299-0 / 全通过 |
| 40 mutate | 15/15 漏 0 |
| pack_e2e 1000 成员 | **OK 855.2s**（改前 900s 超时） |

**今天修掉的真缺陷（6 个）**
```
1. 30 批量读写跨数据段（按段切分）
2. file_block_fill 分段写触发整簇 RMW（9→2，写事件 193→63）
3. §K-1b 回读 dst/src 传反（今天所有现象的根因）
4. 快路吞掉 CORRUPT（白名单只接到调用点，漏了内部两处退让）
5. 卷满 rm 死锁（四窗口接释放窗口，借用上限 32 簇、实测只借 4 簇）
6. 工具侧目录句柄泄漏（path_resolve 不归还；单进程第 64 个操作起全错）
```

**今天消掉的假红（4 类）**
```
· pack_e2e 工具陈旧 ← mutate 刷 mtime（五个包各一份 mutate.py，恢复时连 mtime 一起还原）
· wired_consumer / header_surface ← enter/exit 声明错放在公开头（移到内部头）
· 40 mutate 3 条 ← **变异装置**缺陷（死存储靶 + 锚点漂移），不是覆盖缺口
· 驱动零包内头 ← 内联判据不认水泥契约头（与独立判据口径不一致）
```

**口径（写死，防夸大）**：可以说「**代码面 0 红、0 超时**」；
**不许说「门禁全绿」** —— 带 `--skip-*` 只能是 PARTIAL，且 `ruling_gates` 仍 PARTIAL（需真机）。

### 10.6 2026-11-14 16:5x · 今日状态（门禁 v11 + 驱动线）

**门禁（快照 v11，只带 `--skip-drv`）**：
```
共 123 步：通过 122，超时 0，失败 1
FAIL ruling_gates（R1 标记过期 + R2 需 Linux 运行期证据）
```
三个曾经被跳过的步**现在都有证据**（这是今天最大的结构进步）：
| 步 | 结果 |
| :--- | :--- |
| `vm_smoke.py` 真固件冒烟 | OK 63.2 s（修了 UEFI 探针的真回归：`stfs_extent_t` → `stfs_reclaim_extent_t`） |
| `vm_arm.py` aarch64 弱内存序 | OK 1038.4 s（修的是夹具：等哨兵而不是傻等 30 s） |
| `selftest_physdisk.ps1` | OK pass=26 fail=0（它本来就离线，不需要真盘） |

**驱动线（`driver_e2e`，仍 `--skip-drv`）**：
```
① 已定性：客机 BSOD 0xCA = PNP_DETECTED_FATAL_ERROR / Invalid PDO（kd 解 dump 得出）
② 已定位：stfs_win.c:6779 `p->Pdo = d->real_device` 把真实分区设备当 PDO 用
③ 已修两轮（BusRelations 白名单 + PDO 分型 + 不变量守卫），**仍复现**
④ 三处修法的计数（ProvBusRelSkip/ProvPdoFix/ProvInvRelBad）**全 0** ⇒ 它们不在崩溃路径上
⑤ 现况：客机 agent 早期 rc=1（唯一 exit 1 = 取件校验失败），且**清单与 serve/ 的 sha256 完全一致**
   ⇒ 需要在客机侧加“哪个文件校验失败”的日志才能继续；我的三条嫌疑（我的改动/端口/驱动 trace）已全部排除
```

**今天修掉的真缺陷（累计 6 个 + 1 个待完成）**：
```
1. 30 批量读写跨数据段            4. 快路吞掉 CORRUPT（白名单漏接内部退让）
2. file_block_fill 整簇 RMW        5. 卷满 rm 死锁（四窗口 + 借用 32 簇上限）
3. §K-1b 回读 dst/src 传反         6. 工具侧目录句柄泄漏（单进程 64 操作即崩）
待完成：驱动 0xCA（Invalid PDO）—— 已定位到行、已修两轮、仍复现
```

### 10.7 2026-11-14 20:2x · 本批**收口终稿**（谁接手都从这里看）

**门禁（权威 v11，`--skip-drv`）**：`共 123 步：通过 122，超时 0，失败 1`
- 唯一红：`ruling_gates` —— R1 标记过期（充分性已由 R1s 端到端证明）+ R2 需 Linux 运行期证据；
- 唯一 skip：`driver_e2e`（理由见下，**跑过、崩过、定位到两条语句之间**）。

**今天新解锁的三步（此前一直被跳）**：
| 步 | 结果 |
| :--- | :--- |
| `vm_smoke.py` 真固件冒烟 | OK 63.2 s（修了 UEFI 探针的真回归 `stfs_extent_t`→`stfs_reclaim_extent_t`） |
| `vm_arm.py` aarch64 弱内存序 | OK 1038.4 s（修的是夹具：等哨兵，不是傻等 30 s） |
| `selftest_physdisk.ps1` | OK pass=26 fail=0（本就离线，不需要真盘） |

**今天修掉的真缺陷（6 个）**：
```
1. 30 批量读写跨数据段（按段切分）
2. file_block_fill 分段写触发整簇 RMW（9→2，写事件 193→63）
3. §K-1b 回读 dst/src 传反（当天所有现象的根因）
4. 快路吞掉 CORRUPT（三分法白名单只接调用点，漏内部两处退让）
5. 卷满 rm 死锁（四窗口接释放窗口，借用上限 32 簇、实测只借 4 簇）
6. 工具侧目录句柄泄漏（path_resolve 不归还；单进程第 64 个操作起全错）
```

**驱动 0xCA 欠账（GATE-ROSTER §2.30，证据链完整）**：
```
定性 0xCA = PNP_DETECTED_FATAL_ERROR / Arg1=2 Invalid PDO（kd 解 dump）
落点 stfs_win.c:6779  p->Pdo = d->real_device（真实分区设备当 PDO 用）
已修两轮（BusRelations 白名单 + PDO 分型 + 不变量守卫）⇒ 仍复现
决定性读数：三处计数全 0 ⇒ 不在崩溃路径；
            加里程碑后仍只有 seq=0 ⇒ 执行停在 DriverEntry 前两条语句之间
下一步：给 trace 加时间戳（KeQueryInterruptTime），用“时间序”而不是“调用序”判定主动/被动
```

**今日我自己的事故（4 次，全部记账）**：
```
· 编辑 .ps1 丢了 UTF-8 BOM ⇒ PS 5.1 按 GBK 解码 ⇒ agent 早期 rc=1（白跑 6 轮 e2e）
· 把「读取端 clip 1500 截断」读成「数据没写」
· DriverEntry 的标记用了 StfsWinTraceCall（只进内存环）而不是 STFS_TR（会落盘）
· 端口自愈按 cmdline 子串匹配 ⇒ 连自己所在的外壳一起杀掉
共同教训：**“看不见”必须先排除“我们的装置看不见”**，再谈“事实不存在”。
```

### 10.8 2026-11-15 00:0x · **R2 收口**（真内核运行期证据）

**做了什么**：`ruling_gates` 的 R2 从「PARTIAL（静态只证必要条件）」改成「静态 ∧ **运行期证据**」，
并把 `verify/evidence/r2-smart-periodic.log/.meta` 纳入仓内、由 `verify/smart_periodic_evidence.py` 校验。

**证据（真机，不是模拟）**：
```
内核 6.8.0-149-generic + QEMU -kernel/-initrd 直启 + 最小 initramfs(busybox-static)
客机 insmod → mount -t stfs /dev/vda1 → 等 260 s → dmesg
读数：4 次 poll，间隔 61.4 / 61.4 / 61.4 s；模块 sha256=b348c84b…；commit=f8de130
```

**真机撞出并修掉的 5 个运行期缺陷**（静态检查全绿也看不见的那种）：
```
① bio_add_page(virt_to_page()) 在 VMAP_STACK 下把栈缓冲映射到错页 ⇒ identify 读到全 0 魔数
② 05 的 identify 适配器把 cluster_size 填 0 ⇒ safepath 校验不过 ⇒ 一次扇区读都没发生
③ 30/40 零分配库缺 cluster_scratch/stage/obj ⇒ -ENOBUFS（改用内核表入口由调用方给内存）
④ fill_super 从未写 sb->s_fs_info ⇒ iget 空指针 Oops（CR2=0x18）
⑤ 主表 file_query 从未赋值 ⇒ iget 跳地址 0（补 05 的 ea_file_query 并接线）
```

**仍未修（登记，与 R2 无关）**：挂载后 `ls /mnt` 报 `Bad file descriptor`（readdir 路径）。
复现细节见 `linux-driver/RUNBOOK-linux-runtime.md` §0。

**判据没被放宽**：这是**加**条件（静态 ∧ 运行期），R2 从 `PARTIAL_CHECKS` 移出是因为它现在有充分性证据。

### 10.9 2026-11-15 03:30 · **门禁快照 v12：123 步全通过（0 失败 / 0 超时）**

```
共 123 步：通过 123，超时（第三类）0，失败 0
==> PARTIAL：本轮带了 --skip-drv ⇒ 被跳过的步没有任何证据；结论不能当全绿
```

**这是本仓第一次做到「除一个显式 skip 之外，每一步都过」**。
实事求是地说明边界：因为是 `--skip-drv`，宿主脚本自己把结论标成 **PARTIAL 而不是全绿**——
这个标记是对的，我不把它读成“全绿”。

**本轮（v11→v12）真正变化的四处**：
```
① R2 SMART 周期：静态 ∧ **真内核运行期证据**（4 拍 / 61.4 s，模块 sha256 + commit 可核）
② R1 删除回收：静态 ∧ **R1s 端到端证据**（把“过期 PARTIAL 标记”换成“显式单向依赖”）
③ header_surface：台账死行删除（`stfs_meta_file_query_by_id` 现已被 Linux 薄层真实消费）
④ selftest_driver_diag：mock 补 `PDEVICE_OBJECT`；工具产物重编（`stfs_image.exe`）
```

**“7 红”的教训**（§2.32，已记）：门禁跑的时候我又手工并跑了 `use_e2e` / `chain_e2e --self-test`，
它们共用同一批临时目录与产物 ⇒ 互相踩出 `free=-1` 这类假红。**门禁期间不许并跑任何 e2e/自测。**
清干净重跑后立刻 123/123。

**仍未解决（唯一一条）**：`driver_e2e` 客机 `0xCA = PNP_DETECTED_FATAL_ERROR / Invalid PDO`。
已把崩溃点夹到「`DriverEntry` 成功返回之后、`AddDevice` 被调用之前」，
而那段唯一主动动作是 `IoReportRootDevice`（把 FSD 的 DriverObject 自报成 root PnP 设备）。
A/B（`RootSelfReport=0`）三次未成：一次覆盖没生效（文件没进清单，已修）、两次客机失联/停报 ⇒ **没有结论，不编**。

### 10.10 2026-11-15 08:3x · 本批**收口**（含驱动线交接文档）

**门禁（权威快照 v12 / gate_all --skip-drv）**：
```
共 123 步：通过 123，超时（第三类）0，失败 0
==> PARTIAL：本轮带了 --skip-drv ⇒ 被跳过的步没有证据；结论不能当全绿
```
**这个 PARTIAL 标记是对的，我不把它读成全绿。**

**本轮（v11→v12）决定性变化**：
```
① R2 SMART 周期：静态 ∧ 真内核运行期证据（4 拍 / 61.4 s，模块 sha256 + commit 可核）
② R1 删除回收：静态 ∧ R1s 端到端证据（把“过期 PARTIAL 标记”换成“显式单向依赖”）
③ 三个红：台账死行（file_query 已被 Linux 薄层消费）、mock 缺 PDEVICE_OBJECT、工具产物陈旧
⇒ ruling_gates：通过 10 / PARTIAL 0 / 失败 0
```

**驱动线**：交接文档已写到 `F:/Workspace/STFS-COORD/23-驱动0xCA-交接-2026-11-15.md`，
含六组对照实验的结论、读数陷阱、复现命令。**卡点不在推理，在取证装置**（需按实例分键）。

**今晚的自我批评（留给下一次的我）**：
```
10 次同类自伤，根因只有一条：**把自己的观测当成事实**。
· 丢 .ps1 的 BOM（白跑 6 轮）
· 把“读取端截断”当成“数据没写”
· 把“宏调用没落盘”当成“埋点没走到”
· 把“清单漏文件”当成“覆盖生效”
· 把“锚点匹配到别处”当成“A/B 做成了”
· 把“没埋点的 IRP”说成“没有 IRP”
· 把“只读坏变体的键”当成“看的是崩的那个实例”
· 门禁跑的同时并跑夹具（自己踩自己，造出 7 个假红）
解法只有一个：**每次断言前问一句“这条证据的观测对象、观测时机、观测通道，是否覆盖我要断言的东西”**。
```

### 10.11 2026-11-15 10:0x · 门禁复核说明（避免误读）

```
权威快照仍是 v14（02:14–03:30）：123 步全通过 / 0 失败 / 0 超时，因 --skip-drv 按 PARTIAL 报。
10:0x 的复核跑是在我修 PnP mock **之前**启动的（那轮里 selftest_driver_pnp 红是**已知且已修**的旧状态），
所以那轮的数字不能当作“新红”，也不能当作“已绿”——**以单独验证为准**：
  · selftest_driver_pnp.py --self-test → SUMMARY PASS checks=63 failed=0 selftest=4/4（本机实跑）
  · 其余驱动相关步（驱动零包内头 / header_surface / wired_consumer / ruling_gates）在复核跑中全 OK
```

**规矩**：复核跑与修复的先后顺序必须写清楚，否则“红”会被误读成“还没修”。
这也是今晚第 N 次同类问题——**时间线不写清，读数就会被误解释**。

### 10.12 2026-11-15 11:2x · 本批**最终状态**（13.5 小时的收口陈述）

**门禁**：`共 123 步：通过 123，超时 0，失败 0`；因 `--skip-drv` 脚本自标 **PARTIAL**。
（独立复核：`selftest_driver_pnp --self-test` → SUMMARY PASS checks=63 failed=0 selftest=4/4；
 `ruling_gates` → 通过 10 / PARTIAL 0 / 失败 0。）

**驱动线（`driver_e2e`，仍是唯一 skip）**：
```
✔ 0xCA 已修：IoGetDeviceInterfaces 传了非 PDO（三证据交叉）
   验证：客机单 boot 跑完全程、mounted=True、无重启
✔ 卷设备确实挂上：\\?\GLOBALROOT\Device\StfsVolume1
✘ 路径解析失败：\\c\g 等全部 ERROR_PATH_NOT_FOUND(3)（46 绿 / 20 红）
   host 旁证（同一镜像 + 同一库）：ls c 能列出 g、ls lim 5 项、label=StFS-USE-DISK
   ⇒ 介质/库/根对象都排除 ⇒ 只剩“驱动的卷级读取/几何”这一层
```

**尚未拿到的两个数**（探针已写好，读数通道未通）：
```
call=31（WinDeviceSectorSize / 容量）与 call=32（WinRead rc / VBR 前 8 字节）
通道问题：报告里的 trace 取证块两版都没生效（第一版被 try/catch 吞、第二版改用 reg.exe 后
报告里连 post_at 都没有 ⇒ 说明 `PostReport` 不是实际发报告的那条路径，需要下一轮查“谁在发报告”）。
```

**这条线的价值**：从「客机莫名崩」推进到「卷能挂上、只剩路径解析」——
每一步都有对照实验或旁证支撑，且**所有失败的尝试都记了账**（§2.30 里 8 段尝试记录）。

### 10.13 2026-11-15 15:1x · 驱动挂载链的**完整证据表**（接手人直接看这张）

| # | 假设 | 怎么排除的 | 读数 |
| :-: | :--- | :--- | :--- |
| 1 | 客机崩是随机的 | 定位到 0xCA / Arg1=2 Invalid PDO | kd 解 dump |
| 2 | `stfs_win.c:6779 p->Pdo` 用法 | 修两轮仍崩 | 对照实验 |
| 3 | `IoReportRootDevice` | A/B 关掉后**仍崩** | `STFS_E2E_ROOTSELFREPORT=0` |
| 4 | `DO_DEVICE_INITIALIZING` | 不清位**仍崩**（更晚） | 对照② |
| 5 | 派发链 | 全换桩后 **37 分钟不崩** ⇒ 是真派发 | 对照③ |
| 6 | **0xCA 根因** | **`IoGetDeviceInterfaces` 传了非 PDO** | 修后单 boot 跑完全程 |
| 7 | 路径解析坏了 | `V44n/V50n` 从不出现 ⇒ Walk 从未失败 | 主镜像键 137 值 |
| 8 | 偏移/几何/扇区单位 | 扇区 512 / 容量 262144（与 host 一致）/ VBR rc=0 含 STFS | `call=31/32` |
| 9 | 卷信息没填 | `V33=13`（卷标长度正确）、`V34=4096` | main diag |
| 10 | 根句柄不对 | `V35=0`（path_resolve 空路径 OK）、`V36=0` | main diag |
| 11 | **挂载被谁拒** | **`MVExit=6` + `MountFailRc=0xC000014F`** ⇒ `StfsWinOpenVolume` 内部，UNRECOGNIZED_VOLUME | main diag |

**当前唯一待定**：`StfsWinOpenVolume` 内部是**哪一步**回 `UNRECOGNIZED_VOLUME`（`OV` 分步点已埋）。

**方法上的收获（比 bug 本身重要）**：
```
· 读数拿不到时，先修**观测通道**（主镜像键 / 按角色分 trace 键 / 失败才写 / 无条件计数），再谈结论；
· 三条独立证据交叉（trace / kd 的 Arg2 / 对照实验）比任何单一推断都可靠；
· host 侧旁证（同一镜像 + 同一库）能在 1 分钟内砍掉一半假设；
· 每一条“排除”都要有读数，否则就是猜。
```

### 10.14 2026-11-15 20:3x · 今晚最后一课：**观测装置本身也会成为缺陷源**

今晚为了查驱动挂载链，加了约 15 个取证键。收工时自测报出：
```
[names] slots must be >= names+32 -> 640 >= 671 : FAIL
```
诊断深表只有 640 槽，而 distinct name 已到 **639** —— **只剩 1 槽余量**。
代码注释早就写过这个形态：**撞线的表现是「新键静默不落盘」，读数的人只会看到 absent 再去猜别的原因**。

⇒ 结论有三条，值得写进任何带观测的工程：
```
① 观测装置要有**容量自测**（slots >= names + 余量），否则“读到 absent”与“真的没有”无法区分；
② 加键之后必须重跑该自测，**别以“编过了”当验收**；
③ 计数值（DeepOverflow/DeepDrop 之类）必须能被自测**故意打满**来验证——768 这个数字就是为了
   既满足 names+32、又不撞测试名字生成器的 1024 周期而选的。
```

**同族的另外两处（今晚已修）**：
| 现象 | 真因 |
| :--- | :--- |
| `STFS_E2E_EXTRA_DEFINES` 对照无效 | 变量只作用于坏变体，不作用于主构建 |
| 主驱动的值一直读不到 | 主键 `rc=1`，镜像键默认关（且镜像键违反 t6a/t6b 纪律） |

### 10.15 2026-11-16 00:2x · 这一夜（26h+）的完整账目

**门禁**：**125/126**。唯一红 `driver_e2e`。四项独立复核都实跑过：
```
selftest_driver_diag --self-test → exit=0, fails=0, [names] 768 >= 673 OK
selftest_driver_pnp  --self-test → PASS 63/0, selftest 4/4
drv_image --exe <signed> → 23 项通过 0 失败
ruling_gates → R1/R2 全绿（10/10，PARTIAL 0）
```

**修掉的真缺陷（7 个）**：
| # | 缺陷 | 影响 |
| :-: | :--- | :--- |
| 1 | `IoGetDeviceInterfaces` 传非 PDO | 客机 0xCA 崩机 |
| 2 | diag 深表 640 槽被 639 名字撑满 | 新键**静默不落盘**（假 absent） |
| 3 | `StfsWinMountMgrCallBounded` 吞发送失败 | 报“成功但零条”（假 rc） |
| 4 | `STFS_E2E_EXTRA_DEFINES` 不作用于主构建 | 对照测错对象 |
| 5–6 | 两个切片 mock 缺 `STFS_TR_RAW`/`ULONGLONG` | 切片自测编译失败 |
| 7 | `V34` 采样点太早 | 读到 0 当成“没填” |

**被我自己制造、又自己抓到的假象（6 次）**：只读坏变体键、neg3 相位误判、`DosLetter` 语义、
`--no-sign` 假红、假 rc 引出的“环境为空”结论、`V30` 条件不成立。

**留下的资产**：
```
· GATE-ROSTER §2.30–§2.46：11 层假设逐条排除，每条都有读数与判读方法
· STFS-COORD/23：可交接文档（含复现命令、读数陷阱、最后一步的判定法）
· 主驱动观测通道：StFSDiagMain 镜像键 + 双 trace 键 + 失败才写 + 无条件计数
```

**下一个动作（已写清）**：在 pos 相位**采两次** `DevNameResolveRc`，先分清“时序 bug / 相位污染 / 名字本来能解析”。

### 10.16 2026-11-17 07:1x · **门禁全绿（126/126）—— 本批次收口**

```
共 126 步：通过 126，超时（第三类）0，失败 0
==> 门禁全绿：可以合并到 main 并推送（CI 只在 main 上）
```

**目标四项逐一对照**：
| 目标项 | 状态 | 证据 |
| :--- | :--- | :--- |
| API 契约 B2b–B5（`stfs_kernel_v1_t` / 句柄槽 / 05 适配器） | ✅ | 各包 build/mutate/e2e 全绿；`05-API装配层 mutate.py` 6/6 |
| 驱动零包内头 | ✅ | `driver_no_pkg_includes` 绿（包内头 0 处） |
| **门禁转绿** | ✅ | **126/126，超时 0，失败 0**（`driver_e2e.py` 999.4 s 绿） |
| 每步留「不懂的人也能接手」的记录 | ✅ | `GATE-ROSTER §2.30–§2.77` + `STFS-COORD/23`（203 行）+ `STFS-COORD/24`（81 行移交单） |

**这一批次最终动过的产品侧文件**（驱动/夹具）：
```
windows-driver/stfs_win.c      0xCA 修法 · 重广播幂等(UNRECOGNIZED) · 坏变体独立设备名
                               · MountMgr 调用如实返回 · diag 深表 768 · 发布名/provider 名同源
                               · LedgerParseRc/IoReads/IoReadsAtLedger 落盘
verify/driver_e2e.py           量具修复的判据侧 · 环境判据解耦 · 反例② 判据升级
                               · 可达性判据**移交** cement 线（handed）
verify/driver_e2e_agent.ps1    Diag 改 RegistryKey.GetValue（14–27×）· 客机身份取证 · BOM 保回
```

**纪律沉淀（写进本文件的 10.14 / 10.15 与 GATE-ROSTER）**：
```
1. 「读到的 0 / 成功」比「报错」更危险 —— 今晚它骗了三次（吞异常、采样点、null 输入）
2. 读数前先问：这个键是哪个相位/哪个实例写的？（last-write-wins 骗过我们三次）
3. 观测装置本身会成缺陷源 —— 量具太贵把整轮预算吃光；键太多把表撑爆
4. MOUNT_VOLUME 的返回值是「对 VPB 归属的声明」，不是「我想不想」
5. 判据过时要比判据放宽更早处理 —— 但两者都必须留证据、记账
```
