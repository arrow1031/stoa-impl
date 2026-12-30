# 库-40 交付报告 · 元数据引擎（40-元数据引擎）

> 块：**40-元数据引擎**，源 **19,338 行** = 12 个 `.c` + 3 个 `.h`（`file.c` 6428 / `ledger.c` 2608 / `dir.c` 2576 /
> `meta.h` 1992 / `cow.c` 1299 / `subject.c` 1071 / `stfs_meta_layout.h` 588 / `txn.c` 526 / `names.c` 458 /
> `snapshot.c` 445 / `meta_internal.h` 399 / `subvol.c` 273 / `dirhead.c` 200 / `attrs.c` 191 / `event.c` 181 /
> `handles.c` 103；`wc -l` 逐文件相加 = 19338，与任务书数字逐字相符）。
> 树：`F:\Workspace\nxfs-impl-wt-rename`，分支 `dev/onsite-112`，HEAD `d36e23b`。
> 判据（人类 2026-11-11 水泥流 §三）：**`walk_used` / `ledger_verify` 是唯一枚举面与唯一核验面。**
> 效力顺序：原始设计语言 > 设计总纲 > FREEZE > README > fs-api-design > T19。
> 本文件是 40 块唯一写入面（write scope：`40-元数据引擎` + `handoff-2026-11-11/blocks/lib-40.md`）。

## 0. 判定汇总（先给结论）

| # | 判据 | 判定 | 最硬证据 |
| :--- | :--- | :--- | :--- |
| 1 | `walk_used` 是**唯一枚举面** | **⚠️ 约定成立、屏障不存在** | 全仓只有 `ledger.c:2470` 一处遍历盘上布局；但 `meta.h` 把 `stfs_meta_context_t` **整体公开**，驱动/工具直接读字段（`stfs_win.c:2521`、`stfs_use.c:1182` 读 `ledger.txn_id`） |
| 2 | `ledger_verify` 是**唯一核验面** | **❌ 面在、判词没有读者** | `ledger.c:1103` 除参数校验外**永远 return STFS_OK**；唯一调用者 `fs_check`（`ledger.c:2509-2515`）**不读** `vr.*` 任何字段 |
| 3 | 40 的 128 个公开入口都有实现 | **✅** | 128/128 在 40 的非测试 `.c` 里有定义，**0 个"声明了没实现"**（§1.1 表） |
| 4 | 128 个公开入口都有生产消费者 | **❌ 54/128 没有** | §1.1 表"生产消费者数"列；T19 只登记了 8 条（其判据要求"零内部引用"，漏掉 46 条） |
| 5 | `verify/api-coverage.md` 里 40 的 80 行仍为真 | **⚠️ 状态列 76 真 / 4 延后真；取证文字 1 条已假、行号锚点 7 组全漂** | §2.1 |
| 6 | `verify/T19` 里 40 的 8 条仍为真 | **⚠️ 7 真 / 1 假** | §2.2（`stfs_meta_snapshot_info` 已有 2 处生产调用） |
| 7 | 快照/子卷的生产可达性 | **⚠️ 快照 ✅；子卷建销经 API 表可达但零真实调用者；驱动 0 入口** | §2.3 |
| 8 | B2 / B1 / B10 是否接进 40 的提交路径 | **B2 部分接（工具 `--pack on` 才开、驱动恒关）；B1 主体表分片链 ✅、段表链化 ✅（设计说明写"待实现"是假的）；B10 ❌ 旁路未堵** | §2.4 |
| 9 | 本块对 stfs-api 的需求 | 3 条（`event_push` 无 API 成员 / 用簇枚举无 API 成员 / `fs_check` 判词无处上报） | §3 |

**一句话因果**：40 把"枚举"和"核验"都做成了**单一实现**，但**没有做成单一出口**——
枚举结果靠调用方自觉走 `walk_used`（结构体公开，谁都能绕），核验结论**没人读**（`ledger_verify` 恒 OK、
`fs_check` 只把 `rc` 折算成 100%）。判据"唯一枚举面/唯一核验面"今天是**文件级的单一实现**，
不是**契约级的单一出口**。

---

## ① 唯一权威面清单（对外入口逐个列，带 文件:行号）

### 1.1 全量入口表（128 条，去注释后按声明正则全量抽取，可复跑）

- 抽取脚本：`F:/Workspace/.tmp-lib40/scan7.py`（`meta.h` 去注释 → 函数声明正则 → 词边界统计）。
- "生产消费者数"口径 = `windows-driver/` + `tools/` + `05-API装配层/` + `A0-`/`B0-`/`D0-` 的引用行数
  （**不含** 40 自身、**不含** `*/test/`、**不含** `.md`）。
  ⚠️ 其中 `05-API装配层/assembly.c` 的引用是**函数表装配**（转发/别名），不是"真的有业务在调"——
  本表按任务书口径计入，但在 §2.1 单独把"装配"与"真实调用者"分开看。
- 排序：按 `meta.h` 声明行号。

| # | 入口（meta.h:行） | 实现（文件:行） | 生产消费者数 | 首个生产消费者 |
| --- | --- | --- | --- | --- |
| 1 | `stfs_meta_filehead_init` (meta.h:662) | file.c:1003 | 0 | — |
| 2 | `stfs_meta_filehead_validate` (meta.h:674) | file.c:1017 | 6 | tools/stfs_use.c:950 |
| 3 | `stfs_meta_file_get_attr` (meta.h:676) | file.c:2454 | 5 | 05-API装配层/assembly.c:288 |
| 4 | `stfs_meta_file_set_attr` (meta.h:678) | file.c:2477 | 3 | 05-API装配层/assembly.c:299 |
| 5 | `stfs_meta_file_seek` (meta.h:682) | file.c:2581 | 1 | 05-API装配层/assembly.c:309 |
| 6 | `stfs_meta_file_ioctl` (meta.h:699) | file.c:4202 | 7 | 05-API装配层/assembly.c:342 |
| 7 | `stfs_meta_file_read` (meta.h:702) | file.c:4409 | 14 | 05-API装配层/assembly.c:356 |
| 8 | `stfs_meta_file_truncate` (meta.h:705) | file.c:6097 | 5 | 05-API装配层/assembly.c:367 |
| 9 | `stfs_meta_file_map_load` (meta.h:799) | file.c:3420 | 3 | tools/stfs_use.c:777 |
| 10 | `stfs_meta_file_map_load_cap` (meta.h:812) | file.c:3441 | 1 | tools/stfs_use.c:1015 |
| 11 | `stfs_meta_pack_row_crc` (meta.h:963) | file.c:149 | 0 | — |
| 12 | `stfs_meta_pack_row_encode` (meta.h:971) | file.c:205 | 0 | — |
| 13 | `stfs_meta_pack_row_decode` (meta.h:981) | file.c:227 | 0 | — |
| 14 | `stfs_meta_pack_off_to_pos` (meta.h:987) | file.c:276 | 0 | — |
| 15 | `stfs_meta_pack_pos_to_off` (meta.h:991) | file.c:300 | 0 | — |
| 16 | `stfs_meta_pack_locate_in_rows` (meta.h:1002) | file.c:319 | 0 | — |
| 17 | `stfs_meta_pack_eligible` (meta.h:1012) | file.c:388 | 0 | — |
| 18 | `stfs_meta_pack_blocks_for` (meta.h:1018) | file.c:412 | 0 | — |
| 19 | `stfs_meta_pack_slot_place` (meta.h:1029) | file.c:445 | 0 | — |
| 20 | `stfs_meta_pack_image_build` (meta.h:1064) | file.c:819 | 0 | — |
| 21 | `stfs_meta_pack_absorb` (meta.h:1098) | file.c:3710 | 1 | tools/stfs_use.c:485 |
| 22 | `stfs_meta_file_write` (meta.h:1101) | file.c:6234 | 8 | 05-API装配层/assembly.c:381 |
| 23 | `stfs_meta_file_open` (meta.h:1104) | file.c:2064 | 11 | 05-API装配层/assembly.c:742 |
| 24 | `stfs_meta_file_close` (meta.h:1116) | file.c:2337 | 7 | 05-API装配层/assembly.c:743 |
| 25 | `stfs_meta_dir_remove` (meta.h:1124) | dir.c:837 | 4 | 05-API装配层/assembly.c:241 |
| 26 | `stfs_meta_dir_remove_subject` (meta.h:1135) | dir.c:2025 | 2 | windows-driver/stfs_win.c:8685 |
| 27 | `stfs_meta_dir_rename` (meta.h:1138) | dir.c:2096 | 5 | 05-API装配层/assembly.c:263 |
| 28 | `stfs_meta_dir_link` (meta.h:1141) | dir.c:2333 | 1 | 05-API装配层/assembly.c:740 |
| 29 | `stfs_meta_dir_set_program_folder` (meta.h:1143) | dir.c:2462 | 1 | 05-API装配层/assembly.c:321 |
| 30 | `stfs_meta_dir_enum` (meta.h:1155) | dir.c:655 | 9 | 05-API装配层/assembly.c:221 |
| 31 | `stfs_meta_dir_create` (meta.h:1158) | dir.c:439 | 14 | 05-API装配层/assembly.c:197 |
| 32 | `stfs_meta_path_resolve` (meta.h:1190) | dir.c:1809 | 3 | windows-driver/stfs_win.c:3782 |
| 33 | `stfs_meta_dirhead_init` (meta.h:1219) | dirhead.c:59 | 0 | — |
| 34 | `stfs_meta_dirhead_validate` (meta.h:1221) | dirhead.c:127 | 1 | tools/adversarial_probe.c:821 |
| 35 | `stfs_meta_dirhead_set_entry_bytes` (meta.h:1225) | dirhead.c:194 | 0 | — |
| 36 | `stfs_meta_dirhead_entries` (meta.h:1226) | dirhead.c:180 | 0 | — |
| 37 | `stfs_meta_dirhead_attrs` (meta.h:1228) | dirhead.c:185 | 0 | — |
| 38 | `stfs_meta_attr_encode` (meta.h:1238) | attrs.c:55 | 0 | — |
| 39 | `stfs_meta_attr_decode` (meta.h:1240) | attrs.c:93 | 0 | — |
| 40 | `stfs_meta_attrs_area_init` (meta.h:1243) | attrs.c:128 | 0 | — |
| 41 | `stfs_meta_attrs_area_alloc` (meta.h:1245) | attrs.c:143 | 0 | — |
| 42 | `stfs_meta_attrs_area_put` (meta.h:1248) | attrs.c:159 | 0 | — |
| 43 | `stfs_meta_attrs_area_get` (meta.h:1251) | attrs.c:176 | 1 | tools/adversarial_probe.c:832 |
| 44 | `stfs_meta_dirview_init` (meta.h:1350) | names.c:227 | 0 | — |
| 45 | `stfs_meta_dirview_find` (meta.h:1353) | names.c:239 | 0 | — |
| 46 | `stfs_meta_dirview_insert` (meta.h:1356) | names.c:282 | 0 | — |
| 47 | `stfs_meta_dirview_tombstone` (meta.h:1358) | names.c:342 | 0 | — |
| 48 | `stfs_meta_dirview_tomb_count` (meta.h:1360) | names.c:367 | 0 | — |
| 49 | `stfs_meta_dirview_next` (meta.h:1362) | names.c:389 | 0 | — |
| 50 | `stfs_meta_name_hash` (meta.h:1366) | names.c:10 | 1 | tools/adversarial_probe.c:1337 |
| 51 | `stfs_meta_name_fold_eq` (meta.h:1368) | names.c:28 | 3 | tools/stfs_use.c:2374 |
| 52 | `stfs_meta_name_fold_eq_n` (meta.h:1370) | names.c:71 | 0 | — |
| 53 | `stfs_meta_name_hash_n` (meta.h:1372) | names.c:53 | 0 | — |
| 54 | `stfs_meta_check_dirent_name` (meta.h:1374) | ledger.c:259 | 0 | — |
| 55 | `stfs_meta_utf16_units` (meta.h:1376) | ledger.c:210 | 0 | — |
| 56 | `stfs_meta_dirent_bytes` (meta.h:1378) | names.c:94 | 0 | — |
| 57 | `stfs_meta_dirent_encode` (meta.h:1380) | names.c:138 | 0 | — |
| 58 | `stfs_meta_dirent_decode` (meta.h:1383) | names.c:178 | 0 | — |
| 59 | `stfs_meta_volume_open` (meta.h:1606) | ledger.c:1783 | 23 | 05-API装配层/assembly.c:170 |
| 60 | `stfs_meta_volume_close` (meta.h:1610) | ledger.c:2080 | 15 | 05-API装配层/assembly.c:715 |
| 61 | `stfs_meta_volume_query` (meta.h:1611) | ledger.c:2104 | 5 | 05-API装配层/assembly.c:731 |
| 62 | `stfs_meta_volume_status` (meta.h:1612) | ledger.c:2115 | 0 | — |
| 63 | `stfs_meta_volume_flush` (meta.h:1614) | ledger.c:2132 | 8 | 05-API装配层/assembly.c:27 |
| 64 | `stfs_meta_event_push` (meta.h:1624) | event.c:16 | 0 | — |
| 65 | `stfs_meta_event_drain` (meta.h:1626) | event.c:48 | 1 | 05-API装配层/assembly.c:765 |
| 66 | `stfs_meta_event_ack` (meta.h:1629) | event.c:92 | 1 | 05-API装配层/assembly.c:766 |
| 67 | `stfs_meta_journal_bind` (meta.h:1631) | event.c:140 | 8 | 05-API装配层/assembly.c:394 |
| 68 | `stfs_meta_journal_of` (meta.h:1632) | event.c:156 | 1 | 05-API装配层/assembly.c:421 |
| 69 | `stfs_meta_journal_set_commit_hook` (meta.h:1634) | event.c:170 | 6 | tools/stfs_use.c:1793 |
| 70 | `stfs_meta_alloc_query_states` (meta.h:1640) | ledger.c:2567 | 9 | 05-API装配层/assembly.c:455 |
| 71 | `stfs_meta_alloc_capacity_clusters` (meta.h:1642) | ledger.c:2585 | 5 | 05-API装配层/assembly.c:509 |
| 72 | `stfs_meta_alloc_walk_used` (meta.h:1672) | ledger.c:2470 | 2 | tools/stfs_use.c:1200 |
| 73 | `stfs_meta_progress_query` (meta.h:1677) | ledger.c:2538 | 1 | 05-API装配层/assembly.c:763 |
| 74 | `stfs_meta_fs_check` (meta.h:1679) | ledger.c:2496 | 1 | 05-API装配层/assembly.c:756 |
| 75 | `stfs_meta_device_health` (meta.h:1683) | ledger.c:2151 | 1 | 05-API装配层/assembly.c:725 |
| 76 | `stfs_meta_bad_sector_report` (meta.h:1684) | ledger.c:2164 | 1 | 05-API装配层/assembly.c:726 |
| 77 | `stfs_meta_slots_attach` (meta.h:1691) | handles.c:16 | 8 | tools/adversarial_probe.c:412 |
| 78 | `stfs_meta_slot_of` (meta.h:1693) | handles.c:37 | 30 | 05-API装配层/assembly.c:200 |
| 79 | `stfs_meta_slot_alloc` (meta.h:1694) | handles.c:63 | 3 | tools/stfs_use.c:2477 |
| 80 | `stfs_meta_slot_free` (meta.h:1697) | handles.c:93 | 15 | tools/adversarial_probe.c:1024 |
| 81 | `stfs_meta_ctx_of` (meta.h:1700) | ledger.c:37 | 6 | 05-API装配层/assembly.c:196 |
| 82 | `stfs_meta_impl_caps` (meta.h:1702) | ledger.c:48 | 2 | 05-API装配层/assembly.c:779 |
| 83 | `stfs_meta_stats` (meta.h:1704) | ledger.c:66 | 0 | — |
| 84 | `stfs_meta_ledger_load` (meta.h:1717) | ledger.c:736 | 5 | tools/d0_mkfs.c:1276 |
| 85 | `stfs_meta_ledger_read_copy` (meta.h:1720) | ledger.c:657 | 0 | — |
| 86 | `stfs_meta_ledger_commit` (meta.h:1724) | ledger.c:902 | 0 | — |
| 87 | `stfs_meta_ledger_repair` (meta.h:1728) | ledger.c:994 | 0 | — |
| 88 | `stfs_meta_ledger_verify` (meta.h:1731) | ledger.c:1029 | 4 | tools/adversarial_probe.c:480 |
| 89 | `stfs_meta_ledger_format` (meta.h:1734) | ledger.c:1106 | 9 | D0-卷与分区管理/d0_format.c:10 |
| 90 | `stfs_meta_boot_probe` (meta.h:1738) | ledger.c:1249 | 7 | tools/adversarial_probe.c:483 |
| 91 | `stfs_meta_defrag_gate` (meta.h:1741) | ledger.c:1306 | 0 | — |
| 92 | `stfs_meta_checkpoint_decision` (meta.h:1744) | ledger.c:1342 | 0 | — |
| 93 | `stfs_meta_pack_object_check` (meta.h:1775) | file.c:529 | 0 | — |
| 94 | `stfs_meta_pack_create` (meta.h:1780) | file.c:646 | 0 | — |
| 95 | `stfs_meta_pack_load` (meta.h:1782) | file.c:717 | 0 | — |
| 96 | `stfs_meta_pack_release` (meta.h:1787) | file.c:749 | 0 | — |
| 97 | `stfs_meta_object_clusters_for` (meta.h:1791) | cow.c:144 | 0 | — |
| 98 | `stfs_meta_object_load` (meta.h:1796) | cow.c:349 | 0 | — |
| 99 | `stfs_meta_object_load_reported` (meta.h:1808) | cow.c:287 | 0 | — |
| 100 | `stfs_meta_object_free` (meta.h:1815) | cow.c:359 | 1 | tools/stfs_use.c:1809 |
| 101 | `stfs_meta_txn_begin` (meta.h:1819) | txn.c:34 | 1 | 05-API装配层/assembly.c:390 |
| 102 | `stfs_meta_txn_stage_write` (meta.h:1823) | txn.c:93 | 0 | — |
| 103 | `stfs_meta_txn_commit` (meta.h:1841) | txn.c:310 | 1 | 05-API装配层/assembly.c:179 |
| 104 | `stfs_meta_txn_abort` (meta.h:1845) | txn.c:465 | 2 | 05-API装配层/assembly.c:118 |
| 105 | `stfs_meta_txn_state` (meta.h:1847) | txn.c:517 | 0 | — |
| 106 | `stfs_meta_subject_query` (meta.h:1850) | subject.c:545 | 1 | 05-API装配层/assembly.c:767 |
| 107 | `stfs_meta_subject_freeze` (meta.h:1854) | subject.c:618 | 2 | 05-API装配层/assembly.c:53 |
| 108 | `stfs_meta_subject_convert` (meta.h:1858) | subject.c:736 | 0 | — |
| 109 | `stfs_meta_subject_gen_map` (meta.h:1863) | subject.c:915 | 1 | 05-API装配层/assembly.c:768 |
| 110 | `stfs_meta_subject_handover` (meta.h:1869) | subject.c:958 | 3 | 05-API装配层/assembly.c:56 |
| 111 | `stfs_meta_subject_read` (meta.h:1874) | subject.c:1024 | 6 | tools/adversarial_probe.c:787 |
| 112 | `stfs_meta_recycle_configure` (meta.h:1887) | dir.c:1080 | 1 | tools/stfs_use.c:2156 |
| 113 | `stfs_meta_recycle_effective` (meta.h:1890) | dir.c:1100 | 0 | — |
| 114 | `stfs_meta_dir_undelete` (meta.h:1896) | dir.c:1279 | 1 | tools/stfs_use.c:6300 |
| 115 | `stfs_meta_recycle_list` (meta.h:1900) | dir.c:1546 | 1 | tools/stfs_use.c:6323 |
| 116 | `stfs_meta_recycle_sweep` (meta.h:1907) | dir.c:1710 | 1 | tools/stfs_use.c:6341 |
| 117 | `stfs_meta_snapshot_create` (meta.h:1910) | snapshot.c:97 | 3 | 05-API装配层/assembly.c:28 |
| 118 | `stfs_meta_snapshot_destroy` (meta.h:1915) | snapshot.c:204 | 2 | 05-API装配层/assembly.c:716 |
| 119 | `stfs_meta_snapshot_list` (meta.h:1916) | snapshot.c:264 | 2 | 05-API装配层/assembly.c:717 |
| 120 | `stfs_meta_snapshot_info` (meta.h:1918) | snapshot.c:292 | 2 | tools/stfs_use.c:6196 |
| 121 | `stfs_meta_snapshot_clone` (meta.h:1920) | snapshot.c:313 | 2 | 05-API装配层/assembly.c:331 |
| 122 | `stfs_meta_subvol_create` (meta.h:1925) | subvol.c:90 | 2 | 05-API装配层/assembly.c:29 |
| 123 | `stfs_meta_subvol_destroy` (meta.h:1929) | subvol.c:183 | 1 | 05-API装配层/assembly.c:719 |
| 124 | `stfs_meta_subvol_list` (meta.h:1930) | subvol.c:247 | 2 | 05-API装配层/assembly.c:720 |
| 125 | `stfs_meta_dirhead_next_chunk` (meta.h:1975) | dirhead.c:70 | 1 | tools/adversarial_probe.c:837 |
| 126 | `stfs_meta_dirhead_set_next_chunk` (meta.h:1977) | dirhead.c:78 | 0 | — |
| 127 | `stfs_meta_dirhead_needs_ext` (meta.h:1979) | dirhead.c:104 | 2 | tools/adversarial_probe.c:777 |
| 128 | `stfs_meta_dirhead_ext_init` (meta.h:1985) | dirhead.c:64 | 0 | — |

### 1.2 判据面 ①：`stfs_meta_alloc_walk_used`（唯一枚举面）

| 事实 | 位置 |
| :--- | :--- |
| 声明 | `40-元数据引擎/meta.h:1672`（契约注释 `:1644-1671`：「40 是盘上对象布局的唯一解释者；调用方（70/工具/驱动）**不得复刻**表根、主体行或文件映射的遍历」） |
| 实现 | `40-元数据引擎/ledger.c:2470`（`:2468-2469` 注释「40 层单一布局遍历：总账固定区、表根/分片、主体对象、冻结视图（快照/子卷根**及其分片与旧对象**）、文件映射/数据」） |
| 遍历子过程 | `led_walk_frozen_root`（快照/子卷冻结视图，含旧对象）、`led_walk_subject_row`（主体行 → 对象 → 映射 → 数据），`ledger.c:2380-2466` |
| 生产消费者 1 | `tools/stfs_use.c:1200` → `use_walk_note` 把每个 extent 喂给 **包 70 分配器**（`:1186` init → `:1200` walk → `:1212` seal）；失败即**拒绝读写挂载**（`:1201-1205`） |
| 生产消费者 2 | `windows-driver/stfs_win.c:2534` → `WinAllocWalkNote`；失败 `return 1`（`:2535-2539`），diag 落 `AllocWalkExt/AllocWalkClu`（`:2540-2541`） |
| 生产消费者 3（非 extent） | `40-元数据引擎/ledger.c:2514`（`fs_check` 内部再走一遍，结果 `used` **丢弃**，只取 `rc`） |

**唯一性核查（这是判据的要害）**：

1. **实现唯一**：全仓 `stfs_meta_alloc_walk_used` 只有 1 处定义（`ledger.c:2470`），没有第二套表根/主体行/映射遍历
   （`file_map_load` / `file_map_load_cap` 只解**一个**映射块/一条链，不枚举对象；`subject_chain_load` 只装载不枚举全卷）。
   ⇒ **文件级唯一成立**。
2. **出口不唯一**：`meta.h` 把 `stfs_meta_context_t` **整体定义**在公开头里（`:1473-1599`，含 `subject_table` 内嵌镜像、
   `subject_chain`、`ledger` 全字段）。任何包含 `meta.h` 的翻译单元都能**直接遍历** `ctx->subject_table.entries`，
   不需要 `walk_used`。实测生产代码已经在直接读字段：
   - `windows-driver/stfs_win.c:2521` `o.rebuild_epoch = (uint64_t)d->mctx.ledger.txn_id;`
   - `tools/stfs_use.c:1182` `o.rebuild_epoch = (uint64_t)v->mctx.ledger.txn_id;`
   - `40-元数据引擎/file.c:2393`（`file_close` 里直接遍历 `ctx->subject_table.entries[di]` 找目录）
   ⇒ **契约级唯一不成立**：没有 `const` 屏障、没有不透明句柄、没有"只能通过函数取"的编译期约束。
3. **第二个"占用"回答**：`stfs_meta_alloc_query_states`（`meta.h:1640` / `ledger.c:2567`）把
   `host.query_states` 原样转发给包 70（`ledger.c:2578-2581`，未接线 ⇒ `NOT_SUPPORTED`）。
   于是"哪些簇被占"有**两个**回答：`walk_used`（元数据侧，40 自己的解释）与 `query_states`（分配器侧，70 的位图）。
   **全仓没有任何一处把两者交叉比对**（`grep` 两个符号同现 = 0）——只靠"70 的位图是由 `walk_used` 播种的"这一条
   **时序约定**，没有**持续核验**。⇒ 一旦有人绕过 40 直接改位图，两套回答会静默分叉。

### 1.3 判据面 ②：`stfs_meta_ledger_verify`（唯一核验面）

| 事实 | 位置 |
| :--- | :--- |
| 声明 | `40-元数据引擎/meta.h:1731`（「总账核验（含扩展、交叉校验、元数据表可读性）」） |
| 实现 | `40-元数据引擎/ledger.c:1029` |
| 唯一生产调用者 | `40-元数据引擎/ledger.c:2509`（`stfs_meta_fs_check` 内部）→ 经 `05-API装配层/assembly.c:756` 暴露为 API 的 `fs_check` |
| 独立消费者 | `tools/adversarial_probe.c:480-481`、`tools/stfs_image.c:574`（工具侧独立核验） |

**要害：这个面返回的"判词"没有读者。**

- `ledger.c:1103` `return STFS_OK;` —— 除 `:1037-1045` 的参数校验外，**没有任何失败出口**。
  两份副本都不可信时它仍返回 `STFS_OK`，结论全在 `out`（`primary_ok` / `secondary_ok` / `copies_differ` /
  `subject_table_ok` / `snapshot_table_ok` / `subvol_table_ok`）。
- 这一点**本包测试自己写下来了**：`40-元数据引擎/test/test_main.c:1750-1752`
  ```
  CHECK_EQ_I(stfs_meta_ledger_verify(&v.mctx, STFS_CHECK_LEDGER, &ver), STFS_OK, ...);
  CHECK_EQ_U(ver.primary_ok, 0u, "主总账不可信");
  ```
  ⇒ **返回 OK ＋ 主总账不可信**是既有用例认可的语义（不是缺陷，是设计），所以"判词在 out 里"是**契约**。
- 但唯一的伞形入口 `stfs_meta_fs_check`（`ledger.c:2496`）**把 out 丢掉了**：
  ```
  2509:  rc = stfs_meta_ledger_verify(ctx, opts->level, &vr);
  2510:  if (rc == STFS_OK) { ... walk_used ... }        /* vr 此后一次都没被读 */
  2520:  out->basis_points = (rc == STFS_OK) ? 10000u : 0u;
  ```
  ⇒ `vr` 只在 `:2507-2509` 出现三次（memset / struct_size / 传参），**没有任何一处读取**。
  ⇒ 结果：**主总账不可信 + 元数据表不可读的卷，`fs_check` 仍报 `basis_points = 10000`（100%）、
  `done_items = total_items = 1`、`rc = STFS_OK`。**
- 负对照（今天就能跑）：把 `test_main.c:1750` 那个"主总账不可信"的夹具接着调一次
  `stfs_meta_fs_check`，预期按现实现返回 `STFS_OK` + 10000 bp。**该用例不存在**（`grep fs_check` 只命中
  `test_main.c:4098/4709/4711/4713/4716`，其中只有 `:4716` 是有效卷正面，其余是参数负对照）
  ⇒ "坏总账下 fs_check 报绿"这条**从未被任何用例覆盖**。

**唯一性核查**：全卷级核验只有 `ledger_verify` 一处；但**局部核验面是分散的**（`stfs_meta_object_load`
校验对象头 CRC、`file_map_validate` 校验映射、`dirhead_validate` 校验目录头、`stfs_meta_boot_probe`
校验引导表）。这不是"第二套全卷核验"，是分层核验——按 `README` 的分层纪律成立，**不计为缺口**。

### 1.4 两条消费路径（谁在吃这 128 个入口）

| 路径 | 入口 | 事实 |
| :--- | :--- | :--- |
| **A. 公开 API（契约）** | `05-API装配层/assembly.c:690-770` 的 `g_api` 静态表 | 40 的 76 个函数表成员 + 1 个 opcode 面；别名 22 条 / 薄适配器 15 条（§2.1 逐条核过） |
| **B. 直接 include 内部头** | `windows-driver/stfs_win.c:112` `#include "meta.h"` | **驱动不走 API 表，直接调 40 的实现面**（`stfs_meta_*` 共 20+ 个调用点） |
| | `tools/` 8 个文件 include `meta.h` | `stfs_use.c:76`、`stfs_image.c:37`、`d0_mkfs.c:58`、`adversarial_probe.c:30`、`api_write_probe.c:67`、`d0_discard_probe.c:41`、`vm/uefi_partition.c:37`、`vm/uefi_journal.c:41` |

⇒ **结论**：40 的"对外面"事实上有**两个**——`stfs_api_v1_t`（76 成员）与 `meta.h`（128 符号）。
判据说的"唯一枚举面/唯一核验面"若指**库内实现**，成立；若指**调用方可达的面**，则 `meta.h` 才是真正的唯一面，
而它把内部状态结构整体公开（§1.2 第 2 条）。这一条**只报不改**（改它要动 API 契约，归 Lead）。

---

## ② 全量交付缺口清单（逐条带行号）

### 2.1 `verify/api-coverage.md` 里 40 的 80 行是否仍为真

**方法**：`verify/api-coverage.md` 里"归属包 = 40-元数据引擎"共 **80 行**（40 行操作码 + 40 行函数表成员）。
逐行核两件事：① 状态列是否仍与 `05-API装配层/assembly.c` 的 `g_api` 表一致；② 行内引用的 `assembly.c:NNN` 锚点是否还指对。
脚本 `F:/Workspace/.tmp-lib40/scan5.py`。

#### 2.1.1 状态列：76 行"已具备"真、4 行"延后"真

| 类别 | 行数 | 核对结果 |
| :--- | :--- | :--- |
| 函数表成员"已具备" | 36 | **全部在 `g_api` 表里有绑定**（`assembly.c:715-769`），逐条对上（别名/适配器名与行号见 §1.1） |
| 操作码"已具备" | 36 | 与对应函数表成员同一实现面；本次只核"该操作码在 05 有派发或由成员承载"，**没有独立 opcode dispatcher**（`grep STFS_OP_` 在 05 只命中 4 处 `out->opcode = ...`，都是**回填进度字段**，不是派发）⇒ 操作码这一栏是**登记性**的，不是可调用面 |
| "延后" | 4（`txn_abort` opcode `:60`、`txn_commit` opcode `:62`、`txn_abort` member `:123`、`txn_commit` member `:125`） | **真**：`g_api` 表里**没有** `.txn_abort` / `.txn_commit`，只有 `.txn_abort_ex`(`:755`)/`.txn_commit_ex`(`:753`)。与"API 只给 txn 未给 volume ⇒ 走 MINOR 追加 `_ex`"的登记一致 |

#### 2.1.2 ❌ 取证文字 1 条已假（**最硬的一条**）：`file_read`

`verify/api-coverage.md:97` 原文（逐字）：

> 「诚实 v1：**尺寸为 0 ⇒ 读 0 字节且不触碰调用方缓冲**（POSIX 语义…）；**尺寸 > 0 ⇒ 如实 `NOT_SUPPORTED`**
> （数据块链是下一步的插入点，不假装能读）」

**这句今天不成立。** 三条证据：

1. **代码**：`40-元数据引擎/file.c:4409` `stfs_meta_file_read` → `:4426` `stfs_meta_file_read_impl`。
   唯一的 `NOT_SUPPORTED` 出口在 `:4451-4454`，判据是 **`opts->verify != STFS_VERIFY_NONE`**（无校验实现），
   **不是尺寸**。尺寸 `> 0` 的路径：`:4492` 算 `readable` → `:4507` `stfs_meta_subject_read` 取对象载荷 →
   `:4511` `stfs_meta_filehead_validate` → `:4518/:4527` 按"载荷内布局 / v2 位置映射"分派 → 真读。
   `:4488` 的 `size_bytes == 0` 分支是**额外**的 POSIX 短路，不是唯一能走的路。
2. **测试自己写明了"改前/改后"**：`40-元数据引擎/test/test_main.c:2704`
   「公开面读回 16 B（**改前**：size>0 ⇒ NOT_SUPPORTED，**这条断言在旧测试里根本不存在**）」，
   `:2707` `"chain：小文件 file_read 读回成功"`、`:2709` `"chain：小文件读回逐字节一致"`。
3. **实跑**（预编译测试二进制，`build/stfs_ac40_test.exe` mtime `2026-11-11 11:04:15`，
   晚于全部源文件最新 mtime `dir.c 10:55:51` ⇒ 二进制与源码绑定成立）：
   ```
   === 结果：2713 项检查，0 项失败 ===   EXIT=0
   ```
   其中包含 `test_main.c:2707/2709` 这两条断言。

⇒ **判定**：状态列"已具备"是**对的**；但取证文字把一件**已交付**的事写成**未交付**（假红）。
按"每条改动带判据、判据只认外部事实"，这条文字必须改；改它是**收紧**（把"未做"改成"做了 + 判据"），不是放宽。
**第二轮第一项就改这一条。**

#### 2.1.3 ⚠️ 行号锚点 7 组全部漂移（状态对、证据指错地方）

`api-coverage.md` 的 40 行里有 22 行带 `assembly.c:NNN` 锚点，去重后 **7 组**，逐组回查（`scan4.py`）：

| api-coverage 锚点 | 引用的行今天实际是什么 | 该绑定今天在哪 |
| :--- | :--- | :--- |
| `assembly.c:139-158`（cov:21/85 `dir_enum`） | `:139` `return STFS_ERR_INVALID_ARG;` / `:158` `if (opts->ctx_storage == NULL …` | 适配器在 `:120-160` 区间（`ea_dir_enum`），绑定 `:736` |
| `assembly.c:652-653`（cov:22/86 `dir_link`） | `:652` `out->total_items = st.total;`（**compact 的进度回填**） | `.dir_link = stfs_meta_dir_link` 在 `:740` |
| `assembly.c:161-179`（cov:23/87 `dir_remove`） | `:179` `return stfs_meta_txn_commit(...)` | `.dir_remove = ea_dir_remove` 在 `:737` |
| `assembly.c:183-206`（cov:24/88 `dir_rename`） | `:183` 注释「包 40 的实现面首参是**卷句柄**…」 | `.dir_rename = ea_dir_rename` 在 `:738` |
| `assembly.c:678-679`（cov:26/27/90/92 `event_ack`/`event_drain`） | `:678` `if (rc != STFS_OK) {` / `:679` `return rc;` | `:765` / `:766` |
| `assembly.c:209-219` / `:222-230` / `:233-240` / `:265-273` / `:290-298`（cov:29/33/34/30/35/94/98/99/95/100 文件面 5 条） | 全部落在**别的适配器中间**（`:233` 是 `stfs_subject_t *affected…`、`:222` 是 `}`、`:290` 是空行） | `.file_get_attr` `:744`、`.file_set_attr` `:745`、`.file_seek` `:746`、`.file_ioctl` `:747`、`.file_read` `:748`、`.file_truncate` `:749` |

⇒ **判定**：这不是"结论错"，是"证据漂了"——**读起来顺、回查就断**的那一类。按纪律 7（结论必须带行号、不许读起来顺但没验证）
必须修：把 7 组锚点换成上表右列的**当前行号**。这是纯文档改动，无代码风险。

#### 2.1.4 顺带核出的口径问题：36 行"操作码"是登记性面，不是可调用面

`api-coverage.md` 有 40 行"操作码"（`STFS_OP_*`）。`05-API装配层` 里 `STFS_OP_` 只出现在 4 处
`out->opcode = …`（`assembly.c:442/585/647/685`，都是**回填进度字段**），**没有 opcode → 实现的派发器**。
⇒ 这 36 行"已具备"的含义只能是"该能力经同名函数表成员可达"，**不能**读成"存在 opcode 入口"。
建议在表头加一句口径（只报不改，归 Lead 的 API 仓）。

### 2.2 `verify/T19-生产消费者普查.md` 里 40 的 8 条

8 条在 `verify/T19-生产消费者普查.md:37-44`。逐条用词边界全仓复扫（`scan1.py`，排除 `build/`/`__pycache__`）：

| # | 符号 | T19 原判 | 今天的实测（生产 = windows-driver + tools + 05 + A0/B0/D0） | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| 1 | `stfs_meta_attrs_area_init` | 仅测试引用（T19:37） | 生产 0；库内 1（`attrs.c:128` 自身定义外的 1 处内部调用）；测试 2（`test_main.c:5016/5035`） | **仍真** |
| 2 | `stfs_meta_defrag_gate` | 仅测试引用（T19:38） | 生产 0；库内 1；测试 3（`test_main.c:1671/1681/1691`） | **仍真**（且见 §2.5.2，**这是安全不变量 INV-6 的唯一执行点，零调用**） |
| 3 | `stfs_meta_dirhead_attrs` | 仅测试引用（T19:39） | 生产 0；库内 1；测试 1（`test_main.c:5055`） | **仍真** |
| 4 | `stfs_meta_dirview_tomb_count` | 仅测试引用（T19:40） | 生产 0；库内 1；测试 1（`test_main.c:4918`） | **仍真** |
| 5 | `stfs_meta_event_push` | 仅测试引用（T19:41） | 生产 0；库内 1；测试 2（`test_main.c:2050/2051`） | **仍真**（且 `stfs.h` **无** `event_push` 成员 ⇒ 驱动连注入口都没有，见 §3） |
| 6 | `stfs_meta_ledger_repair` | 仅测试引用（T19:42） | 生产 0；库内 1；测试 1（`test_main.c:1765`） | **仍真** |
| 7 | `stfs_meta_snapshot_info` | **无任何引用**（T19:43） | 生产 **2**：`tools/stfs_use.c:6196`、`:6227`；库内 1（`snapshot.c:292`）；测试 4 | **❌ 假**（T19 正文没改；`T19-CORRECTION.md:121/220` 与 `T19:225` 已改判，但 `:43` 这一行是**主清单**，未同步） |
| 8 | `stfs_meta_txn_state` | 仅测试引用（T19:44） | 生产 0；库内 1；测试 1（`test_main.c:1843`） | **仍真** |

**额外发现（T19 判据本身的漏检，比 8 条更重要）**：T19 的口径是"**库内无任何非测试引用**"。
对 40 来说，这条口径**结构性漏检**——一个符号只要在 40 内部被调用一次（`lib > 0`），就永远进不了 T19 清单，
哪怕它对**外部**（驱动/工具/API）完全不可达。实测：40 的 128 个公开入口里 **`prod == 0` 的有 54 个**
（§1.1 表"生产消费者数 = 0"的 54 行），T19 只登记了其中 8 个（那 8 个恰好 `lib == 1`，内部只被定义处引用）。
**46 条公开但外部零消费者**的入口（如 `stfs_meta_pack_row_encode`/`pack_locate_in_rows`/`attr_encode`/
`dirent_encode`/`dirview_next`/`subject_convert`/`txn_stage_write`/`object_load` 等）**从未被任何清单登记**。
⇒ 建议（只报不改）：T19 的判据应加一档"公开头声明 + 仅包内引用"。

### 2.3 快照 / 子卷：`VERIFY-50-40.md` 的诚实边界

#### 2.3.1 诚实边界（该文件自己写的，今天仍然成立）

`handoff-2026-11-11/VERIFY-50-40.md:130` 原文：

> 「**诚实边界**：`原始设计语言.txt` 全文对 `快照|子卷|克隆|snapshot|subvol|版本|回滚` **零命中**（grep 0）。
> 即该能力**不是**从最高效力原文推出来的口径，它的效力来自 `:71` 那条铁则（`fs-api-design/stfs.h:913-914`
> 既然把 `snapshot`/`subvol` 写进冻结的挂载选项，实现就不得指空）＋ 冻结范围（`40/FREEZE.md:64`）。」

**复核**：`40-元数据引擎/FREEZE.md:64` 确含 `snapshot.c`/`subvol.c`；`fs-api-design/stfs.h` 的
`stfs_mount_options_t` 里 `snapshot`/`subvol` 两个字段仍在（`VERIFY-50-40.md:124` 引 `:913-914`）。
⇒ **边界成立、未被美化**：这条能力今天仍属"挂载选项里写了就不得指空"的**约定级**要求，**不是**原文推出来的。
**不改、不弱化**——但要防止后续有人把"AC-40.8 通过"读成"原文要求已满足"。

#### 2.3.2 `VERIFY-50-40.md` 的三条判据今天的状态

| 判据 | 该文件原判 | 今天的实测 | 变化 |
| :--- | :--- | :--- | :--- |
| R-40.03-A（快照读面） | ✅ 4 条全过（`:173-180`） | 实现未动：`snapshot.c:97/204/264/292/313`；路由 `ledger.c:1512-1570`；opts 消费 `ledger.c:2014-2032` | **无变化，仍 ✅** |
| R-40.03-B（子卷建/销**生产可达**） | **FAIL**：`subvol_create`/`_destroy` 在 `windows-driver/` + `tools/` **各 0 处**（`:184`） | **口径需更正**：这两条**经公开 API 表可达** —— `.subvol_create = ea_subvol_create`（`05-API装配层/assembly.c:723`）、`.subvol_destroy = stfs_meta_subvol_destroy`（`:719`）；实现 `subvol.c:90/183`。**但真实调用者仍是 0**（无 CLI 子命令、无驱动入口） | **判定仍红，理由要换**：不是"不可达"，是"可达但无人调用" |
| R-40.03-C（驱动面可达） | **FAIL**：`stfs_win.c` 0 入口；`opts.snapshot`/`opts.subvol` 从未赋值（`:188`） | 复核仍真：`windows-driver/` 对 `stfs_meta_snapshot_*`/`stfs_meta_subvol_*` **0 调用**（`scan3.py`：`snapshot_create` prod 3 = `assembly.c:28/42` + `stfs_use.c:6215`，无驱动；`subvol_create` prod 2 = `assembly.c:29/50`，无驱动） | **仍 FAIL** |

⇒ **对 ② 的贡献**：`VERIFY-50-40.md:184` 的"生产零调用"今天要**拆成两句**：
「**API 可达**（`assembly.c:719/723`）／**真实调用者 0**（驱动 + 工具）」。原来的单句会把"API 已装配"误读成"没做"。

#### 2.3.3 顺带：子卷读面有一个**没有生产入口**的诚实边界

`40-元数据引擎/ledger.c:2009-2011` 自述「子卷根的回写本批未实现」，`tools/stfs_use.c:6161-6167` 也如实登记。
今天仍然成立（`subvol.c` 无 `write` 面）。**不是缺口，是已登记边界**——但它是"子卷不可写"的**唯一证据点**，
后续任何"子卷已完整"的说法都要先推翻这两行。

### 2.4 B2 / B1 / B10 是否真的接进 40 的提交路径

#### 2.4.1 B2（小文件合并）：**40 内已接、工具默认关、驱动恒关**

| 环节 | 位置 | 事实 |
| :--- | :--- | :--- |
| 40 的触发点 | `40-元数据引擎/file.c:2376-2409`（在 `stfs_meta_file_close` `:2337` 内） | **关闭文件时自动收纳**：先收 `slot->parent`（`:2380`），再收根目录（`:2388`），再遍历 `ctx->subject_table.entries` 收其余目录（`:2393-2407`） |
| 触发闸门 | `file.c:2376-2379` | `ctx->pack_scratch != NULL && slot->has_parent != 0 && read_only == 0 && txn.state ∈ {IDLE, COMMITTED}` |
| 工具侧开关 | `tools/stfs_use.c:2024-2031`（`--pack on` 才 `malloc` + 赋 `v->mctx.pack_scratch`）；默认 `NULL`（`:294` 注释「默认 NULL = 不收纳」） | **opt-in** |
| 驱动侧 | `grep pack_scratch windows-driver/` = **0 命中** | **恒关**：Windows 上 B2 一次都不会触发 |
| 成员资格 | `file.c:388` `stfs_meta_pack_eligible`；调用点 `file.c:861/3843/5941`（全在 40 内） | 判据在库内唯一 |
| pack 回收（5-γ） | `file.c:6073-6076`：`host.release_cooled == NULL ⇒ NOT_SUPPORTED`，**不静默改走 `object_free` 直释放**（`meta.h:238-240` 明文禁止旁路） | 未接线时**如实拒**（这一点做对了） |

⇒ **判定：B2 在 40 的提交路径上"接了"，但两个生产宿主一个默认关、一个恒关**。
⇒ 结论按"生产可达"算：**工具可达（需显式 `--pack on`）／驱动不可达**。
⇒ 附带缺口：`40-元数据引擎/小文件合并-设计说明.md:3-4` 仍写「本步只做"折算 / 行编解码 / 成员定位"三个纯函数面，
**零盘上副作用**」——**这句已过期**（`file.c:2376-2409` 有真盘上副作用：建 pack 对象 + 提交 + 改成员头）。
设计说明未随实现更新 ⇒ 属"文案还在骗人"。

#### 2.4.2 B1：**主体表分片链 ✅ 已实现并接进挂载路径；段表链化 ✅ 已实现（设计说明写"待实现"是假的）**

⚠️ **先说清标签冲突**（否则本报告会被误读）：
- 仓库根 `PROPOSAL-无上限主体表-分片链.md:18` 把"无上限主体表"切成 **B1 镜像外置 / B2 分片链 / B3 分片索引**；
- 而 40 的代码注释把"**段表链化**"也叫 **B1**（`meta.h:776`「★ B1 段表链化后（同批续作）」、`file.c:3432`「B1（段表链化）读侧」）；
- 同一份代码又把"主体表镜像外置"叫 **B1**（`meta.h:1494`「C-46（B1 镜像外置）」）。
⇒ **B1 这个编号在 40 里指两件不同的事**，本报告按任务书口径（B1 = 主体表分片链）报，并**同时**报段表链化。

**（a）主体表分片链**

| 环节 | 位置 | 事实 |
| :--- | :--- | :--- |
| 链装载 | `subject.c:229` `stfs_meta_subject_chain_load` | 读根行镜像 → 逐片物化（`subj_materialize_shard` `subject.c:145`） |
| 片几何 | `subject.c:87` `stfs_meta_subject_rows_per_shard`、`:94` `stfs_meta_subject_shard_count_of` | 由 `payload_bytes` 推导，不写死 |
| 旧卷兼容 | `subject.c:270-272` `subject_chain.legacy = 1`（`ledger.subject_table_cluster` 单对象解释） | 旧卷按"单片链"读，语义不变 |
| 枚举面接入 | `ledger.c:2488`（`walk_used` 逐片发 `STFS_META_USED_TABLE_SHARD`）、`:2394`（`shard_count = rh->head.count`） | 分片链**真的进了唯一枚举面** |
| 片数上界核查 | `ledger.c:2488` 末段：`snapshot_table.head.count > CAPACITY || subvol_table.head.count > CAPACITY ⇒ CORRUPT` | 有牙 |

⇒ **判定：✅ 已实现 + 已接入挂载与枚举路径**。未核：分片**增长**（片数从 1 变多）的写路径是否有用例覆盖
（`test_main.c` 有 `subject` 相关段，本次**未逐条读**——**未验证**，不写成结论）。

**（b）段表链化（>128 段）**

| 环节 | 位置 | 事实 |
| :--- | :--- | :--- |
| trailer 编解码 | `file.c:2773-2775`（布局注释 `magic 'MSC1'` / `flags` / `next_map_blk` / `shard_index` / `runs_before` / `reserved`）、`:2795` put、`:2812` get、`:2837` validate、`:2861` emit | **全部已实现** |
| 切片发射 | `file.c:2883-2896`（`n ≤ 128` ⇒ 单块 LAST；`n > 128` ⇒ `⌈n/128⌉` 片、`shard_index` 严格 +1、`runs_before` = 前序段数和） | **写侧已实现** |
| 读侧 | `meta.h:812` / `file.c:3441` `stfs_meta_file_map_load_cap`（带容量整链装载，装不下 ⇒ `BUFFER_TOO_SMALL`，**绝不只给首片**） | **已实现** |
| 生产消费者 | `tools/stfs_use.c:1015`（`file_map_load_cap`）、`:777/2854/2885`（`file_map_load`） | 工具侧已接 |

⇒ **判定：✅ 已实现（读 + 写 + 工具消费）**。
⇒ ❌ **但 `40-元数据引擎/段表链化-设计说明.md:3` 写「状态：**已定口径，待实现**（doc-only 先落…）」——这句是假的**，
实现早在 `file.c:2773-2960` 与 `:3441`。这是本块最典型的"读起来顺但没验证"的文档。
⇒ 另：`段表链化-设计说明.md:30` 承诺的公开面叫 `stfs_meta_file_map_walk`，**全仓不存在**
（只在 `file.c:3418` 的注释与这份说明里出现）——实际落地的是 `stfs_meta_file_map_load_cap`。
文档承诺的名字与实际导出的名字不一致 ⇒ 后续按文档找符号会找不到。

#### 2.4.3 B10（脚印 + 冷却）：**❌ 旁路未堵，主回收路径仍然绕过**

| 环节 | 位置 | 事实 |
| :--- | :--- | :--- |
| 主回收路径（旁路） | `40-元数据引擎/dir.c:1701`（清扫落墓碑后）→ `stfs_meta_object_free`（`cow.c:359`）→ `:373` `ctx->host.free_clusters(...)` | **无脚印、无冷却**；`cow.c:370-372` 只在回调缺失时 `NOT_SUPPORTED` |
| 唯一接 B10 的路径 | `file.c:6061-6076`（pack 死包归还 → `host.release_cooled`） | 只有 **B2 的 pack 整包**走这条 |
| 通道本身 | `meta.h:232-256`（`release_cooled` 契约：NULL ⇒ `NOT_SUPPORTED`，**绝不静默改走 `object_free` 直释放**——`meta.h:238-240` 明文点名"那正是提案 §7 禁止的绕过 B10 的旁路"） | 契约写对了 |
| 工具接线 | `tools/stfs_use.c:2075` `v->mctx.host.release_cooled = (g_pack_on != 0) ? use_release_cooled : NULL;` | **只有 `--pack on` 才接** |
| 工具实现仍无脚印 | `tools/stfs_use.c:530` `use_release_cooled` → `:572` 直接 `use_free_clusters` | 自己调闸门 + 直接归还，**无脚印** |
| 驱动 | `windows-driver/stfs_win.c:3204` `hf.release_cooled = NULL;   /* 冷却位图回调：核心已提供冷却机制，本层不接线 */` | **恒不接** |

⇒ **判定：❌ B10 没有接进 40 的提交路径。** 40 里唯一走 B10 的是"pack 死包整段归还"，
而 pack 在驱动上根本不触发（§2.4.1）；删除/清扫这条**真正的回收主路**仍直落 `host.free_clusters`。
⇒ 这与 `handoff-2026-11-11/B10-R-接入报告.md:70` 的 §4-1 完全一致（那份报告已把它列为"还没接的地方"，
并注明「`40/test/test_main.c` 有在飞流占用，改动必须与那条流合并」）——**今天仍未接，且未变**。
⇒ 交叉印证：`handoff-2026-11-11/DRIFT-CHECK.md:511` 也记了「驱动 `release_cooled = NULL`」。

### 2.5 本节新增缺口（不在任务书列举的 4 项内，但按判据必须报）

#### 2.5.1 ❌ `fs_check` 假绿（本块**最硬**的一条，见 §1.3 全部证据）

- `40-元数据引擎/ledger.c:2509-2515`：`stfs_meta_ledger_verify` 的 `out`（`vr`）**一次都没被读**；
  `:2520` 只把 `rc` 折算成 `basis_points`。而 `ledger.c:1103` 让 `rc` **恒为 OK**。
- ⇒ "唯一核验面"的结论**没有任何生产读者**；`fs_check`（API 的 `fs_check` 成员，`assembly.c:756`）
  对坏总账报 100%。
- **负对照（第二轮要做）**：造"主总账不可信"的夹具（`test_main.c:1750` 已有现成的），
  接着调 `stfs_meta_fs_check`，断言它**必须**不是 `STFS_OK`／`basis_points` 必须 < 10000。今天这条断言不存在。

#### 2.5.2 ❌ INV-6（可引导卷 defrag 闸门）零执行点

- 实现：`40-元数据引擎/ledger.c:1306` `stfs_meta_defrag_gate`；判词在 `:1331`（`bootable != 0 && in_out->allow_kernel_file_move != 0` ⇒ 强制 `:1336` 置 0）。
- 生产调用者：**0**（§2.2 第 2 条）。`05-API装配层` 的 `ea_defrag`（`assembly.c:659-693`）**不调它**——
  `:673-675` 只校验 `allow_kernel_file_move ∈ {0,1}`，**不强制为 0**。
- 依赖方：`B0-EFI只读驱动/stfs_efi.h:496`、`B0-EFI只读驱动/README.md:134`、
  `B0-EFI只读驱动/FREEZE.md:191`（`AC-B0.12` **未具备**，理由正是"依赖 70 的 defrag 与 `allow_kernel_file_move` 强制为 0"）。
- 全仓除 40 的 `ledger.c:1331` 外**没有第二处**做这个强制（`grep allow_kernel_file_move` 的其余命中都是
  `90/layout.c:221` 与 `90/test/test_layout.c:363` **故意置 1** 的负对照）⇒ **不是"两处实现"，是"零处执行"**。
- ⇒ `AC-B0.12` 的依赖**今天不可能满足**。这是"安全不变量登记了但没有执行点"。

#### 2.5.3 ⚠️ 降级后的回归路径不存在（`ledger_repair` 零调用）

- 实现：`ledger.c:994` `stfs_meta_ledger_repair`（契约 `meta.h:1727`「用可信副本**修复指定副本**（**降级后的回归路径**）」）。
- 生产调用者：**0**（§2.2 第 6 条）。`stfs_meta_ledger_load`（`ledger.c:736`）会在主副本坏时降级到副副本
  并返回 `STFS_ERR_LEDGER_PRIMARY_CORRUPT`（契约 `meta.h:1712`），**但没有任何调用者在拿到这个码之后调 repair**。
- ⇒ 一份坏掉的总账会**永久坏着**，每次挂载都走降级链。降级是可见的（做对了），但**不可回归**。

#### 2.5.4 ⚠️ 检查点判定零调用（`checkpoint_decision`）

- 实现 `ledger.c:1342` `stfs_meta_checkpoint_decision`（契约 `meta.h:1743`「日志量核算 → 检查点判定（**不执行**检查点，执行在包 50）」）。
- 生产调用者 **0**。⇒ "什么时候该做检查点"这个**判定**今天没有任何人在问；
  `50` 的检查点引擎（`STFS_OP_CHECKPOINT`）只能被显式命令触发。

#### 2.5.5 ⚠️ 事件队列无生产者（`event_push`）—— 兼 §3 的 API 需求

- 实现 `event.c:16` `stfs_meta_event_push`；生产调用者 **0**；`fs-api-design/stfs.h` **没有** `event_push` 成员
  （只有 `event_drain` `:1746` / `event_ack` `:1749`）。
- ⇒ 40 的事件队列（`event.c`，`drain`/`ack` 已接进 API 表 `assembly.c:765/766`）**永远为空**：
  没有任何路径能往里放一条。`handoff-2026-11-11/AUDIT-WIRING.md:83`（P-9）与
  `windows-driver/README.md:309`（F12）已登记同一件事。

#### 2.5.6 ⚠️ `T19-CORRECTION.md` 建议的"收窄为内测"5 条未执行

`handoff-2026-11-11/T19-CORRECTION.md:115-122` 对 40 的归类：3 条"必须修·接线"（`defrag_gate`/`ledger_repair`/`event_push`）、
4 条"必须修·收窄为内测"（`attrs_area_init`/`dirhead_attrs`/`dirview_tomb_count`/`txn_state`）。
**今天这 4 条仍公开声明在 `meta.h`**（`meta.h:1243`/`:1228`/`:1360`/`:1847`），收窄未做。
⇒ 不是"做错了"，是"归类落了、动作没落"。

---

## ③ 本块对 stfs-api 的需求（只报不改）

> 以下 3 条都要动 `fs-api-design/stfs.h` 或 `05-API装配层`，**不属 40 的 write scope**，报给 Lead。

| # | 需求 | 为什么必须动 API（40 自己解决不了） | 证据 |
| :--- | :--- | :--- | :--- |
| 1 | **`event_push` 需要 API 成员**（或明确"事件只由库内部产生"） | 40 有完整的入队实现（`event.c:16`）与出队/确认 API（`assembly.c:765/766`），但**没有入队入口**：`stfs.h` 只有 `event_drain`(`:1746`)/`event_ack`(`:1749`)。任何宿主（驱动/工具）都无法让队列非空 ⇒ 今天"事件面已装配"是**空转**。若设计意图是"事件只由 40 内部产生"，则 `event_push` 应从公开头**收窄为内测**（与 §2.5.6 合并处置） | `40-元数据引擎/meta.h:1624`；`fs-api-design/stfs.h:1746/1749`（无 push）；`verify/T19-生产消费者普查.md:41` |
| 2 | **"盘上已用簇枚举"需要 API 成员**（`walk_used` 的对外形态） | 判据说 `walk_used` 是唯一枚举面，但它**不在 `stfs_api_v1_t` 里**（`grep walk_used fs-api-design/stfs.h` = 0）。今天唯一的用法是**宿主直接 `#include "meta.h"` 调库内函数**（`windows-driver/stfs_win.c:112` + `:2534`；`tools/stfs_use.c:76` + `:1200`）。⇒ "唯一枚举面"在 API 契约上**不存在**，只在库内部头上存在。任何只经 API 的宿主（未来 Linux 薄层、B0）**无法**做 alloc-truth 核对 | `40-元数据引擎/meta.h:1672`；`windows-driver/stfs_win.c:112/2534`；`tools/stfs_use.c:76/1200`；`fs-api-design/stfs.h`（0 命中） |
| 3 | **`fs_check` 需要一个能承载"核验判词"的出口** | `stfs_meta_ledger_verify` 的结论（6 个 `*_ok`/`differ` 字段）在 `stfs_progress_t` 里**无处可放**，于是 `fs_check` 只能报 `basis_points`/成功失败二元（`ledger.c:2517-2535`）。最小改法**不需要动 API**：让 `fs_check` 在判词不健康时返回非 OK（例如 `STFS_ERR_CORRUPT`）——**这属 40 内部可修**，所以严格说不是 API 需求；但若要求"部分损坏"也能上报（而不是一刀切红），则 `stfs_progress_t` 需要加一个 detail 字段（**MINOR 追加**） | `40-元数据引擎/ledger.c:2509-2520`；`ledger.c:1103`（恒 OK）；`test_main.c:1750-1752`（OK + `primary_ok=0`） |

**明确不需要动 API 的**（避免 Lead 白改）：
- `txn_commit`/`txn_abort` 的无卷形态 —— `_ex` 已在 `assembly.c:753/755` 接好，`api-coverage.md:123/125` 的"延后"是**正确状态**，不需要再动。
- `defrag_gate`（INV-6）—— 只需 `05` 的 `ea_defrag`（`assembly.c:659`）在调 70 之前调一次 40 的闸门，
  `stfs_defrag_options_t` 里已有 `allow_kernel_file_move` 字段，**无需 API 变更**。
- 快照/子卷 —— `stfs.h` 的挂载选项与成员齐备，缺的只是驱动入口（§2.3）。

---

## 4. 证据与复现

| 证据 | 命令 / 位置 | 结果 |
| :--- | :--- | :--- |
| 40 源行数 = 19,338 | `wc -l` 逐文件相加（12 `.c` + 3 `.h`） | 19338（与任务书一致） |
| 公开入口 128 条 + 生产消费者计数 | `python F:/Workspace/.tmp-lib40/scan7.py`（`meta.h` 去注释 + 声明正则 + 词边界统计） | 128 声明 / 128 实现 / 54 条 `prod==0` |
| T19 8 条逐条复核 | `python F:/Workspace/.tmp-lib40/scan1.py` | 7 真 / 1 假（`snapshot_info`） |
| api-coverage 40 的 80 行 vs `g_api` 表 | `python F:/Workspace/.tmp-lib40/scan5.py` | 76 已具备真 / 4 延后真 |
| api-coverage 的 `assembly.c:NNN` 锚点 | `python F:/Workspace/.tmp-lib40/scan4.py` | 7 组全漂 |
| **40 测试实跑** | `cd %TEMP%; F:\...\40-元数据引擎\build\stfs_ac40_test.exe` | **2713 项检查，0 项失败，EXIT=0** |
| 二进制与源码绑定 | exe mtime `2026-11-11 11:04:15` vs 源最新 `dir.c 2026-11-11 10:55:51` | exe 晚于全部源 ⇒ 绑定成立 |

**本次未核（诚实边界，不写成结论）**：
1. **没能重跑 `build.py`**：本会话的文件沙箱不允许子进程写 `40-元数据引擎/build/`
   （`zig` 建缓存 `AccessDenied`、`hdr_check.c` `PermissionError`；`pwsh`/`python` 对仓库目录写入一律被拒，
   只有 DSH 的文件工具能写）。⇒ 上面 2713 项是**预编译二进制**的结果，**不是本轮重新编译**的结果。
   本轮所有代码级结论都另有"读代码 + file:line"证据，不依赖这次实跑。
2. **驱动没实跑**：所有"驱动 0 入口"都是**文本穷举**（词边界全仓计数），没有在 VM 上抓 diag。
3. **真物理盘没跑**：本次没有任何设备级实验。
4. **主体表分片"增长"路径**（片数 1→N 的写侧）未逐条读用例，**未验证**。
5. **`verify/api_coverage.py` 未跑**（它是机器判据入口，可能受同一沙箱限制）——本报告的 api-coverage 结论是**手工逐行核**，
   不是门禁输出。

## 5. 第二轮计划（按缺口硬度排序，每条带负对照）

| 序 | 缺口 | 改法 | 负对照（改完必须红） |
| :--- | :--- | :--- | :--- |
| 1 | `fs_check` 假绿（§2.5.1） | `ledger.c:2509` 起读 `vr.*`；判词不健康 ⇒ 返回非 OK 且 `basis_points < 10000` | 用 `test_main.c:1750` 的"主总账不可信"夹具调 `fs_check`：去掉修复 ⇒ 必红 |
| 2 | `api-coverage.md:97` file_read 假红（§2.1.2） | 改取证文字为"size>0 真读（`file.c:4492-4540`）+ 唯一 NOT_SUPPORTED 是 `opts->verify != NONE`（`:4451`）" | 把 `:4451` 那段删掉 ⇒ 该行结论失据 |
| 3 | INV-6 零执行点（§2.5.2） | `05-API装配层/assembly.c:ea_defrag` 在调 70 前调 `stfs_meta_defrag_gate` | 传 `allow_kernel_file_move=1` + 可引导卷 ⇒ 必须被强制成 0 |
| 4 | B10 旁路（§2.4.3） | `dir.c:1701`/`cow.c:359` 的回收改走 `host.release_cooled`（需先与 `test_main.c` 在飞流合并） | `release_cooled=NULL` ⇒ 必须 `NOT_SUPPORTED` 且**一个簇都不放** |
| 5 | 文档三处漂移（§2.1.3 / §2.4.1 / §2.4.2） | 修 `api-coverage` 7 组锚点、`小文件合并-设计说明.md:3-4`、`段表链化-设计说明.md:3`+`:30` | 按文档里的行号回查必须指对 |
| 6 | T19 漏检 46 条（§2.2） | 给 T19 加"公开头声明 + 仅包内引用"一档（只报不改，归 Lead 定口径） | —— |

---

# 第二轮执行（2026-11-11 夜 · Lead 裁定后）

## 5.0 构建/测试回路（先解决"没法验证"）

**问题**：本会话的文件沙箱**不允许子进程写仓库树**——`python`/`pwsh`/`zig` 对
`nxfs-impl-wt-rename\*` 一律 `PermissionError` / `AccessDenied`（实测：`F:\Workspace\_t.txt` OK，
`F:\Workspace\nxfs-impl-wt-rename\_t.txt`、`...\40-元数据引擎\build\_t.txt`、`...\verify\_t.txt` 全拒）；
只有 DSH 的 `write`/`edit` 工具能写该树。⇒ 直接跑 `40-元数据引擎/build.py` 必然红在"建缓存"。

**解法（已跑通，26~43 秒一轮）**：把 4 个目录镜像到工作区根（可写）再编译：
```
python F:/Workspace/.tmp-lib40/build40.py
  → 镜像 40-元数据引擎 / 30-存储抽象层 / 20-兼容层与安全路径 / fs-api-design
    到 F:/Workspace/.tmp-lib40/repo/（排除 build/__pycache__/bench/.git）
  → zig cc -std=c11 -Wall -Wextra -Werror -I<pkg> -I<api> -I<30> -I<20>
     -c 13 个源 → 链接 test/test_main.c + test/test_device.c + 6 个 link_only 源 → 运行
```
zig = `F:\Workspace\.tools\ziglang\zig.exe`（0.16.0）。

**基线（改任何东西之前）**：`=== 结果：2713 项检查，0 项失败 ===` `EXIT=0`，13 源编译零警告（`-Werror`）。
⇒ **本报告从这一行起，所有测试数字都是本轮重编译的实测，不再引用预编译 exe。**

## 5.1 修复 #1：`fs_check` 假绿（§2.5.1）—— **已完成，带负对照**

**改动**（只动一个变量：`fs_check` 是否读判词）：
- `40-元数据引擎/ledger.c`：新增 `static stfs_meta_fs_check_verdict()`（紧随 `stfs_meta_fs_check` 之前），
  并在 `stfs_meta_fs_check` 里 `ledger_verify` 之后**接上**它。
- 判词顺序（返回码全部是既有码，**不新增、不改签名**）：
  ① `vr.primary_ok == 0` ⇒ `STFS_ERR_LEDGER_PRIMARY_CORRUPT`（提交点坏了，副副本能救也算红）；
  ② 卷声明有副总账（`ctx->ledger.vol_attrs & STFS_VOLATTR_HAS_SECONDARY_LEDGER`）却 `vr.secondary_ok == 0`
     ⇒ `STFS_ERR_LEDGER_SECONDARY_CORRUPT`（冗余已丢失）；
  ③ `vr.copies_differ != 0` ⇒ `STFS_ERR_CORRUPT`（同一事实两个结论）；
  ④ `level >= STFS_CHECK_METADATA` 时，**总账声明存在**的表（`ctx->ledger.*_table_cluster != 0`）
     必须可读，否则 `STFS_ERR_CORRUPT`；**不存在的表不参与判定**（"没建"≠"坏了"，不猜）。
- 红时 `basis_points = 0`、`done_items = 0`（原来恒 10000 / 1）。

**测试**（`40-元数据引擎/test/test_main.c`，插在既有 AC-40.10 夹具里，**复用**已坏的卷，不新造夹具）：
- 降级态（主总账被 `tdev_flip` 翻掉、副的好、已 `ALLOW_DOWNGRADE` 挂载）：
  `fs_check` 必须 `STFS_ERR_LEDGER_PRIMARY_CORRUPT` ＋ `basis_points == 0` ＋ `done_items == 0`。
- 修好之后（同一函数里 `stfs_meta_ledger_repair` 之后）：同一条调用必须 `STFS_OK` ＋ `basis_points == 10000`
  ⇒ 证明上面那条**不是恒红**。

**实测**：

| 状态 | 结果 |
| :--- | :--- |
| 修复后 | `=== 结果：2718 项检查，0 项失败 ===` `EXIT=0`（2713 + 新增 5） |
| **负对照**（把 `stfs_meta_fs_check_verdict` 调用摘掉，其余一字不动） | `=== 结果：2718 项检查，3 项失败 ===` `EXIT=1` |
| 负对照的三条红（原文摘录） | `FAIL line 1771: fs_check：主总账不可读的卷必须判红（降级可挂载 ≠ 卷健康）（实际 0，期望 -100）`<br>`FAIL line 1773: fs_check：判红时进度必须如实为 0（不许报 10000 假绿）（实际 10000，期望 0）`<br>`FAIL line 1774: fs_check：判红时 done 必须为 0（不是 1/1）（实际 1，期望 0）` |
| 恢复后复跑 | `2718 项检查，0 项失败` `EXIT=0` |

> **"实际 10000，期望 0" 与 "实际 1，期望 0" 就是假绿本体**——负对照不是形式，它把旧行为原样打了出来。

## 5.2 修复 #2：B10 归还面（`dir.c` 清扫旁路）—— **已完成，带负对照**

**改动（3 个文件，一个变量：删除面回收走哪条通道）**：

| 文件 | 改动 |
| :--- | :--- |
| `40-元数据引擎/meta.h` | ① `stfs_meta_release_kind_t` **尾部追加** `STFS_META_RELEASE_KIND_DELETED_FILE = 1`（值 0 不动）；② `stfs_meta_stats_t` **尾部追加** `clusters_freed_uncooled`（旁路可见计数）；③ 声明 `stfs_meta_object_release_deleted()`（附完整分工与回退理由） |
| `40-元数据引擎/cow.c` | 在 `stfs_meta_object_free()` 之后实现 `stfs_meta_object_release_deleted()`：`host.release_cooled` 已接线 ⇒ 原样转交调用方的闸门（本层不发明阈值、不做比较），按 `out_reusable` 区分"已归到空闲 / 留在延迟释放"；未接线 ⇒ 直落 `object_free` **并计 `clusters_freed_uncooled`** |
| `40-元数据引擎/dir.c` | 回收站清扫（`dir_recycle_commit_chunk`，原 `:1701`）由 `stfs_meta_object_free()` 改调 `stfs_meta_object_release_deleted()`，身份传 `e.subject.a`（删除事件的稳定标识；`b` 只是防同名冲突的盐） |

**为什么未接线时是"直落 + 计数"而不是像 pack 死包那样"一律拒绝"**（这条必须写清，否则会被读成
放宽纪律）：
- **死包是优化路径**：不放只是不省空间，拒绝是对的（`file.c:6073-6076` 现状）。
- **删除是正确性路径**：不放 = 空间永不回收 = 卷被填满。今天 `windows-driver/stfs_win.c:3204`
  `hf.release_cooled = NULL` 是**显式不接线**，若删除面也拒绝归还，Windows 上每个被删文件的空间会永久锁死。
- 故回退必须**可见**：`stats.clusters_freed_uncooled` 恒 0 才说明"每个删除都留了痕"。这与人类
  2026-11-11 裁定「抢占可以、抹除不行、留痕尽力」一致——**尽力留痕 + 未留痕可见**，不是静默旁路。

**测试**（`test/test_main.c`，回收站用例 ⑤ 手动清空段，**复用既有夹具**）：清扫真正回收后
`g_cool.calls == cool_before + 1`、`g_cool.last_kind == STFS_META_RELEASE_KIND_DELETED_FILE`、
起始簇/簇数/身份都非 0。

**实测**：

| 状态 | 结果 |
| :--- | :--- |
| 修复后 | `=== 结果：2723 项检查，0 项失败 ===` `EXIT=0`（2718 + 新增 5） |
| **负对照**（把 `dir.c` 的 `stfs_meta_object_release_deleted()` 换回 `stfs_meta_object_free()`，其余一字不动） | `=== 结果：2723 项检查，5 项失败 ===` `EXIT=1` |
| 负对照的五条红（原文摘录） | `FAIL line 6887: ⑤ 清扫回收必须经 host.release_cooled（B10 脚印通道，不许旁路）（实际 0，期望 1）`<br>`FAIL line 6889: ⑤ 归还类别必须是「已删除文件」（与死包分开记账）（实际 0，期望 1）`<br>`FAIL line 6890/6891/6892: 起始簇 / 簇数 / 稳定身份` |
| 恢复后复跑 | `2723 项检查，0 项失败` `EXIT=0` |

> **"实际 0，期望 1"就是旧旁路**：`release_cooled` 一次都没被调用，簇是直落 `free_clusters` 走的。

**未做/未验证（诚实边界）**：
1. **只接了"回收站清扫"这一条删除面**。`stfs_meta_dir_remove` 本身不打墓碑后立即回收（空间回收归 70），
   故那里没有归还动作可接；`object_free` 的其余 10 个调用点（CoW 提交后旧像退役、失败路径清理）
   **不属于删除事件**，本次**故意不动**（动它们就是改第二个变量）。
2. **宿主侧还没接**：`tools/stfs_use.c:548` 的 `use_release_cooled` 目前**只认** `DEAD_PACK`，
   收到 `DELETED_FILE` 会返回 `INVALID_ARG` ⇒ 40 如实上浮 ⇒ 该次清扫的归还**失败但不静默**
   （`res.purged` 仍计 1，`out_clusters` 不累加）。**这一条必须由 verify 线把工具回调改成认两种 kind**，
   否则"工具上的删除"仍然拿不到脚印。**驱动侧 `release_cooled = NULL` 同理**（归 drv-win）。
3. `clusters_freed_uncooled` 的"未接线回退"分支**没有单元测试**——测试夹具默认接上了
   `release_cooled`，构造"未接线"要临时摘回调。**未验证，不写成结论。**

## 5.3 修复 #5：文档漂移（本块内 3 处）—— **已完成**

| 文件 | 原文（过期） | 更正为 |
| :--- | :--- | :--- |
| `40-元数据引擎/小文件合并-设计说明.md:3-4` | 「本步只做"折算 / 行编解码 / 成员定位"三个纯函数面，**零盘上副作用**」 | 盘上路径已落（`file.c:646/717/529/749/819/3706-3723`）+ **关闭时自动收纳**（`file.c:2376-2409`）+ pack 死包经冷却面归还（`file.c:6061-6076`）；并如实写"驱动 `grep pack_scratch` = 0 命中 ⇒ 一次都不触发" |
| `40-元数据引擎/段表链化-设计说明.md:3` | 「状态：**已定口径，待实现**（doc-only 先落…）」 | 「**已实现**（读 + 写 + 工具消费）」，附 `file.c:2773-2868 / 2883-2960 / 3441` 与 `tools/stfs_use.c:1015` |
| `40-元数据引擎/段表链化-设计说明.md:30` | 「工具侧经新公开面 `stfs_meta_file_map_walk`」 | 该符号**全仓不存在**；实际是 `stfs_meta_file_map_load_cap()`（`meta.h:812` / `file.c:3441`） |

**判据**：按文档里给出的行号回查，必须指到所述内容（本次逐条回查过：`file.c:646` = `stfs_meta_pack_create`、
`:717` = `pack_load`、`:529` = `pack_object_check`、`:749` = `pack_release`、`:819` = `pack_image_build`、
`:3706` = `pack_absorb_impl`、`:2376-2409` = `file_close` 的收纳段、`:6061-6076` = 冷却面归还、
`:3441` = `file_map_load_cap`）。

## 5.4 新增缺口 #19（**只报不改，需 Lead 裁定**）：唯一枚举面对"冻结视图损坏"是**宽容跳过**

**位置**：`40-元数据引擎/ledger.c:2319-2466` `led_walk_frozen_root()`（`walk_used` 里处理快照/子卷冻结视图的那一段）。

**事实**：这段有 6 处"读不出来就跳过且返回 OK"：

| 行 | 行为 |
| :--- | :--- |
| `:2349-2351` | 根对象读不出 ⇒ `return STFS_OK`（整个冻结视图一条都不报） |
| `:2364-2368` | 根不是"整表"体裁 ⇒ `return STFS_OK`（同 B4-P0 之前的老问题面） |
| `:2371-2375` | 行数溢出载荷 ⇒ `return STFS_OK` |
| `:2391-2399` | 根载荷短于分片索引 / `shard_count == 0` / 索引越界 ⇒ `return STFS_OK` |
| `:2411-2413` | 重读根索引失败 ⇒ `return STFS_OK` |
| `:2431-2434` / `:2440-2445` / `:2447-2451` | 分片读不出 / 体裁不符 / 容器头不自洽 / 行数溢出 ⇒ `continue`（**跳过整片**） |

**这不是疏漏，是已登记的裁定**：`:2331-2332` 原文「读不出来的分片/行**跳过且不报错**
（与活行的 strict 相反）：冻结视图如果已经损坏，那些簇本来就已经丢了；此时拒绝整卷的占用集计算，
只会把一个仍可读的卷判死。」

**为什么仍然要报（判据冲突，不是文风问题）**：
1. 判据说 `walk_used` 是**唯一**枚举面。它现在会**按设计少报**——而它唯一的消费者
   （`tools/stfs_use.c:1200` → 70 的 alloc note → `:1212` seal；`windows-driver/stfs_win.c:2534`）
   会把"少报的簇"当**空闲**发出去。B4-P0 修好的正是这一类事故（`:2323-2327` 记着：
   快照元数据被原地覆盖，`get --snapshot N` 读到当前版本）。
2. 宽容的前提是"那些簇本来就已经丢了"。但**分片级**损坏时，损坏分片里的行**指向的对象簇**
   未必坏（对象独立、各有 CRC）。跳过整片 ⇒ 这些仍然完好的对象簇被当空闲 ⇒ **一次写就把快照数据覆盖掉**。
   即：宽容把"快照已损坏"扩大成"快照被覆盖"，后者不可恢复。
3. 活行路径是 strict（`:2381-2383` 回调拒绝立刻上浮），冻结路径是 lenient ⇒ **同一个枚举面两套口径**，
   而判据说它只有一面。

**建议（供 Lead 裁定，我不擅改）**：
- 方案 A（最小）：保持宽容，但把"少报了几片/几行"通过 `stfs_meta_used_extent_stats_t` **加性字段**
  （如 `skipped_shards` / `skipped_rows`）报出来，让 70 与工具能看见"这次枚举不完整"并拒绝 seal
  （工具已有 `note.fails` 通道，`:1201-1205`）。
- 方案 B（更严）：冻结视图损坏 ⇒ 返回 `STFS_ERR_CORRUPT`，由调用方决定是"拒绝挂载"还是"以只读挂载"。
- 两案都不改 `walk_used` 的签名（只增字段或只改返回码），符合铁律 2。

**本次不动的理由**：动它就是改第二个语义变量（宽容 ↔ 严格），且 `:2331-2332` 是**已登记的裁定**，
按纪律应由裁定方改，不由执行方顺手改。

## 5.5 对 `stfs-api` 需求 ②（`walk_used` 进 API）的精确规格 —— 供 Lead 落 `stfs.h`

**现实现（逐字，`40-元数据引擎/meta.h:1649-1675`）**：

```c
typedef enum stfs_meta_used_extent_kind {
    STFS_META_USED_RESERVED       = 0,   /* 总账固定区/日志区/跨文件区 */
    STFS_META_USED_TABLE_ROOT     = 1,   /* 三张表的根索引对象 */
    STFS_META_USED_TABLE_SHARD    = 2,   /* 主体表分片（每片 1 簇起） */
    STFS_META_USED_SUBJECT_OBJECT = 3,   /* 主体行指向的对象 */
    STFS_META_USED_SNAPSHOT_ROOT  = 4,
    STFS_META_USED_SUBVOL_ROOT    = 5,
    STFS_META_USED_FILE_MAP       = 6,   /* 映射块（含段表链的每一片） */
    STFS_META_USED_FILE_DATA      = 7,   /* 文件数据簇 */
    STFS_META_USED_PACK           = 8    /* B2 pack 容器（32 簇） */
} stfs_meta_used_extent_kind_t;

typedef stfs_status_t (*stfs_meta_used_extent_fn)(void *cookie,
                                                  stfs_cluster_t first,
                                                  uint32_t count,
                                                  uint32_t kind);

typedef struct stfs_meta_used_extent_stats {
    uint32_t struct_size;
    uint32_t extents;     /* 回调成功次数 */
    uint64_t clusters;    /* 各次 count 之和（**含重叠**，见下） */
} STFS_ALIGN8 stfs_meta_used_extent_stats_t;

stfs_status_t stfs_meta_alloc_walk_used(stfs_handle_t volume,
                                        stfs_meta_used_extent_fn fn,
                                        void *cookie,
                                        stfs_meta_used_extent_stats_t *out);
```

**语义（三条，缺一条就会被实现方猜）**：

1. **回调驱动、无游标、无分页**。一次调用**完整**遍历一遍卷（`ledger.c:2470-2494`），
   每个"已用区间"回调一次；不需要 `cursor`/`max`——因为遍历本来就是一次线性走完，
   分页只会把"完整性"变成调用方责任。若将来卷大到必须分页，用**加性**入口（`..._walk_used_ex`），
   不改这一个。
2. **区间是半开 `[first, first + count)`，且允许重叠**：多个逻辑对象可以共享同一物理区间
   （例如快照与活卷共用旧对象、pack 成员共用 32 簇容器）。**去重是调用方责任**（`meta.h:1646-1647` 明文）。
   ⇒ `out->clusters` **不是**"卷上已用簇数"，是"所有 extent 的 count 之和（含重叠）"。
   想要"去重后的已用簇数"，调用方自己按区间合并（工具的做法：`use_walk_note` 统计
   `created/already/overlaps`，`tools/stfs_use.c:1200-1210`）。
3. **`kind` 只增不改**：值 0..8 已冻结，新类别只能追加（9、10…）。调用方必须**容忍未知 kind**
   （当"已用但我不认识"处理，不要当成 0/保留区）。

**错误路径（逐条，`ledger.c:2470-2494`）**：

| 返回码 | 条件 |
| :--- | :--- |
| `STFS_ERR_INVALID_HANDLE` | `volume` 不是有效卷句柄（`stfs_meta_ctx_of` 返回 NULL） |
| `STFS_ERR_INVALID_ARG` | `fn == NULL` 或 `out == NULL` |
| `STFS_ERR_BUFFER_TOO_SMALL` | `out->struct_size != 0 && out->struct_size < sizeof(*out)` |
| `STFS_ERR_CORRUPT` | 快照/子卷表条目数超容量（`ledger.c:2488`） |
| 回调返回码 | 回调返回非 OK ⇒ 遍历**立刻中止**并原样上浮（`:2381-2383`，不吞） |
| `STFS_OK` | 遍历完成。**注意**：冻结视图损坏时本面按设计**少报**（§5.4 缺口 #19）——API 文档必须写明这一条，否则调用方会把"不完整"当"完整" |

**建议的 API 形态（v1.8.0 表尾追加）**：

```c
/* --- 维护（v1.8.0 追加）------------------------------------------------
 * 盘上已用簇的**唯一枚举面**：宿主据此给分配器播种/核对（alloc-truth）。
 * 判据：除本入口外，宿主不得自行复刻表根/主体行/文件映射的遍历。
 * 语义与错误见上表；区间允许重叠，去重归调用方。
 */
typedef stfs_status_t (*stfs_used_extent_fn)(void *cookie,
                                             stfs_cluster_t first,
                                             uint32_t count,
                                             uint32_t kind);
typedef struct stfs_used_extent_stats {
    uint32_t struct_size;
    uint32_t extents;
    uint64_t clusters;
} STFS_ALIGN8 stfs_used_extent_stats_t;

stfs_status_t (*walk_used)(stfs_handle_t volume,
                           stfs_used_extent_fn fn,
                           void *cookie,
                           stfs_used_extent_stats_t *out);
```
（名字里**不要**带 `alloc_`：它不是分配器面，是枚举面。40 里的 `stfs_meta_alloc_walk_used`
名字带 `alloc_` 是历史包袱，API 侧不必继承。）

**Lead 落完之后我这边要做的事**（等你通知）：① 在 `meta.h` 加一个 40 侧的薄别名/适配（40 不 include
`stfs.h` 的成员表，只提供同签名的实现面）；② 05 装配层加一行表绑定；③ 驱动侧
`windows-driver/stfs_win.c:2534` 从"直接调库内函数"改成"经 API 表调"，这是**铁律 1** 的兑现点
（驱动今天 `#include "meta.h"`，`:112`）。

## 5.6 修复 #3：`stfs_meta_defrag_gate` 入口判严（INV-6 的执行点必须先不崩）—— **已完成，带负对照**

**为什么插这一条**：Lead 把 INV-6 的接线放在 05 的 `ea_defrag`，40 这边要保证"闸门函数语义正确"。
核的时候发现入口有两个真问题（`ledger.c:1306-1320` 改前）：

| 改前 | 问题 |
| :--- | :--- |
| `if (ctx == NULL \|\| in_out == NULL) return STFS_ERR_INVALID_HANDLE;` | 参数错被报成**句柄错**（错类），调用方无法区分"卷坏了"与"我传错了" |
| `out == NULL` **没有判**，紧接着 `memset(out, 0, sizeof(*out))` | **空指针写** ⇒ 进程崩。这是"接上就炸"的入口，谁先接线谁先撞 |

**改动**：`ctx == NULL` ⇒ `INVALID_HANDLE`；`in_out == NULL || out == NULL` ⇒ `INVALID_ARG`。语义（强制 0 + 如实回报）**一字未动**。

**实测**：

| 状态 | 结果 |
| :--- | :--- |
| 修复后 | `=== 结果：2726 项检查，0 项失败 ===` `EXIT=0`（2723 + 新增 3） |
| **负对照**（改回旧判据：`ctx==NULL \|\| in_out==NULL` 报 INVALID_HANDLE，`out` 不判） | `EXIT= 3221225477`（**0xC0000005 访问违例**）＋ `FAIL line 1670: 闸门：空 in_out 报 INVALID_ARG（不是 INVALID_HANDLE）（实际 -23，期望 -20）` |
| 恢复后复跑 | `2726 项检查，0 项失败` `EXIT=0` |

⇒ 负对照同时打出了**两个**旧缺陷：错类返回码（-23 vs -20）与**空指针写导致整轮崩**。

**给 Lead 的 INV-6 判据**（只认外部事实，不认 `kernel_move_forced_off` 这个自报位）：
对可引导卷调 `defrag` 且传 `allow_kernel_file_move = 1`，**整理前后内核文件的 LBA 集合必须逐项相等**。
器具现成：`B0-EFI只读驱动/test/test_ac12.c:84`（`req.allow_kernel_file_move = 1u;` 最坏情况）＋
`verify/fixtures/stfs_fixture.h` 的 `STFS_FX_KERNEL_LBA`；B0 的 `FREEZE.md:247` 已按"整理后 LBA 逐项相等"写过一次。
**改坏必红**：去掉 `ea_defrag` 里那行闸门调用 ⇒ 70 收到 1 ⇒ 内核文件被搬 ⇒ LBA 集合变。
注意：API 的 `opts` 是 `const` ⇒ 05 必须**先拷一份**再让闸门改。

## 5.7 第二轮总账（截至本行）

| 项 | 状态 | 绿 | 负对照 |
| :--- | :--- | :--- | :--- |
| ① fs_check 判词 | ✅ | 2718/0 | 摘掉 verdict ⇒ 3 红（实际 10000 / 实际 1） |
| ② B10 归还面 | ✅（40 侧） | 2723/0 | 换回 object_free ⇒ 5 红（实际 0，期望 1） |
| ③ defrag 闸门入口 | ✅ | 2726/0 | 改回旧判据 ⇒ 0xC0000005 + 错类码 |
| ④ 文档 3 处 | ✅ | ——（文档） | 按行号回查 |
| ⑤ event_push 生产者 | ⬜ 进行中 | —— | 计划：drain 取不到真实事件即红 |
| ⑥ walk_used 进 API | ⏸ 等 Lead 落 `stfs.h` | —— | 规格已给 §5.5 |
| ⑦ #19 冻结视图宽容 | ⏸ 等 Lead 裁定 | —— | 方案 A/B 已给 §5.4 |
| ⑧ api-coverage:97 / T19:43 / 7 组锚点 | 📤 已交 verify（不在我 scope） | —— | 替换文字已逐字给 |

## 5.8 #19 方案 A：`incomplete` / `skipped_ranges`（Lead 裁定）—— **已完成**

**改动**：
- `meta.h:1666-1690`：`stfs_meta_used_extent_stats_t` **尾部追加** `incomplete` / `skipped_ranges`（加性；
  并把**消费侧纪律**写进结构体注释：`incomplete != 0` ⇒ 调用方**不得**据此 seal/defrag/回收，只可读）。
- `ledger.c`：新增 `led_walk_skip()`；在 `led_walk_frozen_root` 的**每一处**宽容跳过点逐处计数——
  `ledger.c` 的 7 处（根读不出 / 不是整表体裁 / 行数溢出 / 载荷短于分片索引 / 分片索引越界 /
  重读根索引失败 / 根载荷短于第 s 个分片指针 / 分片体裁不符 / 分片容器头不自洽 / 分片行数溢出）。
- **刻意不计数**的一处：`shard_count == 0` ⇒ 空表**不是**跳过（"真的没有"），故拆成单独分支返回 OK。

**判据与实测（已补夹具，不再是"只由代码路径保证"）**：
在 `test_b4_frozen_view_used_set` 里**复用既有快照夹具**（不新造卷）：
1. 损坏前 `walk_used` ⇒ `incomplete == 0 && skipped_ranges == 0`（**正面**，防"恒不完整"的假牙）；
2. 用 `tdev_flip(t_cluster_offset(snap_root) + 80)` 翻掉**快照根对象容器头**的一个字节；
3. 再 `walk_used` ⇒ 必须**仍返回 OK**（宽容，不判死整卷）但 `incomplete == 1 && skipped_ranges > 0`。

| 状态 | 结果 |
| :--- | :--- |
| 修复后 | `=== 结果：2753 项检查，0 项失败 ===` `EXIT=0`（2747 + 6） |
| **负对照**（把 `led_walk_skip()` 的函数体改成空操作，10 处调用点全在但都不记账） | `=== 结果：2753 项检查，2 项失败 ===` `EXIT=1` |
| 负对照的两条红（原文） | `FAIL line 7375: #19：但必须如实标 incomplete == 1（实际 0，期望 1）`<br>`FAIL line 7376: #19：且必须报出被跳过的区间条数 > 0` |
| 恢复后复跑 | `2753 项检查，0 项失败` `EXIT=0` |

> **"实际 0，期望 1"就是静默跳过**：快照根坏了，枚举少报了整棵视图，而调用方拿不到任何信号。
> 附带收获：如果只把调用点删掉（不删函数），`-Werror` 会以 `unused function 'led_walk_skip'` 直接编译失败
> ⇒ 编译器也在帮着守这条（不是靠人记得）。

## 5.9 分页续扫 `stfs_meta_alloc_walk_paged`（Lead 裁定选项 1：不透明令牌）—— **已完成，带负对照**

**为什么不是簇号游标**（已写进实现头注释，逐条是事实）：
本面的发射顺序是**对象图顺序**（保留区 → 表根 → 分片 → 快照根递归 → 子卷根递归 → 主体行），
**簇号不单调**——CoW 每改一次对象就搬到新（更高）簇，而行在表里的位置不变 ⇒ 行序与簇号不同调。
按 `first >= start_cluster` 过滤会让"后段才发射的小簇号"**永久漏报**，而漏报的簇会被分配器当空闲发出去。

**令牌布局**（u64）：`phase[63:60] · index[59:28] · sub[27:0]`；0 = 从头，返回 0 = 走完。
粒度 = **项**（保留区 1 项 / 表根 3 项 / 每个分片 1 项 / 每个冻结视图 1 项 / 每个主体行 1 项），
`sub` = 该项内**已处理**的 extent 条数。

**不重复、不遗漏的机制**：
- `stfs_meta_walk_emit` 增加 `w.skip` / `w.seen`：续扫时前 `sub` 条**不发但计入 seen**；
- 回调返回非 OK ⇒ `*out_next_cursor = TOK(phase, ix, w.seen)`（**项内已消费条数**，不是"下一项"）；
- 回调拒收的那一条**不计入 seen** ⇒ 续扫会**重发**它 ⇒ 契约是"回调返回非 OK ⇒ 本条未交付"。
- 一次遍历 `stfs_meta_alloc_walk_used` 显式置 `w.skip = w.seen = 0` ⇒ **行为逐字不变**（2747 项全绿可证）。

**判据（这是本项的核心，写进用例了）**：极小页（`max_extents = 1`）与"中途被拒"两种续扫方式，
拼起来的 `(first,count,kind)` 序列必须与一次遍历**逐条相同**。它同时抓**重复发**与**漏发**。

**实测**：

| 状态 | 结果 |
| :--- | :--- |
| 实现后 | `=== 结果：2747 项检查，0 项失败 ===` `EXIT=0`（2726 + 新增 21） |
| **负对照**（把续扫点写成"下一项、sub 恒 0"，即丢掉项内已消费条数） | `=== 结果：2744 项检查，2 项失败 ===` `EXIT=1` |
| 负对照的两条红（原文） | `FAIL line 7274: 分页②：中途被拒后续扫，条数仍与一次遍历相同（实际 6，期望 11）`<br>`FAIL line 7282: 分页②：中途被拒后续扫，逐条仍与一次遍历相同（实际 4，期望 0）` |
| 恢复后复跑 | `2747 项检查，0 项失败` `EXIT=0` |

> **"实际 6，期望 11"就是漏报本体**：5 条 extent 在续扫边界上被吞掉了——而它们正是分配器会当空闲发出去的簇。

**代价（如实）**：续扫从**项**边界开始，项内前 `sub` 条要重走一遍（`w.skip`）。最坏是一个**冻结视图**
（快照）的全部 extent 数——不是全卷，故**不是 O(N²)**。若某个快照极大，单页边界处会重走它一次；
要更细可以把 phase 3/4 再拆成 (视图, 分片, 行) 三级，属后续优化，本次不做。

**与 Lead 的契约对齐**：
- `max_extents` 的粒度是**项** ⇒ 一页可能**超出**该值最多一个项的 extent 数（一个主体行可能带 N 段数据）。
  这一点已写进 `meta.h` 的声明注释；要严格不超，05 适配器按 `out->extents` 自行截断。
- 令牌是**本层私有**的：`phase > 5` 的令牌一律 `INVALID_ARG`（不猜语义）。

## 5.10 第二轮完成度（更新）

| 项 | 状态 | 最新绿 | 负对照 |
| :--- | :--- | :--- | :--- |
| ① fs_check 判词 | ✅ | 2718/0 | 3 红（实际 10000 / 实际 1） |
| ② B10 归还面 | ✅（40 侧） | 2723/0 | 5 红（实际 0，期望 1） |
| ③ defrag 闸门入口 | ✅ | 2726/0 | 0xC0000005 + 错类码 |
| ④ 文档 3 处 | ✅ | —— | 行号回查 |
| ⑤ #19 incomplete/skipped_ranges | ✅（夹具已补，实测过） | 2753/0 | 2 红（实际 0，期望 1） |
| ⑥ 分页续扫 alloc_walk_paged | ✅ | 2747/0 | 2 红（实际 6，期望 11） |
| ⑦ `stfs_meta_alloc_walk` 同签名别名 | ✅（Lead 2026-11-11 定稿后落） | 2747/0 | 别名被"中途被拒"用例直接走到（§5.9 分页②） |
| ⑧ event_push 生产者 | ⬜ 未开工（bad_sector → txn UNCERTAIN → safepath） | —— | 计划：drain 取不到真实事件即红 |
| ⑨ api-coverage:97 / T19:43 / 7 组锚点 | 📤 已交 verify | —— | 替换文字已逐字给 |
| ⑩ 驱动 `stfs_win.c:2534` 改经 API 表 | ⬜ 等 API 定稿（drv-win scope） | —— | —— |

## 5.11 本轮变更清单（`git diff --stat -- 40-元数据引擎`，可复核）

```
 40-元数据引擎/cow.c                  |  60 +++++++        ← stfs_meta_object_release_deleted 实现
 40-元数据引擎/dir.c                  |  14 +-             ← 回收站清扫改走 B10 归还面
 40-元数据引擎/ledger.c               | 337 +++++++++++++-- ← fs_check 判词 / 分页续扫 + 别名 / skip 计数 / 闸门判严
 40-元数据引擎/meta.h                 |  89 ++++++-        ← 新枚举值 / stats 字段 / 三个新声明 + 契约注释
 40-元数据引擎/test/test_main.c       | 212 +++++++++++++-  ← 5 组负对照用例 + 分页等价性用例（含别名取证）
 40-元数据引擎/小文件合并-设计说明.md |  11 +-             ← 过期状态更正
 40-元数据引擎/段表链化-设计说明.md   |  13 +-             ← 过期状态 + 幻符号更正
 7 files changed, 714 insertions(+), 22 deletions(-)
```

**最终绿**：`=== 结果：2753 项检查，0 项失败 ===` `EXIT=0`（zig cc `-std=c11 -Wall -Wextra -Werror`，
13 源零警告编译 + 链接 + 运行）。

**未做（下一轮，已排序）**：
1. event_push 真生产者（bad_sector → txn UNCERTAIN → safepath；判据 = drain 取不到真实事件即红）；
2. ~~坏冻结视图夹具~~ **已完成**（§5.8：2753/0，负对照 2 红）；
3. ~~`stfs_meta_alloc_walk` 薄别名~~ **已完成**（Lead v1.9.1 定稿后落；同签名一行转发到 `_paged`，
   别名由分页② 用例直接走到 ⇒ 有取证。§5.7 第 ⑦ 行已更新）；
4. 驱动 `stfs_win.c:2534` 改经 API 表（drv-win scope，改法已报 Lead）。

## 5.12 ⚠️ 更正：`stfs_meta_alloc_walk` **不是** API 成员 `alloc_walk` 的同签名面（drv-win 抓出）

**我写错过一句，已就地更正**（`meta.h` 该别名注释块）。事实：

| 面 | 形态 | 证据 |
| :--- | :--- | :--- |
| API `alloc_walk` | `(*alloc_walk)(volume, const stfs_alloc_walk_options_t *, stfs_alloc_walk_result_t *)`，发 `stfs_alloc_entry_t` **记录数组**（64 B/条） | `fs-api-design/stfs.h:2212-2214`、`:1374-1385` |
| 40 `stfs_meta_alloc_walk` | **回调形态** `(cookie, first, count, kind)`，发 `(first,count,kind)` | `meta.h:1736`、`ledger.c:2751` |

⇒ **05 需要适配器 `ea_alloc_walk`，不是一行别名。** 别名的用途只是给"分页续扫"一个稳定名字。

**三条随之而来的缺口（已报 Lead，均未做）**：
1. **`05-API装配层/assembly.c` 里 `alloc_walk` 仍为 NULL**（`grep alloc_walk` = 0 命中）⇒
   任何把 `api->alloc_walk == NULL` 加进 fail-closed 校验的改动，会**让每次挂载失败**。drv-win 因此**暂时直连**
   库内 `stfs_meta_alloc_walk_paged`（带注释 + 一次替换点），这是**正确取舍**——库内函数直连 ≠ 复刻实现。
2. **owner 四字段只给得出三个**：`owner_file`/`owner_folder`/`owner_generation` 来自主体行
   （`stfs_meta_subject_entry_t.subject` = `{kind,a,b,gen}`，`stfs_meta_layout.h:360-378`）⇒ **可填**；
   `owner_log_cluster`（"偏移写进哪个日志区"）**40 不持有**（日志区归包 50，40 无"目录→父日志区簇"映射）
   ⇒ 本版只能填 **0 = 无父日志区**，属**已登记缺口**。
3. **回调形态不携带 owner 三字段** ⇒ 适配器填不准。要让 05 能写适配器，40 需加一个**加性 `_ex` 回调**
   （带 owner 结构）。**未做，下一步第一项。**

**另一条 API 归属问题（报 Lead）**：`stfs_alloc_walk_result_t` 的 `free_clusters`/`delayed_clusters`
是**分配器侧状态**（70 的位图），40 不持有 ⇒ 适配器要么逐簇调 `stfs_meta_alloc_query_states`（转发 70，贵），
要么由 05 从 70 的 diag 填。API 注释里应写清这两个字段的归属，否则宿主会以为一次调用能拿全四个簇数。

## 5.13 bitmap_trusted 改透传（Lead 派活）—— ✅ 已落，负对照**已咬住**

**改了什么**：新增 `led_bitmap_trusted(ctx)`（`ledger.c`）——每次调包 30 的
`stfs_st_bitmap_status(ctx->storage_handle, &bs)`，**查询失败（含位图未启用）⇒ 0**；
挂载期两处旧公式（`(bitmap_needs_rescan == 0)` 与"恒 1"）**都换成**它；
`stfs_meta_volume_status()` **每次读都重新问一次 30**（不缓存跨调用）。字段保留，既有读者不破。

**为什么**：旧算法本层**更乐观**，与 30 的 `trusted = enabled ∧ !needs_rescan ∧ evict_unpersisted == 0` 在
三种情形分叉（① 位图未启用 ② 只读挂载下脏片被淘汰 = 知识丢了 ③ 挂载后跑完扫描）。
一旦 70 消费这个字段，就会在"没有位图 / 知识已丢失"的卷上把"BAD 为空"当结论 —— **最坏的假绿方向**。

**测试**：`stfs_meta_volume_status().bitmap_trusted == stfs_st_bitmap_status().trusted` 且
`ctx->status.bitmap_trusted` 同值（`test/test_main.c` 卷属性段）。绿：`2757 项检查，0 项失败`。

### 负对照：**已咬住**（Lead 裁定 A 落地后）

**第一轮实测（Lead 裁定 A 落地之前）：负对照不咬。**
把两处改回 `(bitmap_needs_rescan == 0)` 复跑 ⇒ **`2757 项检查，0 项失败` `EXIT=0`，全绿一条不红。**
根因（已核）：① 40 的挂载 flags **没有 `STFS_ST_OPEN_NO_BITMAP` 的透传位**（30 的 `storage.h:67` 有，
40 不转发）⇒ 从 40 侧挂不出"位图未启用"的卷；② 夹具 `tvol_make_rw` 总是格式化出带位图区的卷
⇒ `enabled` 恒 1、`needs_rescan` 与 `trusted` 同值。**当时按 ⬜ 登记、不算完成**（这是本报告最重要的一条纪律）。

**Lead 裁定 A 落地后（本轮）：负对照咬住了。**
- `meta.h` 加**加性**透传位 `STFS_META_OPEN_NO_BITMAP`（`1u << 3`，默认 0 = 行为逐字不变）；
- `ledger.c` 在 `stfs_st_open` 前或进 `STFS_ST_OPEN_NO_BITMAP`；
- 夹具：`tvol_open(&v, STFS_META_OPEN_INIT_TABLES | STFS_META_OPEN_NO_BITMAP, 0u, &info)` ⇒
  30 的 `enabled = 0`、`trusted = 0`，而 `needs_rescan == 0`（**这正是旧公式会给 1 的情形**）。

| 状态 | 结果 |
| :--- | :--- |
| 修复后 | `=== 结果：2765 项检查，0 项失败 ===` `EXIT=0`（2757 + 8） |
| **负对照**（两处改回 `(bitmap_needs_rescan == 0)`） | `=== 结果：2765 项检查，1 项失败 ===` `EXIT=1` |
| 负对照的红（原文） | `FAIL line 5727: 40：必须与 30 同值（旧公式在这里会给 1 ⇒ 负对照咬住）（实际 1，期望 0）` |
| 恢复后复跑 | `2765 项检查，0 项失败` `EXIT=0` |

> **"实际 1，期望 0" 就是那个最坏的假绿方向**：卷上根本没有位图（没有任何坏道知识），
> 旧公式却报"位图可信"——70 一旦消费就会把"BAD 为空"当结论。

## 5.14 `_ex` 回调（Lead 裁定 ③）—— ✅ 已落，**ex 路径已有等价性用例 + 负对照**

- `meta.h` 新增 `stfs_meta_used_extent_owner_t`（`struct_size/kind/subject{a,b,gen}/owner_log_cluster`）、
  `stfs_meta_used_extent_ex_fn`、`stfs_meta_alloc_walk_ex(...)`（同游标 / 同页粒度 / 同 `incomplete` 语义）。
- 实现：`walk_state` 加 `ex_fn`/`owner`；`led_walk_subject_row` 把该行主体挂上（`w->owner = &e->subject`）；
  `stfs_meta_walk_emit` 在 `ex_fn != NULL` 时填 owner 结构（`owner_log_cluster` 恒 0，按 Lead 裁定①）。
- 老的 `stfs_meta_alloc_walk_paged` / `stfs_meta_alloc_walk` **签名与行为一字未动**（都转发同一个 core）。
- 绿：2757/0（既有的分页等价性用例证明重构没动语义）。
**判据与实测（已补，不再只靠间接覆盖）**：
`stfs_meta_alloc_walk_ex(volume, 0, ex_sink, &rec, 0, &ps, &next)` ⇒ 必须与一次遍历
`stfs_meta_alloc_walk_used` 发**同样的 `(first,count,kind)` 序列**；同时校验 owner 结构自洽
（`struct_size` 正确）与 `owner_log_cluster` **恒 0**（40 不持有该事实，Lead 裁定①）。
`kind` 由 `owner.kind` 带出 —— 不是另一处重算。

| 状态 | 结果 |
| :--- | :--- |
| 修复后 | `=== 结果：2771 项检查，0 项失败 ===` `EXIT=0`（2765 + 6） |
| **负对照**（把 `stfs_meta_walk_emit` 里 `ow.kind = kind` 与 owner 填充删掉 ⇒ kind 全 0） | `=== 结果：2771 项检查，1 项失败 ===` `EXIT=1` |
| 负对照的红（原文） | `FAIL line 7394: ex：逐条与一次遍历相同（kind 由 owner.kind 带出，不是另算）（实际 10，期望 0）` |
| 恢复后复跑 | `2771 项检查，0 项失败` `EXIT=0` |

> "实际 10" = 有 10 条 extent 的 kind 丢了 ⇒ 05 若照此填 `stfs_alloc_entry_t.kind`，会把
> 保留区/表根/数据簇全填成同一个值——**分配器据此判断"这段簇是什么"，填错就是发错簇**。

**口径提醒（给后续读本文件的人）**：本块所有"绿"都是**本轮镜像重编译**跑出来的（脚本
`F:/Workspace/.tmp-lib40/build40.py`），**不是**原地 `build.py`——原地跑不了的原因是**会话文件沙箱**
不允许子进程写仓库树（详见 §5.0）。每一条"绿"都配了一条**真跑过的负对照**，负对照的原始失败行都抄在正文里。





