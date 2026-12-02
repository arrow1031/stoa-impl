# 第三层覆盖网 · 按包的欠账分布（verify 线机械生成，2026-11-12）

> 口径：**B = 公开但库内零消费者、且未登记进 wired-baseline.txt**（棘轮外新增）；
> **C = 公开但只有包内引用的债务**（台账 verify/header-surface-internal.txt，登记≠已接上）。
> 本表只做**分配**，verify 线不改别人的包；每包一行「你欠几笔」。

| 包 | B 未登记 | C 债务 | 合计 | 台账位置 |
| :--- | --: | --: | --: | :--- |
| 05-API装配层 | 2 | 4 | **6** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 20-兼容层与安全路径 | 0 | 3 | **3** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 30-存储抽象层 | 0 | 17 | **17** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 40-元数据引擎 | 9 | 97 | **106** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 50-日志体系与恢复 | 7 | 9 | **16** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 60-跨文件区 | 5 | 6 | **11** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 70-文件块与分配 | 10 | 2 | **12** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 80-翻译层与热缓存 | 9 | 14 | **23** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| 90-程序文件夹优化 | 3 | 7 | **10** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| A0-Windows集成层 | 5 | 2 | **7** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| B0-EFI只读驱动 | 0 | 31 | **31** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |
| **合计** | **50** | **192** | **242** | — |

## 逐包清单（供 owner 直接划）

### 05-API装配层 —— 欠 6 笔

- **B（零消费者，未登记）**：`stfs_ea_aux_bytes`、`stfs_ea_main_bytes`
- **C（仅包内引用，债务）**：`stfs_ea_cap_report`、`stfs_ea_footprint_encode`、`stfs_ea_host_alloc_install`、`stfs_ea_host_open`

### 20-兼容层与安全路径 —— 欠 3 笔

- **C（仅包内引用，债务）**：`stfs_sp_crc32c_sw`、`stfs_sp_placement_start_lba`、`stfs_sp_verify_crc32c`

### 30-存储抽象层 —— 欠 17 笔

- **C（仅包内引用，债务）**：`stfs_st_batch_run`、`stfs_st_bitmap_flush`、`stfs_st_bitmap_header_crc`、`stfs_st_bitmap_mark`、`stfs_st_bitmap_open`、`stfs_st_bitmap_rescan`、`stfs_st_bitmap_shard_crc`、`stfs_st_bitmap_sync_header`、`stfs_st_cluster_crc`、`stfs_st_cluster_verify`、`stfs_st_discard_clusters`、`stfs_st_notify_event`、`stfs_st_sector_read`、`stfs_st_sector_write`、`stfs_st_smart_normalize`、`stfs_st_stats`、`stfs_st_write_allowed`

### 40-元数据引擎 —— 欠 106 笔

- **B（零消费者，未登记）**：`stfs_meta_alloc_walk`、`stfs_meta_alloc_walk_paged`、`stfs_meta_dir_load`、`stfs_meta_lease_query`、`stfs_meta_pack_create`、`stfs_meta_pack_release`、`stfs_meta_tree_delete`、`stfs_meta_tree_percolate`、`stfs_meta_txn_volume`
- **C（仅包内引用，债务）**：`stfs_meta_alloc_clusters`、`stfs_meta_attr_decode`、`stfs_meta_attr_encode`、`stfs_meta_attrs_area_alloc`、`stfs_meta_attrs_area_put`、`stfs_meta_check_dirent_name`、`stfs_meta_check_name`、`stfs_meta_checkpoint_decision`、`stfs_meta_dir_ensure_room`、`stfs_meta_dir_find_chunk_loaded`、`stfs_meta_dir_find_chunk_of_entry`、`stfs_meta_dir_find_entry`、`stfs_meta_dir_find_entry_loaded`、`stfs_meta_dir_load_chunk`、`stfs_meta_dir_load_ex`、`stfs_meta_dir_parent_subject`、`stfs_meta_dirent_bytes`、`stfs_meta_dirent_decode`、`stfs_meta_dirent_encode`、`stfs_meta_dirhead_entries`、`stfs_meta_dirhead_ext_init`、`stfs_meta_dirhead_init`、`stfs_meta_dirhead_mark_chained`、`stfs_meta_dirhead_set_entry_bytes`、`stfs_meta_dirhead_set_next_chunk`、`stfs_meta_dirview_find`、`stfs_meta_dirview_init`、`stfs_meta_dirview_insert`、`stfs_meta_dirview_next`、`stfs_meta_dirview_next_raw`、`stfs_meta_dirview_tombstone`、`stfs_meta_edit_commit`、`stfs_meta_event_push`、`stfs_meta_filehead_init`、`stfs_meta_has_snapshots`、`stfs_meta_lease_acquire`、`stfs_meta_lease_release`、`stfs_meta_ledger_commit`、`stfs_meta_ledger_edit_from_view`、`stfs_meta_ledger_read_copy`、`stfs_meta_map_merge_adjacent`、`stfs_meta_mount_view_route`、`stfs_meta_name_fold_eq_n`、`stfs_meta_name_hash_n`、`stfs_meta_now_ns`、`stfs_meta_object_build`、`stfs_meta_object_clusters_for`、`stfs_meta_object_free`、`stfs_meta_object_head_check`、`stfs_meta_object_release_all_deleted`、`stfs_meta_object_release_deleted`、`stfs_meta_object_write_prepared`、`stfs_meta_pack_absorb`、`stfs_meta_pack_blocks_for`、`stfs_meta_pack_eligible`、`stfs_meta_pack_image_build`、`stfs_meta_pack_load`、`stfs_meta_pack_locate_in_rows`、`stfs_meta_pack_object_check`、`stfs_meta_pack_off_to_pos`、`stfs_meta_pack_pos_to_off`、`stfs_meta_pack_row_crc`、`stfs_meta_pack_row_decode`、`stfs_meta_pack_row_encode`、`stfs_meta_pack_slot_place`、`stfs_meta_recycle_effective`、`stfs_meta_scope_kinds`、`stfs_meta_snapshot_find`、`stfs_meta_snapshot_table_stage`、`stfs_meta_stats`、`stfs_meta_subject_chain_commit`、`stfs_meta_subject_chain_load`、`stfs_meta_subject_convert`、`stfs_meta_subject_index`、`stfs_meta_subject_mirror_attach`、`stfs_meta_subject_rematerialize`、`stfs_meta_subject_reverse_ptr_set`、`stfs_meta_subject_rows_per_shard`、`stfs_meta_subject_shard_count_of`、`stfs_meta_subject_stage_chain`、`stfs_meta_subject_table_stage`、`stfs_meta_subject_visible_ref`、`stfs_meta_subvol_find`、`stfs_meta_subvol_table_stage`、`stfs_meta_table_free_slot_snapshot`、`stfs_meta_table_free_slot_subvol`、`stfs_meta_table_head_check`、`stfs_meta_table_head_check_magic`、`stfs_meta_tables_create`、`stfs_meta_tables_load`、`stfs_meta_tree_pending`、`stfs_meta_txn_reg_attach`、`stfs_meta_txn_reg_detach`、`stfs_meta_txn_stage_write`、`stfs_meta_utf16_units`、`stfs_meta_volume_status`、`stfs_meta_write_allowed`

### 50-日志体系与恢复 —— 欠 16 笔

- **B（零消费者，未登记）**：`stfs_journal_event_backlog`、`stfs_journal_event_drain_forget`、`stfs_journal_event_drain_init`、`stfs_journal_event_drain_pass`、`stfs_journal_penetrate_note`、`stfs_journal_replay_wired`、`stfs_journal_window_status`
- **C（仅包内引用，债务）**：`stfs_journal_ctx_of`、`stfs_journal_entry_append_batch`、`stfs_journal_entry_decode`、`stfs_journal_entry_encode`、`stfs_journal_head_parse`、`stfs_journal_payload_link_append`、`stfs_journal_payload_link_read`、`stfs_journal_penetrate_progress`、`stfs_journal_zone_table_verify`

### 60-跨文件区 —— 欠 11 笔

- **B（零消费者，未登记）**：`stfs_xf_commit_durable`、`stfs_xf_log_bind`、`stfs_xf_record_read`、`stfs_xf_replay_run`、`stfs_xf_table_rebuild_from_replay`
- **C（仅包内引用，债务）**：`stfs_xf_handover_step`、`stfs_xf_judge_entry`、`stfs_xf_record_write`、`stfs_xf_region_commit_begin`、`stfs_xf_region_commit_end`、`stfs_xf_table_find`

### 70-文件块与分配 —— 欠 12 笔

- **B（零消费者，未登记）**：`stfs_alloc_pick`、`stfs_blk_alloc_cooling_diag`、`stfs_blk_alloc_set_cooling_probe`、`stfs_defrag_block_cooled`、`stfs_defrag_block_footprinted`、`stfs_defrag_trace_order_ok`、`stfs_delayed_release_cooled`、`stfs_evaporate_footprinted`、`stfs_free_footprinted`、`stfs_reserve_reclaim_eval`
- **C（仅包内引用，债务）**：`stfs_alloc_reserve_check`、`stfs_delayed_release`

### 80-翻译层与热缓存 —— 欠 23 笔

- **B（零消费者，未登记）**：`stfs_tl_volume_abort`、`stfs_tl_volume_batch_abort`、`stfs_tl_volume_batch_begin`、`stfs_tl_volume_batch_commit`、`stfs_tl_volume_bind_ring`、`stfs_tl_volume_commit`、`stfs_tl_volume_invalidate`、`stfs_tl_volume_read`、`stfs_tl_volume_stage`
- **C（仅包内引用，债务）**：`stfs_tl_cache_commit`、`stfs_tl_cache_fill`、`stfs_tl_cache_init`、`stfs_tl_cache_lookup`、`stfs_tl_cache_stage`、`stfs_tl_cache_stage_abort`、`stfs_tl_gen_map_bump`、`stfs_tl_gen_map_current`、`stfs_tl_gen_map_init`、`stfs_tl_gen_map_register`、`stfs_tl_hot_read`、`stfs_tl_hotpath_init`、`stfs_tl_ring_produce_abort`、`stfs_tl_subject_invalidate`

### 90-程序文件夹优化 —— 欠 10 笔

- **B（零消费者，未登记）**：`stfs_prog_detect`、`stfs_prog_mark_resolve`、`stfs_prog_mark_subtree_subjects`
- **C（仅包内引用，债务）**：`stfs_prog_ext_is_program`、`stfs_prog_header_is_known_nonprogram`、`stfs_prog_header_is_pe`、`stfs_prog_mark_entry_type`、`stfs_prog_mark_subject_of`、`stfs_prog_place_plan`、`stfs_prog_region_entry_fits`

### A0-Windows集成层 —— 欠 7 笔

- **B（零消费者，未登记）**：`stfs_win_enum_step`、`stfs_win_flush`、`stfs_win_ipc_attach_default`、`stfs_win_map_open_flags`、`stfs_win_require_case_caps`
- **C（仅包内引用，债务）**：`stfs_win_case_caps_missing`、`stfs_win_ipc_attach`

### B0-EFI只读驱动 —— 欠 31 笔

- **C（仅包内引用，债务）**：`stfs_b0_boot_handover`、`stfs_b0_boot_stage_one`、`stfs_b0_driver_install`、`stfs_b0_driver_start`、`stfs_b0_driver_stop`、`stfs_b0_driver_supported`、`stfs_b0_driver_uninstall`、`stfs_b0_file_close`、`stfs_b0_file_delete`、`stfs_b0_file_flush`、`stfs_b0_file_flush_ex`、`stfs_b0_file_get_info`、`stfs_b0_file_get_position`、`stfs_b0_file_open`、`stfs_b0_file_open_ex`、`stfs_b0_file_read`、`stfs_b0_file_read_ex`、`stfs_b0_file_set_info`、`stfs_b0_file_set_position`、`stfs_b0_file_write`、`stfs_b0_file_write_ex`、`stfs_b0_info_boot_handover`、`stfs_b0_kernel_read_pass`、`stfs_b0_path_resolve`、`stfs_b0_sfsp_open_volume`、`stfs_b0_volume_attach`、`stfs_b0_volume_detach`、`stfs_b0_volume_info_fill`、`stfs_b0_volume_mount`、`stfs_b0_volume_note_status`、`stfs_b0_volume_release_files`

## 清账规则（与 api_coverage 同口径）

- B：补真实跨包消费者 ⇒ 从名单消失；或登记进 `wired-baseline.txt` **并写明理由**。
- C：补真实跨包消费者 ⇒ 从台账删行；或 owner 判「长期内部面」并在行内写理由（判据认这两个词）。
- **登记/填理由不会让门禁变绿**：判据 C 是债务台账，行还在就红。
