# 公开头函数 · 逐包归属表（verify 线机械生成，2026-11-11）

> 判据：verify/wired_consumer.py（已剥注释）+ verify/header_surface.py。
> **处置只有两种合法答案**（Lead 2026-11-11 裁定）：① 补接线（带判据）；② 登记进
> verify/wired-baseline.txt（B 档）或 verify/header-surface-internal.txt（C 档）**并写明理由**。
> 本表由 verify 线生成，**理由一栏故意留空** —— 由各包所有者填，verify 不代判。

实测（本表生成时刻的 worktree）：wired 判定公开符号 481 个；库内零消费者 **94** 个；基线 64 条；其中**基线外新增 42** 条、基线内已消失 12 条。

C 档（公开头有定义 + **只有包内**非测试引用）：**180** 条。

## 05-API装配层（B 2 / C 4）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_ea_host_serve` | `05-API装配层/stfs_api_assembly.h:84` | 05-API装配层/test/test_host.c(9) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_ea_table` | `05-API装配层/stfs_api_assembly.h:23` | 05-API装配层/test/test_assembly.c(1), 05-API装配层/test/test_ho… | 补接线（有测试、无生产消费者） |  |
| C | `stfs_ea_cap_report` | `05-API装配层/stfs_api_assembly.h:27` | 05-API装配层/test/test_assembly.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_ea_footprint_encode` | `05-API装配层/stfs_api_assembly.h:144` | 05-API装配层/test/test_footprint.c(13) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_ea_host_alloc_install` | `05-API装配层/stfs_api_assembly.h:35` | 05-API装配层/test/test_host.c(7) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_ea_host_open` | `05-API装配层/stfs_api_assembly.h:80` | 05-API装配层/test/test_host.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |

## 20-兼容层与安全路径（B 0 / C 3）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| C | `stfs_sp_crc32c_sw` | `20-兼容层与安全路径/safepath.h:320` | 20-兼容层与安全路径/test/test_crc32c_hw.c(7), 20-兼容层与安全路径/test/te… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_sp_placement_start_lba` | `20-兼容层与安全路径/safepath.h:389` | 20-兼容层与安全路径/test/test_main.c(2) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_sp_verify_crc32c` | `20-兼容层与安全路径/safepath.h:335` | 20-兼容层与安全路径/test/test_crc32c_hw.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |

## 30-存储抽象层（B 3 / C 18）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_st_batch_run_and_discard` | `30-存储抽象层/storage.h:764` | 30-存储抽象层/test/test_discard_s2.c(3) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_st_discard_capable` | `30-存储抽象层/storage.h:718` | 30-存储抽象层/test/test_discard_s2.c(4) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_st_discard_range` | `30-存储抽象层/storage.h:733` | 30-存储抽象层/test/test_discard_s2.c(9) | 补接线（有测试、无生产消费者） |  |
| C | `stfs_st_batch_run` | `30-存储抽象层/storage.h:628` | 30-存储抽象层/test/test_main.c(2) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_flush` | `30-存储抽象层/storage.h:1100` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_header_crc` | `30-存储抽象层/storage.h:1052` | 30-存储抽象层/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_mark` | `30-存储抽象层/storage.h:1102` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_open` | `30-存储抽象层/storage.h:1096` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_rescan` | `30-存储抽象层/storage.h:1108` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_shard_crc` | `30-存储抽象层/storage.h:1054` | 30-存储抽象层/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_status` | `30-存储抽象层/storage.h:926` | 30-存储抽象层/test/test_main.c(7) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_bitmap_sync_header` | `30-存储抽象层/storage.h:1098` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_cluster_crc` | `30-存储抽象层/storage.h:1045` | 30-存储抽象层/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_cluster_verify` | `30-存储抽象层/storage.h:1049` | 30-存储抽象层/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_discard_clusters` | `30-存储抽象层/storage.h:746` | 30-存储抽象层/test/test_discard_s2.c(10) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_notify_event` | `30-存储抽象层/storage.h:1090` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_sector_read` | `30-存储抽象层/storage.h:1075` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_sector_write` | `30-存储抽象层/storage.h:1084` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_smart_normalize` | `30-存储抽象层/storage.h:980` | 30-存储抽象层/test/test_main.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_stats` | `30-存储抽象层/storage.h:1014` | 30-存储抽象层/test/test_main.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_st_write_allowed` | `30-存储抽象层/storage.h:1072` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |

## 40-元数据引擎（B 4 / C 89）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_meta_alloc_walk_paged` | `40-元数据引擎/meta.h:1722` | 40-元数据引擎/test/test_main.c(2) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_meta_dir_load` | `40-元数据引擎/meta_internal.h:335` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| B | `stfs_meta_pack_create` | `40-元数据引擎/meta.h:1831` | 40-元数据引擎/test/test_main.c(3) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_meta_pack_release` | `40-元数据引擎/meta.h:1838` | 40-元数据引擎/test/test_main.c(3) | 补接线（有测试、无生产消费者） |  |
| C | `stfs_meta_alloc_clusters` | `40-元数据引擎/meta_internal.h:216` | 40-元数据引擎/test/test_main.c(3) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_attr_decode` | `40-元数据引擎/meta.h:1256` | 40-元数据引擎/test/test_main.c(2) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_attr_encode` | `40-元数据引擎/meta.h:1254` | 40-元数据引擎/test/test_main.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_attrs_area_alloc` | `40-元数据引擎/meta.h:1261` | 40-元数据引擎/test/test_main.c(4) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_attrs_area_put` | `40-元数据引擎/meta.h:1264` | 40-元数据引擎/test/test_main.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_check_dirent_name` | `40-元数据引擎/meta.h:1390` | 40-元数据引擎/test/test_main.c(8) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_check_name` | `40-元数据引擎/meta_internal.h:294` | 40-元数据引擎/test/test_main.c(6) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_checkpoint_decision` | `40-元数据引擎/meta.h:1795` | 40-元数据引擎/test/test_main.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dir_ensure_room` | `40-元数据引擎/meta_internal.h:397` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_find_chunk_loaded` | `40-元数据引擎/meta_internal.h:363` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_find_chunk_of_entry` | `40-元数据引擎/meta_internal.h:371` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_find_entry` | `40-元数据引擎/meta_internal.h:385` | 40-元数据引擎/test/test_capacity.c(7), 40-元数据引擎/test/test_main… | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_find_entry_loaded` | `40-元数据引擎/meta_internal.h:357` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_load_chunk` | `40-元数据引擎/meta_internal.h:344` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_load_ex` | `40-元数据引擎/meta_internal.h:339` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dir_parent_subject` | `40-元数据引擎/meta_internal.h:332` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dirent_bytes` | `40-元数据引擎/meta.h:1394` | 40-元数据引擎/test/test_main.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirent_decode` | `40-元数据引擎/meta.h:1399` | 40-元数据引擎/test/test_main.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirent_encode` | `40-元数据引擎/meta.h:1396` | 40-元数据引擎/test/test_main.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirhead_entries` | `40-元数据引擎/meta.h:1242` | 40-元数据引擎/test/test_main.c(5) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirhead_ext_init` | `40-元数据引擎/meta.h:2058` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirhead_init` | `40-元数据引擎/meta.h:1235` | 40-元数据引擎/test/test_capacity.c(1), 40-元数据引擎/test/test_main… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirhead_mark_chained` | `40-元数据引擎/meta_internal.h:399` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dirhead_set_entry_bytes` | `40-元数据引擎/meta.h:1241` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirhead_set_next_chunk` | `40-元数据引擎/meta.h:2050` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirview_find` | `40-元数据引擎/meta.h:1369` | 40-元数据引擎/test/test_main.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirview_init` | `40-元数据引擎/meta.h:1366` | 40-元数据引擎/test/test_main.c(9) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirview_insert` | `40-元数据引擎/meta.h:1372` | 40-元数据引擎/test/test_main.c(8) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirview_next` | `40-元数据引擎/meta.h:1378` | 40-元数据引擎/test/test_main.c(12) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_dirview_next_raw` | `40-元数据引擎/meta_internal.h:231` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_dirview_tombstone` | `40-元数据引擎/meta.h:1374` | 40-元数据引擎/test/test_main.c(2) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_edit_commit` | `40-元数据引擎/meta_internal.h:167` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_filehead_init` | `40-元数据引擎/meta.h:678` | 40-元数据引擎/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_has_snapshots` | `40-元数据引擎/meta_internal.h:221` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_ledger_commit` | `40-元数据引擎/meta.h:1775` | 40-元数据引擎/test/test_main.c(4) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_ledger_edit_from_view` | `40-元数据引擎/meta_internal.h:288` | 40-元数据引擎/test/test_main.c(2) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_ledger_read_copy` | `40-元数据引擎/meta.h:1771` | 40-元数据引擎/test/test_main.c(4) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_map_merge_adjacent` | `40-元数据引擎/meta_internal.h:48` | 40-元数据引擎/test/test_main.c(5) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_mount_view_route` | `40-元数据引擎/meta_internal.h:244` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_name_fold_eq_n` | `40-元数据引擎/meta.h:1386` | 40-元数据引擎/test/test_main.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_name_hash_n` | `40-元数据引擎/meta.h:1388` | 40-元数据引擎/test/test_main.c(4) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_now_ns` | `40-元数据引擎/meta_internal.h:219` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_object_build` | `40-元数据引擎/meta_internal.h:178` | 40-元数据引擎/test/test_main.c(2) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_object_clusters_for` | `40-元数据引擎/meta.h:1842` | 40-元数据引擎/test/test_capacity.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_object_free` | `40-元数据引擎/meta.h:1866` | 40-元数据引擎/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_object_head_check` | `40-元数据引擎/meta_internal.h:187` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_object_release_deleted` | `40-元数据引擎/meta.h:1887` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_object_write_prepared` | `40-元数据引擎/meta_internal.h:183` | 40-元数据引擎/test/test_main.c(3) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_pack_absorb` | `40-元数据引擎/meta.h:1114` | 40-元数据引擎/test/test_main.c(10) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_blocks_for` | `40-元数据引擎/meta.h:1034` | 40-元数据引擎/test/test_main.c(9) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_eligible` | `40-元数据引擎/meta.h:1028` | 40-元数据引擎/test/test_main.c(7) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_image_build` | `40-元数据引擎/meta.h:1080` | 40-元数据引擎/test/test_main.c(19) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_load` | `40-元数据引擎/meta.h:1833` | 40-元数据引擎/test/test_main.c(18) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_locate_in_rows` | `40-元数据引擎/meta.h:1018` | 40-元数据引擎/test/test_main.c(20) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_object_check` | `40-元数据引擎/meta.h:1826` | 40-元数据引擎/test/test_main.c(31) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_off_to_pos` | `40-元数据引擎/meta.h:1003` | 40-元数据引擎/test/test_main.c(7) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_pos_to_off` | `40-元数据引擎/meta.h:1007` | 40-元数据引擎/test/test_main.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_row_crc` | `40-元数据引擎/meta.h:979` | 40-元数据引擎/test/test_main.c(2) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_row_decode` | `40-元数据引擎/meta.h:997` | 40-元数据引擎/test/test_main.c(9) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_row_encode` | `40-元数据引擎/meta.h:987` | 40-元数据引擎/test/test_main.c(16) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_pack_slot_place` | `40-元数据引擎/meta.h:1045` | 40-元数据引擎/test/test_main.c(13) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_recycle_effective` | `40-元数据引擎/meta.h:1963` | 40-元数据引擎/test/test_main.c(2) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_scope_kinds` | `40-元数据引擎/meta_internal.h:292` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_snapshot_find` | `40-元数据引擎/meta_internal.h:321` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_snapshot_table_stage` | `40-元数据引擎/meta_internal.h:283` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_stats` | `40-元数据引擎/meta.h:1755` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_subject_chain_commit` | `40-元数据引擎/meta_internal.h:278` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_chain_load` | `40-元数据引擎/meta_internal.h:267` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_convert` | `40-元数据引擎/meta.h:1931` | 40-元数据引擎/test/test_main.c(4) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_subject_index` | `40-元数据引擎/meta_internal.h:252` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_mirror_attach` | `40-元数据引擎/meta_internal.h:261` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_rematerialize` | `40-元数据引擎/meta_internal.h:275` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_rows_per_shard` | `40-元数据引擎/meta_internal.h:263` | 40-元数据引擎/test/test_capacity.c(1) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_shard_count_of` | `40-元数据引擎/meta_internal.h:265` | 40-元数据引擎/test/test_capacity.c(2) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_stage_chain` | `40-元数据引擎/meta_internal.h:269` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_table_stage` | `40-元数据引擎/meta_internal.h:280` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subject_visible_ref` | `40-元数据引擎/meta_internal.h:307` | 40-元数据引擎/test/test_main.c(7) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subvol_find` | `40-元数据引擎/meta_internal.h:322` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_subvol_table_stage` | `40-元数据引擎/meta_internal.h:285` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_table_free_slot_snapshot` | `40-元数据引擎/meta_internal.h:318` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_table_free_slot_subvol` | `40-元数据引擎/meta_internal.h:319` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_table_head_check` | `40-元数据引擎/meta_internal.h:191` | 40-元数据引擎/test/test_capacity.c(6) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_table_head_check_magic` | `40-元数据引擎/meta_internal.h:203` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_tables_create` | `40-元数据引擎/meta_internal.h:248` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_tables_load` | `40-元数据引擎/meta_internal.h:228` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_meta_txn_stage_write` | `40-元数据引擎/meta.h:1896` | 40-元数据引擎/test/test_capacity.c(1), 40-元数据引擎/test/test_main… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_utf16_units` | `40-元数据引擎/meta.h:1392` | 40-元数据引擎/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_volume_status` | `40-元数据引擎/meta.h:1628` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_meta_write_allowed` | `40-元数据引擎/meta_internal.h:214` | 无 | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |

## 50-日志体系与恢复（B 3 / C 7）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_journal_plan_alloc` | `50-日志体系与恢复/journal.h:567` | 50-日志体系与恢复/test/test_alloc_seq.c(2), 50-日志体系与恢复/test/test… | 补接线（有测试、无生产消费者） |  |
| B | `stfs_journal_replay_wired` | `50-日志体系与恢复/journal.h:976` | 50-日志体系与恢复/test/test_checkpoint.c(18) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_journal_window_status` | `50-日志体系与恢复/journal.h:691` | 50-日志体系与恢复/test/test_checkpoint.c(6) | 补接线（有测试、无生产消费者） |  |
| C | `stfs_journal_ctx_of` | `50-日志体系与恢复/journal.h:501` | 50-日志体系与恢复/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_journal_entry_append_batch` | `50-日志体系与恢复/journal.h:368` | 50-日志体系与恢复/test/test_main.c(11) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_journal_entry_decode` | `50-日志体系与恢复/journal.h:328` | 50-日志体系与恢复/test/test_checkpoint.c(1), 50-日志体系与恢复/test/tes… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_journal_entry_encode` | `50-日志体系与恢复/journal.h:321` | 50-日志体系与恢复/test/test_checkpoint.c(1), 50-日志体系与恢复/test/tes… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_journal_head_parse` | `50-日志体系与恢复/journal.h:287` | 50-日志体系与恢复/test/test_b7_width.c(2), 50-日志体系与恢复/test/test_… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_journal_payload_link_append` | `50-日志体系与恢复/journal.h:393` | 50-日志体系与恢复/test/test_checkpoint.c(5) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_journal_zone_table_verify` | `50-日志体系与恢复/journal.h:1060` | 50-日志体系与恢复/test/test_zone_plan.c(9) | 包内 SPI：理由写清「谁在上层调用」 |  |

## 60-跨文件区（B 0 / C 3）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| C | `stfs_xf_handover_step` | `60-跨文件区/stfs_crossfile.h:466` | 60-跨文件区/test/test_window.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_xf_judge_entry` | `60-跨文件区/stfs_crossfile.h:108` | 60-跨文件区/test/test_authority.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_xf_table_find` | `60-跨文件区/stfs_crossfile.h:226` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |

## 70-文件块与分配（B 11 / C 2）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_alloc_pick` | `70-文件块与分配/stfs_block_alloc.h:195` | 50-日志体系与恢复/test/test_alloc_seq.c(4), 70-文件块与分配/test/test_… | 补接线（有测试、无生产消费者） |  |
| B | `stfs_blk_alloc_cooling_diag` | `70-文件块与分配/stfs_block_alloc.h:1136` | 70-文件块与分配/test/test_allocator.c(4) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_blk_alloc_set_cooling_probe` | `70-文件块与分配/stfs_block_alloc.h:1123` | 70-文件块与分配/test/test_allocator.c(4) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_defrag_block_cooled` | `70-文件块与分配/stfs_block_alloc.h:764` | 70-文件块与分配/test/test_defrag_reclaim.c(8) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_defrag_block_footprinted` | `70-文件块与分配/stfs_block_alloc.h:640` | 70-文件块与分配/test/test_defrag_reclaim.c(16) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_defrag_trace_order_ok` | `70-文件块与分配/stfs_block_alloc.h:667` | 70-文件块与分配/test/test_defrag_reclaim.c(3) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_delayed_release_cooled` | `70-文件块与分配/stfs_block_alloc.h:750` | 70-文件块与分配/test/test_defrag_reclaim.c(6) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_delete_mark` | `70-文件块与分配/stfs_block_alloc.h:231` | 70-文件块与分配/test/test_reserve_grow.c(8) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_free_footprinted` | `70-文件块与分配/stfs_block_alloc.h:864` | 70-文件块与分配/test/test_defrag_reclaim.c(15) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_reclaim_extents` | `70-文件块与分配/stfs_block_alloc.h:274` | 70-文件块与分配/test/test_reserve_grow.c(7) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_reserve_reclaim_eval` | `70-文件块与分配/stfs_block_alloc.h:907` | 70-文件块与分配/test/test_defrag_reclaim.c(4) | 补接线（有测试、无生产消费者） |  |
| C | `stfs_alloc_reserve_check` | `70-文件块与分配/alloc_internal.h:120` | 70-文件块与分配/test/test_reserve_grow.c(13) | 内部面：声明在 _internal.h，理由写「包内 SPI」 |  |
| C | `stfs_delayed_release` | `70-文件块与分配/stfs_block_alloc.h:295` | 70-文件块与分配/test/test_defrag_reclaim.c(1), 70-文件块与分配/test/t… | 包内 SPI：理由写清「谁在上层调用」 |  |

## 80-翻译层与热缓存（B 11 / C 14）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_tl_volume_abort` | `80-翻译层与热缓存/stfs_translate.h:539` | 80-翻译层与热缓存/test/test_bind.c(1) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_apply_invalidate` | `80-翻译层与热缓存/stfs_translate.h:545` | 无 | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_batch_abort` | `80-翻译层与热缓存/stfs_translate.h:557` | 80-翻译层与热缓存/test/test_bind.c(2) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_batch_begin` | `80-翻译层与热缓存/stfs_translate.h:549` | 80-翻译层与热缓存/test/test_bind.c(4) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_batch_commit` | `80-翻译层与热缓存/stfs_translate.h:553` | 80-翻译层与热缓存/test/test_bind.c(1) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_bind` | `80-翻译层与热缓存/stfs_translate.h:517` | 80-翻译层与热缓存/test/test_bind.c(3) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_bind_ring` | `80-翻译层与热缓存/stfs_translate.h:523` | 80-翻译层与热缓存/test/test_bind.c(2) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_commit` | `80-翻译层与热缓存/stfs_translate.h:536` | 80-翻译层与热缓存/test/test_bind.c(2) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_invalidate` | `80-翻译层与热缓存/stfs_translate.h:542` | 80-翻译层与热缓存/test/test_bind.c(3) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_read` | `80-翻译层与热缓存/stfs_translate.h:527` | 80-翻译层与热缓存/test/test_bind.c(2) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_tl_volume_stage` | `80-翻译层与热缓存/stfs_translate.h:532` | 80-翻译层与热缓存/test/test_bind.c(1) | 补接线（有测试、无生产消费者） |  |
| C | `stfs_tl_cache_commit` | `80-翻译层与热缓存/stfs_translate.h:316` | 80-翻译层与热缓存/test/test_hotpath.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_cache_fill` | `80-翻译层与热缓存/stfs_translate.h:201` | 80-翻译层与热缓存/test/test_cache_invalidate.c(7), 80-翻译层与热缓存/te… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_cache_init` | `80-翻译层与热缓存/stfs_translate.h:198` | 80-翻译层与热缓存/test/test_cache_invalidate.c(4), 80-翻译层与热缓存/te… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_cache_lookup` | `80-翻译层与热缓存/stfs_translate.h:217` | 80-翻译层与热缓存/test/test_cache_invalidate.c(11), 80-翻译层与热缓存/t… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_cache_stage` | `80-翻译层与热缓存/stfs_translate.h:310` | 80-翻译层与热缓存/test/test_hotpath.c(5) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_cache_stage_abort` | `80-翻译层与热缓存/stfs_translate.h:319` | 80-翻译层与热缓存/test/test_hotpath.c(3) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_gen_map_bump` | `80-翻译层与热缓存/stfs_translate.h:176` | 80-翻译层与热缓存/test/test_cache_invalidate.c(7) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_gen_map_current` | `80-翻译层与热缓存/stfs_translate.h:165` | 80-翻译层与热缓存/test/test_bind.c(2), 80-翻译层与热缓存/test/test_cach… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_gen_map_init` | `80-翻译层与热缓存/stfs_translate.h:158` | 80-翻译层与热缓存/test/test_cache_invalidate.c(5), 80-翻译层与热缓存/te… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_gen_map_register` | `80-翻译层与热缓存/stfs_translate.h:161` | 80-翻译层与热缓存/test/test_cache_invalidate.c(8), 80-翻译层与热缓存/te… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_hot_read` | `80-翻译层与热缓存/stfs_translate.h:398` | 80-翻译层与热缓存/test/test_hotpath.c(19) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_hotpath_init` | `80-翻译层与热缓存/stfs_translate.h:375` | 80-翻译层与热缓存/test/test_hotpath.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_ring_produce_abort` | `80-翻译层与热缓存/stfs_translate.h:274` | 80-翻译层与热缓存/test/test_ring.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_tl_subject_invalidate` | `80-翻译层与热缓存/stfs_translate.h:190` | 80-翻译层与热缓存/test/test_cache_invalidate.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |

## 90-程序文件夹优化（B 3 / C 7）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_prog_detect` | `90-程序文件夹优化/stfs_progdetect.h:86` | 90-程序文件夹优化/test/test_detect.c(5) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_prog_mark_resolve` | `90-程序文件夹优化/stfs_progdetect.h:153` | 90-程序文件夹优化/test/test_entry_wire.c(5), 90-程序文件夹优化/test/tes… | 补接线（有测试、无生产消费者） |  |
| B | `stfs_prog_mark_subtree_subjects` | `90-程序文件夹优化/stfs_progdetect.h:191` | 90-程序文件夹优化/test/test_mark.c(10) | 补接线（有测试、无生产消费者） |  |
| C | `stfs_prog_ext_is_program` | `90-程序文件夹优化/stfs_progdetect.h:72` | 90-程序文件夹优化/test/test_detect.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_prog_header_is_known_nonprogram` | `90-程序文件夹优化/stfs_progdetect.h:78` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_prog_header_is_pe` | `90-程序文件夹优化/stfs_progdetect.h:75` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_prog_mark_entry_type` | `90-程序文件夹优化/stfs_progdetect.h:225` | 90-程序文件夹优化/test/test_entry_wire.c(5) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_prog_mark_subject_of` | `90-程序文件夹优化/stfs_progdetect.h:161` | 90-程序文件夹优化/test/test_entry_wire.c(1), 90-程序文件夹优化/test/tes… | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_prog_place_plan` | `90-程序文件夹优化/stfs_proglayout.h:101` | 90-程序文件夹优化/test/test_layout.c(14) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_prog_region_entry_fits` | `90-程序文件夹优化/stfs_proglayout.h:179` | 90-程序文件夹优化/test/test_entry_wire.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |

## A0-Windows集成层（B 5 / C 2）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| B | `stfs_win_enum_step` | `A0-Windows集成层/stfs_winmap.h:135` | A0-Windows集成层/test/test_adapter.c(9), A0-Windows集成层/test/… | 补接线（有测试、无生产消费者） |  |
| B | `stfs_win_flush` | `A0-Windows集成层/stfs_winmap.h:145` | A0-Windows集成层/test/test_adapter.c(3), A0-Windows集成层/test/… | 补接线（有测试、无生产消费者） |  |
| B | `stfs_win_ipc_attach_default` | `A0-Windows集成层/stfs_winmap.h:267` | A0-Windows集成层/test/test_ipc_client.c(3) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_win_map_open_flags` | `A0-Windows集成层/stfs_winmap.h:77` | A0-Windows集成层/test/test_winmap.c(5) | 补接线（有测试、无生产消费者） |  |
| B | `stfs_win_require_case_caps` | `A0-Windows集成层/stfs_winmap.h:164` | A0-Windows集成层/test/test_adapter.c(3), A0-Windows集成层/test/… | 补接线（有测试、无生产消费者） |  |
| C | `stfs_win_case_caps_missing` | `A0-Windows集成层/stfs_winmap.h:161` | A0-Windows集成层/test/test_adapter.c(6) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_win_ipc_attach` | `A0-Windows集成层/stfs_winmap.h:263` | A0-Windows集成层/test/test_ipc_client.c(5) | 包内 SPI：理由写清「谁在上层调用」 |  |

## B0-EFI只读驱动（B 0 / C 31）

| 档 | 符号 | 声明位置 | 测试引用 | 建议处置 | 所有者填的理由 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| C | `stfs_b0_boot_handover` | `B0-EFI只读驱动/stfs_efi.h:479` | B0-EFI只读驱动/test/test_main.c(11) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_boot_stage_one` | `B0-EFI只读驱动/stfs_efi.h:457` | B0-EFI只读驱动/test/test_main.c(13) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_driver_install` | `B0-EFI只读驱动/stfs_efi.h:509` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_driver_start` | `B0-EFI只读驱动/stfs_efi.h:513` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_driver_stop` | `B0-EFI只读驱动/stfs_efi.h:515` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_driver_supported` | `B0-EFI只读驱动/stfs_efi.h:511` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_driver_uninstall` | `B0-EFI只读驱动/stfs_efi.h:510` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_close` | `B0-EFI只读驱动/stfs_efi.h:402` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_delete` | `B0-EFI只读驱动/stfs_efi.h:403` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_flush` | `B0-EFI只读驱动/stfs_efi.h:415` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_flush_ex` | `B0-EFI只读驱动/stfs_efi.h:422` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_get_info` | `B0-EFI只读驱动/stfs_efi.h:411` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_get_position` | `B0-EFI只读驱动/stfs_efi.h:408` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_open` | `B0-EFI只读驱动/stfs_efi.h:399` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_open_ex` | `B0-EFI只读驱动/stfs_efi.h:416` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_read` | `B0-EFI只读驱动/stfs_efi.h:404` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_read_ex` | `B0-EFI只读驱动/stfs_efi.h:420` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_set_info` | `B0-EFI只读驱动/stfs_efi.h:413` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_set_position` | `B0-EFI只读驱动/stfs_efi.h:410` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_write` | `B0-EFI只读驱动/stfs_efi.h:406` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_file_write_ex` | `B0-EFI只读驱动/stfs_efi.h:421` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_info_boot_handover` | `B0-EFI只读驱动/stfs_efi.h:445` | B0-EFI只读驱动/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_kernel_read_pass` | `B0-EFI只读驱动/stfs_efi.h:489` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_path_resolve` | `B0-EFI只读驱动/stfs_efi.h:452` | B0-EFI只读驱动/test/test_main.c(19) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_sfsp_open_volume` | `B0-EFI只读驱动/stfs_efi.h:397` | B0-EFI只读驱动/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_volume_attach` | `B0-EFI只读驱动/stfs_efi.h:425` | B0-EFI只读驱动/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_volume_detach` | `B0-EFI只读驱动/stfs_efi.h:428` | B0-EFI只读驱动/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_volume_info_fill` | `B0-EFI只读驱动/stfs_efi.h:432` | B0-EFI只读驱动/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_volume_mount` | `B0-EFI只读驱动/stfs_efi.h:430` | B0-EFI只读驱动/test/test_main.c(8) | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_volume_note_status` | `B0-EFI只读驱动/stfs_efi.h:435` | 无 | 包内 SPI：理由写清「谁在上层调用」 |  |
| C | `stfs_b0_volume_release_files` | `B0-EFI只读驱动/stfs_efi.h:437` | B0-EFI只读驱动/test/test_main.c(1) | 包内 SPI：理由写清「谁在上层调用」 |  |
