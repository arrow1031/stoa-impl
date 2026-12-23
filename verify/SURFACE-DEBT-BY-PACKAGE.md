# 第三层覆盖网 · 按包的欠账分布（`python verify/gen_surface_debt.py` 机械生成，勿手改）

> 口径：**B = 公开但库内零消费者、且未登记进 wired-baseline.txt**（棘轮外新增）；
> **C = 公开但只有包内引用的债务**（台账 verify/header-surface-internal.txt，登记≠已接上）。
> 本表只做**分配**，verify 线不改别人的包；每包一行「你欠几笔」。
> 生成命令 `python verify/gen_surface_debt.py --dry-run`（先看计数）/`python verify/gen_surface_debt.py`（写本文件）。

| 包 | B 未登记 | C 债务 | 合计 | 台账位置 |
| :--- | --: | --: | --: | :--- |
| 05-API装配层 | 0 | 5 | **5** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 20-兼容层与安全路径 | 0 | 3 | **3** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 30-存储抽象层 | 0 | 15 | **15** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 40-元数据引擎 | 0 | 8 | **8** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 50-日志体系与恢复 | 0 | 2 | **2** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 60-跨文件区 | 0 | 3 | **3** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 70-文件块与分配 | 0 | 1 | **1** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 80-翻译层与热缓存 | 0 | 14 | **14** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 90-程序文件夹优化 | 0 | 6 | **6** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| A0-Windows集成层 | 0 | 2 | **2** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| B0-EFI只读驱动 | 0 | 19 | **19** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| **合计** | **0** | **78** | **78** | — |

## 逐包清单（供 owner 直接划）

### 05-API装配层 —— 欠 5 笔

- **C（仅包内引用，债务）**：`stfs_ea_cap_report`、`stfs_ea_footprint_encode`、`stfs_ea_host_alloc_install`、`stfs_ea_host_open`、`stfs_ea_table_gaps`

### 20-兼容层与安全路径 —— 欠 3 笔

- **C（仅包内引用，债务）**：`stfs_sp_crc32c_sw`、`stfs_sp_placement_start_lba`、`stfs_sp_verify_crc32c`

### 30-存储抽象层 —— 欠 15 笔

- **C（仅包内引用，债务）**：`stfs_st_bitmap_flush`、`stfs_st_bitmap_header_crc`、`stfs_st_bitmap_mark`、`stfs_st_bitmap_open`、`stfs_st_bitmap_rescan`、`stfs_st_bitmap_shard_crc`、`stfs_st_bitmap_sync_header`、`stfs_st_cluster_crc`、`stfs_st_cluster_verify`、`stfs_st_notify_event`、`stfs_st_sector_read`、`stfs_st_sector_write_site`、`stfs_st_smart_normalize`、`stfs_st_stats`、`stfs_st_write_allowed`

### 40-元数据引擎 —— 欠 8 笔

- **C（仅包内引用，债务）**：`stfs_meta_checkpoint_decision`、`stfs_meta_ledger_repair`、`stfs_meta_recycle_effective`、`stfs_meta_stats`、`stfs_meta_tree_pending`、`stfs_meta_tree_percolate`、`stfs_meta_txn_stage_write`、`stfs_meta_volume_status`

### 50-日志体系与恢复 —— 欠 2 笔

- **C（仅包内引用，债务）**：`stfs_journal_head_roll_generation`、`stfs_journal_zone_table_verify`

### 60-跨文件区 —— 欠 3 笔

- **C（仅包内引用，债务）**：`stfs_xf_record_read`、`stfs_xf_region_commit_begin`、`stfs_xf_region_commit_end`

### 70-文件块与分配 —— 欠 1 笔

- **C（仅包内引用，债务）**：`stfs_delayed_release`

### 80-翻译层与热缓存 —— 欠 14 笔

- **C（仅包内引用，债务）**：`stfs_tl_cache_commit`、`stfs_tl_cache_fill`、`stfs_tl_cache_init`、`stfs_tl_cache_lookup`、`stfs_tl_cache_stage`、`stfs_tl_cache_stage_abort`、`stfs_tl_gen_map_bump`、`stfs_tl_gen_map_current`、`stfs_tl_gen_map_init`、`stfs_tl_gen_map_register`、`stfs_tl_hot_read`、`stfs_tl_hotpath_init`、`stfs_tl_ring_produce_abort`、`stfs_tl_subject_invalidate`

### 90-程序文件夹优化 —— 欠 6 笔

- **C（仅包内引用，债务）**：`stfs_prog_ext_is_program`、`stfs_prog_header_is_known_nonprogram`、`stfs_prog_header_is_pe`、`stfs_prog_mark_subject_of`、`stfs_prog_place_plan`、`stfs_prog_region_entry_fits`

### A0-Windows集成层 —— 欠 2 笔

- **C（仅包内引用，债务）**：`stfs_win_case_caps_missing`、`stfs_win_ipc_attach`

### B0-EFI只读驱动 —— 欠 19 笔

- **C（仅包内引用，债务）**：`stfs_b0_driver_start`、`stfs_b0_driver_stop`、`stfs_b0_driver_supported`、`stfs_b0_file_close`、`stfs_b0_file_delete`、`stfs_b0_file_flush`、`stfs_b0_file_flush_ex`、`stfs_b0_file_get_info`、`stfs_b0_file_get_position`、`stfs_b0_file_open`、`stfs_b0_file_open_ex`、`stfs_b0_file_read`、`stfs_b0_file_read_ex`、`stfs_b0_file_set_info`、`stfs_b0_file_set_position`、`stfs_b0_file_write`、`stfs_b0_file_write_ex`、`stfs_b0_info_boot_handover`、`stfs_b0_sfsp_open_volume`

## 清账规则（与 api_coverage 同口径）

- B：补真实跨包消费者 ⇒ 从名单消失；或登记进 `wired-baseline.txt` **并写明理由**。
- C：补真实跨包消费者 ⇒ 从台账删行；或 owner 判「长期内部面」并在行内写理由（判据认这两个词）。
- **登记/填理由不会让门禁变绿**：判据 C 是债务台账，行还在就红。
