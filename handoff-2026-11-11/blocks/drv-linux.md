# 驱动-Linux 薄层（drv-linux）

> 作者：drv-linux（独立队友）｜任务：task-6｜分支：dev/onsite-112
> 范围：Linux 侧薄层，**从零建**（CEMENT-FLOW.md 的 §八①：从未开建，不是丢了 —— 本文件没有去「找旧代码」）。
> 铁律：CEMENT-FLOW.md 的 §四（判据只认外部事实）。
> **引用口径（2026-11-11 23:2x 改）**：叙述里**不再写裸行号**（一夜漂过 +196，已复发三次），改为「文件 + 符号名 / §节号」。
> `.c` 引用锚到**函数名**、`.md` 锚到**§节号**、`.txt` 锚到**该行原文**；`.h` 只锚到**文件级**——理由见 §14（符号级推导在本轮被证明不可靠，宁可弱也不写假精度）。
> 命令输出里的行号是原文，一律保留。未验证一律标「未验证」。

---

## §0 已核实的起点事实

| # | 事实 | 证据 |
|---|---|---|
| F1 | 全仓无 Linux 驱动源码：13 类清点全是库/工具/测试/设计输入/证据 | `AUDIT-LINUX.md 的 §1.0` |
| F2 | 四条独立证据（内核符号 grep / 全分支路径 / 历史顶层目录 / .ko·Kconfig）全空 | `AUDIT-LINUX.md 的 §1.1` |
| F3 | POSIX 平台面 ≈201 行，**编过且随 20 包验收跑过** | `AUDIT-LINUX.md 的 §1.2` |
| F4 | POSIX 面能力边界 = open/read/write/capacity/close，**无 mount、无 file_operations** | `AUDIT-LINUX.md 的 §1.4` |
| F5 | Linux「十几分钟可用」的真身 = 用户态工具直打块设备（8 种几何 `cells=8 failed=0`） | `AUDIT-LINUX.md 的 §1.0`；`06_fs_whole_disk_gptfix.txt 的「RESULT: cells=8 failed=0」行` |
| F6 | 五件税里 Linux 只需自己做**拆除配对** | `CEMENT-FLOW.md 的 §六` |
| F7 | 写之前必须先定的风险清单（b4-e2e，6 条） | `F:/Workspace/.linux-thin-driver-risk-priority.md 的 §1` |
| F8 | 风险优先级：超时 > 卸载顺序 > 串行化 > u64/短传输 > 红线 > 构建矩阵 | 同上 `:119` |
| F9 | 核心对宿主零要求：05..90 唯一含 OS 头的是 `20-兼容层与安全路径/safepath_platform_user.c 的 stfs_sp_win_map_error()` | `AUDIT-LINUX.md 的 §6.1` |
| F10 | **本机无 gcc/clang/zig/make/cc**（实测全 ABSENT），但**有 MSVC cl 14.44**（`F:/DSH/vs/VC/Auxiliary/Build/vcvars64.bat`，`/std:c11` 可用，Lead 已实测编过 `fs-api-design/verify/verify_layout.c`）⇒ 用户态转译表**可以真编译**，内核态仍不能 | 本次 `Get-Command` 实测 + Lead 2026-11-11 裁定更正 |

> F10 的口径（**Lead 更正后**）：
> - **内核态源码**（`stfs_linux_dev.c` / `_sb.c` / `_inode.c` / `_main.c`）：无内核树、无 make ⇒ **未编译验证**，只能出源码。
> - **用户态转译表**（`linux-driver/usermode/`）：MSVC `/std:c11` **真编译、真运行**，结果见 §6。
> - 不许把「用户态编过」说成「驱动编过」——这两件事差一个 VFS 层（同 `AUDIT-LINUX.md 的 §6.1` 的口径）。

---

## §1 薄层设计

### 1.1 关键发现：公开 API 的 `volume_open` **不带块设备 I/O 回调**

这是本块最硬的约束，先说清楚，否则后面的转译表会被读成「接线即可」。

**公开 API 侧：**
- `stfs_volume_open_options_t` 的全部字段是 `device`(UTF-8 路径字符串) / `flags` / `features` / `cluster_size` / `snapshot` / `subvol` / `ring_capacity` / `ctx_storage` / `ctx_size` / `host_alloc`
  —— `stfs.h`。**没有一个 read/write/capacity 回调。**
- 全文件 grep `read_fn|write_fn|capacity_fn|sp_read|carrier|host_ops` ⇒ **0 命中**（本次实测）。

**设备真正绑在哪：**
- `stfs_meta_context_t.storage`（`40-元数据引擎/meta.h`）→ `stfs_st_context_t.safe`（`30-存储抽象层/storage.h`）→ `stfs_safe_context_t.device`。
- 调用方必须在 open **之前**自己把设备塞进去：`40-元数据引擎/ledger.c 的 stfs_meta_volume_open()` 校验 `ctx->storage.safe.device == STFS_HANDLE_INVALID`，`:1907` 才 `stfs_st_open(&ctx->storage, ...)`。
- 现有消费者就是这么做的：`40-元数据引擎/test_main.c 的 test_ac20_8_event_borrow()`、`io_trace.c 的 main()` 都是 `storage.safe.device = (stfs_handle_t)(uintptr_t)&dev`；而 `opts.device = "bench"`（`io_trace.c 的 main()`）只是**标签**，不用于打开设备。

⇒ **两条路，Lead 已裁定（2026-11-11 夜）：Linux 走「路 A」，路 B 被驳回。**

| 路 | 做法 | 裁定 |
|---|---|---|
| **A（采纳）** | 驱动 include `20/safepath.h` + `30/storage.h` + `40/meta.h`，自己填 `ctx_storage` 里的 `storage.safe.device` 与三个回调（契约 `20-兼容层与安全路径/safepath.h`） | ✅ **采纳**。人类补充：**设备/IOCTL 管路归水泥，但仅限 Windows 侧**；Linux 没有水泥 ⇒ 设备绑定由薄层自己做，属可接受 |
| **B（驳回）** | API 尾追加 `const stfs_host_io_fns_t *host_io` | ❌ **驳回**：API 不新增设备通道（否则就是「第二套设备通道」）。`volume_open_options` 保持 `stfs.h` 原样 |

**⇒ 路 A 的代价必须登记成技术债，不许当成「设计就这样」**（见 §1.6 债务登记 D1）。
**⇒ 收口路径 = 将来水泥的 Linux 对等物**（把「设备绑定」从薄层挪进水泥层）。在那之前，Linux 薄层是**唯一**直接摸 `stfs_sp_device_t` 的驱动。

### 1.2 VFS 对接点（含 CEMENT-FLOW 表 §六 的精确口径修正）

CEMENT-FLOW.md 的 §六 写「Linux x86_64：点火 VFS 给 / 三问 VFS 给 / 验卷 VFS 给 / 接口发布 VFS 给 / 拆除配对需自己做」。
**这条对 3 件成立，对 1 件要收窄**——不收窄会让人以为「挂上就完了」：

| 税 | VFS 实际给了什么 | 驱动仍必须做的 | 证据 |
|---|---|---|---|
| 点火 | `mount(2)` 会调到 `file_system_type.mount` | `register_filesystem()`（module_init）+ 发行版侧 `mount -a`/udev 规则；**Linux 内核没有「设备到达通知文件系统」这回事** | `AUDIT-LINUX.md 的 §四 五件事对照`（mount(2)+/proc/self/mountinfo 属 A 类） |
| 三问 | **无等价物**（真无） | 无 | `AUDIT-LINUX.md 的 §四 五件事对照` |
| 验卷 | 只保证 `get_tree_bdev` 拿到 bdev、`sb_set_blocksize` 成功 | **「这是不是我的卷」必须由 `fill_super` 自己判**（不符返回 `-EINVAL`） | 收窄点；`AUDIT-LINUX.md 的 §四 五件事对照` 只对比了「真验 vs 空实现」，没说 VFS 替我们判卷 |
| 接口发布 | `mount` 成功后 `/proc/self/mountinfo` 自动有 | 无 | `AUDIT-LINUX.md 的 §四 五件事对照` |
| 拆除配对 | **什么都不给**（VFS 只提供**时机**：`put_super`/`kill_sb`） | 全部自己做，见 §1.3 | `CEMENT-FLOW.md 的 §十一`；`AUDIT-LINUX.md 的 §四 五件事对照` |

**VFS 侧要实现的四张表：**

| 表 | 成员 | 说明 |
|---|---|---|
| `struct file_system_type` | `.name="stfs"`, `.mount`, `.kill_sb=kill_block_super`, `.fs_flags=FS_REQUIRES_DEV` | `kill_block_super` 负责 `blkdev_put` ⇒ **驱动不得自己提前 put** |
| `super_operations` | `alloc_inode` / `free_inode` / `drop_inode` / `evict_inode` / `put_super` / `sync_fs` / `statfs` / `show_options`(可选) | `put_super` 是**唯一**允许调 `volume_close` 的地方 |
| `inode_operations` | `lookup` / `create` / `mkdir` / `unlink` / `rmdir` / `rename` / `setattr` / `getattr` / `symlink` / `link` / `permission`(可选) | 全部只做转译，见 §1.4 |
| `file_operations` | `open` / `release` / `read_iter` / `write_iter` / `llseek` / `fsync` / `iterate_shared`(目录) / `unlocked_ioctl` | 一个 inode **只开一次**句柄（`iget`/`iput` 成对；风险#4 原 P0-3 §3.4 第 4 条） |
| `address_space_operations` | `read_folio`(5.18+，老内核 `readpage`) / `writepages` / `dirty_folio` | 走 `file_read`/`file_write`，不自己做页缓存策略 |

**每 sb 一个 mutex（风险#3 原 P0-5，`.linux-thin-driver-risk-priority.md 的 P0-5　共享暂存区的串行化`）**：40 的 `stage_memory`/`obj_scratch` 是每卷一份且由调用方给（`meta.h`），`dir_enum` 返回的名字是借用指针（`stfs.h` 只说「非 NUL 终止」，**借用语义未在 API 写明** ⇒ §3 R3）。驱动必须**每一次**库调用进出各一次 `mutex_lock(&sbi->lib_lock)`，不是只在写上加。

### 1.3 拆除配对清单（本块唯一的「真活」）

Windows 侧的现场是 `DriverUnload = NULL`（`AUDIT-LINUX.md 的 §四 五件事对照`；`stfs_win.c 的 StfsWinDiagDrainOnce()`）。Linux 侧**不许重演**：VFS 每次 `umount` 都会走一遍，漏一步就留残留。

| 步 | 动作（顺序不可换） | 谁做 | 判据（**外部事实**，不认组件自报） |
|---|---|---|---|
| ① | `umount(2)` → VFS `deactivate_locked_super` | VFS | `grep -c ' /mnt ' /proc/self/mountinfo` = 0 |
| ② | `put_super`：**先** `volume_close(vol)`（此时 `sb->s_bdev` 仍有效） | 驱动 | dmesg 打出 close 的**真实 rc**；`volume_close` 内部经 `stfs_st_close` 落盘脏位图（`30-存储抽象层/storage.c 的 stfs_st_close()`）⇒ 介质已不可达时 rc 非 0，必须打印而非吞 |
| ③ | `kill_block_super` → `generic_shutdown_super` → `blkdev_put` | VFS（驱动**不得**自己 `blkdev_put`） | `cat /sys/block/<dev>/holders` 为空；`lsblk -o NAME,MOUNTPOINT` 无挂载 |
| ④ | 释放名字/对象：`free_inode`、`evict_inode`、sb 销毁 | VFS + 驱动 `free_inode` | `/proc/slabinfo` 里自建 inode cache 计数回 0；`mount | grep stfs` 为空 |
| ⑤ | 反注册：`module_exit` → `unregister_filesystem(&stfs_fs_type)` | 驱动 | `grep -c stfs /proc/filesystems` = 0；`rmmod stfs` 退出码 0 |
| ⑥ | 关闭设备句柄（bdev 引用随 ③；自持 filp 在此关） | 驱动 | `dmesg` 无 `hung task`/`WARNING`；`/proc/meminfo` 的 Slab 不单调增长（200 次循环） |

**必须成对的资源表：**

| 配对 | 开 | 关 | 备注 |
|---|---|---|---|
| 卷 | `volume_open`（`stfs.h`） | `volume_close`（`stfs.h`） | 顺序陷阱见步② |
| inode | `alloc_inode` | `free_inode` | slab 判据 |
| 文件句柄 | `file_open`（`stfs.h`） | `file_close`（`stfs.h`） | 一个 inode 一次 |
| 日志 | `stfs_meta_journal_bind`（`meta.h`）+ `set_commit_hook`（`meta.h`） | **库里没有 unbind 入口**（本次 grep 50 包：只有 bind） | ⇒ §3 R5 |
| 暂存/对象缓冲 | 调用方内存（`meta.h`） | 随 sb 一起释放 | 必须晚于 `volume_close` |

### 1.4 与 `stfs.h` 的转译表（VFS 回调 → API 成员/操作码）

**卷级：**

| VFS | API 成员 | 关键选项/约束 |
|---|---|---|
| `fill_super` | `volume_open` `stfs.h` | `ctx_storage` 必须 ≥ `sizeof(stfs_meta_context_t)`，否则 `STFS_ERR_INVALID_ARG`（`05-API装配层/assembly.c 的 ea_volume_open()`）；`flags` 用 `STFS_MOUNT_READ_ONLY`（`stfs.h`） |
| `put_super` | `volume_close` `stfs.h` | 有未提交事务时返回 `STFS_ERR_TXN_CONFLICT`（`ledger.c 的 stfs_meta_volume_open()`）⇒ 驱动必须先 abort 再 close |
| `sync_fs`/`fsync` | `volume_flush` `stfs.h` | |
| `statfs` | `volume_query` `stfs.h` | `total_bytes`/`free_bytes` 在 `stfs.h`；**单位语义未标注** ⇒ §3 R8 |
| 卷识别（fill_super 内） | `volume_open` 的失败码 | 「不是我的卷」应得 `STFS_ERR_CORRUPT`(-6) 或 `VERSION_MISMATCH`(-5)（`stfs.h`）——**对陌生卷的实际返回未验证**，见 §4 U2 |

**文件级：**

| VFS | API 成员 | 关键约束（都有实测行号） |
|---|---|---|
| `->lookup` | `file_open` + `dir`/`component`（`stfs.h`） | **必须**用 `dir`+单分量 `component`：多分量路径解析返回 `NOT_SUPPORTED`（`40-元数据引擎/file.c 的 stfs_meta_file_open()`） |
| `->create` | `file_open` + `STFS_FILE_FLAG_CREATE`（`stfs.h`），`out_created`（`stfs.h`） | 不「先查后建」；`EXCLUSIVE`（`stfs.h`）让库原子判 |
| `->mkdir` | `dir_create` `stfs.h` | `program_folder_set` 用 `STFS_PROGRAM_FOLDER_INHERIT`（`stfs.h`） |
| `->unlink`/`->rmdir` | `dir_remove` `stfs.h` | `recursive=0`, `mark_only=0` |
| `->rename` | `dir_rename` `stfs.h` + `on_conflict`（`stfs.h`） | |
| `->setattr`(ATTR_SIZE) | `file_truncate` `stfs.h` | **不能**指望 open flags：`file_open` 明确把 `TRUNCATE|NO_FOLLOW|...` 拒成 `NOT_SUPPORTED`（`file.c 的 stfs_meta_file_open()`，注释原文「本轮实测 -4」）。`file_truncate` 本身已实现（`file.c 的 file_pack_after_evict_impl()`），但要求句柄有父目录（`file.c 的 stfs_meta_file_truncate_impl()`）⇒ 必须经 `dir`+`component` 打开 |
| `->setattr`(时间) | `file_set_attr` `stfs.h` + patch mask（`stfs.h`） | |
| `->getattr` | `file_get_attr` `stfs.h` | `i_size` 不得用缓存值（风险#5，原 P0-3 §3.5） |
| `read_iter` | `file_read` `stfs.h` + `segments`（`stfs.h`） | 段数组由 `iov_iter` 摊平后给；`affected` 是**借用**（`stfs.h`） |
| `write_iter` | `file_write` `stfs.h` | `affected` 借用（`stfs.h`） |
| `->llseek` | `file_seek` `stfs.h` | 返回 `int64_t`（错误也是负值） |
| `->iterate_shared` | `dir_enum` `stfs.h` + `cursor`（`stfs.h`） | 名字**非 NUL 终止**（`stfs.h`）；`entries` 数组由调用方给（`stfs.h`） |
| `->unlocked_ioctl` | `file_ioctl` `stfs.h` | |
| 块 I/O（bio） | **无 API 成员**（R1 已驳回） | 按路 A 绑 `stfs_sp_device_t`（`safepath.h`），登记为债务 D1 |

**分配回调（只记账，不发簇 —— 风险#6 原 P0-6，`.linux-thin-driver-risk-priority.md 的 P0-6　红线`）：**
`host_alloc`（`stfs.h`）：`alloc_clusters`/`free_clusters`/`now_ns`。驱动侧必须回转进 70 的 `stfs_blk_alloc_*`，**不许自查空闲位图**。`NULL` ⇒ 只读挂载（`stfs.h` 注释原文）。

**状态码 → errno（表里没列的按 `-EIO` + 打印原码，不许静默）：**

| STFS | errno | 出处 |
|---|---|---|
| `STFS_ERR_NOT_FOUND`(-40) | `-ENOENT` | `stfs.h` |
| `STFS_ERR_ALREADY_EXISTS`(-41) | `-EEXIST` | `stfs.h` |
| `STFS_ERR_NOT_DIR`(-42) | `-ENOTDIR` | `stfs.h` |
| `STFS_ERR_IS_DIR`(-43) | `-EISDIR` | `stfs.h` |
| `STFS_ERR_DIR_NOT_EMPTY`(-44) | `-ENOTEMPTY` | `stfs.h` |
| `STFS_ERR_NO_SPACE`(-70) | `-ENOSPC` | `stfs.h` |
| `STFS_ERR_ACCESS_DENIED`(-60) | `-EACCES` | `stfs.h` |
| `STFS_ERR_READ_ONLY`(-61) | `-EROFS` | `stfs.h` |
| `STFS_ERR_TIMEOUT`(-3) | `-ETIMEDOUT` | `stfs.h` |
| `STFS_ERR_CORRUPT`(-6) | `-EUCLEAN` | `stfs.h`（区分于「不是我的卷」的 `-EINVAL`） |
| `STFS_ERR_INTEGRITY_UNCERTAIN`(-120) | `-EIO` | `stfs.h` |
| `STFS_ERR_NOT_SUPPORTED`(-4) | `-EOPNOTSUPP` | `stfs.h` |
| `STFS_ERR_BUSY`(-2) | `-EBUSY` | `stfs.h` |

### 1.5 用户态直打块设备的备选路径（已被实证的那条）

**这条不是退路，是当前唯一被真机验证过的路**：`AUDIT-LINUX.md 的 §1.0` / `06_fs_whole_disk_gptfix.txt 的「RESULT: cells=8 failed=0」行`。

| 维度 | 用户态直打块设备 | VFS 驱动 |
|---|---|---|
| 已证 | ✅ 8 几何 `cells=8 failed=0`（`06_fs_whole_disk_gptfix.txt 的「RESULT: cells=8 failed=0」行`） | ❌ 全仓 0 行（F1/F2） |
| 能不能 `mount` 成目录 | ❌ 不能 | ✅ 能 |
| 依赖 | `/dev/vdX` + `pread/pwrite`（`safepath_platform_user.c 的 stfs_sp_user_close()`） | bio + VFS |
| 典型用途 | mkfs / fsck / 备份 / 整盘搬迁 / CI | 日常挂载 |
| 风险 | 与内核页缓存争用（需 `O_DIRECT`，**未验证**本项目是否用，§4 U7） | P0 六条风险 |

**结论**：两条路**不是替代关系**，是分工。本轮的判据脚本与转译表对两条路都适用（转译表上半段就是用户态工具已经在做的事）。

### 1.6 债务登记（Lead 裁定：路 A 是**已知违规**，不是设计）

| 债 | 内容 | 为什么现在接受 | 收口路径（谁来做） | 判据（债还清时怎么看出来） |
|---|---|---|---|---|
| **D1** | Linux 薄层直接 include `20/safepath.h`+`30/storage.h`+`40/meta.h`，自己构造 `stfs_sp_device_t` 并绑进 `ctx->storage.safe.device` | 人类裁定：设备/IOCTL 管路归水泥，**仅 Windows 侧**；Linux 无水泥，设备绑定只能薄层自己做；API 不为此新增通道 | **水泥的 Linux 对等物**（把设备绑定挪进水泥层） | 驱动里 `grep -c 'safepath.h\|storage.h\|meta.h'` = 0，且 `volume_open` 能拿到设备后端 |
| **D2** | 静态链接 GPL 核心进内核模块（许可问题，`05-API装配层/stfs_api_assembly.h` 原文） | 与 D1 同源：路 A 的必然结果 | 同上（水泥对等物 + 取表走 vtable） | 模块里不再静态链库；许可口径由 `LICENSING.md` 覆盖 |
| **D3** | `volume_ctx_bytes` 落地前，`ctx_storage` 尺寸来自 40 的私有类型 | Lead 已采纳 R2 进 v1.8.0 | Lead（API v1.8.0） | 驱动里 `grep -c 'sizeof(stfs_meta_context_t)'` = 0 |

> 三条债都**不阻塞**第一轮/第二轮交付：D1/D2 是许可与分层债（不影响功能正确性），D3 是 API 版本债（v1.8.0 一到就还）。
> **不允许**的替代做法：为绕开 D1 在驱动里发明第二套设备通道（Lead 明确禁止）。

---

## §2 从零建的分步计划（P0-1 … P0-10）

> 命名说明：本节 P0-x 是**计划步**；风险条目在文中写「风险#n（原 P0-n）」，对应 `.linux-thin-driver-risk-priority.md 的 §1`。
> 每步格式：**做什么 / 验收判据（外部事实）/ 负对照（改坏了会红）**。负对照是硬要求：`CEMENT-FLOW.md 的 §四` + `AUDIT-LINUX.md 的 §5.1`（L8：门禁必须有牙，`--no-werror` 永不判绿）。

**P0-1 空壳能注册、能被 mount 调到**
- 做：`module_init` → `register_filesystem`；`mount` 回调先 `return ERR_PTR(-EINVAL)`；`module_exit` → `unregister_filesystem`。
- 判据：`/proc/filesystems` 含 `stfs`；`modinfo stfs.ko` 有 `license`；`mount -t stfs /dev/loop0 /mnt` 返回 **EINVAL**（不是 ENODEV）。
- 负对照：注释掉 `register_filesystem` ⇒ 同一命令必须变 `ENODEV`；删 `MODULE_LICENSE` ⇒ modpost 出 warning（模块变 tainted）。

**P0-2 设备 I/O 层（风险#1 原 P0-1 超时 / 风险#4 原 P0-2·P0-3 的 u64 与短传输）**
- 做：`bio` 提交 + `wait_for_completion_timeout(ms_to_jiffies(timeout_ms))`；超时**不释放** bio/buf，置 `*timed_out=1`、`*sectors_done` = 已完成前缀；`bi_status` 非 0 映射 `stfs_status_t`；`u64 lba = (u64)bio->bi_iter.bi_sector`。
- 判据：`dm-delay` 使单次读 > 100 ms（契约默认 `STFS_SAFEPATH_IO_TIMEOUT_MS=100`，`stfs.h`）⇒ 返回 `STFS_ERR_TIMEOUT`、`timed_out=1`、dmesg 有心跳、可 umount；>2 TiB 稀疏 loop 设备上格式化+读写通过。
- 负对照：换成 `submit_bio_wait` ⇒ 同一注入下必出 `hung task`（真红）；`sectors_done` 直接回 `count` ⇒ `dm-flakey` 坏最后一段时写路径必须报非 0（吞了就是红）。

**P0-3 只读挂载（fill_super 的卷识别 + volume_open）**
- 做：`get_tree_bdev` → `sb_set_blocksize` → 取表（`stfs_query_interface`，`stfs.h`）→ 分配 `ctx_storage`（尺寸先查后用，R2；未到则退 D3）→ `stfs_linux_dev_bind()` 建 `stfs_sp_device_t` 并写 `ctx->storage.safe.device`（路 A / D1）→ `volume_open(STFS_MOUNT_READ_ONLY)`。
- 判据：`mount -o ro` 成功且 `/proc/self/mountinfo` 该行含 `ro`；`statfs` 的 total/free 与 `volume_query` 一致；对 ext4 卷 `mount -t stfs` ⇒ `-EINVAL` 且不崩。
- 负对照：把 `volume_open` 的失败一律映射 `-EIO` ⇒ 判据里「不是我的卷 ⇒ EINVAL」必红（这条正是为区分 F4 的边界写的）。

**P0-4 目录列举（iterate_shared → dir_enum）**
- 做：`dir_enum` + `cursor` 分页；名字按 `name_len` 拷成 NUL 终止再 `d_splice_alias`。
- 判据：`ls -la` 输出与 `stfs_use ls` 对拍一致（同名、同 size、同 mtime）；`ls /mnt >/dev/null` 无 `-EIO`。
- 负对照：把名字当 NUL 终止直接 `strlen` ⇒ 名字尾部带垃圾/越界（`stfs.h` 明确非 NUL 终止）。

**P0-5 inode 映射与 lookup**
- 做：`lookup` 用 `file_open(dir=父句柄, component=单分量)`；`i_ino` 取 `stfs_file_attrs_t.file_id`（`stfs.h`）。
- 判据：`stat` 的 size/mtime 与 `file_get_attr` 逐字段一致；同一文件两次 `stat` 的 `i_ino` 相同。
- 负对照：改用 `path` 多分量 ⇒ 必得 `NOT_SUPPORTED`（`file.c 的 stfs_meta_file_open()`），证明入口选对了。

**P0-6 读文件**
- 做：`read_iter` → `file_read`，`segments` 从 `iov_iter` 摊平。
- 判据：`cmp` 读出的文件与源文件逐字节一致；`fsx -N 5000` 读侧通过。
- 负对照：`affected` 当持久指针保存 ⇒ 下次同卷调用后失效（`stfs.h` 明说借用），并发下属性错乱。

**P0-7 写路径**
- 做：`write_iter` → `file_write`；`setattr(ATTR_SIZE)` → `file_truncate`；`setattr(时间)` → `file_set_attr`。
- 判据：`fsx -N 5000` 全通过；`truncate -s 0/中间/更大` 三态后 `stat` 与 `cmp` 都对。
- 负对照：用 `file_open` 的 `STFS_FILE_FLAG_TRUNCATE` 实现截断 ⇒ 必得 `NOT_SUPPORTED`（`file.c 的 stfs_meta_file_open()`）。

**P0-8 拆除配对（§1.3 六步）**
- 做：`put_super` 里先 `volume_close`，**绝不**自己 `blkdev_put`。
- 判据：`mount → 写 → umount` **连续 200 次**：dmesg 零 `WARNING`/`BUG`/`hung task`；`/proc/meminfo` Slab 不单调增长；`/proc/slabinfo` 自建 inode cache 回 0。
- 负对照：把 `volume_close` 挪到 `blkdev_put` 之后 ⇒ `stfs_st_close` 的位图落盘（`storage.c 的 stfs_st_close()`）拿不到介质，rc 非 0 或卡死（Windows B6-104 的同构坑，风险#2 原 P0-4）。

**P0-9 并发与锁（风险#3 原 P0-5）**
- 做：每 sb 一个 `mutex`，**每次**库调用进出各一次（create/read/write/dir_enum/truncate/close 全部）。
- 判据：并发 `create` 1000 个文件后 `ls` 无名字错位；`fsstress` 30 min 无 WARN。
- 负对照：只在 `write` 上锁 ⇒ 并发 `ls` 出现名字与 inode 错配（最直观症状，P0 文档原话）。

**P0-10 内核矩阵与门禁**
- 做：`obj-m` + `make M=$PWD modules`，在 5.15 / 6.1 / 6.6 三棵树上编；接 `linux-driver/verify/static_check.py`。
- 判据：三棵树零 warning；`static_check.py --self-test` 的变异全部被抓（有牙）；`CONFIG_PROVE_LOCKING`+`DEBUG_ATOMIC_SLEEP` 下一轮无 BUG。
- 负对照：`--no-werror` 之类开关**不得**换通过（`AUDIT-LINUX.md 的 §1.3`：永不判绿）。

---

## §3 本块对 stfs-api 的需求（**只报不改**；API 平台无关，Linux 侧不得要求平台专属入口）

| # | 需求 | 现状 | 为什么 Linux 侧必须要 | 建议形态 |
|---|---|---|---|---|
| ~~**R1**~~ | ~~`volume_open_options` 尾追加 `host_io`~~ | **❌ 驳回（Lead 2026-11-11）**：设备/IOCTL 管路归水泥，**仅 Windows 侧**；Linux 无水泥 ⇒ 设备绑定由薄层按路 A 自己做 | 驳回理由：API 不新增设备通道（否则就是第二套通道）。代价转入 §1.6 **D1/D2 债务登记** | 收口 = 水泥的 Linux 对等物 |
| **R2** | `library_info` **尾部追加** `volume_ctx_bytes`（v1.8.0） | **✅ 采纳**：实现告诉调用方 `ctx_storage` 至少多大 | `ctx_size` 必须 ≥ 实现侧上下文（`assembly.c 的 ea_volume_open()`），而那是 40 的内部类型；驱动不得知道它的布局 | 驱动按「先 `info()` 取 `volume_ctx_bytes`，再 `kzalloc`」写；不得 include 40 私有类型（还清判据见 §1.6 D3） |
| **R3** | `dir_entry.name` 生命周期 | **✅ 采纳（文档级，v1.8.0）**：定为**借用指针**，有效到下一次对该句柄/枚举上下文的调用为止；跨调用保留必须自行拷贝 | VFS `->iterate_shared` 在回调期间读名字；驱动据此持 sb mutex（风险#3） | 驱动侧已按「拷贝后再用」写（`stfs_linux_inode.c` 的 `kstrndup` 路径） |
| **R4** | 让「**不是我的卷**」与「**是我的卷但坏**」两种返回**可区分** | `STFS_ERR_CORRUPT`(-6) / `VERSION_MISMATCH`(-5) 可能已够；`volume_open` 对陌生卷的实际返回**未验证**（§4 U2） | Linux `mount` 对「不是我的卷」必须回 `-EINVAL`，对「我的卷但坏」回 `-EUCLEAN`；否则用户看到「磁盘坏了」而其实只是类型不匹配 | 若已可区分 ⇒ 文档写清；若不可 ⇒ 加一个专用码 |
| **R5** | 日志解绑入口 | **↗ 转派 50 线（Lead 裁定）**：要么加 `journal_unbind`，要么文档明确 `volume_close` 足够 | §1.3 配对表要求「开有配对的关」；50 包目前只有 `stfs_meta_journal_bind`（`meta.h`）与 `set_commit_hook`（`meta.h`），**无 unbind**（本次 grep 实测） | 等 50 线回复；在此之前 Linux 薄层的 `put_super` 注释里标明「journal 内存必须晚于 volume_close 释放」 |
| **R6** | 保持 `volume_close` **不静默丢脏位图**（现在如实返回 rc） | 已满足：`ledger.c 的 stfs_meta_volume_close()` → `storage.c 的 stfs_st_close()`（注释原文「不得谎报成功」） | 拆除配对的判据靠这个 rc；一旦改成吞错，§1.3 步②的判据就失去区分力 | 只需**不要改坏**（登记为约束） |
| **R7** | `STFS_FILE_FLAG_TRUNCATE` 声明但实现拒 | **↗ 转派 40 线（Lead 裁定：实现侧必须修，API 不改声明）**：`stfs.h` 声明；`file.c 的 stfs_meta_file_open()` 返回 `NOT_SUPPORTED` | 每个消费者都会踩一次（Windows 已踩） | 40 线修完后，驱动 `->setattr` 可**二选一**（open flags 或 `file_truncate`）；当前驱动固定用 `file_truncate`（`stfs.h`） |
| **R8** | `total_bytes`/`free_bytes` 单位 | **✅ 采纳（文档级，v1.8.0）**：单位 = **字节**，口径与 `total_clusters × cluster_size` 一致 | `statfs` 的 `f_blocks/f_bfree` 直接喂 `df`；口径错一倍就是用户可见的错 | `stfs_linux_statfs()` 里删掉 TODO（已按字节口径写） |
| **R9** | 并发契约 | **✅ 采纳（文档级，v1.8.0）**：L2 多客户端、按主体并发；**调用方必须自行串行化同一卷句柄**；L4 单线程无锁；L3 单生产者单消费者 | Linux 与 Windows 都靠这条决定锁粒度 | 驱动侧每 sb 一个 `lib_lock`（`stfs_linux.h` 的 `STFS_LIB` 宏），与此契约对齐 |

**裁定汇总（Lead 2026-11-11 夜 + 人类补充）**：

| 需求 | 裁定 | 落到哪 |
|---|---|---|
| R1 设备通道 | ❌ 驳回（API 不新增；设备/IOCTL 管路归水泥，**仅 Windows 侧**） | Linux 走路 A ⇒ §1.6 D1/D2 债务 |
| R2 ctx 尺寸 | ✅ 采纳，v1.8.0 `library_info` 尾追加 `volume_ctx_bytes` | Lead |
| R3 / R8 / R9 | ✅ 采纳，v1.8.0 文档级（借用语义 / 字节口径 / 并发契约） | Lead |
| R5 日志解绑 | ↗ 转派 50 线 | lib-50-60-70 |
| R7 TRUNCATE 声明/实现不一致 | ↗ 转派 40 线（实现侧修，API 不改声明） | 40 线 |
| R4 / R6 | 保留（R4 待实测陌生卷返回码；R6 是「不要改坏」的约束） | 本块 |

**自查（铁律 2/3）**：以上没有一条要求**平台专属**入口——R1 被驳回正是为了守住这条；`fs-api-design/` 一个字节都没改。

---

## §4 未验证清单（不许当已验证用）

| # | 未验证 | 为什么 | 怎么才能核 |
|---|---|---|---|
| U1 | **内核态源码未编译**（`stfs_linux_dev.c`/`_sb.c`/`_inode.c`/`_main.c`） | 无内核树、无 make、无 gcc/clang（§0 F10）；MSVC 编不了内核头 | 在 WSL/CI 上 `make M=linux-driver modules`（三棵 LTS，P0-10） |
| U2 | `volume_open` 对**陌生卷**返回什么码 | 只读 `ledger.c 的 stfs_meta_volume_open()` 的入口段，未通读 open 全路径 | 拿 ext4/空设备各跑一次 `volume_open`，记返回码 |
| U3 | `dir_entry.name` 借用语义 | API 文档没写（R3） | 问 Lead / 读 40 的 `dir_enum` 实现 |
| U4 | `total_bytes`/`free_bytes` 单位 | API 文档没写（R8） | 同上 |
| U5 | 6.x VFS 接口名（`read_folio` vs `readpage`）与 5.15 差异 | 本机无内核头/无内核树 | 三棵 LTS 树上各编一次（P0-10） |
| U6 | `file_write` 的完整可用性 | 只确认入口存在（`file.c 的 stfs_meta_file_truncate_impl()`）与三处 `NOT_SUPPORTED`（`:6284,6287,6304`），未跑通写 | P0-7 的 `fsx` |
| U7 | 用户态直打块设备是否用 `O_DIRECT` | 未读 `safepath_platform_user.c` 的 open 段 | 读 `:481-505` |

---

## §5 变更记录

- 2026-11-11 21:2x（第一轮）：落盘骨架 → 补完 §1（薄层设计，含 §1.1 关键发现「公开 API 无设备 I/O 回调」）、§2（P0-1…P0-10 分步计划 + 负对照）、§3（R1…R9）、§4（未验证 7 项）。
- 本文件所有 `文件:行号` 均为本次会话实测读取/搜索所得；未读过的内容没有写进来。

---

## §6 第二轮的实测结果（不是声明，是跑出来的）

### 6.1 用户态转译表：**已编译、已运行**

| 项 | 事实 |
|---|---|
| 编译器 | MSVC cl 14.44，`/std:c11 /W4`（`F:/DSH/vs/VC/Auxiliary/Build/vcvars64.bat`） |
| 源 | `linux-driver/usermode/stfs_errno_map.c` + `test_errno_map.c`（只 include `stfs.h` + 标准头） |
| 编译结果 | **退出码 0，零 warning** |
| 运行结果 | **PASS（fails=0）**，19 条断言全绿；负对照：未映射码 `-9999` ⇒ `-EIO` 且 logger 被调用 1 次 |
| 证明了什么 | 状态码→errno 转译表正确；未映射码**不静默** |
| **没**证明什么 | 驱动能挂载（差一个 VFS 层，同 `AUDIT-LINUX.md 的 §6.1` 口径） |

**实测发现（已写进代码注释）**：MSVC 的 `<errno.h>` **没有** `EUCLEAN(117)`，且 `EOPNOTSUPP` 数值与 Linux 不同（MSVC=129，Linux=95）。
⇒ 在 Windows 上验证「Linux 的表」必须把目标平台数值钉死，并在 `__linux__` 下 `_Static_assert` 对齐（`usermode/stfs_errno_map.c` 的兼容层段）。
不这么做会**假绿**：表在 Windows 上「通过」，到 Linux 上数值全错。

### 6.2 静态判据：11 条，**全部有牙**

```
python3 linux-driver/verify/static_check.py --self-test
⇒ 语料 81 个文件（驱动 12 个）；C01..C11 全 ok；11 条变异全部被抓住；结果 PASS（fails=0）
```

| 检查 | 查什么 | 变异（负对照）怎么注入 |
|---|---|---|
| C01 | 铁律 3：05..90 无 OS 头（唯一例外 `20/safepath_platform_user.c`） | 往 `05/assembly.c` 尾部塞 `#include <stdio.h>` |
| C02 | 无 `submit_bio_wait`（风险#1） | 往 dev.c 塞一次调用 |
| C03 | 无红线复刻（`stfs_blk_alloc_`/`bitmap_`/`journal_head`/布局常量，风险#6） | 塞一次 `stfs_blk_alloc_reserve(` |
| C04 | `put_super` 里 `volume_close` 早于任何 `blkdev_put`/`kill_block_super`（§1.3 步②③） | 在 put_super 开头插 `blkdev_put(` |
| C05 | 债务边界：只有 `stfs_linux_platform.h` 可 include 库内部头（D1/D2） | 往 inode.c 塞 `#include "meta.h"` |
| C06 | 转译表 18 行（VFS 回调 ↔ API 成员）两侧都落地 | 把 `volume_query(` 改名 |
| C07 | 内核内联 errno 表 ≡ 用户态表（防漏测/防静默 -EIO） | 从用户态表删一行 |
| C08 | `MODULE_LICENSE`/`MODULE_DESCRIPTION` 存在 | 删 license |
| C09 | 拆除配对（open/close 成对，看**调用点**不看裸字符串） | 把 `file_close(` 改名 |
| C10 | 锁纪律：`.c` 里无裸 `sbi->api->X(`（必须经 `STFS_LIB` 宏） | 塞一次裸调用 |
| C11 | README 保留「未编译验证」声明（防后人删免责） | 把「未编译验证」改成「已编译」 |

**门禁自己被抓过两次（这条比结果本身更值钱）**：
1. C09 起初用裸字符串比对 ⇒ 日志文案 `file_close rc=%d` 让它在变异后仍然绿 ⇒ `--self-test` 报「无牙」⇒ 改成只认调用点 `file_close(`。
2. C10 起初把 `!sbi->api->info`（成员存在性检查）当成库调用 ⇒ 假红 ⇒ 改成只认 `sbi->api-><ident>(`。
⇒ 这正是 `AUDIT-LINUX.md 的 §5.1` L8 要的：**判据要能被自己的变异咬到**。

### 6.3 仍未验证（不许当已验证）

| # | 项 | 状态 |
|---|---|---|
| V1 | 内核态四个 .c 的编译 | **未编译**（无内核树/gcc/clang；MSVC 编不了内核头） |
| V2 | 挂载/读写/`fsx`/并发/`dm-delay` 超时 | **未运行**（需要 Linux 客机 + 内核模块） |
| V3 | `read_folio`/`writepages` | 骨架里是**空实现**（`linux-driver/README.md` §5 已登记） |
| V4 | `stfs_cursor_t` 字段名、`on_conflict` 策略码 | **未核**（TODO 标在源码里） |

> 真机判据脚本已备：`linux-driver/verify/selftest.sh`（P0-1/3/4/8/10 + 负对照 + dmesg/slab 外部事实），
> 本机跑不了，给 Linux 客机/CI 用。
>
> **可编判据**：`linux-driver/verify/build_check.py`（一键，退出码 0/1/**2=环境不具备**）。
> 它做正向 `make modules` + **两段式负对照**（副本未注入必须编过 = 2a，注入语法错误必须编不过 = 2b；2a 不成立就不给 PASS）。
> 本机实测：**只跑到第 0 步**（Windows 宿主；`wsl.exe` 返回 `Wsl/E_ACCESSDENIED`，本会话无法用 WSL）⇒ 输出「环境不具备，exit 2」。
> 即：探测与退出码语义**已验证**，编译段**未验证**。

## §7 变更记录（续）

- 2026-11-11 21:2x（第二轮 a）：`linux-driver/` 骨架落盘 —— `stfs_linux.h` / `_platform.h`（D1/D2 唯一落点）/ `_main.c` / `_dev.c` / `_sb.c` / `_inode.c` / `Makefile` / `Kconfig` / `README.md` / `verify/static_check.py` / `verify/selftest.sh` / `usermode/`。
- 2026-11-11 21:3x（第二轮 b）：用户态转译表用 MSVC **真编译真跑**（PASS 19/19）；静态判据 11 条 + `--self-test` 11 条变异全被抓住；§0 F10 与 §1.1 按 Lead 裁定更正（路 A 采纳、R1 驳回、债务 D1-D3 登记）。
- 2026-11-11 21:5x（第三轮）：新增 §8（27 行 API 成员清单 + G1…G10 缺口，v1.9.0 主输入）、§9（FUSE 一页纸）、§10（v1.8.0 切换）；代码切到 v1.8.0（ctx_bytes / ABI 精确匹配 / FITRIM→discard），修正根 id 与 i_ino 两处猜测。

---

## §8 Linux 侧完整 API 成员清单（**v1.9.0 主输入**）

> 口径：每个 VFS 回调 → 需要哪个 API 成员/操作码 → 现状（有 / 缺 / 语义不明）→ 缺则给建议签名与判据。
> 现状一律带 `文件:行号`。「有」= 公开 API 里存在且签名够用；「缺」= 公开 API 里没有，只能摸内部头（债务）。

### 8.1 成员清单（27 行）

| # | VFS 回调 | 需要什么 | API 成员 / 操作码 | 现状 |
|---|---|---|---|---|
| 1 | `mount`/`fill_super` | 打开卷 + 拿实现上下文 | `volume_open` `stfs.h` | **有**（但见 G1/G2：上下文与槽/缓冲的供给面缺） |
| 2 | `put_super`/`destroy_inode` | 关卷 / 关对象 | `volume_close` `stfs.h`、`file_close` `stfs.h` | **有**（关卷顺序陷阱见 §1.3 步②） |
| 3 | `sync_fs` | 刷卷 | `volume_flush` `stfs.h` | **有** |
| 4 | `->fsync`（单文件） | 刷该文件的持久化点 | 只有卷级 `volume_flush` | **语义不明**：无 per-file flush，`fsync(fd)` 只能刷整卷（见 G7） |
| 5 | `statfs` | 总量/可用 | `volume_query` `stfs.h` | **有**（v1.8.0 已定字节口径，`stfs.h`） |
| 6 | `iget`（ino → inode） | 按 `file_id` 取属性 | 无 | **缺**：`file_open` 的 `file_id` 分支直接 `NOT_SUPPORTED`（`file.c 的 stfs_meta_file_open()`「尚无 id 索引」）⇒ 见 G3 |
| 7 | `->getattr` | 现场取属性 | `file_get_attr` `stfs.h` | **有**（需句柄；无句柄时只能 `generic_fillattr`） |
| 8 | `->setattr`(ATTR_SIZE) | 截断 | `file_truncate` `stfs.h` | **有**，但要求句柄有父目录（`file.c 的 stfs_meta_file_truncate_impl()`）⇒ 必须经 `dir`+`component` 打开 |
| 9 | `->setattr`(mode/uid/gid) | POSIX 权限/属主持久化 | 无 | **缺**：`stfs_file_attrs_t` 只有 `ntfs_attrs`（`stfs.h`），无 mode/uid/gid ⇒ 见 G5 |
| 10 | `->setattr`(时间) | 改时间戳 | `file_set_attr` + patch mask `stfs.h` | **有** |
| 11 | `->lookup` | 父目录+单名 → 子对象 | `file_open(dir, component)` `stfs.h` | **有**（多分量路径 `NOT_SUPPORTED`，`file.c 的 stfs_meta_file_open()`） |
| 12 | `->create` | 新建/打开并报告是否新建 | `file_open` + `STFS_FILE_FLAG_CREATE/EXCLUSIVE`（`stfs.h`）+ `out_created`（`:1640`） | **有** |
| 13 | `->mkdir` | 建目录 | `dir_create` `stfs.h` | **有** |
| 14 | `->unlink`/`->rmdir` | 删条目 | `dir_remove` `stfs.h` | **有** |
| 15 | `->rename` | 改名/移动 | `dir_rename` `stfs.h` | **有**（`on_conflict` 策略码取值未核，§4 U） |
| 16 | `->link` | 硬链接 | `dir_link(symbolic=0)` `stfs.h` | **有** |
| 17 | `->symlink`/`->readlink` | 符号链接 | `dir_link(symbolic=1)` | **缺**：`dir.c 的 stfs_meta_dir_link()` 明确 `NOT_SUPPORTED`（「载荷格式未定义，不发明盘上格式」）⇒ 见 G6 |
| 18 | `->iterate_shared`（readdir） | 列目录 + d_type + ino | `dir_enum` `stfs.h` + `stfs_cursor_t` | **有**（名字借用语义 v1.8.0 已定，`stfs.h`） |
| 19 | `read_folio` | 读页 | `file_read` `stfs.h` + `segments` `:1097` | **有** |
| 20 | `writepages` | 回写页 | `file_write` `stfs.h` | **有** |
| 21 | `->mmap` | 页缓存映射 | 由 19/20 支撑 | **有**（驱动侧 aops 仍需实现，骨架里是空壳） |
| 22 | `FITRIM`/`->unlocked_ioctl` | 丢弃提示 | `discard` `stfs.h` / `STFS_OP_DISCARD 0x060A` `:605` | **有（v1.8.0 新增）** |
| 23 | `df` 校验 / 调试 | 空闲空间唯一权威的对外证明 | `alloc_walk` `stfs.h` / `STFS_OP_ALLOC_WALK 0x060B` `:607` | **有（v1.8.0 新增）** |
| 24 | 打开任意对象（含目录） | 句柄槽池 | `stfs_meta_slots_attach` `meta.h` | **缺公开入口**：`volume_open_options` 无槽字段（`stfs.h`）；不 attach 则 `file_open` 直接 `NO_SPACE`（`file.c 的 stfs_meta_file_open()`）⇒ 见 G1 |
| 25 | 关目录句柄 | 释放目录槽 | 无 | **缺**：`file_close` 明确拒绝目录句柄（`file.c 的 stfs_meta_file_close()`），且公开面没有 `dir_close` ⇒ 见 G4 |
| 26 | 卷识别（mount 时） | 「是不是我的卷」 | `volume_open` 的失败码 | **语义不明**：陌生卷返回什么码未验证（§4 U2）⇒ 见 G9 |
| 27 | 保留名拦截 | 库侧兜底 | 无 | **缺**（与 `drv-win.md 的 §4.2` R6 同源；`A0` 头承诺过「核心侧也拦一份」，20/30/40 实测 0 命中） |

### 8.2 缺口明细（建议签名 + 判据）

> 判据一律是**外部事实**：源码里某类调用归零 / 某个返回码出现 / 某个探针断言。

| ID | 要什么 | 谁卡住（证据） | 建议签名（只增不减，尾追加） | 判据（还清时怎么看出来） |
|---|---|---|---|---|
| **G1** | **句柄槽面进表**：`slots`/`slot_cap` | 不 attach ⇒ `file_open` = `NO_SPACE`（`file.c 的 stfs_meta_file_open()`）；现有消费者全部走内部头：`stfs_use.c 的 vol_bind()`、`stfs_win.c 的 StfsWinOpenVolume()`、`io_trace.c 的 main()` | `volume_open_options_t` 尾追加 `stfs_meta_handle_slot_t *slots; uint32_t slot_cap;`（或 `volume_slots_attach(volume, slots, cap)`） | 驱动里 `grep -c 'stfs_meta_slots_attach'` = 0，且 `ls` 一个 10k 目录不报 `NO_SPACE` |
| **G2** | per-volume 缓冲供给（`stage_memory`/`obj_scratch`/`cluster_scratch`/`cache_memory`/`io_scratch`） | 只能塞进 `ctx_storage` 指向的 40 私有结构（`meta.h`、`storage.h`） | 与 `drv-win.md 的 §4.2` **R1 完全同源**（Windows 侧独立提出同一需求） | 驱动里对 `stfs_meta_context_t`/`stfs_st_context_t` 的字段写入点归零（`drv-win` 侧现 30+ 行） |
| **G3** | **按 `file_id` 取属性**（无句柄） | `file_open(file_id)` = `NOT_SUPPORTED`（`file.c 的 stfs_meta_file_open()`）；`->iget`/`->getattr` 在 inode 无句柄时只能填缓存值（风险#5） | `stfs_status_t (*file_query)(stfs_handle_t volume, stfs_file_id_t id, uint32_t bypass_cache, stfs_file_attrs_t *out);`（操作码 `STFS_OP_FILE_QUERY`） | `stat` 一个刚 evict 过的 inode 仍得到真 size；驱动里 `generic_fillattr` 作为**唯一**属性来源的分支归零 |
| **G4** | **目录句柄关闭**（`dir_close` 或让 `file_close` 收目录） | `file_close` 拒目录（`file.c 的 stfs_meta_file_close()`）；`adversarial_probe.c 的 rw_fill()` 已实测「池满时拿到 `NO_SPACE`，而成因不是卷没有簇」 | `stfs_status_t (*dir_close)(stfs_handle_t handle);` | `mount → 遍历 10 万目录项 → umount` 全程槽用量回到 1（根）；`/proc/slabinfo` 不增长 |
| **G5** | POSIX `mode`/`uid`/`gid` 持久化 | `stfs_file_attrs_t` 无这三项（`stfs.h`），只有 `ntfs_attrs`（`:1056`） | 尾追加 `uint32_t posix_mode; uint32_t posix_uid; uint32_t posix_gid;` + `STFS_ATTR_PATCH_POSIX_*` 掩码 | `chmod 640 f; umount; mount; stat -c %a f` = 640；驱动里 `i_mode` 的常量赋值归零 |
| **G6** | 符号链接 | `dir.c 的 stfs_meta_dir_link()` `NOT_SUPPORTED` | `dir_link` 已够；需定义**载荷格式**（或新 `symlink_create(volume,parent,name,target)`） | `ln -s a b; readlink b` = a；`->symlink` 不再返回 `EOPNOTSUPP` |
| **G7** | per-file flush（可选） | 只有卷级 `volume_flush`（`stfs.h`） | `stfs_status_t (*file_flush)(stfs_handle_t handle, uint32_t sync);` | `fsync(fd)` 只刷该文件的提交点（可用 I/O 计数对比：卷级 flush 的写字节数远大于文件级） |
| **G8** | 根目录 id 进文档 | 约定存在但只写在代码注释：根 = `{FOLDER_LOG,0,0}`（`dir.c 的 dir_root_subject()`）；「父句柄即根」`assembly.c 的 ea_txn_commit_ex()` | 文档级：`stfs.h` 写明「根 `folder_id` = 0，根的句柄 = 卷句柄」 | 驱动里 `1u /* 根 */` 这类猜测归零（本块已踩过一次，见 §10） |
| **G9** | 卷识别布尔入口 | 陌生卷返回码未验证（§4 U2）；Windows 侧同样只能自己读扇区 0（`drv-win.md 的 §4.2` R5） | 与 `drv-win.md 的 §4.2` **R5 同源**：`stfs_status_t (*identify)(const stfs_sp_device_t *dev, uint32_t *out_is_stfs);` | 驱动里 `'S','T','F','S'` 字面量归零（Windows 侧现 3 处） |
| **G10** | 尺寸查询面补齐 | `volume_ctx_bytes` 已有（v1.8.0），但槽/缓冲尺寸仍无 | 尾追加 `uint32_t stage_bytes; uint32_t obj_scratch_bytes; uint32_t handle_slot_bytes;`（`library_info`） | 驱动里所有 `sizeof(stfs_meta_*)` 归零 |

### 8.3 与 Windows 侧需求的合并视图（避免两份 API 需求打架）

| 本块 | `drv-win.md` | 关系 |
|---|---|---|
| G1 句柄槽面 | R2（`drv-win.md 的 §4.2`） | **同一件事**，两侧独立提出 ⇒ 优先级最高 |
| G2 缓冲供给 | R1（`:320`） | **同一件事**，Windows 侧版更完整（含 `safepath`） |
| G9 卷识别 | R5（`:324`） | **同一件事** |
| G5 POSIX 属性 | 无 | Linux 独有 |
| G6 符号链接 | 无 | Linux 独有（Windows 走 reparse point，另有路径） |
| G3 按 id 取属性 | 无（Windows 用 FCB 常驻句柄） | Linux 独有（VFS inode 生命周期与 FCB 不同） |
| G4 目录句柄关闭 | 无（Windows 也漏，但 Windows 侧每卷句柄数更多） | **两侧都有隐患**，Linux 更早暴露（长驻 mount） |

> **给 Lead 的一句话**：G1/G2/G9 两侧同源 ⇒ 一次改动解两个平台；G3/G4/G5/G6 是 Linux 独有 ⇒ 只影响本块。

---

## §9 FUSE 备选路径：一页纸评估（**不投入实现**）

### 9.1 它是什么，不是什么

FUSE = 用户态守护进程 + 内核 `fuse.ko` 转接。它能给出「能被 mount 成目录」这条能力，**但它是第三套宿主面**（Windows FSD / Linux VFS 模块 / Linux FUSE），不是「VFS 驱动」的替代实现。

### 9.2 成本 / 收益

| 维度 | FUSE | 内核 VFS 模块 | 依据 |
|---|---|---|---|
| 新增代码量 | 需一个常驻守护进程 + 协议层（≈1–2k 行估，**未验证**，本块没写） | ≈600–900 行骨架（本块已交 1,072 行骨架，含 TODO） | 本块 `linux-driver/*.c` 实际行数 |
| 依赖 | `libfuse3` + `/dev/fuse` + 一个 systemd unit | 无（内核自带） | — |
| 每次操作开销 | 系统调用 → 内核队列 → 守护进程 → 再回来（至少 2 次上下文切换） | 一次内核内转译 | FUSE 协议固有 |
| 大 I/O | 受 `max_write`/`max_readahead` 限制，需调参 | 直接 `bio` | — |
| **崩溃影响** | 守护进程崩 = 该挂载点 `EIO`（**可恢复**，umount/重启守护进程） | 内核模块 oops = **整机 panic** | 这是 FUSE 唯一的结构性优势 |
| 启动期/EFI 期可用 | 否 | 否（B0 另有只读驱动） | `CEMENT-FLOW.md 的 §六` |
| 调试成本 | 高（用户态可 gdb，但协议层黑盒） | 中（`dmesg` + `CONFIG_DEBUG_*`） | — |
| 与「驱动只做翻译」 | **不违反**：守护进程同样只调库 | 不违反 | 铁律 1 |
| 与「兼容层不能彻底崩溃」 | **更好**：进程隔离 | 更差：内核内崩溃即整机 | 你给的约束 |

### 9.3 三条硬结论

1. **FUSE 不减少 API 缺口**：G1/G3/G4/G5 一条都不会因为换了宿主面而消失（一样要句柄槽、一样要按 id 取属性、一样要目录句柄关闭、一样要 POSIX 属性）。⇒ **不能拿 FUSE 当「绕开 v1.9.0」的理由。**
2. **FUSE 会把「拆除配对」从 1 处变成 3 处**：守护进程生命周期 + 挂载点 + 槽/句柄池。§1.3 的六步判据要重写一遍，且 `auto_unmount` 失败时的残留比内核模块更难观测。
3. **收益集中在「崩溃不炸机」与「不用编内核模块」**：如果目标是**先把语义跑通**（P0-3/P0-4/P0-6 的读路径），FUSE 是合理的**临时验证载体**；如果目标是交付可 `mount` 的产品形态，它比内核模块多一层运维面。

### 9.4 建议（一句话）

**不投入实现**；把 FUSE 记为「**验证载体备选**」，只在两种情况下启用：(a) 需要在不装内核模块的机器上跑端到端语义验证；(b) 内核模块的 oops 风险成为阻塞（真机上炸过一次之后）。**主路径仍是 VFS 模块。**

---

## §10 API v1.8.0 切换记录（本块已切）

| 变更 | 本块动作 | 位置 |
|---|---|---|
| `library_info.volume_ctx_bytes`（R2） | `stfs_linux_ctx_bytes()` 改为读该字段；**未申报（0）⇒ 拒绝**，不再退 40 私有尺寸 ⇒ **债务 D3 已还清** | `stfs_linux.h` |
| ABI minor 精确匹配 | `stfs_query_interface(MAJOR, MINOR)` 已按精确匹配写；注释标明「库升 minor 后驱动必须同批重编」 | `stfs_linux_sb.c` |
| `discard` 成员 + `STFS_OP_DISCARD` | 新增 `->unlocked_ioctl` 的 `FITRIM` 分支 → `api->discard`；设备级仍由 `stfs_sp_device_t.discard_sectors` 提供（两层不同，别混） | `stfs_linux_inode.c` |
| `alloc_walk` 成员 | 未接（VFS 不需要；留给 `df` 校验/调试探针） | — |
| `dir_entry.name` 借用语义 | readdir 在锁内 `memcpy` 后再 `dir_emit`（已按定稿写） | `stfs_linux_inode.c` |
| `total/free_bytes` 字节口径 | `statfs` 按字节换算成 `f_blocks/f_bfree` | `stfs_linux_sb.c` |
| 并发契约（同一卷句柄不得两线程同时调用） | 每 sb 一个 `lib_lock`，全部库调用经 `STFS_LIB()` 宏 | `stfs_linux.h` |
| MSVC errno 差异进文档 | 用户态转译表已钉死目标数值 + `__linux__` 下 `_Static_assert` | `usermode/stfs_errno_map.c` |
| `volume_format_options.uuid16` | 不属本块（mkfs 在 D0 线） | — |

**本块按 v1.8.0 自查出的两处代码错（已修）**：
1. 根目录 `folder_id` 我原先写 `1u`（猜的）——真约定是 **0**（`dir.c 的 dir_root_subject()`）。已改为 0，并把「根的句柄 = 卷句柄」（`assembly.c 的 ea_txn_commit_ex()`）落进代码。
2. `i_ino` 直接取 `file_id` 会让根的 ino = 0（VFS 里 0 表示「无 inode」）。已改为 `file_id + 1`。

> 这两条正是 §8 G8 的理由：**约定只写在代码注释里，每个消费者就会各猜一次**。

---

## §11 最小补丁草案（**给 Lead 落 API，本块不写代码补丁**）

> 你裁定：G1/G4/G3/G9 进 API，G5/G6 也进（按平台惯例语义）。本节就是**可直接抄进 `stfs.h` 的草案**。
> 全部为**尾追加**（`struct_size` 保护 + 新 vtable 成员追加在表尾），不删不改既有入口（铁律 2）。

> **状态（2026-11-12 00:2x 更新，避免两套解释）**：
> - **G4 / G3 / G9 已在 v1.11.0 落地**（B2a 提交 `e320d59`），实际签名以 `stfs.h` 为准（`volume_identify` 收 `const void *device_desc` + size；`dir_close(volume, dir)`；`file_query(volume, file_id, out)`）。§11.2/§11.3/§11.4 保留为**设计依据与判据来源**，不再是待落草案。
> - **G1** 等 T3 的 `stfs_kernel_v1_t` + 句柄槽 attach。
> - **G5 / G6 是 v1.12.0 定稿**（本轮细化，见 §11.5/§11.6）。
> - 设备类签名一律沿用 B2a 已验证的形态：**`const void *` + size**，不把 20 的 `stfs_sp_device_t` 泄漏进公开 API。

### 11.0 通用规矩（六条，适用于本节所有条目）

| # | 规矩 | 依据 |
|---|---|---|
| U1 | 结构体字段**只尾追加**，`struct_size` 由调用方填；实现只解释已知前缀 | `stfs.h` |
| U2 | vtable 成员**只追加在表尾**（插中间 = MAJOR 布局变更） | `stfs.h` 原文 |
| U3 | 新操作码占 `0x060C` 起（`0x060A` DISCARD / `0x060B` ALLOC_WALK 已用） | `stfs.h` |
| U4 | v1.8.0 起 **minor 精确匹配** ⇒ 每个 MINOR 变更都要求消费者同批重编；但**不要求改代码**（新字段不填 = 0 = 旧行为） | `stfs.h` |
| U5 | 每个新入口必须能回答「谁在消费」，否则不立项 | `CEMENT-FLOW.md 的 §三` |
| U6 | 落地后本块**同批删旧解释**（删驱动里那份内部头调用），不留两套 | `CEMENT-FLOW.md 的 §四` |

### 11.1 G1 —— 句柄槽 attach（**必须有**；不 attach 则任何 `file_open` 失败）

```c
/* ── stfs_volume_open_options_t 尾追加（v1.10.0，MINOR）────────────────────
 * 为什么进 options 而不是 open 之后再 attach：open 之后 attach 意味着「挂载成功但打不开文件」
 * 是一个中间态，而 mount 是唯一能干净失败的地方（fail-closed）。
 */
void     *handle_slots;      /* 调用方提供的槽数组；NULL = 本卷不支持打开对象 */
uint32_t  handle_slot_cap;   /* 槽数；0 = 同上。建议内核挂载 >= 4096 */
uint32_t  reserved4;         /* 保留，必须为 0 */
```

```c
/* ── stfs_library_info_t 尾追加（v1.10.0，MINOR）─────────────────────────
 * 调用方靠它算数组字节数，**不得**知道槽的布局（40 的私有类型）。
 */
uint32_t  handle_slot_bytes; /* 单个槽多少字节；0 = 本实现不支持句柄面 */
```

| 项 | 内容 |
|---|---|
| **语义** | `handle_slots == NULL || cap == 0` ⇒ 只读元数据面可用（`volume_query`/`volume_flush`），但任何 `file_open`/`dir_create` 返回 **`STFS_ERR_NOT_READY`**（见下「为什么不复用 NO_SPACE」）。数组必须 8 字节对齐、容量 ≥ `cap × handle_slot_bytes`，不足 ⇒ `STFS_ERR_INVALID_ARG`（open 时拒，fail-closed）。 |
| **为什么不复用 `NO_SPACE`** | 现在不 attach 时 `file_open` 报 `NO_SPACE`（`file.c 的 stfs_meta_file_open()`），而 `NO_SPACE` 的正常含义是「卷没簇」⇒ **成因不可分辨**。`adversarial_probe.c 的 rw_fill()` 已经把这条写成实测记录。`NOT_READY` 才是「宿主没给资源」。 |
| **判据（外部事实）** | ① 驱动里 `grep -c stfs_meta_slots_attach` = 0；② `ls` 一个 10k 条目目录不出现 `ENOSPC`；③ 造一个真满的卷，`file_open` 仍返回 `NO_SPACE`（证明两者可分辨）；④ `adversarial_probe` 的「池满 NO_SPACE」用例改判 `NOT_READY`。 |
| **消费方** | Linux（本块，G1 阻塞项）；Windows（`drv-win.md 的 §4.2` R2，同源）；任何长驻宿主 |
| **兼容性** | 老调用方不填 ⇒ NULL/0 ⇒ 行为 = 今天（能开卷、不能开文件），无静默变化 |

### 11.2 G4 —— `dir_close`（**必须有**；长驻 mount 的慢性槽泄漏）

```c
/* ── stfs_api_v1_t 表尾追加（v1.10.0，MINOR）──────────────────────────────
 * 对称于 file_close：释放对象句柄槽。
 */
stfs_status_t (*dir_close)(stfs_handle_t handle);
```

| 项 | 内容 |
|---|---|
| **语义** | 释放 `STFS_META_SLOT_DIR` 槽（`generation++`，防悬垂复用）；**不改盘上任何东西**（关闭不是删除）。对 FILE 槽 ⇒ `STFS_ERR_INVALID_HANDLE`（与 `file_close` 拒目录严格对称）；对卷句柄 ⇒ `STFS_ERR_INVALID_HANDLE`；已关过的句柄 ⇒ `STFS_ERR_INVALID_HANDLE`。 |
| **不做什么** | 不实现「关闭即收纳」那类副作用（那是 `file_close` 的 B2 小文件合并逻辑，目录不适用）；不删条目。 |
| **判据（外部事实）** | ① `mount → 遍历 10 万目录项 → umount`，期间槽占用峰值 ≤ 同时打开的文件数（目录不累积）；② 3 槽池遍历 10 个目录必须成功（现在必失败，可作负对照）；③ `rmmod` 后 `/proc/slabinfo` 自建 cache 回 0；④ `file_close` 对目录仍返回 `INVALID_HANDLE`（对称性不被破坏）。 |
| **消费方** | Linux（每个 dir inode 一个句柄；`->iterate_shared` 每次要）；Windows（FCB 同样需要，`drv-win` 侧亦缺） |
| **为什么比 G1 更急** | G1 是「根本打不开」，一测就红；G4 是「能跑，跑久了才死」，且在**长驻 mount** 上必然发生 ⇒ 更阴。 |

### 11.3 G3 —— 按 `file_id` 取属性（零写、不开句柄）

```c
/* ── 新操作码（v1.10.0）── */
STFS_OP_FILE_QUERY = 0x060C,

/* ── stfs_api_v1_t 表尾追加 ── */
stfs_status_t (*file_query)(stfs_handle_t volume,
                            stfs_file_id_t id,
                            uint32_t bypass_cache,
                            stfs_file_attrs_t *out);
```

| 项 | 内容 |
|---|---|
| **语义** | 按 `file_id` 定位属性记录并填 `out`。**不开句柄、不改状态、零写**（与 `probe` 同级纪律，`AUDIT-LINUX.md 的 §5.1` L5）。`id == 0` ⇒ 根目录属性（`class_ = DIRECTORY`、`size_bytes = 0`）。找不到 ⇒ `STFS_ERR_NOT_FOUND`；`out == NULL` ⇒ `INVALID_ARG`；`bypass_cache` 语义同 `file_get_attr`（`stfs.h`）。 |
| **为什么不复用 `file_open(file_id)`** | 那条路明确 `NOT_SUPPORTED`（`file.c 的 stfs_meta_file_open()`「尚无 id 索引」），且就算实现也会**占一个句柄槽**——对 `->iget` 是灾难（每个 inode 一个槽）。 |
| **判据（外部事实）** | ① `stat` 一个刚 evict 过的 inode 仍得到真 size（不是 0、不是缓存值）；② 驱动里「`generic_fillattr` 是属性唯一来源」的分支归零；③ `file_query` 不消耗槽：连续调 10 万次后 `handle_capacity` 占用不变。 |
| **消费方** | Linux `->iget` / `->getattr`（NFS export、`open_by_handle_at` 也靠它）；Windows 侧「按 FCB 里的 id 刷新属性」同样受益 |

### 11.4 G9 —— 卷识别（`volume_probe`；同时解 R4「不是我的卷 vs 我的卷坏了」）

```c
/* ── stfs_api_v1_t 表尾追加（v1.10.0，MINOR）──────────────────────────────
 * 只读探针：这是不是 StFS 卷。零写。
 */
stfs_status_t (*volume_probe)(const stfs_volume_open_options_t *opts,
                              uint32_t *out_is_stfs);
```

| 项 | 内容 |
|---|---|
| **语义** | 复用 `opts` 里的设备通道（不新增参数类型 ⇒ 不把 20 的 `stfs_sp_device_t` 泄漏进公开 API）：读 LBA0 + 校 OEM id / `0x55AA` / 总账魔数。**零写**。返回码三态：① `STFS_OK` + `*out_is_stfs = 1` ⇒ 是我的卷、完好；② `STFS_OK` + `*out_is_stfs = 0` ⇒ **不是我的卷**（正常情况，不是错误）；③ `STFS_ERR_CORRUPT` / `LEDGER_*_CORRUPT` ⇒ 是 StFS 但坏（**必须能与②分辨**，这就是 R4）。 |
| **判据（外部事实）** | ① `mount -t stfs` 一个 ext4 卷 ⇒ `-EINVAL`（走②）；② `mount -t stfs` 一个头部被改坏的 StFS 卷 ⇒ `-EUCLEAN`（走③）；③ 驱动里 `'S','T','F','S'` 字面量与手工扇区 0 解析归零（Windows 侧现 3 处：`stfs_win.c 的 StfsWinJournalWire()/7377/7733`）；④ 探针不发写：`dm-flakey` 只读跑一次，必须无写 I/O。 |
| **消费方** | Linux `fill_super`；Windows mount（`drv-win.md 的 §4.2` R5 同源）；将来 `blkid`/udev 规则 |

### 11.5 G5 —— POSIX 属性（v1.12.0 定稿；只存「位 + 整数」，不建权限模型）

```c
/* ── stfs_file_attrs_t 尾追加（v1.12.0，MINOR）：16 字节 ⇒ 152 -> 168，仍 8 字节对齐 ── */
uint32_t  posix_mode;     /* 低 12 位（07777）的权限/特殊位；**不含类型位**（类型看 class_） */
uint32_t  posix_uid;      /* 不透明整数，不解释为账号 */
uint32_t  posix_gid;      /* 同上 */
uint32_t  posix_present;  /* 1 = 上面三个有效；0 = 未设置（实现按 class_ 派生默认） */

/* ── stfs_file_attrs_patch_t 尾追加（v1.12.0）：16 字节 ⇒ 64 -> 80，仍 8 字节对齐 ── */
uint32_t  posix_mode;
uint32_t  posix_uid;
uint32_t  posix_gid;
uint32_t  reserved1;      /* 保留，必须为 0（保对齐；也给将来 posix_acl 留位） */

/* ── mask 追加（0..7 已用） ── */
#define STFS_ATTR_PATCH_POSIX_MODE (UINT64_C(1) << 8)
#define STFS_ATTR_PATCH_POSIX_UID  (UINT64_C(1) << 9)
#define STFS_ATTR_PATCH_POSIX_GID  (UINT64_C(1) << 10)
```

| 项 | 内容 |
|---|---|
| **语义（你的既定口径）** | 只持久化**位与整数**：`posix_mode` 低 12 位、`uid/gid` 为不透明整数。**不做** ACL、**不做** capability、**不做**属主校验、**不做** setuid 语义（位照存，生效与否由宿主决定）。库侧**不据此做权限判定**——权限判定是宿主（VFS）的事。 |
| **为什么要多一个 `posix_present`** | 若用「`mode == 0` = 未设置」，`chmod 000` 就永远存不下去（合法的 0 与「未设置」撞车）。⇒ 显式给存在位；实现侧只要 mask 里任一 POSIX 位置位，就同时把 `posix_present` 置 1。 |
| **未设置时的默认** | 由 `class_` 派生（文件 0644 / 目录 0755 / 符号链接 0777），**不写盘**、不回填进 `posix_mode`（读出来仍是 0 + present=0）。 |
| **判据（外部事实）** | ① `chmod 640 f; umount; mount; stat -c %a f` = 640；② **`chmod 000 f` 往返后 `stat -c %a f` = 0 且 `posix_present` = 1**（专堵「0 = 未设置」的坑）；③ `chown 1000:1000 f` 往返后 `stat -c %u:%g` = 1000:1000；④ 驱动里 `i_mode` 的常量赋值归零（现在 `S_IFREG | 0644` 是**编出来的值**，违反风险#6）；⑤ `ls -l` 不因 chmod 而报错。 |
| **负对照（改坏了会红）** | 去掉 `posix_present`、改回「`mode == 0` 即未设置」⇒ 判据②必红（`chmod 000` 往返后变 644）。把 uid/gid 当账号校验 ⇒ `chown 1000:1000` 在无该账号的机器上必红（本设计要求**不校验**）。 |
| **谁在消费** | Linux：`chmod`/`chown`/`umask`/`stat`（VFS 用 `i_mode`/`i_uid`/`i_gid` 做权限判定）。Windows：**不用**（走 `ntfs_attrs`），所以是**纯加性、不影响 Windows**。 |
| **兼容性** | 老调用方 `struct_size` 小于新长度 ⇒ 实现只解释前缀，行为与今天逐字相同（默认 0644/0755）。新字段不填 = present=0 = 不写盘。 |
| **明确不做** | ACL / 扩展属性、capability、SELinux 标签、属主/组的账号解析、`chmod` 的继承（setgid 目录位照存但不实现继承语义）。 |

### 11.6 G6 —— 符号链接（v1.12.0 定稿；只存目标字符串，不解析不跟随）

```c
/* ── 新操作码（v1.12.0）── */
STFS_OP_FILE_SYMLINK_READ = 0x020F,   /* 文件族下一个空位（0x020E FILE_UNLOCK 已用） */
STFS_OP_DIR_SYMLINK_CREATE = 0x0307,  /* 目录族下一个空位（0x0306 SET_PROGRAM_FOLDER 已用） */

/* ── stfs_api_v1_t 表尾追加（v1.12.0，MINOR）── */
stfs_status_t (*symlink_create)(stfs_handle_t volume, stfs_handle_t parent,
                                const char *name, const char *target,
                                stfs_handle_t *out_handle,
                                stfs_file_attrs_t *out_attrs);
stfs_status_t (*symlink_read)(stfs_handle_t volume, stfs_handle_t handle,
                              char *buf, uint32_t cap, uint32_t *out_len);
```

| 项 | 内容 |
|---|---|
| **语义** | `target` = UTF-8 NUL 终止字符串，长度 1..4095（0 或超长 ⇒ `STFS_ERR_NAME_INVALID` / `PATH_TOO_LONG`）。**只存不解析、不跟随、不做循环检测**。创建后 `class_ = STFS_FILECLASS_SYMLINK`、`link_count = 1`、`size_bytes = strlen(target)`（让 `stat -c %s` 符合 POSIX 习惯）。`symlink_read` 返回目标串：成功时 `*out_len = 实际长度`（**不含** NUL）；`cap` 不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL` 且 `*out_len` 仍填真实长度（便于调用方重试）；句柄非 SYMLINK ⇒ `STFS_ERR_INVALID_ARG`。 |
| **为什么不复用 `dir_link(symbolic=1)`** | ① 那个位在 Windows 侧语义是 reparse point，混用等于把两套语义塞进一个位（`stfs.h` 的 `stfs_file_flag_t` 已有 `DIRECTORY`/`CREATE` 共位的历史教训）；② `dir_link` 只写不读，缺读目标入口。⇒ 新开两个成员，`dir_link(symbolic=1)` **保持现状** `NOT_SUPPORTED`（`dir.c 的 stfs_meta_dir_link()` 不动）。 |
| **判据（外部事实）** | ① `ln -s a b; readlink b` = `a`；② `stat -c %s b` = 1（目标串长度，不是目标文件大小）；③ 4096 字节目标 ⇒ `ENAMETOOLONG`（**不截断**）；④ **悬空链接**（目标不存在）`readlink` 仍返回原串；⑤ 驱动里 `->symlink` 不再返回 `EOPNOTSUPP`。 |
| **负对照（改坏了会红）** | 把 `symlink_read` 实现成「打开目标再读内容」⇒ 判据④必红（悬空链接会 `ENOENT`）。把超长目标截断保存 ⇒ 判据③必红。 |
| **谁在消费** | Linux：`ln -s` / `readlink` / 动态链接器（`/lib/...` 大量符号链接）/ `find -type l`。Windows：不走这条（reparse point 另路，本次不动）。 |
| **兼容性** | 纯尾追加；老调用方看不到新成员，行为不变。 |
| **明确不做** | 路径规范化、相对/绝对语义判断、循环检测、跨卷链接限制、`readlinkat` 的 `AT_SYMLINK_NOFOLLOW` 语义（那由 VFS 层处理，库只存串）。 |

### 11.7 改动清单（Lead 侧要动哪些文件）

| 文件 | 改什么 | 版本 |
|---|---|---|
| `fs-api-design/stfs.h` | ① `stfs_volume_open_options_t` 尾追加 `handle_slots/handle_slot_cap/reserved4`；② `stfs_library_info_t` 尾追加 `handle_slot_bytes`；③ `stfs_file_attrs_t` 尾追加 `posix_mode/uid/gid`；④ `stfs_file_attrs_patch` mask 加 3 位；⑤ `stfs_api_v1_t` 表尾追加 `dir_close`/`file_query`/`volume_probe`/`symlink_create`/`symlink_read`；⑥ 操作码 `STFS_OP_FILE_QUERY = 0x060C`；⑦ 注释写明「根 `folder_id` = 0、根句柄 = 卷句柄」（G8） | v1.10.0 |
| `fs-api-design/index.d.ts` | 同步上述类型（TS 侧字段顺序必须与 C 一致，`struct_size` 语义照旧） | v1.10.0 |
| `fs-api-design/API-设计文档.md` | 每个新入口一节：语义 / 失败码 / 判据 / 消费方（可直接抄本节表格） | v1.10.0 |
| `fs-api-design/CHANGELOG.md` | 一条 MINOR，写明「minor 精确匹配 ⇒ 消费者须同批重编」 | v1.10.0 |
| `05-API装配层/assembly.c` | 透传：`ea_volume_open` 把 `handle_slots/cap` 交给 40（`stfs_meta_slots_attach`）；`dir_close`/`file_query`/`volume_probe` 别名或薄适配；`ea_cap_report` 反映新能力位 | v1.10.0 |
| `05-API装配层/stfs_api_assembly.h` | 若新增取表校验项（成员非空），同步 | v1.10.0 |
| `fs-api-design/stfs.h`（**v1.12.0 增量**） | ① `stfs_file_attrs_t` 尾追加 `posix_mode/posix_uid/posix_gid/posix_present`（152 → 168，8 对齐）；② `stfs_file_attrs_patch_t` 尾追加同名三字段 + `reserved1`（64 → 80）；③ mask 加 `<< 8/9/10` 三位；④ 操作码 `STFS_OP_FILE_SYMLINK_READ = 0x020F`、`STFS_OP_DIR_SYMLINK_CREATE = 0x0307`；⑤ 表尾追加 `symlink_create` / `symlink_read` | v1.12.0 |
| `fs-api-design/index.d.ts` | 同步上述字段与成员（TS 字段顺序必须与 C 一致） | v1.12.0 |
| `05-API装配层/assembly.c` | `symlink_create`/`symlink_read` 别名或薄适配；`file_set_attr` 的 mask 透传新三位；`ea_cap_report` 视需要申报 | v1.12.0 |
| `40-元数据引擎/file.c` + `dir.c` | 属性记录新增 POSIX 三字段 + 存在位（盘上布局由 40 定，**不在本块范围**）；`symlink` 载荷格式与读写路径 | v1.12.0 |

### 11.8 落地后本块要**同批删除**的东西（铁律 8）

| 债 | 落地后删什么 | 删干净的判据 |
|---|---|---|
| D1（路 A） | `linux-driver/stfs_linux_platform.h` **整个文件**；`stfs_linux.h` 改回只 include `stfs.h`；`Makefile` 里 `STFS_LIB20/30/40_INC` 三行 | `grep -c 'safepath.h\|storage.h\|meta.h' linux-driver/*.c linux-driver/*.h` = 0；C05 检查改为「全驱动禁 include」 |
| D3（ctx 尺寸） | `stfs_linux_ctx_bytes()` 的兜底分支（已删，v1.8.0 已还清） | 已完成 |
| 根 id 猜测 | `stfs_linux_iget(sb, 0u /* folder_id 0 = 根 */)` 的注释改为引用 `stfs.h` 的正式约定 | 源码里不再出现「约定 =」这类本仓注释 |
| 手工扇区 0 解析 | 本块没有（路 A 也没做）——**保持没有**，靠 G9 | 驱动里 `'S','T','F','S'` 字面量 = 0 |

---

## §12 需要在 Linux 上跑的几条命令（给 Lead 代跑；输出贴回本节）

> 目标：一次拿到「能编 / 判据有牙 / 用户态转译表 / 静态判据」四类事实。
> 不需要网络；**只有装内核头需要**（装不上就记「环境不具备」，这不是失败）。

### 12.1 复制粘贴块（整段跑，别挑）

```sh
# 0) 环境自检（先看清楚有没有内核头）
uname -r
ls -d /lib/modules/$(uname -r)/build 2>&1
gcc --version | head -1
python3 --version

# 0b) 若 /lib/modules/$(uname -r)/build 不存在：尝试装（需要网络/提权；装不上就停在这里，记「环境不具备」）
#     sudo apt-get update && sudo apt-get install -y linux-headers-$(uname -r)

# 1) 把仓库复制到 Linux 本地盘（**别在 /mnt/f 上直接编**：kbuild 在 drvfs 上易出 inode/大小写问题）
cp -a /mnt/f/Workspace/nxfs-impl-wt-rename ~/stfs-drv
cd ~/stfs-drv/linux-driver

# 2) 一键判据（正向编译 + 两段式负对照 + 用户态 + 静态判据）
python3 verify/build_check.py 2>&1 | tee /tmp/build_check.log
echo "EXIT=$?"

# 3) 若第 2 步在第 0 步就 exit 2（没内核头），仍可跑这两条（不需要内核头）：
python3 verify/static_check.py --self-test 2>&1 | tail -20; echo "EXIT=$?"
gcc -std=c11 -Wall -Wextra -Werror -I ../fs-api-design -I usermode \
    usermode/stfs_errno_map.c usermode/test_errno_map.c -o /tmp/t && /tmp/t | tail -5; echo "EXIT=$?"

# 4) 若第 2 步编译红了：贴这段（只看前 40 行错误）
make -C /lib/modules/$(uname -r)/build M=$PWD modules 2>&1 | grep -E 'error|warning' | head -40
```

### 12.2 预期结果（绿长什么样）

| 步 | 绿的样子 | 红的样子（贴回来我看） |
|---|---|---|
| 0 | 四行都有输出，`/lib/modules/.../build` 存在 | `ls: cannot access ...` ⇒ 环境不具备，跳到步 3 |
| 2 | 末行 `结果：PASS（fails=0）`，且含 `2b 负对照：注入错误后编译失败` | `FAILED（n 条）`；或 `2a 副本编译失败`（说明副本布局有问题，不是驱动的问题） |
| 3 | `static_check` 末行 `PASS（fails=0）`；`test_errno_map` 末行 `PASS（fails=0）` | 任一 `FAILED` |
| 4 | 无输出（零 error/warning） | 有 `error:` ⇒ **这就是本块最需要的输入** |

### 12.3 贴回格式（省你时间，直接复制这个模板）

```
### Linux 代跑结果（<日期> / <内核版本> / <gcc 版本>）
[步0] uname -r = ...
       /lib/modules/.../build = 存在 | 不存在
[步2] EXIT=... ；末 6 行：
      <贴>
[步3] static_check EXIT=... 末 3 行：<贴>
      test_errno_map EXIT=... 末 3 行：<贴>
[步4] error/warning 前 10 行：<贴>（无则写「零」）
```

### 12.4 我预判的三个红点（跑之前先记下，免得当成驱动缺陷）

| # | 预判 | 为什么 | 真红了怎么办 |
|---|---|---|---|
| P1 | `stfs.h` 在内核里编不过 | 它只 include `<stddef.h>`/`<stdint.h>`（`stfs.h`），内核都有；`STFS_STATIC_ASSERT` 退化为 `_Static_assert`（`:82-84`）需 C11，现代内核默认 `-std=gnu11` ⇒ **风险低** | 若报 `_Static_assert` 不可用 ⇒ 内核版本太老（< 5.15），按 P0-10 只支持 5.15+ |
| P2 | `safepath.h`/`storage.h`/`meta.h` 三个内部头编不过 | 它们是库内部头，**从没打算在 `-D__KERNEL__` 下编**（可能用到用户态设施） | 这是 D1 债的**真实代价**，正好是「路 A 不可持续」的证据；届时把错误贴回来，我据此写「最小内部头替换清单」 |
| P3 | `-Wall -Wextra` 报 unused / 隐式声明 | 骨架里有 TODO 与未用参数（`(void)` 已尽量加） | 贴回来，我逐条修；**不许**用 `-Wno-*` 换绿（`AUDIT-LINUX.md 的 §1.3`） |

> P2 是我最想知道的：如果三个内部头在 `-D__KERNEL__` 下编不过，那么 **G1/G2 就从「优化」变成「阻塞」**，v1.10.0 的优先级要再提。
> **（2026-11-11 23:3x 补：已预检，见 §12.5 —— 只有 `safepath.h` 一处，且对策已在驱动侧落地。）**
> **（2026-11-11 23:4x 补：Lead 代跑已证 —— WSL 有同版本内核头，且 `safepath.h` 在 `-ffreestanding -D__KERNEL__` 下 `-fsyntax-only` 零错误；T20 本体命令块见 §12.6。）**
### 12.5 P2 的预检结果（**已定位，不必等 T20 才知道**）

把三个内部头的 include 图逐个读过（不是猜）：

| 头 | 直接 include | 是否内核安全 |
|---|---|---|
| `safepath.h` | `stfs.h`；`__STDC_HOSTED__` 为真时 `#include <string.h>`，否则自声明 `memcpy`/`memset` | ⚠️ **hosted 模式下必红** |
| `storage.h` | `stfs.h`/`safepath.h`/`stfs_disk_layout.h`/`stfs_storage_layout.h`（本头不再重复判 hosted，只在注释里指向 `safepath.h`） | ✅ |
| `meta.h` | 上述 + `stfs_meta_layout.h` | ✅ |
| `stfs_disk_layout.h` / `stfs_storage_layout.h` / `stfs_meta_layout.h` | 只有项目内头 + `stfs.h` | ✅ |

**结论**：P2 的风险**只集中在 `safepath.h` 一处**，而且原因不是「用了用户态设施」，是 **hosted/freestanding 分派**：
内核模块默认 `__STDC_HOSTED__=1` ⇒ 它会 `#include <string.h>`，而内核里没有 libc 的 `string.h` ⇒ **首次编译必定停在这里**。

**对策（已在驱动侧落地，不动库）**：`Makefile` 加一行 `ccflags-y += -ffreestanding` ⇒ `__STDC_HOSTED__=0` ⇒ 走自声明分支；内核自带 `memcpy`/`memset`，链接不缺符号。
要复现「原始失败」留证据：把那行注释掉再编一次（一次只动一个变量）。

> 这条同时是 **D1 债的第一个真实代价**：不是为了功能，而是为了让「路 A 的内部头」能在内核下编译（现为**四包**：20/30/40 + 50 的 `journal.h`，见 `linux-driver/README.md` 债务表）。
> 也是给 T20 省一次往返 —— 唯一一次 WSL 会话不该浪费在一个已知会红的地方。

---

### 12.6 T20 本体命令块（**2026-11-12 更新：已跑通，本节改成现行口径**）

**历史（保留，但别重跑）**：本节原来给的是「两段式」——第一段注释掉 `Makefile` 的 `-ffreestanding`（预期红在 `safepath.h` 的 `<string.h>`），第二段恢复（预期绿）。

**实测结论：第一段已经不会红了。** `lib-20-30` 给 `safepath.h` 加了 `__KERNEL__` 档（用 `<linux/string.h>`）并排在三档**最前** ⇒ 内核构建走不到 `<string.h>`；
注释掉那行**照样出 `.ko`（4066616 B / 0 error）**。⇒ 那条负对照**已废弃**，不许再当验收的另一半。
（同一节的整仓 `cp -a` 准备也废弃：仓库 2 GB+，实测拷到 649 MB 还在长 ⇒ 改由 `verify/t20_build.sh` 做**定向同步**，先 `--dry-run` 看量级。）

**现行两条命令**（都在 Linux 上跑；脚本自己同步，不整仓拷）：

```sh
cd linux-driver
bash verify/t20_build.sh          # 正向：定向同步 → 拷库源 → libsrc.mk → make → 报告 undefined 符号
bash verify/negctl_kernel_hdr.sh  # 负对照：打**现在承重的那一环**（见下表）
```

`negctl_kernel_hdr.sh` 的三段，**缺一段就判「负对照无效」**（不是判红）：

| 段 | 做什么 | 必须成立 |
| :--- | :--- | :--- |
| 0 基线 | `t20_build.sh` 正常构建 | 退出码 0 + 日志 `error:` 数 0 + `.ko` 存在 |
| 1/2 变异 | 只改**构建目录副本**里 `safepath.h` 的 `__KERNEL__` 档（`<linux/string.h>` → `<string.h>`），`make clean` + 删 `.ko` 后重编 | 退出码非 0 + 日志同时含 `string.h` 与 `safepath.h` + **`.ko` 不存在** |
| 3 还原 | `trap` 还原后重编 | 退出码 0 + `.ko` 产出 |

**贴回**：三段各自的 `ok/FAIL` 行 + 变异段日志末 20 行。

**为什么负对照非要有**：正向绿只证明「这次编过了」，证明不了「判据有区分力」。而**打错环**的负对照比没有更坏 —— 它还绿着，会替真问题背书。
`-ffreestanding` 那条就是活例：它失效后若没人重做，T20 的验收就只剩一半。

**旧二进制陷阱**：kbuild 失败**不删**旧 `.ko`。所以判红必须上表第 2 行三段同时成立；只看「有没有 `.ko`」会把上一轮的产物当成本次成功。

### 12.7 T20 前对**自己代码**的 API 审计（已修，省掉两处必红 + 一处静默错）

没有编译器，就把「我可能用了不存在的内核 API」当风险项逐条核。查出并修掉两处：

| 我原先写的 | 问题 | 改成 |
|---|---|---|
| `i_size_read(bdev_inode(sbi->bdev)) >> SECTOR_SHIFT` | `bdev_inode()` 不是稳定可用的取容量方式 | `bdev_nr_sectors(sbi->bdev)`（直接给 512B 扇区数） |
| `iov_iter_single_seg_data(iter)` | **这个函数不存在**（内核里是 `iov_iter_single_seg_count` 等） | `iov_iter_iovec(iter)` + bounce 缓冲（`kvmalloc` + `copy_{to,from}_user`），如实只支持单段 iovec |

顺带修掉一个**比编译错误更危险**的问题：bio 组装原来一次 `bio_add_page` 塞整段缓冲。
库的簇缓冲是 `kvmalloc` 出来的、会跨页；跨页处 `bio_add_page` 只添加部分并返回 0 ⇒ 若按「成功」继续，就是**静默少读/少写**。
已改成**逐页组装**（`DIV_ROUND_UP(offset+len, PAGE_SIZE)` 给 `bi_max_vecs`，循环 `bio_add_page`），失败如实返回 `STFS_ERR_INVALID_ARG`。

> 这三处都不是「读起来顺」能发现的：一处是记错名字，一处是**编了一个函数**，一处是**语义错但能编过**。
### 12.8 T20 **真实触发记录**：exit 2（环境不具备），不是代码问题

Lead 2026-11-12 00:0x 代跑两段式命令块，结果：

```
A_EXIT=2   B_EXIT=2
make: *** No rule to make target 'modules'.  Stop.
--- string.h hits: 0
NO_KO
```

**根因（Lead 实测）**：WSL 的 `linux-headers-6.18.58.1-microsoft-standard-WSL2` **只含 `include/`** —— 没有 `Makefile`、没有 `scripts/`、没有模块构建支持：

```
$ ls /usr/src/linux-headers-6.18.58.1-microsoft-standard-WSL2
include
$ ls /usr/src/linux-headers-6.18.58.1-microsoft-standard-WSL2/Makefile
NO_MAKEFILE
```

⇒ 这**正是** `verify/build_check.py` 里 `exit 2 = 环境不具备` 那条语义被真实触发（不是「预计会 2」）。
⇒ 也说明 `A_EXIT=2` **不能**被当成「`-ffreestanding` 必要性」的证据：那一段根本没跑到编译，`string.h hits: 0` 是因为根本没预处理到那儿。

**要继续 T20，只有三条路**（按成本从低到高）：

| # | 路径 | 代价 | 判据（怎么算成功） |
|---|---|---|---|
| ① | **真 Linux 机器**（非 WSL） | 需要一台机器/一次 CI | `make -C /lib/modules/$(uname -r)/build M=$PWD modules` 退出码 0 且产出 `stfs_linux.ko` |
| ② | `apt install linux-source` + 配套 headers（版本必须匹配） | 需要网络 + sudo；WSL 里装完还要 `make scripts` 才能有完整树 | 同上；额外判据：`/lib/modules/$(uname -r)/build/Makefile` 存在 |
| ③ | **QEMU Alpine 客机里编**（`vm/iso/alpine-virt-3.24.2-*.iso` 已有） | 需要客机里装 `build-base` + 匹配内核头；与「大虚拟环境」验收路径一致 | 同上；额外判据：客机内 `uname -r` 与 `/lib/modules/*/build` 版本一致 |

**口径澄清（Lead 明确）**：`-fsyntax-only` 零错误证明的是「三个内部头在 `-ffreestanding -D__KERNEL__` 下**语法可过**」，
**证明不了** kbuild 能编过（kbuild 还叠加内核自己的 `-Werror`、`__KERNEL__` 下的类型/内建差异、modpost 阶段）。两者不许混。

**本块当前的诚实状态**：内核态 **0 次真编译**；`-ffreestanding` 是**有依据的对策**（读 `#if` 得出）但**未被编译证实**；
`§12.7` 修掉的三处（`bdev_nr_sectors` / `iov_iter_iovec`+bounce / 逐页 bio）同样是**读出来的**，未编译验证。



## §13 变更记录（第四轮）

- 2026-11-11 22:0x：新增 §11（G1/G4/G3/G9 + G5/G6 的最小补丁草案：签名 / 语义 / 失败码 / 判据 / 消费方 / 改动清单 / 落地后删什么）与 §12（Linux 代跑命令、预期结果、贴回模板、预判三个红点）。
- 本轮**没有改任何代码**（除 §11.8 记录的未来删除项）；`fs-api-design/` 一个字节未动。
- 2026-11-11 23:2x（第五轮 · B4）：引用口径转换完成（193 → 0）；新增 `verify/refs_check.py`（判据）与 `verify/refs_fix.py`（转换 + 归一化校验）；`.h` 引用退到文件级并登记遗留。详见 §14。
---

## §14 B4：引用口径（裸 file:line → 符号名 / 节号）

**为什么做**：`01-铁则.md` 定「引用一律符号名 + 时刻，不写裸行号」（一夜漂过 +196，已复发三次）。本文件原有 **193 处**叙述性裸引用，越晚清越贵。

**怎么做的**：新增两个可复跑工具：
- `linux-driver/verify/refs_check.py` —— 判据：只扫**围栏代码块之外**的正文（命令输出里的行号是原文，保留），裸引用非 0 即失败。
- `linux-driver/verify/refs_fix.py` —— 转换：读被引用文件的该行，向上/向下推导所属符号（`.c` 取函数名、`.md` 取 §节号、`.txt` 取该行原文），写回前做**归一化校验**（旧行去引用 == 新行去符号短语，逐行比对；不通过整体中止）。

**怎么证明它对了**：
```
python verify/refs_check.py ../handoff-2026-11-11/blocks/drv-linux.md
  => 正文裸引用 = 0 处（涉及 0 行）｜代码块内保留 = 0 处（原文，不改）
     PASS：正文 0 处裸引用
```
转换时归一化校验通过（证明只动了引用、没顺手改字）。**负对照**：把任一行的正文改一个字，归一化校验会报「只应改引用，但正文也变了」并中止（开发时就抓到过 2 行）。

**中途翻车与处置（这条比结果重要）**：
第一版 `refs_fix.py` 的头文件推导有 bug —— 它在目标行**向上**找最近一个 `} NAME;`，把**上一个结构体的收尾**当成了当前结构体，产出 106 处**错误的符号名**（例：`stfs_file_open_options_t` 的字段引用被标成 `stfs_volume_info`）。归一化校验查不出这类错（它只保证「只改了引用」，不保证「符号对」）。
处置：**106 处 `.h` 引用整体退到文件级锚**（`stfs.h`），宁可弱、不写假精度；`.c`/`.md`/`.txt` 的锚经抽样核对是对的，保留。口径差异与理由已写进文件头。

**这是本块第二次「以为还清了」**：第一次是 D3（`sizeof(stfs_meta_context_t)` 兜底还留着，我以为清干净了）；这一次是「符号名推导我以为是对的」。两次都是**判据只覆盖了我想到的那一面**。

> 遗留（登记不隐藏）：`.h` 的文件级锚可再升到符号级，前提是先修 `refs_fix.py` 的 struct/enum 范围判定（用「包含该行」的开闭区间，而不是「向上找最近收尾」）。判据：`refs_check.py` 增一条「`.h` 引用必须带成员名」，且抽样 10 条人工核对通过。
### 14.1 符号级升级：`type_at()` 已修好，但**这一轮不升级**（有测量）

Lead 2026-11-12 00:0x 要求：修 `type_at()` 的区间判定，再做 `.h` 符号级升级（判据三条）。

**做了一半（前一半成功）**：`type_at()` 已改成**开闭区间包含判定** —— 先去注释（注释里的 `{}` 会污染深度），再按大括号深度求每个 `struct/union/enum` 的区间，取**包含目标行**的最内层；名字解析允许 `} STFS_ALIGN8 name_t;` 这种带对齐宏的收尾。
在**当前真实行号**上验证通过：
```
stfs.h:1105  -> stfs_file_open_options.component
stfs.h:799   -> stfs_file_flag.STFS_FILE_FLAG_CREATE
```

**后一半没做成，原因值得记**：升级要求「从正文推到符号」，而正文里的裸 `.h` 引用**已经不含行号**（上一轮被我 flatten 掉了）。两条补救路径都量过：

| 路径 | 结果 | 为什么不行 |
|---|---|---|
| 用行号反查（`type_at` 的本来用法） | **不可用** | 行号信息已在上一轮被销毁；而且行号本身会漂（`01-铁则.md` 的原始理由） |
| 用正文里的成员名反查所属结构体 | 100 处里只成 9 处（**91% 弱锚**） | 成员名跨结构体重名（`handle`/`offset`/`size_bytes` 到处都是），且大量行只写「（`stfs.h`）」根本没写成员名 |
| 改用头文件节横幅（`§9 控制面结构体`）做锚 | 100 处里只成 12 处（**88% 弱锚**） | 同上：正文没有成员名就无从定位 |

按 Lead 2026-11-11 23:3x 提的铁则候选（**「命中比例异常就是判据失灵的信号，要先停下来看，而不是庆祝 0」**），**停在这里，不发布半成品**：88–91% 的弱锚说明这条升级路径在当前文本状态下不成立，硬升只会再造一批假符号。

**最终口径**：`.h` 保持**文件级锚**（`stfs.h`），并把弱锚数量**显式报出来**——`refs_check.py` 现在会打印 `弱锚（.h 仅文件级）= N 处`；未来要升符号级，用 `--strict-h` 把它变成硬判据。

**为什么文件级在这里不算缺陷**：这些引用所在的表格里，**API 成员名本来就在同一格**（例：`volume_open` `stfs.h`）——引用只需要回答「哪个文件」，符号已在正文。升级的真实收益接近 0，而假精度的代价是整份报告的可信度。

**给下一次的入口**：若将来要升级，先恢复「`file:line` → 符号」的中间产物（转换时**同时**导出 ref→symbol 映射表并入库），再用 `type_at()` 反查校验；不要像这一轮那样先 flatten 再想反推。
